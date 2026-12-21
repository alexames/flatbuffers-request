#include <utility>

#include "fbrequest/FlatbufferRequest.hpp"

namespace fbrequest {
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
  destination.Clear();
  auto applied = tryApplyRequest(
      destination, &schema, flatbuffers::GetAnyRoot(source.data()),
      &request.serialized(), options.useStringPooling);
  if (applied.outcome == ApplyOutcome::NotStored)
    return std::unexpected(
        Error{ErrorCode::NotStored,
              "the input does not store what the request deletes"});
  if (applied.outcome != ApplyOutcome::Applied)
    return std::unexpected(
        Error{ErrorCode::Refused, "the request cannot be applied faithfully"});
  finishBuffer(destination, schema, applied.root);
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
  auto request = parse(schema, text);
  if (!request) return std::unexpected(std::move(request.error()));
  return edit(schema, source, request->view(), options);
}
}  // namespace fbrequest
