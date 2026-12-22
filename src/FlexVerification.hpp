#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <vector>

#include "flatbuffers/flexbuffers.h"

namespace fbrequest::detail {
// FlatBuffers 25.12 counts tracker hits for strings and blobs against
// the nesting limit. A flat vector of these leaves takes constant work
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

// Let the library remember verified children within this buffer only.
// Scalar roots have no children to revisit. The penultimate byte is
// the packed root type, with two low bits for the value width.
inline bool verifyFlexBuffer(std::span<const uint8_t> bytes) {
  if (bytes.size() < 3) return false;
  const auto kind = bytes[bytes.size() - 2] >> 2;
  const bool track =
      (kind == flexbuffers::FBT_VECTOR && !hasOnlyFlexLeaves(bytes))
      || kind == flexbuffers::FBT_MAP || kind == flexbuffers::FBT_VECTOR_KEY
      || kind == flexbuffers::FBT_VECTOR_STRING_DEPRECATED;
  std::vector<uint8_t> seen;
  return flexbuffers::VerifyBuffer(bytes.data(), bytes.size(),
                                   track ? &seen : nullptr);
}
}  // namespace fbrequest::detail
