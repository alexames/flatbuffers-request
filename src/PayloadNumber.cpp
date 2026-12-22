#include "PayloadNumber.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <system_error>
#include <type_traits>
#ifdef __APPLE__
#include <xlocale.h>
#endif
#include "PayloadLexer.hpp"
#include "flatbuffers/util.h"

namespace fbrequest::detail {
namespace {
// Whether a flexbuffer integer is a value `Integer` holds.
template <typename Integer>
bool integerFits(flexbuffers::Reference value) {
  constexpr auto kMax =
      static_cast<uint64_t>(std::numeric_limits<Integer>::max());
  if (value.IsUInt()) {
    return value.AsUInt64() <= kMax;
  }
  if (not value.IsInt()) {
    return false;
  }
  const auto number = value.AsInt64();
  if (number < 0) {
    return std::numeric_limits<Integer>::is_signed
           and number
                   >= static_cast<int64_t>(std::numeric_limits<Integer>::min());
  }
  return static_cast<uint64_t>(number) <= kMax;
}

}  // namespace

// Parse at the target width. Going through a double can move a decimal
// onto the wrong side of a float midpoint.
template <class T>
std::optional<T> readFinite(std::string_view numeral) {
  T number{};
  const auto* first = numeral.data();
  const auto* last = first + numeral.size();
  if constexpr (requires { std::from_chars(first, last, number); }) {
    const auto parsed = std::from_chars(first, last, number);
    if (parsed.ptr != last) return std::nullopt;
    if (parsed.ec == std::errc{}) return number;
    if (parsed.ec != std::errc::result_out_of_range) return std::nullopt;
  }
  // Underflow to zero is allowed. Older libc++ also lacks floating
  // from_chars. FlatBuffers can fall back to strtod for float on Apple.
#ifdef __APPLE__
  if constexpr (std::is_same_v<T, float>) {
    const std::string text(numeral);
    char* end = nullptr;
    number = strtof_l(text.c_str(), &end, LC_C_LOCALE);
    if (end != text.c_str() + text.size() || !std::isfinite(number))
      return std::nullopt;
    return number;
  }
#endif
  if (not flatbuffers::StringToNumber(std::string{numeral}.c_str(), &number)
      or not std::isfinite(number)) {
    return std::nullopt;
  }
  return number;
}

template std::optional<float> readFinite<float>(std::string_view);
template std::optional<double> readFinite<double>(std::string_view);

bool scalarFits(flexbuffers::Reference value, reflection::BaseType type) {
  const auto isInteger = value.IsInt() or value.IsUInt();
  switch (type) {
    case reflection::Bool:
      // 0 and 1 are the bool an integer spells; no other number is one.
      return value.IsBool() or integerFits<bool>(value);
    case reflection::Byte:
      return integerFits<int8_t>(value);
    case reflection::UByte:
      return integerFits<uint8_t>(value);
    case reflection::Short:
      return integerFits<int16_t>(value);
    case reflection::UShort:
      return integerFits<uint16_t>(value);
    case reflection::Int:
      return integerFits<int32_t>(value);
    case reflection::UInt:
      return integerFits<uint32_t>(value);
    case reflection::Long:
      return integerFits<int64_t>(value);
    case reflection::ULong:
      return integerFits<uint64_t>(value);
    case reflection::Float:
      // A finite value a float32 rounds to infinity is not one it holds. An
      // infinity or a NaN is, as itself.
      return isInteger
             or (value.IsFloat()
                 and (not std::isfinite(value.AsDouble())
                      or std::fabs(value.AsDouble()) < kFloatRoundsToInfinity));
    case reflection::Double:
      return isInteger or value.IsFloat();
    default:
      return false;
  }
}

std::array<uint8_t, 8> scalarBytes(flexbuffers::Reference value,
                                   reflection::BaseType type) {
  auto bytes = std::array<uint8_t, 8>{};
  const auto store = [&bytes](auto scalar) {
    std::memcpy(bytes.data(), &scalar, sizeof(scalar));
  };
  switch (type) {
    case reflection::Bool:
      store(value.AsBool());
      break;
    case reflection::Byte:
      store(value.AsInt8());
      break;
    case reflection::UType:
    case reflection::UByte:
      store(value.AsUInt8());
      break;
    case reflection::Short:
      store(value.AsInt16());
      break;
    case reflection::UShort:
      store(value.AsUInt16());
      break;
    case reflection::Int:
      store(value.AsInt32());
      break;
    case reflection::UInt:
      store(value.AsUInt32());
      break;
    case reflection::Long:
      store(value.AsInt64());
      break;
    case reflection::ULong:
      store(value.AsUInt64());
      break;
    case reflection::Float:
      store(asFloat32(value));
      break;
    case reflection::Double:
      store(value.AsDouble());
      break;
    default:
      break;
  }
  return bytes;
}

bool takeNumber(std::string_view& text, flexbuffers::Builder& builder,
                reflection::BaseType kind, bool tableJson) {
  auto rest = text;
  const auto token = takeNumeral(rest);
  if (!token) return false;
  const auto [spelling, hex, fractional] = *token;
  const auto negative = spelling.starts_with("-");
  const auto numeral =
      spelling.substr(negative || spelling.starts_with("+") ? 1 : 0);
  if (numeral == "inf" || numeral == "infinity" || numeral == "nan") {
    const double value = numeral == "nan"
                             ? std::numeric_limits<double>::quiet_NaN()
                             : std::numeric_limits<double>::infinity();
    builder.Double(std::copysign(value, negative ? -1.0 : 1.0));
    text = rest;
    return true;
  }
  const auto prefix = hex ? size_t{2} : size_t{0};
  if (kind == reflection::Float || kind == reflection::Double) {
    if (hex) return false;
    std::optional<double> value;
    if (kind == reflection::Float)
      value = readFinite<float>(numeral);
    else
      value = readFinite<double>(numeral);
    if (!value) return false;
    builder.Double(negative ? -*value : *value);
    text = rest;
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
      const auto signedDigits = spelling;
      const auto digits =
          signedDigits.starts_with("+") ? signedDigits.substr(1) : signedDigits;
      builder.Blob(reinterpret_cast<const uint8_t*>(digits.data()),
                   digits.size());
      text = rest;
      return true;
    }
    const auto number = readFinite<double>(numeral);
    if (not number) {
      return false;
    }
    builder.Double(negative ? -*number : *number);
  }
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

}  // namespace fbrequest::detail
