"""Exercise admission, placement, stickiness and quota release on real frames."""
import time
from harness import LB
from pkt import ACK, CLIENT, RS_IP, SYN, UDP, VIP, eth, tcp, udp
from test_features import expect, to_rs

BASE = """[global]
mode = {mode}
udp_timeout = 1
[service.web]
vip = 10.0.0.1
port = 80
proto = {proto}
scheduler = {scheduler}
server1 = 10.0.0.11:80:1:02:00:00:00:00:11
server2 = 10.0.0.12:80:3:02:00:00:00:00:12
{options}
"""


def config(scheduler, options="", proto="tcp", mode="nat"):
    return BASE.format(**locals())


def burst(lb, start, count, proto=tcp, **kwargs):
    return to_rs(lb.xchg([eth(proto(CLIENT, VIP, start + i, 80, **kwargs))
                          for i in range(count)]))


def counts(lb):
    return dict(row.split(" ", 1) for row in lb.ctl("counters").splitlines())


def schedule_weighted_load(binary):
    with LB(binary, conf=config("weighted_p2c")) as lb:
        expect(lb.started(), lb.log[-1500:])
        # Different RX queues need not preserve order across distinct flows.
        # Carry each original port in SEQ so we can compare both mappings.
        def flows(flags):
            return to_rs(lb.xchg([eth(tcp(CLIENT, VIP, i, 80, flags=flags, seq=i))
                                  for i in range(10000, 10120)]))
        out = flows(SYN)
        expect(len(out) == 120, len(out))
        n = sum(f.dst == RS_IP[1] for f in out)
        expect(abs(n - 30) <= 2, n)
        expect(lb.ctl("weight 2 0").startswith("ok"), "drain")
        old = flows(ACK)
        expect(sorted((f.seq, f.dst, f.sport) for f in old) ==
               sorted((f.seq, f.dst, f.sport) for f in out),
               "drain moved existing flows")
        expect([f.dst for f in burst(lb, 11000, 10)] == [RS_IP[1]] * 10, "drain")
        expect(counts(lb)["svc.0.active"] == "130", "active count")


def schedule_multicore_caps(binary):
    opts = "server1_max_connections=7\nserver2_max_connections=10\nmax_connections=15"
    with LB(binary, conf=config("wlc", opts), lcores="8-11") as lb:
        expect(lb.started(), lb.log[-1500:])
        out = burst(lb, 20000, 120)
        c = counts(lb)
        a, b = int(c["rs.1.active"]), int(c["rs.2.active"])
        expect(len(out) == a + b == 15 and a <= 7 and b <= 10, (len(out), a, b))
        expect(int(c["stat.drop_svc_limit"]) == 105, c["stat.drop_svc_limit"])
        expect(len(burst(lb, 20000, 120, flags=ACK)) == 15, "existing flow blocked")


def schedule_quota_recycle(binary):
    opts = "server1_max_connections=1\nserver2_max_connections=1\nserver2_backup=true"
    with LB(binary, conf=config("failover", opts, "udp", "dr")) as lb:
        expect(lb.started(), lb.log[-1500:])
        # DR keeps VIP and ports; identify the backend by the last MAC byte.
        def targets(start, n, ttl=64):
            frames = lb.xchg([eth(udp(CLIENT, VIP, start + i, 80, ttl=ttl))
                              for i in range(n)])
            return [f.dst_mac[-1] for f in frames if f.proto == UDP and f.dst == VIP]
        expect(targets(20100, 3) == [0x11, 0x12], "backup selection")
        c = counts(lb)
        expect(c["stat.drop_rs_limit"] == c["stat.backup_new"] == "1", "cap stats")
        end = time.monotonic() + 4
        while counts(lb)["svc.0.active"] != "0" and time.monotonic() < end:
            time.sleep(0.1)
        expect(targets(20200, 2) == [0x11, 0x12], "expired quotas not released")


def schedule_failed_creation(binary):
    opts = "max_connections=1\nserver1_max_connections=1\nserver2_backup=true"
    with LB(binary, conf=config("failover", opts)) as lb:
        expect(lb.started(), lb.log[-1500:])
        expect(not burst(lb, 21000, 3, ttl=1), "low TTL forwarded")
        expect(counts(lb)["svc.0.active"] == "0", "leaked session")
        expect([f.dst for f in burst(lb, 22000, 1)] == [RS_IP[1]], "leaked quota")


def schedule_affinity_and_failback(binary):
    with LB(binary, conf=config("sh")) as lb:
        first = burst(lb, 23000, 40)
        expect(len(first) == 40 and len({f.dst for f in first}) == 1, "source affinity")
    with LB(binary, conf=config("failover", "server2_backup=yes")) as lb:
        expect([f.dst for f in burst(lb, 23100, 3)] == [RS_IP[1]] * 3, "primary")
        lb.ctl("disable 1")
        expect([f.dst for f in burst(lb, 23200, 3)] == [RS_IP[2]] * 3, "failover")
        lb.ctl("enable 1")
        expect([f.dst for f in burst(lb, 23300, 3)] == [RS_IP[1]] * 3, "failback")
        expect([f.dst for f in burst(lb, 23200, 3, flags=ACK)] == [RS_IP[2]] * 3,
               "existing backup sessions moved")


def schedule_delete_with_live_session(binary):
    # Removed backends drop out of the RS list but their sessions must still
    # occupy service quota until removed locally.
    with LB(binary, conf=config("failover", "max_connections=1")) as lb:
        expect(len(burst(lb, 24000, 1)) == 1, "admission")
        expect(lb.ctl("del 1").startswith("ok"), "delete")
        expect(counts(lb)["svc.0.active"] == "1", "deleted RS hid quota usage")
        expect(not burst(lb, 24001, 1), "service limit bypassed")
        expect(not burst(lb, 24000, 1, flags=ACK), "deleted backend forwarded")
        expect(counts(lb)["svc.0.active"] == "0", "old quota leaked")
        expect([f.dst for f in burst(lb, 24001, 1)] == [RS_IP[2]], "readmission")


def schedule_policy_matrix(binary):
    schedulers = ["lc", "wlc", "p2c", "weighted_p2c", "random", "weighted_random",
                  "sed", "nq", "maglev", "wrr"]
    conf = "[global]\nmode=nat\n"
    for i, name in enumerate(schedulers):
        block = config(name).split("[service.web]")[1]
        conf += "[service.s%d]" % i + block.replace("port = 80", "port = %d" % (80 + i))
    with LB(binary, conf=conf) as lb:
        expect(lb.started(), lb.log[-1500:])
        for i, name in enumerate(schedulers):
            out = to_rs(lb.xchg([eth(tcp(CLIENT, VIP, 25000 + j, 80 + i))
                                 for j in range(120)]))
            expect(len(out) == 120, (name, len(out)))
            n = sum(f.dst == RS_IP[1] for f in out)
            target = 60 if name in ("lc", "p2c", "random") else 30
            tolerance = 20 if name in ("random", "weighted_random", "maglev") else 2
            expect(abs(n - target) <= tolerance, (name, n, target))


def schedule_runtime_add(binary):
    with LB(binary, conf=config("weighted_random", "slow_start=2")) as lb:
        expect(lb.started(), lb.log[-1500:])
        expect(lb.ctl("add 0 10.0.0.13:80 backup max_connections=3").startswith("ok"), "add")
        text = lb.ctl("services")
        expect("backup max_connections 3 effective_pct " in text and
               0 < int(text.split("backup max_connections 3 effective_pct ")[1].split()[0]) < 100,
               text)
        time.sleep(2.5)
        text = lb.ctl("services")
        expect("backup max_connections 3 effective_pct 100" in text, text)
        expect(lb.ctl("add 0 10.0.0.14:80 max_connections=-1").startswith("error"), "limit")


ALL = [schedule_weighted_load, schedule_multicore_caps, schedule_quota_recycle,
       schedule_failed_creation, schedule_affinity_and_failback, schedule_runtime_add,
       schedule_policy_matrix, schedule_delete_with_live_session]
