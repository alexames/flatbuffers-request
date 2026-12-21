#pragma once
#include <algorithm>
#include <cstddef>
#include <ranges>
#include <string_view>

namespace fbrequest {
// Lossless inspection for editors. Fields borrow the original source.
struct RequestTokens {
  std::string_view operation;
  std::string_view path;
  std::string_view value;
  std::size_t valueOffset = 0;
};

namespace detail {
constexpr std::string_view takeWord(std::string_view& text,
                                    std::string_view spaces,
                                    std::string_view delimiters) noexcept {
  text.remove_prefix(std::min(text.size(), text.find_first_not_of(spaces)));
  auto token = text.substr(0, text.find_first_of(delimiters));
  text.remove_prefix(token.size());
  return token;
}
}  // namespace detail

// Split at ASCII spaces only. Preserve the complete value suffix, including
// trailing whitespace, even for incomplete input. This performs no validation.
[[nodiscard]] constexpr RequestTokens tokenize(std::string_view text) noexcept {
  const auto length = text.size();
  auto op = detail::takeWord(text, " ", " ");
  auto path = detail::takeWord(text, " ", " ");
  text.remove_prefix(std::min(text.size(), text.find_first_not_of(' ')));
  return {op, path, text, length - text.size()};
}
template <std::ranges::range R>
  requires(!std::ranges::borrowed_range<R>)
void tokenize(R&&) = delete;
}  // namespace fbrequest
