#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "flatbuffers/flexbuffers.h"

namespace fbrequest::detail {
// FlatBuffers 25.12 verifies FlexBuffers in one of two modes, and neither
// is enough alone. Without a reuse tracker every reference to a shared
// child verifies it again, so a few hundred references to one wide vector
// take quadratic time. With a tracker each child is verified once, but
// every hit on a vector-like child (a vector, map, string or blob) leaves
// the nesting counter raised, so 63 such hits fail any buffer, and a
// child is marked before its contents are checked, so cycles pass.
//
// FlexShape first walks the maps and untyped vectors, the only values
// that hold further values, reading only bytes it has bounds-checked. It
// applies the library's limit of 64 nested vector-like values to every
// path, counting each use of a shared child, which also rejects cycles.
// It allows at most one entry per encoded byte in total, and requires one
// key per map value. An unshared payload spends at least two bytes per
// entry, on its slot and its type, so only sharing can exceed the budget.
// The tracked verifier then checks everything else once. Every path it
// can recurse along is at most 64 levels deep, so its leaking nesting
// counter can be disabled without unbounding its recursion.
class FlexShape {
 public:
  explicit FlexShape(std::span<const uint8_t> bytes)
      : bytes_(bytes), remaining_(bytes.size()) {}

  [[nodiscard]] bool valid() {
    if (bytes_.size() < 3) return false;
    const auto width = bytes_.back();
    if (!validWidth(width) || width > bytes_.size() - 2) return false;
    return walk(bytes_.size() - 2 - width, width, bytes_[bytes_.size() - 2], 1);
  }

 private:
  static constexpr size_t maxDepth = 64;

  static bool validWidth(uint64_t width) {
    return width == 1 || width == 2 || width == 4 || width == 8;
  }

  // The types the library verifies through VerifyVector, which counts
  // nesting. Only untyped vectors and maps hold further references.
  static bool vectorLike(flexbuffers::Type type) {
    switch (type) {
      case flexbuffers::FBT_STRING:
      case flexbuffers::FBT_BLOB:
      case flexbuffers::FBT_MAP:
      case flexbuffers::FBT_VECTOR:
      case flexbuffers::FBT_VECTOR_INT:
      case flexbuffers::FBT_VECTOR_UINT:
      case flexbuffers::FBT_VECTOR_FLOAT:
      case flexbuffers::FBT_VECTOR_BOOL:
      case flexbuffers::FBT_VECTOR_KEY:
      case flexbuffers::FBT_VECTOR_STRING_DEPRECATED:
        return true;
      default:
        return false;
    }
  }

  // Reads a little-endian unsigned value of `width` bytes at `pos`, if
  // all of them lie in the buffer.
  bool read(size_t pos, uint64_t width, uint64_t& value) const {
    if (pos > bytes_.size() || width > bytes_.size() - pos) return false;
    value = 0;
    for (size_t i = 0; i < width; ++i)
      value |= static_cast<uint64_t>(bytes_[pos + i]) << (8 * i);
    return true;
  }

  // Visits the value whose slot starts at `slot`, `parentWidth` bytes wide.
  // Mirrors flexbuffers::Verifier: a vector-like value at `level` must
  // have level <= 64, with the root at level 1.
  bool walk(size_t slot, uint8_t parentWidth, uint8_t packed, size_t level) {
    const auto type = static_cast<flexbuffers::Type>(packed >> 2);
    if (!vectorLike(type)) return true;
    if (level > maxDepth) return false;
    if (type != flexbuffers::FBT_VECTOR && type != flexbuffers::FBT_MAP)
      return true;
    const auto width = static_cast<uint8_t>(1u << (packed & 3));
    uint64_t offset = 0;
    uint64_t size = 0;
    if (!read(slot, parentWidth, offset) || offset > slot) return false;
    const auto start = slot - static_cast<size_t>(offset);
    if (start < width || !read(start - width, width, size)) return false;
    // The slots and their type bytes must fit after the start.
    if (size > (bytes_.size() - start) / (width + 1u) || size > remaining_)
      return false;
    const auto count = static_cast<size_t>(size);
    remaining_ -= count;
    if (type == flexbuffers::FBT_MAP && !keysMatch(start, width, count))
      return false;
    const auto types = start + count * width;
    for (size_t i = 0; i < count; ++i)
      if (!walk(start + i * width, width, bytes_[types + i], level + 1))
        return false;
    return true;
  }

  // A map stores its keys vector's offset and width in the two slots
  // before its length. The library checks the keys vector but not that
  // it has one key for each value.
  bool keysMatch(size_t start, uint8_t width, size_t count) const {
    if (start < 3u * width) return false;
    const auto prefix = start - 3u * width;
    uint64_t offset = 0;
    uint64_t storedWidth = 0;
    uint64_t keys = 0;
    if (!read(prefix, width, offset) || offset > prefix
        || !read(prefix + width, width, storedWidth))
      return false;
    // The library keeps only the low byte of the stored width.
    const auto keyWidth = static_cast<uint8_t>(storedWidth);
    if (!validWidth(keyWidth)) return false;
    const auto vector = prefix - static_cast<size_t>(offset);
    return vector >= keyWidth && read(vector - keyWidth, keyWidth, keys)
           && keys == count;
  }

  std::span<const uint8_t> bytes_;
  size_t remaining_;
};

// Verifies a FlexBuffer in time and extra space linear in its size, with
// the library's nesting limit and one key per map value. The caller
// checks alignment as for flexbuffers::VerifyBuffer.
// `seen` receives the tracker's marks, one byte per encoded byte.
inline bool verifyFlexBuffer(std::span<const uint8_t> bytes,
                             std::vector<uint8_t>& seen) {
  if (!FlexShape(bytes).valid()) return false;
  flexbuffers::Verifier verifier(bytes.data(), bytes.size(), &seen,
                                 /*_check_alignment=*/true,
                                 std::numeric_limits<size_t>::max());
  return verifier.VerifyBuffer();
}

inline bool verifyFlexBuffer(std::span<const uint8_t> bytes) {
  std::vector<uint8_t> seen;
  return verifyFlexBuffer(bytes, seen);
}
}  // namespace fbrequest::detail
