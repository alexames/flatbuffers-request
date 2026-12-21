#include "fbrequest/Request.hpp"

namespace fbrequest {
std::optional<RequestView> RequestView::fromBytes(
    std::span<const uint8_t> bytes) {
  if (bytes.size() < sizeof(flatbuffers::uoffset_t)
      || bytes.size() >= FLATBUFFERS_MAX_BUFFER_SIZE
      || reinterpret_cast<uintptr_t>(bytes.data())
                 % alignof(flatbuffers::uoffset_t)
             != 0)
    return std::nullopt;
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  if (!serialized::VerifyRequestBuffer(verifier)) return std::nullopt;
  const RequestView view(bytes);
  if (!view.serialized().operation()) return std::nullopt;
  switch (view.operation()) {
    case Operation::Put:
    case Operation::Patch:
    case Operation::Delete:
      return view;
    default:
      return std::nullopt;
  }
}
std::optional<Request> Request::fromBytes(ByteBuffer bytes) {
  if (!RequestView::fromBytes(bytes)) return std::nullopt;
  return Request(std::move(bytes));
}
}  // namespace fbrequest
