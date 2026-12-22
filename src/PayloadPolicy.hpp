#pragma once

#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "FlexVerification.hpp"
#include "PayloadValue.hpp"
#include "SchemaPath.hpp"
#include "TableCopy.hpp"

namespace fbrequest::detail {

// The widest scalar a flatbuffer or a flexbuffer stores. A flexbuffer aligns
// each value to its width from its start, and a finished flatbuffer is padded
// so its fields align from its start too, so either is read in place only
// from an address on this boundary.
inline constexpr std::size_t kPayloadAlignment = 8;

struct alignas(kPayloadAlignment) PayloadWord {
  std::array<uint8_t, kPayloadAlignment> bytes;
};

inline bool isPayloadAligned(std::span<const uint8_t> bytes) {
  return reinterpret_cast<std::uintptr_t>(bytes.data()) % kPayloadAlignment
         == 0;
}

// `bytes`, or a copy of them in `storage` where they do not start on a
// kPayloadAlignment boundary. A buffer nested in a request is only as aligned
// as what carries it: a [uint8] vector's data is 4-byte aligned within the
// request buffer, and a flexbuffer blob's only to the width of its length
// prefix, often 1 byte. The span returned is valid while both `bytes` and
// `storage` are.
inline std::span<const uint8_t> alignPayload(
    std::span<const uint8_t> bytes, std::vector<PayloadWord>& storage) {
  if (bytes.empty() or isPayloadAligned(bytes)) {
    return bytes;
  }
  storage.resize((bytes.size() + kPayloadAlignment - 1) / kPayloadAlignment);
  std::memcpy(storage.data(), bytes.data(), bytes.size());
  return {reinterpret_cast<const uint8_t*>(storage.data()), bytes.size()};
}

// The root table of the flatbuffer `payload` holds, which must already be
// aligned (see alignPayload).
inline const flatbuffers::Table& payloadTableRoot(
    std::span<const uint8_t> payload) {
  assert(payload.empty() or isPayloadAligned(payload));
  return *flatbuffers::GetAnyRoot(payload.data());
}

// The root of the flexbuffer `payload` holds, which must already be aligned
// (see alignPayload).
inline flexbuffers::Reference payloadFlexRoot(
    std::span<const uint8_t> payload) {
  assert(payload.empty() or isPayloadAligned(payload));
  return flexbuffers::GetRoot(payload.data(), payload.size());
}

struct WritePayload {
  std::span<const uint8_t> bytes;
  bool inserting = false;
  // An enclosing vector on the path keeps its own length.
  bool insertsHere(reflection::BaseType kind,
                   std::span<const uint32_t> rest) const {
    return inserting && rest.size() == (kind == reflection::Union ? 2u : 1u);
  }
};

// Text and typed inputs already have a decoded FlexBuffers value. Binary
// requests must verify their bytes before asking the same question.
inline bool valueFits(const reflection::Schema& schema,
                      const Destination& target, flexbuffers::Reference value,
                      bool inserting) {
  return target.field
         && payloadFits(&schema, target.field->type(), target.element, value,
                        inserting);
}

// The verifier checks the two vectors of a map independently. Check
// their lengths together before using either one. Unlike the verifier,
// this traversal charges every occurrence of a shared container. Each
// unshared slot occupies at least one byte, so ordinary requests always
// fit. Limit both expanded work and recursion even for shared subtrees.
inline bool validContainers(flexbuffers::Reference value, size_t& remaining,
                            size_t depth = 64) {
  if (!value.IsVector()) return true;
  const auto values = value.AsVector();
  if (!depth || values.size() > remaining) return false;
  remaining -= values.size();
  if (value.IsMap() && value.AsMap().Keys().size() != values.size())
    return false;
  for (size_t i = 0; i < values.size(); ++i)
    if (!validContainers(values[i], remaining, depth - 1)) return false;
  return true;
}

// The caller keeps the aligned input alive while using the reference.
inline std::optional<flexbuffers::Reference> verifiedFlex(
    std::span<const uint8_t> bytes) {
  if (!verifyFlexBuffer(bytes)) return std::nullopt;
  auto root = payloadFlexRoot(bytes);
  size_t remaining = bytes.size();
  if (!validContainers(root, remaining)) return std::nullopt;
  return root;
}

template <class Fits>
bool flexPayloadFits(std::span<const uint8_t> payload, Fits fits) {
  auto root = verifiedFlex(payload);
  return root && fits(*root);
}

// The callback sees verified aligned bytes only for the duration of the
// call. Reuse alignment storage across elements, including unaligned blobs.
template <class Visit>
bool visitTables(const reflection::Schema& schema,
                 const reflection::Object& def, flexbuffers::Reference root,
                 VectorLimit limit, Visit visit) {
  if (root.GetType() != flexbuffers::FBT_VECTOR) return false;
  const auto elements = root.AsVector();
  std::vector<PayloadWord> storage;
  for (size_t i = 0; i < elements.size(); ++i) {
    if (!elements[i].IsBlob()) return false;
    const auto blob = elements[i].AsBlob();
    const auto bytes = alignPayload({blob.data(), blob.size()}, storage);
    if (!verifyTableBuffer(&schema, &def, bytes, limit) || !visit(bytes, i))
      return false;
  }
  return true;
}

// Check a wire write independently of the document. Consumers such as
// description can use the checked values without verifying tables twice.
template <class Flex, class TableVisitor>
bool visitPayload(const reflection::Schema& schema, const Destination& target,
                  WritePayload payload, std::vector<PayloadWord>& storage,
                  Flex flex, TableVisitor table) {
  const auto bytes = alignPayload(payload.bytes, storage);
  if (target.payloadKind() == PayloadKind::Table)
    return verifyTableBuffer(&schema, target.object, bytes, {})
           && table(bytes, 0);
  return flexPayloadFits(bytes, [&](auto value) {
    if (target.payloadKind() == PayloadKind::TableVector)
      return visitTables(schema, *target.object, value, {}, table);
    return valueFits(schema, target, value, payload.inserting) && flex(value);
  });
}
}  // namespace fbrequest::detail
