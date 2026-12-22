#pragma once
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "fbrequest/Inspect.hpp"
#include "fbrequest/Limits.hpp"
#include "fbrequest/RequestTypes.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
struct EditOptions {
  bool useStringPooling = false;
  Limits limits{};
};

// Check the source and request, apply, finish and verify. The destination is
// scratch storage and must not alias schema, request or source. Only read the
// result on success. A failed edit never changes the original source.
// The verified view borrows the destination until it is cleared, modified or
// destroyed. FlatBuffers holds less than 64 KiB of inline fields per table. An
// edit that needs more is a ResourceLimit. So can be a patch with a step that
// needs more, and an edit that only copies such a table, whose padding can
// grow.
[[nodiscard]] std::expected<DocumentView, Error> editInto(
    flatbuffers::FlatBufferBuilder& destination,
    const reflection::Schema& schema, std::span<const uint8_t> source,
    RequestView request, EditOptions options = {});
[[nodiscard]] std::expected<ByteBuffer, Error> edit(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    RequestView request, EditOptions options = {});
[[nodiscard]] std::expected<ByteBuffer, Error> edit(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    std::string_view text, EditOptions options = {});

// Reuse input verification. The successful editInto result borrows the
// destination until it is cleared, modified or destroyed. Alternate two
// independent builders to use that result as the next input.
[[nodiscard]] std::expected<DocumentView, Error> editInto(
    flatbuffers::FlatBufferBuilder& destination, DocumentView source,
    RequestView request, EditOptions options = {});
[[nodiscard]] std::expected<ByteBuffer, Error> edit(DocumentView source,
                                                    RequestView request,
                                                    EditOptions options = {});
[[nodiscard]] std::expected<ByteBuffer, Error> edit(DocumentView source,
                                                    std::string_view text,
                                                    EditOptions options = {});

// Overwrite stored scalars and structs of a finished document the caller
// owns, without rebuilding it. Returns true after applying every put of
// `request`. Returns false with `document` unchanged when any operation
// needs a rebuild: call edit then. That covers deletes, inserts, absent
// fields or parents, strings, tables, whole vectors, key fields, embedded
// buffers, any table or vector the document references more than once
// (a rebuild would change only the named reference), writes that would
// touch another object in a buffer whose objects overlap, and documents
// edit refuses to copy, such as ones with undeclared fields. Verifies the
// document and checks and validates the request as edit does. Output and
// builder limits do not apply, since nothing is built and the document
// keeps its size. Errors leave `document` unchanged.
[[nodiscard]] std::expected<bool, Error> editInPlace(
    const reflection::Schema& schema, std::span<uint8_t> document,
    RequestView request, const Limits& limits = {});
}  // namespace fbrequest
