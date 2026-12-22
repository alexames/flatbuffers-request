#pragma once
#include <string_view>

#include "flatbuffers/flexbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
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

// Preserve JSON token types for validation after union selection.
bool parseTableTokens(std::string_view text, flexbuffers::Builder& tokens);
}  // namespace fbrequest::detail
