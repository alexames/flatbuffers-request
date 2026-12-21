#pragma once
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <ranges>
#include <string_view>

#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
// Borrowed slices into the original text. A patch value includes its braces.
// This checks token boundaries only. Parse against a schema before applying.
struct RequestParts {
  fbrequest::wire::Operation operation;
  std::string_view path;
  std::string_view value;
};
[[nodiscard]] std::optional<RequestParts> split(std::string_view text);
template <std::ranges::range R>
  requires(!std::ranges::borrowed_range<R>)
void split(R&&) = delete;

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

// Detailed parse errors use byte positions and zero-based nested operation
// indices.
[[nodiscard]] std::expected<Request, Error> parse(
    const reflection::Schema& schema, std::string_view text,
    const Limits& limits = {});
}  // namespace fbrequest
