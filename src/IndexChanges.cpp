#include "IndexChanges.hpp"

#include <algorithm>
#include <cstddef>

namespace fbrequest::detail {
std::vector<uint32_t> IndexChanges::currentOriginals(uint32_t length) const {
  // Recover the length before the first shift. Its elements are numbered
  // as original() numbers them, even after an earlier replacement.
  uint64_t inserted = 0;
  for (const auto& shift : shifts) inserted += shift.inserted;
  const uint64_t removed = shifts.size() - inserted;
  if (uint64_t{length} + removed < inserted) return {};
  const uint64_t initial = uint64_t{length} + removed - inserted;
  if (initial > kInserted) return {};

  // Blocks of about sqrt(T) elements keep both the block scan and the
  // shift within a block O(sqrt(T)). A block splits once it doubles, which
  // takes at least blockSize inserts, so there are at most T / blockSize + 1.
  const uint64_t total = initial + inserted;
  size_t blockSize = 16;
  while (uint64_t{blockSize} * blockSize < total) blockSize *= 2;
  std::vector<std::vector<uint32_t>> blocks;
  for (uint64_t first = 0; first < initial; first += blockSize) {
    auto& block = blocks.emplace_back();
    const auto last = std::min<uint64_t>(initial, first + blockSize);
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
      if (block.size() >= 2 * blockSize) {
        std::vector<uint32_t> tail(block.begin() + blockSize, block.end());
        block.resize(blockSize);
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

}  // namespace fbrequest::detail
