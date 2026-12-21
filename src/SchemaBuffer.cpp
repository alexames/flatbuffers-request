#include "fbrequest/SchemaBuffer.hpp"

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
  const auto* root = reflection::GetSchema(bytes.data())->root_table();
  if (!root || root->is_struct())
    return std::unexpected(
        Error{ErrorCode::InvalidSchema, "schema needs a root table"});
  return SchemaBuffer(std::move(bytes));
}
}  // namespace fbrequest
