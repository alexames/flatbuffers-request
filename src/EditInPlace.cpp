#include <algorithm>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "ApplyInternal.hpp"
#include "RequestApply.hpp"
#include "TableCopy.hpp"
#include "fbrequest/Edit.hpp"
#include "fbrequest/Inspect.hpp"
#include "flatbuffers/flexbuffers.h"

// Overwrite stored scalars and structs where they lie instead of rebuilding.
//
// A rebuild copies every reference separately, so a write through one path
// to a table that another reference also reaches changes only that path. A
// write in place would change both, so every table on a target's path must
// be referenced exactly once, and every write must land in bytes that no
// other stored object occupies. Anything else this pass does not
// handle (absent fields or parents, strings, tables, whole vectors, key
// fields, inserts and deletes) answers false before anything is written, and
// the caller rebuilds with edit.
namespace fbrequest {
namespace {
using flatbuffers::Table;
using flatbuffers::uoffset_t;

struct Write {
  size_t at;  // Byte offset into the document.
  std::vector<uint8_t> bytes;
};

class InPlacePlan {
 public:
  InPlacePlan(const reflection::Schema& schema, std::span<const uint8_t> doc)
      : schema_(schema), doc_(doc) {}

  std::optional<Error> failure;

  // Resolve every put of `operation`, whose path continues `prefix`.
  bool add(Operation operation, const void* data,
           std::vector<uint32_t>& prefix) {
    const auto node = detail::decodeOperation(operation, data);
    if (!node.offsets || node.missingPayload) return false;
    const auto mark = prefix.size();
    prefix.insert(prefix.end(), node.offsets->begin(), node.offsets->end());
    bool ok = false;
    if (operation == Operation::Patch) {
      const auto* types = node.patch->updates_type();
      const auto* updates = node.patch->updates();
      ok = types && updates && types->size() == updates->size();
      for (uoffset_t i = 0; ok && i < updates->size(); ++i) {
        ok = add(types->Get(i), updates->Get(i), prefix);
        if (failure) failure->operations.insert(failure->operations.begin(), i);
      }
    } else if (operation == Operation::Put) {
      const auto* payload = static_cast<const wire::Put*>(data)->payload();
      ok = payload && put(prefix, {payload->data(), payload->size()});
    }
    prefix.resize(mark);
    return ok;
  }

  // Whether each write lands in bytes that only its own target occupies.
  // Every table on a target's path must have exactly one reference,
  // counting the root's own. A verified buffer can still overlap objects,
  // so each write must also fall inside exactly one stored footprint: a
  // table's vtable offset or vtable, a field's slot, or a string or vector
  // body. A shared vector has one footprint per reference. Its target's own
  // footprint always contains a write, so one hit means no other object
  // overlaps it. Slots only point forward from their table, so the root
  // offset and file identifier need no footprint: a slot over them would
  // also overlap the root table's vtable offset.
  bool independent() const {
    auto tables = tables_;
    std::ranges::sort(tables);
    tables.erase(std::unique(tables.begin(), tables.end()), tables.end());
    std::vector<uint32_t> references(tables.size());
    const auto count = [&](const void* target) {
      const auto found = std::ranges::lower_bound(tables, target);
      if (found != tables.end() && *found == target)
        ++references[static_cast<size_t>(found - tables.begin())];
    };
    // Writes by position, so a footprint finds those it overlaps by a
    // binary search; a write overlaps it only if it starts within the
    // longest write's length before its end.
    std::vector<size_t> order(writes_.size());
    size_t longest = 0;
    for (size_t i = 0; i < order.size(); ++i) {
      order[i] = i;
      longest = std::max(longest, writes_[i].bytes.size());
    }
    std::ranges::sort(order, {}, [&](size_t i) { return writes_[i].at; });
    std::vector<uint32_t> hits(writes_.size());
    const auto footprint = [&](const void* at, size_t size) {
      const auto begin =
          static_cast<size_t>(static_cast<const uint8_t*>(at) - doc_.data());
      const auto end = begin + size;
      const auto from = begin >= longest ? begin - longest : 0;
      for (auto i = std::ranges::lower_bound(
               order, from, {}, [&](size_t w) { return writes_[w].at; });
           i != order.end() && writes_[*i].at < end; ++i) {
        const auto& write = writes_[*i];
        if (write.at + write.bytes.size() > begin) ++hits[*i];
      }
    };
    const auto vectorBody = [&](const uint8_t* vector,
                                const reflection::Field& field) {
      const bool wide = layout::hasWideLength(&field);
      const auto length = layout::vectorLength(vector, wide);
      footprint(vector,
                (wide ? sizeof(uint64_t) : sizeof(uoffset_t))
                    + static_cast<size_t>(length)
                          * layout::elementSize(&schema_, field.type()));
    };
    // Tables start 4-byte aligned, so one slot per word records the
    // definition a table was read through. A table read through two
    // definitions could hide fields only the second declares.
    std::vector<const reflection::Object*> visited(
        doc_.size() / sizeof(uoffset_t) + 1);
    bool consistent = true;
    std::vector<std::pair<const Table*, const reflection::Object*>> pending;
    const auto visit = [&](const Table* table, const reflection::Object* def) {
      count(table);
      const auto word =
          static_cast<size_t>(reinterpret_cast<const uint8_t*>(table)
                              - doc_.data())
          / sizeof(uoffset_t);
      if (visited[word]) {
        consistent = consistent && visited[word] == def;
        return;
      }
      visited[word] = def;
      pending.emplace_back(table, def);
    };
    const auto stringBody = [&](const void* string) {
      footprint(string, sizeof(uoffset_t)
                            + flatbuffers::ReadScalar<uoffset_t>(string) + 1);
    };
    const auto tableOf = [&](const reflection::Type* type) {
      const auto* def = type ? layout::objectOf(&schema_, type) : nullptr;
      return def && !def->is_struct() ? def : nullptr;
    };
    visit(flatbuffers::GetAnyRoot(doc_.data()), schema_.root_table());
    while (!pending.empty()) {
      const auto [table, object] = pending.back();
      pending.pop_back();
      // A rebuild refuses what it cannot copy, such as fields a newer schema
      // declares, so a write in place leaves those documents to it.
      if (!detail::copiesFaithfully(&schema_, object, table, nullptr, false))
        return false;
      const auto* base = reinterpret_cast<const uint8_t*>(table);
      const auto* vtable = table->GetVTable();
      footprint(base, sizeof(flatbuffers::soffset_t));
      footprint(vtable,
                flatbuffers::ReadScalar<flatbuffers::voffset_t>(vtable));
      for (const auto* field : *object->fields()) {
        const auto* at = table->GetAddressOf(field->offset());
        if (!at) continue;
        // A rebuild writes a discriminant only beside its value, so it drops
        // one stored alone, such as an empty vector of union types.
        if (layout::isDiscriminant(field)) {
          const auto* value = layout::discriminatedField(object, field);
          if (!value || !table->GetAddressOf(value->offset())) return false;
        }
        const auto* type = field->type();
        const auto kind = type->base_type();
        const auto* def = kind == reflection::Obj
                              ? layout::objectOf(&schema_, type)
                              : nullptr;
        footprint(at, flatbuffers::IsScalar(kind)
                          ? flatbuffers::GetTypeSize(kind)
                      : def && def->is_struct() ? def->bytesize()
                      : field->offset64()       ? sizeof(uint64_t)
                                                : sizeof(uoffset_t));
        switch (kind) {
          case reflection::Obj:
            if (!def->is_struct())
              visit(table->GetPointer<const Table*>(field->offset()), def);
            break;
          case reflection::String: {
            stringBody(layout::storedString(table, field));
            break;
          }
          case reflection::Union: {
            const auto* tag = layout::discriminantField(object, field);
            const auto* member =
                tag ? layout::unionMemberType(
                          &schema_, type->index(),
                          table->GetField<uint8_t>(tag->offset(), 0))
                    : nullptr;
            const auto* child =
                table->GetPointer<const Table*>(field->offset());
            if (const auto* def =
                    member && member->base_type() == reflection::Obj
                        ? tableOf(member)
                        : nullptr)
              visit(child, def);
            else if (member && member->base_type() == reflection::String)
              stringBody(child);
            else if (member && member->base_type() == reflection::Obj)
              footprint(child, layout::objectOf(&schema_, member)->bytesize());
            break;
          }
          case reflection::Vector:
          case reflection::Vector64: {
            const auto* vector = layout::storedVector(table, field);
            vectorBody(vector, *field);
            const auto element = type->element();
            const auto* elementTable =
                element == reflection::Obj ? tableOf(type) : nullptr;
            // Vectors of references only use 32-bit lengths and offsets.
            if ((!elementTable && element != reflection::String
                 && element != reflection::Union)
                || kind == reflection::Vector64)
              break;
            const auto length = flatbuffers::ReadScalar<uoffset_t>(vector);
            const auto* slots = vector + sizeof(uoffset_t);
            const flatbuffers::Vector<uint8_t>* tags = nullptr;
            if (element == reflection::Union)
              if (const auto* tagField =
                      layout::discriminantField(object, field))
                tags = table->GetPointer<const flatbuffers::Vector<uint8_t>*>(
                    tagField->offset());
            for (uoffset_t i = 0; i < length; ++i) {
              const auto* slot = slots + i * sizeof(uoffset_t);
              const auto* target =
                  slot + flatbuffers::ReadScalar<uoffset_t>(slot);
              if (elementTable) {
                visit(reinterpret_cast<const Table*>(target), elementTable);
                continue;
              }
              if (element == reflection::String) {
                stringBody(target);
                continue;
              }
              const auto* member =
                  tags && i < tags->size()
                      ? layout::unionMemberType(&schema_, type->index(),
                                                tags->Get(i))
                      : nullptr;
              if (member && member->base_type() == reflection::String)
                stringBody(target);
              if (!member || member->base_type() != reflection::Obj) continue;
              if (const auto* def = tableOf(member))
                visit(reinterpret_cast<const Table*>(target), def);
              else
                footprint(target,
                          layout::objectOf(&schema_, member)->bytesize());
            }
            break;
          }
          default:
            break;
        }
      }
    }
    return consistent
           && std::ranges::all_of(hits, [](uint32_t n) { return n == 1; })
           && std::ranges::all_of(references,
                                  [](uint32_t n) { return n == 1; });
  }

  const std::vector<Write>& writes() const { return writes_; }

 private:
  // The bytes at `at`, with the writes planned so far applied, so a later
  // put in a patch sees an earlier one as sequential execution does.
  std::vector<uint8_t> current(const uint8_t* at, size_t size) const {
    const auto offset = static_cast<size_t>(at - doc_.data());
    std::vector<uint8_t> bytes(at, at + size);
    for (const auto& write : writes_) {
      const auto begin = std::max(offset, write.at);
      const auto end = std::min(offset + size, write.at + write.bytes.size());
      if (begin < end)
        std::memcpy(bytes.data() + (begin - offset),
                    write.bytes.data() + (begin - write.at), end - begin);
    }
    return bytes;
  }

  bool plan(const uint8_t* at, std::vector<uint8_t> bytes) {
    writes_.push_back(
        {static_cast<size_t>(at - doc_.data()), std::move(bytes)});
    return true;
  }

  bool scalar(const uint8_t* at, const reflection::Type* type, bool element,
              flexbuffers::Reference value) {
    if (!detail::payloadFits(&schema_, type, element, value)) return false;
    const auto kind = element ? type->element() : type->base_type();
    const auto bytes = detail::scalarBytes(value, kind);
    const auto size = flatbuffers::GetTypeSize(kind);
    return plan(at, {bytes.begin(), bytes.begin() + size});
  }

  // Bytes another schema or FlexBuffers reads stay as they were, since a
  // rebuild verifies them again.
  static bool embedsBytes(const reflection::Field& field) {
    bool present = false;
    layout::attributeValue(&field, "nested_flatbuffer", present);
    if (!present) layout::attributeValue(&field, "flexbuffer", present);
    return present;
  }

  // A key decides an element's place in a sorted vector, which a write in
  // place cannot move it from.
  static bool writesKey(const reflection::Object& def,
                        std::span<const uint32_t> path) {
    if (path.empty()) {
      for (const auto* field : *def.fields())
        if (field->key()) return true;
      return false;
    }
    const auto* field = layout::fieldAtOffset(&def, path.front());
    return !field || field->key();
  }

  bool structWrite(const uint8_t* at, const reflection::Object& def,
                   std::span<const uint32_t> path, flexbuffers::Reference value,
                   bool element) {
    if (writesKey(def, path)) return false;
    auto image = current(at, def.bytesize());
    const bool written = detail::writeStructPayload(
        &schema_, &def, image, path, value,
        element ? detail::StructWrite::Element : detail::StructWrite::Field);
    return written && plan(at, std::move(image));
  }

  bool put(std::span<const uint32_t> path, std::span<const uint8_t> raw) {
    // Read the payload only once the target is known to be a scalar or a
    // struct, which take FlexBuffers. A table replacement holds a FlatBuffer,
    // and the request envelope does not verify either.
    std::vector<detail::PayloadWord> storage;
    const auto value = [&]() -> std::optional<flexbuffers::Reference> {
      auto root = detail::verifiedFlex(detail::alignPayload(raw, storage));
      if (root) return *root;
      // Preserve fallback for undecodable bytes. Once a map is decoded,
      // mismatched counts are a malformed write, never a partial update.
      if (root.error() == detail::FlexFailure::MapSize)
        failure = detail::applicationError(ApplyOutcome::Refused);
      return std::nullopt;
    };
    const auto* table = flatbuffers::GetAnyRoot(doc_.data());
    const auto* object = schema_.root_table();
    tables_.push_back(reinterpret_cast<const uint8_t*>(table));
    while (!path.empty()) {
      const auto* field = layout::fieldAtOffset(object, path.front());
      // Validation already refused undeclared fields and discriminants.
      if (field->deprecated()) return false;
      path = path.subspan(1);
      const auto* type = field->type();
      const auto kind = type->base_type();
      if (flatbuffers::IsScalar(kind)) {
        const auto* at = table->GetAddressOf(field->offset());
        if (!path.empty() || !at || field->key()) return false;
        const auto stored = value();
        return stored && scalar(at, type, false, *stored);
      }
      if (kind == reflection::Obj) {
        const auto* def = layout::objectOf(&schema_, type);
        if (def->is_struct()) {
          const auto* at = table->GetStruct<const uint8_t*>(field->offset());
          if (!at) return false;
          const auto stored = value();
          return stored && structWrite(at, *def, path, *stored, false);
        }
        table = table->GetPointer<const Table*>(field->offset());
        if (!table) return false;
        tables_.push_back(reinterpret_cast<const uint8_t*>(table));
        object = def;
        continue;
      }
      if (kind == reflection::Union) {
        const auto* tag = layout::discriminantField(object, field);
        const auto* child = table->GetPointer<const Table*>(field->offset());
        if (path.empty() || !tag || !child
            || table->GetField<uint8_t>(tag->offset(), 0) != path.front())
          return false;
        const auto* member =
            layout::unionMemberType(&schema_, type->index(), path.front());
        if (!member || member->base_type() != reflection::Obj) return false;
        object = layout::objectOf(&schema_, member);
        if (object->is_struct()) return false;
        table = child;
        tables_.push_back(reinterpret_cast<const uint8_t*>(table));
        path = path.subspan(1);
        continue;
      }
      if (kind != reflection::Vector || field->offset64() || path.empty())
        return false;
      const auto* vector = layout::storedVector(table, field);
      if (!vector) return false;
      if (embedsBytes(*field)) return false;
      const auto index = path.front();
      path = path.subspan(1);
      if (index >= flatbuffers::ReadScalar<uoffset_t>(vector)) return false;
      const auto* slots = vector + sizeof(uoffset_t);
      const auto element = type->element();
      if (flatbuffers::IsScalar(element)) {
        const auto size = flatbuffers::GetTypeSize(element);
        if (!path.empty()) return false;
        const auto stored = value();
        return stored && scalar(slots + index * size, type, true, *stored);
      }
      if (element != reflection::Obj) return false;
      const auto* def = layout::objectOf(&schema_, type);
      if (def->is_struct()) {
        const auto stored = value();
        return stored
               && structWrite(slots + size_t{index} * def->bytesize(), *def,
                              path, *stored, true);
      }
      const auto* slot = slots + size_t{index} * sizeof(uoffset_t);
      table = reinterpret_cast<const Table*>(
          slot + flatbuffers::ReadScalar<uoffset_t>(slot));
      tables_.push_back(reinterpret_cast<const uint8_t*>(table));
      object = def;
    }
    return false;  // A path ending at a table replaces it.
  }

  const reflection::Schema& schema_;
  std::span<const uint8_t> doc_;
  std::vector<Write> writes_;
  std::vector<const uint8_t*> tables_;
};
}  // namespace

std::expected<bool, Error> editInPlace(const reflection::Schema& schema,
                                       std::span<uint8_t> document,
                                       RequestView request,
                                       const Limits& limits) {
  // Check in the order a checked edit does, with the same error context.
  const std::span<const uint8_t> bytes(document.data(), document.size());
  auto view = DocumentView::fromBytes(schema, bytes);
  if (!view) return std::unexpected(std::move(view.error()));
  if (auto check = detail::checkRequestLimits(schema, request, limits); !check)
    return std::unexpected(std::move(check.error()));
  if (std::optional<Error> invalid;
      !detail::wellFormed(&schema, schema.root_table(), request.operation(),
                          request.serialized().operation(),
                          detail::ValidationPhase::Application, &invalid)) {
    detail::locateError(schema, request, *invalid);
    return std::unexpected(std::move(*invalid));
  }
  InPlacePlan plan(schema, bytes);
  std::vector<uint32_t> prefix;
  if (!plan.add(request.operation(), request.serialized().operation(),
                prefix)) {
    if (!plan.failure) return false;
    detail::locateError(schema, request, *plan.failure);
    return std::unexpected(std::move(*plan.failure));
  }
  if (!plan.independent()) return false;
  for (const auto& write : plan.writes())
    std::memcpy(document.data() + write.at, write.bytes.data(),
                write.bytes.size());
  return true;
}
}  // namespace fbrequest
