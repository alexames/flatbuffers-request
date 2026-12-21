#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "fbrequest/FlatbufferRequest_generated.h"

namespace fbrequest {
using ByteBuffer = std::vector<uint8_t>;
using Operation = serialized::Operation;

// A verified wire envelope. Keep the original storage alive and unchanged.
// Payload types and path validity depend on the schema and are checked on
// apply.
class RequestView {
 public:
  [[nodiscard]] static std::optional<RequestView> fromBytes(
      std::span<const uint8_t> bytes);
  static std::optional<RequestView> fromBytes(ByteBuffer&&) = delete;
  [[nodiscard]] std::span<const uint8_t> bytes() const { return bytes_; }
  [[nodiscard]] const serialized::Request& serialized() const {
    return *serialized::GetRequest(bytes_.data());
  }
  [[nodiscard]] Operation operation() const {
    return serialized().operation_type();
  }

 private:
  friend class Request;
  explicit RequestView(std::span<const uint8_t> bytes) : bytes_(bytes) {}
  std::span<const uint8_t> bytes_;
};

// Own the verified bytes. A moved-from request may be assigned or destroyed.
class Request {
 public:
  [[nodiscard]] static std::optional<Request> fromBytes(ByteBuffer bytes);
  [[nodiscard]] RequestView view() const& { return RequestView(bytes_); }
  ByteBuffer release() && { return std::move(bytes_); }
  RequestView view() const&& = delete;
  [[nodiscard]] std::span<const uint8_t> bytes() const& { return bytes_; }
  std::span<const uint8_t> bytes() const&& = delete;
  [[nodiscard]] const serialized::Request& serialized() const& {
    return view().serialized();
  }
  const serialized::Request& serialized() const&& = delete;
  [[nodiscard]] Operation operation() const { return view().operation(); }

 private:
  explicit Request(ByteBuffer bytes) : bytes_(std::move(bytes)) {}
  ByteBuffer bytes_;
};
}  // namespace fbrequest
