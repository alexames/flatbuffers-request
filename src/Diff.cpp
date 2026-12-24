#include "fbrequest/Diff.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "PatchRequest.hpp"
#include "PayloadPolicy.hpp"
#include "Reader.hpp"
#include "ReflectionLayout.hpp"
#include "RequestApply.hpp"
#include "SchemaPath.hpp"
#include "TableCopy.hpp"
#include "fbrequest/Buffer.hpp"
#include "fbrequest/Edit.hpp"

namespace fbrequest {
namespace {
using detail::Reader;
using layout::isDiscriminant;
using layout::objectOf;

constexpr char kCompareLimit[] = "document contents exceed output byte limit";

// Compares contents. An edit copies a shared value at every reference, so a
// document whose expanded contents pass the output limit cannot be produced.
// Charging the same limit here also bounds the work.
class Comparison {
 public:
  explicit Comparison(size_t limit) : remaining_(limit) {}

  [[nodiscard]] bool exceeded() const { return exceeded_; }

  // False once the limit is exceeded.
  bool equal(const ReadResult& a, const ReadResult& b) {
    if (a.stored != b.stored) return false;
    if (!a.stored) return true;
    if (a.activeMember != b.activeMember || a.value.index() != b.value.index())
      return false;
    return std::visit(
        [&](const auto& value) {
          using T = std::decay_t<decltype(value)>;
          return equal(value, std::get<T>(b.value));
        },
        a.value);
  }

  // Both objects must have the same type.
  bool equal(const Object& a, const Object& b) {
    if (!chargeTable(*a.definition)) return false;
    return std::ranges::all_of(*a.definition->fields(), [&](const auto* field) {
      return isDiscriminant(field)
             || equal(Reader::field(a, *field), Reader::field(b, *field));
    });
  }

  // Visiting a table costs at least its stored vtable offset.
  bool chargeTable(const reflection::Object& type) {
    return type.is_struct() || charge(sizeof(flatbuffers::soffset_t));
  }

 private:
  bool charge(size_t bytes) {
    exceeded_ |= bytes > remaining_;
    if (exceeded_) return false;
    remaining_ -= bytes;
    return true;
  }

  bool equal(const Sequence& a, const Sequence& b) {
    if (a.size != b.size) return false;
    for (uint64_t i = 0; i < a.size; ++i) {
      const auto item = a.get(i);
      // An empty union still stores its discriminator.
      if (!item.stored && !charge(1)) return false;
      if (!equal(item, b.get(i))) return false;
    }
    return true;
  }
  bool equal(std::string_view a, std::string_view b) {
    return a.size() == b.size() && charge(b.size() + 1) && a == b;
  }
  // Keeps the sign of zero and the payload of a NaN.
  bool equal(double a, double b) {
    return charge(1)
           && std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
  }
  bool equal(std::monostate, std::monostate) { return true; }
  template <class T>
    requires std::is_integral_v<T>
  bool equal(T a, T b) {
    return charge(1) && a == b;
  }

  size_t remaining_;
  bool exceeded_ = false;
};

class Differ {
 public:
  Differ(const reflection::Schema& schema, const Limits& limits)
      : schema_(schema),
        limits_(limits),
        remaining_(limits),
        compare_(limits.maxOutputBytes) {}

  std::expected<Request, Error> run(DocumentView before, DocumentView after) {
    if (auto error = detail::chargeOperation(remaining_, 0, 1, 0))
      return std::unexpected(std::move(*error));
    const auto old = before.root();
    const auto root = after.root();
    for (const auto* object : {&old, &root}) {
      // Comparisons and edits see only what the schema describes.
      if (detail::copiesFaithfully(&schema_, object->definition,
                                   Reader::table(*object)))
        continue;
      Error error{ErrorCode::Refused,
                  "document stores content that cannot be copied faithfully"};
      if (auto path = unfaithful(*object)) error.path = std::move(*path);
      return std::unexpected(std::move(error));
    }
    const auto changed = table(old, root);
    if (!changed && compare_.exceeded())
      return std::unexpected(changed.error());
    std::optional<Error> failure;
    if (!changed) {
      failure = changed.error();
    } else if (*changed != Change::Unsupported) {
      auto request =
          updates_.empty()
              ? detail::finishPatch({}, updates_, limits_.maxRequestBytes)
              : finish(before, after);
      if (request || request.error().code != ErrorCode::ResourceLimit)
        return request;
      failure = std::move(request.error());
    }
    // Replacing the root takes a single operation, so it can fit in limits
    // that the edits exceed.
    updates_.clear();
    remaining_ = limits_;
    --remaining_.maxOperations;
    auto status = replace(root);
    if (status) {
      auto request = finish(before, after);
      if (request) return request;
      if (!failure) failure = std::move(request.error());
    } else if (!failure) {
      failure = std::move(status.error());
    }
    return std::unexpected(std::move(*failure));
  }

 private:
  // How a value changed. The updates record a change unless it is Unsupported.
  enum class Change : uint8_t {
    None,
    Part,         // Some of what the new value stores did not change.
    Whole,        // All of what the new value stores did.
    Unsupported,  // No operation can write it. Replace an enclosing table.
  };
  using Status = std::expected<Change, Error>;

  std::unexpected<Error> fail(Error error) const {
    if (error.path.empty()) error.path = spelling();
    return std::unexpected(std::move(error));
  }

  // Runs `visit` with `step` added to the current path.
  template <class Visit>
  auto at(uint32_t step, Visit visit) {
    path_.push_back(step);
    auto result = visit();
    path_.pop_back();
    return result;
  }

  Status add(wire::OperationUnion update, size_t payloadBytes) {
    if (auto error =
            detail::chargeOperation(remaining_, path_.size(), 1, payloadBytes))
      return fail(std::move(*error));
    updates_.push_back(std::move(update));
    return Change::Whole;
  }

  [[nodiscard]] std::optional<detail::Destination> target(
      Operation operation) const {
    auto result =
        detail::validatePath(&schema_, schema_.root_table(), operation, path_,
                             nullptr, nullptr, nullptr);
    if (!result) return std::nullopt;
    return *result;
  }

  Status remove() {
    if (!target(Operation::Delete)) return Change::Unsupported;
    wire::DeleteT operation;
    operation.offsets = path_;
    wire::OperationUnion update;
    update.Set(std::move(operation));
    return add(std::move(update), 0);
  }

  Status put(ByteBuffer payload) {
    const auto size = payload.size();
    wire::PutT operation;
    operation.offsets = path_;
    operation.payload = std::move(payload);
    wire::OperationUnion update;
    update.Set(std::move(operation));
    return add(std::move(update), size);
  }

  std::expected<ByteBuffer, Error> copy(const Object& object) const {
    auto bytes = copyBuffer(object, {.limits = limits_});
    if (!bytes) return fail(std::move(bytes.error()));
    return bytes;
  }

  // Put a whole table. An empty path replaces the root.
  Status replace(const Object& object) {
    auto bytes = copy(object);
    if (!bytes) return std::unexpected(std::move(bytes.error()));
    return put(std::move(*bytes));
  }

  // Encode a value for a put. With `old`, encode only the struct members that
  // differ from it. False if the request format cannot carry the value.
  std::expected<bool, Error> encode(flexbuffers::Builder& flex,
                                    const ReadResult& value,
                                    const ReadResult* old) {
    return std::visit(
        [&](const auto& item) -> std::expected<bool, Error> {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, std::monostate>) {
            return false;
          } else if constexpr (std::is_same_v<T, Object>) {
            if (item.definition->is_struct())
              return encodeStruct(
                  flex, item, old ? std::get_if<Object>(&old->value) : nullptr);
            auto bytes = copy(item);
            if (!bytes) return std::unexpected(std::move(bytes.error()));
            flex.Blob(bytes->data(), bytes->size());
          } else if constexpr (std::is_same_v<T, Sequence>) {
            // A list costs at least a byte per element. Refuse a long one
            // before building it.
            if (item.size > remaining_.maxRequestBytes)
              return fail({ErrorCode::ResourceLimit, detail::kRequestBytes});
            const auto start = flex.StartVector();
            for (uint64_t i = 0; i < item.size; ++i) {
              auto status = encode(flex, item.get(i), nullptr);
              if (!status || !*status) return status;
            }
            flex.EndVector(start, false, false);
          } else if constexpr (std::is_same_v<T, std::string_view>) {
            flex.String(item.data(), item.size());
          } else if constexpr (std::is_same_v<T, bool>) {
            flex.Bool(item);
          } else if constexpr (std::is_same_v<T, double>) {
            flex.Double(item);
          } else if constexpr (std::is_signed_v<T>) {
            flex.Int(item);
          } else {
            flex.UInt(item);
          }
          return true;
        },
        value.value);
  }

  std::expected<bool, Error> encodeStruct(flexbuffers::Builder& flex,
                                          const Object& value,
                                          const Object* old) {
    // The whole struct was charged when its change was found.
    Comparison members(limits_.maxOutputBytes);
    const auto start = flex.StartMap();
    for (const auto* field : *value.definition->fields()) {
      const auto member = Reader::field(value, *field);
      std::optional<ReadResult> previous;
      if (old) {
        previous = Reader::field(*old, *field);
        if (members.equal(*previous, member)) continue;
      }
      flex.Key(field->name()->c_str());
      auto status = encode(flex, member, previous ? &*previous : nullptr);
      if (!status || !*status) return status;
    }
    flex.EndMap(start);
    return true;
  }

  // Put a value other than a table or union.
  Status putValue(const ReadResult& value, const ReadResult* old) {
    const auto destination = target(Operation::Put);
    if (!destination) return Change::Unsupported;
    flexbuffers::Builder flex;
    const auto encoded = encode(flex, value, old);
    if (!encoded) return std::unexpected(encoded.error());
    if (!*encoded) return Change::Unsupported;
    flex.Finish();
    const auto root = detail::verifiedFlex(flex.GetBuffer());
    if (!root
        || (destination->payloadKind() == detail::PayloadKind::Flex
            && !detail::valueFits(schema_, *destination, *root, false)))
      return Change::Unsupported;
    return put(flex.GetBuffer());
  }

  // Record the changed fields of a table. Leaves no updates unless it returns
  // Part or Whole.
  Status table(const Object& before, const Object& after) {
    if (!compare_.chargeTable(*after.definition))
      return fail({ErrorCode::ResourceLimit, kCompareLimit});
    const auto first = updates_.size();
    const auto budget = remaining_;
    auto whole = true;
    for (const auto* field : fieldOrder(*after.definition)) {
      const auto value = Reader::field(after, *field);
      auto status = at(field->offset(), [&] {
        return change(Reader::field(before, *field), value);
      });
      if (!status || *status == Change::Unsupported) {
        updates_.resize(first);
        remaining_ = budget;
        return status;
      }
      whole &= !value.stored || *status == Change::Whole;
    }
    if (updates_.size() == first) return Change::None;
    return whole ? Change::Whole : Change::Part;
  }

  // Sorted by offset, without discriminators, which change with their union.
  const std::vector<const reflection::Field*>& fieldOrder(
      const reflection::Object& type) {
    const auto [entry, added] = orders_.try_emplace(&type);
    auto& order = entry->second;
    if (added) {
      std::ranges::copy_if(
          *type.fields(), std::back_inserter(order),
          [](const auto* field) { return !isDiscriminant(field); });
      std::ranges::sort(order, {}, &reflection::Field::offset);
    }
    return order;
  }

  // Record how one field changes. Its path is the current one.
  Status change(const ReadResult& before, const ReadResult& after) {
    if (!after.stored) return before.stored ? remove() : Change::None;
    const auto* object = std::get_if<Object>(&after.value);
    if (object && !object->definition->is_struct()) {
      const auto* old =
          before.stored && before.activeMember == after.activeMember
              ? std::get_if<Object>(&before.value)
              : nullptr;
      const auto visit = [&] { return changeTable(old, *object); };
      if (!after.activeMember) return visit();
      return at(static_cast<uint32_t>(after.activeMember->value()), visit);
    }
    const auto same = compare_.equal(before, after);
    if (compare_.exceeded())
      return fail({ErrorCode::ResourceLimit, kCompareLimit});
    if (same) return Change::None;
    // Requests can name only the table members of a union.
    if (after.activeMember) return Change::Unsupported;
    auto status = putValue(after, before.stored ? &before : nullptr);
    // A changed struct can keep some members.
    if (status && *status == Change::Whole && object && before.stored)
      return Change::Part;
    return status;
  }

  // Edit a table below the root, or replace it where that is not possible or
  // where nothing in it stays the same. The replacement is then one operation
  // that repeats no unchanged field.
  Status changeTable(const Object* before, const Object& after) {
    const auto first = updates_.size();
    const auto budget = remaining_;
    Status edited = Change::Unsupported;
    if (before) {
      edited = table(*before, after);
      if (compare_.exceeded()) return edited;
      if (edited
          && (*edited == Change::None || *edited == Change::Part
              || (*edited == Change::Whole && updates_.size() == first + 1)))
        return edited;
    }
    if (!target(Operation::Put)) return edited;
    const auto left = std::exchange(remaining_, budget);
    const auto tail = updates_.begin() + static_cast<std::ptrdiff_t>(first);
    std::vector<wire::OperationUnion> edits(
        std::make_move_iterator(tail), std::make_move_iterator(updates_.end()));
    updates_.resize(first);
    auto replaced = replace(after);
    if (replaced || (before && !edited)) return replaced ? replaced : edited;
    if (edits.empty()) return replaced;
    std::ranges::move(edits, std::back_inserter(updates_));
    remaining_ = left;
    return edited;
  }

  // Serialize the updates, and apply them to be certain that they give the
  // intended document.
  std::expected<Request, Error> finish(DocumentView before,
                                       DocumentView after) {
    auto request = detail::finishPatch({}, updates_, limits_.maxRequestBytes);
    if (request)
      if (auto error = check(before, after, request->view()))
        return std::unexpected(std::move(*error));
    return request;
  }

  std::optional<Error> check(DocumentView before, DocumentView after,
                             RequestView request) {
    const auto edited = edit(before, request, {.limits = limits_});
    if (!edited) {
      auto error = edited.error();
      if (error.code == ErrorCode::Refused)
        if (auto path = unorderedKeys(before.root(), after.root()))
          error.path = std::move(*path);
      // These index the discarded patch.
      error.operations.clear();
      return error;
    }
    const auto result = DocumentView::fromBytes(schema_, *edited);
    Comparison comparison(limits_.maxOutputBytes);
    if (result && comparison.equal(result->root(), after.root()))
      return std::nullopt;
    if (comparison.exceeded())
      return Error{ErrorCode::ResourceLimit, kCompareLimit};
    return Error{ErrorCode::Refused, "no patch reproduces the document"};
  }

  // Finds a table below `object` that a copy cannot reproduce.
  std::optional<std::string> unfaithful(const Object& object) {
    return find(object, [&](const ReadResult& value) {
      const auto* table = std::get_if<Object>(&value.value);
      return table && !table->definition->is_struct()
             && !detail::copiesFaithfully(&schema_, table->definition,
                                          Reader::table(*table), nullptr,
                                          false);
    });
  }

  // Finds a vector below `after` whose keys an edit refuses. They must be in
  // order, or a subsequence of the keys at the same path in `before`.
  std::optional<std::string> unorderedKeys(const Object& before,
                                           const Object& after) {
    return find(after, [&](const ReadResult& value) {
      const auto keys = readKeys(value);
      if (std::ranges::adjacent_find(
              keys, [](const auto& a, const auto& b) { return !ordered(a, b); })
              == keys.end()
          && (keys.empty() || ordered(keys[0], keys[0])))
        return false;
      const auto old = readKeys(Reader::walk(before, path_));
      auto next = old.begin();
      for (const auto& key : keys) {
        next = std::find_if(next, old.end(), [&](const auto& other) {
          return sameKey(key, other);
        });
        if (next == old.end()) return true;
        ++next;
      }
      return false;
    });
  }

  // The path of the first value below `object` that satisfies `matches`.
  template <class Matches>
  std::optional<std::string> find(const Object& object,
                                  const Matches& matches) {
    for (const auto* field : fieldOrder(*object.definition)) {
      path_.push_back(field->offset());
      auto found = find(Reader::field(object, *field), matches);
      path_.pop_back();
      if (found) return found;
    }
    return std::nullopt;
  }

  template <class Matches>
  std::optional<std::string> find(const ReadResult& value,
                                  const Matches& matches) {
    if (value.activeMember)
      path_.push_back(static_cast<uint32_t>(value.activeMember->value()));
    std::optional<std::string> found;
    if (matches(value)) {
      found = spelling();
    } else if (const auto* object = std::get_if<Object>(&value.value)) {
      if (!object->definition->is_struct()) found = find(*object, matches);
    } else if (const auto* items = std::get_if<Sequence>(&value.value)) {
      const auto kind = items->type().element();
      if (kind == reflection::Union
          || (kind == reflection::Obj
              && !objectOf(&schema_, &items->type())->is_struct()))
        for (uint64_t i = 0; i < items->size && !found; ++i) {
          path_.push_back(static_cast<uint32_t>(i));
          found = find(items->get(i), matches);
          path_.pop_back();
        }
    }
    if (value.activeMember) path_.pop_back();
    return found;
  }

  // The keys of a vector of tables or structs, or nothing for other values.
  std::vector<ReadResult> readKeys(const ReadResult& value) const {
    const auto* items = std::get_if<Sequence>(&value.value);
    if (!items || items->type().element() != reflection::Obj) return {};
    const auto& fields = *objectOf(&schema_, &items->type())->fields();
    const auto field = std::ranges::find_if(
        fields, [](const auto* member) { return member->key(); });
    if (field == fields.end()) return {};
    std::vector<ReadResult> keys;
    keys.reserve(items->size);
    for (uint64_t i = 0; i < items->size; ++i)
      keys.push_back(
          Reader::field(std::get<Object>(items->get(i).value), **field));
    return keys;
  }

  static bool sameKey(const ReadResult& a, const ReadResult& b) {
    return std::visit(
        [&](const auto& left) {
          using T = std::decay_t<decltype(left)>;
          const auto& right = std::get<T>(b.value);
          if constexpr (std::is_same_v<T, double>)
            return left == right || (std::isnan(left) && std::isnan(right));
          else if constexpr (std::is_arithmetic_v<T>
                             || std::is_same_v<T, std::string_view>)
            return left == right;
          else
            return true;
        },
        a.value);
  }

  static bool ordered(const ReadResult& a, const ReadResult& b) {
    return std::visit(
        [&](const auto& left) {
          using T = std::decay_t<decltype(left)>;
          if constexpr (std::is_same_v<T, std::string_view>)
            return !left.contains('\0') && !std::get<T>(b.value).contains('\0')
                   && left <= std::get<T>(b.value);
          else if constexpr (std::is_arithmetic_v<T>)
            return left <= std::get<T>(b.value);
          else
            return true;
        },
        a.value);
  }

  [[nodiscard]] std::string spelling() const {
    std::string text;
    // The spelling is complete even where a patch is not allowed.
    std::ignore =
        detail::validatePath(&schema_, schema_.root_table(), Operation::Patch,
                             path_, nullptr, &text, nullptr);
    return text;
  }

  const reflection::Schema& schema_;
  const Limits& limits_;
  Limits remaining_;
  Comparison compare_;
  std::vector<uint32_t> path_;
  std::vector<wire::OperationUnion> updates_;
  std::unordered_map<const reflection::Object*,
                     std::vector<const reflection::Field*>>
      orders_;
};
}  // namespace

std::expected<Request, Error> diff(DocumentView before, DocumentView after,
                                   DiffOptions options) {
  if (&before.schema() != &after.schema())
    return std::unexpected(Error{ErrorCode::SchemaMismatch,
                                 "documents use different schema instances"});
  return Differ(before.schema(), options.limits).run(before, after);
}

std::expected<Request, Error> diff(const reflection::Schema& schema,
                                   std::span<const uint8_t> before,
                                   std::span<const uint8_t> after,
                                   DiffOptions options) {
  const auto first = DocumentView::fromBytes(schema, before);
  if (!first) return std::unexpected(first.error());
  const auto second = DocumentView::fromBytes(schema, after);
  if (!second) return std::unexpected(second.error());
  return diff(*first, *second, options);
}
}  // namespace fbrequest
