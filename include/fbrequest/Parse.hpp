#pragma once
#include <expected>
#include <optional>
#include <ranges>
#include <string_view>

#include "fbrequest/Limits.hpp"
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

// Detailed parse errors use byte positions and zero-based nested operation
// indices.
[[nodiscard]] std::expected<Request, Error> parse(
    const reflection::Schema& schema, std::string_view text,
    const Limits& limits = {});

// Check paths and values without a source document. Only request byte,
// operation, path depth and patch depth limits apply.
[[nodiscard]] std::expected<void, Error> validate(
    const reflection::Schema& schema, RequestView request,
    const Limits& limits = {});
}  // namespace fbrequest
