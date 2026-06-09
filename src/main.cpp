#include <atomic>
#include <csignal>
#include <cstdio>
#include <string_view>
#include <vector>

#include "portcat/config.hpp"
#include "portcat/forwarder.hpp"

namespace {

std::atomic_flag g_stop_requested{};

void handle_signal(int) {
  static const char message[] = "portcat: received signal, stopping...\n";
  (void)write(STDOUT_FILENO, message, sizeof(message) - 1);
  g_stop_requested.test_and_set(std::memory_order_relaxed);
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string_view> args;
  args.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
  for (int i = 1; i < argc; ++i) {
    args.emplace_back(argv[i]);
  }

  const auto config = portcat::parse_config(args);
  if (!config.has_value()) {
    std::fprintf(stderr, "portcat: %s\n%s", config.error().c_str(),
                 portcat::usage_text(argc > 0 ? argv[0] : "portcat").c_str());
    return 2;
  }

  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);

  return portcat::run_forwarder(*config, &g_stop_requested);
}
