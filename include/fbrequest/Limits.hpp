#pragma once
#include <cstddef>
#include <cstdint>

#include "flatbuffers/base.h"

namespace fbrequest {
struct Limits {
  std::size_t maxRequestBytes = FLATBUFFERS_MAX_BUFFER_SIZE - 1;
  // Caps both the finished buffer and cumulative vector growth, including
  // a conservative allowance for empty strings and tables used as padding.
  std::size_t maxOutputBytes = FLATBUFFERS_MAX_BUFFER_SIZE - 1;
  std::size_t maxOperations = FLATBUFFERS_MAX_BUFFER_SIZE;
  std::size_t maxPathDepth = 256;
  std::size_t maxPatchDepth = 60;
  // Element bytes per new, replaced or grown vector, including vectors in
  // table payloads. Offset targets and patch scratch are separate.
  uint64_t maxVectorBytes = FLATBUFFERS_MAX_BUFFER_SIZE / 2;

  // Starting point for small externally supplied edits. The source,
  // parser allocations and temporary builders need independent budgets.
  [[nodiscard]] static constexpr Limits external() noexcept {
    return {.maxRequestBytes = 64 * 1024,
            .maxOutputBytes = 4 * 1024 * 1024,
            .maxOperations = 64,
            .maxPathDepth = 32,
            .maxPatchDepth = 8,
            .maxVectorBytes = 1024 * 1024};
  }
};
}  // namespace fbrequest
