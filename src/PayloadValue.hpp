#pragma once
#include <cstdint>
#include <span>

#include "PayloadList.hpp"
#include "PayloadNumber.hpp"
#include "StructPayload.hpp"
#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// Return true if the decoded value fits the field or, with element set,
// one element of its vector or array. Tables use FlatBuffers separately.
// Only struct targets use rest, the remaining member offsets and optional
// array index. Inserts require a complete element. Puts can merge members.
// Whole vectors always require every element to be complete.
bool payloadFits(const reflection::Schema* schema, const reflection::Type* type,
                 bool element, flexbuffers::Reference value,
                 bool inserting = false, std::span<const uint32_t> rest = {});

}  // namespace fbrequest::detail
