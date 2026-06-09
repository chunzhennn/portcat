#include "portcat/endpoint.hpp"

#include <arpa/inet.h>

#include <cerrno>
#include <cstring>
#include <string>

#include "portcat/utils.hpp"

namespace portcat {

std::uint16_t endpoint::port() const noexcept {
  if (address.ss_family == AF_INET) {
    const auto* addr = reinterpret_cast<const sockaddr_in*>(&address);
    return ntohs(addr->sin_port);
  }
  if (address.ss_family == AF_INET6) {
    const auto* addr = reinterpret_cast<const sockaddr_in6*>(&address);
    return ntohs(addr->sin6_port);
  }
  return 0;
}

std::expected<endpoint, std::string> parse_endpoint(std::string_view value) {
  if (value.empty()) {
    return std::unexpected("endpoint is empty");
  }

  std::string host;
  std::string_view port_text;
  int family = AF_UNSPEC;

  if (value.front() == '[') {
    const auto close = value.find(']');
    if (close == std::string_view::npos) {
      return std::unexpected("IPv6 endpoint is missing closing ']'");
    }
    if (close + 1 >= value.size() || value[close + 1] != ':') {
      return std::unexpected("IPv6 endpoint must be written as [addr]:port");
    }
    host = std::string(value.substr(1, close - 1));
    port_text = value.substr(close + 2);
    family = AF_INET6;
  } else {
    const auto colon = value.rfind(':');
    if (colon == std::string_view::npos) {
      return std::unexpected("endpoint must contain ':port'");
    }
    if (value.find(':') != colon) {
      return std::unexpected("IPv6 endpoint must be written as [addr]:port");
    }
    host = std::string(value.substr(0, colon));
    port_text = value.substr(colon + 1);
    family = AF_INET;
  }

  if (host.empty()) {
    return std::unexpected("endpoint address is empty");
  }

  auto parsed_port = parse_uint<std::uint16_t>(port_text);
  if (!parsed_port.has_value() || *parsed_port == 0) {
    return std::unexpected("endpoint port must be a number in 1..65535");
  }
  const std::uint16_t port = *parsed_port;

  endpoint ep;
  ep.text = std::string(value);

  if (family == AF_INET) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
      return std::unexpected("invalid numeric IPv4 address: " + host);
    }
    std::memcpy(&ep.address, &addr, sizeof(addr));
    ep.length = sizeof(addr);
    return ep;
  }

  sockaddr_in6 addr{};
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons(port);
  if (inet_pton(AF_INET6, host.c_str(), &addr.sin6_addr) != 1) {
    return std::unexpected("invalid numeric IPv6 address: " + host);
  }
  std::memcpy(&ep.address, &addr, sizeof(addr));
  ep.length = sizeof(addr);
  return ep;
}

std::string endpoint::to_string() const {
  if (!text.empty()) {
    return text;
  }

  char buffer[INET6_ADDRSTRLEN] = {};
  if (address.ss_family == AF_INET) {
    const auto* addr = reinterpret_cast<const sockaddr_in*>(&address);
    if (inet_ntop(AF_INET, &addr->sin_addr, buffer, sizeof(buffer)) == nullptr) {
      return "<invalid IPv4>";
    }
    return std::string(buffer) + ":" + std::to_string(ntohs(addr->sin_port));
  }

  if (address.ss_family == AF_INET6) {
    const auto* addr = reinterpret_cast<const sockaddr_in6*>(&address);
    if (inet_ntop(AF_INET6, &addr->sin6_addr, buffer, sizeof(buffer)) == nullptr) {
      return "<invalid IPv6>";
    }
    return "[" + std::string(buffer) + "]:" + std::to_string(ntohs(addr->sin6_port));
  }

  return "<unknown>";
}

}  // namespace portcat
