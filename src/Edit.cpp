#include <algorithm>
#include <utility>

#include "ElementIndex.hpp"
#include "RequestApply.hpp"
#include "fbrequest/FlatbufferRequest.hpp"

namespace fbrequest {
namespace {
// Count each envelope once and bound the composed offset path, including
// enclosing patch prefixes. Never follow an unknown union discriminant.
bool fits(Operation type, const void* op, const Limits& limits, size_t depth,
          size_t pathLeft, size_t& left) {
  if (!op || !left) return false;
  --left;
  switch (type) {
    case Operation::Put: {
      auto* path = static_cast<const fbrequest::wire::Put*>(op)->offsets();
      return path && path->size() <= pathLeft;
    }
    case Operation::Delete: {
      auto* path = static_cast<const fbrequest::wire::Delete*>(op)->offsets();
      return path && path->size() <= pathLeft;
    }
    case Operation::Patch: {
      auto* patch = static_cast<const fbrequest::wire::Patch*>(op);
      const auto* path = patch->offsets();
      const auto* types = patch->updates_type();
      const auto* updates = patch->updates();
      if (depth >= limits.maxPatchDepth || !path || path->size() > pathLeft
          || !types || !updates || types->size() != updates->size())
        return false;
      for (flatbuffers::uoffset_t i = 0; i < updates->size(); ++i) {
        if (!fits(types->Get(i), updates->Get(i), limits, depth + 1,
                  pathLeft - path->size(), left))
          return false;
      }
      return true;
    }
    default:
      return false;
  }
}
}  // namespace
bool withinLimits(RequestView request, const Limits& limits) {
  auto remaining = limits.maxOperations;
  return request.bytes().size() <= limits.maxRequestBytes
         && fits(request.operation(), request.serialized().operation(), limits,
                 0, limits.maxPathDepth, remaining);
}

std::expected<void, Error> editInto(flatbuffers::FlatBufferBuilder& destination,
                                    const reflection::Schema& schema,
                                    std::span<const uint8_t> source,
                                    RequestView request, EditOptions options) {
  if (!schema.root_table() || schema.root_table()->is_struct())
    return std::unexpected(
        Error{ErrorCode::InvalidSchema, "schema needs a root table"});
  if (!verifyBuffer(&schema, source))
    return std::unexpected(Error{ErrorCode::InvalidSource,
                                 "source does not verify against the schema"});
  if (!withinLimits(request, options.limits))
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, "request exceeds configured limits"});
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
  if (usage.exceeded)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit,
              "vector storage exceeds configured byte limit"});
  if (failure) return std::unexpected(std::move(*failure));
  if (applied.outcome == ApplyOutcome::NotStored)
    return std::unexpected(
        Error{ErrorCode::NotStored,
              "the input does not store what the request deletes"});
  if (applied.outcome != ApplyOutcome::Applied)
    return std::unexpected(
        Error{ErrorCode::Refused, "the request cannot be applied faithfully"});
  finishBuffer(destination, schema, applied.root);
  if (destination.GetSize() > options.limits.maxOutputBytes)
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, "finished output exceeds byte limit"});
  if (!verifyBuffer(&schema,
                    {destination.GetBufferPointer(), destination.GetSize()}))
    return std::unexpected(
        Error{ErrorCode::Refused, "edited output failed verification"});
  return {};
}

std::expected<ByteBuffer, Error> edit(const reflection::Schema& schema,
                                      std::span<const uint8_t> source,
                                      RequestView request,
                                      EditOptions options) {
  flatbuffers::FlatBufferBuilder dest;
  if (auto result = editInto(dest, schema, source, request, options); !result)
    return std::unexpected(std::move(result.error()));
  return ByteBuffer(dest.GetBufferPointer(),
                    dest.GetBufferPointer() + dest.GetSize());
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
