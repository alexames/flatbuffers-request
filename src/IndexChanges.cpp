#include "IndexChanges.hpp"

#include <algorithm>
#include <cstddef>

std::vector<uint32_t> IndexChanges::currentOriginals(uint32_t length) const {
  // Recover the length before the first shift. Its elements are numbered
  // as original() numbers them, even after an earlier replacement.
  uint64_t inserted = 0;
  for (const auto& shift : shifts) inserted += shift.inserted;
  const uint64_t removed = shifts.size() - inserted;
  if (uint64_t{length} + removed < inserted) return {};
  const uint64_t initial = uint64_t{length} + removed - inserted;
  if (initial > kInserted) return {};

  constexpr size_t kBlock = 512;
  std::vector<std::vector<uint32_t>> blocks;
  for (uint64_t first = 0; first < initial; first += kBlock) {
    auto& block = blocks.emplace_back();
    const auto last = std::min<uint64_t>(initial, first + kBlock);
    block.reserve(kBlock);
    for (auto i = first; i < last; ++i)
      block.push_back(static_cast<uint32_t>(i));
  }
  if (blocks.empty()) blocks.emplace_back();
  for (const auto& shift : shifts) {
    size_t at = shift.index;
    size_t k = 0;
    // An insert may append at the end of the last block.
    while (k + 1 < blocks.size() && at >= blocks[k].size()) {
      at -= blocks[k].size();
      ++k;
    }
    auto& block = blocks[k];
    if (shift.inserted) {
      if (at > block.size()) return {};
      block.insert(block.begin() + static_cast<std::ptrdiff_t>(at), kInserted);
      if (block.size() >= 2 * kBlock) {
        std::vector<uint32_t> tail(block.begin() + kBlock, block.end());
        block.resize(kBlock);
        blocks.insert(blocks.begin() + static_cast<std::ptrdiff_t>(k) + 1,
                      std::move(tail));
      }
    } else {
      if (at >= block.size()) return {};
      block.erase(block.begin() + static_cast<std::ptrdiff_t>(at));
      if (block.empty() && blocks.size() > 1)
        blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(k));
    }
  }
  std::vector<uint32_t> result;
  result.reserve(length);
  for (const auto& block : blocks)
    result.insert(result.end(), block.begin(), block.end());
  if (result.size() != length) return {};
  return result;
}
