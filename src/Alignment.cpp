#include "Alignment.hpp"

#include <algorithm>

namespace fbrequest::detail {
namespace {
// Equal runs from Myers' greedy algorithm, last pair first. Empty if the
// sequences need more than `maxShifts` insertions and deletions.
Alignment equalPairs(std::span<const uint64_t> a, std::span<const uint64_t> b,
                     int64_t maxShifts) {
  const auto n = static_cast<int64_t>(a.size());
  const auto m = static_cast<int64_t>(b.size());
  // reach[d][(k + d) / 2] is the furthest old index on diagonal k = x - y
  // after d shifts.
  std::vector<std::vector<int64_t>> reach;
  const auto at = [&](int64_t d, int64_t k) {
    return reach[static_cast<size_t>(d)][static_cast<size_t>((k + d) / 2)];
  };
  // Where a path to diagonal k starts, and the diagonal it came from.
  const auto enter = [&](int64_t d, int64_t k) {
    if (d == 0) return std::pair<int64_t, int64_t>{0, 0};
    const auto inserts =
        k == -d || (k != d && at(d - 1, k - 1) < at(d - 1, k + 1));
    return inserts ? std::pair{at(d - 1, k + 1), k + 1}
                   : std::pair{at(d - 1, k - 1) + 1, k - 1};
  };
  for (int64_t d = 0; d <= std::min(maxShifts, n + m); ++d) {
    std::vector<int64_t> row(static_cast<size_t>(d) + 1);
    for (int64_t k = -d; k <= d; k += 2) {
      auto x = enter(d, k).first;
      while (x >= 0 && x < n && x - k >= 0 && x - k < m
             && a[static_cast<size_t>(x)] == b[static_cast<size_t>(x - k)])
        ++x;
      row[static_cast<size_t>((k + d) / 2)] = x;
      if (x < n || x - k < m) continue;
      reach.push_back(std::move(row));
      Alignment pairs;
      for (auto step = d; step >= 0; --step) {
        const auto [start, from] = enter(step, k);
        for (x = at(step, k); x > start; --x)
          pairs.emplace_back(static_cast<uint32_t>(x - 1),
                             static_cast<uint32_t>(x - 1 - k));
        k = from;
      }
      return pairs;
    }
    reach.push_back(std::move(row));
  }
  return {};
}
}  // namespace

Alignment alignSequences(std::span<const uint64_t> before,
                         std::span<const uint64_t> after, uint32_t maxShifts) {
  auto equal = equalPairs(before, after, maxShifts);
  std::ranges::reverse(equal);
  equal.emplace_back(static_cast<uint32_t>(before.size()),
                     static_cast<uint32_t>(after.size()));
  Alignment result;
  uint32_t i = 0;
  uint32_t j = 0;
  for (const auto& [oldEnd, newEnd] : equal) {
    while (i < oldEnd && j < newEnd) result.emplace_back(i++, j++);
    i = oldEnd;
    j = newEnd;
    if (i < before.size() && j < after.size()) result.emplace_back(i++, j++);
  }
  return result;
}
}  // namespace fbrequest::detail
