#include <algorithm>
#include <utility>

#include "ElementIndex.hpp"
#include "RequestApply.hpp"
#include "TableCopy.hpp"
#include "fbrequest/FlatbufferRequest.hpp"

namespace fbrequest {
namespace {
// Count each envelope once and bound the composed offset path, including
// enclosing patch prefixes. Never follow an unknown union discriminant.
std::expected<void, Error> checkOperation(Operation type, const void* op,
                                          const Limits& limits, size_t depth,
                                          size_t pathLeft, size_t& left) {
  const auto malformed = [] {
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "missing or invalid operation data"});
  };
  const auto exceeded = [] {
    return std::unexpected(Error{ErrorCode::ResourceLimit,
                                 "request exceeds operation or path limits"});
  };
  if (!op) return malformed();
  if (!left) return exceeded();
  --left;
  const flatbuffers::Vector<uint32_t>* path = nullptr;
  const wire::Patch* patch = nullptr;
  switch (type) {
    case Operation::Insert: {
      const auto* insert = static_cast<const wire::Insert*>(op);
      if (!insert->payload()) return malformed();
      path = insert->offsets();
      break;
    }
    case Operation::Put: {
      const auto* put = static_cast<const wire::Put*>(op);
      if (!put->payload()) return malformed();
      path = put->offsets();
      break;
    }
    case Operation::Delete:
      path = static_cast<const wire::Delete*>(op)->offsets();
      break;
    case Operation::Patch:
      patch = static_cast<const wire::Patch*>(op);
      path = patch->offsets();
      break;
    default:
      return malformed();
  }
  if (!path) return malformed();
  if (path->size() > pathLeft) return exceeded();
  if (!patch) return {};
  const auto* types = patch->updates_type();
  const auto* updates = patch->updates();
  if (!types || !updates || types->size() != updates->size())
    return malformed();
  if (depth >= limits.maxPatchDepth) return exceeded();
  for (flatbuffers::uoffset_t i = 0; i < updates->size(); ++i) {
    auto result = checkOperation(types->Get(i), updates->Get(i), limits,
                                 depth + 1, pathLeft - path->size(), left);
    if (!result) {
      auto& indices = result.error().operations;
      indices.insert(indices.begin(), i);
      return result;
    }
  }
  return {};
}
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

std::expected<void, Error> checkRequestLimits(const reflection::Schema& schema,
                                              RequestView request,
                                              const Limits& limits) {
  if (request.bytes().size() > limits.maxRequestBytes)
    return std::unexpected(Error{ErrorCode::ResourceLimit,
                                 "serialized request exceeds byte limit"});
  auto remaining = limits.maxOperations;
  auto check =
      checkOperation(request.operation(), request.serialized().operation(),
                     limits, 0, limits.maxPathDepth, remaining);
  if (!check) detail::locateError(schema, request, check.error());
  return check;
}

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
