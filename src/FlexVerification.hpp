#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "flatbuffers/flexbuffers.h"

namespace fbrequest::detail {
// FlatBuffers 25.12 charges tracker hits for all vector-like values,
// including strings and blobs, against the nesting limit. A flat
// vector of inline values, strings and blobs takes constant work
// per slot to verify even without tracking. Inspect only the root type
// table, checking the bounds of each read independently. This selects
// a verifier mode only. VerifyBuffer still checks the complete buffer.
inline bool hasOnlyFlexLeaves(std::span<const uint8_t> bytes) {
  if (bytes.size() < 3) return false;
  const auto width = bytes.back();
  if (width > 8 || !std::has_single_bit(width) || width > bytes.size() - 2)
    return false;
  const auto root = bytes.size() - 2 - width;
  const auto offset = flexbuffers::ReadUInt64(bytes.data() + root, width);
  if (offset > root) return false;
  const auto start = root - static_cast<size_t>(offset);
  const auto stride = static_cast<uint8_t>(1u << (bytes[bytes.size() - 2] & 3));
  if (start < stride) return false;
  const auto count =
      flexbuffers::ReadUInt64(bytes.data() + start - stride, stride);
  if (count > (bytes.size() - start) / (stride + 1)) return false;
  const auto n = static_cast<size_t>(count);
  return std::ranges::all_of(
      bytes.subspan(start + n * stride, n), [](uint8_t packed) {
        const auto type = static_cast<flexbuffers::Type>(packed >> 2);
        return flexbuffers::IsInline(type) || type == flexbuffers::FBT_STRING
               || type == flexbuffers::FBT_BLOB;
      });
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

// Never trust tracker hits alone. The library marks a child before
// checking its contents, so the independent walk must also bound cycles.
struct RequestFlexVerifier {
  std::vector<uint8_t> seen;

  // Scalar roots have no children to revisit. The penultimate byte is
  // the packed root type, with two low bits for the value width.
  std::optional<flexbuffers::Reference> verify(std::span<const uint8_t> bytes) {
    if (bytes.size() < 3) return std::nullopt;
    const auto kind = bytes[bytes.size() - 2] >> 2;
    const bool track =
        (kind == flexbuffers::FBT_VECTOR && !hasOnlyFlexLeaves(bytes))
        || kind == flexbuffers::FBT_MAP || kind == flexbuffers::FBT_VECTOR_KEY
        || kind == flexbuffers::FBT_VECTOR_STRING_DEPRECATED;
    if (!flexbuffers::VerifyBuffer(bytes.data(), bytes.size(),
                                   track ? &seen : nullptr))
      return std::nullopt;
    auto root = flexbuffers::GetRoot(bytes.data(), bytes.size());
    size_t remaining = bytes.size();
    if (!validContainers(root, remaining)) return std::nullopt;
    return root;
  }
};
}  // namespace fbrequest::detail
