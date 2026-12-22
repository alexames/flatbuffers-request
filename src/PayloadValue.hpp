#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// A flexbuffer list. `IsVector` is true of a map too, and a typed vector
// reads as empty through `AsVector`, so neither is one.
inline bool isList(flexbuffers::Reference value) {
  return value.GetType() == flexbuffers::FBT_VECTOR;
}

// What a put's flexbuffer payload may hold, decided once for the parser, which
// refuses a request whose payload does not fit, and for the apply, which
// refuses a hand-built request the parser would not have produced. Internal
// to the library; not part of the installed public headers.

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

// Writes `value` into `image`, the bytes of a struct of `structDef`, at the
// member `path` names: byte offsets into successively nested structs and, last,
// an element index into a fixed-length array. An empty `path` takes `value` as
// a map of the struct, naming any subset of its members.
//
// Answers false where `value` writes nothing or is not a value the member
// takes: a map naming no member, or a member the struct does not declare, or a
// member whose own value does not fit; an empty array, or one longer than its
// declared length; an array of structs; a scalar of the wrong kind. `image` is
// then partly written, and the caller discards it.
bool writeStructPayload(const reflection::Schema* schema,
                        const reflection::Object* structDef,
                        std::span<uint8_t> image,
                        std::span<const uint32_t> path,
                        flexbuffers::Reference value);

// Writes `value` into `image`, the bytes of an element of a vector of
// `structDef`, at the member `path` names, as writeStructPayload writes a
// struct, except that an empty map with an empty `path` is taken and writes
// nothing: it names the element alone, which a put creates zeroed where the
// vector does not reach it. writeStructPayload refuses an empty map, since a
// struct field's put of one would make no edit. Answers false where
// writeStructPayload does, with `image` then partly written.
bool writeStructElementPayload(const reflection::Schema* schema,
                               const reflection::Object* structDef,
                               std::span<uint8_t> image,
                               std::span<const uint32_t> path,
                               flexbuffers::Reference value);

// Writes `value`, one element of a whole-vector payload for a vector of
// `structDef`, into `image`, the element's bytes. `value` is a map naming
// every member of the struct exactly once: a nested struct by a map of the
// same form, a fixed-length array of scalars by a list of exactly its length,
// a scalar by a value it holds (see scalarFits). Answers false, with `image`
// partly written, for any other value: a member missing, undeclared or named
// twice, an array of another length, or a member that is an array of
// structs, which no value writes.
bool writeStructVectorPayload(const reflection::Schema* schema,
                              const reflection::Object* structDef,
                              std::span<uint8_t> image,
                              flexbuffers::Reference value);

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
