#pragma once

#include <cerrno>
#include <cstddef>
#include <expected>
#include <string>

#include "portcat/endpoint.hpp"

namespace portcat {

struct fd_guard {
  int value{-1};

  fd_guard() = default;
  explicit fd_guard(int fd) noexcept : value(fd) {}
  fd_guard(const fd_guard&) = delete;
  fd_guard& operator=(const fd_guard&) = delete;
  fd_guard(fd_guard&& other) noexcept;
  fd_guard& operator=(fd_guard&& other) noexcept;
  ~fd_guard();

  [[nodiscard]] explicit operator bool() const noexcept { return value >= 0; }
  [[nodiscard]] int get() const noexcept { return value; }
  [[nodiscard]] int release() noexcept;
  void reset(int fd = -1) noexcept;
};

struct sys_result {
  bool ok{};
  int error{};
  std::string message;
};

struct sys_error {
  int code{};
  std::string message;
};

[[nodiscard]] std::string errno_message(int error);
[[nodiscard]] bool would_block(int error) noexcept;
[[nodiscard]] sys_result set_nonblocking(int fd);
[[nodiscard]] sys_result set_common_tcp_options(int fd);
[[nodiscard]] std::expected<int, sys_error> create_listener(const endpoint& ep, int backlog);
[[nodiscard]] sys_result create_target_socket(const endpoint& ep, int& fd);

}  // namespace portcat
