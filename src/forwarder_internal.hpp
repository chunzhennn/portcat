#pragma once

#include <atomic>
#include <string>

#include "portcat/config.hpp"
#include "portcat/logger.hpp"

namespace portcat {

[[nodiscard]] int run_epoll_forwarder(const config& cfg,
                                      logger& lgr,
                                      const std::atomic_flag* stop_requested);

[[nodiscard]] bool uring_runtime_supported(std::string& error);

[[nodiscard]] int run_uring_forwarder(const config& cfg,
                                      logger& lgr,
                                      const std::atomic_flag* stop_requested);

}  // namespace portcat
