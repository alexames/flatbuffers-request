#include <algorithm>
#include <cstdint>
#include <random>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "src/Alignment.hpp"

namespace fbrequest::detail {
namespace {
using Values = std::vector<uint64_t>;

using Pairs = std::vector<std::pair<uint32_t, uint32_t>>;

Pairs align(const Values& a, const Values& b, uint32_t maxShifts) {
  const auto runs = alignSequences(
      static_cast<uint32_t>(a.size()), static_cast<uint32_t>(b.size()),
      maxShifts, [&](uint32_t i, uint32_t j) { return a.at(i) == b.at(j); });
  Pairs pairs;
  for (const auto& run : runs)
    for (uint32_t i = 0; i < run.size; ++i)
      pairs.emplace_back(run.before + i, run.after + i);
  return pairs;
}

size_t equalCount(const Values& a, const Values& b, const Pairs& pairs) {
  return static_cast<size_t>(std::ranges::count_if(
      pairs,
      [&](const auto& pair) { return a[pair.first] == b[pair.second]; }));
}

size_t longestCommon(const Values& a, const Values& b) {
  std::vector<size_t> row(b.size() + 1);
  for (const auto x : a) {
    size_t diagonal = 0;
    for (size_t j = 0; j < b.size(); ++j) {
      const auto above = row[j + 1];
      row[j + 1] = x == b[j] ? diagonal + 1 : std::max(above, row[j]);
      diagonal = above;
    }
  }
  return row.back();
}

TEST(AlignmentTest, PairsAroundInsertionsAndDeletions) {
  EXPECT_EQ(align(Values{1, 2, 3}, Values{1, 9, 2, 3}, 8),
            (Pairs{{0, 0}, {1, 2}, {2, 3}}));
  EXPECT_EQ(align(Values{1, 2, 3}, Values{1, 3}, 8), (Pairs{{0, 0}, {2, 1}}));
  // A replaced element pairs with its replacement.
  EXPECT_EQ(align(Values{1, 2, 3}, Values{1, 9, 3}, 8),
            (Pairs{{0, 0}, {1, 1}, {2, 2}}));
  EXPECT_EQ(align({}, Values{1}, 8), Pairs{});
  EXPECT_EQ(align(Values{1}, {}, 8), Pairs{});
  EXPECT_EQ(align({}, {}, 8), Pairs{});
}

TEST(AlignmentTest, PairsByPositionPastTheShiftLimit) {
  EXPECT_EQ(align(Values{1, 2, 3, 4}, Values{4, 1, 2, 3}, 1),
            (Pairs{{0, 0}, {1, 1}, {2, 2}, {3, 3}}));
  EXPECT_EQ(align(Values{1, 2, 3, 4}, Values{4, 1, 2, 3}, 2),
            (Pairs{{0, 1}, {1, 2}, {2, 3}}));
}

TEST(AlignmentTest, JoinsRunsThatTouch) {
  // A long vector takes no memory for each element.
  EXPECT_EQ(alignSequences(1U << 20, 1U << 20, 4,
                           [](uint32_t i, uint32_t j) {
                             return i == j && i != 0 && i != 500;
                           }),
            (Alignment{{0, 0, 1U << 20}}));
}

TEST(AlignmentTest, KeepsTheLongestCommonSubsequence) {
  std::mt19937 random(1);
  for (int round = 0; round < 2000; ++round) {
    Values a(random() % 12);
    Values b(random() % 12);
    for (auto* values : {&a, &b})
      for (auto& value : *values) value = random() % 4;
    const auto pairs = align(a, b, 64);
    // Pairs by position can add equal ones, but never lose any.
    EXPECT_EQ(equalCount(a, b, pairs), longestCommon(a, b));
    for (size_t i = 0; i < pairs.size(); ++i) {
      ASSERT_LT(pairs[i].first, a.size());
      ASSERT_LT(pairs[i].second, b.size());
      if (i) {
        EXPECT_LT(pairs[i - 1].first, pairs[i].first);
        EXPECT_LT(pairs[i - 1].second, pairs[i].second);
      }
    }
  }
}
}  // namespace
}  // namespace fbrequest::detail
