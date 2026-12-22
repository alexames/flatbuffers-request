#pragma once
#include <cstdint>
#include <span>

#include "PayloadList.hpp"
#include "PayloadNumber.hpp"
#include "StructPayload.hpp"
#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// Whether `value` is a flexbuffer payload a put writes into a value of `type`:
// the field or member whole, or with `element`, one element of the vector or
// array it is. A table is not a flexbuffer payload, so it answers false. A
// whole vector of structs takes a list of what writeStructVectorPayload
// takes, no longer than a flatbuffer holds, and one element of one what
// writeStructElementPayload takes with an empty path.
bool payloadFits(const reflection::Schema* schema, const reflection::Type* type,
                 bool element, flexbuffers::Reference value,
                 bool inserting = false);

}  // namespace fbrequest::detail
