#pragma once
#include <cstdint>
#include <span>

#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"
namespace fbrequest::detail {
// Field writes merge named members. A vector element may also be
// created by an empty map. Inserts and whole-vector replacements require
// complete images, including nested structures and fixed arrays.
enum class StructWrite { Field, Element, Complete };

// The path names byte offsets through nested structs and optionally a
// final scalar array index. An empty path names the whole image and
// requires a map. Complete mode requires an empty path and all members.
// Reject unknown or repeated members, type or range mismatches and arrays
// of structs. On false the caller must discard the partially written image.
bool writeStructPayload(const reflection::Schema* schema,
                        const reflection::Object* structDef,
                        std::span<uint8_t> image,
                        std::span<const uint32_t> path,
                        flexbuffers::Reference value,
                        StructWrite mode = StructWrite::Field);

}  // namespace fbrequest::detail
