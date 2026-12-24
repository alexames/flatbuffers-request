#include <bit>
#include <utility>

#include "ApplyInternal.hpp"
#include "Reader.hpp"
#include "fbrequest/Buffer.hpp"

// Paths borrow wire offsets as native integers. Scalar edits also copy
// native bytes into inline fields, struct images and vector storage.
static_assert(std::endian::native == std::endian::little,
              "FlatbuffersRequest requires a little-endian target");

using namespace fbrequest::detail;
// Where a table starts in the builder shifts its padding by less than the
// widest alignment. A trial build that leaves this much room fits anywhere.
static constexpr size_t kTrialTableSlack = FLATBUFFERS_MAX_ALIGNMENT;

void fbrequest::finishBuffer(FlatBufferBuilder& builder,
                             const reflection::Schema& schema,
                             Offset<const Table*> root) {
  const auto* id = schema.file_ident();
  builder.Finish(root, id && id->size() == flatbuffers::kFileIdentifierLength
                           ? id->c_str()
                           : nullptr);
}

fbrequest::ApplyResult fbrequest::detail::tryApplyRequestGrowingWithin(
    FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const Table* sourceTable, const fbrequest::wire::Request* request,
    bool useStringPooling, uint64_t largestGrownVectorBytes,
    std::optional<Error>* error, const VectorLimit* limit,
    BuilderBudget* storage, detail::PatchMode mode, size_t tableSlack) {
  if (!schema || !schema->root_table() || schema->root_table()->is_struct()
      || !sourceTable || !request)
    return {};
  const BuildOptions build{useStringPooling,
                           mode == detail::PatchMode::Optimized, storage,
                           tableSlack};
  const auto* rootTableDef = schema->root_table();
  layout::FieldIndex lookup;
  if (not wellFormed(lookup, schema, rootTableDef, request->operation_type(),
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
    case Operation::Insert:
    case Operation::Put: {
      const auto write =
          wireWrite(request->operation_type(), request->operation());
      auto storage = std::vector<PayloadWord>{};
      const WritePayload payload{
          alignPayload(write.bytes(), storage),
          request->operation_type() == Operation::Insert};
      const auto path = operationPath(write.offsets);
      const auto outcome = classifyPut(lookup, schema, rootTableDef,
                                       sourceTable, payload, path, budget);
      if (outcome != ApplyOutcome::Applied) {
        return {0, outcome};
      }
      return {applyRequestPut(fbb, schema, rootTableDef, sourceTable, payload,
                              path, build),
              ApplyOutcome::Applied};
    }
    case Operation::Patch: {
      std::vector<size_t> failed;
      const auto applied = applyRequestPatch(
          lookup, fbb, schema, sourceTable, request->operation_as_Patch(),
          build, budget, error ? &failed : nullptr);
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
          classifyDelete(lookup, schema, rootTableDef, sourceTable, path);
      if (outcome != ApplyOutcome::Applied) {
        return {0, outcome};
      }
      return {applyRequestDelete(fbb, schema, rootTableDef, sourceTable, path,
                                 build),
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
  // A table found too large halfway would leave its parts in the caller's
  // builder, so try the request elsewhere first.
  if (schema && mayExceedTableSize(*schema)) {
    try {
      FlatBufferBuilder trial;
      const auto result = tryApplyRequestGrowingWithin(
          trial, schema, sourceTable, request, useStringPooling,
          kLargestGrownVectorBytes, nullptr, nullptr, nullptr,
          PatchMode::Optimized, kTrialTableSlack);
      if (result.outcome != ApplyOutcome::Applied) return {0, result.outcome};
    } catch (const TableTooWide&) {
      return {0, ApplyOutcome::Refused};
    }
  }
  return tryApplyRequestGrowingWithin(fbb, schema, sourceTable, request,
                                      useStringPooling,
                                      kLargestGrownVectorBytes);
}

bool fbrequest::verifyBuffer(const reflection::Schema& schema,
                             std::span<const uint8_t> buffer) {
  return schema.root_table()
         && verifyTableStructure(&schema, schema.root_table(), buffer);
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
  if (mayExceedTableSize(schema)) {
    try {
      FlatBufferBuilder trial;
      copyTableDeep(trial, &schema, schema.root_table(), table,
                    {.pool = useStringPooling, .tableSlack = kTrialTableSlack});
    } catch (const TableTooWide&) {
      return 0;
    }
  }
  return copyTableDeep(builder, &schema, schema.root_table(), table,
                       {useStringPooling});
}

std::expected<fbrequest::ByteBuffer, fbrequest::Error> fbrequest::copyBuffer(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    CopyOptions options) {
  auto view = DocumentView::fromBytes(schema, source);
  if (!view) return std::unexpected(std::move(view.error()));
  return copyBuffer(*view, options);
}

std::expected<fbrequest::ByteBuffer, fbrequest::Error> fbrequest::copyBuffer(
    DocumentView source, CopyOptions options) {
  return copyBuffer(source.root(), options);
}

std::expected<fbrequest::ByteBuffer, fbrequest::Error> fbrequest::copyBuffer(
    const Object& source, CopyOptions options) try {
  const auto& [useStringPooling, limits] = options;
  const auto& schema = source.schema();
  const auto* type = source.definition;
  if (type->is_struct())
    return std::unexpected(Error{ErrorCode::InvalidArgument,
                                 "a struct cannot be the root of a buffer"});
  const auto* table = Reader::table(source);
  if (!copiesFaithfully(&schema, type, table))
    return std::unexpected(
        Error{ErrorCode::Refused, "cannot copy all stored fields faithfully"});
  BuilderBudget storage(limits);
  FlatBufferBuilder builder(1024, storage.active());
  const auto root =
      copyTableDeep(builder, &schema, type, table,
                    {.pool = useStringPooling, .budget = storage.active()});
  if (type == schema.root_table())
    finishBuffer(builder, schema, root);
  else
    builder.Finish(flatbuffers::Offset<const Table*>(root));
  if (builder.GetSize() > limits.maxOutputBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, "finished output exceeds byte limit"});
  const auto* bytes = builder.GetBufferPointer();
  return ByteBuffer(bytes, bytes + builder.GetSize());
} catch (const TableTooWide& failure) {
  return std::unexpected(
      Error{ErrorCode::ResourceLimit, tableSizeError(*failure.table)});
} catch (const BuilderBudget::Exceeded&) {
  return std::unexpected(
      Error{ErrorCode::ResourceLimit, "builder storage exceeds byte limit"});
}
