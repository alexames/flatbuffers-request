#pragma once
#include <optional>
#include <string_view>

namespace fbrequest::detail {
// Parse directly at the requested destination width.
template <class T>
std::optional<T> readFinite(std::string_view numeral);
extern template std::optional<float> readFinite<float>(std::string_view);
extern template std::optional<double> readFinite<double>(std::string_view);
}  // namespace fbrequest::detail
