#include <algorithm>
#include <cstdint>

#include "ReflectionLayout.hpp"
#include "TableCopy.hpp"

using namespace fbrequest::layout;
using flatbuffers::Offset;
using flatbuffers::Vector;
using flatbuffers::Verifier;
namespace {
// Verifier exposes only a boolean. Track its table visits when a checked
// output needs to distinguish a complexity limit from a layout failure.
struct Complexity {
  uoffset_t depth = 0;
  uoffset_t tables = 0;
  bool exceeded() const {
    constexpr Verifier::Options defaults{};
    return depth > defaults.max_depth || tables > defaults.max_tables;
  }
};

struct Verification {
  Verifier& verifier;
  const reflection::Schema* schema;
  VectorLimit limit;
  Complexity* complexity;
};

// The verifier checks offsets relative to the buffer. Also check actual
// addresses before reading them. Over-aligned structs are read by member,
// so only their relative layout needs alignment beyond the widest scalar.
bool aligned(const void* address, size_t alignment) {
  return reinterpret_cast<uintptr_t>(address)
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
  const auto& [verifier, schema, limit, complexity] = check;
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
        return aligned(value, memberDef->minalign())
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
bool verifyInline(const Verifier& verifier, const Table* table,
                  flatbuffers::voffset_t field, size_t size, size_t alignment) {
  const auto fieldOffset = table->GetOptionalFieldOffset(field);
  const auto* base = reinterpret_cast<const uint8_t*>(table);
  return fieldOffset == 0
         or (verifier.VerifyFieldStruct(base, fieldOffset, size, alignment)
             and aligned(base + fieldOffset, alignment));
}

bool verifyVector(const Verification& check,
                  const reflection::Object* objectDef, const Table* table,
                  const reflection::Field* fieldDef) {
  const auto& [verifier, schema, limit, complexity] = check;
  const auto* type = fieldDef->type();
  const auto* vector = storedVector(table, fieldDef);
  const auto wideLength = hasWideLength(fieldDef);
  if (wideLength && !aligned(vector, sizeof(uint64_t))) return false;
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
  if (hasInlineElements(schema, type)) {
    if (!count) return true;
    const auto alignment =
        type->element() == reflection::Obj
            ? static_cast<size_t>(objectOf(schema, type)->minalign())
            : GetTypeSize(type->element());
    const flatbuffers::voffset_t header =
        wideLength ? sizeof(uint64_t) : sizeof(uint32_t);
    return aligned(vector + header, alignment)
           && verifier.VerifyFieldStruct(vector, header, 0, alignment);
  }
  if (isWideOffsetField(fieldDef)) {
    // FlatBuffers stores no offsets in a vector held through a 64-bit
    // offset; nothing here says how wide they would be.
    return false;
  }
  const auto* offsets = reinterpret_cast<const Vector<Offset<Table>>*>(vector);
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
        if (not verifyObject(check, objectOf(schema, type), offsets->Get(i))) {
          return false;
        }
      }
      return true;
    case reflection::Union: {
      // The discriminants are read here, before the field loop may reach
      // them, so verify them first. Charge their bytes only in the
      // normal field walk.
      const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
      if (typeFieldDef == nullptr or not isDiscriminant(typeFieldDef)
          or not table->CheckField(typeFieldDef->offset())
          or not verifyField({verifier, schema, {}}, objectDef, table,
                             typeFieldDef)) {
        return false;
      }
      const auto* types =
          table->GetPointer<const Vector<uint8_t>*>(typeFieldDef->offset());
      if (types->size() != offsets->size()) {
        return false;
      }
      for (uoffset_t i = 0; i < offsets->size(); i++) {
        if (not verifyUnionValue(
                check, type->index(), types->Get(i),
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
  const auto& [verifier, schema, limit, complexity] = check;
  const auto* type = fieldDef->type();
  const auto baseType = type->base_type();
  const auto field = fieldDef->offset();
  if (fieldDef->required() and not table->CheckField(field)) return false;
  if (IsScalar(baseType)) {
    return verifyInline(verifier, table, field, GetTypeSize(baseType),
                        GetTypeSize(baseType));
  }
  if (baseType == reflection::Obj and objectOf(schema, type)->is_struct()) {
    const auto* structDef = objectOf(schema, type);
    return verifyInline(verifier, table, field, structDef->bytesize(),
                        structDef->minalign());
  }
  if (not table->CheckField(field)) {
    return true;
  }
  // VerifyOffset reads the offset itself, so check alignment first.
  if (isWideOffsetField(fieldDef)
      && !verifyInline(verifier, table, field, sizeof(uoffset64_t),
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
      return verifyObject(check, objectOf(schema, type),
                          table->GetPointer<const Table*>(field));
    case reflection::Union: {
      const auto* typeFieldDef = discriminantField(objectDef, fieldDef);
      if (typeFieldDef == nullptr or isWideOffsetField(fieldDef)
          or typeFieldDef->type()->base_type() != reflection::UType
          or not verifyField(check, objectDef, table, typeFieldDef)) {
        return false;
      }
      return verifyUnionValue(
          check, type->index(),
          table->GetField<uint8_t>(typeFieldDef->offset(), 0),
          table->GetPointer<const uint8_t*>(field));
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
  const auto& [verifier, schema, limit, complexity] = check;
  if (complexity) {
    ++complexity->depth;
    ++complexity->tables;
    if (complexity->exceeded()) return false;
  }
  if (objectDef->is_struct() or not table->VerifyTableStart(verifier)) {
    return false;
  }
  for (const auto* fieldDef : *objectDef->fields()) {
    if (not verifyField(check, objectDef, table, fieldDef)) {
      return false;
    }
  }
  if (complexity) --complexity->depth;
  return verifier.EndTable();
}

}  // namespace

bool verifyTableStructure(const reflection::Schema* schema,
                          const reflection::Object* objectDef,
                          std::span<const uint8_t> bytes, VectorLimit limit,
                          bool* exhausted) {
  if (exhausted) *exhausted = false;
  if (bytes.size() < sizeof(uoffset_t)
      || !aligned(bytes.data(), sizeof(uoffset_t))
      or bytes.size() >= FLATBUFFERS_MAX_BUFFER_SIZE) {
    return false;
  }
  auto verifier = Verifier(bytes.data(), bytes.size());
  if (verifier.VerifyOffset<uoffset_t>(0) == 0) {
    return false;
  }
  Complexity complexity;
  const bool valid =
      verifyObject({verifier, schema, limit, exhausted ? &complexity : nullptr},
                   objectDef, flatbuffers::GetAnyRoot(bytes.data()));
  if (exhausted) *exhausted = complexity.exceeded();
  return valid;
}

bool verifyTableBuffer(const reflection::Schema* schema,
                       const reflection::Object* objectDef,
                       std::span<const uint8_t> bytes, VectorLimit limit) {
  return verifyTableStructure(schema, objectDef, bytes, limit)
         and copiesFaithfully(schema, objectDef,
                              flatbuffers::GetAnyRoot(bytes.data()));
}
