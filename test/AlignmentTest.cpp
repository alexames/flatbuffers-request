#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

#include "gtest/gtest.h"
#include "src/Alignment.hpp"

namespace fbrequest::detail {
namespace {
using Values = std::vector<uint64_t>;

size_t equalCount(const Values& a, const Values& b, const Alignment& pairs) {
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
  EXPECT_EQ(alignSequences(Values{1, 2, 3}, Values{1, 9, 2, 3}, 8),
            (Alignment{{0, 0}, {1, 2}, {2, 3}}));
  EXPECT_EQ(alignSequences(Values{1, 2, 3}, Values{1, 3}, 8),
            (Alignment{{0, 0}, {2, 1}}));
  // A replaced element pairs with its replacement.
  EXPECT_EQ(alignSequences(Values{1, 2, 3}, Values{1, 9, 3}, 8),
            (Alignment{{0, 0}, {1, 1}, {2, 2}}));
  EXPECT_EQ(alignSequences({}, Values{1}, 8), Alignment{});
  EXPECT_EQ(alignSequences(Values{1}, {}, 8), Alignment{});
  EXPECT_EQ(alignSequences({}, {}, 8), Alignment{});
}

TEST(AlignmentTest, PairsByPositionPastTheShiftLimit) {
  EXPECT_EQ(alignSequences(Values{1, 2, 3, 4}, Values{4, 1, 2, 3}, 1),
            (Alignment{{0, 0}, {1, 1}, {2, 2}, {3, 3}}));
  EXPECT_EQ(alignSequences(Values{1, 2, 3, 4}, Values{4, 1, 2, 3}, 2),
            (Alignment{{0, 1}, {1, 2}, {2, 3}}));
}

TEST(AlignmentTest, KeepsTheLongestCommonSubsequence) {
  std::mt19937 random(1);
  for (int round = 0; round < 2000; ++round) {
    Values a(random() % 12);
    Values b(random() % 12);
    for (auto* values : {&a, &b})
      for (auto& value : *values) value = random() % 4;
    const auto pairs = alignSequences(a, b, 64);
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
