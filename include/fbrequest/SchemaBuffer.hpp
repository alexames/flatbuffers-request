#pragma once
#include <cstdint>
#include <expected>
#include <utility>
#include <vector>

#include "fbrequest/Error.hpp"
#include "flatbuffers/reflection_generated.h"

namespace fbrequest {
// Owns a verified .bfbs with a root table and in-range type indices.
// Field layouts are not rechecked, so use schemas from
// a trusted producer. Moving transfers ownership of all existing borrows.
// A moved-from SchemaBuffer may only be assigned or destroyed.
// Keep the checked fromBytes result alive when borrowing through operator->.
class SchemaBuffer {
 public:
  [[nodiscard]] static std::expected<SchemaBuffer, Error> fromBytes(
      std::vector<uint8_t> bytes);
  SchemaBuffer(SchemaBuffer&&) noexcept = default;
  SchemaBuffer& operator=(SchemaBuffer&&) noexcept = default;

  [[nodiscard]] const reflection::Schema& schema() const& {
    return *reflection::GetSchema(bytes_.data());
  }
  const reflection::Schema& schema() const&& = delete;

 private:
  explicit SchemaBuffer(std::vector<uint8_t> bytes)
      : bytes_(std::move(bytes)) {}
  std::vector<uint8_t> bytes_;
};
}  // namespace fbrequest
