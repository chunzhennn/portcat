#pragma once

#include <mutex>
#include <source_location>
#include <string_view>

namespace portcat {

enum class log_level {
  off = 0,
  error = 1,
  info = 2,
  debug = 3,
};

class logger {
 public:
  explicit logger(log_level level = log_level::off) noexcept;

  [[nodiscard]] log_level level() const noexcept;
  [[nodiscard]] bool enabled(log_level message_level) const noexcept;

  void log(log_level message_level,
           std::string_view message,
           std::source_location location = std::source_location::current());

 private:
  log_level level_{log_level::off};
  std::mutex mutex_;
};

}  // namespace portcat
