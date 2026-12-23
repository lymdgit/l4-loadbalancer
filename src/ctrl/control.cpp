/**
 * @file control.cpp
 * @brief 控制面实现
 */

#include "ctrl/control.h"

#include "common/logger.h"
#include "ctrl/snapshot.h"
#include "dataplane/context.h"
#include "dataplane/worker.h"

#include <cerrno>
#include <chrono>
#include <charconv>
#include <cstring>
#include <sstream>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "common/dpdk_ring.h"

namespace l4lb {

namespace {

bool parse_u32(const std::string &s, uint32_t &out) {
  auto end = s.data() + s.size();
  auto r = std::from_chars(s.data(), end, out);
  return r.ec == std::errc{} && r.ptr == end;
}

/// ip:port[:weight]
bool parse_rs_spec(const std::string &spec, RsConf &rs) {
  std::vector<std::string> parts;
  std::stringstream ss(spec);
  for (std::string p; std::getline(ss, p, ':');)
    parts.push_back(p);
  uint32_t port = 0;
  if (parts.size() < 2 || parts.size() > 3 || !parse_ipv4(parts[0], rs.ip) ||
      !parse_u32(parts[1], port) || port == 0 || port > 65535)
    return false;
  rs.port = static_cast<uint16_t>(port);
  if (parts.size() == 3 && (!parse_u32(parts[2], rs.weight) || rs.weight > 65535))
    return false;
  return true;
}

const char *kHelp =
    "commands:\n"
    "  stats [-v|-r]                  summary; -v per worker; -r per service/RS\n"
    "  counters                       all raw counters (key value), for delta\n"
    "  rate                           last periodic rates and busy %\n"
    "  services                       services and real servers\n"
    "  weight <rs_id> <weight>        0 = drain (no new connections)\n"
    "  enable <rs_id> | disable <rs_id>\n"
    "  add <service_idx> <ip:port[:weight]> [backup] [max_connections=N]\n"
    "  del <rs_id>\n"
    "  log <debug|info|warn|error>\n"
    "  quit                           stop l4lb\n";

} // namespace

std::string ControlServer::execute(const std::string &line) {
  if (line.find('\0') != std::string::npos)
    return "error: invalid command\n";
  std::istringstream is(line);
  std::vector<std::string> a;
  for (std::string t; is >> t;)
    a.push_back(t);
  if (a.empty() || a[0] == "help")
    return kHelp;

  auto &mgr = g_dp.snapshots;
  const std::string &cmd = a[0];
  std::string err;
  uint32_t id = 0, w = 0;

  if (cmd == "stats" && a.size() > 1 && a[1] == "-r")
    return format_rs_stats();
  if (cmd == "stats")
    return format_stats(a.size() > 1 && a[1] == "-v");
  if (cmd == "counters")
    return format_counters();
  if (cmd == "rate")
    return perf_report_last();
  if (cmd == "services")
    return mgr.describe();
  if (cmd == "weight" && a.size() == 3 && parse_u32(a[1], id) &&
      parse_u32(a[2], w)) {
    err = mgr.set_weight(id, w);
  } else if ((cmd == "enable" || cmd == "disable") && a.size() == 2 &&
             parse_u32(a[1], id)) {
    err = mgr.set_enabled(id, cmd == "enable");
  } else if (cmd == "add" && a.size() >= 3 && a.size() <= 5 && parse_u32(a[1], id)) {
    RsConf rs;
    if (!parse_rs_spec(a[2], rs))
      return "error: expected ip:port[:weight]\n";
    bool has_limit = false;
    for (size_t i = 3; i < a.size(); ++i) {
      const std::string prefix = "max_connections=";
      if (a[i] == "backup" && !rs.backup)
        rs.backup = true;
      else if (!has_limit && a[i].rfind(prefix, 0) == 0 &&
               parse_u32(a[i].substr(prefix.size()), rs.max_connections) &&
               rs.max_connections <= (1u << 26))
        has_limit = true;
      else
        return "error: invalid backend option\n";
    }
    uint32_t new_id = 0;
    err = mgr.add_rs(id, rs, new_id);
    if (err.empty()) {
      mgr.publish();
      return "ok rs " + std::to_string(new_id) + "\n";
    }
  } else if (cmd == "del" && a.size() == 2 && parse_u32(a[1], id)) {
    err = mgr.del_rs(id);
  } else if (cmd == "log" && a.size() == 2) {
    Logger::instance().set_level(a[1]);
    return "ok\n";
  } else if (cmd == "quit" && a.size() == 1) {
    g_running.store(false, std::memory_order_relaxed);
    return "ok, shutting down\n";
  } else {
    return "error: bad command\n" + std::string(kHelp);
  }
  if (!err.empty())
    return "error: " + err + "\n";
  mgr.publish();
  return "ok\n";
}

bool ControlServer::start(const std::string &path) {
  stop_.store(false);
  if (!path.empty() && !listen_on(path))
    return false;
  bool need_publisher = g_dp.cfg.health.enabled;
  for (const auto &svc : g_dp.cfg.services)
    need_publisher |= svc.slow_start != 0;
  if (need_publisher) {
    if (rte_thread_create_control(&health_thread_, "l4lb-health", health_main,
                                  this) != 0) {
      stop();
      return false;
    }
    health_started_ = true;
  }
  return true;
}

uint32_t ControlServer::health_main(void *self) {
  auto &ctl = *static_cast<ControlServer *>(self);
  auto next = SnapshotManager::Clock::now();
  while (!ctl.stop_.load()) {
    ctl.drain_health();
    const auto now = SnapshotManager::Clock::now();
    if (now >= next) {
      if (g_dp.snapshots.advance_ramps(now))
        g_dp.snapshots.publish();
      next = now + std::chrono::milliseconds(250);
    }
    poll(nullptr, 0, 20);
  }
  return 0;
}

bool ControlServer::listen_on(const std::string &path) {
  path_ = path;
  if (path.size() >= sizeof(sockaddr_un::sun_path)) {
    LOG_ERROR("control socket path too long: %s", path.c_str());
    return false;
  }
  listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (listen_fd_ < 0) {
    LOG_ERROR("control socket: %s", strerror(errno));
    return false;
  }
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  // Never remove an existing file or steal a live instance's endpoint.
  // A stale socket must be cleared by the service supervisor.
  mode_t old = umask(0177);  // 0600：限运行用户
  int ret = bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
  umask(old);
  if (ret < 0 || listen(listen_fd_, 8) < 0) {
    if (ret == 0)
      unlink(path.c_str());
    LOG_ERROR("control socket %s: %s", path.c_str(), strerror(errno));
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  // 控制线程：DPDK 把它绑到 -l 之外的 CPU，不与 receiver / worker 抢核
  if (rte_thread_create_control(&thread_, "l4lb-ctl", thread_main, this) != 0) {
    LOG_ERROR("control socket: failed to create thread");
    unlink(path.c_str());
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  started_ = true;
  LOG_INFO("Control socket: %s", path.c_str());
  return true;
}

uint32_t ControlServer::thread_main(void *self) {
  static_cast<ControlServer *>(self)->run();
  return 0;
}

void ControlServer::stop() {
  stop_.store(true);
  if (started_)
    rte_thread_join(thread_, nullptr);
  started_ = false;
  if (health_started_)
    rte_thread_join(health_thread_, nullptr);
  health_started_ = false;
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    unlink(path_.c_str());
    listen_fd_ = -1;
  }
}

void ControlServer::drain_health() {
  HealthEvent evs[64];
  unsigned n = rte_ring_sc_dequeue_burst_elem(g_dp.health_ring, evs,
                                              sizeof(HealthEvent), 64, nullptr);
  if (n == 0)
    return;
  for (unsigned i = 0; i < n; ++i)
    g_dp.snapshots.set_health(evs[i].rs_id, evs[i].healthy);
  g_dp.snapshots.publish();
}

void ControlServer::serve(int fd) {
  using namespace std::chrono;
  const auto deadline = steady_clock::now() + seconds(1);
  auto ready = [&](short events) {
    while (!stop_.load()) {
      auto left = duration_cast<milliseconds>(deadline - steady_clock::now());
      if (left.count() <= 0)
        break;
      pollfd pfd{fd, events, 0};
      int rc = poll(&pfd, 1, left.count() < 50 ? int(left.count()) : 50);
      if (rc > 0)
        return (pfd.revents & events) != 0;
      if (rc < 0 && errno != EINTR)
        break;
    }
    return false;
  };

  std::string line;
  char buf[256];
  while (ready(POLLIN)) {
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
      continue;
    if (n <= 0)
      return;
    line.append(buf, n);
    auto eol = line.find('\n');
    if (line.size() > 1024)
      return;
    if (eol == std::string::npos)
      continue;
    if (eol + 1 != line.size())
      return;
    std::string reply = execute(line.substr(0, eol));
    for (size_t off = 0; off < reply.size() && ready(POLLOUT);) {
      n = send(fd, reply.data() + off, reply.size() - off, MSG_NOSIGNAL);
      if (n < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      if (n <= 0)
        break;
      off += size_t(n);
    }
    return;
  }
}

void ControlServer::run() {
  while (!stop_.load()) {
    pollfd pfd{listen_fd_, POLLIN, 0};
    if (poll(&pfd, 1, 100) <= 0)
      continue;
    int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0)
      continue;
    serve(fd);
    close(fd);
  }
}

} // namespace l4lb
