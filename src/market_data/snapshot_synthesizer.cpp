#include "market_data/snapshot_synthesizer.h"

#include <algorithm>

namespace simex::exchange {

SnapshotSynthesizer::SnapshotSynthesizer() : index_(256) {
  slots_.reserve(256);
  free_slots_.reserve(256);
}

auto SnapshotSynthesizer::apply(const PublicMarketUpdate &update) -> void {
  last_incremental_sequence_ = update.sequence;
  const auto moid = update.update.market_order_id;
  switch (update.update.type) {
    case simex::common::MarketUpdateType::ADD: {
      const bool reused = !free_slots_.empty();
      if (!reused) {
        slots_.reserve(slots_.size() + 1U);
      }
      const std::uint32_t idx =
          reused ? free_slots_.back() : static_cast<std::uint32_t>(slots_.size());
      if (index_.tryInsert(moid, idx)) [[likely]] {
        if (reused) {
          free_slots_.pop_back();
          slots_[idx] = Slot{update, true};
        } else {
          slots_.push_back(Slot{update, true});
        }
        ++live_count_;
      } else if (auto *existing = index_.find(moid); existing != nullptr) {
        slots_[*existing].data = update;
      }
      break;
    }
    case simex::common::MarketUpdateType::MODIFY: {
      if (auto *existing = index_.find(moid); existing != nullptr) [[likely]] {
        auto &entry = slots_[*existing].data;
        entry = update;
        entry.update.qty = update.update.leaves_qty;
      }
      break;
    }
    case simex::common::MarketUpdateType::CANCEL: {
      std::uint32_t idx = kInvalidIdx;
      if (index_.eraseAndReturn(moid, &idx)) [[likely]] {
        slots_[idx].active = false;
        free_slots_.push_back(idx);
        --live_count_;
      }
      break;
    }
    case simex::common::MarketUpdateType::TRADE:
      break;
  }
}

auto SnapshotSynthesizer::synthesize() const -> Snapshot {
  Snapshot snapshot;
  snapshot.last_incremental_sequence = last_incremental_sequence_;
  snapshot.orders.reserve(live_count_);
  for (const auto &slot : slots_) {
    if (slot.active) {
      snapshot.orders.push_back(slot.data);
    }
  }
  std::sort(snapshot.orders.begin(), snapshot.orders.end(),
            [](const auto &left, const auto &right) {
              if (left.update.ticker_id != right.update.ticker_id) {
                return left.update.ticker_id < right.update.ticker_id;
              }
              if (left.update.side != right.update.side) {
                return left.update.side == simex::common::Side::SELL;
              }
              if (left.update.price_ticks != right.update.price_ticks) {
                return left.update.side == simex::common::Side::BUY
                           ? left.update.price_ticks > right.update.price_ticks
                           : left.update.price_ticks < right.update.price_ticks;
              }
              return left.update.market_order_id < right.update.market_order_id;
            });
  return snapshot;
}

}  // namespace simex::exchange
