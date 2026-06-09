#pragma once

// Shared socket utilities for portcat_tests and portcat_bench.
// All symbols live in namespace test_support.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace test_support {

using namespace std::chrono_literals;

// ── RAII file-descriptor guard ────────────────────────────────────────────────

struct fd_guard {
  int value{-1};

  fd_guard() = default;
  explicit fd_guard(int fd) : value(fd) {}
  fd_guard(const fd_guard&) = delete;
  fd_guard& operator=(const fd_guard&) = delete;
  fd_guard(fd_guard&& other) noexcept : value(other.release()) {}
  fd_guard& operator=(fd_guard&& other) noexcept {
    if (this != &other) reset(other.release());
    return *this;
  }
  ~fd_guard() { reset(); }

  [[nodiscard]] int get() const noexcept { return value; }
  [[nodiscard]] int release() noexcept {
    int fd = value;
    value = -1;
    return fd;
  }
  void reset(int fd = -1) noexcept {
    if (value >= 0) close(value);
    value = fd;
  }
};

// ── I/O helpers ───────────────────────────────────────────────────────────────

inline void send_all(int fd, const void* data, std::size_t size) {
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t written =
        send(fd, static_cast<const char*>(data) + offset, size - offset, MSG_NOSIGNAL);
    if (written < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error("send failed");
    }
    offset += static_cast<std::size_t>(written);
  }
}

inline void send_all(int fd, std::string_view sv) {
  send_all(fd, sv.data(), sv.size());
}

inline void recv_exact(int fd, void* data, std::size_t size) {
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t bytes = recv(fd, static_cast<char*>(data) + offset, size - offset, 0);
    if (bytes < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error("recv failed");
    }
    if (bytes == 0) throw std::runtime_error("unexpected EOF");
    offset += static_cast<std::size_t>(bytes);
  }
}

[[nodiscard]] inline std::string recv_string(int fd, std::size_t size) {
  std::string buf(size, '\0');
  recv_exact(fd, buf.data(), size);
  return buf;
}

// ── Port helpers ──────────────────────────────────────────────────────────────

[[nodiscard]] inline std::uint16_t free_tcp_port_v4() {
  fd_guard fd(socket(AF_INET, SOCK_STREAM, 0));
  if (fd.get() < 0) throw std::runtime_error("socket failed");
  int yes = 1;
  setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0)
    throw std::runtime_error("bind failed");
  socklen_t len = sizeof(addr);
  getsockname(fd.get(), reinterpret_cast<sockaddr*>(&addr), &len);
  return ntohs(addr.sin_port);
}

[[nodiscard]] inline fd_guard connect_retry(std::uint16_t port) {
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);

  for (int attempt = 0; attempt < 200; ++attempt) {
    fd_guard fd(socket(AF_INET, SOCK_STREAM, 0));
    if (fd.get() >= 0 &&
        connect(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
      return fd;
    }
    std::this_thread::sleep_for(5ms);
  }
  throw std::runtime_error("connect_retry: gave up after 200 attempts");
}

// ── Echo server ───────────────────────────────────────────────────────────────

class echo_server {
 public:
  echo_server() {
    fd_.reset(socket(AF_INET, SOCK_STREAM, 0));
    if (fd_.get() < 0) throw std::runtime_error("socket failed");

    const int flags = fcntl(fd_.get(), F_GETFL, 0);
    if (flags < 0 || fcntl(fd_.get(), F_SETFL, flags | O_NONBLOCK) < 0)
      throw std::runtime_error("fcntl failed");

    int yes = 1;
    setsockopt(fd_.get(), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(fd_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(fd_.get(), SOMAXCONN) < 0)
      throw std::runtime_error("bind/listen failed");

    socklen_t len = sizeof(addr);
    getsockname(fd_.get(), reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);

    thread_ = std::jthread([this] { accept_loop(); });
  }

  ~echo_server() {
    stop_.store(true, std::memory_order_relaxed);
    fd_.reset();
    if (thread_.joinable()) thread_.join();
  }

  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

 private:
  void accept_loop() {
    while (!stop_.load(std::memory_order_relaxed)) {
      sockaddr_in peer{};
      socklen_t len = sizeof(peer);
      const int client = accept(fd_.get(), reinterpret_cast<sockaddr*>(&peer), &len);
      if (client < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          std::this_thread::sleep_for(1ms);
          continue;
        }
        if (stop_.load(std::memory_order_relaxed)) return;
        std::this_thread::sleep_for(1ms);
        continue;
      }
      workers_.emplace_back([client] {
        fd_guard fd(client);
        std::vector<char> buffer(64 * 1024);
        while (true) {
          const ssize_t bytes = recv(fd.get(), buffer.data(), buffer.size(), 0);
          if (bytes <= 0) return;
          send_all(fd.get(), buffer.data(), static_cast<std::size_t>(bytes));
        }
      });
    }
  }

  fd_guard fd_;
  std::uint16_t port_{};
  std::atomic_bool stop_{false};
  std::jthread thread_;
  std::vector<std::jthread> workers_;
};

}  // namespace test_support
