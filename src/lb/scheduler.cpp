#include "lb/scheduler.h"

#include <algorithm>
#include <numeric>

#include <rte_hash_crc.h>
#include <rte_jhash.h>

namespace l4lb {

namespace {
using T = SchedulerType;

// Per-worker xorshift32, used only for sampling and tie breaking.
uint32_t draw(uint32_t &state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

uint32_t flow_hash(const FiveTuple &tuple, HashKey key) {
  uint32_t w[3];
  tuple.words(w);
  switch (key) {
  case HashKey::SRC_IP:
    return rte_jhash_1word(w[0], 0x9e3779b9);
  case HashKey::SRC_IP_PORT:
    return rte_jhash_2words(w[0], tuple.src_port, 0x9e3779b9);
  case HashKey::SRC_DST_IP:
    return rte_jhash_2words(w[0], w[1], 0x9e3779b9);
  default:
    return rte_jhash_3words(w[0], w[1], w[2], 0x9e3779b9);
  }
}
} // namespace

void Scheduler::build(T type, const std::vector<SchedBackend> &backends,
                      HashKey key) {
  type_ = type;
  key_ = key;
  nodes_ = backends;
  table_.clear();
  eligible_.clear();
  prefix_.clear();
  limited_ = false;
  uint64_t total = 0;
  for (size_t i = 0; i < nodes_.size(); ++i) {
    const auto &b = nodes_[i];
    if (!b.weight)
      continue;
    limited_ |= b.limit != 0;
    eligible_.push_back(static_cast<uint16_t>(i));
    total += b.weight;
    prefix_.push_back(total);
  }
  if (empty())
    return;
  if (type == T::MAGLEV)
    build_maglev(nodes_);
  else if (type == T::WRR)
    build_wrr(nodes_);
  for (size_t i = 0; i < cursor_.size(); ++i) {
    uint32_t seed = uint32_t((i + 1) * 0x9e3779b9u) ^ nodes_[eligible_[0]].id;
    cursor_[i] = {uint32_t(i * 7919u), seed ? seed : 1u};
  }
}

int Scheduler::pick(const FiveTuple &tuple, unsigned worker,
                    const RsCounters *load) const {
  const size_t n = eligible_.size();
  if (!n)
    return -1;
  if (n == 1 || type_ == T::FAILOVER)
    return eligible_.front();
  auto &cur = cursor_[worker % cursor_.size()];
  if (type_ == T::MAGLEV)
    return table_[flow_hash(tuple, key_) % table_.size()];
  if (type_ == T::WRR)
    return table_[cur.v++ % table_.size()];

  auto active = [&](uint16_t idx) -> uint64_t {
    if (!load)
      return 0;
    const auto &c = load[nodes_[idx].id];
    return uint64_t(c.active.load(std::memory_order_relaxed)) +
           c.remote.load(std::memory_order_relaxed);
  };
  auto better = [&](uint16_t a, uint16_t b) {
    uint64_t x = active(a), y = active(b);
    if (type_ == T::LC || type_ == T::P2C)
      return x < y;
    if (type_ == T::NQ && (!x || !y))
      return x < y;
    if (type_ == T::SED || type_ == T::NQ) {
      ++x;
      ++y;
    }
    return x * nodes_[b].weight < y * nodes_[a].weight;
  };
  if (type_ == T::LC || type_ == T::WLC || type_ == T::SED || type_ == T::NQ) {
    // Exact minimum for the current sampled loads. At most 256 candidates.
    size_t pos = cur.v++ % n;
    uint16_t best = eligible_[pos];
    for (size_t j = 1; j < n; ++j) {
      if (++pos == n)
        pos = 0;
      if (better(eligible_[pos], best))
        best = eligible_[pos];
    }
    return best;
  }

  // Sample without replacement. Remove the first candidate's interval
  // from the second draw, even for extremely skewed weight ratios.
  auto sample = [&](uint64_t range) {
    return (uint64_t(draw(cur.rng)) * range) >> 32;
  };
  size_t a, b;
  if (type_ == T::WEIGHTED_RANDOM || type_ == T::WEIGHTED_P2C) {
    auto locate = [&](uint64_t r) {
      return std::upper_bound(prefix_.begin(), prefix_.end(), r) - prefix_.begin();
    };
    a = locate(sample(prefix_.back()));
    if (type_ == T::WEIGHTED_RANDOM)
      return eligible_[a];
    const auto width = nodes_[eligible_[a]].weight;
    auto r = sample(prefix_.back() - width);
    b = locate(r < prefix_[a] - width ? r : r + width);
  } else {
    a = sample(n);
    if (type_ == T::RANDOM)
      return eligible_[a];
    b = sample(n - 1);
    if (b >= a)
      ++b;
  }
  return better(eligible_[b], eligible_[a]) ? eligible_[b] : eligible_[a];
}

int Scheduler::admit(const FiveTuple &tuple, unsigned worker,
                     const RsCounters *load, Admission &limits) const {
  const int first = pick(tuple, worker, load);
  if (first < 0 || !limited_)
    return first;
  auto reserve = [&](int i) {
    const auto &b = nodes_[i];
    return !b.limit || limits.backend[b.id].acquire(b.limit);
  };
  if (reserve(first))
    return first;
  // Saturation is exceptional. Try each remaining candidate at most once,
  // preserving configured failover order and deterministic Maglev spillover.
  const auto n = eligible_.size();
  size_t pos = type_ == T::FAILOVER ? 0 : flow_hash(tuple, key_) % n;
  for (size_t i = 0; i < n; ++i) {
    int idx = eligible_[pos];
    if (idx != first && reserve(idx))
      return idx;
    if (++pos == n)
      pos = 0;
  }
  return -1;
}

std::vector<uint32_t> Scheduler::distribution(size_t n_backends) const {
  std::vector<uint32_t> d(n_backends, 0);
  for (auto i : table_)
    if (i < n_backends)
      ++d[i];
  return d;
}

// ---------------------------------------------------------------------------
// 平滑加权轮询（nginx 算法）：每轮所有后端 current += weight，选 current 最大者，
// 被选中者 current -= total。展开成序列后，相同权重的后端交替出现，不会连续命中。
// ---------------------------------------------------------------------------
void Scheduler::build_wrr(const std::vector<SchedBackend> &b) {
  std::vector<uint64_t> w(b.size());
  uint64_t total = 0, g = 0;
  for (size_t i = 0; i < b.size(); ++i) {
    w[i] = b[i].weight;
    total += w[i];
    g = std::gcd(g, w[i]);
  }
  for (auto &x : w)
    x /= g;
  total /= g;
  // 序列太长时按比例缩小权重（至少保留 1）
  if (total > kWrrMaxSeq) {
    uint64_t t2 = 0;
    for (auto &x : w) {
      if (x)
        x = std::max<uint64_t>(1, x * kWrrMaxSeq / total);
      t2 += x;
    }
    total = t2;
  }

  std::vector<int64_t> cur(b.size(), 0);
  table_.reserve(total);
  for (uint64_t n = 0; n < total; ++n) {
    size_t best = 0;
    for (size_t i = 0; i < b.size(); ++i) {
      cur[i] += static_cast<int64_t>(w[i]);
      if (w[i] && (w[best] == 0 || cur[i] > cur[best]))
        best = i;
    }
    cur[best] -= static_cast<int64_t>(total);
    table_.push_back(static_cast<uint16_t>(best));
  }
}

// ---------------------------------------------------------------------------
// Maglev（Google, NSDI'16）：每个后端由 (ip, port) 生成一个排列
//   offset = h1 % M, skip = h2 % (M - 1) + 1, perm[j] = (offset + j * skip) % M
// 各后端轮流按自己的排列抢占第一个空槽，直到 M 个槽位填满。
// 加权：每轮每个后端累加 weight / max_weight 的额度，额度满 1 才抢一个槽。
// ---------------------------------------------------------------------------
void Scheduler::build_maglev(const std::vector<SchedBackend> &b) {
  const uint32_t M = kMaglevSize;
  const size_t n = b.size();
  std::vector<uint32_t> offset(n), skip(n), next(n, 0);
  std::vector<double> credit(n, 0.0);
  uint32_t max_w = 0;
  for (size_t i = 0; i < n; ++i) {
    uint32_t key[2] = {b[i].ip, b[i].port};
    offset[i] = rte_jhash_32b(key, 2, 0x2545F491) % M;
    skip[i] = rte_jhash_32b(key, 2, 0x7A3B1C5D) % (M - 1) + 1;
    max_w = std::max(max_w, b[i].weight);
  }

  const uint16_t kEmpty = UINT16_MAX;
  table_.assign(M, kEmpty);
  uint32_t filled = 0;
  while (filled < M) {
    for (size_t i = 0; i < n && filled < M; ++i) {
      if (b[i].weight == 0)
        continue;
      credit[i] += static_cast<double>(b[i].weight) / max_w;
      if (credit[i] < 1.0)
        continue;
      credit[i] -= 1.0;
      // 沿排列找到第一个空槽
      uint32_t c;
      do {
        c = static_cast<uint32_t>(
            (offset[i] + static_cast<uint64_t>(next[i]) * skip[i]) % M);
        ++next[i];
      } while (table_[c] != kEmpty);
      table_[c] = static_cast<uint16_t>(i);
      ++filled;
    }
  }
}

} // namespace l4lb
