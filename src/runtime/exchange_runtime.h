#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#include "common/lf_queue.h"
#include "common/types.h"
#include "common/virtual_clock.h"
#include "exchange/messages.h"
#include "front_clearing/front_clearing.h"
#include "market_data/snapshot_synthesizer.h"
#include "matching_engine/matching_engine.h"
#include "participant_simulator/participant_simulator.h"

namespace simex::runtime {

enum class ClockMode : std::uint8_t { REALTIME, MANUAL, REPLAY };
enum class RuntimeState : std::uint8_t { CREATED, STARTING, READY, STOPPING, STOPPED, FAILED };

struct SessionEvent final {
  simex::common::Nanos timestamp = 0;
  simex::common::TradingDayId trading_day = 0;
  simex::common::SessionPhase phase = simex::common::SessionPhase::CLOSED;
};

struct RolloverEvent final {
  simex::common::Nanos timestamp = 0;
  simex::common::TradingDayId trading_day = 0;
};

struct ExchangeRuntimeConfig final {
  simex::common::InstrumentConfig instrument;
  simex::common::PriceTicks reference_price = simex::common::INVALID_PRICE_TICKS;
  simex::common::TradingDayId trading_day = 0;
  simex::common::Nanos initial_time = 0;
  simex::common::SessionPhase initial_phase = simex::common::SessionPhase::CLOSED;
  std::vector<SessionEvent> sessions;
  std::vector<RolloverEvent> rollovers;
  ClockMode clock_mode = ClockMode::MANUAL;
  std::size_t queue_capacity = 4096;
  std::chrono::milliseconds realtime_poll{1};
  simex::participant::ParticipantSimulatorConfig participant_simulator;
  /// Optional externally visible client ID, used to reject an overlapping
  /// internal simulator ID range during initialization.
  simex::common::ClientId external_client_id = simex::common::INVALID_CLIENT_ID;
};

struct Command final {
  enum class Type : std::uint8_t { REQUEST, ADVANCE_TO, ADVANCE_BY, SNAPSHOT, STOP };
  union {
    simex::exchange::ClientRequest request{};
    simex::common::Nanos timestamp;
  };
  Type type = Type::REQUEST;

  static constexpr auto makeRequest(const simex::exchange::ClientRequest &req) noexcept -> Command {
    Command cmd;
    cmd.request = req;
    cmd.type = Type::REQUEST;
    return cmd;
  }

  static constexpr auto makeAdvance(Type advance_type, simex::common::Nanos ts) noexcept -> Command {
    Command cmd;
    cmd.timestamp = ts;
    cmd.type = advance_type;
    return cmd;
  }

  static constexpr auto makeSimple(Type simple_type) noexcept -> Command {
    Command cmd;
    cmd.type = simple_type;
    return cmd;
  }
};
static_assert(sizeof(Command) == 64);

class ExchangeRuntime final {
 public:
  explicit ExchangeRuntime(ExchangeRuntimeConfig config);
  ~ExchangeRuntime();

  ExchangeRuntime(const ExchangeRuntime &) = delete;
  auto operator=(const ExchangeRuntime &) -> ExchangeRuntime & = delete;

  /// Optional callback invoked on the runtime thread after publishing external
  /// responses so a sleeping transport gateway can wake immediately.
  /// Must be configured before `start()`.
  auto setResponseNotifier(std::function<void()> notifier) -> void {
    response_notifier_ = std::move(notifier);
  }

  auto start() -> bool;
  auto stop() -> void;
  auto submit(const simex::exchange::ClientRequest &request) -> bool;
  auto advanceTo(simex::common::Nanos timestamp) -> bool;
  auto advanceBy(simex::common::Nanos delta) -> bool;
  auto requestSnapshot() -> bool;
  [[nodiscard]] auto snapshot() const -> simex::exchange::Snapshot {
    std::lock_guard lock(snapshot_mutex_);
    return snapshot_synthesizer_.synthesize();
  }

  [[nodiscard]] auto ready() const noexcept -> bool { return state() == RuntimeState::READY; }
  [[nodiscard]] auto state() const noexcept -> RuntimeState {
    return state_.load(std::memory_order_acquire);
  }
  [[nodiscard]] auto responses() noexcept -> simex::exchange::ClientResponseQueue & {
    return responses_;
  }
  [[nodiscard]] auto updates() noexcept -> simex::exchange::MarketUpdateQueue & { return updates_; }
  [[nodiscard]] auto commands() noexcept -> simex::common::LFQueue<Command> & { return commands_; }
  [[nodiscard]] auto simulatorStats() const noexcept -> simex::participant::SimulatorStats {
    std::lock_guard lock(participant_mutex_);
    return participant_simulator_.stats();
  }

 private:
  auto run() -> void;
  auto initialize() -> bool;
  auto handle(const Command &command) -> bool;
  auto advanceClockTo(simex::common::Nanos timestamp) -> bool;
  auto drainEngineOutputs() -> void;
  auto advanceRealtime() -> bool;
  auto tickParticipantSimulator() -> bool;
  auto wakeIfSleeping() noexcept -> void;
  [[nodiscard]] auto isInternalClient(simex::common::ClientId client_id) const noexcept -> bool;

  ExchangeRuntimeConfig config_;
  bool simulator_enabled_ = false;
  simex::common::LFQueue<Command> commands_;
  simex::exchange::ClientResponseQueue responses_;
  simex::exchange::MarketUpdateQueue updates_;
  simex::exchange::ClientResponseQueue engine_responses_;
  simex::exchange::MarketUpdateQueue engine_updates_;
  simex::exchange::FrontClearing clearing_;
  simex::exchange::MatchingEngine matching_engine_;
  simex::common::VirtualClock clock_;
  simex::participant::ParticipantSimulator participant_simulator_;
  simex::exchange::SnapshotSynthesizer snapshot_synthesizer_;
  mutable std::mutex snapshot_mutex_;
  mutable std::mutex participant_mutex_;
  std::function<void()> response_notifier_;
  std::uint64_t market_sequence_ = 0;
  std::atomic<RuntimeState> state_{RuntimeState::CREATED};
  std::atomic<bool> stop_requested_{false};
  alignas(64) std::atomic<bool> sleeping_{false};
  std::mutex wake_mutex_;
  std::condition_variable wake_cv_;
  bool wake_signaled_ = false;
  std::jthread thread_;
  std::chrono::steady_clock::time_point realtime_origin_{};
  simex::common::Nanos current_time_ = 0;
};

}  // namespace simex::runtime
