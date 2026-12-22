#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace fbrequest::detail {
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
  // original index, or kInserted, as original() would. Returns an empty
  // vector if the shifts do not describe a vector of that length.
  //
  // With T = length + removals (every element that ever existed) and S
  // shifts, replaying the shifts forward over blocks of about sqrt(T)
  // elements costs O(T + S * sqrt(T)) time, against O(length * S) for one
  // original() call per element. Its temporary space is O(T) 32-bit
  // indices: the blocks, whose capacity can reach twice their contents,
  // and the flattened result. Callers should prefer original() when there
  // are only a few shifts.
  std::vector<uint32_t> currentOriginals(uint32_t length) const;
};

}  // namespace fbrequest::detail
