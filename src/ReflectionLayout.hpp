#pragma once
#include <array>
#include <string>
#include <string_view>

#include "flatbuffers/reflection.h"

namespace fbrequest::layout {
using flatbuffers::GetTypeSize;
using flatbuffers::IsScalar;
using flatbuffers::ReadScalar;
using flatbuffers::String;
using flatbuffers::Table;
using flatbuffers::uoffset64_t;
using flatbuffers::uoffset_t;

inline const flatbuffers::String* attributeValue(
    const reflection::Field* fieldDef, std::string_view key, bool& present) {
  present = false;
  if (fieldDef->attributes() == nullptr) {
    return nullptr;
  }
  for (const auto* attribute : *fieldDef->attributes()) {
    if (attribute->key() != nullptr
        and attribute->key()->string_view() == key) {
      present = true;
      return attribute->value();
    }
  }
  return nullptr;
}

// The discriminant field FlatBuffers pairs with the union, or vector of
// unions, `fieldDef` names; null where `objectDef` declares none.
inline const reflection::Field* discriminantField(
    const reflection::Object* objectDef, const reflection::Field* fieldDef) {
  return objectDef->fields()->LookupByKey(
      (fieldDef->name()->str() + flatbuffers::UnionTypeFieldSuffix()).c_str());
}

// The union, or vector of unions, the discriminant field `typeFieldDef`
// belongs to; null where `objectDef` declares none.
inline const reflection::Field* discriminatedField(
    const reflection::Object* objectDef,
    const reflection::Field* typeFieldDef) {
  const auto name = typeFieldDef->name()->string_view();
  const auto suffix = std::string_view(flatbuffers::UnionTypeFieldSuffix());
  if (not name.ends_with(suffix)) {
    return nullptr;
  }
  return objectDef->fields()->LookupByKey(
      std::string(name.substr(0, name.size() - suffix.size())).c_str());
}

// Bounded per-operation index for repeated path steps. A hit must
// match both the borrowed object identity and the complete offset.
// An isolated lookup does not need an index or any allocation.
struct FieldIndex {
  struct Entry {
    const reflection::Object* object = nullptr;
    const reflection::Field* field = nullptr;
  };
  std::array<Entry, 16> entries{};
};

// The field of `objectDef` at vtable offset (or, in a struct, byte offset)
// `offset`, or null where it declares none.
inline const reflection::Field* fieldAtOffset(
    const reflection::Object* objectDef, uint32_t offset,
    FieldIndex* index = nullptr) {
  const auto* fields = objectDef->fields();
  FieldIndex::Entry* slot = nullptr;
  if (index && fields->size() >= 32) {
    slot = &index->entries[(offset / 2) % index->entries.size()];
    if (slot->object == objectDef && slot->field->offset() == offset)
      return slot->field;
  }
  // Fields are sorted by name. When declaration order agrees, the
  // vtable slot is also the field's position. Always check the hint.
  if (!objectDef->is_struct() && offset >= 4) {
    const auto pos = (offset - 4) / 2;
    if (pos < fields->size() && fields->Get(pos)->offset() == offset)
      return fields->Get(pos);
  }
  for (const auto* field : *fields) {
    if (field->offset() == offset) {
      if (slot) *slot = {objectDef, field};
      return field;
    }
  }
  return nullptr;
}

inline bool isDiscriminant(const reflection::Field* fieldDef) {
  const auto* type = fieldDef->type();
  return type->base_type() == reflection::UType
         or (type->base_type() == reflection::Vector
             and type->element() == reflection::UType);
}

// The type the member with discriminant `member` of the union whose enum
// `enumIndex` names holds, or null for NONE and for a discriminant the union
// does not declare. Compared untruncated, so a value past 8 bits is
// undeclared.
inline const reflection::Type* unionMemberType(const reflection::Schema* schema,
                                               int32_t enumIndex,
                                               uint32_t member) {
  if (member == 0 or enumIndex < 0
      or static_cast<uoffset_t>(enumIndex) >= schema->enums()->size()) {
    return nullptr;
  }
  const auto* enumDef = schema->enums()->Get(enumIndex);
  const auto* enumValue = enumDef->values()->LookupByKey(member);
  if (enumValue == nullptr or enumValue->union_type() == nullptr
      or enumValue->union_type()->base_type() == reflection::None) {
    return nullptr;
  }
  return enumValue->union_type();
}

inline const reflection::Object* objectOf(const reflection::Schema* schema,
                                          const reflection::Type* type) {
  return schema->objects()->Get(type->index());
}

// The stored vector `fieldDef` names in `table`, through whichever width of
// offset the field is held through; null where it is not stored.
inline const uint8_t* storedVector(const Table* table,
                                   const reflection::Field* fieldDef) {
  return fieldDef->offset64()
             ? table->GetPointer<const uint8_t*, uoffset64_t>(
                   fieldDef->offset())
             : table->GetPointer<const uint8_t*>(fieldDef->offset());
}

inline const String* storedString(const Table* table,
                                  const reflection::Field* fieldDef) {
  return fieldDef->offset64()
             ? table->GetPointer<const String*, uoffset64_t>(fieldDef->offset())
             : table->GetPointer<const String*>(fieldDef->offset());
}

inline bool hasWideLength(const reflection::Field* fieldDef) {
  return fieldDef->type()->base_type() == reflection::Vector64;
}

inline uint64_t vectorLength(const uint8_t* vector, bool wideLength) {
  return wideLength ? ReadScalar<uint64_t>(vector)
                    : uint64_t{ReadScalar<uint32_t>(vector)};
}

// The bytes one element of a vector of `type` takes in the vector: an
// inline scalar's or struct's own size, and an offset's otherwise.
inline size_t elementSize(const reflection::Schema* schema,
                          const reflection::Type* type) {
  const auto element = type->element();
  if (element == reflection::Obj and objectOf(schema, type)->is_struct()) {
    return objectOf(schema, type)->bytesize();
  }
  return IsScalar(element) ? GetTypeSize(element) : sizeof(uoffset_t);
}

// Whether the elements of a vector of `type` are stored in it whole, rather
// than through offsets.
inline bool hasInlineElements(const reflection::Schema* schema,
                              const reflection::Type* type) {
  const auto element = type->element();
  return IsScalar(element)
         or (element == reflection::Obj
             and objectOf(schema, type)->is_struct());
}

}  // namespace fbrequest::layout
