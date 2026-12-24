#include "fbrequest/Diff.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <initializer_list>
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

#include "Alignment.hpp"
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

constexpr char kVectorLimit[] = "vector exceeds output byte limit";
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

  // Count work done elsewhere.
  bool charge(size_t bytes) {
    exceeded_ |= bytes > remaining_;
    if (exceeded_) return false;
    remaining_ -= bytes;
    return true;
  }

  // A digest of the contents, equal for values that compare equal. Charged
  // like a comparison.
  uint64_t digest(const ReadResult& value) {
    uint64_t hash = value.activeMember
                        ? static_cast<uint64_t>(value.activeMember->value())
                        : 0;
    if (!value.stored) {
      charge(1);
      return hash;
    }
    std::visit(
        [&](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, Object>) {
            if (!chargeTable(*item.definition)) return;
            for (const auto* field : *item.definition->fields()) {
              if (isDiscriminant(field)) continue;
              const auto member = Reader::field(item, *field);
              if (!member.stored) continue;
              mix(hash, field->offset());
              mix(hash, digest(member));
            }
          } else if constexpr (std::is_same_v<T, Sequence>) {
            mix(hash, item.size);
            for (uint64_t i = 0; i < item.size && !exceeded_; ++i)
              mix(hash, digest(item.get(i)));
          } else if constexpr (std::is_same_v<T, std::string_view>) {
            if (charge(item.size() + 1))
              mix(hash, std::hash<std::string_view>{}(item));
          } else if constexpr (std::is_same_v<T, double>) {
            if (charge(1)) mix(hash, std::bit_cast<uint64_t>(item));
          } else if constexpr (std::is_integral_v<T>) {
            if (charge(1)) mix(hash, static_cast<uint64_t>(item));
          }
        },
        value.value);
    return hash;
  }

  // Visiting a table costs at least its stored vtable offset.
  bool chargeTable(const reflection::Object& type) {
    return type.is_struct() || charge(sizeof(flatbuffers::soffset_t));
  }

 private:
  static void mix(uint64_t& hash, uint64_t value) {
    hash = (hash ^ value) * 0x9e3779b97f4a7c15U;
    hash ^= hash >> 32U;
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

// The most operations to spend inside one vector, and inside all of them.
// Applying an operation can rebuild the document, so more would cost far more
// than replacements. One vector can use the whole allowance if it cannot be
// replaced or its replacement exceeds a limit.
constexpr uint32_t kMaxElementEdits = 32;
constexpr uint32_t kMaxTotalElementEdits = 128;

// Editing by element compares nested vectors again at every level, and
// aligning them reads them once more.
constexpr size_t kElementWork = 8;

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
    std::optional<Error> failure;
    // Edits inside vectors can exceed limits that replacements do not. They
    // also shift elements, and an edit accepts unsorted keys inside those only
    // where they keep their path. Elements without tables hold no such keys.
    for (const auto stage :
         {ByElement::All, ByElement::Leaves, ByElement::None}) {
      if (stage != ByElement::All && !triedElements_) break;
      if (stage == ByElement::Leaves
          && (!failure || failure->code != ErrorCode::Refused))
        continue;
      reset();
      byElement_ = stage;
      const auto changed = table(old, root);
      if (!changed) {
        failure = changed.error();
        continue;
      }
      if (*changed == Change::Unsupported) continue;
      auto request =
          updates_.empty()
              ? detail::finishPatch({}, updates_, limits_.maxRequestBytes)
              : finish(before, after);
      if (request) return request;
      failure = std::move(request.error());
    }
    // Replacing the root takes a single operation, so it can fit in limits
    // that the edits exceed.
    reset();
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

  // Which vectors to edit by element, apart from unions, which always are.
  enum class ByElement : uint8_t {
    All,
    Leaves,  // Those whose elements hold no tables.
    None,
  };

  // Start a new request that holds only the root patch.
  void reset() {
    updates_.clear();
    remaining_ = limits_;
    --remaining_.maxOperations;
    elementEdits_ = kMaxTotalElementEdits;
    compare_ = Comparison(limits_.maxOutputBytes <= SIZE_MAX / kElementWork
                              ? limits_.maxOutputBytes * kElementWork
                              : SIZE_MAX);
  }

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

  template <class Write = wire::PutT>
  Status put(ByteBuffer payload) {
    const auto size = payload.size();
    Write operation;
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
  template <class Write = wire::PutT>
  Status replace(const Object& object) {
    // Another operation would fail, so avoid copying a payload for it.
    if (!remaining_.maxOperations)
      return fail({ErrorCode::ResourceLimit, detail::kOperationLimit});
    auto bytes = copy(object);
    if (!bytes) return std::unexpected(std::move(bytes.error()));
    return put<Write>(std::move(*bytes));
  }

  // A document can share one value between many elements. Count each copy
  // before adding it to a payload.
  bool chargePayload(size_t bytes) {
    if (bytes > payloadLeft_) return false;
    payloadLeft_ -= bytes;
    return true;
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
            if (!chargePayload(bytes->size()))
              return fail({ErrorCode::ResourceLimit, detail::kRequestBytes});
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
            if (!chargePayload(item.size()))
              return fail({ErrorCode::ResourceLimit, detail::kRequestBytes});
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
  template <class Write = wire::PutT>
  Status putValue(const ReadResult& value, const ReadResult* old) {
    constexpr auto inserting = std::is_same_v<Write, wire::InsertT>;
    const auto destination =
        target(inserting ? Operation::Insert : Operation::Put);
    if (!destination) return Change::Unsupported;
    if (!remaining_.maxOperations)
      return fail({ErrorCode::ResourceLimit, detail::kOperationLimit});
    flexbuffers::Builder flex;
    payloadLeft_ = remaining_.maxRequestBytes;
    const auto encoded = encode(flex, value, old);
    if (!encoded) return std::unexpected(encoded.error());
    if (!*encoded) return Change::Unsupported;
    flex.Finish();
    const auto root = detail::verifiedFlex(flex.GetBuffer());
    if (!root
        || (destination->payloadKind() == detail::PayloadKind::Flex
            && !detail::valueFits(schema_, *destination, *root, inserting)))
      return Change::Unsupported;
    return put<Write>(flex.GetBuffer());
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
    if (std::holds_alternative<Sequence>(after.value))
      return changeVector(before, after);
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
    const auto allowance = elementEdits_;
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
    const auto unspent = std::exchange(elementEdits_, allowance);
    auto edits = takeUpdates(first);
    auto replaced = replace(after);
    if (replaced || (before && !edited)) return replaced ? replaced : edited;
    if (edits.empty()) return replaced;
    std::ranges::move(edits, std::back_inserter(updates_));
    remaining_ = left;
    elementEdits_ = unspent;
    return edited;
  }

  // Record how a vector changes, by element or whole, whichever is smaller.
  Status changeVector(const ReadResult& before, const ReadResult& after) {
    const auto& items = std::get<Sequence>(after.value);
    const auto* old = std::get_if<Sequence>(&before.value);
    if (items.type().base_type() == reflection::Array)
      return Change::Unsupported;
    // A vector that is new or becomes empty has no elements to keep. Requests
    // can still build a union vector only by element.
    const auto unions = items.type().element() == reflection::Union;
    if (unions ? !old && !items.size : !old || !old->size || !items.size)
      return putValue(after, nullptr);
    // Every result contains this vector.
    if (items.size * std::max(1U, items.type().element_size())
        > limits_.maxOutputBytes)
      return fail({ErrorCode::ResourceLimit, kVectorLimit});
    const auto* type = elementObject(items);
    const auto tables = type && !type->is_struct();
    if (!unions
        && (byElement_ == ByElement::None
            || (byElement_ == ByElement::Leaves && tables)))
      return putValue(after, nullptr);

    triedElements_ = true;
    const auto first = updates_.size();
    const auto budget = remaining_;
    // Vectors inside this one also spend this allowance, so count the
    // operations of the outermost vector only once it is settled.
    const auto allowance = elementEdits_;
    // Leave operations for the fields that follow the outermost vector.
    // Vectors inside it share what it gets.
    const auto most =
        std::min(forced_ ? kMaxTotalElementEdits : kMaxElementEdits, allowance);
    const auto operations =
        insideVector_ ? budget.maxOperations : budget.maxOperations / 2;
    auto edited = tryElements(old, items, std::min<size_t>(most, operations));
    if (compare_.exceeded()) return edited;
    if (!edited || *edited == Change::Unsupported) {
      elementEdits_ = allowance;
      auto whole = putValue(after, nullptr);
      if (whole && *whole != Change::Unsupported) return whole;
      // Retrying at every level would take quadratic time.
      if (insideVector_) return edited;
      // Nothing smaller than the enclosing table is left, so try harder.
      forced_ = true;
      edited = tryElements(old, items,
                           std::min<size_t>(allowance, budget.maxOperations));
      forced_ = false;
      spend(allowance, first);
      return edited || whole ? edited : whole;
    }
    // A list needs at least a byte per element, so a shorter edit always wins.
    const auto size = wireSize(std::span(updates_).subspan(first));
    if (size > items.size) {
      const auto left = std::exchange(remaining_, budget);
      auto edits = takeUpdates(first);
      auto whole = putValue(after, nullptr);
      if (whole && *whole == Change::Whole
          && wireSize(std::span(updates_).subspan(first)) <= size) {
        elementEdits_ = allowance;
        return whole;
      }
      updates_.resize(first);
      std::ranges::move(edits, std::back_inserter(updates_));
      remaining_ = left;
    }
    spend(allowance, first);
    return edited;
  }

  // Charge the updates added since `first` to an allowance.
  void spend(uint32_t allowance, size_t first) {
    const auto used = std::min<size_t>(updates_.size() - first, allowance);
    elementEdits_ = allowance - static_cast<uint32_t>(used);
  }

  // Edit a vector with at most `maxEdits` operations. Leaves no updates on
  // failure.
  Status tryElements(const Sequence* before, const Sequence& after,
                     size_t maxEdits) {
    const auto first = updates_.size();
    const auto budget = remaining_;
    remaining_.maxOperations = maxEdits;
    const auto inside = std::exchange(insideVector_, true);
    auto edited = elements(before, after, maxEdits);
    insideVector_ = inside;
    if (compare_.exceeded())
      edited = fail({ErrorCode::ResourceLimit, kCompareLimit});
    if (!edited || *edited == Change::Unsupported) {
      updates_.resize(first);
      remaining_ = budget;
    } else {
      remaining_.maxOperations =
          budget.maxOperations - (updates_.size() - first);
    }
    return edited;
  }

  // Removes and returns the updates added since there were `first`.
  std::vector<wire::OperationUnion> takeUpdates(size_t first) {
    const auto tail = updates_.begin() + static_cast<std::ptrdiff_t>(first);
    std::vector<wire::OperationUnion> result(
        std::make_move_iterator(tail), std::make_move_iterator(updates_.end()));
    updates_.resize(first);
    return result;
  }

  // Roughly what the operations add to a request.
  static size_t wireSize(std::span<const wire::OperationUnion> updates) {
    constexpr size_t kTables = 24;
    size_t size = 0;
    for (const auto& update : updates) {
      size += kTables;
      const auto write = [&](const auto* operation) {
        if (operation)
          size += operation->payload.size() + operation->offsets.size() * 4;
      };
      write(update.AsPut());
      write(update.AsInsert());
      if (const auto* removed = update.AsDelete())
        size += removed->offsets.size() * 4;
    }
    return size;
  }

  // Edit a vector from front to back. Everything before the current index is
  // already final, so indices into the new vector are also the ones each
  // operation sees.
  Status elements(const Sequence* before, const Sequence& after,
                  size_t maxEdits) {
    const auto oldSize = before ? before->size : 0;
    const auto shared = std::min(oldSize, after.size);
    if (std::max(oldSize, after.size) > UINT32_MAX
        || std::max(oldSize, after.size) - shared > maxEdits)
      return Change::Unsupported;
    // Most changes leave both ends alone. Skipping those saves aligning them.
    uint64_t head = 0;
    while (head < shared && compare_.equal(before->get(head), after.get(head)))
      ++head;
    // One changed element needs no more comparison.
    const auto single = oldSize == after.size && shared - head == 1;
    uint64_t tail = 0;
    while (!single && tail < shared - head
           && compare_.equal(before->get(oldSize - 1 - tail),
                             after.get(after.size - 1 - tail)))
      ++tail;
    const Range old{before, static_cast<uint32_t>(head),
                    static_cast<uint32_t>(oldSize - tail)};
    const Range now{&after, static_cast<uint32_t>(head),
                    static_cast<uint32_t>(after.size - tail)};
    detail::Alignment runs;
    if (old.size() == 1 && now.size() == 1)
      runs.push_back({0, 0, 1});
    else if (!old.empty() && !now.empty())
      runs = align(old, now, maxEdits);
    uint64_t kept = 0;
    for (const auto& run : runs) kept += run.size;
    if (compare_.exceeded()
        || uint64_t{old.size()} + now.size() - 2 * kept > maxEdits)
      return Change::Unsupported;
    runs.push_back({old.size(), now.size(), 0});
    auto i = old.begin;
    auto j = now.begin;
    for (const auto& run : runs) {
      for (; i < old.begin + run.before; ++i) {
        auto status = at(j, [&] { return remove(); });
        if (!status || *status == Change::Unsupported) return status;
      }
      for (; j < now.begin + run.after; ++j) {
        auto status = at(j, [&] { return add(after.get(j), i < oldSize); });
        if (!status || *status == Change::Unsupported) return status;
      }
      for (const auto end = i + run.size; i < end; ++i, ++j) {
        auto status =
            at(j, [&] { return change(before->get(i), after.get(j)); });
        if (!status || *status == Change::Unsupported) return status;
      }
    }
    return Change::Part;
  }

  // Part of a vector.
  struct Range {
    const Sequence* items;
    uint32_t begin;
    uint32_t end;
    [[nodiscard]] uint32_t size() const { return end - begin; }
    [[nodiscard]] bool empty() const { return begin == end; }
    [[nodiscard]] ReadResult operator[](uint32_t index) const {
      return items->get(begin + index);
    }
  };

  // Add an element. At the end, a put does the same as an insert and works
  // with older readers.
  Status add(const ReadResult& value, bool shifts) {
    const auto* object = std::get_if<Object>(&value.value);
    const auto table = object && !object->definition->is_struct();
    if (value.activeMember) {
      if (!table) return Change::Unsupported;
      path_.push_back(static_cast<uint32_t>(value.activeMember->value()));
    }
    auto status = [&]() -> Status {
      if (!table)
        return shifts ? putValue<wire::InsertT>(value, nullptr)
                      : putValue(value, nullptr);
      if (!target(shifts ? Operation::Insert : Operation::Put))
        return Change::Unsupported;
      return shifts ? replace<wire::InsertT>(*object) : replace(*object);
    }();
    if (value.activeMember) path_.pop_back();
    return status;
  }

  // Pair elements of two nonempty ranges by index within each. The result is
  // meaningless if it takes more than `maxEdits` operations.
  detail::Alignment align(const Range& before, const Range& after,
                          size_t maxEdits) {
    if (auto keyed = alignKeys(before, after, maxEdits))
      return std::move(*keyed);
    // Alignment counts a changed element as a deletion and an insertion.
    const auto shifts = static_cast<uint32_t>(2 * maxEdits);
    const auto element = before.items->type().element();
    const auto* object = elementObject(*before.items);
    if (object
            ? object->is_struct()
            : element != reflection::String && element != reflection::Union) {
      // Digests would take more memory than these elements. The number of
      // shifts bounds the work.
      Comparison values(SIZE_MAX);
      return detail::alignSequences(before.size(), after.size(), shifts,
                                    [&](uint32_t i, uint32_t j) {
                                      return values.equal(before[i], after[j]);
                                    });
    }
    const auto digests = [&](const Range& items) {
      std::vector<uint64_t> result;
      for (uint32_t i = 0; i < items.size() && !compare_.exceeded(); ++i)
        result.push_back(compare_.digest(items[i]));
      return result;
    };
    const auto a = digests(before);
    const auto b = digests(after);
    if (compare_.exceeded()) return {};
    return detail::alignSequences(
        before.size(), after.size(), shifts,
        [&](uint32_t i, uint32_t j) { return a[i] == b[j]; });
  }

  // The type of table or struct elements. Null for any others.
  const reflection::Object* elementObject(const Sequence& items) const {
    return items.type().element() == reflection::Obj
               ? objectOf(&schema_, &items.type())
               : nullptr;
  }

  // The field that orders the elements, if they have one that can be compared.
  const reflection::Field* keyField(const Sequence& items) const {
    const auto* type = elementObject(items);
    if (!type) return nullptr;
    for (const auto* field : *type->fields())
      if (field->key())
        return field->type()->base_type() == reflection::Array ? nullptr
                                                               : field;
    return nullptr;
  }

  // Pair elements with equal keys. Duplicates pair in order. Nothing if
  // either range has no key or is out of order. Stops after `maxEdits`
  // elements without a partner.
  std::optional<detail::Alignment> alignKeys(const Range& before,
                                             const Range& after,
                                             size_t maxEdits) {
    const auto* field = keyField(*before.items);
    if (!field) return std::nullopt;
    const auto key = [&](const Range& items, uint32_t i) {
      return Reader::field(std::get<Object>(items[i].value), *field);
    };
    for (const auto* items : {&before, &after}) {
      auto previous = key(*items, 0);
      // Compare the first key with itself to find a missing key or a NaN.
      for (uint32_t i = 0; i < items->size(); ++i) {
        const auto next = key(*items, i);
        const auto* text = std::get_if<std::string_view>(&next.value);
        if (!compare_.charge(text ? text->size() + 1 : 1))
          return detail::Alignment{};
        if (!ordered(previous, next)) return std::nullopt;
        previous = next;
      }
    }
    detail::Alignment runs;
    uint32_t i = 0;
    uint32_t j = 0;
    uint32_t alone = 0;
    while (i < before.size() && j < after.size() && alone <= maxEdits) {
      const auto a = key(before, i);
      const auto b = key(after, j);
      const auto notAfter = ordered(a, b);
      const auto notBefore = ordered(b, a);
      if (notAfter && notBefore)
        detail::addRun(runs, {i, j, 1});
      else
        ++alone;
      if (notAfter) ++i;
      if (notBefore) ++j;
    }
    return runs;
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
    if (a.value.index() != b.value.index()) return false;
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
    // A schema can leave a string key optional. A missing one has no order.
    if (a.value.index() != b.value.index()
        || std::holds_alternative<std::monostate>(a.value))
      return false;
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
  ByElement byElement_ = ByElement::All;
  bool triedElements_ = false;
  // Set while a vector may use the whole allowance.
  bool forced_ = false;
  bool insideVector_ = false;
  uint32_t elementEdits_ = kMaxTotalElementEdits;
  size_t payloadLeft_ = 0;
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
