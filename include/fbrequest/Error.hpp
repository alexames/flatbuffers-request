#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fbrequest {
enum class ErrorCode : uint8_t {
  InvalidSchema,
  InvalidSource,
  InvalidRequest,
  UnknownOperation,
  InvalidPath,
  InvalidValue,
  TrailingInput,
  RequiredField,
  NotStored,
  Refused,
  ResourceLimit,
  SchemaMismatch,
  InvalidArgument
};
[[nodiscard]] constexpr std::string_view toString(ErrorCode value) noexcept {
  switch (value) {
    case ErrorCode::InvalidSchema:
      return "InvalidSchema";
    case ErrorCode::InvalidSource:
      return "InvalidSource";
    case ErrorCode::InvalidRequest:
      return "InvalidRequest";
    case ErrorCode::UnknownOperation:
      return "UnknownOperation";
    case ErrorCode::InvalidPath:
      return "InvalidPath";
    case ErrorCode::InvalidValue:
      return "InvalidValue";
    case ErrorCode::TrailingInput:
      return "TrailingInput";
    case ErrorCode::RequiredField:
      return "RequiredField";
    case ErrorCode::NotStored:
      return "NotStored";
    case ErrorCode::Refused:
      return "Refused";
    case ErrorCode::ResourceLimit:
      return "ResourceLimit";
    case ErrorCode::SchemaMismatch:
      return "SchemaMismatch";
    case ErrorCode::InvalidArgument:
      return "InvalidArgument";
  }
  return "Unknown";
}

struct Error {
  Error(ErrorCode kind, std::string detail,
        std::optional<std::size_t> offset = std::nullopt)
      : code(kind), message(std::move(detail)), position(offset) {}
  ErrorCode code;
  std::string message;
  std::optional<std::size_t> position{};
  std::string path{};
  std::vector<std::size_t> operations{};
};

// Human-readable diagnostic without a program prefix or trailing newline.
// Use Error's fields directly for control flow.
[[nodiscard]] std::string toString(const Error& error);
}  // namespace fbrequest
