#pragma once
#include <cstdint>

#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/reflection.h"

namespace fbrequest::detail {
// Internal to the library; not part of the installed public headers.

// The most bytes one element of a vector of strings, tables or unions takes
// when a put grows the vector to reach an index: its 4-byte offset, and the
// empty string or table that pads it, which is at most 8 bytes (an empty
// string's length, terminator and alignment), with room for a union vector's
// 1-byte discriminant.
inline constexpr uint64_t kMostBytesPerPaddedOffsetElement = 16;

// The most bytes a put may grow one vector to, counting what the builder it
// is built into already holds. Half of what a flatbuffer can address, so that
// the rest of the table the vector is built into still fits beside it.
inline constexpr uint64_t kLargestGrownVectorBytes =
    FLATBUFFERS_MAX_BUFFER_SIZE / 2;

// Whether a put can build a vector of `count` elements of the struct
// `structDef`, which are inline at its size, in `budget` bytes. A
// whole-vector payload is no bound on its own: each of its elements may be an
// offset to one shared map.
inline bool structVectorCanHold(const reflection::Object* structDef,
                                uint64_t count,
                                uint64_t budget = kLargestGrownVectorBytes) {
  return count * static_cast<uint64_t>(structDef->bytesize()) <= budget;
}

// Whether a put can grow a vector of the struct `structDef` to hold an
// element at `index` (see structVectorCanHold).
inline bool structVectorCanGrowTo(const reflection::Object* structDef,
                                  uint64_t index,
                                  uint64_t budget = kLargestGrownVectorBytes) {
  return structVectorCanHold(structDef, index + 1, budget);
}

// The most bytes a vector of `elementType`, which is not a struct, takes once
// a put has grown it to hold an element at `index`.
inline uint64_t grownVectorBytes(reflection::BaseType elementType,
                                 uint64_t index) {
  const auto bytesPerElement =
      flatbuffers::IsScalar(elementType)
          ? uint64_t{flatbuffers::GetTypeSize(elementType)}
          : kMostBytesPerPaddedOffsetElement;
  return (index + 1) * bytesPerElement;
}

// Whether a put can grow a vector of `elementType`, which is not a struct, to
// hold an element at `index` in `budget` bytes. With more than
// kLargestGrownVectorBytes the builder could overrun the most a flatbuffer
// can hold.
inline bool vectorCanGrowTo(reflection::BaseType elementType, uint64_t index,
                            uint64_t budget = kLargestGrownVectorBytes) {
  return grownVectorBytes(elementType, index) <= budget;
}

// All nested and sibling puts in one checked edit share this counter.
struct VectorUsage {
  uint64_t remaining;
  bool exceeded = false;
  bool pastEnd = false;

  bool consume(uint64_t count, uint64_t stride) {
    if (count && stride > remaining / count) {
      exceeded = true;
      return false;
    }
    remaining -= count * stride;
    return true;
  }
};

struct VectorLimit {
  uint64_t bytes = FLATBUFFERS_MAX_BUFFER_SIZE;
  VectorUsage* usage = nullptr;

  // Cap the resulting vector, but only charge newly added elements to the
  // aggregate limit when extending an existing vector. A replacement
  // supplies all of its elements anew. Divide before multiplying.
  bool charge(uint64_t count, uint64_t stride, uint64_t previous = 0,
              uint64_t paddingExtra = 0) const {
    if (!usage || count <= previous) return true;
    const auto added = count - previous;
    if (stride > bytes / count) {
      usage->exceeded = true;
      return false;
    }
    // Only skipped indices need padding. The last element is supplied.
    return usage->consume(added, stride)
           && usage->consume(added - 1, paddingExtra);
  }
};

// The internal growth guard also accounts for intermediate patch buffers.
struct GrowthBudget {
  uint64_t remaining;
  VectorLimit perVector;

  GrowthBudget after(uint64_t used) const {
    return {used < remaining ? remaining - used : 0, perVector};
  }
};

}  // namespace fbrequest::detail
