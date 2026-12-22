#include <cassert>

#include "ApplyInternal.hpp"

namespace fbrequest::detail {
// ---------------------------------------------------------------------------
// Patch
//
// A Patch navigates via `offsets` to a subobject and applies a list of nested
// operations (Put / Patch / Delete) to it. Each nested operation's offsets are
// relative to the patched subobject, so applying it is equivalent to applying
// the operation to the root with the patch's offsets prepended. Operations are
// applied in sequence, threading the result of each into the next, so a Patch
// can carry multiple independent updates.
// ---------------------------------------------------------------------------

#ifdef FBREQUEST_MEASURE_PATCH_BYTES
thread_local uint64_t patchScratchBytes = 0;
#endif

static flatbuffers::DetachedBuffer releaseScratch(FlatBufferBuilder& builder) {
#ifdef FBREQUEST_MEASURE_PATCH_BYTES
  patchScratchBytes += builder.GetSize();
#endif
  return builder.Release();
}

static std::vector<uint32_t> concatPath(std::span<const uint32_t> prefix,
                                        const Vector<uint32_t>* offsets) {
  auto full = std::vector<uint32_t>(prefix.begin(), prefix.end());
  full.insert(full.end(), offsets->begin(), offsets->end());
  return full;
}

// A stored scalar is fixed-width. Never follow a union, allocate a
// missing field, or grow a vector in this path. The checked put classifier
// still validates every payload and charges the normal intermediate budget.
struct ScalarSlot {
  const uint8_t* address = nullptr;
  reflection::BaseType type = reflection::None;
};

static ScalarSlot storedScalar(layout::FieldIndex& lookup,
                               const reflection::Schema* schema,
                               const Table* table,
                               std::span<const uint32_t> path) {
  const auto* object = schema->root_table();
  while (table && !path.empty()) {
    const auto* field = fieldAtOffset(object, path.front(), &lookup);
    if (!field || layout::isDiscriminant(field) || field->offset64()) return {};
    const auto* type = field->type();
    const auto kind = type->base_type();
    path = path.subspan(1);
    if (IsScalar(kind) && path.empty())
      return {table->GetAddressOf(field->offset()), kind};
    if (kind == reflection::Vector && IsScalar(type->element())
        && path.size() == 1) {
      const auto* vector = getFieldVA(table, field);
      if (!vector || path.front() >= vector->size()) return {};
      return {vector->Data() + path.front() * GetTypeSize(type->element()),
              type->element()};
    }
    if (kind != reflection::Obj) return {};
    object = schema->objects()->Get(type->index());
    if (object->is_struct()) return {};
    table = table->GetPointer<const Table*>(field->offset());
  }
  return {};
}

using ScalarSlots = std::array<ScalarSlot, 32>;

// Only sibling writes can share the first intermediate. Identical path
// prefixes mean each rebuild would use the same field traversal, layout
// and size. The first put has already copied each table and vector into
// private storage, including separate copies of aliased source tables.
static bool planStoredScalars(layout::FieldIndex& lookup,
                              const reflection::Schema* schema,
                              const Table* original, const Table* scratch,
                              std::span<const uint32_t> prefix,
                              const Vector<Operation>* types,
                              const Vector<flatbuffers::Offset<void>>* updates,
                              ScalarSlots& slots) {
  if (updates->size() < 2 || updates->size() > slots.size()
      || types->Get(0) != Operation::Put)
    return false;
  const auto pathOf = [&](uoffset_t i) {
    return operationPath(static_cast<const Put*>(updates->Get(i))->offsets());
  };
  const auto first = pathOf(0);
  if (first.empty()) return false;
  std::vector<uint32_t> full;
  if (!prefix.empty()) full.assign(prefix.begin(), prefix.end());
  for (uoffset_t i = 0; i < updates->size(); ++i) {
    if (types->Get(i) != Operation::Put) return false;
    const auto path = pathOf(i);
    if (path.size() != first.size()
        || !std::equal(first.begin(), first.end() - 1, path.begin()))
      return false;
    auto target = path;
    if (!prefix.empty()) {
      full.resize(prefix.size());
      full.insert(full.end(), path.begin(), path.end());
      target = full;
    }
    if (!i && !storedScalar(lookup, schema, original, target).address)
      return false;
    slots[i] = storedScalar(lookup, schema, scratch, target);
    if (!slots[i].address) return false;
    for (uoffset_t j = 0; j < i; ++j)
      if (slots[j].address == slots[i].address) return false;
  }
  return true;
}

// Scalar fields and elements of scalar vectors are emitted in the same
// field order as a deep copy. Union tags, on the other hand, are written
// alongside their payload by the edit builders and separately by a copy.
// Keep the normalizing copy for these and for composite replacements.
static bool directFinalPath(layout::FieldIndex& lookup,
                            const reflection::Object* root,
                            std::span<const uint32_t> path) {
  if (path.empty() || path.size() > 2) return false;
  const auto* field = fieldAtOffset(root, path.front(), &lookup);
  if (!field || field->offset64()) return false;
  const auto* type = field->type();
  if (path.size() == 1 ? !IsScalar(type->base_type())
                       : (type->base_type() != reflection::Vector
                          || !IsScalar(type->element())))
    return false;
  for (const auto* candidate : *root->fields())
    if (layout::isDiscriminant(candidate)) return false;
  return true;
}

// Once the first delete is classified, repeated deletes of that same
// scalar index remove a contiguous slice. The unchanged siblings have
// already passed the fidelity check. Defer short vectors to ordered
// execution so the first missing child and later refusals keep their indices.
static bool removesSlice(layout::FieldIndex& lookup,
                         const reflection::Object* root, const Table* source,
                         std::span<const uint32_t> path,
                         const Vector<Operation>* types,
                         const Vector<Offset<void>>* updates) {
  if (path.size() != 2 || !directFinalPath(lookup, root, path)) return false;
  const auto* vector =
      getFieldVA(source, fieldAtOffset(root, path.front(), &lookup));
  if (!vector || path[1] >= vector->size()
      || updates->size() > vector->size() - path[1])
    return false;
  for (uoffset_t i = 1; i < updates->size(); ++i) {
    if (types->Get(i) != Operation::Delete) return false;
    const auto* del = static_cast<const Delete*>(updates->Get(i));
    if (!std::ranges::equal(path, operationPath(del->offsets()))) return false;
  }
  return true;
}

struct FinalWrite {
  FlatBufferBuilder& builder;
  uoffset_t root = 0;
};

// Applies each operation in `updates` (prefixing its offsets with `prefix`) to
// the running table, leaving the accumulated flatbuffer in `result`. The first
// operation reads `sourceTable`; each subsequent one reads the previous
// result.
//
// Answers Refused as soon as one operation is Refused against the table it
// would edit. An operation that is NotStored builds nothing and leaves the
// running table as it was, and the rest are still checked, so that a later
// Refused one is not reported as NotStored; the list then answers NotStored.
// Only the outer list may write the last operation directly into final.
// Otherwise result holds the last successful intermediate, even when a
// missing delete requires a parent to continue checking for refusals.
//
// Charge the live patch intermediates to the cumulative growth guard.
// The per-vector cap remains unchanged across siblings and nested patches.
static ApplyOutcome applyOperationList(
    layout::FieldIndex& lookup, const reflection::Schema* schema,
    const Table* sourceTable, std::span<const uint32_t> prefix,
    const Vector<fbrequest::wire::Operation>* updateTypes,
    const Vector<flatbuffers::Offset<void>>* updates, BuildOptions build,
    GrowthBudget budget, flatbuffers::DetachedBuffer& result,
    std::vector<size_t>* failed, FinalWrite* final = nullptr,
    const reflection::Object* localRoot = nullptr) {
  const auto* rootDef = localRoot ? localRoot : schema->root_table();

  // An empty update list names no edit. It answers a standalone copy of the
  // source so every caller -- a nested empty patch included -- has a buffer
  // to thread onward.
  if (updates->size() == 0) {
    if (not copiesFaithfully(schema, rootDef, sourceTable)) {
      return ApplyOutcome::Refused;
    }
    FlatBufferBuilder builder(1024, build.budget);
    builder.Finish(Offset<Table>(
        copyTableDeep(builder, schema, rootDef, sourceTable, build)));
    result = releaseScratch(builder);
    return ApplyOutcome::Applied;
  }
  ScalarSlots slots;
  bool reuse = false;
  auto outcome = ApplyOutcome::Applied;
  const Table* source = sourceTable;
  // Takes `built` as the running table.
  const auto advance = [&](flatbuffers::DetachedBuffer built) {
    result = std::move(built);
    source = flatbuffers::GetAnyRoot(result.data());
  };
  for (uoffset_t i = 0; i < updates->size(); i++) {
    try {
      const auto* operation = updates->Get(i);
      // After classifying the last child there can be no later failure.
      // A previous missing delete still forbids touching the caller's builder.
      const bool commit =
          final && i + 1 == updates->size() && outcome == ApplyOutcome::Applied;
      // Keep the first missing delete unless a later refusal takes precedence.
      const auto record = [&](ApplyOutcome status,
                              std::vector<size_t> child = {}) {
        if (!failed || status == ApplyOutcome::Applied
            || (status == ApplyOutcome::NotStored
                && outcome == ApplyOutcome::NotStored))
          return;
        child.insert(child.begin(), i);
        *failed = std::move(child);
      };
      // editChild reattaches the final scratch table as a payload. A
      // child containing only strings may otherwise finish on a four-byte
      // boundary. Pad inside the budgeted builder before detaching it.
      const auto finish = [&](FlatBufferBuilder& builder, uoffset_t root) {
        if (localRoot && i + 1 == updates->size())
          builder.TrackMinAlign(kPayloadAlignment);
        builder.Finish(Offset<Table>(root));
        advance(releaseScratch(builder));
      };
      switch (updateTypes->Get(i)) {
        case Operation::Patch: {
          const auto* subpatch = static_cast<const Patch*>(operation);
          auto nested = flatbuffers::DetachedBuffer{};
          std::vector<size_t> child;
          const auto nestedOutcome = applyOperationList(
              lookup, schema, source, concatPath(prefix, subpatch->offsets()),
              subpatch->updates_type(), subpatch->updates(), build,
              budget.after(result.size()), nested, failed ? &child : nullptr);
          record(nestedOutcome, std::move(child));
          if (nestedOutcome == ApplyOutcome::Refused) {
            return ApplyOutcome::Refused;
          }
          if (nestedOutcome == ApplyOutcome::NotStored) {
            outcome = ApplyOutcome::NotStored;
          }
          if (nested.size() != 0) {
            advance(std::move(nested));
          }
          break;
        }
        case Operation::Insert:
        case Operation::Put: {
          const auto kind = updateTypes->Get(i);
          const auto write = wireWrite(kind, operation);
          auto storage = std::vector<PayloadWord>{};
          const WritePayload payload{alignPayload(write.bytes(), storage),
                                     kind == Operation::Insert};
          const auto path = concatPath(prefix, write.offsets);
          auto status = classifyPut(lookup, schema, rootDef, source, payload,
                                    path, budget.after(result.size()));
          record(status);
          if (status == ApplyOutcome::Refused) return status;
          if (status == ApplyOutcome::NotStored) {
            outcome = status;
            break;
          }
          if (reuse) {
            const auto [address, type] = slots[i];
            const auto bytes =
                scalarBytes(payloadFlexRoot(payload.bytes), type);
            // The addresses belong to this detached buffer, never the input.
            const auto offset = address - result.data();
            std::memcpy(result.data() + offset, bytes.data(),
                        GetTypeSize(type));
            break;
          }
          if (commit && directFinalPath(lookup, rootDef, path)) {
            final->root = applyRequestPut(final->builder, schema, rootDef,
                                          source, payload, path, build);
            return ApplyOutcome::Applied;
          }
          FlatBufferBuilder builder(1024, build.budget);
          finish(builder, applyRequestPut(builder, schema, rootDef, source,
                                          payload, path, build));
          if (build.optimizePatches && i == 0 && !localRoot)
            reuse = planStoredScalars(lookup, schema, sourceTable, source,
                                      prefix, updateTypes, updates, slots);
          break;
        }
        case Operation::Delete: {
          const auto* del = static_cast<const Delete*>(operation);
          const auto path = concatPath(prefix, del->offsets());
          const auto deleteOutcome =
              classifyDelete(lookup, schema, rootDef, source, path);
          record(deleteOutcome);
          if (deleteOutcome == ApplyOutcome::Refused) {
            return ApplyOutcome::Refused;
          }
          if (deleteOutcome == ApplyOutcome::NotStored) {
            outcome = ApplyOutcome::NotStored;
            break;
          }
          if (i == 0 && final && prefix.empty() && updates->size() > 1
              && removesSlice(lookup, rootDef, source, path, updateTypes,
                              updates)) {
            final->root =
                applyRequestDelete(final->builder, schema, rootDef, source,
                                   path, build, updates->size());
            return ApplyOutcome::Applied;
          }
          if (commit && directFinalPath(lookup, rootDef, path)) {
            final->root = applyRequestDelete(final->builder, schema, rootDef,
                                             source, path, build);
            return ApplyOutcome::Applied;
          }
          FlatBufferBuilder builder(1024, build.budget);
          finish(builder, applyRequestDelete(builder, schema, rootDef, source,
                                             path, build));
          break;
        }
        default:
          return ApplyOutcome::Refused;
      }
    } catch (BuilderBudget::Exceeded& failure) {
      failure.operations.insert(failure.operations.begin(), i);
      throw;
    }
  }
  return outcome;
}

// A bounded set of distinct scalar writes at the root observes no preceding
// edits. Validate every payload before copying the untouched offsets once.
// nullopt leaves ordered, nested or overlapping edits to the general path.
static std::optional<fbrequest::ApplyResult> batchScalars(
    layout::FieldIndex& lookup, FlatBufferBuilder& fbb,
    const reflection::Schema* schema, const Table* source, const Patch* patch,
    BuildOptions build, GrowthBudget budget, std::vector<size_t>* failed) {
  const auto count = patch->updates()->size();
  if (patch->offsets()->size() != 0 || count < 2 || count > 32)
    return std::nullopt;
  const auto* root = schema->root_table();
  struct Write {
    const reflection::Field* field;
    std::vector<PayloadWord> storage;
    std::span<const uint8_t> payload;
    std::span<const uint32_t> path;
  };
  std::vector<Write> writes;
  writes.reserve(count);
  for (uoffset_t i = 0; i < count; ++i) {
    if (patch->updates_type()->Get(i) != Operation::Put) return std::nullopt;
    const auto* put = static_cast<const Put*>(patch->updates()->Get(i));
    const auto path = operationPath(put->offsets());
    if (path.size() != 1) return std::nullopt;
    const auto* field = fieldAtOffset(root, path.front(), &lookup);
    if (!field || !flatbuffers::IsScalar(field->type()->base_type())
        || layout::isDiscriminant(field))
      return std::nullopt;
    if (std::any_of(writes.begin(), writes.end(),
                    [field](const Write& w) { return w.field == field; }))
      return std::nullopt;
    auto& write = writes.emplace_back();
    write.field = field;
    write.path = path;
    write.payload = alignPayload(operationPayload(put), write.storage);
    if (classifyPut(lookup, schema, root, source, {write.payload}, path, budget)
        != ApplyOutcome::Applied) {
      if (failed) failed->assign(1, i);
      return fbrequest::ApplyResult{};
    }
  }
  const auto& first = writes.front();
  auto offsets = applyRequestPut_GenerateOffsets(
      fbb, schema, root, source, {first.payload}, first.path, build);
  const auto start = fbb.StartTable();
  size_t index = 0;
  for (const auto* field : *root->fields()) {
    auto match =
        std::find_if(writes.begin(), writes.end(),
                     [field](const Write& w) { return w.field == field; });
    const auto& write = match == writes.end() ? first : *match;
    applyRequestPut_BuildTableField(fbb, schema, root, field, source,
                                    write.payload, write.path, offsets, index);
  }
  FLATBUFFERS_ASSERT(index == offsets.size());
  return fbrequest::ApplyResult{endTable(fbb, start, root, build),
                                ApplyOutcome::Applied};
}

// A scoped patch over one existing child can keep its intermediates local
// when no operation changes the path to a later target or charges vector
// growth. Restrict siblings to inline scalars and ordinary scalar vectors,
// excluding foreign table references, union pairs and wide offsets.
static std::optional<ApplyResult> editChild(
    layout::FieldIndex& lookup, FlatBufferBuilder& builder,
    const reflection::Schema* schema, const Table* source, const Patch* patch,
    BuildOptions build, GrowthBudget budget, std::vector<size_t>* failed) {
  if (patch->offsets()->size() != 1 || patch->updates()->size() < 2)
    return std::nullopt;
  const auto* root = schema->root_table();
  const auto* field = fieldAtOffset(root, patch->offsets()->Get(0), &lookup);
  if (!field || field->offset64()
      || field->type()->base_type() != reflection::Obj)
    return std::nullopt;
  const auto* def = layout::objectOf(schema, field->type());
  if (def->is_struct()) return std::nullopt;
  const auto* child = source->GetPointer<const Table*>(field->offset());
  if (!child) return std::nullopt;
  // This optimization targets the cost of repeatedly copying an untouched
  // scalar vector sibling into every patch intermediate, so it requires
  // one. Other reference siblings stay on the general path so this fast
  // path need not reason about aliases or cross-field string pooling.
  bool hasSibling = false;
  for (const auto* other : *root->fields()) {
    if (other == field || !source->CheckField(other->offset())) continue;
    if (other->offset64() || layout::isDiscriminant(other)) return std::nullopt;
    const auto* t = other->type();
    if (IsScalar(t->base_type())) continue;
    if (t->base_type() != reflection::Vector || !IsScalar(t->element()))
      return std::nullopt;
    hasSibling = true;
  }
  if (!hasSibling) return std::nullopt;

  bool stringEdit = false;
  for (uoffset_t i = 0; i < patch->updates()->size(); ++i) {
    auto type = patch->updates_type()->Get(i);
    if (type != Operation::Put && type != Operation::Delete)
      return std::nullopt;
    auto path =
        operationPath(decodeOperation(type, patch->updates()->Get(i)).offsets);
    if (path.empty()) return std::nullopt;
    const auto* current = child;
    const auto* object = def;
    while (!path.empty()) {
      const auto* target = fieldAtOffset(object, path.front(), &lookup);
      if (!target || target->offset64()) return std::nullopt;
      const auto kind = target->type()->base_type();
      path = path.subspan(1);
      if (path.empty()) {
        if (kind == reflection::String)
          stringEdit = true;
        else if (!IsScalar(kind))
          return std::nullopt;
        break;
      }
      if (kind != reflection::Obj) return std::nullopt;
      object = layout::objectOf(schema, target->type());
      if (object->is_struct()) return std::nullopt;
      current = current->GetPointer<const Table*>(target->offset());
      if (!current) return std::nullopt;
    }
  }
  if (!stringEdit || !copiesFaithfully(schema, root, source, field))
    return std::nullopt;
  // All checks and intermediate writes still run in order. Reattach the
  // finished child only on success, without charging its existing vectors
  // as a new replacement payload.
  flatbuffers::DetachedBuffer result;
  auto outcome = applyOperationList(
      lookup, schema, child, {}, patch->updates_type(), patch->updates(), build,
      budget, result, failed, nullptr, def);
  if (outcome != ApplyOutcome::Applied) return ApplyResult{0, outcome};
  assert(isPayloadAligned({result.data(), result.size()}));
  return ApplyResult{applyRequestPut(builder, schema, root, source,
                                     {{result.data(), result.size()}},
                                     operationPath(patch->offsets()), build),
                     ApplyOutcome::Applied};
}

fbrequest::ApplyResult applyRequestPatch(layout::FieldIndex& lookup,
                                         FlatBufferBuilder& fbb,
                                         const reflection::Schema* schema,
                                         const Table* sourceTable,
                                         const Patch* patch, BuildOptions build,
                                         GrowthBudget budget,
                                         std::vector<size_t>* failed) {
  const auto* rootDef = schema->root_table();
  const auto* updates = patch->updates();
  if (updates->size() == 0) {
    // A patch with no updates leaves the source unchanged.
    if (not copiesFaithfully(schema, rootDef, sourceTable)) {
      return {0, ApplyOutcome::Refused};
    }
    return {copyTableDeep(fbb, schema, rootDef, sourceTable, build),
            ApplyOutcome::Applied};
  }

  if (build.optimizePatches) {
    if (auto batch = batchScalars(lookup, fbb, schema, sourceTable, patch,
                                  build, budget, failed))
      return *batch;
    if (auto grouped = editChild(lookup, fbb, schema, sourceTable, patch, build,
                                 budget, failed))
      return *grouped;
  }
  auto result = flatbuffers::DetachedBuffer{};
  FinalWrite final{fbb};
  const auto outcome = applyOperationList(
      lookup, schema, sourceTable,
      concatPath(std::span<const uint32_t>{}, patch->offsets()),
      patch->updates_type(), updates, build, budget, result, failed,
      build.optimizePatches ? &final : nullptr);
  if (outcome != ApplyOutcome::Applied) {
    return {0, outcome};
  }

  if (final.root) return {final.root, ApplyOutcome::Applied};

  // Fold the accumulated result into the caller's builder. A copy pads fields
  // in name order, so it can overflow a table the last operation just fit.
  try {
    return {copyTableDeep(fbb, schema, rootDef,
                          flatbuffers::GetAnyRoot(result.data()), build),
            ApplyOutcome::Applied};
  } catch (TableTooWide& failure) {
    failure.operations.assign(1, updates->size() - 1);
    throw;
  }
}

}  // namespace fbrequest::detail
