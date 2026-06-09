#pragma once

#include <atomic>
#include <string>

#include "portcat/config.hpp"

namespace portcat {

struct backend_availability {
  bool uring_compiled{};
  bool uring_runtime_available{};
  std::string uring_error;
};

[[nodiscard]] backend_availability check_backend_availability();

// Runs until a fatal startup error occurs or stop_requested becomes true.
[[nodiscard]] int run_forwarder(const config& cfg,
                                const std::atomic_flag* stop_requested = nullptr);

}  // namespace portcat
