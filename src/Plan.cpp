#include "ApplyInternal.hpp"
namespace fbrequest::detail {
// ---------------------------------------------------------------------------
// Classification
//
// A request's path is resolved against the schema and the buffer before
// anything is built, so that one which does not make the edit it names leaves
// the caller's builder as it was. The builders below assume a request this
// classified Applied.
// ---------------------------------------------------------------------------

// The field of `objectDef` at vtable offset (or, in a struct, byte offset)
// `offset`, or null where it declares none.
const reflection::Field* fieldAtOffset(const reflection::Object* objectDef,
                                       uint32_t offset) {
  for (const auto* fieldDef : *objectDef->fields()) {
    if (fieldDef->offset() == offset) {
      return fieldDef;
    }
  }
  return nullptr;
}

// A union's discriminator, or a vector of unions' vector of them, which is
// written only with the union beside it.
bool isDiscriminator(const reflection::Field* fieldDef) {
  const auto* type = fieldDef->type();
  return type->base_type() == reflection::UType
         or (type->base_type() == reflection::Vector
             and type->element() == reflection::UType);
}

// Whether `table` stores the field `fieldDef` names; false for a null `table`.
static bool storesField(const Table* table, const reflection::Field* fieldDef) {
  return table != nullptr and table->CheckField(fieldDef->offset());
}

// The table `fieldDef` names in `table`, or null where `table` is null or does
// not store the field.
static const Table* storedSubtable(const Table* table,
                                   const reflection::Field* fieldDef) {
  return storesField(table, fieldDef) ? GetFieldT(*table, *fieldDef) : nullptr;
}

// Whether `payload` is a well-formed flexbuffer whose root `fits` accepts. A
// hand-built payload is read only once it verifies.
template <typename Fits>
static bool flexPayloadFits(std::span<const uint8_t> payload, Fits fits) {
  return not payload.empty()
         and flexbuffers::VerifyBuffer(payload.data(), payload.size())
         and fits(payloadFlexRoot(payload));
}

static ApplyOutcome appliedIf(bool applied) {
  return applied ? ApplyOutcome::Applied : ApplyOutcome::Refused;
}

static ApplyOutcome storedIf(bool stored) {
  return stored ? ApplyOutcome::Applied : ApplyOutcome::NotStored;
}

ApplyOutcome classifyDelete(const reflection::Schema* schema,
                            const reflection::Object* tableDef,
                            const Table* table, std::span<const uint32_t> path);

// `outcome`, or Refused where it is Applied but the apply would copy, unedited,
// something it cannot copy as it went in (see copiesFaithfully).
static ApplyOutcome refusedUnlessFaithful(ApplyOutcome outcome,
                                          bool copiesFaithfully) {
  return (outcome == ApplyOutcome::Applied and not copiesFaithfully)
             ? ApplyOutcome::Refused
             : outcome;
}

// Whether every element but the one at `index` of the vector `fieldDef` names
// in `table` copies faithfully, as an edit of element `index` copies the rest.
// A vector of unions must also pair each element with one discriminant, since
// the rebuild keeps only the elements both vectors hold. True where `table`
// is null.
static bool otherElementsCopyFaithfully(const reflection::Schema* schema,
                                        const reflection::Object* tableDef,
                                        const reflection::Field* fieldDef,
                                        const Table* table, uint64_t index) {
  if (table == nullptr) {
    return true;
  }
  const auto* type = fieldDef->type();
  if (type->element() == reflection::Obj) {
    const auto* elementDef = schema->objects()->Get(type->index());
    const auto* vector = getFieldVT(table, fieldDef);
    if (elementDef->is_struct() or vector == nullptr) {
      return true;
    }
    for (uoffset_t i = 0; i < vector->size(); i++) {
      if (i != index
          and not copiesFaithfully(schema, elementDef, vector->Get(i))) {
        return false;
      }
    }
    return true;
  }
  if (type->element() == reflection::Union) {
    const auto* vector = getFieldVT(table, fieldDef);
    const auto* types =
        getFieldVI<uint8_t>(table, getUnionTypeField(tableDef, fieldDef));
    if (vector == nullptr and types == nullptr) {
      return true;
    }
    if (vector == nullptr or types == nullptr
        or vector->size() != types->size()) {
      return false;
    }
    for (uoffset_t i = 0; i < vector->size(); i++) {
      if (i != index
          and not unionValueCopiesFaithfully(schema, type->index(),
                                             types->Get(i), vector->Get(i))) {
        return false;
      }
    }
  }
  return true;
}

// `rest` is the path past `fieldDef`, a vector field of `tableDef`; `table` is
// null where the buffer stores no such vector.
static ApplyOutcome classifyDeleteInVector(const reflection::Schema* schema,
                                           const reflection::Object* tableDef,
                                           const reflection::Field* fieldDef,
                                           const Table* table,
                                           std::span<const uint32_t> rest) {
  if (rest.empty()) {
    return storedIf(table != nullptr);
  }
  if (isWideOffsetField(fieldDef)) {
    // Its elements are read through 32-bit accessors; only the whole vector
    // is removed.
    return ApplyOutcome::Refused;
  }
  const auto index = rest.front();
  const auto deeper = rest.subspan(1);
  const auto elementType = fieldDef->type()->element();
  const auto othersFaithful =
      otherElementsCopyFaithfully(schema, tableDef, fieldDef, table, index);
  if (elementType == reflection::Obj) {
    const auto* elementDef = schema->objects()->Get(fieldDef->type()->index());
    if (elementDef->is_struct()) {
      // A struct cannot lose a member.
      if (not deeper.empty()) {
        return ApplyOutcome::Refused;
      }
      const auto* vector = getFieldVA(table, fieldDef);
      return storedIf(vector != nullptr and index < vector->size());
    }
    const auto* vector = getFieldVT(table, fieldDef);
    const auto* element = (vector != nullptr and index < vector->size())
                              ? vector->Get(index)
                              : nullptr;
    return refusedUnlessFaithful(
        deeper.empty() ? storedIf(element != nullptr)
                       : classifyDelete(schema, elementDef, element, deeper),
        othersFaithful);
  }
  if (elementType == reflection::Union) {
    const auto* vector = getFieldVT(table, fieldDef);
    const auto* types =
        getFieldVI<uint8_t>(table, getUnionTypeField(tableDef, fieldDef));
    const auto held = vector != nullptr and types != nullptr
                      and index < std::min(vector->size(), types->size());
    if (deeper.empty()) {
      return refusedUnlessFaithful(storedIf(held), othersFaithful);
    }
    const auto member = deeper.front();
    const auto* memberDef =
        getUnionTableDefFromEnumIndex(schema, fieldDef, member);
    if (memberDef == nullptr) {
      return ApplyOutcome::Refused;
    }
    const auto holdsMember = held and types->Get(index) == member;
    if (deeper.size() == 1) {
      return refusedUnlessFaithful(storedIf(holdsMember), othersFaithful);
    }
    return refusedUnlessFaithful(
        classifyDelete(schema, memberDef,
                       holdsMember ? vector->Get(index) : nullptr,
                       deeper.subspan(1)),
        othersFaithful);
  }
  // A scalar or a string, which holds nothing to delete.
  if (not deeper.empty()) {
    return ApplyOutcome::Refused;
  }
  const auto* vector = getFieldVA(table, fieldDef);
  return storedIf(vector != nullptr and index < vector->size());
}

// What a delete of `fieldDef`, a field of `tableDef`, or of what `rest` names
// inside it, comes to in `table`.
static ApplyOutcome classifyDeleteField(const reflection::Schema* schema,
                                        const reflection::Object* tableDef,
                                        const reflection::Field* fieldDef,
                                        const Table* table,
                                        std::span<const uint32_t> rest) {
  if (rest.empty() and fieldDef->required()) return ApplyOutcome::Refused;
  const auto stored = storesField(table, fieldDef);
  const auto* type = fieldDef->type();
  switch (type->base_type()) {
    case reflection::Obj: {
      const auto* subDef = schema->objects()->Get(type->index());
      if (rest.empty()) {
        return storedIf(stored);
      }
      if (subDef->is_struct()) {
        return ApplyOutcome::Refused;
      }
      return classifyDelete(schema, subDef, storedSubtable(table, fieldDef),
                            rest);
    }
    case reflection::Union: {
      if (rest.empty()) {
        return storedIf(stored);
      }
      const auto member = rest.front();
      const auto* memberDef =
          getUnionTableDefFromEnumIndex(schema, fieldDef, member);
      if (memberDef == nullptr) {
        return ApplyOutcome::Refused;
      }
      const auto held =
          stored and storedUnionMember(tableDef, fieldDef, table) == member;
      if (rest.size() == 1) {
        return held and fieldDef->required() ? ApplyOutcome::Refused
                                             : storedIf(held);
      }
      return classifyDelete(schema, memberDef,
                            held ? GetFieldT(*table, *fieldDef) : nullptr,
                            rest.subspan(1));
    }
    case reflection::Vector:
    case reflection::Vector64:
      return classifyDeleteInVector(schema, tableDef, fieldDef,
                                    stored ? table : nullptr, rest);
    case reflection::Array:
      return ApplyOutcome::Refused;
    default:
      return rest.empty() ? storedIf(stored) : ApplyOutcome::Refused;
  }
}

// What a delete along `path` comes to in `table`, a table of `tableDef` or
// null where the buffer stores none. The path is checked against the schema
// whether or not what it names is stored, so a delete the schema cannot serve
// is Refused even where there is nothing to delete. The fields of `table` the
// path does not name are copied, so a delete is Refused where one of them
// does not copy faithfully.
ApplyOutcome classifyDelete(const reflection::Schema* schema,
                            const reflection::Object* tableDef,
                            const Table* table,
                            std::span<const uint32_t> path) {
  if (path.empty()) {
    return ApplyOutcome::Refused;
  }
  const auto* fieldDef = fieldAtOffset(tableDef, path.front());
  if (fieldDef == nullptr or isDiscriminator(fieldDef)) {
    return ApplyOutcome::Refused;
  }
  return refusedUnlessFaithful(
      classifyDeleteField(schema, tableDef, fieldDef, table, path.subspan(1)),
      copiesFaithfully(schema, tableDef, table, fieldDef));
}

ApplyOutcome classifyPut(const reflection::Schema* schema,
                         const reflection::Object* tableDef, const Table* table,
                         std::span<const uint8_t> payload,
                         std::span<const uint32_t> path, uint64_t growthBudget);

// Whether `payload` is a flatbuffer whose root is a table of `tableDef` that
// the builders copy as it was written (see verifyTableBuffer). `payload` must
// already be aligned (see alignPayload).
static bool tablePayloadFits(const reflection::Schema* schema,
                             const reflection::Object* tableDef,
                             std::span<const uint8_t> payload) {
  return verifyTableBuffer(schema, tableDef, payload);
}

// Whether a whole-vector payload for a vector of tables of `tableDef` is a
// list of the flatbuffers that build its elements.
static bool tableListFits(const reflection::Schema* schema,
                          const reflection::Object* tableDef,
                          flexbuffers::Reference root) {
  if (root.GetType() != flexbuffers::FBT_VECTOR) {
    return false;
  }
  const auto elements = root.AsVector();
  auto storage = std::vector<PayloadWord>{};
  for (size_t i = 0; i < elements.size(); i++) {
    if (not elements[i].IsBlob()) {
      return false;
    }
    const auto blob = elements[i].AsBlob();
    if (not tablePayloadFits(
            schema, tableDef,
            alignPayload(std::span{blob.data(), blob.size()}, storage))) {
      return false;
    }
  }
  return true;
}

// The most bytes the vector of `type` that `root`, a whole-vector payload the
// classify pass accepted, builds, which a payload's size does not bound: each
// of its elements may be an offset to one shared string or table, which the
// builders copy once per element. A table is counted as its flatbuffer's
// bytes.
static uint64_t wholeVectorBytes(const reflection::Type* type,
                                 flexbuffers::Reference root) {
  const auto elements = root.AsVector();
  if (IsScalar(type->element())) {
    return uint64_t{elements.size()} * GetTypeSize(type->element());
  }
  auto bytes = uint64_t{0};
  for (size_t i = 0; i < elements.size(); i++) {
    const auto element = elements[i];
    const auto size = (type->element() == reflection::String)
                          ? element.AsString().size()
                          : element.AsBlob().size();
    bytes += uint64_t{size} + kMostBytesPerPaddedOffsetElement;
  }
  return bytes;
}

// `rest` is the path past `fieldDef`, a vector field of `tableDef`; `table` is
// null where the buffer stores no such vector.
static ApplyOutcome classifyPutInVector(const reflection::Schema* schema,
                                        const reflection::Object* tableDef,
                                        const reflection::Field* fieldDef,
                                        const Table* table,
                                        std::span<const uint8_t> payload,
                                        std::span<const uint32_t> rest,
                                        uint64_t growthBudget) {
  const auto* type = fieldDef->type();
  const auto elementType = type->element();
  const auto* elementDef = (elementType == reflection::Obj)
                               ? schema->objects()->Get(type->index())
                               : nullptr;
  if (type->base_type() == reflection::Vector64
      or (isWideOffsetField(fieldDef) and not rest.empty())) {
    // A vector held through a 64-bit offset with a 32-bit length is written
    // whole; its elements, and a vector with a 64-bit length, are read and
    // written through 32-bit accessors.
    return ApplyOutcome::Refused;
  }
  if (elementDef != nullptr and elementDef->is_struct()) {
    if (rest.empty()) {
      return appliedIf(flexPayloadFits(payload, [&](auto root) {
        return payloadFits(schema, type, false, root)
               and structVectorCanHold(elementDef, root.AsVector().size(),
                                       growthBudget);
      }));
    }
    if (not structVectorCanGrowTo(elementDef, rest.front(), growthBudget)) {
      return ApplyOutcome::Refused;
    }
    return appliedIf(flexPayloadFits(payload, [&](auto root) {
      auto image = std::vector<uint8_t>(elementDef->bytesize());
      return writeStructElementPayload(schema, elementDef, image,
                                       rest.subspan(1), root);
    }));
  }
  if (rest.empty()) {
    if (elementType == reflection::Union) {
      // The members' types live in a second vector no payload carries.
      return ApplyOutcome::Refused;
    }
    return appliedIf(flexPayloadFits(payload, [&](auto root) {
      const auto fits = (elementDef != nullptr)
                            ? tableListFits(schema, elementDef, root)
                            : payloadFits(schema, type, false, root);
      return fits and wholeVectorBytes(type, root) <= growthBudget;
    }));
  }
  const auto index = rest.front();
  const auto deeper = rest.subspan(1);
  if (not vectorCanGrowTo(elementType, index, growthBudget)) {
    return ApplyOutcome::Refused;
  }
  // What the path reaches inside the element is built beside the vector, so
  // it shares what the vector leaves of the budget.
  const auto deeperBudget = growthBudget - grownVectorBytes(elementType, index);
  const auto othersFaithful =
      otherElementsCopyFaithfully(schema, tableDef, fieldDef, table, index);
  if (elementDef != nullptr) {
    const auto* vector = getFieldVT(table, fieldDef);
    if (index > (vector ? vector->size() : 0U)
        and not canCreateTable(elementDef))
      return ApplyOutcome::Refused;
    const auto* element = (vector != nullptr and index < vector->size())
                              ? vector->Get(index)
                              : nullptr;
    return refusedUnlessFaithful(
        classifyPut(schema, elementDef, element, payload, deeper, deeperBudget),
        othersFaithful);
  }
  if (elementType == reflection::Union) {
    if (deeper.empty()) {
      return ApplyOutcome::Refused;
    }
    const auto member = deeper.front();
    const auto* memberDef =
        getUnionTableDefFromEnumIndex(schema, fieldDef, member);
    if (memberDef == nullptr) {
      return ApplyOutcome::Refused;
    }
    const auto* vector = getFieldVT(table, fieldDef);
    const auto* types =
        getFieldVI<uint8_t>(table, getUnionTypeField(tableDef, fieldDef));
    if (index > (vector ? vector->size() : 0U)
        and firstTableMember(schema, fieldDef) == 0)
      return ApplyOutcome::Refused;
    const auto holdsMember = vector != nullptr and types != nullptr
                             and index < std::min(vector->size(), types->size())
                             and types->Get(index) == member;
    return refusedUnlessFaithful(
        classifyPut(schema, memberDef,
                    holdsMember ? vector->Get(index) : nullptr, payload,
                    deeper.subspan(1), deeperBudget),
        othersFaithful);
  }
  if (not deeper.empty()) {
    return ApplyOutcome::Refused;
  }
  return appliedIf(flexPayloadFits(payload, [&](auto root) {
    return payloadFits(schema, type, true, root);
  }));
}

// What a put of `payload` into `fieldDef`, a field of `tableDef`, or into
// what `rest` names inside it, comes to in `table`.
static ApplyOutcome classifyPutField(const reflection::Schema* schema,
                                     const reflection::Object* tableDef,
                                     const reflection::Field* fieldDef,
                                     const Table* table,
                                     std::span<const uint8_t> payload,
                                     std::span<const uint32_t> rest,
                                     uint64_t growthBudget) {
  const auto* type = fieldDef->type();
  switch (type->base_type()) {
    case reflection::Obj: {
      const auto* subDef = schema->objects()->Get(type->index());
      if (subDef->is_struct()) {
        return appliedIf(flexPayloadFits(payload, [&](auto root) {
          auto image = std::vector<uint8_t>(subDef->bytesize());
          return writeStructPayload(schema, subDef, image, rest, root);
        }));
      }
      return classifyPut(schema, subDef, storedSubtable(table, fieldDef),
                         payload, rest, growthBudget);
    }
    case reflection::Union: {
      if (rest.empty()) {
        return ApplyOutcome::Refused;
      }
      const auto member = rest.front();
      const auto* memberDef =
          getUnionTableDefFromEnumIndex(schema, fieldDef, member);
      if (memberDef == nullptr) {
        return ApplyOutcome::Refused;
      }
      const auto held =
          storesField(table, fieldDef)
          and storedUnionMember(tableDef, fieldDef, table) == member;
      return classifyPut(schema, memberDef,
                         held ? GetFieldT(*table, *fieldDef) : nullptr, payload,
                         rest.subspan(1), growthBudget);
    }
    case reflection::Vector:
    case reflection::Vector64:
      return classifyPutInVector(schema, tableDef, fieldDef,
                                 storesField(table, fieldDef) ? table : nullptr,
                                 payload, rest, growthBudget);
    case reflection::Array:
      return ApplyOutcome::Refused;
    default:
      return appliedIf(rest.empty()
                       and flexPayloadFits(payload, [&](auto root) {
                             return payloadFits(schema, type, false, root);
                           }));
  }
}

// What a put along `path` comes to in `table`, a table of `tableDef` or null
// where the buffer stores none. A put creates what it reaches through, so it
// is only ever Applied or Refused. A path that ends at a table carries a
// flatbuffer payload, verified as that table; every other payload is a
// flexbuffer, checked against the type it is written as. The fields of
// `table` the path does not name are copied, so a put is Refused where one of
// them does not copy faithfully. A vector it grows, or builds whole of
// structs, may take `growthBudget` bytes (see vectorGrowthBudget); the builders
// grow every vector a put classified Applied grows.
ApplyOutcome classifyPut(const reflection::Schema* schema,
                         const reflection::Object* tableDef, const Table* table,
                         std::span<const uint8_t> payload,
                         std::span<const uint32_t> path,
                         uint64_t growthBudget) {
  if (path.empty()) {
    return appliedIf(tablePayloadFits(schema, tableDef, payload));
  }
  const auto* fieldDef = fieldAtOffset(tableDef, path.front());
  if (fieldDef == nullptr or isDiscriminator(fieldDef)) {
    return ApplyOutcome::Refused;
  }
  if (table == nullptr and not canCreateTable(tableDef, fieldDef))
    return ApplyOutcome::Refused;
  return refusedUnlessFaithful(
      classifyPutField(schema, tableDef, fieldDef, table, payload,
                       path.subspan(1), growthBudget),
      copiesFaithfully(schema, tableDef, table, fieldDef));
}

// The offsets an operation carries, which `wellFormed` checks it does.
std::span<const uint32_t> operationPath(const Vector<uint32_t>* offsets) {
  return std::span{offsets->data(), offsets->size()};
}

// The payload a put carries, which `wellFormed` checks it does.
std::span<const uint8_t> operationPayload(const Put* put) {
  return std::span{put->payload()->data(), put->payload()->size()};
}

// ---------------------------------------------------------------------------
// Request shape
//
// What the schema alone decides about a request is checked once, before any
// operation is classified, so that the classify pass and the builders see
// only a request of the shape the parser writes: every operation present and
// of a type the union declares, with every member the parser writes, and
// every patch stopping at a table or struct. The paths of puts and deletes
// are resolved by the classify pass, against the buffer as well.
// ---------------------------------------------------------------------------

// The table or struct a patch along `path` from `objectDef` patches, or null
// where the path stops anywhere else -- at a scalar, a string, a whole
// vector, a union with no member named, or in an array -- or does not
// resolve. `objectDef` itself for an empty path.
static const reflection::Object* patchTarget(
    const reflection::Schema* schema, const reflection::Object* objectDef,
    std::span<const uint32_t> path) {
  const auto* current = objectDef;
  // The table member of the union `fieldDef` names that the next step names,
  // consuming the step; null where there is none.
  const auto takeMember =
      [&](const reflection::Field* fieldDef) -> const reflection::Object* {
    if (path.empty()) {
      return nullptr;
    }
    const auto member = path.front();
    path = path.subspan(1);
    return getUnionTableDefFromEnumIndex(schema, fieldDef, member);
  };
  while (not path.empty()) {
    const auto* fieldDef = fieldAtOffset(current, path.front());
    path = path.subspan(1);
    if (fieldDef == nullptr or isDiscriminator(fieldDef)) {
      return nullptr;
    }
    const auto* type = fieldDef->type();
    switch (type->base_type()) {
      case reflection::Obj:
        current = schema->objects()->Get(type->index());
        break;
      case reflection::Union:
        current = takeMember(fieldDef);
        break;
      case reflection::Vector:
        if (path.empty()) {
          return nullptr;
        }
        path = path.subspan(1);
        if (type->element() == reflection::Obj) {
          current = schema->objects()->Get(type->index());
        } else if (type->element() == reflection::Union) {
          current = takeMember(fieldDef);
        } else {
          return nullptr;
        }
        break;
      default:
        return nullptr;
    }
    if (current == nullptr) {
      return nullptr;
    }
  }
  return current;
}

// Whether `operation`, of type `type`, is of the shape the parser writes,
// its path relative to `objectDef`: a put carries a path and a payload, a
// delete a path, and a patch a path to a table or struct (see patchTarget)
// and one type for each of its operations, each of this shape relative to
// what the patch patches.
bool wellFormed(const reflection::Schema* schema,
                const reflection::Object* objectDef, Operation type,
                const void* operation) {
  if (operation == nullptr) {
    return false;
  }
  switch (type) {
    case Operation::Put: {
      const auto* put = static_cast<const Put*>(operation);
      return put->offsets() != nullptr and put->payload() != nullptr;
    }
    case Operation::Delete:
      return static_cast<const Delete*>(operation)->offsets() != nullptr;
    case Operation::Patch: {
      const auto* patch = static_cast<const Patch*>(operation);
      const auto* offsets = patch->offsets();
      const auto* types = patch->updates_type();
      const auto* updates = patch->updates();
      if (offsets == nullptr or types == nullptr or updates == nullptr
          or types->size() != updates->size()) {
        return false;
      }
      const auto* target = patchTarget(
          schema, objectDef, std::span{offsets->data(), offsets->size()});
      if (target == nullptr) {
        return false;
      }
      for (uoffset_t i = 0; i < updates->size(); i++) {
        if (not wellFormed(schema, target, types->Get(i), updates->Get(i))) {
          return false;
        }
      }
      return true;
    }
    default:
      return false;
  }
}

}  // namespace fbrequest::detail
