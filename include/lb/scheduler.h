// Immutable selection data built on the control plane. Each worker owns
// its cursor and random stream. Candidate indices always refer to Service::rs.
#ifndef L4LB_LB_SCHEDULER_H
#define L4LB_LB_SCHEDULER_H

#include "common/config.h"
#include "lb/admission.h"
#include "common/types.h"
#include <array>
#include <cstdint>
#include <vector>

#include <rte_config.h> // RTE_MAX_LCORE

namespace l4lb {

/// 参与调度的后端（下标对应 service 内 RS 的位置）
struct SchedBackend {
  IPv4Addr ip;
  uint16_t port;
  uint32_t weight; ///< 0 表示不参与调度
  uint32_t id = 0;
  uint32_t limit = 0;
};

class Scheduler {
public:
  static constexpr uint32_t kMaglevSize = 65537; ///< 素数，至少为后端数的 100 倍
  static constexpr uint32_t kWrrMaxSeq = 4096;   ///< WRR 序列长度上限

  Scheduler() = default;

  /// 构建调度表；backends 中 weight == 0 的不参与调度
  void build(SchedulerType type, const std::vector<SchedBackend> &backends,
             HashKey key = HashKey::FIVE_TUPLE);

  /**
   * @brief 为新连接选择后端
   * @param worker 调用方 worker 下标（WRR 游标是 per-worker 的）
   * @return backends 中的下标，-1 表示没有可用后端
   */
  int pick(const FiveTuple &tuple, unsigned worker,
           const RsCounters *load = nullptr) const;

  // Reserve the selected backend's quota. A successful reservation must be
  // released on creation failure or when the corresponding session is removed.
  int admit(const FiveTuple &tuple, unsigned worker, const RsCounters *load,
            Admission &limits) const;

  SchedulerType type() const { return type_; }
  bool empty() const { return eligible_.empty(); }

  /// 每个后端在调度表中占的槽位数（测试/展示用）
  std::vector<uint32_t> distribution(size_t n_backends) const;

private:
  void build_wrr(const std::vector<SchedBackend> &b);
  void build_maglev(const std::vector<SchedBackend> &b);

  HashKey key_ = HashKey::FIVE_TUPLE;
  std::vector<SchedBackend> nodes_;
  std::vector<uint16_t> eligible_;
  std::vector<uint64_t> prefix_;
  bool limited_ = false;
  SchedulerType type_ = SchedulerType::WRR;
  std::vector<uint16_t> table_; ///< WRR 序列 / Maglev 查找表，元素为后端下标

  /// per-worker WRR 游标；pick() 是 const，游标只由对应 worker 修改
  struct alignas(64) Cursor {
    uint32_t v, rng;
  };
  mutable std::array<Cursor, RTE_MAX_LCORE> cursor_{};
};

} // namespace l4lb

#endif // L4LB_LB_SCHEDULER_H
