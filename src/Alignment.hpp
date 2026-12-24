#pragma once
#include <cstdint>
#include <functional>
#include <vector>

namespace fbrequest::detail {
// Consecutive old elements paired with consecutive new ones.
struct Run {
  uint32_t before;
  uint32_t after;
  uint32_t size;
  bool operator==(const Run&) const = default;
};

// Runs in increasing order. An old element outside them is deleted and a new
// one is inserted.
using Alignment = std::vector<Run>;

// Append a run, joining it to the last one if they touch.
void addRun(Alignment& runs, Run run);

// Pair elements by content. `equal` compares an old index with a new one.
// Between runs of equal elements, pairs the rest by position so they can be
// edited in place.
//
// Finds a shortest edit script of up to `maxShifts` insertions and deletions
// in O((before + after) * maxShifts) time and O(maxShifts^2) space. Sequences
// that need more are paired by position throughout.
Alignment alignSequences(uint32_t before, uint32_t after, uint32_t maxShifts,
                         const std::function<bool(uint32_t, uint32_t)>& equal);
}  // namespace fbrequest::detail
