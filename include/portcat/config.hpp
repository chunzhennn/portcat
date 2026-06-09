#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

#include "portcat/endpoint.hpp"
#include "portcat/logger.hpp"

namespace portcat {

enum class backend_kind {
  automatic,
  uring,
  epoll,
};

struct config {
  endpoint listen;
  endpoint target;
  backend_kind backend{backend_kind::automatic};
  log_level level{log_level::off};
  std::size_t buffer_size{64 * 1024};
  std::uint32_t connect_timeout_ms{3000};
  std::uint32_t idle_timeout_ms{0};
};

[[nodiscard]] std::expected<config, std::string> parse_config(
    std::span<const std::string_view> args);
[[nodiscard]] std::string usage_text(std::string_view argv0);

}  // namespace portcat
