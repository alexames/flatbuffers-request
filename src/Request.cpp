#include "fbrequest/RequestTypes.hpp"

namespace fbrequest {
std::string toString(const Error& error) {
  std::string text(toString(error.code));
  if (!error.message.empty()) text += ": " + error.message;
  if (error.position) text += " at byte " + std::to_string(*error.position);
  if (!error.path.empty()) text += " (" + error.path + ")";
  for (auto index : error.operations)
    text += " in operation[" + std::to_string(index) + "]";
  return text;
}

std::expected<RequestView, Error> RequestView::fromBytes(
    std::span<const uint8_t> bytes) {
  if (bytes.size() < sizeof(flatbuffers::uoffset_t)
      || bytes.size() >= FLATBUFFERS_MAX_BUFFER_SIZE)
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "invalid request size"});
  if (reinterpret_cast<uintptr_t>(bytes.data())
          % alignof(flatbuffers::uoffset_t)
      != 0)
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "unaligned request storage"});
  if (bytes.size() >= 8
      && flatbuffers::BufferHasIdentifier(bytes.data(), "FBRQ"))
    return std::unexpected(
        Error{ErrorCode::InvalidRequest,
              "bound request requires readBound or BoundRequestView"});
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  if (!fbrequest::wire::VerifyRequestBuffer(verifier))
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "invalid request envelope"});
  const RequestView view(bytes);
  if (!view.serialized().operation())
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "missing request operation"});
  switch (view.operation()) {
    case Operation::Insert:
    case Operation::Put:
    case Operation::Patch:
    case Operation::Delete:
      return view;
    default:
      return std::unexpected(
          Error{ErrorCode::InvalidRequest, "unknown request operation"});
  }
}
std::expected<Request, Error> Request::fromBytes(ByteBuffer bytes) {
  auto view = RequestView::fromBytes(bytes);
  if (!view) return std::unexpected(std::move(view.error()));
  return Request(std::move(bytes));
}
std::expected<ByteBuffer, Error> bindSchema(RequestView request,
                                            std::string_view schemaId) {
  constexpr size_t max = FLATBUFFERS_MAX_BUFFER_SIZE - 128;
  if (schemaId.empty())
    return std::unexpected(
        Error{ErrorCode::InvalidArgument, "schema identity is empty"});
  if (schemaId.size() > max || request.bytes().size() > max - schemaId.size())
    return std::unexpected(
        Error{ErrorCode::ResourceLimit, "envelope too large"});
  flatbuffers::FlatBufferBuilder b;
  const auto id = b.CreateString(schemaId.data(), schemaId.size());
  const auto data =
      b.CreateVector(request.bytes().data(), request.bytes().size());
  b.Finish(fbrequest::wire::CreateBoundRequest(b, id, data), "FBRQ");
  return ByteBuffer(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
}
namespace {
std::expected<const wire::BoundRequest*, Error> envelope(
    std::span<const uint8_t> bytes) {
  if (bytes.size() < 8 || bytes.size() >= FLATBUFFERS_MAX_BUFFER_SIZE
      || reinterpret_cast<uintptr_t>(bytes.data())
                 % alignof(flatbuffers::uoffset_t)
             != 0)
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "invalid replay envelope"});
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  if (!verifier.VerifyBuffer<fbrequest::wire::BoundRequest>("FBRQ"))
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "invalid replay envelope"});
  const auto* root =
      flatbuffers::GetRoot<fbrequest::wire::BoundRequest>(bytes.data());
  return root;
}
std::expected<RequestView, Error> embedded(const wire::BoundRequest& root) {
  const auto* data = root.request();
  auto result = RequestView::fromBytes(
      std::span<const uint8_t>(data->data(), data->size()));
  if (!result)
    result.error().message =
        "invalid embedded request: " + result.error().message;
  return result;
}
}  // namespace

std::expected<BoundRequestView, Error> BoundRequestView::fromBytes(
    std::span<const uint8_t> bytes) {
  const auto root = envelope(bytes);
  if (!root) return std::unexpected(root.error());
  const auto id = (*root)->schema_id()->string_view();
  if (id.empty())
    return std::unexpected(
        Error{ErrorCode::InvalidRequest, "empty stored schema identity"});
  auto request = embedded(**root);
  if (!request) return std::unexpected(request.error());
  return BoundRequestView(id, *request);
}

std::expected<RequestView, Error> readBound(std::span<const uint8_t> bytes,
                                            std::string_view expectedSchemaId) {
  const auto root = envelope(bytes);
  if (!root) return std::unexpected(root.error());
  if (expectedSchemaId.empty())
    return std::unexpected(
        Error{ErrorCode::InvalidArgument, "schema identity is empty"});
  if ((*root)->schema_id()->string_view() != expectedSchemaId)
    return std::unexpected(
        Error{ErrorCode::SchemaMismatch, "request schema identity differs"});
  return embedded(**root);
}
}  // namespace fbrequest
