#include "Alignment.hpp"

#include <algorithm>
#include <utility>

namespace fbrequest::detail {
namespace {
// Equal runs from Myers' greedy algorithm, last run first. Empty if the
// sequences need more than `maxShifts` insertions and deletions.
Alignment equalRuns(int64_t n, int64_t m, int64_t maxShifts,
                    const std::function<bool(uint32_t, uint32_t)>& equal) {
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
             && equal(static_cast<uint32_t>(x), static_cast<uint32_t>(x - k)))
        ++x;
      row[static_cast<size_t>((k + d) / 2)] = x;
      if (x < n || x - k < m) continue;
      reach.push_back(std::move(row));
      Alignment runs;
      for (auto step = d; step >= 0; --step) {
        const auto [start, from] = enter(step, k);
        if (const auto size = at(step, k) - start; size > 0)
          runs.push_back({static_cast<uint32_t>(start),
                          static_cast<uint32_t>(start - k),
                          static_cast<uint32_t>(size)});
        k = from;
      }
      return runs;
    }
    reach.push_back(std::move(row));
  }
  return {};
}
}  // namespace

void addRun(Alignment& runs, Run run) {
  if (!run.size) return;
  if (!runs.empty()) {
    auto& last = runs.back();
    if (last.before + last.size == run.before
        && last.after + last.size == run.after) {
      last.size += run.size;
      return;
    }
  }
  runs.push_back(run);
}

Alignment alignSequences(uint32_t before, uint32_t after, uint32_t maxShifts,
                         const std::function<bool(uint32_t, uint32_t)>& equal) {
  auto same = equalRuns(before, after, maxShifts, equal);
  std::ranges::reverse(same);
  same.push_back({before, after, 0});
  Alignment result;
  uint32_t i = 0;
  uint32_t j = 0;
  for (const auto& run : same) {
    addRun(result, {i, j, std::min(run.before - i, run.after - j)});
    addRun(result, run);
    i = run.before + run.size;
    j = run.after + run.size;
  }
  return result;
}
}  // namespace fbrequest::detail
