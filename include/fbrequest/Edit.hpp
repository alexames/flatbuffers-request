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
// destroyed.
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
}  // namespace fbrequest
