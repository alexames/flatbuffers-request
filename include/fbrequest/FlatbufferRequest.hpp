#pragma once
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "fbrequest/Builder.hpp"
#include "fbrequest/Error.hpp"
#include "fbrequest/Inspect.hpp"
#include "fbrequest/Path.hpp"
#include "fbrequest/Request.hpp"
#include "fbrequest/Tokens.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {

// Finish an applied root using the schema's four-byte file identifier, if
// declared. This also restores the identifier on previously untagged data.
void finishBuffer(flatbuffers::FlatBufferBuilder& builder,
                  const reflection::Schema& schema,
                  flatbuffers::Offset<const flatbuffers::Table*> root);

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

// Verify a finished source and build a faithful copy without finishing
// the caller's builder. The source must be independent of the builder.
// An invalid or lossy copy returns a null offset and writes nothing.
[[nodiscard]] flatbuffers::Offset<const flatbuffers::Table*> tryCopyTable(
    flatbuffers::FlatBufferBuilder& builder, const reflection::Schema& schema,
    std::span<const uint8_t> source, bool useStringPooling = false);

// Return an owned, finished copy or nullopt if any field would be lost.
[[nodiscard]] std::optional<ByteBuffer> copyBuffer(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    bool useStringPooling = false);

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
[[nodiscard]] bool verifyBuffer(const reflection::Schema* schema,
                                std::span<const uint8_t> buffer);

// Borrowed slices into the original text. A patch value includes its braces.
// This checks token boundaries only. Parse against a schema before applying.
struct RequestParts {
  fbrequest::wire::Operation operation;
  std::string_view path;
  std::string_view value;
};
[[nodiscard]] std::optional<RequestParts> split(std::string_view text);

struct Limits {
  std::size_t maxRequestBytes = FLATBUFFERS_MAX_BUFFER_SIZE - 1;
  // Caps both the finished buffer and cumulative vector growth, including
  // a conservative allowance for empty strings and tables used as padding.
  std::size_t maxOutputBytes = FLATBUFFERS_MAX_BUFFER_SIZE - 1;
  std::size_t maxOperations = FLATBUFFERS_MAX_BUFFER_SIZE;
  std::size_t maxPathDepth = 256;
  std::size_t maxPatchDepth = 60;
  // Element bytes per new, replaced or grown vector, including vectors in
  // table payloads. Offset targets and patch scratch are separate.
  uint64_t maxVectorBytes = FLATBUFFERS_MAX_BUFFER_SIZE / 2;
};

// Detailed parse errors use byte positions and zero-based nested operation
// indices.
[[nodiscard]] std::expected<Request, Error> parse(
    const reflection::Schema& schema, std::string_view text,
    const Limits& limits = {});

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

struct EditOptions {
  bool useStringPooling = false;
  Limits limits{};
};

// Check the source and request, apply, finish and verify. The destination is
// scratch storage and must not alias schema, request or source. Only read the
// result on success. A failed edit never changes the original source.
[[nodiscard]] std::expected<void, Error> editInto(
    flatbuffers::FlatBufferBuilder& destination,
    const reflection::Schema& schema, std::span<const uint8_t> source,
    RequestView request, EditOptions options = {});
[[nodiscard]] std::expected<ByteBuffer, Error> edit(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    RequestView request, EditOptions options = {});
[[nodiscard]] std::expected<ByteBuffer, Error> edit(
    const reflection::Schema& schema, std::span<const uint8_t> source,
    std::string_view text, EditOptions options = {});

// What applying a request came to.
enum class ApplyOutcome : uint8_t {
  // Every operation made the edit it names. The new root is built into the
  // builder. A put that writes the value a field already holds is applied.
  Applied,
  // A delete names something the buffer does not store: a field, an element
  // past the end of a vector, an element of a vector the buffer does not
  // store, anything inside a table or union it does not store, or a member of
  // a union other than the one it holds. Nothing is built. For a lone delete
  // the source already lacks what it names, so a caller treating delete as
  // idempotent keeps the source as the result. For a patch it means at least
  // one of its deletes is NotStored and none of its operations is Refused;
  // the patch's other edits were not made either.
  NotStored,
  // An operation cannot make the edit it names, whatever the buffer stores,
  // so nothing is built: a path the schema does not resolve, a union member
  // that holds no table, a delete inside a struct, a put whose payload is not
  // of its field's kind or writes nothing (a struct map naming no member or
  // an undeclared one, an empty array or one past its length), or vectors
  // grown past the bound below. The parser refuses each of these, the last
  // only as it would be for an empty builder; a hand-built request can still
  // carry one.
  //
  // Also a request missing a member the parser always writes -- an
  // operation's path, a put's payload, a patch's operations and their types
  // -- and a patch whose path stops anywhere but a table or a struct a put
  // could reach, whatever operations it holds.
  //
  // Also an operation that would copy, unedited, what no copy keeps as it
  // was, in the source or in a put's value: a union payload stored under NONE
  // or under a member its union does not declare, a vector of unions whose
  // discriminants do not pair one to one with its elements, a discriminant
  // stored without its union, or a field the schema does not declare. A request
  // that removes such a field, or switches the union to another member, does
  // not copy it.
  Refused,
};

// The result of `tryApplyRequest`.
struct ApplyResult {
  // The new root, built into the builder the request was applied with. Null,
  // and not to be passed to `Finish`, unless `outcome` is Applied.
  flatbuffers::Offset<const flatbuffers::Table*> root{};
  // What the apply came to.
  ApplyOutcome outcome{ApplyOutcome::Refused};
};

// Applies `request` to `sourceTable`, building the resulting table into `fbb`
// only where every operation makes the edit it names.
//
// A patch is all or nothing. Each of its operations is checked against the
// table the operations before it left; the patch answers Refused where any
// is Refused, otherwise NotStored where any is NotStored, and builds nothing
// for either. An empty patch names no edit: it is Applied and builds a copy,
// where its path stops at a table or a struct a put could reach, and is
// Refused elsewhere, as any patch is.
//
// The bytes `fbb` holds on entry, and those of every vector a request grows
// or builds whole -- each counted at the most its elements take, a string or
// table at its payload's bytes -- are at most half of what a flatbuffer
// holds together, or the request is Refused. A request that is Applied grows
// every vector it names. What the rest of the table copies beside them is not
// counted.
//
// @param fbb Builder the new root is built into. Nothing is added to it for an
//     outcome other than Applied. The caller finishes it.
// @param schema Schema `sourceTable` and the request were built against. Read,
//     not stored.
// @param sourceTable Root table to apply the request to, of `schema`'s root
//     type, in an aligned buffer that `verifyBuffer` accepts. Read, not stored;
//     it need not outlive the call.
// @param request The request, in a buffer that passes
//     `fbrequest::wire::VerifyRequestBuffer`: as `parseFlatbufferRequest`
//     serializes one, or built by hand. What that verifier does not check
//     is checked here: what its paths name, and what each payload holds,
//     verified as the flatbuffer or flexbuffer its path calls for. Read, not
//     stored.
// @param useStringPooling When true, identical strings are shared in the
//     output.
// @return The root built and Applied, or a null root and why nothing was
//     built.
[[nodiscard]] ApplyResult tryApplyRequest(
    flatbuffers::FlatBufferBuilder& fbb, const reflection::Schema* schema,
    const flatbuffers::Table* sourceTable,
    const fbrequest::wire::Request* request, bool useStringPooling = false);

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
