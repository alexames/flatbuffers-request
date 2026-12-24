#pragma once
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace fbrequest::detail {
// Pairs of old and new indices, increasing in both. An unpaired old element
// is deleted and an unpaired new one is inserted.
using Alignment = std::vector<std::pair<uint32_t, uint32_t>>;

// Pair elements by content, given one digest for each. Between runs of equal
// elements, pairs the rest by position so they can be edited in place.
//
// Finds a shortest edit script of up to `maxShifts` insertions and deletions
// in O((N + M) * maxShifts) time and O(maxShifts^2) space. Sequences that
// need more are paired by position throughout.
Alignment alignSequences(std::span<const uint64_t> before,
                         std::span<const uint64_t> after, uint32_t maxShifts);
}  // namespace fbrequest::detail
