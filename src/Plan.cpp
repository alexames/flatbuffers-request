#include "ApplyInternal.hpp"
#include "SchemaPath.hpp"
namespace fbrequest::detail {
// ---------------------------------------------------------------------------
// Classification
//
// A request's path is resolved against the schema and the buffer before
// anything is built, so that one which does not make the edit it names leaves
// the caller's builder as it was. The builders below assume a request this
// classified Applied.
// ---------------------------------------------------------------------------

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

ApplyOutcome classifyDelete(layout::FieldIndex& lookup,
                            const reflection::Schema* schema,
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
    const auto* types = getFieldVI<uint8_t>(
        table, layout::discriminantField(tableDef, fieldDef));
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
static ApplyOutcome classifyDeleteInVector(layout::FieldIndex& lookup,
                                           const reflection::Schema* schema,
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
        deeper.empty()
            ? storedIf(element != nullptr)
            : classifyDelete(lookup, schema, elementDef, element, deeper),
        othersFaithful);
  }
  if (elementType == reflection::Union) {
    const auto* vector = getFieldVT(table, fieldDef);
    const auto* types = getFieldVI<uint8_t>(
        table, layout::discriminantField(tableDef, fieldDef));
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
        classifyDelete(lookup, schema, memberDef,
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
static ApplyOutcome classifyDeleteField(layout::FieldIndex& lookup,
                                        const reflection::Schema* schema,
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
      return classifyDelete(lookup, schema, subDef,
                            storedSubtable(table, fieldDef), rest);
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
      return classifyDelete(lookup, schema, memberDef,
                            held ? GetFieldT(*table, *fieldDef) : nullptr,
                            rest.subspan(1));
    }
    case reflection::Vector:
    case reflection::Vector64:
      return classifyDeleteInVector(lookup, schema, tableDef, fieldDef,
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
ApplyOutcome classifyDelete(layout::FieldIndex& lookup,
                            const reflection::Schema* schema,
                            const reflection::Object* tableDef,
                            const Table* table,
                            std::span<const uint32_t> path) {
  if (path.empty()) {
    return ApplyOutcome::Refused;
  }
  const auto* fieldDef = fieldAtOffset(tableDef, path.front(), &lookup);
  if (fieldDef == nullptr or layout::isDiscriminant(fieldDef)) {
    return ApplyOutcome::Refused;
  }
  return refusedUnlessFaithful(
      classifyDeleteField(lookup, schema, tableDef, fieldDef, table,
                          path.subspan(1)),
      copiesFaithfully(schema, tableDef, table, fieldDef));
}

ApplyOutcome classifyPut(layout::FieldIndex& lookup,
                         const reflection::Schema* schema,
                         const reflection::Object* tableDef, const Table* table,
                         WritePayload payload, std::span<const uint32_t> path,
                         GrowthBudget budget);

// Whether `payload` is a flatbuffer whose root is a table of `tableDef` that
// the builders copy as it was written (see verifyTableBuffer). `payload` must
// already be aligned (see alignPayload).
static bool tablePayloadFits(const reflection::Schema* schema,
                             const reflection::Object* tableDef,
                             std::span<const uint8_t> payload,
                             VectorLimit limit) {
  return verifyTableBuffer(schema, tableDef, payload, limit);
}

// Whether a whole-vector payload for a vector of tables of `tableDef` is a
// list of the flatbuffers that build its elements.
static bool tableListFits(const reflection::Schema* schema,
                          const reflection::Object* tableDef,
                          flexbuffers::Reference root, VectorLimit limit) {
  if (!isList(root)) {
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
            alignPayload(std::span{blob.data(), blob.size()}, storage),
            limit)) {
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
static ApplyOutcome classifyPutInVector(
    layout::FieldIndex& lookup, const reflection::Schema* schema,
    const reflection::Object* tableDef, const reflection::Field* fieldDef,
    const Table* table, WritePayload payload, std::span<const uint32_t> rest,
    GrowthBudget budget) {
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
  const bool structs = elementDef && elementDef->is_struct();
  const auto stride = structs ? static_cast<size_t>(elementDef->bytesize())
                      : IsScalar(elementType) ? GetTypeSize(elementType)
                                              : sizeof(uoffset_t);
  const bool inserting = payload.insertsHere(elementType, rest);
  uint64_t last = rest.empty() ? 0 : rest.front();
  if (!rest.empty()) {
    const auto* existing = getFieldVA(table, fieldDef);
    const auto previous = existing ? existing->size() : 0U;
    if (inserting) {
      if (rest.front() > previous) {
        if (budget.perVector.usage) budget.perVector.usage->pastEnd = true;
        return ApplyOutcome::Refused;
      }
      last = previous;
    } else if (payload.inserting && rest.front() >= previous) {
      return ApplyOutcome::NotStored;
    }
    const auto count = last + 1;
    // The aggregate allowance also covers empty strings and tables created
    // to fill gaps. Offsets and union tags are already charged separately.
    const bool offsets = !structs && !IsScalar(elementType);
    const auto paddingExtra =
        offsets ? kMostBytesPerPaddedOffsetElement - sizeof(uoffset_t)
                      - (elementType == reflection::Union ? sizeof(uint8_t) : 0)
                : 0;
    if (!budget.perVector.charge(count, stride, previous, paddingExtra)
        || (elementType == reflection::Union
            && !budget.perVector.charge(count, sizeof(uint8_t), previous)))
      return ApplyOutcome::Refused;
  }
  if (structs) {
    if (rest.empty()) {
      return appliedIf(flexPayloadFits(payload.bytes, [&](auto root) {
        return payloadFits(schema, type, false, root)
               and budget.perVector.charge(root.AsVector().size(), stride)
               and structVectorCanHold(elementDef, root.AsVector().size(),
                                       budget.remaining);
      }));
    }
    if (not structVectorCanGrowTo(elementDef, last, budget.remaining)) {
      return ApplyOutcome::Refused;
    }
    return appliedIf(flexPayloadFits(payload.bytes, [&](auto root) {
      auto image = std::vector<uint8_t>(elementDef->bytesize());
      if (inserting)
        return writeStructVectorPayload(schema, elementDef, image, root);
      return writeStructElementPayload(schema, elementDef, image,
                                       rest.subspan(1), root);
    }));
  }
  if (rest.empty()) {
    if (elementType == reflection::Union) {
      // The members' types live in a second vector no payload carries.
      return ApplyOutcome::Refused;
    }
    return appliedIf(flexPayloadFits(payload.bytes, [&](auto root) {
      const auto fits =
          (elementDef != nullptr)
              ? tableListFits(schema, elementDef, root, budget.perVector)
              : payloadFits(schema, type, false, root);
      return fits and budget.perVector.charge(root.AsVector().size(), stride)
             and wholeVectorBytes(type, root) <= budget.remaining;
    }));
  }
  const auto index = rest.front();
  const auto deeper = rest.subspan(1);
  if (not vectorCanGrowTo(elementType, last, budget.remaining)) {
    return ApplyOutcome::Refused;
  }
  // What the path reaches inside the element is built beside the vector, so
  // it shares what the vector leaves of the budget.
  const auto deeperBudget = budget.after(grownVectorBytes(elementType, last));
  const auto othersFaithful = otherElementsCopyFaithfully(
      schema, tableDef, fieldDef, table, inserting ? last : index);
  if (elementDef != nullptr) {
    const auto* vector = getFieldVT(table, fieldDef);
    if (index > (vector ? vector->size() : 0U)
        and not canCreateTable(elementDef))
      return ApplyOutcome::Refused;
    const auto* element = (vector != nullptr and index < vector->size())
                              ? vector->Get(index)
                              : nullptr;
    return refusedUnlessFaithful(
        classifyPut(lookup, schema, elementDef, element, payload, deeper,
                    deeperBudget),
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
    const auto* types = getFieldVI<uint8_t>(
        table, layout::discriminantField(tableDef, fieldDef));
    if (index > (vector ? vector->size() : 0U)
        and firstTableMember(schema, fieldDef) == 0)
      return ApplyOutcome::Refused;
    const auto holdsMember = vector != nullptr and types != nullptr
                             and index < std::min(vector->size(), types->size())
                             and types->Get(index) == member;
    return refusedUnlessFaithful(
        classifyPut(lookup, schema, memberDef,
                    holdsMember ? vector->Get(index) : nullptr, payload,
                    deeper.subspan(1), deeperBudget),
        othersFaithful);
  }
  if (not deeper.empty()) {
    return ApplyOutcome::Refused;
  }
  return appliedIf(flexPayloadFits(payload.bytes, [&](auto root) {
    return payloadFits(schema, type, true, root);
  }));
}

// What a put of `payload` into `fieldDef`, a field of `tableDef`, or into
// what `rest` names inside it, comes to in `table`.
static ApplyOutcome classifyPutField(layout::FieldIndex& lookup,
                                     const reflection::Schema* schema,
                                     const reflection::Object* tableDef,
                                     const reflection::Field* fieldDef,
                                     const Table* table, WritePayload payload,
                                     std::span<const uint32_t> rest,
                                     GrowthBudget budget) {
  const auto* type = fieldDef->type();
  switch (type->base_type()) {
    case reflection::Obj: {
      const auto* subDef = schema->objects()->Get(type->index());
      if (subDef->is_struct()) {
        return appliedIf(flexPayloadFits(payload.bytes, [&](auto root) {
          auto image = std::vector<uint8_t>(subDef->bytesize());
          return writeStructPayload(schema, subDef, image, rest, root);
        }));
      }
      return classifyPut(lookup, schema, subDef,
                         storedSubtable(table, fieldDef), payload, rest,
                         budget);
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
      return classifyPut(lookup, schema, memberDef,
                         held ? GetFieldT(*table, *fieldDef) : nullptr, payload,
                         rest.subspan(1), budget);
    }
    case reflection::Vector:
    case reflection::Vector64:
      // The tag writer reads the original table even when the values
      // vector is missing. Only an empty tag vector can grow from zero.
      if (type->element() == reflection::Union && table
          && !storesField(table, fieldDef)
          && !fieldCopiesFaithfully(
              schema, tableDef, table,
              layout::discriminantField(tableDef, fieldDef)))
        return ApplyOutcome::Refused;
      return classifyPutInVector(lookup, schema, tableDef, fieldDef,
                                 storesField(table, fieldDef) ? table : nullptr,
                                 payload, rest, budget);
    case reflection::Array:
      return ApplyOutcome::Refused;
    default:
      return appliedIf(rest.empty()
                       and flexPayloadFits(payload.bytes, [&](auto root) {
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
// structs, must fit both vector limits; the builders
// grow every vector a put classified Applied grows.
ApplyOutcome classifyPut(layout::FieldIndex& lookup,
                         const reflection::Schema* schema,
                         const reflection::Object* tableDef, const Table* table,
                         WritePayload payload, std::span<const uint32_t> path,
                         GrowthBudget budget) {
  if (path.empty()) {
    return appliedIf(
        tablePayloadFits(schema, tableDef, payload.bytes, budget.perVector));
  }
  const auto* fieldDef = fieldAtOffset(tableDef, path.front(), &lookup);
  if (fieldDef == nullptr or layout::isDiscriminant(fieldDef)) {
    return ApplyOutcome::Refused;
  }
  if (!table && payload.inserting) return ApplyOutcome::NotStored;
  if (table == nullptr and not canCreateTable(tableDef, fieldDef))
    return ApplyOutcome::Refused;
  return refusedUnlessFaithful(
      classifyPutField(lookup, schema, tableDef, fieldDef, table, payload,
                       path.subspan(1), budget),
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
// Retain offsets for diagnostics even if the payload is missing.
DecodedOperation decodeOperation(Operation type, const void* op) {
  if (!op) return {};
  switch (type) {
    case Operation::Insert:
    case Operation::Put: {
      const auto write = wireWrite(type, op);
      return {write.offsets, nullptr, !write.payload};
    }
    case Operation::Delete:
      return {static_cast<const Delete*>(op)->offsets()};
    case Operation::Patch: {
      const auto* patch = static_cast<const Patch*>(op);
      return {patch->offsets(), patch};
    }
    default:
      return {};
  }
}

// Replay the failing branch only. Limit diagnostic
// work even if the request failed the path-length check itself.
void locateError(const reflection::Schema& schema, RequestView request,
                 Error& error) {
  layout::FieldIndex lookup;
  const auto* scope = schema.root_table();
  auto type = request.operation();
  const auto* op = request.serialized().operation();
  for (auto index : error.operations) {
    if (!op || type != Operation::Patch) return;
    const auto* patch = static_cast<const Patch*>(op);
    if (!patch->offsets() || !patch->updates() || !patch->updates_type()
        || index >= patch->updates()->size()
        || index >= patch->updates_type()->size())
      return;
    const auto target =
        validatePath(&schema, scope, type, operationPath(patch->offsets()),
                     nullptr, nullptr, &lookup);
    if (!target || !target->object) return;
    scope = target->object;
    const auto i = static_cast<uoffset_t>(index);
    type = patch->updates_type()->Get(i);
    op = patch->updates()->Get(i);
  }
  const auto* offsets = decodeOperation(type, op).offsets;
  if (!offsets) return;
  if (type == Operation::Insert && error.code == ErrorCode::NotStored)
    error.message = "the insertion parent is missing";
  auto path = operationPath(offsets);
  error.path.clear();
  constexpr size_t maxSteps = 256;
  const auto target = validatePath(&schema, scope, type,
                                   path.first(std::min(path.size(), maxSteps)),
                                   nullptr, &error.path, &lookup);
  if (path.size() > maxSteps) {
    error.path += "...";
    return;
  }
  // An envelope verifies offsets, not the payload. Distinguish malformed
  // FlexBuffers from refusals caused by the source or a fidelity constraint.
  if ((type == Operation::Put || type == Operation::Insert)
      && error.code == ErrorCode::Refused && target
      && target->payloadKind() != PayloadKind::Table) {
    const auto write = wireWrite(type, op);
    if (!write.payload) return;
    std::vector<PayloadWord> storage;
    const auto bytes = alignPayload(write.bytes(), storage);
    if (bytes.empty()
        || !flexbuffers::VerifyBuffer(bytes.data(), bytes.size())) {
      error.code = ErrorCode::InvalidValue;
      error.message = type == Operation::Insert
                          ? "malformed FlexBuffers insert payload"
                          : "malformed FlexBuffers put payload";
    }
  }
}

std::optional<Error> chargeOperation(Limits& remaining, size_t pathDepth,
                                     size_t patchDepth,
                                     std::optional<size_t> payloadBytes) {
  // Each packed operation has at least a table offset and a path vector
  // length, even when its path is empty. Replay can alias these objects.
  constexpr size_t minimumBytes =
      sizeof(flatbuffers::soffset_t) + sizeof(flatbuffers::uoffset_t);
  if (!remaining.maxOperations)
    return Error{ErrorCode::ResourceLimit, kOperationLimit};
  if (pathDepth > remaining.maxPathDepth)
    return Error{ErrorCode::ResourceLimit, kPathLimit};
  if (patchDepth > remaining.maxPatchDepth)
    return Error{ErrorCode::ResourceLimit, kPatchLimit};
  if (payloadBytes) {
    if (remaining.maxRequestBytes < minimumBytes
        || *payloadBytes > remaining.maxRequestBytes - minimumBytes)
      return Error{ErrorCode::ResourceLimit, kRequestBytes};
    remaining.maxRequestBytes -= minimumBytes + *payloadBytes;
  }
  --remaining.maxOperations;
  return {};
}

namespace {
// Run separate passes so structural errors and configured limits still
// precede schema validation. Only application checks created table depth.
struct OperationValidator {
  const reflection::Schema& schema;
  ValidationPhase phase;
  Limits* limits = nullptr;
  bool copying = false;
  layout::FieldIndex* fields = nullptr;

  std::expected<void, Error> visit(const reflection::Object* scope,
                                   Operation type, const void* operation,
                                   size_t pathDepth = 0, size_t depth = 0,
                                   size_t tableDepth = 1) {
    const auto malformed = [] {
      return std::unexpected(Error{ErrorCode::InvalidRequest,
                                   "missing or invalid operation data"});
    };
    if (!operation) return malformed();
    if (limits && !limits->maxOperations)
      return std::unexpected(Error{ErrorCode::ResourceLimit, kOperationLimit});
    const auto node = decodeOperation(type, operation);
    if (!node.offsets || node.missingPayload) return malformed();
    const auto path = operationPath(node.offsets);
    if (node.patch
        && (!node.patch->updates() || !node.patch->updates_type()
            || node.patch->updates()->size()
                   != node.patch->updates_type()->size()))
      return malformed();
    if (limits) {
      pathDepth += path.size();
      const size_t bytes =
          copying && (type == Operation::Put || type == Operation::Insert)
              ? wireWrite(type, operation).bytes().size()
              : 0;
      if (auto error = chargeOperation(
              *limits, pathDepth, depth + (node.patch != nullptr),
              copying ? std::optional{bytes} : std::nullopt))
        return std::unexpected(std::move(*error));
    } else {
      auto target = validatePath(&schema, scope, type, path, &tableDepth,
                                 nullptr, fields);
      if (!target) return std::unexpected(std::move(target.error()));
      scope = target->object;
      if (phase == ValidationPhase::Application
          && (type == Operation::Put || type == Operation::Insert)
          && tableDepth > flatbuffers::Verifier::Options{}.max_depth)
        return std::unexpected(
            Error{ErrorCode::ResourceLimit,
                  type == Operation::Insert
                      ? "insert path exceeds verifier table depth"
                      : "put path exceeds verifier table depth"});
    }
    if (!node.patch) return {};
    const auto* types = node.patch->updates_type();
    const auto* updates = node.patch->updates();
    for (uoffset_t i = 0; i < updates->size(); ++i) {
      auto child = visit(scope, types->Get(i), updates->Get(i), pathDepth,
                         depth + 1, tableDepth);
      if (!child) {
        auto& indices = child.error().operations;
        indices.insert(indices.begin(), i);
        return child;
      }
    }
    return {};
  }
};
}  // namespace

bool wellFormed(layout::FieldIndex& lookup, const reflection::Schema* schema,
                const reflection::Object* objectDef, Operation type,
                const void* operation, ValidationPhase phase,
                std::optional<Error>* error) {
  auto result =
      OperationValidator{*schema, phase, nullptr, false, &lookup}.visit(
          objectDef, type, operation);
  if (!result && error) *error = std::move(result.error());
  return result.has_value();
}
std::expected<void, Error> checkRequestLimits(const reflection::Schema& schema,
                                              RequestView request,
                                              const Limits& limits) {
  if (request.bytes().size() > limits.maxRequestBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, detail::kRequestBytes});
  // The input size is exact. Only charge bytes when creating new copies.
  auto remaining = limits;
  return chargeRequest(schema, request, remaining, 0);
}

std::expected<void, Error> chargeRequest(const reflection::Schema& schema,
                                         RequestView request, Limits& remaining,
                                         size_t enclosingPatches) {
  OperationValidator validator{schema, ValidationPhase::Construction,
                               &remaining, enclosingPatches != 0};
  auto check =
      validator.visit(schema.root_table(), request.operation(),
                      request.serialized().operation(), 0, enclosingPatches);
  if (!check) detail::locateError(schema, request, check.error());
  return check;
}

}  // namespace fbrequest::detail
