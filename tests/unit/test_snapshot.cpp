#include "ctrl/snapshot.h"
#include "test.h"
#include "dataplane/context.h"
#include <memory>

using namespace l4lb;

TEST(long_uptime) {
  g_dp.start_tsc = 123;
  g_dp.tsc_hz = 3000000000ULL;
  const uint64_t seconds = 100 * 86400;
  const auto now = g_dp.start_tsc + seconds * g_dp.tsc_hz + g_dp.tsc_hz / 2;
  CHECK_EQ(g_dp.elapsed_ms(now), seconds * 1000 + 500);
}

TEST(full_backend_capacity) {
  LbConfig cfg;
  for (size_t i = 0; i < kMaxServices; ++i) {
    ServiceConf svc;
    svc.vip = 1;
    svc.port = 80 + i;
    for (size_t j = 0; j < kMaxRsPerService; ++j)
      svc.rs.push_back({uint32_t(j + 2), 80});
    cfg.services.push_back(std::move(svc));
  }
  SnapshotManager mgr;
  CHECK(mgr.init(cfg, nullptr));
  const auto *snap = mgr.current();
  CHECK_EQ(snap->rs_pool.size(), size_t(16384));
  auto id = snap->rs_pool.back().id;
  CHECK_EQ(id, kMaxRsCounters - 1);
  auto stats = std::make_unique<RsCounters[]>(kMaxRsCounters);
  stat_add(stats[id].conns);
  stat_add(stats[id].pkts_in);
  stat_add(stats[id].pkts_out);
  CHECK_EQ(stat_get(stats[id].conns), 1u);
  CHECK(mgr.del_rs(id).empty());
  uint32_t added = 0;
  CHECK(!mgr.add_rs(63, {999, 80}, added).empty());
  mgr.destroy();

  SnapshotManager invalid;
  cfg.services.back().rs.push_back({999, 80});
  CHECK(!invalid.init(cfg, nullptr));
  cfg.services.back().rs.pop_back();
  cfg.services.back().rs.pop_back();
  SnapshotManager nearly_full;
  CHECK(nearly_full.init(cfg, nullptr));
  CHECK(nearly_full.add_rs(63, {999, 80}, added).empty());
  CHECK_EQ(added, kMaxRsId);
  nearly_full.destroy();
}

TEST(dr_and_service_bounds) {
  LbConfig cfg;
  cfg.mode = ForwardMode::DR;
  cfg.services.resize(1);
  cfg.services[0].vip = 1;
  cfg.services[0].port = 80;
  cfg.services[0].rs.push_back({2, 80});
  SnapshotManager mgr;
  CHECK(mgr.init(cfg, nullptr));
  uint32_t id = 0;
  for (uint32_t n : {1u, 65535u, 65536u, UINT32_MAX})
    CHECK(!mgr.add_rs(n, {3, 80}, id).empty());
  CHECK(!mgr.add_rs(0, {3, 8080}, id).empty());
  CHECK(mgr.add_rs(0, {3, 80}, id).empty());
  CHECK_EQ(id, 2u);
  mgr.destroy();
}

TEST(slow_start_recovery) {
  LbConfig cfg;
  cfg.services.resize(1);
  auto &svc = cfg.services[0];
  svc.vip = 1;
  svc.port = 80;
  svc.slow_start = 10;
  svc.rs = {{2, 80}, {3, 80}};
  SnapshotManager mgr;
  CHECK(mgr.init(cfg, nullptr));
  mgr.set_health(2, false);
  mgr.set_health(2, true);
  mgr.publish();
  auto start = SnapshotManager::Clock::now();
  auto distribution = [&] { return mgr.current()->services[0].sched.distribution(2); };
  auto a = distribution();
  CHECK_EQ(a[0], 100u);
  CHECK_EQ(a[1], 1u);
  CHECK(mgr.advance_ramps(start + std::chrono::seconds(5)));
  mgr.publish();
  auto b = distribution();
  CHECK(b[1] < b[0] && b[1] * 3 > b[0]);
  CHECK(mgr.advance_ramps(start + std::chrono::seconds(11)));
  mgr.publish();
  auto c = distribution();
  CHECK_EQ(c[0], c[1]);
  CHECK(!mgr.advance_ramps(start + std::chrono::seconds(20)));
  CHECK(mgr.set_weight(2, 0).empty());
  CHECK(mgr.set_weight(2, 1).empty());
  mgr.publish();
  CHECK(distribution() == a);
  mgr.destroy();
}

int main() { return ut::run_all(); }
