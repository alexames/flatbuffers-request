#pragma once
#include <expected>
#include <ranges>
#include <variant>

#include "fbrequest/Error.hpp"
#include "fbrequest/Path.hpp"

namespace fbrequest {
// String views borrow source bytes. Descend into objects and sequences
// using Path::append. A missing scalar can carry its declared default.
struct Sequence {
  uint64_t size;
};
struct Object {
  const reflection::Object* definition;
};
struct ReadResult {
  bool stored = false;
  std::variant<std::monostate, bool, int64_t, uint64_t, double,
               std::string_view, Sequence, Object>
      value{};
  // Schema descriptor for the actual tag at a union endpoint, including
  // NONE. Null for other endpoints and unreachable unions.
  const reflection::EnumVal* activeMember = nullptr;
};
[[nodiscard]] std::expected<ReadResult, Error> get(
    const Path& path, std::span<const uint8_t> source);
[[nodiscard]] std::expected<ReadResult, Error> get(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    std::string_view name);
// Reads can borrow strings from the source. Presence checks own their result.
template <std::ranges::range R>
  requires(!std::ranges::borrowed_range<R>)
void get(const Path&, R&&) = delete;
template <std::ranges::range R>
  requires(!std::ranges::borrowed_range<R>)
void get(const reflection::Schema&, R&&, std::string_view) = delete;

[[nodiscard]] std::expected<bool, Error> exists(
    const Path& path, std::span<const uint8_t> source);
[[nodiscard]] std::expected<bool, Error> exists(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    std::string_view name);
}  // namespace fbrequest
