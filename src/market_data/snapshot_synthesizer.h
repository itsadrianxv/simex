#pragma once

#include <cstdint>
#include <vector>

#include "common/flat_hash_map.h"
#include "market_data/market_data_publisher.h"

namespace simex::exchange {

struct Snapshot final {
  std::uint64_t last_incremental_sequence = 0;
  std::vector<PublicMarketUpdate> orders;
};

/// Maintains live public orders in a dense contiguous vector indexed by a
/// zero-tombstone FlatIntMap so steady-state ADD/MODIFY/CANCEL performs zero
/// heap allocations and snapshot synthesis scans sequential memory.
class SnapshotSynthesizer final {
 public:
  SnapshotSynthesizer();

  auto apply(const PublicMarketUpdate &update) -> void;
  [[nodiscard]] auto synthesize() const -> Snapshot;

 private:
  static constexpr std::uint32_t kInvalidIdx = ~std::uint32_t{0};

  struct Slot final {
    PublicMarketUpdate data{};
    bool active = false;
  };

  std::uint64_t last_incremental_sequence_ = 0;
  std::size_t live_count_ = 0;
  std::vector<Slot> slots_;
  std::vector<std::uint32_t> free_slots_;
  simex::common::FlatIntMap<simex::common::MarketOrderId, std::uint32_t, kInvalidIdx> index_;
};

}  // namespace simex::exchange
