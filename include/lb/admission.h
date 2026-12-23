#pragma once

#include "common/stats.h"

namespace l4lb {

// Only configured hard limits use shared RMWs, once at admission and release.
// Stable IDs survive snapshot replacement and deletion until process shutdown.
struct alignas(RTE_CACHE_LINE_SIZE) ConnectionGate {
  std::atomic<uint32_t> used{0};

  bool acquire(uint32_t limit) {
    auto n = used.load(std::memory_order_relaxed);
    while (n < limit) {
      if (used.compare_exchange_weak(n, n + 1, std::memory_order_relaxed))
        return true;
    }
    return false;
  }
  void release() { used.fetch_sub(1, std::memory_order_relaxed); }
};

struct Admission {
  std::array<ConnectionGate, kMaxServices> service{};
  std::array<ConnectionGate, kMaxRsCounters> backend{};
};
} // namespace l4lb
