#include "fbrequest/SchemaBuffer.hpp"

#include "SchemaPath.hpp"

namespace fbrequest {
std::expected<SchemaBuffer, Error> SchemaBuffer::fromBytes(
    std::vector<uint8_t> bytes) {
  if (bytes.size() < 8 || bytes.size() >= FLATBUFFERS_MAX_BUFFER_SIZE)
    return std::unexpected(
        Error{ErrorCode::InvalidSchema, "invalid binary schema size"});
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  if (!reflection::VerifySchemaBuffer(verifier))
    return std::unexpected(
        Error{ErrorCode::InvalidSchema, "invalid binary schema (.bfbs)"});
  if (auto error = detail::rootError(*reflection::GetSchema(bytes.data())))
    return std::unexpected(std::move(*error));
  return SchemaBuffer(std::move(bytes));
}
}  // namespace fbrequest
