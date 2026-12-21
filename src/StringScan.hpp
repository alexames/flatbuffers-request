#pragma once
#include <cstdint>
#include <optional>
#include <string_view>

// Small string-scanning helpers used by the request parser. These are internal
// to the library and are not part of the installed public headers.

std::string_view::size_type findAnyOf(std::string_view haystack,
                                      std::string_view needles,
                                      std::string_view::size_type pos = 0);

bool advanceOver(std::string_view& str, std::string_view target);

// Reads a non-negative decimal index from the front of `str`, advancing past
// it. Nullopt, with `str` untouched, where `str` does not start with a digit
// or the index does not fit 32 bits.
std::optional<uint32_t> advanceOverIndex(std::string_view& str);

void skipWhitespace(std::string_view& text);

// Reads the items of a map or a list after its opening bracket, through its
// closing one, calling `item` for each. A trailing comma is allowed, as the
// FlatBuffers JSON parser allows one.
template <typename Item>
bool takeItems(std::string_view& text, char closing, Item item) {
  skipWhitespace(text);
  while (not text.starts_with(closing)) {
    if (not item()) {
      return false;
    }
    skipWhitespace(text);
    if (text.starts_with(",")) {
      text.remove_prefix(1);
      skipWhitespace(text);
    } else if (not text.starts_with(closing)) {
      return false;
    }
  }
  text.remove_prefix(1);
  return true;
}
