#include <liburing.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "forwarder_internal.hpp"
#include "portcat/utils.hpp"
#include "socket_utils.hpp"

namespace portcat {
namespace {

using clock = std::chrono::steady_clock;

class scheduler;

enum class optional_feature {
  none,
  accept_poll_first,
  recvsend_poll_first,
};

struct uring_capabilities {
#if defined(IORING_ACCEPT_POLL_FIRST)
  bool accept_poll_first{true};
#else
  bool accept_poll_first{false};
#endif
#if defined(IORING_RECVSEND_POLL_FIRST)
  bool recvsend_poll_first{true};
#else
  bool recvsend_poll_first{false};
#endif
};

[[nodiscard]] bool optional_feature_unsupported(int result) noexcept {
  return result == -EINVAL || result == -EOPNOTSUPP || result == -ENOSYS;
}

class task {
 public:
  struct promise_type {
    bool done{false};
    std::exception_ptr exception;

    [[nodiscard]] task get_return_object() noexcept {
      return task(std::coroutine_handle<promise_type>::from_promise(*this));
    }

    [[nodiscard]] std::suspend_always initial_suspend() const noexcept { return {}; }

    struct final_awaiter {
      [[nodiscard]] bool await_ready() const noexcept { return false; }
      void await_suspend(std::coroutine_handle<promise_type> handle) const noexcept {
        handle.promise().done = true;
      }
      void await_resume() const noexcept {}
    };

    [[nodiscard]] final_awaiter final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() noexcept { exception = std::current_exception(); }
  };

  using handle = std::coroutine_handle<promise_type>;

  explicit task(handle h) noexcept : handle_(h) {}
  task(const task&) = delete;
  task& operator=(const task&) = delete;
  task(task&& other) noexcept : handle_(other.release()) {}
  task& operator=(task&& other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }
  ~task() { reset(); }

  [[nodiscard]] handle release() noexcept {
    const auto h = handle_;
    handle_ = {};
    return h;
  }

 private:
  void reset(handle h = {}) noexcept {
    if (handle_) {
      handle_.destroy();
    }
    handle_ = h;
  }

  handle handle_;
};

class bool_task {
 public:
  struct promise_type {
    bool result{false};
    std::exception_ptr exception;
    std::coroutine_handle<> continuation{};

    [[nodiscard]] bool_task get_return_object() noexcept {
      return bool_task(std::coroutine_handle<promise_type>::from_promise(*this));
    }

    [[nodiscard]] std::suspend_always initial_suspend() const noexcept { return {}; }

    struct final_awaiter {
      [[nodiscard]] bool await_ready() const noexcept { return false; }
      [[nodiscard]] std::coroutine_handle<> await_suspend(
          std::coroutine_handle<promise_type> h) const noexcept {
        if (h.promise().continuation) {
          return h.promise().continuation;
        }
        return std::noop_coroutine();
      }
      void await_resume() const noexcept {}
    };

    [[nodiscard]] final_awaiter final_suspend() const noexcept { return {}; }
    void return_value(bool value) noexcept { result = value; }
    void unhandled_exception() noexcept { exception = std::current_exception(); }
  };

  using handle = std::coroutine_handle<promise_type>;

  explicit bool_task(handle h) noexcept : handle_(h) {}
  bool_task(const bool_task&) = delete;
  bool_task& operator=(const bool_task&) = delete;
  bool_task(bool_task&& other) noexcept : handle_(other.release()) {}
  bool_task& operator=(bool_task&& other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }
  ~bool_task() { reset(); }

  [[nodiscard]] bool await_ready() const noexcept { return false; }

  [[nodiscard]] std::coroutine_handle<> await_suspend(
      std::coroutine_handle<> continuation) noexcept {
    handle_.promise().continuation = continuation;
    return handle_;
  }

  [[nodiscard]] bool await_resume() {
    if (handle_.promise().exception) {
      std::rethrow_exception(handle_.promise().exception);
    }
    const bool res = handle_.promise().result;
    reset();
    return res;
  }

 private:
  [[nodiscard]] handle release() noexcept {
    const auto h = handle_;
    handle_ = {};
    return h;
  }

  void reset(handle h = {}) noexcept {
    if (handle_) {
      handle_.destroy();
    }
    handle_ = h;
  }

  handle handle_;
};

class operation {
 public:
  explicit operation(scheduler& sched) noexcept : scheduler_(&sched) {}
  operation(const operation&) = delete;
  operation& operator=(const operation&) = delete;
  virtual ~operation() = default;

  [[nodiscard]] bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> continuation) noexcept;
  [[nodiscard]] int await_resume() const noexcept { return result_; }

  virtual void prepare(io_uring_sqe* sqe) noexcept = 0;
  virtual void complete(int result);
  [[nodiscard]] virtual bool supports_feature_retry() const noexcept { return true; }
  void begin_submit() noexcept { optional_feature_used_ = optional_feature::none; }

  [[nodiscard]] optional_feature feature_used() const noexcept { return optional_feature_used_; }

 protected:
  void mark_optional_feature_used(optional_feature feature) noexcept {
    optional_feature_used_ = feature;
  }

 public:
  int result_{0};
  scheduler* scheduler_{};
  std::coroutine_handle<> continuation_{};
  bool cancel_request_{false};

 private:
  optional_feature optional_feature_used_{optional_feature::none};
};

class accept_operation final : public operation {
 public:
  accept_operation(scheduler& sched, int fd, sockaddr* address, socklen_t* address_length,
                   int flags) noexcept
      : operation(sched),
        fd_(fd),
        address_(address),
        address_length_(address_length),
        flags_(flags) {}

  void prepare(io_uring_sqe* sqe) noexcept override;

 private:
  int fd_;
  sockaddr* address_;
  socklen_t* address_length_;
  int flags_;
};

class connect_operation final : public operation {
 public:
  connect_operation(scheduler& sched, int fd, const sockaddr* address, socklen_t length) noexcept
      : operation(sched), fd_(fd), address_(address), length_(length) {}

  void prepare(io_uring_sqe* sqe) noexcept override {
    io_uring_prep_connect(sqe, fd_, address_, length_);
  }

 private:
  int fd_;
  const sockaddr* address_;
  socklen_t length_;
};

class recv_operation final : public operation {
 public:
  recv_operation(scheduler& sched, int fd, void* buffer, std::size_t length, int flags) noexcept
      : operation(sched), fd_(fd), buffer_(buffer), length_(length), flags_(flags) {}

  void prepare(io_uring_sqe* sqe) noexcept override;

 private:
  int fd_;
  void* buffer_;
  std::size_t length_;
  int flags_;
};

class send_operation final : public operation {
 public:
  send_operation(scheduler& sched, int fd, const void* buffer, std::size_t length,
                 int flags) noexcept
      : operation(sched), fd_(fd), buffer_(buffer), length_(length), flags_(flags) {}

  void prepare(io_uring_sqe* sqe) noexcept override;

 private:
  int fd_;
  const void* buffer_;
  std::size_t length_;
  int flags_;
};

enum class relay_phase : std::uint8_t {
  recv,
  send,
};

class linked_recv_send_operation final : public operation {
 public:
  linked_recv_send_operation(scheduler& sched, int src_fd, int dst_fd, void* buffer,
                             std::size_t length, int recv_flags, int send_flags) noexcept
      : operation(sched),
        src_fd_(src_fd),
        dst_fd_(dst_fd),
        buffer_(buffer),
        length_(length),
        recv_flags_(recv_flags),
        send_flags_(send_flags) {}

  void prepare(io_uring_sqe* sqe) noexcept override {
    if (phase_ == relay_phase::recv) {
      io_uring_prep_recv(sqe, src_fd_, buffer_, length_, recv_flags_);
      return;
    }
    io_uring_prep_send(sqe, dst_fd_, buffer_, send_length_, send_flags_);
  }

  [[nodiscard]] bool submit_recv() noexcept;

  [[nodiscard]] std::size_t recv_bytes() const noexcept { return recv_bytes_; }

  void complete(int result) override;

 private:
  int src_fd_;
  int dst_fd_;
  void* buffer_;
  std::size_t length_;
  int recv_flags_;
  int send_flags_;
  relay_phase phase_{relay_phase::recv};
  std::size_t send_length_{0};
  bool finished_{false};
  std::size_t recv_bytes_{0};
};

class linked_recv_send_awaitable {
 public:
  linked_recv_send_awaitable(scheduler& sched, int src_fd, int dst_fd, void* buffer,
                             std::size_t length, int recv_flags, int send_flags) noexcept
      : op_(sched, src_fd, dst_fd, buffer, length, recv_flags, send_flags) {}

  [[nodiscard]] bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> continuation) noexcept {
    op_.continuation_ = continuation;
    return op_.submit_recv();
  }

  [[nodiscard]] int await_resume() const noexcept { return op_.result_; }

  [[nodiscard]] std::size_t recv_bytes() const noexcept { return op_.recv_bytes(); }

 private:
  linked_recv_send_operation op_;
};

class poll_operation final : public operation {
 public:
  poll_operation(scheduler& sched, int fd, short mask) noexcept
      : operation(sched), fd_(fd), mask_(mask) {}

  void prepare(io_uring_sqe* sqe) noexcept override { io_uring_prep_poll_add(sqe, fd_, mask_); }

 private:
  int fd_;
  short mask_;
};

class timeout_operation final : public operation {
 public:
  timeout_operation(scheduler& sched, std::uint32_t milliseconds) noexcept
      : operation(sched),
        timeout_{.tv_sec = static_cast<__kernel_time64_t>(milliseconds / 1000U),
                 .tv_nsec = static_cast<long>((milliseconds % 1000U) * 1000000UL)} {}

  void prepare(io_uring_sqe* sqe) noexcept override { io_uring_prep_timeout(sqe, &timeout_, 0, 0); }

 private:
  __kernel_timespec timeout_{};
};

class cancel_operation final : public operation {
 public:
  cancel_operation(scheduler& sched, operation* target) noexcept
      : operation(sched), target_(target) {
    cancel_request_ = true;
  }

  void prepare(io_uring_sqe* sqe) noexcept override { io_uring_prep_cancel(sqe, target_, 0); }

  void complete(int) override { delete this; }

 private:
  operation* target_;
};

class scheduler {
 public:
  explicit scheduler(logger& lgr) : logger_(lgr) {}

  scheduler(const scheduler&) = delete;
  scheduler& operator=(const scheduler&) = delete;

  ~scheduler() {
    destroy_tasks();
    if (ring_ready_) {
      io_uring_queue_exit(&ring_);
    }
  }

  [[nodiscard]] bool init(unsigned entries) {
    const int result = io_uring_queue_init(entries, &ring_, 0);
    if (result < 0) {
      std::fprintf(stderr, "portcat: io_uring_queue_init failed: %s\n",
                   errno_message(-result).c_str());
      failed_ = true;
      return false;
    }
    ring_ready_ = true;
    return true;
  }

  void spawn(task tsk) {
    auto h = tsk.release();
    tasks_.push_back(h);
    h.resume();
    sweep_tasks();
  }

  [[nodiscard]] bool submit(operation& op) noexcept {
    if (stopping_) {
      op.result_ = -ECANCELED;
      return false;
    }

    io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      if (!submit_pending()) {
        op.result_ = -EIO;
        return false;
      }
      sqe = io_uring_get_sqe(&ring_);
    }

    if (sqe == nullptr) {
      std::fprintf(stderr, "portcat: io_uring SQE queue is full\n");
      op.result_ = -EBUSY;
      failed_ = true;
      return false;
    }

    op.begin_submit();
    op.prepare(sqe);
    sqe->user_data = reinterpret_cast<std::uint64_t>(&op);
    active_operations_.insert(&op);
    ++pending_submissions_;
    return true;
  }

  [[nodiscard]] bool run_once(std::uint32_t timeout_ms) {
    if (!submit_pending()) {
      return false;
    }

    io_uring_cqe* cqe = nullptr;
    __kernel_timespec timeout{.tv_sec = static_cast<__kernel_time64_t>(timeout_ms / 1000U),
                              .tv_nsec = static_cast<long>((timeout_ms % 1000U) * 1000000UL)};
    const int wait_result = io_uring_wait_cqe_timeout(&ring_, &cqe, &timeout);
    if (wait_result == -ETIME || wait_result == -EINTR) {
      sweep_tasks();
      return true;
    }
    if (wait_result < 0) {
      std::fprintf(stderr, "portcat: io_uring_wait_cqe failed: %s\n",
                   errno_message(-wait_result).c_str());
      failed_ = true;
      return false;
    }

    process_cqe(cqe);
    io_uring_cqe_seen(&ring_, cqe);

    while (io_uring_peek_cqe(&ring_, &cqe) == 0 && cqe != nullptr) {
      process_cqe(cqe);
      io_uring_cqe_seen(&ring_, cqe);
    }

    sweep_tasks();
    return !failed_;
  }

  void request_stop() noexcept { stopping_ = true; }

  void cancel_all() {
    if (active_operations_.empty()) {
      return;
    }

    std::vector<operation*> ops(active_operations_.begin(), active_operations_.end());
    for (operation* op : ops) {
      submit_cancel(op);
    }
    (void)submit_pending();
  }

  void drain_shutdown() {
    for (int i = 0; i < 200 && (!active_operations_.empty() || has_live_tasks()); ++i) {
      cancel_all();
      (void)run_once(20);
    }
    destroy_tasks();
  }

  [[nodiscard]] accept_operation accept(int fd, sockaddr* address, socklen_t* address_length,
                                        int flags) noexcept {
    return accept_operation(*this, fd, address, address_length, flags);
  }

  [[nodiscard]] connect_operation connect(int fd, const sockaddr* address,
                                          socklen_t length) noexcept {
    return connect_operation(*this, fd, address, length);
  }

  [[nodiscard]] recv_operation recv(int fd, void* buffer, std::size_t length, int flags) noexcept {
    return recv_operation(*this, fd, buffer, length, flags);
  }

  [[nodiscard]] send_operation send(int fd, const void* buffer, std::size_t length,
                                    int flags) noexcept {
    return send_operation(*this, fd, buffer, length, flags);
  }

  [[nodiscard]] linked_recv_send_awaitable linked_recv_send(int src_fd, int dst_fd, void* buffer,
                                                            std::size_t length, int recv_flags,
                                                            int send_flags) noexcept {
    return linked_recv_send_awaitable(*this, src_fd, dst_fd, buffer, length, recv_flags,
                                      send_flags);
  }

  [[nodiscard]] poll_operation poll(int fd, short mask) noexcept {
    return poll_operation(*this, fd, mask);
  }

  [[nodiscard]] timeout_operation timeout(std::uint32_t milliseconds) noexcept {
    return timeout_operation(*this, milliseconds);
  }

  [[nodiscard]] bool accept_poll_first_enabled() const noexcept {
    return capabilities_.accept_poll_first;
  }

  [[nodiscard]] bool recvsend_poll_first_enabled() const noexcept {
    return capabilities_.recvsend_poll_first;
  }

  void disable_optional_feature(optional_feature feature, int result) {
    bool disabled = false;
    switch (feature) {
      case optional_feature::accept_poll_first:
        disabled = capabilities_.accept_poll_first;
        capabilities_.accept_poll_first = false;
        break;
      case optional_feature::recvsend_poll_first:
        disabled = capabilities_.recvsend_poll_first;
        capabilities_.recvsend_poll_first = false;
        break;
      case optional_feature::none:
        break;
    }

    if (disabled) {
      logger_.log(log_level::debug, "disabled io_uring optional feature " +
                                        std::string(enum_name(feature)) +
                                        " after kernel returned " + errno_message(-result));
    }
  }

  [[nodiscard]] bool stopping() const noexcept { return stopping_; }
  [[nodiscard]] bool failed() const noexcept { return failed_; }
  [[nodiscard]] bool has_live_tasks() const noexcept { return !tasks_.empty(); }

 private:
  [[nodiscard]] bool submit_pending() noexcept {
    if (pending_submissions_ == 0) {
      return true;
    }
    const int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      std::fprintf(stderr, "portcat: io_uring_submit failed: %s\n",
                   errno_message(-submitted).c_str());
      failed_ = true;
      return false;
    }
    pending_submissions_ -= std::min(pending_submissions_, submitted);
    return true;
  }

  void submit_cancel(operation* target) {
    io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      if (!submit_pending()) {
        return;
      }
      sqe = io_uring_get_sqe(&ring_);
    }
    if (sqe == nullptr) {
      return;
    }

    auto* cancel = new cancel_operation(*this, target);
    cancel->prepare(sqe);
    sqe->user_data = reinterpret_cast<std::uint64_t>(cancel);
    ++pending_submissions_;
  }

  void process_cqe(const io_uring_cqe* cqe) {
    auto* op = reinterpret_cast<operation*>(cqe->user_data);
    if (op == nullptr) {
      return;
    }

    if (op->cancel_request_) {
      op->complete(cqe->res);
      return;
    }

    const optional_feature feat = op->feature_used();
    if (feat != optional_feature::none && optional_feature_unsupported(cqe->res) &&
        op->supports_feature_retry()) {
      disable_optional_feature(feat, cqe->res);
      if (submit(*op)) {
        return;
      }
      op->complete(op->result_);
      return;
    }

    active_operations_.erase(op);
    op->complete(cqe->res);
  }

  void sweep_tasks() {
    for (auto it = tasks_.begin(); it != tasks_.end();) {
      auto h = *it;
      if (!h.promise().done) {
        ++it;
        continue;
      }

      if (h.promise().exception) {
        try {
          std::rethrow_exception(h.promise().exception);
        } catch (const std::exception& err) {
          logger_.log(log_level::error, std::string("io_uring coroutine failed: ") + err.what());
        } catch (...) {
          logger_.log(log_level::error, "io_uring coroutine failed with an unknown exception");
        }
        failed_ = true;
      }

      h.destroy();
      it = tasks_.erase(it);
    }
  }

  void destroy_tasks() noexcept {
    for (auto h : tasks_) {
      if (h) {
        h.destroy();
      }
    }
    tasks_.clear();
  }

  logger& logger_;
  io_uring ring_{};
  bool ring_ready_{false};
  bool stopping_{false};
  bool failed_{false};
  int pending_submissions_{0};
  uring_capabilities capabilities_{};
  std::unordered_set<operation*> active_operations_;
  std::list<task::handle> tasks_;
};

void accept_operation::prepare(io_uring_sqe* sqe) noexcept {
  io_uring_prep_accept(sqe, fd_, address_, address_length_, flags_);
#if defined(IORING_ACCEPT_POLL_FIRST)
  if (scheduler_->accept_poll_first_enabled()) {
    sqe->ioprio |= IORING_ACCEPT_POLL_FIRST;
    mark_optional_feature_used(optional_feature::accept_poll_first);
  }
#endif
}

void recv_operation::prepare(io_uring_sqe* sqe) noexcept {
  io_uring_prep_recv(sqe, fd_, buffer_, length_, flags_);
#if defined(IORING_RECVSEND_POLL_FIRST)
  if (scheduler_->recvsend_poll_first_enabled()) {
    sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
    mark_optional_feature_used(optional_feature::recvsend_poll_first);
  }
#endif
}

void send_operation::prepare(io_uring_sqe* sqe) noexcept {
  io_uring_prep_send(sqe, fd_, buffer_, length_, flags_);
#if defined(IORING_RECVSEND_POLL_FIRST)
  if (scheduler_->recvsend_poll_first_enabled()) {
    sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
    mark_optional_feature_used(optional_feature::recvsend_poll_first);
  }
#endif
}

bool linked_recv_send_operation::submit_recv() noexcept {
  finished_ = false;
  recv_bytes_ = 0;
  phase_ = relay_phase::recv;
  return scheduler_->submit(*this);
}

void linked_recv_send_operation::complete(int result) {
  if (finished_) {
    return;
  }

  if (phase_ == relay_phase::recv) {
    if (result <= 0) {
      result_ = result;
      finished_ = true;
      operation::complete(result_);
      return;
    }

    recv_bytes_ = static_cast<std::size_t>(result);
    send_length_ = recv_bytes_;
    phase_ = relay_phase::send;
    if (!scheduler_->submit(*this)) {
      result_ = -EIO;
      finished_ = true;
      operation::complete(result_);
    }
    return;
  }

  finished_ = true;
  if (result < 0) {
    if (result == -EAGAIN && recv_bytes_ > 0) {
      result_ = -EAGAIN;
    } else {
      result_ = result;
    }
  } else if (static_cast<std::size_t>(result) < recv_bytes_) {
    result_ = static_cast<int>(result);
  } else {
    result_ = static_cast<int>(recv_bytes_);
  }
  operation::complete(result_);
}

bool operation::await_suspend(std::coroutine_handle<> continuation) noexcept {
  continuation_ = continuation;
  return scheduler_->submit(*this);
}

void operation::complete(int result) {
  result_ = result;
  continuation_.resume();
}

enum class pipe_direction {
  client_to_target,
  target_to_client,
};

struct conn_state {
  conn_state(std::size_t buffer_size, std::uint64_t connection_id)
      : buffer_size(buffer_size),
        created_at(clock::now()),
        last_activity(created_at),
        id(connection_id) {}

  fd_guard client;
  fd_guard target;
  std::size_t buffer_size{};
  bool connected{false};
  bool closing{false};
  bool client_write_shutdown{false};
  bool target_write_shutdown{false};
  int active_pipes{0};
  clock::time_point created_at;
  clock::time_point last_activity;
  std::uint64_t id{};
};

class uring_forwarder {
 public:
  uring_forwarder(const config& cfg, logger& lgr, const std::atomic_flag* stop_requested)
      : config_(cfg), logger_(lgr), stop_requested_(stop_requested), scheduler_(lgr) {}

  [[nodiscard]] int run() {
    if (!scheduler_.init(1024)) {
      return 1;
    }

    auto listener = create_listener(config_.listen, SOMAXCONN);
    if (!listener) {
      std::fprintf(stderr, "portcat: listen failed: %s\n", listener.error().message.c_str());
      return 1;
    }
    listener_fd_.reset(*listener);

    logger_.log(log_level::info, "io_uring coroutine backend listening on " +
                                     config_.listen.to_string() + " -> " +
                                     config_.target.to_string());

    scheduler_.spawn(accept_loop());
    if (config_.connect_timeout_ms != 0 || config_.idle_timeout_ms != 0) {
      scheduler_.spawn(housekeeping_loop());
    }

    while (!is_stop_requested() && !scheduler_.failed()) {
      if (!scheduler_.run_once(wait_timeout_ms())) {
        break;
      }
      sweep_closed();
    }

    scheduler_.request_stop();
    close_all();
    listener_fd_.reset();
    scheduler_.cancel_all();
    scheduler_.drain_shutdown();
    sweep_closed();

    return scheduler_.failed() ? 1 : 0;
  }

 private:
  [[nodiscard]] bool is_stop_requested() const noexcept {
    return stop_requested_ != nullptr && stop_requested_->test(std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint32_t wait_timeout_ms() const noexcept {
    if (config_.idle_timeout_ms != 0 || config_.connect_timeout_ms != 0) {
      return 100;
    }
    return 250;
  }

  task accept_loop() {
    while (!scheduler_.stopping()) {
      sockaddr_storage peer{};
      socklen_t peer_length = sizeof(peer);
      const int client_fd =
          co_await scheduler_.accept(listener_fd_.get(), reinterpret_cast<sockaddr*>(&peer),
                                     &peer_length, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (client_fd < 0) {
        if (client_fd == -EINTR || client_fd == -EAGAIN) {
          continue;
        }
        if (scheduler_.stopping() && (client_fd == -ECANCELED || client_fd == -EBADF)) {
          break;
        }
        logger_.log(log_level::error, "accept failed: " + errno_message(-client_fd));
        continue;
      }

      fd_guard client(client_fd);
      if (auto result = set_common_tcp_options(client.get()); !result.ok) {
        logger_.log(log_level::debug, "client TCP option failed: " + result.message);
        continue;
      }

      int target_fd = -1;
      if (auto result = create_target_socket(config_.target, target_fd); !result.ok) {
        logger_.log(log_level::error, "target socket failed: " + result.message);
        continue;
      }

      auto conn = std::make_shared<conn_state>(config_.buffer_size, next_connection_id_++);
      conn->client = std::move(client);
      conn->target.reset(target_fd);
      connections_.push_back(conn);
      scheduler_.spawn(handle_connection(conn));
    }
  }

  task handle_connection(std::shared_ptr<conn_state> conn) {
    logger_.log(log_level::debug, "accepted connection #" + std::to_string(conn->id));

    const auto* target = reinterpret_cast<const sockaddr*>(&config_.target.address);
    int result = co_await scheduler_.connect(conn->target.get(), target, config_.target.length);
    if (result == -EINPROGRESS) {
      const int poll_result =
          co_await scheduler_.poll(conn->target.get(), POLLOUT | POLLERR | POLLHUP);
      if (poll_result < 0) {
        result = poll_result;
      } else {
        int socket_error = 0;
        socklen_t len = sizeof(socket_error);
        if (getsockopt(conn->target.get(), SOL_SOCKET, SO_ERROR, &socket_error, &len) < 0) {
          result = -errno;
        } else {
          result = -socket_error;
        }
      }
    }

    if (result != 0) {
      if (!(scheduler_.stopping() && result == -ECANCELED)) {
        close_connection(*conn, "connect failed: " + errno_message(-result));
      }
      co_return;
    }

    conn->connected = true;
    conn->last_activity = clock::now();
    logger_.log(log_level::debug, "connected target for connection #" + std::to_string(conn->id));

    conn->active_pipes = 2;
    scheduler_.spawn(pipe(conn, pipe_direction::client_to_target));
    scheduler_.spawn(pipe(conn, pipe_direction::target_to_client));
  }

  task housekeeping_loop() {
    while (!scheduler_.stopping()) {
      const int result = co_await scheduler_.timeout(wait_timeout_ms());
      if (result == -ECANCELED) {
        co_return;
      }
      sweep_timeouts();
      sweep_closed();
    }
  }

  task pipe(std::shared_ptr<conn_state> conn, pipe_direction dir) {
    std::vector<char> buffer(conn->buffer_size);

    while (!scheduler_.stopping() && !conn->closing) {
      const int source_fd = source(*conn, dir);
      const int dest_fd = destination(*conn, dir);
      if (source_fd < 0 || dest_fd < 0) {
        break;
      }

      auto relay = scheduler_.linked_recv_send(source_fd, dest_fd, buffer.data(), buffer.size(), 0,
                                               MSG_NOSIGNAL);
      const int relay_result = co_await relay;
      if (relay_result > 0) {
        conn->last_activity = clock::now();
        const std::size_t received = relay.recv_bytes();
        if (received > static_cast<std::size_t>(relay_result) &&
            !co_await write_all(conn, dir, buffer.data() + relay_result,
                                received - static_cast<std::size_t>(relay_result))) {
          break;
        }
        continue;
      }

      if (relay_result == 0) {
        half_shutdown_destination(*conn, dir);
        break;
      }

      if (relay_result == -EAGAIN) {
        const std::size_t pending = relay.recv_bytes();
        if (pending > 0) {
          conn->last_activity = clock::now();
          if (!co_await write_all(conn, dir, buffer.data(), pending)) {
            break;
          }
          continue;
        }
        if (!co_await wait_readable(conn, dir)) {
          break;
        }
        continue;
      }

      if (relay_result == -EINTR) {
        if (!co_await wait_readable(conn, dir)) {
          break;
        }
        continue;
      }

      if (!(scheduler_.stopping() && relay_result == -ECANCELED)) {
        close_connection(*conn, "relay failed: " + errno_message(-relay_result));
      }
      break;
    }

    pipe_finished(*conn);
  }

  [[nodiscard]] bool_task write_all(std::shared_ptr<conn_state> conn, pipe_direction dir,
                                    const char* data, std::size_t length) {
    std::size_t offset = 0;
    while (!scheduler_.stopping() && !conn->closing && offset < length) {
      const int dest_fd = destination(*conn, dir);
      if (dest_fd < 0) {
        co_return false;
      }

      const int write_result =
          co_await scheduler_.send(dest_fd, data + offset, length - offset, MSG_NOSIGNAL);
      if (write_result > 0) {
        offset += static_cast<std::size_t>(write_result);
        conn->last_activity = clock::now();
        continue;
      }

      if (write_result == -EINTR || write_result == -EAGAIN) {
        if (!co_await wait_writable(conn, dir)) {
          co_return false;
        }
        continue;
      }

      if (!(scheduler_.stopping() && write_result == -ECANCELED)) {
        close_connection(*conn, "send failed: " + errno_message(-write_result));
      }
      co_return false;
    }

    co_return offset == length;
  }

  [[nodiscard]] bool_task wait_readable(std::shared_ptr<conn_state> conn, pipe_direction dir) {
    const int fd = source(*conn, dir);
    if (fd < 0) {
      co_return false;
    }
    const int result = co_await scheduler_.poll(fd, POLLIN | POLLERR | POLLHUP | POLLRDHUP);
    co_return result >= 0;
  }

  [[nodiscard]] bool_task wait_writable(std::shared_ptr<conn_state> conn, pipe_direction dir) {
    const int fd = destination(*conn, dir);
    if (fd < 0) {
      co_return false;
    }
    const int result = co_await scheduler_.poll(fd, POLLOUT | POLLERR | POLLHUP);
    co_return result >= 0;
  }

  [[nodiscard]] int source(conn_state& conn, pipe_direction dir) const noexcept {
    return dir == pipe_direction::client_to_target ? conn.client.get() : conn.target.get();
  }

  [[nodiscard]] int destination(conn_state& conn, pipe_direction dir) const noexcept {
    return dir == pipe_direction::client_to_target ? conn.target.get() : conn.client.get();
  }

  void half_shutdown_destination(conn_state& conn, pipe_direction dir) {
    if (dir == pipe_direction::client_to_target) {
      if (!conn.target_write_shutdown && conn.target) {
        shutdown(conn.target.get(), SHUT_WR);
        conn.target_write_shutdown = true;
      }
      return;
    }

    if (!conn.client_write_shutdown && conn.client) {
      shutdown(conn.client.get(), SHUT_WR);
      conn.client_write_shutdown = true;
    }
  }

  void pipe_finished(conn_state& conn) {
    if (conn.active_pipes > 0) {
      --conn.active_pipes;
    }
    if (conn.active_pipes == 0 && !conn.closing) {
      close_connection(conn, "connection complete");
    }
  }

  void close_connection(conn_state& conn, const std::string& reason) {
    if (conn.closing) {
      return;
    }
    logger_.log(log_level::debug, "closing connection #" + std::to_string(conn.id) + ": " + reason);
    conn.closing = true;
    conn.client.reset();
    conn.target.reset();
  }

  void close_all() {
    for (auto& conn : connections_) {
      close_connection(*conn, "shutdown");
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

      if (!conn->connected && config_.connect_timeout_ms != 0) {
        const auto age =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - conn->created_at);
        if (age.count() >= config_.connect_timeout_ms) {
          close_connection(*conn, "connect timeout");
          continue;
        }
      }

      if (conn->connected && config_.idle_timeout_ms != 0) {
        const auto idle =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - conn->last_activity);
        if (idle.count() >= config_.idle_timeout_ms) {
          close_connection(*conn, "idle timeout");
        }
      }
    }
  }

  void sweep_closed() {
    for (auto it = connections_.begin(); it != connections_.end();) {
      if ((*it)->closing && it->use_count() == 1) {
        it = connections_.erase(it);
      } else {
        ++it;
      }
    }
  }

  const config& config_;
  logger& logger_;
  const std::atomic_flag* stop_requested_{};
  scheduler scheduler_;
  fd_guard listener_fd_;
  std::list<std::shared_ptr<conn_state>> connections_;
  std::uint64_t next_connection_id_{1};
};

}  // namespace

bool uring_runtime_supported(std::string& error) {
  io_uring ring{};
  const int result = io_uring_queue_init(8, &ring, 0);
  if (result < 0) {
    error = errno_message(-result);
    return false;
  }
  io_uring_queue_exit(&ring);
  error.clear();
  return true;
}

int run_uring_forwarder(const config& cfg, logger& lgr, const std::atomic_flag* stop_requested) {
  uring_forwarder forwarder(cfg, lgr, stop_requested);
  return forwarder.run();
}

}  // namespace portcat
