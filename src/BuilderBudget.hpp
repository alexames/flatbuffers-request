#pragma once
#include <algorithm>
#include <limits>
#include <memory>
#include <type_traits>
#include <vector>

#include "fbrequest/Limits.hpp"
#include "flatbuffers/allocator.h"

namespace fbrequest::detail {
// Refusals unwind through FlatBuffers' builder to the checked entry points.
#if !defined(__cpp_exceptions) && !defined(_CPPUNWIND)
#error "flatbuffers-request requires C++ exceptions for builder budgets"
#endif

// One per checked call. FlatBuffers grows downwards by allocating the new
// block before releasing the old one. Detached patch buffers retain their
// capacity until the last use, even when the next builder is already live.
class BuilderBudget final : public flatbuffers::Allocator {
 public:
  // Also thrown by endTable, which names its own limit in `message`.
  struct Exceeded {
    std::vector<size_t> operations;
    const char* message = nullptr;
  };

  explicit BuilderBudget(const fbrequest::Limits& limits)
      : remaining_(limits.maxBuilderBytes.value_or(automatic(limits))),
        enabled_(limits.maxBuilderBytes.has_value()
                 || limits.maxOutputBytes
                        < fbrequest::Limits{}.maxOutputBytes) {}

  BuilderBudget* active() { return enabled_ ? this : nullptr; }

  uint8_t* allocate(size_t size) override {
    if (size > FLATBUFFERS_MAX_BUFFER_SIZE) {
      failed_ = true;
      throw Exceeded{};
    }
    charge(size);
    return new uint8_t[size];
  }

  void deallocate(uint8_t* p, size_t size) override {
    // vector_downward updates its capacity before requesting a resize.
    // On refusal it destroys the old block with the requested size.
    delete[] p;
    refund(size);
  }

 private:
  template <class, class>
  friend struct OffsetAllocator;

  void refund(size_t size) noexcept {
    if (!failed_) remaining_ += size;
  }

  static size_t automatic(const fbrequest::Limits& limits) {
    constexpr auto largest = std::numeric_limits<size_t>::max();
    return limits.maxOutputBytes > largest / 8
               ? largest
               : std::max<size_t>(4096, 8 * limits.maxOutputBytes);
  }

  void charge(size_t bytes) {
    if (bytes > remaining_) {
      failed_ = true;
      throw Exceeded{};
    }
    remaining_ -= bytes;
  }

  size_t remaining_;
  bool enabled_;
  bool failed_ = false;
};

struct BuildOptions {
  bool pool;
  bool optimizePatches = true;
  BuilderBudget* budget = nullptr;
  // Bytes every table must leave free below the inline size limit.
  size_t tableSlack = 0;
};

// Only element storage counts. In particular, MSVC debug vectors allocate
// iterator proxies through a rebound allocator in noexcept constructors.
template <class T, class Element = T>
struct OffsetAllocator {
  using value_type = T;
  BuilderBudget* budget;

  OffsetAllocator(BuilderBudget* b = nullptr) noexcept : budget(b) {}
  template <class U>
  OffsetAllocator(const OffsetAllocator<U, Element>& other) noexcept
      : budget(other.budget) {}

  T* allocate(size_t count) {
    if constexpr (std::is_same_v<T, Element>) {
      if (budget) budget->charge(count * sizeof(T));
    }
    return std::allocator<T>{}.allocate(count);
  }

  void deallocate(T* p, size_t count) noexcept {
    std::allocator<T>{}.deallocate(p, count);
    if constexpr (std::is_same_v<T, Element>) {
      if (budget) budget->refund(count * sizeof(T));
    }
  }

  bool operator==(const OffsetAllocator&) const = default;
};

template <class T>
using OffsetVector = std::vector<T, OffsetAllocator<T>>;

}  // namespace fbrequest::detail
