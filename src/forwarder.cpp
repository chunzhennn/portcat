#include "portcat/forwarder.hpp"

#include "forwarder_internal.hpp"

#include <cstdio>

namespace portcat {

backend_availability check_backend_availability() {
  backend_availability avail;
#if PORTCAT_HAS_URING
  avail.uring_compiled = true;
  avail.uring_runtime_available = uring_runtime_supported(avail.uring_error);
#else
  avail.uring_compiled = false;
  avail.uring_runtime_available = false;
  avail.uring_error = "liburing support was not compiled in";
#endif
  return avail;
}

int run_forwarder(const config& cfg, const std::atomic_flag* stop_requested) {
  logger lgr(cfg.level);

  switch (cfg.backend) {
    case backend_kind::epoll:
      return run_epoll_forwarder(cfg, lgr, stop_requested);
    case backend_kind::uring: {
      auto avail = check_backend_availability();
      if (!avail.uring_runtime_available) {
        std::fprintf(stderr, "portcat: io_uring backend unavailable: %s\n",
                     avail.uring_error.c_str());
        return 1;
      }
      return run_uring_forwarder(cfg, lgr, stop_requested);
    }
    case backend_kind::automatic: {
      auto avail = check_backend_availability();
      if (avail.uring_runtime_available) {
        return run_uring_forwarder(cfg, lgr, stop_requested);
      }
      lgr.log(log_level::info,
              "io_uring unavailable, falling back to epoll: " + avail.uring_error);
      return run_epoll_forwarder(cfg, lgr, stop_requested);
    }
  }

  std::fprintf(stderr, "portcat: unknown backend\n");
  return 1;
}

}  // namespace portcat
