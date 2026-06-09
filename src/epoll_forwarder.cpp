#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "forwarder_internal.hpp"
#include "socket_utils.hpp"

namespace portcat {
namespace {

using clock = std::chrono::steady_clock;

enum class side_kind : std::uint8_t {
  listener,
  client,
  target,
};

class byte_buffer {
 public:
  explicit byte_buffer(std::size_t capacity) : storage_(capacity) {}

  [[nodiscard]] std::size_t pending() const noexcept { return write_pos_ - read_pos_; }
  [[nodiscard]] bool empty() const noexcept { return pending() == 0; }
  [[nodiscard]] char* write_ptr() noexcept {
    compact_if_needed();
    return storage_.data() + write_pos_;
  }
  [[nodiscard]] std::size_t write_capacity() noexcept {
    compact_if_needed();
    return storage_.size() - write_pos_;
  }
  [[nodiscard]] const char* read_ptr() const noexcept { return storage_.data() + read_pos_; }
  [[nodiscard]] std::size_t read_capacity() const noexcept { return pending(); }

  void commit(std::size_t bytes) noexcept { write_pos_ += bytes; }

  void consume(std::size_t bytes) noexcept {
    read_pos_ += bytes;
    if (read_pos_ == write_pos_) {
      read_pos_ = 0;
      write_pos_ = 0;
    }
  }

 private:
  void compact_if_needed() noexcept {
    if (write_pos_ < storage_.size() || read_pos_ == 0) {
      return;
    }
    const auto bytes = pending();
    std::memmove(storage_.data(), storage_.data() + read_pos_, bytes);
    read_pos_ = 0;
    write_pos_ = bytes;
  }

  std::vector<char> storage_;
  std::size_t read_pos_{0};
  std::size_t write_pos_{0};
};

struct conn_state {
  explicit conn_state(std::size_t buffer_size, std::uint64_t connection_id)
      : c2t(buffer_size), t2c(buffer_size), id(connection_id) {}

  int client_fd{-1};
  int target_fd{-1};
  bool target_connecting{false};
  bool client_read_eof{false};
  bool target_read_eof{false};
  bool client_write_shutdown{false};
  bool target_write_shutdown{false};
  bool closing{false};
  byte_buffer c2t;
  byte_buffer t2c;
  clock::time_point created_at{clock::now()};
  clock::time_point last_activity{created_at};
  std::uint64_t id{};
};

struct fd_ref {
  conn_state* conn{};
  side_kind side{side_kind::listener};
  std::uint64_t token{};
};

class epoll_forwarder {
 public:
  epoll_forwarder(const config& cfg, logger& lgr, const std::atomic_flag* stop_requested)
      : config_(cfg), logger_(lgr), stop_requested_(stop_requested) {}

  [[nodiscard]] int run() {
    auto listener = create_listener(config_.listen, SOMAXCONN);
    if (!listener) {
      std::fprintf(stderr, "portcat: listen failed: %s\n", listener.error().message.c_str());
      return 1;
    }
    listener_fd_.reset(*listener);

    epoll_fd_.reset(epoll_create1(EPOLL_CLOEXEC));
    if (!epoll_fd_) {
      const int error = errno;
      std::fprintf(stderr, "portcat: epoll_create1 failed: %s\n", errno_message(error).c_str());
      return 1;
    }

    if (!register_fd(listener_fd_.get(), nullptr, side_kind::listener, EPOLLIN)) {
      return 1;
    }

    logger_.log(log_level::info, "epoll backend listening on " + config_.listen.to_string() +
                                     " -> " + config_.target.to_string());

    std::array<epoll_event, 256> events{};
    while (!is_stop_requested()) {
      const int wait_ms = wait_timeout_ms();
      const int count =
          epoll_wait(epoll_fd_.get(), events.data(), static_cast<int>(events.size()), wait_ms);
      if (count < 0) {
        if (errno == EINTR) {
          continue;
        }
        const int error = errno;
        std::fprintf(stderr, "portcat: epoll_wait failed: %s\n", errno_message(error).c_str());
        return 1;
      }

      for (int i = 0; i < count; ++i) {
        handle_event(events[static_cast<std::size_t>(i)].data.u64,
                     events[static_cast<std::size_t>(i)].events);
      }

      sweep_timeouts();
      sweep_closed();
    }

    close_all();
    return 0;
  }

 private:
  [[nodiscard]] bool is_stop_requested() const noexcept {
    return stop_requested_ != nullptr && stop_requested_->test(std::memory_order_relaxed);
  }

  [[nodiscard]] int wait_timeout_ms() const noexcept {
    if (config_.connect_timeout_ms != 0 || config_.idle_timeout_ms != 0) {
      return 100;
    }
    return 250;
  }

  [[nodiscard]] bool register_fd(int fd, conn_state* conn, side_kind side, std::uint32_t events) {
    const std::uint64_t token = next_token_++;
    fd_refs_[fd] = fd_ref{.conn = conn, .side = side, .token = token};
    token_to_fd_[token] = fd;

    epoll_event event{};
    event.events = normalize_events(events);
    event.data.u64 = token;
    if (epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, fd, &event) < 0) {
      const int error = errno;
      std::fprintf(stderr, "portcat: epoll add failed: %s\n", errno_message(error).c_str());
      fd_refs_.erase(fd);
      token_to_fd_.erase(token);
      return false;
    }
    return true;
  }

  void unregister_fd(int fd) {
    if (fd < 0) {
      return;
    }
    if (auto it = fd_refs_.find(fd); it != fd_refs_.end()) {
      token_to_fd_.erase(it->second.token);
      fd_refs_.erase(it);
    }
    if (epoll_fd_) {
      epoll_ctl(epoll_fd_.get(), EPOLL_CTL_DEL, fd, nullptr);
    }
  }

  [[nodiscard]] std::uint32_t normalize_events(std::uint32_t events) const noexcept {
    return events | EPOLLERR | EPOLLHUP | EPOLLRDHUP;
  }

  void modify_fd(int fd, std::uint32_t events) {
    auto ref = fd_refs_.find(fd);
    if (ref == fd_refs_.end()) {
      return;
    }

    epoll_event event{};
    event.events = normalize_events(events);
    event.data.u64 = ref->second.token;
    if (epoll_ctl(epoll_fd_.get(), EPOLL_CTL_MOD, fd, &event) < 0) {
      const int error = errno;
      if (error != ENOENT && error != EBADF) {
        logger_.log(log_level::debug, "epoll mod failed: " + errno_message(error));
      }
    }
  }

  void handle_event(std::uint64_t token, std::uint32_t events) {
    const auto token_it = token_to_fd_.find(token);
    if (token_it == token_to_fd_.end()) {
      return;
    }

    const int fd = token_it->second;
    const auto ref_it = fd_refs_.find(fd);
    if (ref_it == fd_refs_.end() || ref_it->second.token != token) {
      return;
    }

    const fd_ref ref = ref_it->second;
    if (ref.side == side_kind::listener) {
      accept_loop();
      return;
    }

    conn_state* conn = ref.conn;
    if (conn == nullptr || conn->closing) {
      return;
    }

    if (ref.side == side_kind::target && conn->target_connecting) {
      if ((events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) != 0U && !finish_connect(*conn)) {
        return;
      }
      if (conn->target_connecting) {
        refresh_connection(*conn);
        return;
      }
    }

    if ((events & (EPOLLIN | EPOLLRDHUP)) != 0U) {
      read_from_side(*conn, ref.side);
      if (conn->closing) {
        return;
      }
      forward_after_read(*conn, ref.side);
      if (conn->closing) {
        return;
      }
    }

    if ((events & EPOLLOUT) != 0U) {
      write_to_side(*conn, ref.side);
      if (conn->closing) {
        return;
      }
    }

    if ((events & EPOLLERR) != 0U) {
      int socket_error = 0;
      socklen_t len = sizeof(socket_error);
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &len) == 0 && socket_error != 0) {
        close_connection(*conn, "socket error: " + errno_message(socket_error));
        return;
      }
    }

    complete_half_closes(*conn);
    if (!conn->closing) {
      refresh_connection(*conn);
    }
  }

  void accept_loop() {
    while (true) {
      sockaddr_storage peer{};
      socklen_t peer_len = sizeof(peer);
      const int client_fd = accept4(listener_fd_.get(), reinterpret_cast<sockaddr*>(&peer),
                                    &peer_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (client_fd < 0) {
        if (would_block(errno)) {
          return;
        }
        if (errno == EINTR) {
          continue;
        }
        logger_.log(log_level::error, "accept failed: " + errno_message(errno));
        return;
      }

      fd_guard client_guard(client_fd);
      if (auto result = set_common_tcp_options(client_fd); !result.ok) {
        logger_.log(log_level::debug, "client TCP option failed: " + result.message);
        continue;
      }

      int target_fd = -1;
      if (auto result = create_target_socket(config_.target, target_fd); !result.ok) {
        logger_.log(log_level::error, "target socket failed: " + result.message);
        continue;
      }
      fd_guard target_guard(target_fd);

      const auto* target = reinterpret_cast<const sockaddr*>(&config_.target.address);
      int connect_result = connect(target_fd, target, config_.target.length);
      bool connecting = false;
      if (connect_result == 0) {
        connecting = false;
      } else if (errno == EINPROGRESS) {
        connecting = true;
      } else {
        logger_.log(log_level::debug, "connect failed: " + errno_message(errno));
        continue;
      }

      auto conn = std::make_unique<conn_state>(config_.buffer_size, next_connection_id_++);
      conn->client_fd = client_guard.release();
      conn->target_fd = target_guard.release();
      conn->target_connecting = connecting;
      conn_state* raw = conn.get();
      connections_.push_back(std::move(conn));

      if (!register_fd(raw->client_fd, raw, side_kind::client, EPOLLIN)) {
        close_connection(*raw, "failed to register client fd");
        continue;
      }

      if (!register_fd(raw->target_fd, raw, side_kind::target, connecting ? EPOLLOUT : EPOLLIN)) {
        close_connection(*raw, "failed to register target fd");
        continue;
      }

      refresh_connection(*raw);
      logger_.log(log_level::debug, "accepted connection #" + std::to_string(raw->id));
    }
  }

  [[nodiscard]] bool finish_connect(conn_state& conn) {
    int socket_error = 0;
    socklen_t len = sizeof(socket_error);
    if (getsockopt(conn.target_fd, SOL_SOCKET, SO_ERROR, &socket_error, &len) < 0) {
      close_connection(conn, "getsockopt(SO_ERROR) failed: " + errno_message(errno));
      return false;
    }
    if (socket_error != 0) {
      close_connection(conn, "connect failed: " + errno_message(socket_error));
      return false;
    }
    conn.target_connecting = false;
    conn.last_activity = clock::now();
    logger_.log(log_level::debug, "connected target for connection #" + std::to_string(conn.id));
    return true;
  }

  void read_from_side(conn_state& conn, side_kind side) {
    if (side == side_kind::target && conn.target_connecting) {
      return;
    }

    const int fd = fd_for(conn, side);
    bool& read_eof = read_eof_for(conn, side);
    byte_buffer& outbound = outbound_buffer_for(conn, side);
    if (fd < 0 || read_eof) {
      return;
    }

    while (outbound.write_capacity() > 0) {
      const ssize_t bytes = recv(fd, outbound.write_ptr(), outbound.write_capacity(), 0);
      if (bytes > 0) {
        outbound.commit(static_cast<std::size_t>(bytes));
        conn.last_activity = clock::now();
        continue;
      }
      if (bytes == 0) {
        read_eof = true;
        conn.last_activity = clock::now();
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      if (would_block(errno)) {
        return;
      }
      close_connection(conn, "recv failed: " + errno_message(errno));
      return;
    }
  }

  void write_to_side(conn_state& conn, side_kind side) {
    if (side == side_kind::target && conn.target_connecting) {
      return;
    }

    const int fd = fd_for(conn, side);
    byte_buffer& inbound = inbound_buffer_for(conn, side);
    if (fd < 0) {
      return;
    }

    while (inbound.pending() > 0) {
      const ssize_t bytes = send(fd, inbound.read_ptr(), inbound.read_capacity(), MSG_NOSIGNAL);
      if (bytes > 0) {
        inbound.consume(static_cast<std::size_t>(bytes));
        conn.last_activity = clock::now();
        continue;
      }
      if (bytes == 0) {
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      if (would_block(errno)) {
        return;
      }
      close_connection(conn, "send failed: " + errno_message(errno));
      return;
    }
  }

  void complete_half_closes(conn_state& conn) {
    if (conn.client_read_eof && conn.c2t.empty() && !conn.target_write_shutdown &&
        conn.target_fd >= 0 && !conn.target_connecting) {
      shutdown(conn.target_fd, SHUT_WR);
      conn.target_write_shutdown = true;
    }

    if (conn.target_read_eof && conn.t2c.empty() && !conn.client_write_shutdown &&
        conn.client_fd >= 0) {
      shutdown(conn.client_fd, SHUT_WR);
      conn.client_write_shutdown = true;
    }

    const bool client_to_target_done = conn.client_read_eof && conn.c2t.empty();
    const bool target_to_client_done = conn.target_read_eof && conn.t2c.empty();
    if (client_to_target_done && target_to_client_done) {
      close_connection(conn, "connection complete");
    }
  }

  void refresh_connection(conn_state& conn) {
    if (conn.closing) {
      return;
    }
    refresh_side(conn, side_kind::client);
    refresh_side(conn, side_kind::target);
  }

  void refresh_side(conn_state& conn, side_kind side) {
    const int fd = fd_for(conn, side);
    if (fd < 0) {
      return;
    }

    std::uint32_t events = 0;
    if (side == side_kind::target && conn.target_connecting) {
      events |= EPOLLOUT;
    } else {
      const bool read_eof = read_eof_for(conn, side);
      byte_buffer& outbound = outbound_buffer_for(conn, side);
      byte_buffer& inbound = inbound_buffer_for(conn, side);
      if (!read_eof && outbound.write_capacity() > 0) {
        events |= EPOLLIN;
      }
      if (inbound.pending() > 0) {
        events |= EPOLLOUT;
      }
    }
    modify_fd(fd, events);
  }

  void close_connection(conn_state& conn, const std::string& reason) {
    if (conn.closing) {
      return;
    }
    logger_.log(log_level::debug, "closing connection #" + std::to_string(conn.id) + ": " + reason);
    conn.closing = true;

    if (conn.client_fd >= 0) {
      unregister_fd(conn.client_fd);
      ::close(conn.client_fd);
      conn.client_fd = -1;
    }
    if (conn.target_fd >= 0) {
      unregister_fd(conn.target_fd);
      ::close(conn.target_fd);
      conn.target_fd = -1;
    }
  }

  void sweep_timeouts() {
    if (config_.connect_timeout_ms == 0 && config_.idle_timeout_ms == 0) {
      return;
    }

    const auto now = clock::now();
    for (auto& conn : connections_) {
      if (conn->closing) {
        continue;
      }
      if (config_.connect_timeout_ms != 0 && conn->target_connecting) {
        const auto age =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - conn->created_at);
        if (age.count() > config_.connect_timeout_ms) {
          close_connection(*conn, "connect timeout");
          continue;
        }
      }
      if (config_.idle_timeout_ms != 0) {
        const auto idle =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - conn->last_activity);
        if (idle.count() > config_.idle_timeout_ms) {
          close_connection(*conn, "idle timeout");
        }
      }
    }
  }

  void sweep_closed() {
    for (auto it = connections_.begin(); it != connections_.end();) {
      if ((*it)->closing) {
        it = connections_.erase(it);
      } else {
        ++it;
      }
    }
  }

  void close_all() {
    for (auto& conn : connections_) {
      close_connection(*conn, "shutdown");
    }
    sweep_closed();
  }

  [[nodiscard]] static side_kind peer_side(side_kind side) noexcept {
    return side == side_kind::client ? side_kind::target : side_kind::client;
  }

  void forward_after_read(conn_state& conn, side_kind read_side) {
    if (read_side == side_kind::target && conn.target_connecting) {
      return;
    }
    write_to_side(conn, peer_side(read_side));
  }

  [[nodiscard]] int fd_for(conn_state& conn, side_kind side) const noexcept {
    return side == side_kind::client ? conn.client_fd : conn.target_fd;
  }

  [[nodiscard]] bool& read_eof_for(conn_state& conn, side_kind side) const noexcept {
    return side == side_kind::client ? conn.client_read_eof : conn.target_read_eof;
  }

  [[nodiscard]] byte_buffer& outbound_buffer_for(conn_state& conn, side_kind side) const noexcept {
    return side == side_kind::client ? conn.c2t : conn.t2c;
  }

  [[nodiscard]] byte_buffer& inbound_buffer_for(conn_state& conn, side_kind side) const noexcept {
    return side == side_kind::client ? conn.t2c : conn.c2t;
  }

  const config& config_;
  logger& logger_;
  const std::atomic_flag* stop_requested_{};
  fd_guard listener_fd_;
  fd_guard epoll_fd_;
  std::list<std::unique_ptr<conn_state>> connections_;
  std::unordered_map<int, fd_ref> fd_refs_;
  std::unordered_map<std::uint64_t, int> token_to_fd_;
  std::uint64_t next_token_{1};
  std::uint64_t next_connection_id_{1};
};

}  // namespace

int run_epoll_forwarder(const config& cfg, logger& lgr, const std::atomic_flag* stop_requested) {
  epoll_forwarder forwarder(cfg, lgr, stop_requested);
  return forwarder.run();
}

}  // namespace portcat
