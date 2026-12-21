#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "fbrequest/Error.hpp"
#include "fbrequest/FlatbufferRequest_generated.h"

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
  template <std::ranges::range R>
    requires(!std::ranges::borrowed_range<R>)
  static void fromBytes(R&&) = delete;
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
// Name and check the optional or expected owner before borrowing. Its
// operator-> exposes an lvalue even when the wrapper is temporary.
class Request {
 public:
  // Retain an already verified view, independent of its source storage.
  explicit Request(RequestView view)
      : bytes_(view.bytes().begin(), view.bytes().end()) {}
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

// Borrows an FBRQ envelope. Verification checks structure, not the
// provenance or compatibility of the caller-supplied schema identifier.
class BoundRequestView {
 public:
  [[nodiscard]] static std::expected<BoundRequestView, Error> fromBytes(
      std::span<const uint8_t> bytes);
  template <std::ranges::range R>
    requires(!std::ranges::borrowed_range<R>)
  static void fromBytes(R&&) = delete;

  [[nodiscard]] std::string_view schemaId() const { return schemaId_; }
  [[nodiscard]] RequestView request() const { return request_; }

 private:
  BoundRequestView(std::string_view id, RequestView request)
      : schemaId_(id), request_(request) {}
  std::string_view schemaId_;
  RequestView request_;
};

// Bind a caller-chosen, versioned schema identifier to a serialized request.
// The envelope uses the FBRQ identifier. readBound borrows the envelope bytes.
[[nodiscard]] std::expected<ByteBuffer, Error> bindSchema(
    RequestView request, std::string_view schemaId);
[[nodiscard]] std::expected<RequestView, Error> readBound(
    std::span<const uint8_t> bytes, std::string_view expectedSchemaId);
template <std::ranges::range R>
  requires(!std::ranges::borrowed_range<R>)
void readBound(R&&, std::string_view) = delete;
}  // namespace fbrequest
