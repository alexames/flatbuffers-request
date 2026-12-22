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
// Keys cost the tracked verifier more than other leaves. It loops over
// every element of each distinct key vector, even ones that overlap, and
// checks a key by scanning forward over zero bytes to the first nonzero
// byte. Many keys starting inside one run of zeros therefore cost time
// quadratic in the run. That check also accepts a key that has no
// terminating zero byte inside the buffer.
//
// FlexShape first walks the maps and untyped vectors, the only values
// that hold further values, reading only bytes it has bounds-checked. It
// applies the library's limit of 64 nested vector-like values to every
// path, counting each use of a shared child, which also rejects cycles.
// It allows at most one entry per encoded byte in total, and requires one
// key per map value. An unshared payload spends at least two bytes per
// entry, on its slot and its type, so only sharing can exceed the budget.
// It also visits every key, whether stored as a value or in a key vector
// (including each map's), and checks that it ends inside the buffer. Each
// use of a key costs one unit for its slot, and the first use of each key
// start also costs one unit per byte the library will scan from it, since
// the tracked verifier scans each start once. Keys may cost two units per
// encoded byte in total, plus a fixed allowance. An unshared key costs two
// units and spends at least two bytes on its slot and string, and a shared one
// costs one unit per further use of its slot. The tracked verifier then checks
// everything else once. Every path it can recurse along is at most 64 levels
// deep, so its leaking nesting counter can be disabled without unbounding its
// recursion. Its work is bounded by the units FlexShape charged.
class FlexShape {
 public:
  explicit FlexShape(std::span<const uint8_t> bytes)
      : bytes_(bytes),
        remaining_(bytes.size()),
        keyWork_(2 * bytes.size() + keySlack) {}

  [[nodiscard]] bool valid() {
    if (bytes_.size() < 3) return false;
    const auto width = bytes_.back();
    // The library asserts that buffers are smaller than this.
    if (bytes_.size() >= static_cast<size_t>(FLATBUFFERS_MAX_BUFFER_SIZE))
      return false;
    if (!validWidth(width) || width > bytes_.size() - 2) return false;
    return walk(bytes_.size() - 2 - width, width, bytes_[bytes_.size() - 2], 1);
  }

 private:
  static constexpr size_t maxDepth = 64;
  // Unshared empty keys written in a row share one run of zero bytes, and
  // the library scans the rest of the run for each, so their work grows
  // with the square of their number. This allowance accepts small
  // payloads that do so at a fixed cost.
  static constexpr size_t keySlack = 65536;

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
    if (type == flexbuffers::FBT_KEY) {
      // A key stored as a value, checked as a key vector's elements are.
      uint64_t offset = 0;
      if (!read(slot, parentWidth, offset) || offset > slot || !keyWork_)
        return false;
      --keyWork_;
      return key(slot - static_cast<size_t>(offset));
    }
    if (!vectorLike(type)) return true;
    if (level > maxDepth) return false;
    const bool keys = type == flexbuffers::FBT_VECTOR_KEY
                      || type == flexbuffers::FBT_VECTOR_STRING_DEPRECATED;
    if (type != flexbuffers::FBT_VECTOR && type != flexbuffers::FBT_MAP
        && !keys)
      return true;
    const auto width = static_cast<uint8_t>(1u << (packed & 3));
    uint64_t offset = 0;
    uint64_t size = 0;
    if (!read(slot, parentWidth, offset) || offset > slot) return false;
    const auto start = slot - static_cast<size_t>(offset);
    if (start < width || !read(start - width, width, size)) return false;
    if (keys) return keyVector(start, width, size);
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
  bool keysMatch(size_t start, uint8_t width, size_t count) {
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
           && keys == count && keyVector(vector, keyWidth, keys);
  }

  // Charges a key vector starting at `start`, whose length and offsets
  // are `width` bytes wide, and each of its keys.
  bool keyVector(size_t start, uint8_t width, uint64_t size) {
    if (size > (bytes_.size() - start) / width || size > keyWork_) return false;
    const auto count = static_cast<size_t>(size);
    keyWork_ -= count;
    for (size_t i = 0; i < count; ++i) {
      const auto slot = start + i * width;
      uint64_t offset = 0;
      if (!read(slot, width, offset) || offset > slot
          || !key(slot - static_cast<size_t>(offset)))
        return false;
    }
    return true;
  }

  // Requires a zero byte at or after `pos` and charges the library's scan
  // from `pos` to the first nonzero byte. flips_[i] is the first index
  // after i whose byte is zero exactly when byte i is not, or the size.
  bool key(size_t pos) {
    const auto size = bytes_.size();
    // The tracked verifier scans each key start once, however many
    // references it has, so later uses cost only their slot.
    if (scanned_.empty()) scanned_.resize(size);
    if (scanned_[pos]) return true;
    scanned_[pos] = true;
    if (flips_.empty()) {
      flips_.resize(size);
      flips_[size - 1] = static_cast<uint32_t>(size);
      for (size_t i = size - 1; i-- > 0;)
        flips_[i] = (bytes_[i] == 0) == (bytes_[i + 1] == 0)
                        ? flips_[i + 1]
                        : static_cast<uint32_t>(i + 1);
    }
    const auto flip = static_cast<size_t>(flips_[pos]);
    if (bytes_[pos] != 0) {
      if (flip == size || !keyWork_) return false;
      --keyWork_;
      return true;
    }
    const auto cost = flip - pos + 1;
    if (cost > keyWork_) return false;
    keyWork_ -= cost;
    return true;
  }

  std::span<const uint8_t> bytes_;
  size_t remaining_;
  size_t keyWork_;
  std::vector<uint32_t> flips_;
  std::vector<bool> scanned_;
};

// Verifies a FlexBuffer in time and extra space linear in its size, with
// the library's nesting limit, one key per map value and terminated keys. The
// caller checks alignment as for flexbuffers::VerifyBuffer. `seen` receives the
// tracker's marks, one byte per encoded byte.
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
