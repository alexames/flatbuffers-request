#include "ApplyInternal.hpp"
using namespace fbrequest::detail;
void fbrequest::finishBuffer(FlatBufferBuilder& builder,
                             const reflection::Schema& schema,
                             Offset<const Table*> root) {
  const auto* id = schema.file_ident();
  builder.Finish(root, id && id->size() == flatbuffers::kFileIdentifierLength
                           ? id->c_str()
                           : nullptr);
}

flatbuffers::Offset<const flatbuffers::Table*> fbrequest::copyTable(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const uint8_t* ptr, bool useStringPooling) {
  if (!schema || !schema->root_table() || schema->root_table()->is_struct()
      || !ptr)
    return 0;
  const auto table = Offset<const Table*>(
      copyTableDeep(fbb, schema, schema->root_table(),
                    flatbuffers::GetAnyRoot(ptr), useStringPooling));
  finishBuffer(fbb, *schema, table);
  return table;
}

fbrequest::ApplyResult fbrequest::tryApplyRequestGrowingWithin(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const Table* sourceTable, const fbrequest::wire::Request* request,
    bool useStringPooling, uint64_t largestGrownVectorBytes,
    std::optional<Error>* error, const VectorLimit* limit) {
  if (!schema || !schema->root_table() || schema->root_table()->is_struct()
      || !sourceTable || !request)
    return {};
  const auto* rootTableDef = schema->root_table();
  if (not wellFormed(schema, rootTableDef, request->operation_type(),
                     request->operation(), ValidationPhase::Application,
                     error)) {
    return {0, ApplyOutcome::Refused};
  }
  // Past the real bound a grown vector could overrun what a flatbuffer holds.
  largestGrownVectorBytes =
      std::min(largestGrownVectorBytes, kLargestGrownVectorBytes);
  const auto budget = GrowthBudget{
      largestGrownVectorBytes,
      limit
          ? *limit
          : VectorLimit{}}.after(fbb.GetSize());
  switch (request->operation_type()) {
    case Operation::Put: {
      const auto* put = request->operation_as_Put();
      auto storage = std::vector<PayloadWord>{};
      const auto payload = alignPayload(operationPayload(put), storage);
      const auto path = operationPath(put->offsets());
      const auto outcome =
          classifyPut(schema, rootTableDef, sourceTable, payload, path, budget);
      if (outcome != ApplyOutcome::Applied) {
        return {0, outcome};
      }
      return {applyRequestPut(fbb, schema, rootTableDef, sourceTable, payload,
                              path, useStringPooling),
              ApplyOutcome::Applied};
    }
    case Operation::Patch: {
      std::vector<size_t> failed;
      const auto applied = applyRequestPatch(
          fbb, schema, sourceTable, request->operation_as_Patch(),
          useStringPooling, budget, error ? &failed : nullptr);
      if (error && applied.outcome != ApplyOutcome::Applied) {
        *error = applicationError(applied.outcome);
        (*error)->operations = std::move(failed);
      }
      return applied;
    }
    case Operation::Delete: {
      const auto path =
          operationPath(request->operation_as_Delete()->offsets());
      const auto outcome =
          classifyDelete(schema, rootTableDef, sourceTable, path);
      if (outcome != ApplyOutcome::Applied) {
        return {0, outcome};
      }
      return {applyRequestDelete(fbb, schema, rootTableDef, sourceTable, path,
                                 useStringPooling),
              ApplyOutcome::Applied};
    }
    default:
      return {0, ApplyOutcome::Refused};
  }
}

fbrequest::ApplyResult fbrequest::tryApplyRequest(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const Table* sourceTable, const fbrequest::wire::Request* request,
    bool useStringPooling) {
  return tryApplyRequestGrowingWithin(fbb, schema, sourceTable, request,
                                      useStringPooling,
                                      kLargestGrownVectorBytes);
}

bool fbrequest::verifyBuffer(const reflection::Schema* schema,
                             std::span<const uint8_t> buffer) {
  return schema && schema->root_table()
         && verifyTableStructure(schema, schema->root_table(), buffer);
}

flatbuffers::Offset<const flatbuffers::Table*> fbrequest::applyRequest(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const Table* sourceTable, const fbrequest::wire::Request* request,
    bool useStringPooling) {
  return tryApplyRequest(fbb, schema, sourceTable, request, useStringPooling)
      .root;
}
flatbuffers::Offset<const Table*> fbrequest::tryCopyTable(
    FlatBufferBuilder& builder, const reflection::Schema& schema,
    std::span<const uint8_t> source, bool useStringPooling) {
  const auto view = DocumentView::fromBytes(schema, source);
  if (!view) return 0;
  return tryCopyTable(builder, *view, useStringPooling);
}

flatbuffers::Offset<const Table*> fbrequest::tryCopyTable(
    FlatBufferBuilder& builder, DocumentView view, bool useStringPooling) {
  const auto& schema = view.schema();
  if (builder.GetSize()
      && builder.GetCurrentBufferPointer() == view.bytes().data())
    return 0;
  const auto* table = flatbuffers::GetAnyRoot(view.bytes().data());
  if (!copiesFaithfully(&schema, schema.root_table(), table)) return 0;
  return copyTableDeep(builder, &schema, schema.root_table(), table,
                       useStringPooling);
}

std::optional<fbrequest::ByteBuffer> fbrequest::copyBuffer(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    bool useStringPooling) {
  auto view = DocumentView::fromBytes(schema, source);
  if (!view) return std::nullopt;
  return copyBuffer(*view, useStringPooling);
}

std::optional<fbrequest::ByteBuffer> fbrequest::copyBuffer(
    DocumentView source, bool useStringPooling) {
  const auto& schema = source.schema();
  FlatBufferBuilder builder;
  const auto root = tryCopyTable(builder, source, useStringPooling);
  if (root.IsNull()) return std::nullopt;
  finishBuffer(builder, schema, root);
  const auto* bytes = builder.GetBufferPointer();
  return ByteBuffer(bytes, bytes + builder.GetSize());
}
