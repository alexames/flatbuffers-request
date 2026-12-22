#pragma once
#include <optional>
#include <string>
#include <string_view>

namespace fbrequest::detail {
bool isDigit(char c);
std::string_view takeIdentifier(std::string_view& text);
bool takeString(std::string_view& text, std::string& out);

// A borrowed numeric spelling, including its sign. Conversion happens
// only once the destination width and JSON context are known.
struct NumberToken {
  std::string_view spelling;
  bool hex = false;
  bool fractional = false;
};
std::optional<NumberToken> takeNumeral(std::string_view& text);
}  // namespace fbrequest::detail
