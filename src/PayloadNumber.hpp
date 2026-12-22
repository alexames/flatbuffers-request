#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// The smallest magnitude a double rounds to infinity as a float32: halfway
// between the largest float32 and 2^128, a tie that rounds to the even
// neighbour, which is 2^128.
inline constexpr double kFloatRoundsToInfinity = 0x1.ffffffp127;

// Whether `value` is a value a scalar of `type` holds. A bool takes `true`,
// `false`, 0 or 1. An integer type takes an integer within its range, never a
// bool or a float. A float32 takes any integer, an infinity or NaN, or a
// finite float it does not round to infinity; a float64 any number.
bool scalarFits(flexbuffers::Reference value, reflection::BaseType type);

// Convert at the destination width. AsFloat converts integers via double,
// which loses information just beyond a float midpoint.
inline float asFloat32(flexbuffers::Reference value) {
  if (value.IsInt()) return static_cast<float>(value.AsInt64());
  if (value.IsUInt()) return static_cast<float>(value.AsUInt64());
  return value.AsFloat();
}

// The bytes of `value` as a scalar of `type`, in the first GetTypeSize(type)
// of the array. `value` must fit (see scalarFits).
std::array<uint8_t, 8> scalarBytes(flexbuffers::Reference value,
                                   reflection::BaseType type);

// Parse directly at the requested destination width.
template <class T>
std::optional<T> readFinite(std::string_view numeral);
extern template std::optional<float> readFinite<float>(std::string_view);
extern template std::optional<double> readFinite<double>(std::string_view);

// Convert one numeric or named token for the selected destination.
bool takeNumber(std::string_view& text, flexbuffers::Builder& builder,
                reflection::BaseType kind, bool tableJson);
bool takeEnumName(const reflection::Enum& enumDef, std::string_view name,
                  flexbuffers::Builder& builder);
}  // namespace fbrequest::detail
