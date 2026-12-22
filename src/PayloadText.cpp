#include "PayloadText.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <system_error>

#include "PayloadNumber.hpp"
#include "ReflectionLayout.hpp"
#include "StringScan.hpp"

namespace fbrequest::detail {
namespace {
// How deeply maps and lists may nest in a payload, as the FlatBuffers parser
// bounds it, so that a hostile request cannot exhaust the stack.
constexpr int kMaxPayloadDepth = 64;

bool isDigit(char c) { return c >= '0' and c <= '9'; }

bool isHexDigit(char c) {
  return isDigit(c) or (c >= 'a' and c <= 'f') or (c >= 'A' and c <= 'F');
}

bool isIdentifierChar(char c) {
  return isDigit(c) or (c >= 'a' and c <= 'z') or (c >= 'A' and c <= 'Z')
         or c == '_';
}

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

// The length of the run of digits at `from` in `text`, in `base` 10 or 16.
size_t digitsAt(std::string_view text, size_t from, bool hex) {
  auto end = from;
  while (end < text.size()
         and (hex ? isHexDigit(text[end]) : isDigit(text[end]))) {
    end++;
  }
  return end - from;
}

// A direct payload can contain nested struct maps and scalar arrays.
// Table JSON defers field selection until all union tags are available.
struct TokenTarget {
  const reflection::Schema* schema = nullptr;
  const reflection::Type* type = nullptr;
  bool element = false;
  reflection::BaseType kind() const {
    if (!type) return reflection::None;
    return element ? type->element() : type->base_type();
  }
  // The enum an integer destination is declared with, if any. Union tags
  // are never written directly.
  const reflection::Enum* enumType() const {
    const auto base = kind();
    if (!flatbuffers::IsInteger(base) || base == reflection::UType
        || type->index() < 0
        || static_cast<flatbuffers::uoffset_t>(type->index())
               >= schema->enums()->size())
      return nullptr;
    return schema->enums()->Get(
        static_cast<flatbuffers::uoffset_t>(type->index()));
  }
  TokenTarget member(const std::string& key) const {
    if (kind() != reflection::Obj) return {};
    const auto* object = fbrequest::layout::objectOf(schema, type);
    const auto* field = object->fields()->LookupByKey(key.c_str());
    return field ? TokenTarget{schema, field->type()} : TokenTarget{};
  }
};
bool takeNumber(std::string_view& text, flexbuffers::Builder& builder,
                reflection::BaseType kind, bool tableJson) {
  auto rest = text;
  const auto negative = rest.starts_with("-");
  if (negative or rest.starts_with("+")) {
    rest.remove_prefix(1);
  }
  if (not rest.empty() and not isDigit(rest.front()) and rest.front() != '.') {
    const auto name = takeIdentifier(rest);
    const auto sign = negative ? -1.0 : 1.0;
    if (name == "inf" or name == "infinity") {
      builder.Double(sign * std::numeric_limits<double>::infinity());
    } else if (name == "nan") {
      builder.Double(
          std::copysign(std::numeric_limits<double>::quiet_NaN(), sign));
    } else {
      return false;
    }
    text = rest;
    return true;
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
    return false;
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
      return false;
    }
    length = exponent + exponentDigits;
  }
  if (length < rest.size()
      and (isIdentifierChar(rest[length]) or rest[length] == '.')) {
    return false;
  }
  const auto numeral = rest.substr(0, length);
  if (kind == reflection::Float || kind == reflection::Double) {
    if (hex) return false;
    std::optional<double> value;
    if (kind == reflection::Float)
      value = readFinite<float>(numeral);
    else
      value = readFinite<double>(numeral);
    if (!value) return false;
    builder.Double(negative ? -*value : *value);
    text = rest.substr(length);
    return true;
  }

  auto magnitude = uint64_t{0};
  const auto* digits = numeral.data() + prefix;
  const auto parsed =
      fractional ? std::from_chars_result{digits, std::errc::invalid_argument}
                 : std::from_chars(digits, numeral.data() + numeral.size(),
                                   magnitude, hex ? 16 : 10);
  constexpr auto kSignedMagnitude =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  if (parsed.ec == std::errc{}
      and (not negative or magnitude <= kSignedMagnitude + 1)) {
    if (negative) {
      builder.Int(magnitude == kSignedMagnitude + 1
                      ? std::numeric_limits<int64_t>::min()
                      : -static_cast<int64_t>(magnitude));
    } else if (magnitude > kSignedMagnitude) {
      builder.UInt(magnitude);
    } else {
      builder.Int(static_cast<int64_t>(magnitude));
    }
  } else {
    // A hex numeral is an integer or nothing.
    if (hex) {
      return false;
    }
    // Keep the original decimal in the private validation tokens. The
    // table field's width determines whether a finite value overflows.
    if (tableJson) {
      const auto signedDigits =
          text.substr(0, text.size() - rest.size() + length);
      const auto digits =
          signedDigits.starts_with("+") ? signedDigits.substr(1) : signedDigits;
      builder.Blob(reinterpret_cast<const uint8_t*>(digits.data()),
                   digits.size());
      text = rest.substr(length);
      return true;
    }
    const auto number = readFinite<double>(numeral);
    if (not number) {
      return false;
    }
    builder.Double(negative ? -*number : *number);
  }
  rest.remove_prefix(length);
  text = rest;
  return true;
}

// Write the value of the member of `enumDef` spelled `name`, as table JSON
// accepts one declared name. A bit_flags enum takes one flag at a time.
bool takeEnumName(const reflection::Enum& enumDef, std::string_view name,
                  flexbuffers::Builder& builder) {
  for (const auto* member : *enumDef.values()) {
    if (member->name()->string_view() != name) continue;
    // Encode exactly as the same numeral: Int through INT64_MAX, and UInt
    // only for a ulong value past it, which reflection stores wrapped.
    const auto value = member->value();
    if (enumDef.underlying_type()->base_type() == reflection::ULong
        && value < 0)
      builder.UInt(static_cast<uint64_t>(value));
    else
      builder.Int(value);
    return true;
  }
  return false;
}

bool takeValue(std::string_view& text, flexbuffers::Builder& builder, int depth,
               bool tableJson = false, TokenTarget target = {}) {
  skipWhitespace(text);
  if (text.empty() or depth > kMaxPayloadDepth) {
    return false;
  }
  const auto c = text.front();
  if (c == '{') {
    text.remove_prefix(1);
    const auto start = builder.StartMap();
    auto key = std::string{};
    const auto read = takeItems(text, '}', [&] {
      if (text.starts_with("\"") or text.starts_with("'")) {
        if (not takeString(text, key)) {
          return false;
        }
      } else {
        key = takeIdentifier(text);
      }
      skipWhitespace(text);
      if (key.empty() or key.find('\0') != std::string::npos
          or not text.starts_with(":")) {
        return false;
      }
      text.remove_prefix(1);
      builder.Key(key);
      return takeValue(text, builder, depth + 1, tableJson, target.member(key));
    });
    if (not read) {
      return false;
    }
    builder.EndMap(start);
    return not builder.HasDuplicateKeys();
  }
  if (c == '[') {
    text.remove_prefix(1);
    const auto start = builder.StartVector();
    if (not takeItems(text, ']', [&] {
          return takeValue(text, builder, depth + 1, tableJson,
                           {target.schema, target.type, true});
        })) {
      return false;
    }
    builder.EndVector(start, false, false);
    return true;
  }
  // Direct puts read an enum name as its value, quoted or bare. Table JSON
  // leaves names to the FlatBuffers parser.
  const auto* enumDef = tableJson ? nullptr : target.enumType();
  if (c == '"' or c == '\'') {
    auto string = std::string{};
    if (not takeString(text, string)) {
      return false;
    }
    if (enumDef) return takeEnumName(*enumDef, string, builder);
    builder.String(string);
    return true;
  }
  if (isDigit(c) or c == '-' or c == '+' or c == '.') {
    return takeNumber(text, builder, target.kind(), tableJson);
  }
  auto rest = text;
  const auto name = takeIdentifier(rest);
  if (enumDef && !name.empty()) {
    if (!takeEnumName(*enumDef, name, builder)) return false;
    text = rest;
    return true;
  }
  if (name == "true" or name == "false") {
    builder.Bool(name == "true");
    text = rest;
    return true;
  }
  if (tableJson && !name.empty() && name != "inf" && name != "infinity"
      && name != "nan") {
    // A table can omit an optional value with null, and union tags can
    // be unquoted. ParseJson still checks the original token syntax.
    if (name == "null")
      builder.Null();
    else
      builder.String(name.data(), name.size());
    text = rest;
    return true;
  }
  return takeNumber(text, builder, target.kind(), tableJson);
}

}  // namespace

bool parseFlexValue(std::string_view& text, flexbuffers::Builder& builder,
                    const reflection::Schema& schema,
                    const reflection::Type& type, bool element) {
  return takeValue(text, builder, 0, false, {&schema, &type, element});
}

bool parseTableTokens(std::string_view text, flexbuffers::Builder& tokens) {
  return takeValue(text, tokens, 0, true);
}

}  // namespace fbrequest::detail
