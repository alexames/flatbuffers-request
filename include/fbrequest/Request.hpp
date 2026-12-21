#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "fbrequest/Error.hpp"
#include "fbrequest/FlatbufferRequest_generated.h"

// Source compatibility for consumers of the original umbrella header.
// New applications may opt out when they have their own serialized types.
#ifndef FBREQUEST_NO_LEGACY_NAMES
namespace serialized {
using namespace ::fbrequest::wire;
}
#endif

namespace fbrequest {
using ByteBuffer = std::vector<uint8_t>;
using Operation = fbrequest::wire::Operation;

// A verified wire envelope. Keep the original storage alive and unchanged.
// Payload types and path validity depend on the schema and are checked on
// apply.
class RequestView {
 public:
  [[nodiscard]] static std::optional<RequestView> fromBytes(
      std::span<const uint8_t> bytes);
  static std::optional<RequestView> fromBytes(ByteBuffer&&) = delete;
  [[nodiscard]] std::span<const uint8_t> bytes() const { return bytes_; }
  [[nodiscard]] const fbrequest::wire::Request& serialized() const {
    return *fbrequest::wire::GetRequest(bytes_.data());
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
  [[nodiscard]] const fbrequest::wire::Request& serialized() const& {
    return view().serialized();
  }
  const fbrequest::wire::Request& serialized() const&& = delete;
  [[nodiscard]] Operation operation() const { return view().operation(); }

 private:
  explicit Request(ByteBuffer bytes) : bytes_(std::move(bytes)) {}
  ByteBuffer bytes_;
};
// Bind a caller-chosen, versioned schema identifier to a serialized request.
// The envelope uses the FBRQ identifier. readBound borrows the envelope bytes.
[[nodiscard]] std::expected<ByteBuffer, Error> bindSchema(
    RequestView request, std::string_view schemaId);
[[nodiscard]] std::expected<RequestView, Error> readBound(
    std::span<const uint8_t> bytes, std::string_view expectedSchemaId);
std::expected<RequestView, Error> readBound(ByteBuffer&&,
                                            std::string_view) = delete;
}  // namespace fbrequest
