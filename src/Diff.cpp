#include "fbrequest/Diff.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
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
    const auto root = after.root();
    auto status = table(before.root(), root);
    if (status && !*status) status = replace(root);
    if (!status) return std::unexpected(std::move(status.error()));
    auto request = detail::finishPatch({}, updates_, limits_.maxRequestBytes);
    if (!request || updates_.empty()) return request;
    if (auto error = check(before, after, request->view()))
      return std::unexpected(std::move(*error));
    return request;
  }

 private:
  // True once the updates reproduce the value. False if no operation can,
  // which leaves it to the caller to replace an enclosing table.
  using Status = std::expected<bool, Error>;

  std::unexpected<Error> fail(Error error) const {
    if (error.path.empty()) error.path = spelling();
    return std::unexpected(std::move(error));
  }

  // Runs `visit` with `step` added to the current path.
  template <class Visit>
  Status at(uint32_t step, Visit visit) {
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
    return true;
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
    if (!target(Operation::Delete)) return false;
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
  // differ from it.
  Status encode(flexbuffers::Builder& flex, const ReadResult& value,
                const ReadResult* old) {
    return std::visit(
        [&](const auto& item) -> Status {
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

  Status encodeStruct(flexbuffers::Builder& flex, const Object& value,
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
    if (!destination) return false;
    flexbuffers::Builder flex;
    auto status = encode(flex, value, old);
    if (!status || !*status) return status;
    flex.Finish();
    const auto root = detail::verifiedFlex(flex.GetBuffer());
    if (!root) return false;
    if (destination->payloadKind() == detail::PayloadKind::Flex
        && !detail::valueFits(schema_, *destination, *root, false))
      return false;
    return put(flex.GetBuffer());
  }

  Status table(const Object& before, const Object& after) {
    if (!compare_.chargeTable(*after.definition))
      return fail({ErrorCode::ResourceLimit, kCompareLimit});
    for (const auto* object : {&before, &after})
      if (!detail::copiesFaithfully(&schema_, object->definition,
                                    Reader::table(*object), nullptr, false))
        return fail({ErrorCode::Refused,
                     "document stores content the schema does not describe"});
    std::vector<const reflection::Field*> fields(
        after.definition->fields()->begin(), after.definition->fields()->end());
    std::ranges::sort(fields, {}, &reflection::Field::offset);
    const auto first = updates_.size();
    const auto budget = remaining_;
    for (const auto* field : fields) {
      if (isDiscriminant(field)) continue;
      auto status = at(field->offset(), [&] {
        return change(Reader::field(before, *field),
                      Reader::field(after, *field));
      });
      if (!status) return status;
      if (!*status) {
        // The replacement of this table makes the other updates redundant.
        updates_.resize(first);
        remaining_ = budget;
        return false;
      }
    }
    return true;
  }

  // Record how one field changes. Its path is the current one.
  Status change(const ReadResult& before, const ReadResult& after) {
    if (!after.stored) return before.stored ? remove() : Status(true);
    const auto* object = std::get_if<Object>(&after.value);
    if (object && !object->definition->is_struct()) {
      const auto sameTable =
          before.stored && before.activeMember == after.activeMember;
      const auto visit = [&]() -> Status {
        if (sameTable) {
          auto status = table(std::get<Object>(before.value), *object);
          if (!status || *status) return status;
        }
        return target(Operation::Put) ? replace(*object) : Status(false);
      };
      if (!after.activeMember) return visit();
      return at(static_cast<uint32_t>(after.activeMember->value()), visit);
    }
    const auto same = compare_.equal(before, after);
    if (compare_.exceeded())
      return fail({ErrorCode::ResourceLimit, kCompareLimit});
    if (same) return true;
    // Requests can name only the table members of a union.
    if (after.activeMember) return false;
    return putValue(after, before.stored ? &before : nullptr);
  }

  // Apply the patch to be certain that it gives the intended document.
  std::optional<Error> check(DocumentView before, DocumentView after,
                             RequestView request) {
    const auto edited = edit(before, request, {.limits = limits_});
    if (!edited) {
      auto error = edited.error();
      if (error.code == ErrorCode::Refused)
        if (auto path = unorderedKeys(before, after.root()))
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

  // Finds a changed vector below `object` whose keys are out of order.
  std::optional<std::string> unorderedKeys(DocumentView before,
                                           const Object& object) {
    for (const auto* field : *object.definition->fields()) {
      if (isDiscriminant(field)) continue;
      const auto value = Reader::field(object, *field);
      path_.push_back(field->offset());
      auto found = unorderedKeys(before, value);
      path_.pop_back();
      if (found) return found;
    }
    return std::nullopt;
  }

  std::optional<std::string> unorderedKeys(DocumentView before,
                                           const ReadResult& value) {
    if (const auto* object = std::get_if<Object>(&value.value)) {
      if (object->definition->is_struct()) return std::nullopt;
      if (value.activeMember)
        path_.push_back(static_cast<uint32_t>(value.activeMember->value()));
      auto found = unorderedKeys(before, *object);
      if (value.activeMember) path_.pop_back();
      return found;
    }
    const auto* items = std::get_if<Sequence>(&value.value);
    if (!items) return std::nullopt;
    const auto kind = items->type().element();
    if (kind != reflection::Obj && kind != reflection::Union)
      return std::nullopt;
    std::optional<ReadResult> previous;
    for (uint64_t i = 0; i < items->size; ++i) {
      const auto item = items->get(i);
      const auto* object = std::get_if<Object>(&item.value);
      if (!object) continue;
      if (kind == reflection::Obj) {
        for (const auto* field : *object->definition->fields()) {
          if (!field->key()) continue;
          const auto key = Reader::field(*object, *field);
          if (!ordered(previous ? *previous : key, key)
              && !Comparison(limits_.maxOutputBytes)
                      .equal(Reader::walk(before.root(), path_), value))
            return spelling();
          previous = key;
        }
      }
      path_.push_back(static_cast<uint32_t>(i));
      auto found = unorderedKeys(before, item);
      path_.pop_back();
      if (found) return found;
    }
    return std::nullopt;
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
