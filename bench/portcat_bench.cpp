#include "test_support.hpp"

#include "portcat/config.hpp"
#include "portcat/forwarder.hpp"
#include "portcat/utils.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace test_support;

// ── Configuration ─────────────────────────────────────────────────────────────

struct bench_config {
  portcat::backend_kind backend{portcat::backend_kind::automatic};
  std::size_t bytes{0};
  double duration_s{5.0};
  double warmup_s{1.0};
  int latency_iterations{10000};
  int connection_iterations{2000};
  int small_packet_iterations{10000};
  std::vector<std::size_t> small_packet_sizes{64, 256, 1024};
  std::string json_path;
};

[[nodiscard]] bench_config parse_args(int argc, char** argv) {
  bench_config cfg;
  for (int i = 1; i < argc; ++i) {
    const std::string_view key(argv[i]);
    auto next = [&]() -> std::string_view {
      if (i + 1 >= argc) throw std::runtime_error("missing argument value");
      return argv[++i];
    };

    if (key == "--backend") {
      auto bk = portcat::string_to_enum<portcat::backend_kind>(next());
      if (!bk) throw std::runtime_error("--backend must be automatic, uring, or epoll");
      cfg.backend = *bk;
    } else if (key == "--bytes") {
      cfg.bytes = static_cast<std::size_t>(std::stoull(std::string(next())));
    } else if (key == "--duration") {
      cfg.duration_s = std::stod(std::string(next()));
      if (cfg.duration_s <= 0) throw std::runtime_error("--duration must be positive");
    } else if (key == "--warmup") {
      cfg.warmup_s = std::stod(std::string(next()));
      if (cfg.warmup_s < 0) throw std::runtime_error("--warmup must be non-negative");
    } else if (key == "--latency-iterations") {
      cfg.latency_iterations = std::stoi(std::string(next()));
    } else if (key == "--connection-iterations") {
      cfg.connection_iterations = std::stoi(std::string(next()));
    } else if (key == "--small-packet-iterations") {
      cfg.small_packet_iterations = std::stoi(std::string(next()));
    } else if (key == "--small-packet-sizes") {
      cfg.small_packet_sizes.clear();
      const auto list = std::string(next());
      std::size_t start = 0;
      while (start < list.size()) {
        const auto comma = list.find(',', start);
        const auto token =
            list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!token.empty())
          cfg.small_packet_sizes.push_back(static_cast<std::size_t>(std::stoull(token)));
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
      if (cfg.small_packet_sizes.empty())
        throw std::runtime_error("--small-packet-sizes must not be empty");
    } else if (key == "--json") {
      cfg.json_path = std::string(next());
    } else if (key == "--help") {
      std::puts(
          "usage: portcat_bench [--backend automatic|uring|epoll]\n"
          "       [--duration seconds] [--warmup seconds]\n"
          "       [--bytes n] [--latency-iterations n] [--connection-iterations n]\n"
          "       [--small-packet-iterations n] [--small-packet-sizes list]\n"
          "       [--json path]\n"
          "\n"
          "Throughput is measured for --duration seconds after --warmup (default 5s + 1s).\n"
          "Small-packet latency defaults to 64,256,1024 bytes ping-pong RTT.\n"
          "Pass --bytes to use a fixed transfer size instead (quick smoke test).");
      std::exit(0);
    } else {
      throw std::runtime_error("unknown argument: " + std::string(key));
    }
  }
  return cfg;
}

// ── Forwarder setup ───────────────────────────────────────────────────────────

portcat::config make_forwarder_config(std::uint16_t listen_port,
                                      std::uint16_t target_port,
                                      portcat::backend_kind backend) {
  auto listen = portcat::parse_endpoint("127.0.0.1:" + std::to_string(listen_port));
  auto target = portcat::parse_endpoint("127.0.0.1:" + std::to_string(target_port));
  if (!listen || !target) throw std::runtime_error("endpoint parse failed");
  portcat::config fwd_cfg;
  fwd_cfg.listen = std::move(*listen);
  fwd_cfg.target = std::move(*target);
  fwd_cfg.backend = backend;
  fwd_cfg.level = portcat::log_level::off;
  return fwd_cfg;
}

// ── Measurement helpers ───────────────────────────────────────────────────────

[[nodiscard]] double throughput_mib_bytes(std::uint16_t port, std::size_t bytes) {
  fd_guard fd = connect_retry(port);
  std::vector<char> out(64 * 1024);
  std::vector<char> in(out.size());
  for (std::size_t i = 0; i < out.size(); ++i)
    out[i] = static_cast<char>('A' + (i % 26));

  const auto start = clock::now();
  std::size_t remaining = bytes;
  while (remaining > 0) {
    const std::size_t chunk = std::min<std::size_t>(remaining, out.size());
    send_all(fd.get(), out.data(), chunk);
    recv_exact(fd.get(), in.data(), chunk);
    remaining -= chunk;
  }
  const auto elapsed = std::chrono::duration<double>(clock::now() - start).count();
  return (static_cast<double>(bytes) / (1024.0 * 1024.0)) / elapsed;
}

[[nodiscard]] double throughput_mib_duration(std::uint16_t port,
                                              double warmup_s,
                                              double duration_s) {
  fd_guard fd = connect_retry(port);
  std::vector<char> out(64 * 1024);
  std::vector<char> in(out.size());
  for (std::size_t i = 0; i < out.size(); ++i)
    out[i] = static_cast<char>('A' + (i % 26));

  const auto pump = [&] {
    send_all(fd.get(), out.data(), out.size());
    recv_exact(fd.get(), in.data(), in.size());
  };

  const auto warmup_end = clock::now() + std::chrono::duration<double>(warmup_s);
  while (clock::now() < warmup_end) pump();

  std::size_t total_bytes = 0;
  const auto start = clock::now();
  const auto measure_end = start + std::chrono::duration<double>(duration_s);
  while (clock::now() < measure_end) {
    pump();
    total_bytes += out.size();
  }
  const auto elapsed = std::chrono::duration<double>(clock::now() - start).count();
  return (static_cast<double>(total_bytes) / (1024.0 * 1024.0)) / elapsed;
}

[[nodiscard]] double throughput_mib(std::uint16_t port, const bench_config& cfg) {
  if (cfg.bytes > 0) return throughput_mib_bytes(port, cfg.bytes);
  return throughput_mib_duration(port, cfg.warmup_s, cfg.duration_s);
}

[[nodiscard]] std::pair<double, double> percentile_latency_us(std::vector<double> samples) {
  if (samples.empty()) return {0.0, 0.0};
  std::sort(samples.begin(), samples.end());
  const auto p50 = samples[samples.size() / 2];
  const auto p99 = samples[(samples.size() * 99) / 100];
  return {p50, p99};
}

[[nodiscard]] std::pair<double, double> latency_us(std::uint16_t port,
                                                    std::size_t packet_size,
                                                    int iterations,
                                                    int warmup_iterations) {
  fd_guard fd = connect_retry(port);
  std::vector<char> out(packet_size, 'x');
  std::vector<char> in(packet_size);
  std::vector<double> samples;
  samples.reserve(static_cast<std::size_t>(iterations));

  for (int i = 0; i < warmup_iterations; ++i) {
    send_all(fd.get(), out.data(), out.size());
    recv_exact(fd.get(), in.data(), in.size());
  }
  for (int i = 0; i < iterations; ++i) {
    const auto start = clock::now();
    send_all(fd.get(), out.data(), out.size());
    recv_exact(fd.get(), in.data(), in.size());
    samples.push_back(
        std::chrono::duration<double, std::micro>(clock::now() - start).count());
  }
  return percentile_latency_us(std::move(samples));
}

struct small_packet_latency {
  std::size_t size{};
  double direct_p50_us{};
  double direct_p99_us{};
  double portcat_p50_us{};
  double portcat_p99_us{};
};

[[nodiscard]] std::vector<small_packet_latency> small_packet_latency_matrix(
    std::uint16_t echo_port, std::uint16_t listen_port, const bench_config& cfg) {
  const int warmup = std::min(1000, cfg.small_packet_iterations / 10);
  std::vector<small_packet_latency> results;
  results.reserve(cfg.small_packet_sizes.size());
  for (const std::size_t size : cfg.small_packet_sizes) {
    small_packet_latency row{.size = size};
    const auto [direct_p50, direct_p99] =
        latency_us(echo_port, size, cfg.small_packet_iterations, warmup);
    const auto [portcat_p50, portcat_p99] =
        latency_us(listen_port, size, cfg.small_packet_iterations, warmup);
    row.direct_p50_us  = direct_p50;
    row.direct_p99_us  = direct_p99;
    row.portcat_p50_us = portcat_p50;
    row.portcat_p99_us = portcat_p99;
    results.push_back(row);
  }
  return results;
}

[[nodiscard]] double connections_per_second(std::uint16_t port, int iterations) {
  const auto start = clock::now();
  for (int i = 0; i < iterations; ++i) {
    fd_guard fd = connect_retry(port);
    const char value = 'z';
    char received = 0;
    send_all(fd.get(), &value, 1);
    recv_exact(fd.get(), &received, 1);
  }
  const auto elapsed = std::chrono::duration<double>(clock::now() - start).count();
  return static_cast<double>(iterations) / elapsed;
}

[[nodiscard]] long rss_kib() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_maxrss;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const auto bench = parse_args(argc, argv);
    echo_server echo;

    const double direct_mib_s = throughput_mib(echo.port(), bench);

    const auto listen_port = free_tcp_port_v4();
    auto fwd_cfg = make_forwarder_config(listen_port, echo.port(), bench.backend);
    std::atomic_flag stop{};
    int forwarder_rc = -1;
    std::jthread forwarder([&] { forwarder_rc = portcat::run_forwarder(fwd_cfg, &stop); });

    connect_retry(listen_port).reset();

    const double portcat_mib_s = throughput_mib(listen_port, bench);
    const int latency_warmup = std::min(1000, bench.latency_iterations / 10);
    const auto [p50_us, p99_us] =
        latency_us(listen_port, 1024, bench.latency_iterations, latency_warmup);
    const auto small_packets = small_packet_latency_matrix(echo.port(), listen_port, bench);
    const double cps = connections_per_second(listen_port, bench.connection_iterations);
    const long rss = rss_kib();

    stop.test_and_set(std::memory_order_relaxed);
    forwarder.join();
    if (forwarder_rc != 0) throw std::runtime_error("forwarder exited with error");

    // ── Print results ─────────────────────────────────────────────────────────

    if (bench.bytes > 0) {
      std::printf("throughput mode:      fixed %zu bytes\n", bench.bytes);
    } else {
      std::printf("throughput mode:      %.1fs warmup + %.1fs measure\n",
                  bench.warmup_s, bench.duration_s);
    }
    std::printf("direct throughput:   %.2f MiB/s\n", direct_mib_s);
    std::printf("portcat throughput:  %.2f MiB/s\n", portcat_mib_s);
    std::printf("relative throughput: %.2f%%\n", (portcat_mib_s / direct_mib_s) * 100.0);
    std::printf("latency p50/p99 (1KiB): %.2f / %.2f us\n", p50_us, p99_us);
    std::printf("small-packet latency (ping-pong RTT, %d samples):\n",
                bench.small_packet_iterations);
    for (const auto& row : small_packets) {
      const double rel =
          row.direct_p50_us > 0.0 ? (row.portcat_p50_us / row.direct_p50_us) * 100.0 : 0.0;
      std::printf("  %4zub  direct %6.2f / %6.2f us  portcat %6.2f / %6.2f us  "
                  "relative p50 %.1f%%\n",
                  row.size, row.direct_p50_us, row.direct_p99_us,
                  row.portcat_p50_us, row.portcat_p99_us, rel);
    }
    std::printf("connections/s:       %.2f\n", cps);
    std::printf("rss max:             %ld KiB\n", rss);

    // ── JSON output ───────────────────────────────────────────────────────────

    if (!bench.json_path.empty()) {
      std::ofstream out(bench.json_path);
      out << "{\n"
          << "  \"backend\": \"" << portcat::enum_name<portcat::backend_kind>(bench.backend)
          << "\",\n"
          << "  \"throughput_bytes\": " << bench.bytes << ",\n"
          << "  \"throughput_warmup_s\": " << bench.warmup_s << ",\n"
          << "  \"throughput_duration_s\": " << bench.duration_s << ",\n"
          << "  \"direct_mib_s\": " << direct_mib_s << ",\n"
          << "  \"portcat_mib_s\": " << portcat_mib_s << ",\n"
          << "  \"relative_throughput_percent\": " << (portcat_mib_s / direct_mib_s) * 100.0
          << ",\n"
          << "  \"latency_p50_us\": " << p50_us << ",\n"
          << "  \"latency_p99_us\": " << p99_us << ",\n"
          << "  \"small_packet_latency\": [\n";
      for (std::size_t i = 0; i < small_packets.size(); ++i) {
        const auto& row = small_packets[i];
        out << "    {\n"
            << "      \"size\": " << row.size << ",\n"
            << "      \"direct_p50_us\": " << row.direct_p50_us << ",\n"
            << "      \"direct_p99_us\": " << row.direct_p99_us << ",\n"
            << "      \"portcat_p50_us\": " << row.portcat_p50_us << ",\n"
            << "      \"portcat_p99_us\": " << row.portcat_p99_us << "\n"
            << "    }" << (i + 1 < small_packets.size() ? "," : "") << "\n";
      }
      out << "  ],\n"
          << "  \"connections_per_second\": " << cps << ",\n"
          << "  \"rss_kib\": " << rss << "\n"
          << "}\n";
    }
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "portcat_bench: %s\n", error.what());
    return 1;
  }
}
