#include "test_support.hpp"

#include "portcat/config.hpp"
#include "portcat/forwarder.hpp"
#include "portcat/utils.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace test_support;

class test_failure : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

#define CHECK(expr)                                                                            \
  do {                                                                                         \
    if (!(expr)) {                                                                             \
      throw test_failure(std::string(__FILE__) + ":" + std::to_string(__LINE__) +             \
                         ": check failed: " #expr);                                            \
    }                                                                                          \
  } while (false)

portcat::config make_config(std::uint16_t listen_port,
                             std::uint16_t target_port,
                             portcat::backend_kind backend) {
  const std::string listen = "127.0.0.1:" + std::to_string(listen_port);
  const std::string target = "127.0.0.1:" + std::to_string(target_port);
  const std::string backend_name(portcat::enum_name<portcat::backend_kind>(backend));
  std::vector<std::string_view> args{
      "--listen",  listen,        "--target",             target,
      "--backend", backend_name,  "--connect-timeout-ms", "500",
  };
  auto parsed = portcat::parse_config(args);
  CHECK(parsed.has_value());
  return *parsed;
}

[[nodiscard]] bool uring_available() {
  return portcat::check_backend_availability().uring_runtime_available;
}

// ── Unit tests ────────────────────────────────────────────────────────────────

void test_endpoint_parser() {
  auto ipv4 = portcat::parse_endpoint("127.0.0.1:8080");
  CHECK(ipv4.has_value());
  CHECK(ipv4->family() == AF_INET);
  CHECK(ipv4->port() == 8080);

  auto ipv6 = portcat::parse_endpoint("[::1]:9090");
  CHECK(ipv6.has_value());
  CHECK(ipv6->family() == AF_INET6);
  CHECK(ipv6->port() == 9090);

  CHECK(!portcat::parse_endpoint("::1:9090").has_value());
  CHECK(!portcat::parse_endpoint("127.0.0.1:0").has_value());
  CHECK(!portcat::parse_endpoint("localhost:80").has_value());
}

void test_config_parser() {
  std::vector<std::string_view> args{
      "--listen", "127.0.0.1:1000", "--target", "[::1]:2000",
      "--backend", "epoll", "--log-level", "debug", "--buffer-size", "4096",
      "--idle-timeout-ms", "10",
  };
  auto parsed = portcat::parse_config(args);
  CHECK(parsed.has_value());
  CHECK(parsed->backend == portcat::backend_kind::epoll);
  CHECK(parsed->level == portcat::log_level::debug);
  CHECK(parsed->buffer_size == 4096);
  CHECK(parsed->idle_timeout_ms == 10);

  std::vector<std::string_view> bad{"--listen", "127.0.0.1:1000"};
  CHECK(!portcat::parse_config(bad).has_value());
}

// ── Forwarding integration tests ──────────────────────────────────────────────

void test_forwarding_backend(portcat::backend_kind backend) {
  echo_server echo;
  const auto listen_port = free_tcp_port_v4();
  auto cfg = make_config(listen_port, echo.port(), backend);

  std::atomic_flag stop{};
  int rc = -1;
  std::jthread forwarder([&] { rc = portcat::run_forwarder(cfg, &stop); });

  fd_guard client = connect_retry(listen_port);

  const std::string payload = "hello through portcat";
  send_all(client.get(), payload);
  CHECK(recv_string(client.get(), payload.size()) == payload);

  std::string large(512 * 1024, '\0');
  for (std::size_t i = 0; i < large.size(); ++i)
    large[i] = static_cast<char>('a' + (i % 23));
  send_all(client.get(), large);
  CHECK(recv_string(client.get(), large.size()) == large);

  stop.test_and_set(std::memory_order_relaxed);
  forwarder.join();
  CHECK(rc == 0);
}

void test_target_fast_failure_backend(portcat::backend_kind backend) {
  const auto listen_port = free_tcp_port_v4();
  const auto target_port = free_tcp_port_v4();
  auto cfg = make_config(listen_port, target_port, backend);

  std::atomic_flag stop{};
  int rc = -1;
  std::jthread forwarder([&] { rc = portcat::run_forwarder(cfg, &stop); });

  fd_guard client = connect_retry(listen_port);
  send_all(client.get(), "x");
  char byte = 0;
  CHECK(recv(client.get(), &byte, sizeof(byte), 0) <= 0);

  stop.test_and_set(std::memory_order_relaxed);
  forwarder.join();
  CHECK(rc == 0);
}

void test_epoll_forwarding() {
  test_forwarding_backend(portcat::backend_kind::epoll);
}

void test_epoll_target_fast_failure() {
  test_target_fast_failure_backend(portcat::backend_kind::epoll);
}

void test_uring_forwarding() {
  if (!uring_available()) {
    std::puts("[SKIP] uring_forwarding: io_uring backend unavailable");
    return;
  }
  test_forwarding_backend(portcat::backend_kind::uring);
}

void test_uring_target_fast_failure() {
  if (!uring_available()) {
    std::puts("[SKIP] uring_target_fast_failure: io_uring backend unavailable");
    return;
  }
  test_target_fast_failure_backend(portcat::backend_kind::uring);
}

}  // namespace

int main() {
  struct test_case {
    const char* name;
    void (*run)();
  };

  const test_case tests[] = {
      {"endpoint_parser",            test_endpoint_parser},
      {"config_parser",              test_config_parser},
      {"epoll_forwarding",           test_epoll_forwarding},
      {"epoll_target_fast_failure",  test_epoll_target_fast_failure},
      {"uring_forwarding",           test_uring_forwarding},
      {"uring_target_fast_failure",  test_uring_target_fast_failure},
  };

  int failed = 0;
  for (const auto& test : tests) {
    try {
      test.run();
      std::printf("[PASS] %s\n", test.name);
    } catch (const std::exception& error) {
      ++failed;
      std::fprintf(stderr, "[FAIL] %s: %s\n", test.name, error.what());
    }
  }
  return failed == 0 ? 0 : 1;
}
