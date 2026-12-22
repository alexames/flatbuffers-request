#pragma once
#include <cstdint>
#include <string_view>

#include "fbrequest/Buffer.hpp"
#include "flatbuffers/reflection.h"

namespace fbrequest {
// What applying a request came to.
enum class ApplyOutcome : uint8_t {
  // Every operation made the edit it names. The new root is built into the
  // builder. A put that writes the value a field already holds is applied.
  Applied,
  // The parent of an insertion is missing, or a delete names something
  // the buffer does not store: a field, an element
  // past the end of a vector, an element of a vector the buffer does not
  // store, anything inside a table or union it does not store, or a member of
  // a union other than the one it holds. Nothing is built. For a lone delete
  // the source already lacks what it names, so a caller treating delete as
  // idempotent keeps the source as the result. For a patch it means at least
  // one of its operations is NotStored and none of its operations is Refused;
  // the patch's other edits were not made either.
  NotStored,
  // A request cannot be applied (including insertion past the current end),
  // so nothing is built: a path the schema does not resolve, a union member
  // that holds no table, a delete inside a struct, a put whose payload is not
  // of its field's kind or writes nothing (a struct map naming no member or
  // an undeclared one, an empty array or one past its length), or vectors
  // grown past the bound below. The parser refuses each of these, the last
  // only as it would be for an empty builder; a hand-built request can still
  // carry one.
  //
  // Also a request that would write any table, edited or only copied, with 64
  // KiB or more of inline fields, which its vtable cannot describe. Tables
  // within 32 bytes of that limit are refused too.
  //
  // A put path exceeding the default verifier depth (including the root)
  // is refused before building, even for a well-formed request.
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
[[nodiscard]] constexpr std::string_view toString(ApplyOutcome value) noexcept {
  switch (value) {
    case ApplyOutcome::Applied:
      return "Applied";
    case ApplyOutcome::NotStored:
      return "NotStored";
    case ApplyOutcome::Refused:
      return "Refused";
  }
  return "Unknown";
}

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
//     `fbrequest::wire::VerifyRequestBuffer`: as `parse`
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

// A verified request view still requires a trusted source table. As above,
// the caller must check the outcome before finishing the returned root.
[[nodiscard]] inline ApplyResult tryApplyRequest(
    flatbuffers::FlatBufferBuilder& builder, const reflection::Schema& schema,
    const flatbuffers::Table& source, RequestView request,
    bool useStringPooling = false) {
  return tryApplyRequest(builder, &schema, &source, &request.serialized(),
                         useStringPooling);
}
}  // namespace fbrequest
