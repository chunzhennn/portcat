#include "portcat/logger.hpp"

#include "portcat/utils.hpp"

#include <chrono>
#include <cstdio>
#include <string_view>

namespace portcat {

logger::logger(log_level lvl) noexcept : level_(lvl) {}

log_level logger::level() const noexcept {
  return level_;
}

bool logger::enabled(log_level message_level) const noexcept {
  return level_ != log_level::off &&
         static_cast<int>(message_level) <= static_cast<int>(level_);
}

void logger::log(log_level message_level,
                 std::string_view message,
                 std::source_location location) {
  if (!enabled(message_level)) {
    return;
  }

  const auto now = std::chrono::system_clock::now();
  const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
      now.time_since_epoch() % std::chrono::seconds(1));
  const auto time = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  localtime_r(&time, &tm);

  const auto level_str = enum_name(message_level);

  std::lock_guard lock(mutex_);
  std::fprintf(stderr,
               "%04d-%02d-%02dT%02d:%02d:%02d.%03lld %-5.*s %s:%u %.*s\n",
               tm.tm_year + 1900,
               tm.tm_mon + 1,
               tm.tm_mday,
               tm.tm_hour,
               tm.tm_min,
               tm.tm_sec,
               static_cast<long long>(millis.count()),
               static_cast<int>(level_str.size()),
               level_str.data(),
               location.file_name(),
               location.line(),
               static_cast<int>(message.size()),
               message.data());
}

}  // namespace portcat
