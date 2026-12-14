#include "transport/tcp_order_gateway.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <chrono>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "transport/protocol.h"

namespace simex::transport {
namespace {
constexpr int kPollTimeoutMs = 10;
constexpr auto kResponseTimeout = std::chrono::seconds(5);
constexpr std::uint32_t kMaxIdleSpins = 1024;
constexpr std::uint32_t kSpinPollInterval = 64;

inline auto cpuRelax() noexcept -> void {
#if defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#else
  std::this_thread::yield();
#endif
}
}  // namespace

TcpOrderGateway::~TcpOrderGateway() { stop(); }

auto TcpOrderGateway::start(RequestHandler handler, ResponseSource source) -> bool {
  if (thread_.joinable()) return false;
  request_handler_ = std::move(handler);
  response_source_ = std::move(source);
  event_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (event_fd_ < 0) return false;
  if (!server_.start(endpoint_.port)) {
    ::close(event_fd_);
    event_fd_ = -1;
    return false;
  }
  // Level-triggered EPOLLIN guarantees no lost wakeups if a producer signals
  // concurrently with draining the eventfd counter.
  if (!server_.registerExternalFd(event_fd_, EPOLLIN, [this](std::uint32_t) {
        std::uint64_t value = 0;
        const auto count = ::read(event_fd_, &value, sizeof(value));
        (void)count;
        wake_pending_.store(false, std::memory_order_release);
      })) {
    server_.stop();
    ::close(event_fd_);
    event_fd_ = -1;
    return false;
  }
  server_.recv_callback_ = [this](TCPSocket *socket, simex::common::Nanos) { handleRecv(socket); };
  server_.accept_policy_ = [this](TCPSocket *socket) { return admitSession(socket); };
  server_.disconnect_callback_ = [this](TCPSocket *socket) { handleDisconnect(socket); };
  session_ = nullptr;
  session_seen_ = false;
  expected_sequence_ = 0;
  stopping_.store(false, std::memory_order_release);
  healthy_.store(true, std::memory_order_release);
  peer_closed_.store(false, std::memory_order_release);
  sleeping_.store(false, std::memory_order_release);
  wake_pending_.store(false, std::memory_order_release);
  event_fd_open_.store(true, std::memory_order_release);
  thread_ = std::jthread([this] { run(); });
  return true;
}

auto TcpOrderGateway::notifyResponseAvailable() noexcept -> void {
  // StoreLoad fence pairs with the fence after sleeping_ = true in run().
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (!sleeping_.load(std::memory_order_relaxed)) [[likely]] {
    return;
  }
  active_notifiers_.fetch_add(1, std::memory_order_seq_cst);
  if (event_fd_open_.load(std::memory_order_seq_cst) &&
      !wake_pending_.exchange(true, std::memory_order_acq_rel)) {
    const std::uint64_t wake = 1;
    const auto count = ::write(event_fd_, &wake, sizeof(wake));
    (void)count;
  }
  active_notifiers_.fetch_sub(1, std::memory_order_release);
}

auto TcpOrderGateway::stop() -> void {
  stopping_.store(true, std::memory_order_release);
  if (event_fd_ >= 0) {
    const std::uint64_t wake = 1;
    const auto wake_count = ::write(event_fd_, &wake, sizeof(wake));
    (void)wake_count;
  }
  if (thread_.joinable()) thread_.join();
  sleeping_.store(false, std::memory_order_seq_cst);
  event_fd_open_.store(false, std::memory_order_seq_cst);
  while (active_notifiers_.load(std::memory_order_acquire) != 0) {
    cpuRelax();
  }
  server_.stop();
  if (event_fd_ >= 0) {
    ::close(event_fd_);
    event_fd_ = -1;
  }
}

auto TcpOrderGateway::admitSession(TCPSocket *socket) -> bool {
  if (session_ != nullptr || session_seen_) return false;
  session_ = socket;
  session_seen_ = true;
  return true;
}

void TcpOrderGateway::handleRecv(TCPSocket *socket) {
  std::size_t consumed = 0;
  while (socket->inboundSize() - consumed >= sizeof(WireRequest)) {
    WireRequest request{};
    std::memcpy(&request, socket->inboundData() + consumed, sizeof(request));
    const bool valid = request.header.version == kProtocolVersion &&
                       request.header.reserved == 0 &&
                       request.header.kind == static_cast<std::uint8_t>(MessageKind::REQUEST) &&
                       request.header.payload_size == sizeof(request.request) &&
                       request.header.sequence == expected_sequence_ && request_handler_ &&
                       request_handler_(request.request, expected_sequence_);
    if (!valid) {
      healthy_.store(false);
      socket->markDead();
      return;
    }
    ++expected_sequence_;
    consumed += sizeof(request);
  }
  socket->consume(consumed);
}

void TcpOrderGateway::handleDisconnect(TCPSocket *socket) {
  if (socket != session_) return;
  session_ = nullptr;
  if (socket->peerClosed()) peer_closed_.store(true);
  healthy_.store(false);
}

void TcpOrderGateway::run() {
  bool tracking_stall = false;
  auto last_progress = std::chrono::steady_clock::time_point{};
  std::uint32_t idle_spins = kMaxIdleSpins;

  auto drainResponses = [&]() -> bool {
    if (session_ == nullptr || !response_source_) return false;
    bool queued_any = false;
    while (session_->outboundAvailable() >= sizeof(WireResponse)) {
      simex::exchange::ClientResponse response;
      std::uint64_t sequence = 0;
      if (!response_source_(&response, &sequence)) break;
      WireResponse output{};
      output.header.kind = static_cast<std::uint8_t>(MessageKind::RESPONSE);
      output.header.payload_size = sizeof(output.response);
      output.header.sequence = sequence;
      output.response = response;
      if (!session_->send(&output, sizeof(output))) {
        healthy_.store(false);
        return false;
      }
      queued_any = true;
    }
    return queued_any;
  };

  while (!stopping_.load(std::memory_order_relaxed) && healthy_.load(std::memory_order_relaxed)) {
    bool did_work = drainResponses();
    if (!healthy_.load(std::memory_order_relaxed)) break;

    const bool has_outbound = session_ != nullptr && session_->outboundPendingSize() > 0;
    const bool should_poll_now = did_work || has_outbound || session_ == nullptr ||
                                 (idle_spins % kSpinPollInterval) == 0;

    if (should_poll_now) {
      if (session_ != nullptr && (did_work || has_outbound || idle_spins < kMaxIdleSpins)) {
        if (!server_.poll(0)) {
          healthy_.store(false);
          break;
        }
      } else {
        // Dekker barrier: publish sleeping_ and issue a full fence before
        // checking response_source_ one final time so no wakeup can be lost.
        sleeping_.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (drainResponses()) {
          sleeping_.store(false, std::memory_order_release);
          did_work = true;
          idle_spins = 0;
        } else if (stopping_.load(std::memory_order_acquire) ||
                   !healthy_.load(std::memory_order_acquire)) {
          sleeping_.store(false, std::memory_order_release);
          break;
        } else {
          const int timeout_ms =
              (session_ != nullptr && session_->outboundPendingSize() > 0) ? 1 : kPollTimeoutMs;
          const bool ok = server_.poll(timeout_ms);
          sleeping_.store(false, std::memory_order_release);
          if (!ok) {
            healthy_.store(false);
            break;
          }
        }
      }
    }

    if (!healthy_.load(std::memory_order_relaxed)) break;

    // Drain any responses produced while polling before flushing the socket.
    if (drainResponses()) did_work = true;
    if (!healthy_.load(std::memory_order_relaxed)) break;

    if (session_ != nullptr) {
      server_.sendAndRecv();
      if (session_ != nullptr) {
        const auto round = session_->lastRound();
        if (round.read_any || round.sent_any) did_work = true;
        if (session_->outboundPendingSize() > 0) {
          const auto now = std::chrono::steady_clock::now();
          if (!tracking_stall || round.sent_any) {
            tracking_stall = true;
            last_progress = now;
          } else if (now - last_progress > kResponseTimeout) {
            healthy_.store(false);
            break;
          }
        } else {
          tracking_stall = false;
        }
      }
    }

    if (did_work) {
      idle_spins = 0;
    } else if (session_ != nullptr && idle_spins < kMaxIdleSpins) {
      ++idle_spins;
      cpuRelax();
    }
  }
}

}  // namespace simex::transport
