#include <algorithm>
#include <utility>

#include "ElementIndex.hpp"
#include "RequestApply.hpp"
#include "TableCopy.hpp"
#include "fbrequest/FlatbufferRequest.hpp"

namespace fbrequest {
namespace {
// Called after shape validation. Wrapping one deletion in patch scopes
// preserves the same element-shift guarantee as a top-level delete.
bool singleDeletion(RequestView request) {
  auto type = request.operation();
  auto* operation = request.serialized().operation();
  while (type == Operation::Patch) {
    const auto* patch = static_cast<const wire::Patch*>(operation);
    if (patch->updates()->size() != 1) return false;
    type = patch->updates_type()->Get(0);
    operation = patch->updates()->Get(0);
  }
  return type == Operation::Delete;
}
}  // namespace

std::expected<DocumentView, Error> editInto(
    flatbuffers::FlatBufferBuilder& destination,
    const reflection::Schema& schema, std::span<const uint8_t> source,
    RequestView request, EditOptions options) {
  auto view = DocumentView::fromBytes(schema, source);
  if (!view) return std::unexpected(std::move(view.error()));
  return editInto(destination, *view, request, options);
}

std::expected<DocumentView, Error> editInto(
    flatbuffers::FlatBufferBuilder& destination, DocumentView view,
    RequestView request, EditOptions options) {
  const auto& schema = view.schema();
  const auto source = view.bytes();
  if (destination.GetSize()
      && destination.GetCurrentBufferPointer() == source.data())
    return std::unexpected(Error{ErrorCode::InvalidArgument,
                                 "source and destination must be independent"});
  if (auto check = checkRequestLimits(schema, request, options.limits); !check)
    return std::unexpected(std::move(check.error()));
  destination.Clear();
  std::optional<Error> failure;
  VectorUsage usage{options.limits.maxOutputBytes};
  const VectorLimit limit{std::min<uint64_t>(options.limits.maxVectorBytes,
                                             options.limits.maxOutputBytes),
                          &usage};
  auto applied = tryApplyRequestGrowingWithin(
      destination, &schema, flatbuffers::GetAnyRoot(source.data()),
      &request.serialized(), options.useStringPooling, kLargestGrownVectorBytes,
      &failure, &limit);
  if (applied.outcome != ApplyOutcome::Applied || usage.exceeded) {
    if (!failure) failure = detail::applicationError(applied.outcome);
    if (usage.pastEnd) {
      failure->code = ErrorCode::InvalidPath;
      failure->message = "insertion index exceeds vector length";
    } else if (usage.exceeded) {
      failure->code = ErrorCode::ResourceLimit;
      failure->message = "vector storage exceeds configured byte limit";
    }
    detail::locateError(schema, request, *failure);
    return std::unexpected(std::move(*failure));
  }
  finishBuffer(destination, schema, applied.root);
  if (destination.GetSize() > options.limits.maxOutputBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, "finished output exceeds byte limit"});
  OutputChecks output{flatbuffers::GetAnyRoot(source.data()),
                      singleDeletion(request)};
  if (!verifyTableStructure(
          &schema, schema.root_table(),
          {destination.GetBufferPointer(), destination.GetSize()}, {},
          &output)) {
    if (output.exceeded())
      return std::unexpected(Error{ErrorCode::ResourceLimit,
                                   "edited output exceeds verifier limits"});
    return std::unexpected(
        Error{ErrorCode::Refused, "edited output failed verification"});
  }
  if (output.unordered)
    return std::unexpected(
        Error{ErrorCode::Refused,
              "changed vector keys must be in nondecreasing order"});
  return DocumentView(schema,
                      {destination.GetBufferPointer(), destination.GetSize()});
}

std::expected<ByteBuffer, Error> edit(const reflection::Schema& schema,
                                      std::span<const uint8_t> source,
                                      RequestView request,
                                      EditOptions options) {
  auto view = DocumentView::fromBytes(schema, source);
  if (!view) return std::unexpected(std::move(view.error()));
  return edit(*view, request, options);
}

std::expected<ByteBuffer, Error> edit(DocumentView source, RequestView request,
                                      EditOptions options) {
  flatbuffers::FlatBufferBuilder dest;
  auto result = editInto(dest, source, request, options);
  if (!result) return std::unexpected(std::move(result.error()));
  return ByteBuffer(result->bytes().begin(), result->bytes().end());
}

std::expected<ByteBuffer, Error> edit(DocumentView source,
                                      std::string_view text,
                                      EditOptions options) {
  auto request = parse(source.schema(), text, options.limits);
  if (!request) return std::unexpected(std::move(request.error()));
  return edit(source, request->view(), options);
}

std::expected<ByteBuffer, Error> edit(const reflection::Schema& schema,
                                      std::span<const uint8_t> source,
                                      std::string_view text,
                                      EditOptions options) {
  auto request = parse(schema, text, options.limits);
  if (!request) return std::unexpected(std::move(request.error()));
  return edit(schema, source, request->view(), options);
}
}  // namespace fbrequest
