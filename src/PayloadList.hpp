#pragma once
#include <cstddef>
#include <cstdint>

#include "PayloadNumber.hpp"
#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"
namespace fbrequest::detail {
// How deeply maps and lists may nest in a payload, as the FlatBuffers parser
// bounds it, so that a hostile request cannot exhaust the stack.
inline constexpr int kMaxPayloadDepth = 64;
// A flexbuffer list. `IsVector` is true of a map too, and a typed vector
// reads as empty through `AsVector`, so neither is one.
inline bool isList(flexbuffers::Reference value) {
  return value.GetType() == flexbuffers::FBT_VECTOR;
}

// Whether `value` is a list of between 1 and `maxLength` scalars of
// `elementType`.
inline bool scalarListFits(flexbuffers::Reference value,
                           reflection::BaseType elementType, size_t maxLength) {
  if (not isList(value)) {
    return false;
  }
  const auto elements = value.AsVector();
  if (elements.size() == 0 or elements.size() > maxLength) {
    return false;
  }
  for (size_t i = 0; i < elements.size(); i++) {
    if (not scalarFits(elements[i], elementType)) {
      return false;
    }
  }
  return true;
}

}  // namespace fbrequest::detail
