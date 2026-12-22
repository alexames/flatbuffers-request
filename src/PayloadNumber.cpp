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
#include "PayloadValue.hpp"
#include "flatbuffers/util.h"

namespace fbrequest::detail {
namespace {
// The smallest magnitude a double rounds to infinity as a float32: halfway
// between the largest float32 and 2^128, a tie that rounds to the even
// neighbour, which is 2^128.
constexpr double kFloatRoundsToInfinity = 0x1.ffffffp127;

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

}  // namespace fbrequest::detail
