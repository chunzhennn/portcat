#include "forwarder_internal.hpp"

#include <cstdio>

namespace portcat {

bool uring_runtime_supported(std::string& error) {
  error = "liburing support was not compiled in";
  return false;
}

int run_uring_forwarder(const config&,
                        logger&,
                        const std::atomic_flag*) {
  std::fprintf(stderr, "portcat: io_uring support was not compiled in\n");
  return 1;
}

}  // namespace portcat
