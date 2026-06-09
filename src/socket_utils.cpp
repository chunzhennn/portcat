#include "socket_utils.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <expected>

namespace portcat {

fd_guard::fd_guard(fd_guard&& other) noexcept : value(other.release()) {}

fd_guard& fd_guard::operator=(fd_guard&& other) noexcept {
  if (this != &other) {
    reset(other.release());
  }
  return *this;
}

fd_guard::~fd_guard() {
  reset();
}

int fd_guard::release() noexcept {
  const int fd = value;
  value = -1;
  return fd;
}

void fd_guard::reset(int fd) noexcept {
  if (value >= 0) {
    ::close(value);
  }
  value = fd;
}

std::string errno_message(int error) {
  char buffer[256] = {};
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
  return std::string(strerror_r(error, buffer, sizeof(buffer)));
#else
  if (strerror_r(error, buffer, sizeof(buffer)) == 0) {
    return std::string(buffer);
  }
  return "errno " + std::to_string(error);
#endif
}

bool would_block(int error) noexcept {
  return error == EAGAIN || error == EWOULDBLOCK;
}

sys_result set_nonblocking(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    const int error = errno;
    return {.ok = false, .error = error, .message = errno_message(error)};
  }
  if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    const int error = errno;
    return {.ok = false, .error = error, .message = errno_message(error)};
  }
  return {.ok = true, .error = 0, .message = {}};
}

sys_result set_common_tcp_options(int fd) {
  int yes = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes)) < 0) {
    const int error = errno;
    return {.ok = false, .error = error, .message = errno_message(error)};
  }
  if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) < 0) {
    const int error = errno;
    return {.ok = false, .error = error, .message = errno_message(error)};
  }
  return {.ok = true, .error = 0, .message = {}};
}

std::expected<int, sys_error> create_listener(const endpoint& ep, int backlog) {
  int fd = socket(ep.family(), SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    const int error = errno;
    return std::unexpected(sys_error{.code = error, .message = errno_message(error)});
  }
  fd_guard guard(fd);

  int yes = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0) {
    const int error = errno;
    return std::unexpected(sys_error{.code = error, .message = errno_message(error)});
  }

  if (ep.family() == AF_INET6) {
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes)) < 0) {
      const int error = errno;
      return std::unexpected(sys_error{.code = error, .message = errno_message(error)});
    }
  }

  const auto* addr = reinterpret_cast<const sockaddr*>(&ep.address);
  if (bind(fd, addr, ep.length) < 0) {
    const int error = errno;
    return std::unexpected(sys_error{.code = error, .message = errno_message(error)});
  }

  if (listen(fd, backlog) < 0) {
    const int error = errno;
    return std::unexpected(sys_error{.code = error, .message = errno_message(error)});
  }

  return guard.release();
}

sys_result create_target_socket(const endpoint& ep, int& fd) {
  fd = socket(ep.family(), SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    const int error = errno;
    return {.ok = false, .error = error, .message = errno_message(error)};
  }

  if (auto result = set_common_tcp_options(fd); !result.ok) {
    ::close(fd);
    fd = -1;
    return result;
  }

  return {.ok = true, .error = 0, .message = {}};
}

}  // namespace portcat
