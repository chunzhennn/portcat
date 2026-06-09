#include "portcat/config.hpp"

#include <string>

#include "portcat/utils.hpp"

using namespace std::literals::string_literals;

namespace portcat {

std::string usage_text(std::string_view argv0) {
  std::string name(argv0.empty() ? "portcat" : argv0);
  return "usage: " + name +
         " --listen <ip:port|[ip]:port> --target <ip:port|[ip]:port> "
         "[--backend automatic|uring|epoll] [--log-level off|error|info|debug] "
         "[--buffer-size bytes] [--connect-timeout-ms ms] [--idle-timeout-ms "
         "ms]\n";
}

std::expected<config, std::string> parse_config(std::span<const std::string_view> args) {
  config cfg;
  bool have_listen = false;
  bool have_target = false;

  for (std::size_t i = 0; i < args.size(); ++i) {
    const auto key = args[i];
    if (key == "--help" || key == "-h") {
      return std::unexpected("help requested");
    }

    const auto need_value = [&]() -> std::optional<std::string_view> {
      if (i + 1 >= args.size()) {
        return std::nullopt;
      }
      ++i;
      if (args[i].starts_with("--")) {
        --i;
        return std::nullopt;
      }
      return args[i];
    };

    if (key == "--listen") {
      const auto value = need_value();
      if (!value) {
        return std::unexpected("--listen requires a value");
      }
      auto parsed = parse_endpoint(*value);
      if (!parsed) {
        return std::unexpected("--listen: " + parsed.error());
      }
      cfg.listen = std::move(*parsed);
      have_listen = true;
      continue;
    }

    if (key == "--target") {
      const auto value = need_value();
      if (!value) {
        return std::unexpected("--target requires a value");
      }
      auto parsed = parse_endpoint(*value);
      if (!parsed) {
        return std::unexpected("--target: " + parsed.error());
      }
      cfg.target = std::move(*parsed);
      have_target = true;
      continue;
    }

    if (key == "--backend") {
      const auto value = need_value();
      if (!value) {
        return std::unexpected("--backend requires a value");
      }
      auto bk = string_to_enum<backend_kind>(*value);
      if (!bk) {
        return std::unexpected("--backend must be automatic, uring, or epoll");
      }
      cfg.backend = *bk;
      continue;
    }

    if (key == "--log-level") {
      const auto value = need_value();
      if (!value) {
        return std::unexpected("--log-level requires a value");
      }
      auto lvl = string_to_enum<log_level>(*value);
      if (!lvl) {
        return std::unexpected("--log-level must be off, error, info, or debug");
      }
      cfg.level = *lvl;
      continue;
    }

    if (key == "--buffer-size") {
      const auto value = need_value();
      if (!value) {
        return std::unexpected("--buffer-size requires a value");
      }
      auto parsed = parse_uint<std::size_t>(*value);
      if (!parsed.has_value()) {
        return std::unexpected("--buffer-size: "s + std::string(enum_name(parsed.error())));
      }
      cfg.buffer_size = *parsed;
      if (cfg.buffer_size < 1024) {
        return std::unexpected("--buffer-size must be at least 1024 bytes");
      }
      continue;
    }

    if (key == "--connect-timeout-ms") {
      const auto value = need_value();
      if (!value) {
        return std::unexpected("--connect-timeout-ms requires a value");
      }
      auto parsed = parse_uint<std::uint32_t>(*value);
      if (!parsed.has_value()) {
        return std::unexpected("--connect-timeout-ms: "s + std::string(enum_name(parsed.error())));
      }
      cfg.connect_timeout_ms = *parsed;
      continue;
    }

    if (key == "--idle-timeout-ms") {
      const auto value = need_value();
      if (!value) {
        return std::unexpected("--idle-timeout-ms requires a value");
      }
      auto parsed = parse_uint<std::uint32_t>(*value);
      if (!parsed.has_value()) {
        return std::unexpected("--idle-timeout-ms: "s + std::string(enum_name(parsed.error())));
      }
      cfg.idle_timeout_ms = *parsed;
      continue;
    }

    return std::unexpected("unknown argument: "s + std::string(key));
  }

  if (!have_listen) {
    return std::unexpected("missing required --listen endpoint");
  }
  if (!have_target) {
    return std::unexpected("missing required --target endpoint");
  }

  return cfg;
}

}  // namespace portcat
