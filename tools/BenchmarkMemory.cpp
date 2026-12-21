#include "BenchmarkMemory.hpp"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <new>

// Linked only into allocation benchmarks. Track ordinary C++ heap allocations
// without instrumenting the library or allocating from inside the probe.
namespace {
struct Block {
  void* address;
  size_t size;
  benchmark::Counters* counters;
};
struct Sample {
  benchmark::Memory memory;
  Block blocks[4096];
  size_t count = 0;

  void add(void* address, size_t size, bool output) {
    if (count == std::size(blocks)) std::abort();
    auto& c = output ? memory.destination : memory.temporary;
    blocks[count++] = {address, size, &c};
    ++c.allocations;
    c.bytes += size;
    c.live += size;
    c.peak = std::max(c.peak, c.live);
    memory.peak =
        std::max(memory.peak, memory.temporary.live + memory.destination.live);
  }
  void remove(void* address) {
    for (size_t i = count; i > 0; --i) {
      auto& block = blocks[i - 1];
      if (block.address != address) continue;
      block.counters->live -= block.size;
      block = blocks[--count];
      return;
    }
  }
};
thread_local Sample* active = nullptr;

void* allocateBlock(size_t size, bool output = false) {
  void* data = std::malloc(size ? size : 1);
  if (!data) throw std::bad_alloc();
  if (active) active->add(data, size, output);
  return data;
}
void releaseBlock(void* data) noexcept {
  if (active) active->remove(data);
  std::free(data);
}
}  // namespace

void* operator new(size_t size) { return allocateBlock(size); }
void* operator new[](size_t size) { return allocateBlock(size); }
void operator delete(void* p) noexcept { releaseBlock(p); }
void operator delete[](void* p) noexcept { releaseBlock(p); }
void operator delete(void* p, size_t) noexcept { releaseBlock(p); }
void operator delete[](void* p, size_t) noexcept { releaseBlock(p); }

namespace benchmark {
void beginSample() {
  static thread_local Sample sample;
  if (active) std::abort();
  sample.memory = {};
  sample.count = 0;
  active = &sample;
}

Memory endSample() {
  auto* sample = active;
  active = nullptr;
  if (sample->count) std::abort();
  return sample->memory;
}

uint8_t* Destination::allocate(size_t size) {
  return static_cast<uint8_t*>(allocateBlock(size, true));
}
void Destination::deallocate(uint8_t* data, size_t) { releaseBlock(data); }
}  // namespace benchmark
