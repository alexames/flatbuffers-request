#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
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
}  // namespace fbrequest
