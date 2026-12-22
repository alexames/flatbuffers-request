#include <algorithm>
#include <cmath>
#include <cstdint>
#include <variant>

#include "ReflectionLayout.hpp"
#include "TableCopy.hpp"
#include "flatbuffers/flexbuffers.h"

namespace fbrequest::detail {
using namespace fbrequest::layout;
using flatbuffers::Offset;
using flatbuffers::Vector;
using flatbuffers::Verifier;
namespace {
struct Verification {
  Verifier& verifier;
  const reflection::Schema* schema;
  VectorLimit limit;
  OutputChecks& output;
  // The table at the corresponding original field/index/union member in the
  // verified input.
  const Table* source = nullptr;

  bool unchanged = false;
  // Outer fields can be read directly by the editor. Embedded fields are
  // verified relative to their own root and copied as opaque bytes.
  uintptr_t origin = 0;
  const IndexChanges* changes = nullptr;
  const IndexChanges* child(uint32_t field) const {
    return changes ? changes->child(field) : nullptr;
  }
  Verification withSource(const Table* table,
                          const IndexChanges* nested) const {
    return {verifier, schema, limit, output, table, unchanged, origin, nested};
  }
};

// The verifier checks offsets relative to the buffer. Also check actual
// addresses before reading them. Over-aligned structs are read by member,
// so only their relative layout needs alignment beyond the widest scalar.
bool aligned(const void* address, size_t alignment, uintptr_t origin = 0) {
  return (reinterpret_cast<uintptr_t>(address) - origin)
             % std::min(alignment, sizeof(flatbuffers::largest_scalar_t))
         == 0;
}

bool verifyObject(const Verification& check,
                  const reflection::Object* objectDef, const Table* table);

bool verifyField(const Verification& check, const reflection::Object* objectDef,
                 const Table* table, const reflection::Field* fieldDef);

// Whether `value`, a union value the verifier has reached through a checked
// offset, is the member `member` declares.
bool verifyUnionValue(const Verification& check, int32_t enumIndex,
                      uint32_t member, const uint8_t* value) {
  const auto& [verifier, schema, limit, output, source, unchanged, origin,
               changes] = check;
  if (member == 0) {
    // As FlatBuffers' own verifier, which reads nothing stored under NONE.
    // copiesFaithfully refuses to copy one.
    return true;
  }
  const auto* memberType = unionMemberType(schema, enumIndex, member);
  if (memberType == nullptr) {
    return false;
  }
  switch (memberType->base_type()) {
    case reflection::Obj: {
      const auto* memberDef = objectOf(schema, memberType);
      if (memberDef->is_struct()) {
        return aligned(value, memberDef->minalign(), origin)
               && verifier.VerifyFieldStruct(value, 0, memberDef->bytesize(),
                                             memberDef->minalign());
      }
      return verifyObject(check, memberDef,
                          reinterpret_cast<const Table*>(value));
    }
    case reflection::String:
      return verifier.VerifyString(reinterpret_cast<const String*>(value));
    default:
      return false;
  }
}

// Whether the field at vtable offset `field` of `table`, of `size` bytes and
// `alignment`, lies within the buffer; true where it is not stored.
bool verifyInline(const Verification& check, const Table* table,
                  flatbuffers::voffset_t field, size_t size, size_t alignment) {
  const auto fieldOffset = table->GetOptionalFieldOffset(field);
  const auto* base = reinterpret_cast<const uint8_t*>(table);
  return fieldOffset == 0
         or (check.verifier.VerifyFieldStruct(base, fieldOffset, size,
                                              alignment)
             and aligned(base + fieldOffset, alignment, check.origin));
}

// Inspect keys only after the vector and all of its elements verify. The
// caller supplies table addresses or the start of each inline struct.
using Key =
    std::variant<std::monostate, int64_t, uint64_t, double, std::string_view>;

bool keysOrdered(const reflection::Object* object, const uint8_t* vector,
                 const uint8_t* original, bool wideLength,
                 const auto& element) {
  for (const auto* field : *object->fields()) {
    if (!field->key()) continue;
    const auto kind = field->type()->base_type();
    const auto count = vectorLength(vector, wideLength);
    const auto read = [&](const uint8_t* address) -> Key {
      const auto* table = object->is_struct()
                              ? nullptr
                              : reinterpret_cast<const Table*>(address);
      const auto* data = table ? table->GetAddressOf(field->offset())
                               : address + field->offset();
      if (kind == reflection::String) {
        if (!table || !data) return {};
        return storedString(table, field)->string_view();
      } else if (flatbuffers::IsFloat(kind)) {
        auto value = data ? flatbuffers::GetAnyValueF(kind, data)
                          : field->default_real();
        if (kind == reflection::Float) value = static_cast<float>(value);
        return value;
      } else {
        const auto value = data ? flatbuffers::GetAnyValueI(kind, data)
                                : field->default_integer();
        if (kind == reflection::ULong) return static_cast<uint64_t>(value);
        if (kind == reflection::Bool) return int64_t{value != 0};
        return value;
      }
    };
    Key previous;
    for (uint64_t i = 0; i < count; ++i) {
      const auto key = read(element(vector, i));
      const auto* real = std::get_if<double>(&key);
      const auto* text = std::get_if<std::string_view>(&key);
      // Generated C++ string lookup compares C strings. NaN has no order.
      if (std::holds_alternative<std::monostate>(key) || (i && key < previous)
          || (real && std::isnan(*real))
          || (text && text->find('\0') != std::string_view::npos)) {
        // Removing elements cannot introduce an inversion. Accept the
        // original sequence or any subsequence, without sorting the input.
        if (!original) return false;
        const auto length = vectorLength(original, wideLength);
        uint64_t next = 0;
        for (uint64_t j = 0; j < count; ++j) {
          const auto now = read(element(vector, j));
          for (;;) {
            if (next == length) return false;
            const auto old = read(element(original, next++));
            if (now == old) break;
            const auto* a = std::get_if<double>(&now);
            const auto* b = std::get_if<double>(&old);
            if (a && b && std::isnan(*a) && std::isnan(*b)) break;
          }
        }
        return true;
      }
      previous = key;
    }
  }
  return true;
}

enum class RootKind { Input, Output, Embedded };

// Each byte vector needs its own bounds and alignment origin. Share the
// table count and recursion budget across all these verifier instances.
bool verifyRoot(const reflection::Schema* schema,
                const reflection::Object* root, std::span<const uint8_t> bytes,
                VectorLimit limit, OutputChecks& checks, RootKind kind);

const reflection::Object* nestedRoot(const reflection::Schema& schema,
                                     const reflection::Object& owner,
                                     const flatbuffers::String& name) {
  // Resolve relative names in the owning namespace and its parents.
  auto scope = owner.name()->string_view();
  while (scope.contains('.')) {
    scope = scope.substr(0, scope.rfind('.'));
    const auto qualified = std::string(scope) + "." + name.str();
    if (auto* match = schema.objects()->LookupByKey(qualified.c_str()))
      return match;
  }
  return schema.objects()->LookupByKey(name.c_str());
}

bool verifyVector(const Verification& check,
                  const reflection::Object* objectDef, const Table* table,
                  const reflection::Field* fieldDef) {
  const auto& [verifier, schema, limit, output, source, unchanged, origin,
               changes] = check;
  const auto* type = fieldDef->type();
  const auto* vector = storedVector(table, fieldDef);
  const auto wideLength = hasWideLength(fieldDef);
  if (wideLength && !aligned(vector, sizeof(uint64_t), origin)) return false;
  const auto lengthChecked = wideLength
                                 ? verifier.VerifyVectorOrString<uint64_t>(
                                       vector, elementSize(schema, type))
                                 : verifier.VerifyVectorOrString<uint32_t>(
                                       vector, elementSize(schema, type));
  if (not lengthChecked) {
    return false;
  }
  const auto count = vectorLength(vector, wideLength);
  if (!limit.charge(count, elementSize(schema, type))) return false;
  const auto* original = source ? storedVector(source, fieldDef) : nullptr;
  if (hasInlineElements(schema, type)) {
    const flatbuffers::voffset_t header =
        wideLength ? sizeof(uint64_t) : sizeof(uint32_t);
    if (type->element() == reflection::UByte && fieldDef->attributes()) {
      const auto* data = vector + header;
      bool present = false;
      const auto* name = attributeValue(fieldDef, "nested_flatbuffer", present);
      if (present) {
        const auto* root =
            name ? nestedRoot(*schema, *objectDef, *name) : nullptr;
        // The outer byte vector has already charged its entire contents.
        return root
               && verifyRoot(schema, root, {data, static_cast<size_t>(count)},
                             {}, output, RootKind::Embedded);
      }
      attributeValue(fieldDef, "flexbuffer", present);
      // Embedded fields follow the library's untracked verification.
      // A tracker alone can accept cycles and charge shared siblings
      // against the nesting limit.
      if (present)
        return flexbuffers::VerifyBuffer(data, static_cast<size_t>(count));
    }
    if (!count) return true;
    const auto alignment =
        type->element() == reflection::Obj
            ? static_cast<size_t>(objectOf(schema, type)->minalign())
            : GetTypeSize(type->element());
    if (!aligned(vector + header, alignment, origin)
        || !verifier.VerifyFieldStruct(vector, header, 0, alignment))
      return false;
    if (!unchanged && type->element() == reflection::Obj) {
      const auto stride = elementSize(schema, type);
      if (!keysOrdered(objectOf(schema, type), vector, original, wideLength,
                       [&](const uint8_t* base, uint64_t i) {
                         return base + header + i * stride;
                       }))
        output.unordered = true;
    }
    return true;
  }
  if (isWideOffsetField(fieldDef)) {
    // FlatBuffers stores no offsets in a vector held through a 64-bit
    // offset; nothing here says how wide they would be.
    return false;
  }
  const auto* offsets = reinterpret_cast<const Vector<Offset<Table>>*>(vector);
  const auto* oldOffsets =
      reinterpret_cast<const Vector<Offset<Table>>*>(original);
  const auto* edits = check.child(fieldDef->offset());
  // Map all elements at once after many shifts. One original() call per
  // element is O(length * shifts), but cheaper than the bulk map's
  // allocations when only a few shifts were recorded.
  constexpr size_t kPerElementShifts = 16;
  const bool shifted =
      oldOffsets && edits && edits->shifts.size() > kPerElementShifts;
  const auto originals = shifted ? edits->currentOriginals(offsets->size())
                                 : std::vector<uint32_t>{};
  const auto oldElement = [&](uoffset_t i,
                              const Vector<uint8_t>* tags = nullptr,
                              uint8_t tag = 0) {
    // A vector with no source has nothing to map. Its elements are still
    // verified, with key order checked, as new data.
    if (!oldOffsets) return check.withSource(nullptr, nullptr);
    std::optional<uint32_t> index = i;
    if (shifted && originals.size() == offsets->size())
      index = originals[i] == IndexChanges::kInserted
                  ? std::nullopt
                  : std::optional<uint32_t>{originals[i]};
    else if (edits)
      index = edits->original(i);
    if (!index || *index >= oldOffsets->size()
        || (type->element() == reflection::Union
            && (!tags || *index >= tags->size() || tags->Get(*index) != tag)))
      return check.withSource(nullptr, nullptr);
    const auto* child = edits ? edits->child(*index) : nullptr;
    if (child && tags) child = child->child(tag);
    return check.withSource(oldOffsets->Get(*index), child);
  };
  switch (type->element()) {
    case reflection::String:
      for (uoffset_t i = 0; i < offsets->size(); i++) {
        if (not verifier.VerifyString(
                reinterpret_cast<const String*>(offsets->Get(i)))) {
          return false;
        }
      }
      return true;
    case reflection::Obj:
      for (uoffset_t i = 0; i < offsets->size(); i++) {
        if (not verifyObject(oldElement(i), objectOf(schema, type),
                             offsets->Get(i))) {
          return false;
        }
      }
      if (!unchanged
          && !keysOrdered(objectOf(schema, type), vector, original, false,
                          [](const uint8_t* base, uint64_t i) {
                            const auto* entries =
                                reinterpret_cast<const Vector<Offset<Table>>*>(
                                    base);
                            return reinterpret_cast<const uint8_t*>(
                                entries->Get(static_cast<uoffset_t>(i)));
                          }))
        output.unordered = true;
      return true;
    case reflection::Union: {
      // The discriminants are read here, before the field loop may reach
      // them, so verify them first. Charge their bytes only in the
      // normal field walk.
      const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
      if (typeFieldDef == nullptr or not isDiscriminant(typeFieldDef)
          or not table->CheckField(typeFieldDef->offset())
          or not verifyField(
              {verifier, schema, {}, output, nullptr, true, origin}, objectDef,
              table, typeFieldDef)) {
        return false;
      }
      const auto* types =
          table->GetPointer<const Vector<uint8_t>*>(typeFieldDef->offset());
      if (types->size() != offsets->size()) {
        return false;
      }
      const auto* oldTypes = original
                                 ? source->GetPointer<const Vector<uint8_t>*>(
                                       typeFieldDef->offset())
                                 : nullptr;
      for (uoffset_t i = 0; i < offsets->size(); i++) {
        if (not verifyUnionValue(
                oldElement(i, oldTypes, types->Get(i)), type->index(),
                types->Get(i),
                reinterpret_cast<const uint8_t*>(offsets->Get(i)))) {
          return false;
        }
      }
      return true;
    }
    default:
      return false;
  }
}

bool verifyField(const Verification& check, const reflection::Object* objectDef,
                 const Table* table, const reflection::Field* fieldDef) {
  const auto& [verifier, schema, limit, output, source, unchanged, origin,
               changes] = check;
  const auto* type = fieldDef->type();
  const auto baseType = type->base_type();
  const auto field = fieldDef->offset();
  if (fieldDef->required() and not table->CheckField(field)) return false;
  if (IsScalar(baseType)) {
    return verifyInline(check, table, field, GetTypeSize(baseType),
                        GetTypeSize(baseType));
  }
  if (baseType == reflection::Obj and objectOf(schema, type)->is_struct()) {
    const auto* structDef = objectOf(schema, type);
    return verifyInline(check, table, field, structDef->bytesize(),
                        structDef->minalign());
  }
  if (not table->CheckField(field)) {
    return true;
  }
  // VerifyOffset reads the offset itself, so check alignment first.
  if (isWideOffsetField(fieldDef)
      && !verifyInline(check, table, field, sizeof(uoffset64_t),
                       sizeof(uoffset64_t)))
    return false;
  const auto offsetChecked =
      isWideOffsetField(fieldDef)
          ? table->VerifyOffset<uoffset64_t>(verifier, field)
          : table->VerifyOffset<uoffset_t>(verifier, field);
  if (not offsetChecked) {
    return false;
  }
  switch (baseType) {
    case reflection::String:
      return verifier.VerifyString(storedString(table, fieldDef));
    case reflection::Obj:
      return verifyObject(
          check.withSource(
              source ? source->GetPointer<const Table*>(field) : nullptr,
              check.child(field)),
          objectOf(schema, type), table->GetPointer<const Table*>(field));
    case reflection::Union: {
      const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
      if (typeFieldDef == nullptr or isWideOffsetField(fieldDef)
          or typeFieldDef->type()->base_type() != reflection::UType
          or not verifyField(check, objectDef, table, typeFieldDef)) {
        return false;
      }
      const auto tag = table->GetField<uint8_t>(typeFieldDef->offset(), 0);
      const bool same =
          source && source->GetField<uint8_t>(typeFieldDef->offset(), 0) == tag;
      return verifyUnionValue(
          check.withSource(
              same ? source->GetPointer<const Table*>(field) : nullptr,
              check.child(field) ? check.child(field)->child(tag) : nullptr),
          type->index(), tag, table->GetPointer<const uint8_t*>(field));
    }
    case reflection::Vector:
    case reflection::Vector64:
      return verifyVector(check, objectDef, table, fieldDef);
    default:
      return false;
  }
}

bool verifyObject(const Verification& check,
                  const reflection::Object* objectDef, const Table* table) {
  const auto& [verifier, schema, limit, output, source, unchanged, origin,
               changes] = check;
  ++output.depth;
  ++output.tables;
  if (output.exceeded()) return false;
  if (objectDef->is_struct() or not table->VerifyTableStart(verifier)) {
    return false;
  }
  for (const auto* fieldDef : *objectDef->fields()) {
    if (not verifyField(check, objectDef, table, fieldDef)) {
      return false;
    }
  }
  --output.depth;
  return verifier.EndTable();
}

bool verifyRoot(const reflection::Schema* schema,
                const reflection::Object* objectDef,
                std::span<const uint8_t> bytes, VectorLimit limit,
                OutputChecks& checks, RootKind kind) {
  if (bytes.size() < sizeof(uoffset_t)
      || !aligned(bytes.data(), sizeof(uoffset_t))
      or bytes.size() >= FLATBUFFERS_MAX_BUFFER_SIZE) {
    return false;
  }
  auto verifier = Verifier(bytes.data(), bytes.size());
  if (verifier.VerifyOffset<uoffset_t>(0) == 0) {
    return false;
  }
  return verifyObject(
      {verifier, schema, limit, checks,
       kind == RootKind::Output ? checks.source : nullptr,
       kind != RootKind::Output,
       kind == RootKind::Embedded ? reinterpret_cast<uintptr_t>(bytes.data())
                                  : 0,
       kind == RootKind::Output ? checks.changes : nullptr},
      objectDef, flatbuffers::GetAnyRoot(bytes.data()));
}

}  // namespace

#ifdef FBREQUEST_MEASURE_VERIFICATION
thread_local size_t verificationPasses = 0;
#endif

bool verifyTableStructure(const reflection::Schema* schema,
                          const reflection::Object* objectDef,
                          std::span<const uint8_t> bytes, VectorLimit limit,
                          OutputChecks* output) {
#ifdef FBREQUEST_MEASURE_VERIFICATION
  ++fbrequest::detail::verificationPasses;
#endif
  OutputChecks local{nullptr, nullptr};
  return verifyRoot(schema, objectDef, bytes, limit, output ? *output : local,
                    output ? RootKind::Output : RootKind::Input);
}

bool verifyTableBuffer(const reflection::Schema* schema,
                       const reflection::Object* objectDef,
                       std::span<const uint8_t> bytes, VectorLimit limit) {
  return verifyTableStructure(schema, objectDef, bytes, limit)
         and copiesFaithfully(schema, objectDef,
                              flatbuffers::GetAnyRoot(bytes.data()));
}

}  // namespace fbrequest::detail
