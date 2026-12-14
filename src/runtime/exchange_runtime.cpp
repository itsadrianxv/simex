#include "runtime/exchange_runtime.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace simex::runtime {

ExchangeRuntime::ExchangeRuntime(ExchangeRuntimeConfig config)
    : config_(std::move(config)),
      simulator_enabled_(config_.participant_simulator.enabled),
      commands_(config_.queue_capacity),
      responses_(config_.queue_capacity),
      updates_(config_.queue_capacity),
      engine_responses_(std::max<std::size_t>(config_.queue_capacity, 256)),
      engine_updates_(std::max<std::size_t>(config_.queue_capacity, 256)),
      matching_engine_(config_.instrument, &clearing_, &engine_responses_, &engine_updates_),
      clock_(0, 0),
      participant_simulator_(config_.instrument, config_.participant_simulator,
                             config_.reference_price) {}

ExchangeRuntime::~ExchangeRuntime() { stop(); }

auto ExchangeRuntime::start() -> bool {
  RuntimeState expected = RuntimeState::CREATED;
  if (!state_.compare_exchange_strong(expected, RuntimeState::STARTING)) return false;
  stop_requested_.store(false, std::memory_order_release);
  thread_ = std::jthread([this] { run(); });
  while (state_.load(std::memory_order_acquire) == RuntimeState::STARTING) {
    std::this_thread::yield();
  }
  return ready();
}

auto ExchangeRuntime::wakeIfSleeping() noexcept -> void {
  // StoreLoad fence pairs with the fence in run() after sleeping_ = true so
  // the producer cannot miss sleeping_ while the consumer misses the command.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (!sleeping_.load(std::memory_order_relaxed)) [[likely]] {
    return;
  }
  {
    std::lock_guard lock(wake_mutex_);
    wake_signaled_ = true;
  }
  wake_cv_.notify_one();
}

auto ExchangeRuntime::stop() -> void {
  const auto current = state_.load(std::memory_order_acquire);
  if (current == RuntimeState::CREATED || current == RuntimeState::STOPPED) return;
  stop_requested_.store(true, std::memory_order_release);
  {
    std::lock_guard lock(wake_mutex_);
    wake_signaled_ = true;
  }
  wake_cv_.notify_one();
  if (thread_.joinable()) thread_.join();
  if (state() != RuntimeState::FAILED) state_.store(RuntimeState::STOPPED, std::memory_order_release);
}

auto ExchangeRuntime::submit(const simex::exchange::ClientRequest &request) -> bool {
  if (!ready()) [[unlikely]] {
    return false;
  }
  if (!commands_.tryPush(Command::makeRequest(request))) return false;
  wakeIfSleeping();
  return true;
}

auto ExchangeRuntime::advanceTo(simex::common::Nanos timestamp) -> bool {
  if (!ready() || config_.clock_mode == ClockMode::REALTIME) return false;
  if (!commands_.tryPush(Command::makeAdvance(Command::Type::ADVANCE_TO, timestamp))) return false;
  wakeIfSleeping();
  return true;
}

auto ExchangeRuntime::advanceBy(simex::common::Nanos delta) -> bool {
  if (!ready() || config_.clock_mode == ClockMode::REALTIME) return false;
  if (!commands_.tryPush(Command::makeAdvance(Command::Type::ADVANCE_BY, delta))) return false;
  wakeIfSleeping();
  return true;
}

auto ExchangeRuntime::requestSnapshot() -> bool {
  if (!ready()) return false;
  if (!commands_.tryPush(Command::makeSimple(Command::Type::SNAPSHOT))) return false;
  wakeIfSleeping();
  return true;
}

auto ExchangeRuntime::initialize() -> bool {
  if (simulator_enabled_ && config_.external_client_id != simex::common::INVALID_CLIENT_ID &&
      isInternalClient(config_.external_client_id)) {
    return false;
  }
  clock_.reset(config_.initial_time, config_.trading_day);
  current_time_ = config_.initial_time;
  if (!matching_engine_.setReferencePrice(config_.reference_price) ||
      !matching_engine_.setPhase(config_.initial_phase)) {
    return false;
  }
  if (simulator_enabled_ && !participant_simulator_.setReferencePrice(config_.reference_price)) {
    return false;
  }
  for (const auto &event : config_.sessions) {
    if (!clock_.scheduleSessionPhase(event.timestamp, event.trading_day, event.phase)) return false;
  }
  for (const auto &event : config_.rollovers) {
    if (!clock_.scheduleTradingDayRollover(event.timestamp, event.trading_day)) return false;
  }
  realtime_origin_ = std::chrono::steady_clock::now();
  return true;
}

auto ExchangeRuntime::advanceClockTo(simex::common::Nanos timestamp) -> bool {
  try {
    return clock_.advanceTo(timestamp, [this](const auto &event) {
      if (event.type == simex::common::VirtualClock::EventType::SESSION_PHASE) {
        if (!matching_engine_.setPhase(event.phase)) {
          throw std::logic_error("session phase transition failed");
        }
      } else if (!matching_engine_.onTradingDayRollover()) {
        throw std::logic_error("trading-day rollover failed");
      }
    });
  } catch (const std::logic_error &) {
    return false;
  }
}

auto ExchangeRuntime::handle(const Command &command) -> bool {
  switch (command.type) {
    case Command::Type::REQUEST: {
      if (config_.clock_mode == ClockMode::REALTIME) {
        auto request = command.request;
        if (!advanceRealtime()) return false;
        request.rx_time = current_time_;
        if (!matching_engine_.processClientRequest(request)) return false;
      } else {
        if (!matching_engine_.processClientRequest(command.request)) return false;
      }
      break;
    }
    case Command::Type::ADVANCE_TO:
      if (!advanceClockTo(command.timestamp)) return false;
      current_time_ = command.timestamp;
      break;
    case Command::Type::ADVANCE_BY:
      if (command.timestamp < 0 ||
          current_time_ > std::numeric_limits<simex::common::Nanos>::max() - command.timestamp ||
          !advanceClockTo(current_time_ + command.timestamp)) {
        return false;
      }
      current_time_ += command.timestamp;
      break;
    case Command::Type::SNAPSHOT:
      break;
    case Command::Type::STOP:
      return false;
  }
  return true;
}

auto ExchangeRuntime::advanceRealtime() -> bool {
  const auto elapsed = std::chrono::steady_clock::now() - realtime_origin_;
  const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
  current_time_ = config_.initial_time + nanos;
  return advanceClockTo(current_time_);
}

auto ExchangeRuntime::drainEngineOutputs() -> void {
  bool published_external_response = false;

  if (simulator_enabled_) {
    if (!engine_updates_.empty()) {
      std::lock_guard participant_lock(participant_mutex_);
      std::lock_guard snapshot_lock(snapshot_mutex_);
      engine_updates_.drainSingleThreaded([&](const simex::exchange::MarketUpdate &update) {
        participant_simulator_.onMarketUpdate(update);
        if (!updates_.tryPush(update)) {
          throw std::runtime_error("Runtime market queue overflow");
        }
        snapshot_synthesizer_.apply({++market_sequence_, update});
      });
    }
    if (!engine_responses_.empty()) {
      std::lock_guard lock(participant_mutex_);
      engine_responses_.drainSingleThreaded([&](const simex::exchange::ClientResponse &response) {
        if (isInternalClient(response.client_id)) {
          participant_simulator_.onResponse(response);
        } else {
          if (!responses_.tryPush(response)) {
            throw std::runtime_error("Runtime response queue overflow");
          }
          published_external_response = true;
        }
      });
    }
  } else {
    // Publish market updates and snapshot state before external responses so
    // consumers observing a response see consistent market-data state.
    const std::size_t update_count = engine_updates_.sizeSingleThreaded();
    if (update_count > 0) {
      std::lock_guard snapshot_lock(snapshot_mutex_);
      if (update_count <= updates_.capacity()) [[likely]] {
        if (!updates_.tryPushBatch(update_count, [&](std::size_t i) -> const auto & {
              const auto &update = engine_updates_.atSingleThreaded(i);
              snapshot_synthesizer_.apply({++market_sequence_, update});
              return update;
            })) {
          throw std::runtime_error("Runtime market queue overflow");
        }
        engine_updates_.clearSingleThreaded();
      } else {
        engine_updates_.drainSingleThreaded([&](const simex::exchange::MarketUpdate &update) {
          if (!updates_.tryPush(update)) {
            throw std::runtime_error("Runtime market queue overflow");
          }
          snapshot_synthesizer_.apply({++market_sequence_, update});
        });
      }
    }
    const std::size_t response_count = engine_responses_.sizeSingleThreaded();
    if (response_count > 0) {
      if (response_count <= responses_.capacity()) [[likely]] {
        if (!responses_.tryPushBatch(response_count, [&](std::size_t i) -> const auto & {
              return engine_responses_.atSingleThreaded(i);
            })) {
          throw std::runtime_error("Runtime response queue overflow");
        }
        engine_responses_.clearSingleThreaded();
        published_external_response = true;
      } else {
        engine_responses_.drainSingleThreaded([&](const simex::exchange::ClientResponse &response) {
          if (!responses_.tryPush(response)) {
            throw std::runtime_error("Runtime response queue overflow");
          }
          published_external_response = true;
        });
      }
    }
  }

  if (published_external_response && response_notifier_) {
    response_notifier_();
  }
}

auto ExchangeRuntime::tickParticipantSimulator() -> bool {
  if (!simulator_enabled_) return true;

  simex::participant::ParticipantSimulator::RequestList requests;
  {
    std::lock_guard lock(participant_mutex_);
    requests = participant_simulator_.tick(current_time_, matching_engine_.phase());
  }
  if (requests.empty()) return true;
  const std::size_t flush_watermark = std::max<std::size_t>(1U, config_.queue_capacity / 2U);
  for (const auto &request : requests) {
    if (!isInternalClient(request.client_id) || !matching_engine_.processClientRequest(request)) {
      return false;
    }
    if (engine_updates_.sizeSingleThreaded() >= flush_watermark ||
        engine_responses_.sizeSingleThreaded() >= flush_watermark) {
      drainEngineOutputs();
    }
  }
  drainEngineOutputs();
  return true;
}

auto ExchangeRuntime::isInternalClient(simex::common::ClientId client_id) const noexcept -> bool {
  if (!simulator_enabled_ || (config_.participant_simulator.market_maker_count == 0 &&
                              config_.participant_simulator.taker_count == 0)) {
    return false;
  }
  const auto first = static_cast<std::uint64_t>(config_.participant_simulator.client_id_start);
  const auto count = static_cast<std::uint64_t>(config_.participant_simulator.market_maker_count) +
                     static_cast<std::uint64_t>(config_.participant_simulator.taker_count);
  const auto last = first + count - 1;
  const auto value = static_cast<std::uint64_t>(client_id);
  return value >= first && value <= last;
}

auto ExchangeRuntime::run() -> void {
  try {
    if (!initialize()) {
      state_.store(RuntimeState::FAILED, std::memory_order_release);
      return;
    }
    state_.store(RuntimeState::READY, std::memory_order_release);

    // Only batch commands when external queues have ample headroom so small
    // queue_capacity configurations keep strict per-command draining.
    const std::size_t batch_limit =
        config_.queue_capacity < 64U
            ? 1U
            : std::min<std::size_t>(64U, config_.queue_capacity / 4U);
    const std::size_t flush_watermark = std::max<std::size_t>(1U, config_.queue_capacity / 2U);
    std::uint32_t idle_spins = 0;
    constexpr std::uint32_t kMaxIdleSpins = 4096;

    while (!stop_requested_.load(std::memory_order_relaxed)) {
      bool did_work = false;
      for (;;) {
        bool failed = false;
        const std::size_t processed =
            commands_.tryDrainBatch(batch_limit, [&](const Command &command) {
              if (!handle(command)) {
                failed = true;
                return false;
              }
              return engine_updates_.sizeSingleThreaded() < flush_watermark &&
                     engine_responses_.sizeSingleThreaded() < flush_watermark;
            });
        if (processed == 0) break;
        did_work = true;
        drainEngineOutputs();
        if (failed) {
          state_.store(RuntimeState::FAILED, std::memory_order_release);
          stop_requested_.store(true, std::memory_order_release);
          break;
        }
      }
      if (stop_requested_.load(std::memory_order_relaxed)) break;
      if (config_.clock_mode == ClockMode::REALTIME &&
          (did_work || (idle_spins & 63U) == 0)) {
        if (!advanceRealtime()) {
          state_.store(RuntimeState::FAILED, std::memory_order_release);
          break;
        }
        drainEngineOutputs();
      }
      if (simulator_enabled_) {
        if (!tickParticipantSimulator()) {
          state_.store(RuntimeState::FAILED, std::memory_order_release);
          break;
        }
      }
      if (did_work) {
        idle_spins = 0;
      } else if (idle_spins < kMaxIdleSpins) {
        ++idle_spins;
        simex::common::cpuRelax();
      } else {
        // Dekker barrier: publish sleeping_ = true and issue a full fence before
        // re-checking commands_ so no concurrent submit() wakeup can be lost.
        sleeping_.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!commands_.empty() || stop_requested_.load(std::memory_order_acquire)) {
          sleeping_.store(false, std::memory_order_release);
          idle_spins = 0;
          continue;
        }
        {
          std::unique_lock lock(wake_mutex_);
          wake_cv_.wait_for(lock, config_.realtime_poll, [this] {
            return wake_signaled_ || !commands_.empty() ||
                   stop_requested_.load(std::memory_order_acquire);
          });
          wake_signaled_ = false;
        }
        sleeping_.store(false, std::memory_order_release);
        idle_spins = 0;
      }
    }
    drainEngineOutputs();
  } catch (...) {
    state_.store(RuntimeState::FAILED, std::memory_order_release);
    stop_requested_.store(true, std::memory_order_release);
  }
}

}  // namespace simex::runtime
