#pragma once
#include <cstdint>
#include <expected>
#include <span>

#include "fbrequest/Error.hpp"
#include "fbrequest/Inspect.hpp"
#include "fbrequest/Limits.hpp"
#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
// Finish an applied root using the schema's four-byte file identifier, if
// declared. This also restores the identifier on previously untagged data.
void finishBuffer(flatbuffers::FlatBufferBuilder& builder,
                  const reflection::Schema& schema,
                  flatbuffers::Offset<const flatbuffers::Table*> root);

// Verify a finished source and build a faithful copy without finishing
// the caller's builder. The source must be independent of the builder.
// An invalid or lossy copy returns a null offset and writes nothing.
[[nodiscard]] flatbuffers::Offset<const flatbuffers::Table*> tryCopyTable(
    flatbuffers::FlatBufferBuilder& builder, const reflection::Schema& schema,
    std::span<const uint8_t> source, bool useStringPooling = false);

// Return an owned, finished copy. InvalidSchema and InvalidSource identify
// verification failures. Refused means the copy would lose information.
[[nodiscard]] std::expected<ByteBuffer, Error> copyBuffer(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    bool useStringPooling = false);

// Reuse structural verification while still checking copy fidelity.
[[nodiscard]] flatbuffers::Offset<const flatbuffers::Table*> tryCopyTable(
    flatbuffers::FlatBufferBuilder& builder, DocumentView source,
    bool useStringPooling = false);
[[nodiscard]] std::expected<ByteBuffer, Error> copyBuffer(
    DocumentView source, bool useStringPooling = false);

// Bound construction capacity and finished bytes. The request and vector
// growth limits do not apply to a copy. Over-budget copies return
// ResourceLimit.
[[nodiscard]] std::expected<ByteBuffer, Error> copyBuffer(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    bool useStringPooling, const Limits& limits);
[[nodiscard]] std::expected<ByteBuffer, Error> copyBuffer(DocumentView source,
                                                          bool useStringPooling,
                                                          const Limits& limits);

// Whether `buffer` is a finished flatbuffer whose root is a table of
// `schema`'s root type, every field within the buffer and read as its type
// declares it. Unlike FlatBuffers' reflection `Verify`, this reads a string or
// vector held through a 64-bit offset (`offset64`, `vector64`) through 64
// bits, a vector of structs at the struct's size, and a union member by its
// discriminant's value, as a table, a struct or a string. A union payload
// stored under NONE is not read, as FlatBuffers reads none; one stored under
// a member the union does not declare fails, and so does a vector of unions
// whose discriminants do not pair one to one with its elements.
//
// @param schema Schema the buffer was built against. Read, not stored.
// @param buffer The finished buffer. The base must be four-byte aligned,
//     or eight-byte aligned for stored 64-bit scalars, offsets, lengths or
//     structs with alignment of eight or more. Misaligned buffers fail.
// @return True where every field verifies; false for anything shorter than a
//     root offset, and for a buffer of FLATBUFFERS_MAX_BUFFER_SIZE or more.
[[nodiscard]] bool verifyBuffer(const reflection::Schema& schema,
                                std::span<const uint8_t> buffer);
}  // namespace fbrequest
