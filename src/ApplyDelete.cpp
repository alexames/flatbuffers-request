#include "ApplyInternal.hpp"
namespace fbrequest::detail {
// ---------------------------------------------------------------------------
// Delete
//
// Rebuilds a table from `sourceTable`, removing the field or vector element
// identified by `path`. Unaffected fields are copied by the same copy the Put
// path uses; the affected field is either omitted (terminal
// delete), rebuilt without one element (vector element delete), or rebuilt by
// recursing (delete inside a subobject / vector element).
// ---------------------------------------------------------------------------

// Whether a delete along `path`, which reaches the union `fieldDef` names,
// removes it whole: the path stops at the union, or at the member it holds.
// A path naming another member names nothing the buffer stores.
static bool deletesWholeUnion(const reflection::Object* tableDef,
                              const reflection::Field* fieldDef,
                              const Table* sourceTable,
                              std::span<const uint32_t> path) {
  return path.size() == 1
         or (path.size() == 2
             and storedUnionMember(tableDef, fieldDef, sourceTable) == path[1]);
}

// Whether a delete removes element `index` of a vector of unions whole, given
// `pathPastIndex`: it names no member, or names the member the element holds
// and nothing inside it.
static bool deletesWholeUnionElement(const Vector<Offset<Table>>* vector,
                                     const Vector<uint8_t>* typeVector,
                                     size_t index,
                                     std::span<const uint32_t> pathPastIndex) {
  if (vector == nullptr or typeVector == nullptr
      or index >= std::min(vector->size(), typeVector->size())
      or pathPastIndex.size() > 1) {
    return false;
  }
  return pathPastIndex.empty()
         or typeVector->Get(index) == pathPastIndex.front();
}

// Rebuild an inline-element vector (scalars, UType, or fixed-size structs)
// without the element at `index`. `elementSize`/`alignment` are the element's
// byte size and alignment. A null vector or out-of-range index yields the
// (unchanged) copy.
static uoffset_t deleteInlineVectorElement(FlatBufferBuilder& fbb,
                                           const VectorOfAny* vector,
                                           size_t index, size_t elementSize,
                                           size_t alignment) {
  const auto existingSize = (vector != nullptr) ? vector->size() : uoffset_t{0};
  const auto* data = (vector != nullptr) ? vector->Data() : nullptr;
  if (index >= existingSize) {
    // Nothing to remove; copy the vector unchanged.
    fbb.StartVector(existingSize, elementSize, alignment);
    fbb.PushBytes(data, elementSize * existingSize);
    return fbb.EndVector(existingSize);
  }
  const auto newSize = existingSize - 1;
  fbb.StartVector(newSize, elementSize, alignment);
  // Elements are pushed back-to-front: trailing elements first, then leading.
  const auto trailing = existingSize - index - 1;
  if (trailing != 0U) {
    fbb.PushBytes(data + (elementSize * (index + 1)), elementSize * trailing);
  }
  fbb.PushBytes(data, elementSize * index);
  return fbb.EndVector(newSize);
}

static uoffset_t deleteStringVectorElement(FlatBufferBuilder& fbb,
                                           const reflection::Schema* schema,
                                           const reflection::Field* fieldDef,
                                           const Table* sourceTable,
                                           size_t index,
                                           bool useStringPooling) {
  const auto* vector = getFieldVS(sourceTable, fieldDef);
  const auto existingSize = (vector != nullptr) ? vector->size() : uoffset_t{0};
  auto elements = std::vector<Offset<const String*>>{};
  for (uoffset_t i = 0; i < existingSize; i++) {
    if (i == index) {
      continue;
    }
    elements.push_back(createString(fbb, vector->Get(i), useStringPooling));
  }
  return writeOffsetVector(fbb, schema, fieldDef, elements);
}

static uoffset_t deleteObjectVectorElement(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Field* fieldDef, const Table* sourceTable, size_t index,
    std::span<const uint32_t> deeperPath, bool useStringPooling) {
  const auto* subDef = schema->objects()->Get(fieldDef->type()->index());
  const auto* vector = getFieldVT(sourceTable, fieldDef);
  const auto existingSize = (vector != nullptr) ? vector->size() : uoffset_t{0};
  auto elements = std::vector<Offset<Table>>{};
  for (uoffset_t i = 0; i < existingSize; i++) {
    if (i == index) {
      if (deeperPath.empty()) {
        continue;  // remove this element
      }
      elements.push_back(Offset<Table>(applyRequestDelete(
          fbb, schema, subDef, vector->Get(i), deeperPath, useStringPooling)));
    } else {
      elements.push_back(Offset<Table>(copyTableDeep(
          fbb, schema, subDef, vector->Get(i), useStringPooling)));
    }
  }
  return writeOffsetVector(fbb, schema, fieldDef, elements);
}

static uoffset_t deleteUnionVectorElement(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, size_t index,
    std::span<const uint32_t> deeperPath, bool useStringPooling) {
  const auto* vector = getFieldVT(sourceTable, fieldDef);
  const auto* unionTypeFieldDef = getUnionTypeField(tableDef, fieldDef);
  const auto* typeVector = getFieldVI<uint8_t>(sourceTable, unionTypeFieldDef);
  const auto existingSize = (vector != nullptr and typeVector != nullptr)
                                ? std::min(vector->size(), typeVector->size())
                                : uoffset_t{0};
  // The path selects the element's union member (e.g. `.Integer`); that enum
  // step is only navigation, so strip it before recursing.
  const auto memberPath =
      deeperPath.empty() ? deeperPath : deeperPath.subspan(1);
  const auto removesElement =
      deletesWholeUnionElement(vector, typeVector, index, deeperPath);
  auto elements = std::vector<Offset<Table>>{};
  for (uoffset_t i = 0; i < existingSize; i++) {
    if (i == index and removesElement) {
      continue;
    }
    // Only a table member has a field to delete, and only the member the path
    // names; anything else is copied as it is.
    const auto* unionDef = getUnionTableDefFromEnumIndex(
        schema, unionTypeFieldDef, typeVector->Get(i));
    if (unionDef != nullptr and i == index and not memberPath.empty()
        and typeVector->Get(i) == deeperPath.front()) {
      elements.push_back(Offset<Table>(
          applyRequestDelete(fbb, schema, unionDef, vector->Get(i), memberPath,
                             useStringPooling)));
    } else {
      elements.push_back(Offset<Table>(
          copyUnionMember(fbb, schema, unionTypeFieldDef, typeVector->Get(i),
                          vector->Get(i), useStringPooling)));
    }
  }
  return writeOffsetVector(fbb, schema, fieldDef, elements);
}

static uoffset_t applyRequestDelete_GenerateFieldOffset(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, std::span<const uint32_t> path,
    bool useStringPooling) {
  const auto baseType = fieldDef->type()->base_type();

  // Union type scalars/vectors are emitted alongside their union field.
  if (baseType == reflection::UType
      or (baseType == reflection::Vector
          and fieldDef->type()->element() == reflection::UType)) {
    return 0;
  }

  const bool inPath = not path.empty() and path.front() == fieldDef->offset();
  const bool inSource =
      (sourceTable != nullptr) and sourceTable->CheckField(fieldDef->offset());

  if (inPath) {
    if (not inSource) {
      // Nothing to remove, and nothing to build: a delete reaching into a
      // field the buffer does not store leaves it absent.
      return 0;
    }
    switch (baseType) {
      case reflection::Obj: {
        const auto* subDef = schema->objects()->Get(fieldDef->type()->index());
        if (subDef->is_struct() or path.size() == 1) {
          return 0;  // delete the whole (struct or table) field
        }
        return applyRequestDelete(fbb, schema, subDef,
                                  GetFieldT(*sourceTable, *fieldDef),
                                  updatePath(path), useStringPooling);
      }
      case reflection::Union: {
        if (deletesWholeUnion(tableDef, fieldDef, sourceTable, path)) {
          return 0;  // its type is dropped in build
        }
        const auto* unionDef =
            getUnionTableDefFromEnumIndex(schema, fieldDef, path[1]);
        if (unionDef == nullptr
            or storedUnionMember(tableDef, fieldDef, sourceTable) != path[1]) {
          // A member the union does not hold, or one that holds no table, has
          // nothing to delete, whole or in part. Reading the stored member as
          // another would read its fields at the other's offsets.
          return copyStoredField(fbb, schema, tableDef, fieldDef, sourceTable,
                                 useStringPooling);
        }
        return applyRequestDelete(fbb, schema, unionDef,
                                  GetFieldT(*sourceTable, *fieldDef),
                                  path.subspan(2), useStringPooling);
      }
      case reflection::Vector: {
        if (path.size() == 1) {
          return 0;  // delete the whole vector
        }
        const auto index = size_t{path[1]};
        const auto elementType = fieldDef->type()->element();
        const auto deeperPath = path.subspan(2);
        switch (elementType) {
          case reflection::String:
            return deleteStringVectorElement(fbb, schema, fieldDef, sourceTable,
                                             index, useStringPooling);
          case reflection::Obj: {
            const auto* subDef =
                schema->objects()->Get(fieldDef->type()->index());
            if (subDef->is_struct()) {
              // A struct vector stores fixed-size inline elements. A path
              // into one names a member, which a struct cannot lose, so the
              // vector is kept whole.
              const auto* vector = sourceTable->GetPointer<const VectorOfAny*>(
                  fieldDef->offset());
              if (not deeperPath.empty()) {
                return copyStoredField(fbb, schema, tableDef, fieldDef,
                                       sourceTable, useStringPooling);
              }
              return deleteInlineVectorElement(
                  fbb, vector, index, subDef->bytesize(),
                  vectorAlignment(schema, fieldDef));
            }
            return deleteObjectVectorElement(fbb, schema, fieldDef, sourceTable,
                                             index, deeperPath,
                                             useStringPooling);
          }
          case reflection::Union:
            return deleteUnionVectorElement(fbb, schema, tableDef, fieldDef,
                                            sourceTable, index, deeperPath,
                                            useStringPooling);
          default: {
            const auto* vector =
                sourceTable->GetPointer<const VectorOfAny*>(fieldDef->offset());
            return deleteInlineVectorElement(fbb, vector, index,
                                             GetTypeSize(elementType),
                                             vectorAlignment(schema, fieldDef));
          }
        }
      }
      default:
        return 0;  // scalar or string: delete the whole field
    }
  }

  if (inSource) {
    // Copy the field unchanged. Scalars/structs are inlined in the build phase.
    return copyStoredField(fbb, schema, tableDef, fieldDef, sourceTable,
                           useStringPooling);
  }
  return 0;
}

static std::vector<uoffset_t> applyRequestDelete_GenerateOffsets(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const Table* sourceTable,
    std::span<const uint32_t> path, bool useStringPooling) {
  auto offsets = std::vector<uoffset_t>{};
  for (const auto* fieldDef : *tableDef->fields()) {
    auto offset = applyRequestDelete_GenerateFieldOffset(
        fbb, schema, tableDef, fieldDef, sourceTable, path, useStringPooling);

    // A surviving union vector needs a matching type vector rebuilt too.
    if (offset != 0 and fieldDef->type()->base_type() == reflection::Vector
        and fieldDef->type()->element() == reflection::Union) {
      const auto* unionTypeFieldDef = getUnionTypeField(tableDef, fieldDef);
      const bool inPath =
          not path.empty() and path.front() == fieldDef->offset();
      uoffset_t typeOffset = 0;
      // A union vector element path is [field, index, enumValue, ...]. A whole-
      // element delete drops that index from the parallel type vector too; a
      // copy or a recurse into the element leaves the types unchanged.
      if (inPath and path.size() >= 2
          and deletesWholeUnionElement(
              getFieldVT(sourceTable, fieldDef),
              getFieldVI<uint8_t>(sourceTable, unionTypeFieldDef), path[1],
              path.subspan(2))) {
        const auto* typeVector = sourceTable->GetPointer<const VectorOfAny*>(
            unionTypeFieldDef->offset());
        typeOffset = deleteInlineVectorElement(fbb, typeVector, path[1],
                                               GetTypeSize(reflection::UType),
                                               GetTypeSize(reflection::UType));
      } else {
        typeOffset = copyStoredField(fbb, schema, tableDef, unionTypeFieldDef,
                                     sourceTable, useStringPooling);
      }
      offsets.push_back(typeOffset);
    }

    if (offset != 0U) {
      offsets.push_back(offset);
    }
  }
  return offsets;
}

static void applyRequestDelete_BuildTableField(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* sourceTable, std::span<const uint32_t> path,
    const std::vector<uoffset_t>& offsets, size_t& offsetIndex) {
  const auto baseType = fieldDef->type()->base_type();
  const bool inPath = not path.empty() and path.front() == fieldDef->offset();
  const bool inSource =
      (sourceTable != nullptr) and sourceTable->CheckField(fieldDef->offset());

  // Whether this whole field is being removed (as opposed to copied or rebuilt
  // with an element removed / a subobject recursed into).
  bool deletedWhole = false;
  if (inPath) {
    switch (baseType) {
      case reflection::Obj:
        // A struct can't have individual fields removed, so a path INTO a
        // struct copies it unchanged; only a size-1 path removes the field.
        deletedWhole = path.size() == 1;
        break;
      case reflection::Union:
        deletedWhole = deletesWholeUnion(tableDef, fieldDef, sourceTable, path);
        break;
      case reflection::Vector:
        deletedWhole = path.size() == 1;
        break;
      default:  // scalar or string
        deletedWhole = true;
        break;
    }
  }
  // A field the buffer does not store stays absent whatever the path asks of
  // it, which keeps this in step with the generate pass, and keeps a struct
  // from being copied out of bytes that are not there.
  const bool present = inSource and not deletedWhole;

  switch (baseType) {
    case reflection::UType:
      break;  // handled with the union field
    case reflection::String:
    case reflection::Vector:
    case reflection::Vector64: {
      if (present) {
        if (fieldDef->type()->element() == reflection::UType) {
          break;  // handled with the union field
        }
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
      if (present) {
        const auto* subDef = schema->objects()->Get(fieldDef->type()->index());
        if (subDef->is_struct()) {
          copyInline(fbb, fieldDef, sourceTable, subDef->minalign(),
                     subDef->bytesize());
        } else {
          fbb.AddOffset(fieldDef->offset(),
                        Offset<void>(offsets[offsetIndex++]));
        }
      }
      break;
    }
    case reflection::Union: {
      if (present) {
        // The union survives unchanged, so its type enum comes from the source.
        const auto* unionEnumFieldDef = getUnionTypeField(tableDef, fieldDef);
        auto enumValue = GetFieldI<uint8_t>(*sourceTable, *unionEnumFieldDef);
        auto size = GetTypeSize(unionEnumFieldDef->type()->base_type());
        fbb.Align(size);
        fbb.PushBytes(reinterpret_cast<uint8_t*>(&enumValue), size);
        fbb.TrackField(unionEnumFieldDef->offset(), fbb.GetSize());
        fbb.AddOffset(fieldDef->offset(), Offset<void>(offsets[offsetIndex++]));
      }
      break;
    }
    default: {  // scalars: inlined, present unless deleted
      if (inSource and not inPath) {
        auto size = GetTypeSize(baseType);
        copyInline(fbb, fieldDef, sourceTable, size, size);
      }
      break;
    }
  }
}

uoffset_t applyRequestDelete(FlatBufferBuilder& fbb,
                             const reflection::Schema* schema,
                             const reflection::Object* tableDef,
                             const Table* sourceTable,
                             std::span<const uint32_t> path,
                             bool useStringPooling) {
  auto offsets = applyRequestDelete_GenerateOffsets(
      fbb, schema, tableDef, sourceTable, path, useStringPooling);
  auto start = fbb.StartTable();
  auto offsetIndex = size_t{0};
  for (const auto* fieldDef : *tableDef->fields()) {
    applyRequestDelete_BuildTableField(fbb, schema, tableDef, fieldDef,
                                       sourceTable, path, offsets, offsetIndex);
  }
  FLATBUFFERS_ASSERT(offsetIndex == offsets.size());
  return fbb.EndTable(start);
}

}  // namespace fbrequest::detail
