# 功能测试（无需真实网卡）

在一对 veth 上用 DPDK `net_af_packet` 驱动运行 l4lb，从对端用 raw socket 注入报文并检查 LB 发出的报文。默认使用大页和 root 权限。建议在隔离网络命名空间中运行，测试会创建和删除 l4t0、l4t1。

```bash
# 先构建
PKG_CONFIG_PATH=<dpdk>/lib64/pkgconfig cmake -S . -B build && cmake --build build -j

# 运行全部用例
sudo python3 tests/functional/run_tests.py build/l4lb
# 只运行名字包含 nat 的用例
sudo python3 tests/functional/run_tests.py build/l4lb -k nat
```

用例覆盖重构计划第一部分的 bug（会话回收、畸形包、端口过滤等），每个用例会单独启动一次 l4lb。

## 无大页运行

Linux 支持非特权用户命名空间、veth、AF_PACKET 且允许使用 CPU 8 至 11 时，可分别运行以下命令。需要 DPDK 的 net_af_packet 和 mempool_ring 驱动。

```bash
L4T_NO_HUGE=1 unshare -Urn python3 tests/functional/run_tests.py build/l4lb
L4T_NO_HUGE=1 L4T_DATAPLANE=pipeline unshare -Urn python3 tests/functional/run_tests.py build/l4lb
```

无大页模式使用 1024 帧的 AF_PACKET ring，发送大批量报文时每 128 帧收取一次回包，保留原始总量与断言。这个模式用于验证转发功能。测量吞吐请使用独立的 memif 或物理网卡压测。

## 调度回归

在现有运行命令末尾加 `-k schedule_` 筛选调度用例。分别在 RTC 和 pipeline 下检查策略分布、多核上限、名额回收、失败回滚、亲和与回切、热添加与慢启动、删除后端后的存量会话。
