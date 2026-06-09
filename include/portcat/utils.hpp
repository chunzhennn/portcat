#pragma once

#include <charconv>
#include <concepts>
#include <expected>
#include <meta>
#include <optional>
#include <string_view>

namespace portcat {

enum class parse_error {
  empty,
  invalid,
  overflow,
};

template <typename T>
  requires std::is_enum_v<T>
[[nodiscard]] constexpr std::string_view enum_name(T value) {
  template for (constexpr auto e : std::define_static_array(std::meta::enumerators_of(^^T))) {
    if (value == [:e:]) return std::meta::identifier_of(e);
  }
  return "unknown";
}

template <typename T>
  requires std::is_enum_v<T>
[[nodiscard]] constexpr std::optional<T> string_to_enum(std::string_view name) {
  template for (constexpr auto e : std::define_static_array(std::meta::enumerators_of(^^T))) {
    if (name == std::meta::identifier_of(e)) {
      return [:e:];
    }
  }
  return std::nullopt;
}

template <std::unsigned_integral T>
[[nodiscard]] constexpr std::expected<T, parse_error> parse_uint(std::string_view text) {
  if (text.empty()) {
    return std::unexpected(parse_error::empty);
  }
  T value = 0;
  const auto* begin = text.data();
  const auto* end = text.data() + text.size();
  auto result = std::from_chars(begin, end, value);
  if (result.ptr != end) {
    return std::unexpected(parse_error::invalid);
  }
  if (result.ec == std::errc{}) {
    return value;
  }
  switch (result.ec) {
    case std::errc::invalid_argument:
      return std::unexpected(parse_error::invalid);
    case std::errc::result_out_of_range:
      return std::unexpected(parse_error::overflow);
    default:
      return std::unexpected(parse_error::invalid);
  }
}

}  // namespace portcat
