#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

// Sparse paths use original element indices. Each shift is expressed in
// the indices visible immediately before that operation.
struct IndexChanges {
  struct Shift {
    uint32_t index;
    bool inserted;
  };
  std::vector<Shift> shifts;
  std::map<uint32_t, IndexChanges> children;

  const IndexChanges* child(uint32_t key) const {
    auto it = children.find(key);
    return it == children.end() ? nullptr : &it->second;
  }
  std::optional<uint32_t> original(uint32_t index) const {
    for (auto it = shifts.rbegin(); it != shifts.rend(); ++it) {
      if (index < it->index) continue;
      if (!it->inserted)
        ++index;
      else if (index == it->index)
        return std::nullopt;
      else
        --index;
    }
    return index;
  }

  static constexpr uint32_t kInserted = UINT32_MAX;
  // Map every current index of a vector with `length` elements to its
  // original index, or kInserted, as original() would. Replaying shifts
  // forward over blocks costs O(length + shifts * sqrt(length)) instead of
  // O(length * shifts) for one original() call per element. Returns an
  // empty vector if the shifts do not describe a vector of that length.
  std::vector<uint32_t> currentOriginals(uint32_t length) const;
};
