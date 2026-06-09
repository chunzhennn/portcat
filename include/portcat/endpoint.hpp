#pragma once

#include <cstdint>
#include <expected>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>

namespace portcat {

struct endpoint {
  sockaddr_storage address{};
  socklen_t length{};
  std::string text;

  [[nodiscard]] int family() const noexcept { return address.ss_family; }
  [[nodiscard]] std::uint16_t port() const noexcept;
  [[nodiscard]] std::string to_string() const;
};

[[nodiscard]] std::expected<endpoint, std::string> parse_endpoint(std::string_view value);

}  // namespace portcat
