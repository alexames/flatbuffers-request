#include "ApplyInternal.hpp"
namespace fbrequest::detail {
// ---------------------------------------------------------------------------
// Structs
//
// A struct is stored INLINE in whatever holds it, with no vtable and no offset
// of its own: its members sit at fixed byte offsets and are all always
// present. So a struct is never edited in place -- the whole of it is built as
// an image and pushed, and a request naming one member is the source image
// with that member overwritten. A struct the buffer does not store starts from
// zeroes, which is what every member of an absent struct reads as.
// ---------------------------------------------------------------------------

// The image of the struct `fieldDef` names after `payload` is written into it
// at `path`: the source's bytes where the buffer stores one, zeroes where it
// does not. Empty where the struct cannot take the payload (see
// writeStructPayload), which `classifyPut` refuses before anything is built.
static std::optional<std::vector<uint8_t>> buildStructImage(
    const reflection::Schema* schema, const reflection::Object* structDef,
    const reflection::Field* fieldDef, const Table* sourceTable,
    bool fieldInSource, std::span<const uint8_t> payload,
    std::span<const uint32_t> path) {
  auto image = std::vector<uint8_t>(structDef->bytesize(), uint8_t{0});
  if (fieldInSource) {
    const auto* stored =
        sourceTable->GetStruct<const uint8_t*>(fieldDef->offset());
    if (stored != nullptr) {
      std::memcpy(image.data(), stored, image.size());
    }
  }
  const auto value = payloadFlexRoot(payload);
  if (not writeStructPayload(schema, structDef, image, path, value)) {
    return std::nullopt;
  }
  return image;
}

// ---------------------------------------------------------------------------
// Vectors of structs
//
// A vector of structs holds its elements inline, each the struct's bytes at
// its size, so the vector is rebuilt whole around any element a request
// writes: each element is an image as a struct field is, and the vector is
// laid out at the struct's alignment, or what the field's attributes ask.
// ---------------------------------------------------------------------------

// Builds the vector `fieldDef` names from `elements`, a whole-vector payload
// the classify pass accepted (see writeStructVectorPayload).
static uoffset_t createStructVector(FlatBufferBuilder& fbb,
                                    const reflection::Schema* schema,
                                    const reflection::Field* fieldDef,
                                    const reflection::Object* structDef,
                                    flexbuffers::Vector elements) {
  const auto size = static_cast<size_t>(structDef->bytesize());
  auto image = std::vector<uint8_t>(size);
  fbb.StartVector(elements.size(), size, vectorAlignment(schema, fieldDef));
  for (auto i = elements.size(); i > 0;) {
    std::ranges::fill(image, uint8_t{0});
    [[maybe_unused]] const auto written =
        writeStructVectorPayload(schema, structDef, image, elements[--i]);
    assert(written);
    fbb.PushBytes(image.data(), size);
  }
  return fbb.EndVector(elements.size());
}

// Rebuilds the vector of structs `fieldDef` names in `sourceTable` with
// `payload` written into element `path.front()` at the member the rest of
// `path` names, or into the element by map where it names none. An index at
// or past the end grows the vector to reach it, the elements between zeroed,
// as are the members of the new element the payload does not name.
static uoffset_t applyRequestPut_GenerateStructVectorOffset(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Field* fieldDef, const reflection::Object* structDef,
    const Table* sourceTable, std::span<const uint32_t> path,
    WritePayload payload) {
  const auto* vector = getFieldVA(sourceTable, fieldDef);
  const auto index = size_t{path.front()};
  const auto size = static_cast<size_t>(structDef->bytesize());
  const auto existingSize = (vector != nullptr) ? size_t{vector->size()} : 0;
  const auto* data = (vector != nullptr) ? vector->Data() : nullptr;
  auto image = std::vector<uint8_t>(size, uint8_t{0});
  if (!payload.inserting && index < existingSize) {
    std::memcpy(image.data(), data + (index * size), size);
  }
  const auto value = payloadFlexRoot(payload.bytes);
  if (!(payload.inserting
            ? writeStructVectorPayload(schema, structDef, image, value)
            : writeStructElementPayload(schema, structDef, image,
                                        path.subspan(1), value))) {
    return 0;
  }
  const auto newSize =
      payload.inserting ? existingSize + 1 : std::max(existingSize, index + 1);
  fbb.StartVector(newSize, size, vectorAlignment(schema, fieldDef));
  // Pushed back to front: the elements after the one written, it, the zeroed
  // elements between the stored ones and it, and the elements before it.
  const auto suffix = payload.inserting ? index : index + 1;
  if (existingSize > suffix) {
    fbb.PushBytes(data + (suffix * size), (existingSize - suffix) * size);
  }
  fbb.PushBytes(image.data(), size);
  std::ranges::fill(image, uint8_t{0});
  for (auto i = existingSize; i < index; i++) {
    fbb.PushBytes(image.data(), size);
  }
  if (existingSize > 0) {
    fbb.PushBytes(data, std::min(existingSize, index) * size);
  }
  return fbb.EndVector(newSize);
}

static uoffset_t copyPayload(FlatBufferBuilder& fbb,
                             const reflection::Schema* schema,
                             const reflection::Field* fieldDef,
                             std::span<const uint8_t> payload,
                             std::span<const uint32_t> path,
                             bool elementInVector, bool useStringPooling) {
  assert(not elementInVector
         or fieldDef->type()->base_type() == reflection::Vector);
  const auto type = elementInVector ? fieldDef->type()->element()
                                    : fieldDef->type()->base_type();
  switch (type) {
    case reflection::UType: {
      assert(false);
      return 0;
    }
    case reflection::String: {
      const auto root = payloadFlexRoot(payload);
      assert(root.IsString());
      return createString(fbb, root.AsString(), useStringPooling);
    }
    case reflection::Vector: {
      auto elementType = fieldDef->type()->element();
      const auto root = payloadFlexRoot(payload);
      assert(root.IsVector());
      auto vector = root.AsVector();

      if (IsScalar(elementType)) {
        auto elementSize = fieldDef->type()->element_size();
        fbb.StartVector(vector.size(), elementSize,
                        vectorAlignment(schema, fieldDef));
        for (auto i = vector.size(); i > 0;) {
          fbb.Align(elementSize);
          const auto bytes = scalarBytes(vector[--i], elementType);
          fbb.PushBytes(bytes.data(), elementSize);
        }
        return fbb.EndVector(vector.size());
      }
      if (fieldDef->type()->element() == reflection::String) {
        std::vector<Offset<String>> strings(vector.size());
        for (size_t i = 0; i < vector.size(); ++i) {
          strings[i] =
              createString(fbb, vector[i].AsString(), useStringPooling);
        }
        return writeOffsetVector(fbb, schema, fieldDef, strings);
      }
      if (fieldDef->type()->element() == reflection::Obj
          and schema->objects()->Get(fieldDef->type()->index())->is_struct()) {
        return createStructVector(
            fbb, schema, fieldDef,
            schema->objects()->Get(fieldDef->type()->index()), vector);
      }
      if (fieldDef->type()->element() == reflection::Obj) {
        auto tables = std::vector<Offset<Table>>{};
        tables.resize(vector.size());
        auto storage = std::vector<PayloadWord>{};
        for (auto i = 0; i < vector.size(); i++) {
          auto blob = vector[i].AsBlob();
          const auto* tableDef =
              schema->objects()->Get(fieldDef->type()->index());
          const auto element =
              alignPayload(std::span{blob.data(), blob.size()}, storage);
          tables[i] =
              copyTableDeep(fbb, schema, tableDef, &payloadTableRoot(element),
                            useStringPooling);
        }
        return writeOffsetVector(fbb, schema, fieldDef, tables);
      }
      // Nor a vector of unions: the member each element is lives in a
      // parallel vector of discriminants that a JSON array cannot carry, and
      // the field's type index names the union's ENUM, not an object. The
      // parser refuses one.
      return 0;
    }
    case reflection::Obj: {
      const auto* subTableDef =
          schema->objects()->Get(fieldDef->type()->index());
      if (subTableDef->is_struct()) {
        // A struct has no offset of its own: it is written inline, by the
        // table builder, out of a flexbuffer payload. Reading that payload as
        // a table root here would be reading it as something it is not.
        return 0;
      }
      return copyTableDeep(fbb, schema, subTableDef, &payloadTableRoot(payload),
                           useStringPooling);
    }
    case reflection::Union: {
      assert(path.size() == 2);
      auto unionEnumIndex = path[1];
      const auto* unionTableDef =
          getUnionTableDefFromEnumIndex(schema, fieldDef, unionEnumIndex);
      if (unionTableDef == nullptr) {
        return 0;
      }
      return copyTableDeep(fbb, schema, unionTableDef,
                           &payloadTableRoot(payload), useStringPooling);
    }
    case reflection::Array: {
      assert(false);
      return 0;
    }
    default: {
      return 0;
    }
  }
}

std::span<const uint32_t> updatePath(std::span<const uint32_t> path) {
  assert(path.size() > 0);
  return {path.last(path.size() - 1)};
}

static void copyOperationScalar(FlatBufferBuilder& fbb,
                                const reflection::Field* fieldDef,
                                std::span<const uint8_t> payload, size_t align,
                                size_t size) {
  auto baseType = fieldDef->type()->base_type();
  auto root = payloadFlexRoot(payload);
  const auto bytes = scalarBytes(root, baseType);

  fbb.Align(align);
  fbb.PushBytes(bytes.data(), size);
  fbb.TrackField(fieldDef->offset(), fbb.GetSize());
}

static uoffset_t applyRequestPut_GenerateObjectOffset(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* /*tableDef*/, const reflection::Field* fieldDef,
    const Table* sourceTable, WritePayload payload,
    std::span<const uint32_t> path, bool useStringPooling) {
  const auto* subtableDef = schema->objects()->Get(fieldDef->type()->index());
  if (subtableDef->is_struct()) {
    return 0;
  }
  auto* table =
      (sourceTable != nullptr) ? GetFieldT(*sourceTable, *fieldDef) : nullptr;
  return applyRequestPut(fbb, schema, subtableDef, table, payload,
                         updatePath(path), useStringPooling);
}

static uoffset_t applyRequestPut_GenerateScalarVectorOffset(
    FlatBufferBuilder& fbb, const VectorOfAny* vector, WritePayload payload,
    std::span<const uint32_t> path, reflection::BaseType elementBaseType,
    size_t alignment,
    std::array<uint8_t, 8> defaultValue = std::array<uint8_t, 8>{}) {
  const auto index = size_t{path.front()};
  const auto elementSize = GetTypeSize(elementBaseType);
  auto existingVectorSize = (vector != nullptr) ? vector->size() : size_t{0};
  auto initialValues = std::min(existingVectorSize, index);
  auto newVectorSize = payload.inserting
                           ? existingVectorSize + 1
                           : std::max(existingVectorSize, index + 1U);
  auto finalElements = newVectorSize - index - 1;
  auto zeroes = defaultValue;
  const auto* data = (vector != nullptr) ? vector->Data() : nullptr;

  fbb.StartVector(newVectorSize, elementSize, alignment);
  // Flatbuffers expects elements to be inserted into the vector in
  // reverse order. They are stored forward, but the internal buffer that
  // Flatbuffers uses grows downwards, so elements are added back to
  // front.

  // If there are elements after our newly inserted item, add them to the
  // vector.
  if (finalElements != 0U) {
    fbb.PushBytes(data + (elementSize * (existingVectorSize - finalElements)),
                  elementSize * finalElements);
  }

  // Add the new element itself.
  auto root = payloadFlexRoot(payload.bytes);
  const auto bytes = scalarBytes(root, elementBaseType);
  fbb.PushBytes(bytes.data(), elementSize);

  // If the new element is beyond the edge, insert 0's to pad the vector.
  for (auto i = initialValues; i < index; i++) {
    fbb.PushBytes(zeroes.data(), elementSize);
  }

  // Finally, insert existing elements from the begining up to the index
  // of the new element.
  fbb.PushBytes(data, elementSize * initialValues);
  return fbb.EndVector(newVectorSize);
}

static uoffset_t applyRequestPut_GenerateStringVectorOffset(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Field* fieldDef, const Table* sourceTable,
    std::span<const uint32_t>& path, WritePayload payload,
    bool useStringPooling) {
  // A vector the buffer does not store grows from empty, as a stored one
  // grows past its end.
  const auto* vector = getFieldVS(sourceTable, fieldDef);
  const auto existingSize = (vector != nullptr) ? vector->size() : uoffset_t{0};
  auto index = path.front();
  auto elements = std::vector<Offset<const String*>>{};
  const bool insert = payload.inserting && path.size() == 1;
  elements.resize(insert ? existingSize + 1
                         : std::max(existingSize, index + 1U));
  for (uoffset_t i = 0; i < existingSize; i++) {
    if (!insert && i == index) {
      elements[i] = copyPayload(fbb, schema, fieldDef, payload.bytes, path,
                                true, useStringPooling);
    } else {
      elements[i + (insert && i >= index)] =
          createString(fbb, vector->Get(i), useStringPooling);
    }
  }
  for (uoffset_t i = existingSize; i < index; i++) {
    elements[i] = createString(fbb, "", useStringPooling);
  }
  if (insert || index >= existingSize) {
    elements[index] = copyPayload(fbb, schema, fieldDef, payload.bytes, path,
                                  true, useStringPooling);
  }
  return writeOffsetVector(fbb, schema, fieldDef, elements);
}

static uoffset_t applyRequestPut_GenerateObjectVectorOffset(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Field* fieldDef, const Table* sourceTable,
    std::span<const uint32_t> path, WritePayload payload,
    bool useStringPooling) {
  const auto* subtableDef = schema->objects()->Get(fieldDef->type()->index());
  if (subtableDef->is_struct()) {
    return applyRequestPut_GenerateStructVectorOffset(
        fbb, schema, fieldDef, subtableDef, sourceTable, path, payload);
  }
  const auto* vector = getFieldVT(sourceTable, fieldDef);
  const auto existingSize = (vector != nullptr) ? vector->size() : uoffset_t{0};
  auto index = path.front();
  auto elements = std::vector<Offset<Table>>{};
  const bool insert = payload.inserting && path.size() == 1;
  elements.resize(insert ? existingSize + 1
                         : std::max(existingSize, index + 1U));
  for (uoffset_t i = 0; i < existingSize; i++) {
    if (!insert && i == index) {
      elements[i] =
          applyRequestPut(fbb, schema, subtableDef, vector->Get(index), payload,
                          updatePath(path), useStringPooling);
    } else {
      elements[i + (insert && i >= index)] = copyTableDeep(
          fbb, schema, subtableDef, vector->Get(i), useStringPooling);
    }
  }
  for (uoffset_t i = existingSize; i < index; i++) {
    elements[i] = createEmptyTable(fbb);
  }
  if (insert || index >= existingSize) {
    elements[index] =
        applyRequestPut(fbb, schema, subtableDef, nullptr, payload,
                        updatePath(path), useStringPooling);
  }
  return writeOffsetVector(fbb, schema, fieldDef, elements);
}

// A nested put can create a table only if it supplies all mandatory fields.
bool canCreateTable(const reflection::Object* def,
                    const reflection::Field* written) {
  for (const auto* field : *def->fields()) {
    if (field->required() and field != written) return false;
  }
  return true;
}

// The discriminant of the first member of `fieldDef`'s union that holds a
// table, which is what the padding elements of a grown union vector are: an
// empty table must satisfy the chosen member. Not necessarily 1, since a
// union's members may be given values.
uint8_t firstTableMember(const reflection::Schema* schema,
                         const reflection::Field* fieldDef) {
  const auto* enumDef = schema->enums()->Get(fieldDef->type()->index());
  for (const auto* enumValue : *enumDef->values()) {
    const auto* memberType = enumValue->union_type();
    if (memberType != nullptr and memberType->base_type() == reflection::Obj
        and not schema->objects()->Get(memberType->index())->is_struct()
        and canCreateTable(schema->objects()->Get(memberType->index()))) {
      return static_cast<uint8_t>(enumValue->value());
    }
  }
  return 0;
}

// `path` is `[index, member, ...]`, its member one that holds a table.
static uoffset_t applyRequestPut_GenerateUTypeVectorOffset(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Field* fieldDef, const Table* sourceTable,
    std::span<const uint32_t> path, WritePayload payload,
    bool useStringPooling) {
  const auto* vector = getFieldVA(sourceTable, fieldDef);

  // Aligned only because every payload is (see payloadFlexRoot): a 1-byte
  // wide flexbuffer has no wider value to misread.
  alignas(kPayloadAlignment) auto flexbufferValue =
      std::array<uint8_t, 3>{static_cast<uint8_t>(path[1]), 0x08, 0x01};
  auto padding = std::array<uint8_t, 8>{};
  padding.fill(firstTableMember(schema, fieldDef));
  return applyRequestPut_GenerateScalarVectorOffset(
      fbb, vector,
      {flexbufferValue, payload.insertsHere(reflection::Union, path)}, path,
      reflection::UType, vectorAlignment(schema, fieldDef), padding);
}

static uoffset_t applyRequestPut_GenerateUnionVectorOffset(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, std::span<const uint32_t> path,
    WritePayload payload, bool useStringPooling) {
  const auto* unionTypeFieldDef = getUnionTypeField(tableDef, fieldDef);
  const auto* vector = getFieldVT(sourceTable, fieldDef);
  const auto* unionTypeVector =
      getFieldVI<uint8_t>(sourceTable, unionTypeFieldDef);
  // Without both halves the buffer stores no element to keep, so the vector
  // grows from empty, as a stored one grows past its end.
  const auto existingSize =
      (vector != nullptr and unionTypeVector != nullptr)
          ? std::min(vector->size(), unionTypeVector->size())
          : uoffset_t{0};
  if (path.size() < 2) {
    // A hand-built path stopping at the element names no member to write.
    return 0;
  }
  auto index = path.front();
  path = updatePath(path);
  const auto requestedMember = path.front();
  const auto* requestedDef =
      getUnionTableDefFromEnumIndex(schema, unionTypeFieldDef, requestedMember);
  // A member that holds no table has nothing to write, as for a single union,
  // and the vector keeps what the buffer stores.
  if (requestedDef == nullptr) {
    return 0;
  }
  auto elements = std::vector<Offset<Table>>{};
  const bool insert = payload.inserting && path.size() == 1;
  elements.resize(insert ? existingSize + 1
                         : std::max(existingSize, index + 1U));
  const auto writeRequested = [&](const Table* stored) -> uoffset_t {
    return applyRequestPut(fbb, schema, requestedDef, stored, payload,
                           updatePath(path), useStringPooling);
  };
  for (uoffset_t i = 0; i < existingSize; i++) {
    if (!insert && i == index) {
      // As for a single union: the stored element is a source for the fields
      // the request does not name only while it is the member being written.
      elements[i] = writeRequested(unionTypeVector->Get(i) == requestedMember
                                       ? vector->Get(i)
                                       : nullptr);
      continue;
    }
    elements[i + (insert && i >= index)] =
        copyUnionMember(fbb, schema, unionTypeFieldDef, unionTypeVector->Get(i),
                        vector->Get(i), useStringPooling);
  }
  for (uoffset_t i = existingSize; i < index; i++) {
    elements[i] = createEmptyTable(fbb);
  }
  if (insert || index >= existingSize) {
    elements[index] = writeRequested(nullptr);
  }
  return writeOffsetVector(fbb, schema, fieldDef, elements);
}

using ApplyPutRequestFunc = uoffset_t (*)(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* /*object*/, const reflection::Field* fieldDef,
    const Table* sourceTable, WritePayload payload,
    std::span<const uint32_t> path, bool useStringPooling);

static uoffset_t applyRequestPut_GenerateVectorOffset(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, WritePayload payload,
    std::span<const uint32_t> path, bool useStringPooling) {
  path = updatePath(path);
  const auto elementBaseType = fieldDef->type()->element();
  switch (elementBaseType) {
    case reflection::Union: {
      return applyRequestPut_GenerateUnionVectorOffset(
          fbb, schema, tableDef, fieldDef, sourceTable, path, payload,
          useStringPooling);
    }
    case reflection::String: {
      return applyRequestPut_GenerateStringVectorOffset(
          fbb, schema, fieldDef, sourceTable, path, payload, useStringPooling);
    }
    case reflection::Obj: {
      return applyRequestPut_GenerateObjectVectorOffset(
          fbb, schema, fieldDef, sourceTable, path, payload, useStringPooling);
    }
    default: {
      return applyRequestPut_GenerateScalarVectorOffset(
          fbb, getFieldVA(sourceTable, fieldDef), payload, path,
          elementBaseType, vectorAlignment(schema, fieldDef));
    }
  }
}

static uoffset_t applyRequestPut_GenerateUnionOffset(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, WritePayload payload,
    std::span<const uint32_t> path, bool useStringPooling) {
  if (path.size() < 2) {
    // A hand-built path stopping at the union names no member to write.
    return 0;
  }
  path = updatePath(path);
  const auto requestedMember = path.front();
  const auto* subtableDef =
      getUnionTableDefFromEnumIndex(schema, fieldDef, requestedMember);
  if (subtableDef == nullptr) {
    return 0;
  }
  path = updatePath(path);
  // The MEMBER is what the member's own fields are copied from, and only
  // while the stored member is the one being written. The table holding the
  // union is not it: reading the member's fields out of the parent lands at
  // the parent's offsets, which is another field or nothing at all. A request
  // that switches member has nothing to copy, and must not carry the old
  // member's bytes into the new one.
  const Table* storedMember = nullptr;
  if (sourceTable != nullptr and sourceTable->CheckField(fieldDef->offset())
      and storedUnionMember(tableDef, fieldDef, sourceTable)
              == requestedMember) {
    storedMember = GetFieldT(*sourceTable, *fieldDef);
  }
  return applyRequestPut(fbb, schema, subtableDef, storedMember, payload, path,
                         useStringPooling);
}

// A copy of the field `fieldDef` names, as `sourceTable` stores it, for every
// field built from an offset; 0 for one stored inline.
uoffset_t copyStoredField(FlatBufferBuilder& fbb,
                          const reflection::Schema* schema,
                          const reflection::Object* tableDef,
                          const reflection::Field* fieldDef,
                          const Table* sourceTable, bool useStringPooling) {
  return copyFieldOffset(fbb, schema, tableDef, sourceTable, fieldDef,
                         useStringPooling);
}

static uoffset_t applyRequestPut_GenerateFieldOffset(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, WritePayload payload,
    std::span<const uint32_t> path, bool useStringPooling) {
  const auto baseType = fieldDef->type()->base_type();

  // Special case for Vectors of UTypes - they will be handled elsewhere.
  if (baseType == reflection::Vector
      and fieldDef->type()->element() == reflection::UType) {
    return 0;
  }

  // If we have reached the field that we are going to overwrite, simply
  // overwrite it.
  const bool terminalField =
      path.size() == (baseType == reflection::Union ? 2 : 1)
      and path.front() == fieldDef->offset();
  if (terminalField) {
    return copyPayload(fbb, schema, fieldDef, payload.bytes, path, false,
                       useStringPooling);
  }

  // If the field is in the path of the new value(s) that we are adding,
  // generate the object. This may result in objects or arrays that are mostly
  // empty, except for the specific field that is being set.
  const bool inPath = path.front() == fieldDef->offset();
  if (inPath) {
    static const auto funcs =
        std::array<ApplyPutRequestFunc, reflection::MaxBaseType>{
            /* None   */ nullptr,
            /* UType  */ nullptr,
            /* Bool   */ nullptr,
            /* Byte   */ nullptr,
            /* UByte  */ nullptr,
            /* Short  */ nullptr,
            /* UShort */ nullptr,
            /* Int    */ nullptr,
            /* UInt   */ nullptr,
            /* Long   */ nullptr,
            /* ULong  */ nullptr,
            /* Float  */ nullptr,
            /* Double */ nullptr,
            /* String */ nullptr,
            /* Vector */ applyRequestPut_GenerateVectorOffset,
            /* Obj    */ applyRequestPut_GenerateObjectOffset,
            /* Union  */ applyRequestPut_GenerateUnionOffset,
            /* Array  */ nullptr,
            // Refused by classifyPutInVector.
            /* Vector64 */ nullptr,
        };
    auto func = funcs[baseType];
    assert(func);
    return func(fbb, schema, tableDef, fieldDef, sourceTable, payload, path,
                useStringPooling);
  }

  // A field the request does not reach is copied as the source stores it.
  auto fieldInSource =
      (sourceTable != nullptr) and sourceTable->CheckField(fieldDef->offset());
  if (fieldInSource) {
    return copyStoredField(fbb, schema, tableDef, fieldDef, sourceTable,
                           useStringPooling);
  }
  return 0;
}

// Whether a put along `path` writes the union `fieldDef` names: the path
// reaches it, and names a member that holds a table. Otherwise the union
// keeps what the buffer stores, discriminant and value together.
static bool putWritesUnionMember(const reflection::Schema* schema,
                                 const reflection::Field* fieldDef,
                                 std::span<const uint32_t> path) {
  return path.size() >= 2 and path.front() == fieldDef->offset()
         and getUnionTableDefFromEnumIndex(schema, fieldDef, path[1])
                 != nullptr;
}

// Whether `applyRequestPut_BuildTableField` reads an offset for `fieldDef`
// (two, for a vector of unions: its discriminants', then its own). Both passes
// decide it here: the build pass reads the offsets in order, so one the
// generate pass did not push hands every later field its neighbour's.
static bool putFieldTakesOffset(const reflection::Schema* schema,
                                const reflection::Field* fieldDef, bool inPath,
                                bool fieldInSource) {
  if (not inPath and not fieldInSource) {
    return false;
  }
  const auto* type = fieldDef->type();
  return isOffsetField(schema, fieldDef)
         and not(type->base_type() == reflection::Vector
                 and type->element() == reflection::UType);
}

std::vector<uoffset_t> applyRequestPut_GenerateOffsets(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const Table* sourceTable,
    WritePayload payload, std::span<const uint32_t> path,
    bool useStringPooling) {
  auto offsets = std::vector<uoffset_t>{};
  for (const auto* fieldDef : *tableDef->fields()) {
    auto offset = applyRequestPut_GenerateFieldOffset(
        fbb, schema, tableDef, fieldDef, sourceTable, payload, path,
        useStringPooling);
    const auto inPath = path.front() == fieldDef->offset();
    const auto fieldInSource = (sourceTable != nullptr)
                               and sourceTable->CheckField(fieldDef->offset());
    if (not putFieldTakesOffset(schema, fieldDef, inPath, fieldInSource)) {
      continue;
    }
    // A put that could build nothing for the field it names leaves the field
    // as the buffer stores it.
    const auto wrote = offset != 0;
    if (not wrote and fieldInSource) {
      offset = copyStoredField(fbb, schema, tableDef, fieldDef, sourceTable,
                               useStringPooling);
    }

    // Special case for Vectors of unions, since all Union vectors must also be
    // accompanied by a UType vector.
    if (fieldDef->type()->base_type() == reflection::Vector
        and fieldDef->type()->element() == reflection::Union) {
      uoffset_t unionTypeOffset = 0;
      const auto* unionTypeFieldDef = getUnionTypeField(tableDef, fieldDef);
      if (inPath and wrote) {
        unionTypeOffset = applyRequestPut_GenerateUTypeVectorOffset(
            fbb, schema, unionTypeFieldDef, sourceTable, updatePath(path),
            payload, useStringPooling);
      } else if (offset != 0) {
        unionTypeOffset =
            copyStoredField(fbb, schema, tableDef, unionTypeFieldDef,
                            sourceTable, useStringPooling);
      }
      offsets.push_back(unionTypeOffset);
    }
    offsets.push_back(offset);
  }
  return offsets;
}

// Reads the offsets `applyRequestPut_GenerateOffsets` pushed, in field order,
// for exactly the fields `putFieldTakesOffset` names. A null one is skipped by
// `AddOffset`, which leaves the field absent.
void applyRequestPut_BuildTableField(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, std::span<const uint8_t> payload,
    std::span<const uint32_t> path,
    const std::vector<flatbuffers::uoffset_t>& offsets, size_t& offsetIndex) {
  auto inPath = path.front() == fieldDef->offset();
  auto fieldInSource =
      (sourceTable != nullptr) and sourceTable->CheckField(fieldDef->offset());
  auto baseType = fieldDef->type()->base_type();
  const auto takesOffset =
      putFieldTakesOffset(schema, fieldDef, inPath, fieldInSource);

  switch (baseType) {
    case reflection::UType: {
      // Do nothing, the union will handle it.
      break;
    }
    case reflection::String:
    case reflection::Vector:
    case reflection::Vector64: {
      if (takesOffset) {
        if (fieldDef->type()->element() == reflection::Union) {
          const auto* unionTypeFieldDef = getUnionTypeField(tableDef, fieldDef);
          fbb.AddOffset(unionTypeFieldDef->offset(),
                        Offset<void>(offsets[offsetIndex++]));
        }
        addFieldOffset(fbb, fieldDef, offsets[offsetIndex++]);
      }
      break;
    }
    case reflection::Obj: {
      if (takesOffset) {
        fbb.AddOffset(fieldDef->offset(), Offset<void>(offsets[offsetIndex++]));
      } else if (inPath or fieldInSource) {
        const auto* subtableDef =
            schema->objects()->Get(fieldDef->type()->index());
        if (inPath) {
          // The struct is rebuilt rather than copied: it is inline and has no
          // vtable, so there is nothing to overwrite a single member of in
          // place. `copyInline` reads the source unconditionally, which for a
          // struct the buffer does not store reads a field that is not there.
          const auto image =
              buildStructImage(schema, subtableDef, fieldDef, sourceTable,
                               fieldInSource, payload, updatePath(path));
          if (image.has_value()) {
            fbb.Align(subtableDef->minalign());
            fbb.PushBytes(image->data(), image->size());
            fbb.TrackField(fieldDef->offset(), fbb.GetSize());
          } else if (fieldInSource) {
            // A write that did not happen leaves the stored struct as it was.
            copyInline(fbb, fieldDef, sourceTable, subtableDef->minalign(),
                       subtableDef->bytesize());
          }
        } else {
          copyInline(fbb, fieldDef, sourceTable, subtableDef->minalign(),
                     subtableDef->bytesize());
        }
      }
      break;
    }
    case reflection::Union: {
      // The discriminant goes with the value: the requested member's where
      // the put wrote one, the stored one where the union was copied.
      const auto writesMember = putWritesUnionMember(schema, fieldDef, path);
      if (writesMember or fieldInSource) {
        const auto* unionEnumFieldDef = getUnionTypeField(tableDef, fieldDef);
        auto enumValue =
            writesMember ? static_cast<uint8_t>(path[1])
                         : GetFieldI<uint8_t>(*sourceTable, *unionEnumFieldDef);
        auto size = GetTypeSize(unionEnumFieldDef->type()->base_type());

        assert(size == 1);
        fbb.Align(size);
        fbb.PushBytes(reinterpret_cast<uint8_t*>(&enumValue), size);
        fbb.TrackField(unionEnumFieldDef->offset(), fbb.GetSize());
      }
      if (takesOffset) {
        fbb.AddOffset(fieldDef->offset(), Offset<void>(offsets[offsetIndex++]));
      }
      break;
    }
    default: {  // Scalars.
      auto size = GetTypeSize(baseType);
      if (inPath) {
        copyOperationScalar(fbb, fieldDef, payload, size, size);
      } else if (fieldInSource) {
        copyInline(fbb, fieldDef, sourceTable, size, size);
      }
      break;
    }
  }
}

static uoffset_t applyRequestPut_BuildTable(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const Table* sourceTable,
    std::span<const uint8_t> payload, std::span<const uint32_t> path,
    const std::vector<uoffset_t>& offsets) {
  auto start = tableDef->is_struct() ? fbb.StartStruct(tableDef->minalign())
                                     : fbb.StartTable();
  auto offsetIndex = size_t{0};
  for (const auto* fieldDef : *tableDef->fields()) {
    applyRequestPut_BuildTableField(fbb, schema, tableDef, fieldDef,
                                    sourceTable, payload, path, offsets,
                                    offsetIndex);
  }
  FLATBUFFERS_ASSERT(offsetIndex == offsets.size());
  if (tableDef->is_struct()) {
    fbb.ClearOffsets();
    return fbb.EndStruct();
  }
  return fbb.EndTable(start);
}

// Rebuilds `sourceTable` with `payload` written at `path`, copying every
// field the path does not reach.
uoffset_t applyRequestPut(FlatBufferBuilder& fbb,
                          const reflection::Schema* schema,
                          const reflection::Object* tableDef,
                          const Table* sourceTable, WritePayload payload,
                          const std::span<const uint32_t> path,
                          bool useStringPooling) {
  if (path.empty()) {
    return copyTableDeep(fbb, schema, tableDef,
                         &payloadTableRoot(payload.bytes), useStringPooling);
  }
  // Before we can construct the table, we have to first generate any
  // subobjects, and collect their offsets.
  auto offsets = applyRequestPut_GenerateOffsets(
      fbb, schema, tableDef, sourceTable, payload, path, useStringPooling);

  // Now we can build the actual table from either offsets or scalar data.
  return applyRequestPut_BuildTable(fbb, schema, tableDef, sourceTable,
                                    payload.bytes, path, offsets);
}

}  // namespace fbrequest::detail
