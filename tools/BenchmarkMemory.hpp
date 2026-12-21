#pragma once
#include <cstddef>
#include <cstdint>

#include "flatbuffers/allocator.h"

namespace benchmark {
struct Counters {
  size_t allocations = 0;
  size_t bytes = 0;
  size_t live = 0;
  size_t peak = 0;
};
struct Memory {
  Counters temporary;
  Counters destination;
  size_t peak = 0;
};

// Single-threaded samples. Start and finish outside the timed loop.
void beginSample();
Memory endSample();

class Destination final : public flatbuffers::Allocator {
 public:
  uint8_t* allocate(size_t size) override;
  void deallocate(uint8_t* data, size_t size) override;
};
}  // namespace benchmark
