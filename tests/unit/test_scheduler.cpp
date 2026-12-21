// 调度器单元测试：WRR 比例与平滑性、Maglev 均衡性与最小扰动、无可用后端
#include "lb/scheduler.h"
#include "test.h"

#include <arpa/inet.h>
#include <cmath>
#include <map>
#include <memory>
#include <thread>

using namespace l4lb;

static std::vector<SchedBackend> backends(std::vector<uint32_t> weights) {
  std::vector<SchedBackend> b;
  for (size_t i = 0; i < weights.size(); ++i)
    b.push_back({htonl(0x0a000100 + i), static_cast<uint16_t>(80), weights[i]});
  return b;
}

static FiveTuple tup(uint32_t i) {
  return FiveTuple(htonl(0x0b000000 + i), htonl(0x0a000001),
                   htons(static_cast<uint16_t>(1024 + i)), htons(80), 6);
}

TEST(wrr_ratio) {
  Scheduler s;
  s.build(SchedulerType::WRR, backends({1, 2, 3}));
  std::map<int, int> n;
  for (int i = 0; i < 6000; ++i)
    ++n[s.pick(tup(i), 0)];
  CHECK_EQ(n[0], 1000);
  CHECK_EQ(n[1], 2000);
  CHECK_EQ(n[2], 3000);
}

TEST(wrr_smooth) {
  // 平滑 WRR（nginx 算法）：权重 5:1:1 一轮是 a a b a c a a，
  // 而不是普通加权轮询的 a a a a a b c
  Scheduler s;
  s.build(SchedulerType::WRR, backends({5, 1, 1}));
  std::vector<int> seq;
  for (int i = 0; i < 7; ++i)
    seq.push_back(s.pick(tup(i), 0));
  CHECK(seq == (std::vector<int>{0, 0, 1, 0, 2, 0, 0}));
}

TEST(wrr_zero_weight_and_empty) {
  Scheduler s;
  s.build(SchedulerType::WRR, backends({0, 4}));
  for (int i = 0; i < 100; ++i)
    CHECK_EQ(s.pick(tup(i), 0), 1);
  s.build(SchedulerType::WRR, backends({0, 0}));
  CHECK_EQ(s.pick(tup(1), 0), -1);
  s.build(SchedulerType::MAGLEV, backends({0, 0}));
  CHECK_EQ(s.pick(tup(1), 0), -1);
}

TEST(maglev_balance) {
  Scheduler s;
  s.build(SchedulerType::MAGLEV, backends({1, 1, 1, 1, 1}));
  auto d = s.distribution(5);
  for (auto c : d) {
    double share = static_cast<double>(c) / Scheduler::kMaglevSize;
    CHECK(std::fabs(share - 0.2) < 0.01);
  }
}

TEST(maglev_weighted) {
  Scheduler s;
  s.build(SchedulerType::MAGLEV, backends({1, 3}));
  auto d = s.distribution(2);
  double share = static_cast<double>(d[1]) / Scheduler::kMaglevSize;
  CHECK(std::fabs(share - 0.75) < 0.02);
}

TEST(maglev_minimal_disruption) {
  // 去掉一个后端：原本落在其他后端上的连接，绝大多数仍落在原后端
  Scheduler a, b;
  a.build(SchedulerType::MAGLEV, backends({1, 1, 1, 1, 1}));
  b.build(SchedulerType::MAGLEV, backends({1, 1, 0, 1, 1}));
  int kept = 0, total = 0;
  for (int i = 0; i < 20000; ++i) {
    int pa = a.pick(tup(i), 0);
    if (pa == 2)
      continue;
    ++total;
    kept += b.pick(tup(i), 0) == pa;
  }
  CHECK(kept > total * 0.95);
}

TEST(maglev_deterministic) {
  // 同样的输入构建出同样的表（多台 LB 无需同步即可一致调度）
  Scheduler a, b;
  a.build(SchedulerType::MAGLEV, backends({2, 1, 1}));
  b.build(SchedulerType::MAGLEV, backends({2, 1, 1}));
  for (int i = 0; i < 1000; ++i)
    CHECK_EQ(a.pick(tup(i), 0), b.pick(tup(i), 3));
}

using T = SchedulerType;

TEST(load_scores_and_remote_estimates) {
  Scheduler s;
  auto b = backends({1, 4, 0});
  b[1].id = 1;
  b[2].id = 2;
  RsCounters c[3];
  c[0].active = 2;
  c[1].active = 1;
  c[1].remote = 3;
  for (auto type : {T::LC, T::WLC, T::P2C, T::WEIGHTED_P2C, T::SED, T::NQ}) {
    s.build(type, b);
    const auto expected = type == T::LC || type == T::P2C ? 0 : 1;
    for (unsigned i = 0; i < 200; ++i)
      CHECK_EQ(s.pick(tup(i), i % 4, c), expected);
  }
  c[0].active = 0;
  c[1].remote = 0;
  s.build(T::NQ, b);
  CHECK_EQ(s.pick(tup(1), 1, c), 0);
  s.build(T::SED, b);
  CHECK_EQ(s.pick(tup(1), 1, c), 1);
}

TEST(random_distribution_and_draining) {
  for (auto type : {T::RANDOM, T::WEIGHTED_RANDOM, T::P2C, T::WEIGHTED_P2C}) {
    Scheduler s;
    s.build(type, backends({0, 1, 3}));
    int one = 0;
    for (unsigned i = 0; i < 50000; ++i) {
      int idx = s.pick(tup(i), i % 4);
      CHECK(idx == 1 || idx == 2);
      one += idx == 1;
    }
    const int target = type == T::RANDOM || type == T::P2C ? 25000 : 12500;
    CHECK(std::abs(one - target) < 600);
    s.build(type, backends({0, 0}));
    CHECK_EQ(s.pick(tup(1), 0), -1);
  }
}

TEST(hash_affinity) {
  Scheduler s;
  for (auto key : {HashKey::SRC_IP, HashKey::SRC_IP_PORT, HashKey::SRC_DST_IP}) {
    s.build(T::MAGLEV, backends({1, 1, 1, 1}), key);
    auto original = tup(1);
    for (unsigned i = 2; i < 500; ++i) {
      auto t = original;
      if (key != HashKey::SRC_IP_PORT) t.src_port = htons(i);
      if (key != HashKey::SRC_DST_IP) t.dst_ip = htonl(i);
      t.dst_port = htons(i);
      CHECK_EQ(s.pick(t, 3), s.pick(original, 0));
    }
  }
}

TEST(capacity_failover) {
  auto limits = std::make_unique<Admission>();
  for (auto type : {T::WRR, T::MAGLEV, T::LC, T::P2C, T::FAILOVER}) {
    Scheduler s;
    s.build(type, {{1, 80, 1, 1, 1}, {2, 80, 0, 2, 1}, {3, 80, 1, 3, 1}});
    int a = s.admit(tup(1), 0, nullptr, *limits);
    int b = s.admit(tup(1), 0, nullptr, *limits);
    CHECK((a == 0 && b == 2) || (a == 2 && b == 0));
    if (type == T::FAILOVER) CHECK_EQ(a, 0);
    CHECK_EQ(s.admit(tup(1), 1, nullptr, *limits), -1);
    limits->backend[1].release();
    limits->backend[3].release();
  }
}

TEST(concurrent_hard_limit) {
  ConnectionGate gate;
  std::atomic<unsigned> ready{0}, accepted{0};
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < 8; ++i)
    threads.emplace_back([&] {
      ++ready;
      while (ready.load() < 8)
        std::this_thread::yield();
      for (int k = 0; k < 500; ++k)
        if (gate.acquire(127))
          ++accepted;
    });
  for (auto &t : threads) t.join();
  CHECK_EQ(accepted.load(), 127u);
  CHECK_EQ(gate.used.load(), 127u);
  gate.release();
  CHECK(gate.acquire(127));
  CHECK(!gate.acquire(127));
}

int main() { return ut::run_all(); }
