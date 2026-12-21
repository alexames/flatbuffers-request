#pragma once
#include <cstdint>
#include <optional>
#include <string_view>

#include "fbrequest/Apply.hpp"
#include "fbrequest/Parse.hpp"
#include "fbrequest/Request.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
// Deep-copies the table at `ptr` (interpreted against `schema`'s root type)
// into `fbb`, finishing the buffer. Returns the offset of the copied root.
// The trusted source must meet the alignment requirements of verifyBuffer.
// With `useStringPooling`, identical strings share one copy in the output.
// Every field is read as its type declares it, as `verifyBuffer` reads it,
// and keeps its alignment. A union payload stored under NONE or under a member
// its union does not declare has no layout to copy it by: a union field keeps
// its discriminant and drops the payload, and an element of a vector of
// unions becomes an empty table. A vector of unions keeps only the elements
// its discriminants pair with, and its discriminants whole. A field at a
// vtable offset the schema does not declare is dropped. `tryApplyRequest`
// refuses a request that would copy any of these.
#ifdef FBREQUEST_WARN_DEPRECATED
[[deprecated(
    "Use copyBuffer for finished bytes or tryCopyTable and finishBuffer for a "
    "faithful copy")]]
#endif
flatbuffers::Offset<const flatbuffers::Table*> copyTable(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const uint8_t* ptr, bool useStringPooling);

// Parses a textual request (`put` / `patch` / `delete`) against `schema` into a
// serialized Request buffer. Returns nullopt when the request is malformed.
// Only the bytes `requestString` views are read; it need not be terminated.
// The buffer returned passes `fbrequest::wire::VerifyRequestBuffer`, whatever
// kind of payload it carries. Read the result with
// flatbuffers::GetRoot<fbrequest::wire::Request>(buffer.data()).
#ifdef FBREQUEST_WARN_DEPRECATED
[[deprecated(
    "Use parse(schema, text) and keep the returned Request "
    "alive")]] [[nodiscard]]
#endif
std::optional<ByteBuffer> parseFlatbufferRequest(
    const reflection::Schema* schema, std::string_view requestString);

// Applies `request` to `sourceTable`, as `tryApplyRequest` does, answering
// only the root: the offset of the new root, or a null offset, with nothing
// built, where the request does not make the edit it names. A null offset
// must not be passed to `Finish`; `tryApplyRequest` answers why it is null.
// When `useStringPooling` is true, identical strings are shared in the output.
#ifdef FBREQUEST_WARN_DEPRECATED
[[deprecated(
    "Use edit for finished bytes or tryApplyRequest and check ApplyOutcome "
    "before finishing")]]
#endif
[[nodiscard]] flatbuffers::Offset<const flatbuffers::Table*>
applyRequest(flatbuffers::FlatBufferBuilder& fbb,
             const reflection::Schema* schema,
             const flatbuffers::Table* sourceTable,
             const fbrequest::wire::Request* request,
             bool useStringPooling = false);
}  // namespace fbrequest
