#include "PayloadLexer.hpp"

#include <cstdint>

namespace fbrequest::detail {
bool isDigit(char c) { return c >= '0' and c <= '9'; }

namespace {
bool isHexDigit(char c) {
  return isDigit(c) or (c >= 'a' and c <= 'f') or (c >= 'A' and c <= 'F');
}

bool isIdentifierChar(char c) {
  return isDigit(c) or (c >= 'a' and c <= 'z') or (c >= 'A' and c <= 'Z')
         or c == '_';
}

}  // namespace

// Takes the identifier at the front of `text`, or answers an empty view.
std::string_view takeIdentifier(std::string_view& text) {
  auto length = size_t{0};
  while (length < text.size() and isIdentifierChar(text[length])) {
    length++;
  }
  if (length > 0 and isDigit(text[0])) {
    return {};
  }
  const auto identifier = text.substr(0, length);
  text.remove_prefix(length);
  return identifier;
}

namespace {
// Reads `digits` hex digits from the front of `text` into `value`.
bool takeHex(std::string_view& text, size_t digits, uint32_t& value) {
  if (text.size() < digits) {
    return false;
  }
  value = 0;
  for (size_t i = 0; i < digits; i++) {
    const auto c = text[i];
    if (not isHexDigit(c)) {
      return false;
    }
    const auto digit = isDigit(c)                ? c - '0'
                       : (c >= 'a' and c <= 'f') ? c - 'a' + 10
                                                 : c - 'A' + 10;
    value = (value * 16) + static_cast<uint32_t>(digit);
  }
  text.remove_prefix(digits);
  return true;
}

void appendUtf8(std::string& out, uint32_t codepoint) {
  if (codepoint < 0x80) {
    out += static_cast<char>(codepoint);
  } else if (codepoint < 0x800) {
    out += static_cast<char>(0xC0 | (codepoint >> 6));
    out += static_cast<char>(0x80 | (codepoint & 0x3F));
  } else if (codepoint < 0x10000) {
    out += static_cast<char>(0xE0 | (codepoint >> 12));
    out += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (codepoint & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (codepoint >> 18));
    out += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (codepoint & 0x3F));
  }
}

// Reads the `\u` escape after its backslash and `u`, taking a following low
// surrogate where the first names a high one. A lone surrogate is refused.
bool takeUnicodeEscape(std::string_view& text, std::string& out) {
  constexpr auto kHighFirst = uint32_t{0xD800};
  constexpr auto kLowFirst = uint32_t{0xDC00};
  constexpr auto kLowEnd = uint32_t{0xE000};
  constexpr auto kSupplementaryFirst = uint32_t{0x10000};
  constexpr auto kSurrogateBits = 10;
  auto unit = uint32_t{0};
  if (not takeHex(text, 4, unit)) {
    return false;
  }
  if (unit >= kLowFirst and unit < kLowEnd) {
    return false;
  }
  if (unit < kHighFirst or unit >= kLowFirst) {
    appendUtf8(out, unit);
    return true;
  }
  auto low = uint32_t{0};
  if (not text.starts_with("\\u")) {
    return false;
  }
  text.remove_prefix(2);
  if (not takeHex(text, 4, low) or low < kLowFirst or low >= kLowEnd) {
    return false;
  }
  appendUtf8(out, kSupplementaryFirst + ((unit - kHighFirst) << kSurrogateBits)
                      + (low - kLowFirst));
  return true;
}

// The length of the UTF-8 sequence at the front of `text`, which starts with
// a byte of 0x80 or more, or 0 where it is not one: an overlong encoding, a
// surrogate, a code point past U+10FFFF, or one cut short.
size_t utf8SequenceLength(std::string_view text) {
  const auto byte = [&text](size_t i) { return static_cast<uint8_t>(text[i]); };
  const auto lead = byte(0);
  // The lowest and highest second byte each lead allows, which is what rules
  // out overlong encodings, surrogates and code points past U+10FFFF.
  auto length = size_t{0};
  auto secondLow = uint8_t{0x80};
  auto secondHigh = uint8_t{0xBF};
  if (lead >= 0xC2 and lead <= 0xDF) {
    length = 2;
  } else if (lead >= 0xE0 and lead <= 0xEF) {
    length = 3;
    secondLow = (lead == 0xE0) ? uint8_t{0xA0} : secondLow;
    secondHigh = (lead == 0xED) ? uint8_t{0x9F} : secondHigh;
  } else if (lead >= 0xF0 and lead <= 0xF4) {
    length = 4;
    secondLow = (lead == 0xF0) ? uint8_t{0x90} : secondLow;
    secondHigh = (lead == 0xF4) ? uint8_t{0x8F} : secondHigh;
  } else {
    return 0;
  }
  if (text.size() < length or byte(1) < secondLow or byte(1) > secondHigh) {
    return 0;
  }
  for (size_t i = 2; i < length; i++) {
    if (byte(i) < 0x80 or byte(i) > 0xBF) {
      return 0;
    }
  }
  return length;
}

}  // namespace

// Reads the quoted string at the front of `text`, quoted with `"` or `'`. As
// the FlatBuffers JSON parser does, it refuses a control character and text
// that is not UTF-8, and takes `\x` escapes as bytes.
bool takeString(std::string_view& text, std::string& out) {
  constexpr auto kFirstPrintable = uint8_t{0x20};
  constexpr auto kFirstMultibyte = uint8_t{0x80};
  const auto quote = text.front();
  text.remove_prefix(1);
  out.clear();
  while (not text.empty()) {
    const auto c = text.front();
    const auto byte = static_cast<uint8_t>(c);
    if (byte >= kFirstMultibyte) {
      const auto length = utf8SequenceLength(text);
      if (length == 0) {
        return false;
      }
      out += text.substr(0, length);
      text.remove_prefix(length);
      continue;
    }
    text.remove_prefix(1);
    if (c == quote) {
      return true;
    }
    if (byte < kFirstPrintable) {
      return false;
    }
    if (c != '\\') {
      out += c;
      continue;
    }
    if (text.empty()) {
      return false;
    }
    const auto escape = text.front();
    text.remove_prefix(1);
    auto escaped = uint32_t{0};
    switch (escape) {
      case '"':
      case '\'':
      case '\\':
      case '/':
        out += escape;
        break;
      case 'b':
        out += '\b';
        break;
      case 'f':
        out += '\f';
        break;
      case 'n':
        out += '\n';
        break;
      case 'r':
        out += '\r';
        break;
      case 't':
        out += '\t';
        break;
      case 'x':
        if (not takeHex(text, 2, escaped)) {
          return false;
        }
        out += static_cast<char>(escaped);
        break;
      case 'u':
        if (not takeUnicodeEscape(text, out)) {
          return false;
        }
        break;
      default:
        return false;
    }
  }
  return false;
}

namespace {
// The length of the run of digits at `from` in `text`, in `base` 10 or 16.
size_t digitsAt(std::string_view text, size_t from, bool hex) {
  auto end = from;
  while (end < text.size()
         and (hex ? isHexDigit(text[end]) : isDigit(text[end]))) {
    end++;
  }
  return end - from;
}

}  // namespace

std::optional<NumberToken> takeNumeral(std::string_view& text) {
  auto rest = text;
  if (rest.starts_with("-") || rest.starts_with("+")) rest.remove_prefix(1);
  if (!rest.empty() && !isDigit(rest.front()) && rest.front() != '.') {
    const auto name = takeIdentifier(rest);
    if (name != "inf" && name != "infinity" && name != "nan")
      return std::nullopt;
    const auto spelling = text.substr(0, text.size() - rest.size());
    text = rest;
    return NumberToken{spelling};
  }
  const auto hex = rest.starts_with("0x") or rest.starts_with("0X");
  const auto prefix = hex ? size_t{2} : size_t{0};
  const auto integerDigits = digitsAt(rest, prefix, hex);
  auto length = prefix + integerDigits;
  auto fractional = false;
  if (not hex and length < rest.size() and rest[length] == '.') {
    fractional = true;
    length += 1 + digitsAt(rest, length + 1, false);
  }
  if (length == prefix + (fractional ? 1 : 0)) {
    // No digit at all: `0x`, `.`, or a sign alone.
    return std::nullopt;
  }
  if (not hex and length < rest.size()
      and (rest[length] == 'e' or rest[length] == 'E')) {
    fractional = true;
    auto exponent = length + 1;
    if (exponent < rest.size()
        and (rest[exponent] == '+' or rest[exponent] == '-')) {
      exponent++;
    }
    const auto exponentDigits = digitsAt(rest, exponent, false);
    if (exponentDigits == 0) {
      return std::nullopt;
    }
    length = exponent + exponentDigits;
  }
  if (length < rest.size()
      and (isIdentifierChar(rest[length]) or rest[length] == '.')) {
    return std::nullopt;
  }

  const auto spelling = text.substr(0, text.size() - rest.size() + length);
  text = rest.substr(length);
  return NumberToken{spelling, hex, fractional};
}
}  // namespace fbrequest::detail
