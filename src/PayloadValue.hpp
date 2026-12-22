#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// How deeply maps and lists may nest in a payload, as the FlatBuffers parser
// bounds it, so that a hostile request cannot exhaust the stack.
inline constexpr int kMaxPayloadDepth = 64;

// What a put's flexbuffer payload may hold, decided once for the parser, which
// refuses a request whose payload does not fit, and for the apply, which
// refuses a hand-built request the parser would not have produced. Internal
// to the library; not part of the installed public headers.

// Reads the JSON value at the front of `text` into `builder`, advancing `text`
// past it and no further. Maps (keys quoted or bare), lists, strings, `true`
// and `false` are read as the FlatBuffers JSON parser reads them, a trailing
// comma included. A number is read exactly: a decimal or hex integer as a
// signed 64-bit integer, or as an unsigned one where only that holds it, and
// decimal floating-point values at their destination width.
// Answers false, with `text` and `builder` unspecified, for text that
// does not start with such a value: `null`, a hex integer past 64 bits or
// for a floating destination, a finite numeral that overflows its float or
// double destination (a double where none is known), a numeral running on
// into a name or a second point (`5abc`, `5..`), a string holding a control
// character or text that is not UTF-8, a duplicated map key, or nesting
// past the FlatBuffers parser's depth.
bool parseFlexValue(std::string_view& text, flexbuffers::Builder& builder,
                    const reflection::Schema& schema,
                    const reflection::Type& type, bool element);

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

// Field writes merge named members. A vector element may also be
// created by an empty map. Inserts and whole-vector replacements require
// complete images, including nested structures and fixed arrays.
enum class StructWrite { Field, Element, Complete };

// The path names byte offsets through nested structs and optionally a
// final scalar array index. Discard the partial image on failure.
bool writeStructPayload(const reflection::Schema* schema,
                        const reflection::Object* structDef,
                        std::span<uint8_t> image,
                        std::span<const uint32_t> path,
                        flexbuffers::Reference value,
                        StructWrite mode = StructWrite::Field);

// Check a field or an element, optionally at a path within a struct.
bool payloadFits(const reflection::Schema* schema, const reflection::Type* type,
                 bool element, flexbuffers::Reference value,
                 bool inserting = false, std::span<const uint32_t> rest = {});

}  // namespace fbrequest::detail
