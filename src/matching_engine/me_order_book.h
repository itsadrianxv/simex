#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/flat_hash_map.h"
#include "common/mem_pool.h"
#include "exchange/messages.h"

namespace simex::exchange {

struct RestingOrder final {
  ClientRequest request;
  simex::common::MarketOrderId market_order_id = simex::common::INVALID_ORDER_ID;
  simex::common::Qty leaves_qty = 0;
  std::uint64_t arrival_index = 0;
};

struct PassiveFill final {
  RestingOrder order;
  simex::common::Qty fill_qty = 0;
  bool fully_filled = false;
};

struct MatchResult final {
  std::vector<PassiveFill> fills;
  simex::common::Qty leaves_qty = 0;
};

/// One instrument's price-time-priority resting order book.
///
/// Resting orders live in 64-byte cache-line-aligned MemPool slots linked by
/// 32-bit intrusive indices per price level, indexed by a 16-way SIMD
/// SwissTable map (`ClientOrderMap`), a lazy zero-tombstone `FlatIntMap`, and
/// two-level hardware bitsets (tzcnt/lzcnt) so steady-state add/cancel/match
/// executes in O(1) with zero heap allocation.
class MEOrderBook final {
 public:
  static constexpr std::uint32_t kInvalidIndex = simex::common::MemPool<int>::kInvalidIndex;

  explicit MEOrderBook(simex::common::InstrumentConfig config);

  auto setPriceBand(simex::common::PriceTicks lower_tick, simex::common::PriceTicks upper_tick)
      -> bool;
  [[nodiscard]] auto hasPriceBand() const noexcept -> bool { return has_price_band_; }

  auto add(const RestingOrder &order) -> bool;
  auto addOrder(const ClientRequest &request, simex::common::MarketOrderId market_order_id,
                simex::common::Qty leaves_qty, std::uint64_t arrival_index) -> bool;
  auto cancel(simex::common::ClientId client_id, simex::common::ClientOrderId client_order_id)
      -> std::optional<RestingOrder>;
  auto remove(simex::common::MarketOrderId market_order_id) -> std::optional<RestingOrder>;

  [[nodiscard]] auto contains(simex::common::ClientId client_id,
                              simex::common::ClientOrderId client_order_id) const noexcept -> bool;
  [[nodiscard]] auto availableQuantity(simex::common::Side aggressive_side,
                                       simex::common::OrderType order_type,
                                       simex::common::PriceTicks limit_price) const noexcept
      -> simex::common::Qty;
  auto match(simex::common::Side aggressive_side, simex::common::OrderType order_type,
             simex::common::PriceTicks limit_price, simex::common::Qty quantity) -> MatchResult;

  struct PassiveFillView final {
    simex::common::ClientId client_id = simex::common::INVALID_CLIENT_ID;
    simex::common::TickerId ticker_id = 0;
    simex::common::ClientOrderId client_order_id = simex::common::INVALID_ORDER_ID;
    simex::common::MarketOrderId market_order_id = simex::common::INVALID_ORDER_ID;
    simex::common::Side side = simex::common::Side::BUY;
    simex::common::PositionEffect position_effect = simex::common::PositionEffect::OPEN;
    simex::common::PriceTicks price_ticks = simex::common::INVALID_PRICE_TICKS;
    simex::common::Qty orig_qty = 0;
    simex::common::Qty remaining_after_fill = 0;
    simex::common::Qty fill_qty = 0;
    simex::common::Nanos rx_time = 0;
    bool fully_filled = false;
  };

  struct CanceledOrderView final {
    simex::common::ClientId client_id = simex::common::INVALID_CLIENT_ID;
    simex::common::TickerId ticker_id = 0;
    simex::common::ClientOrderId client_order_id = simex::common::INVALID_ORDER_ID;
    simex::common::MarketOrderId market_order_id = simex::common::INVALID_ORDER_ID;
    simex::common::Side side = simex::common::Side::BUY;
    simex::common::PositionEffect position_effect = simex::common::PositionEffect::OPEN;
    simex::common::PriceTicks price_ticks = simex::common::INVALID_PRICE_TICKS;
    simex::common::Qty orig_qty = 0;
    simex::common::Qty leaves_qty = 0;
    simex::common::Nanos rx_time = 0;
  };

  [[nodiscard]] auto empty() const noexcept -> bool { return live_count_ == 0; }

  /// O(1) check whether an incoming order can cross the best opposite resting price.
  [[nodiscard]] auto canCross(simex::common::Side side, simex::common::OrderType order_type,
                              simex::common::PriceTicks price_ticks) const noexcept -> bool {
    if (side == simex::common::Side::BUY) {
      if (best_ask_idx_ == kNoAsk) return false;
      return order_type == simex::common::OrderType::MARKET ||
             price_ticks >= lower_tick_ + static_cast<simex::common::PriceTicks>(best_ask_idx_);
    }
    if (best_bid_idx_ < 0) return false;
    return order_type == simex::common::OrderType::MARKET ||
           price_ticks <= lower_tick_ + static_cast<simex::common::PriceTicks>(best_bid_idx_);
  }

  auto prefetchOrder(simex::common::ClientId client_id,
                     simex::common::ClientOrderId client_order_id) const noexcept -> void {
    client_orders_.prefetch(client_id, client_order_id);
  }

  /// Cancel by client key without materializing a full 80-byte RestingOrder.
  template <typename OnCanceled>
  auto cancelWith(simex::common::ClientId client_id, simex::common::ClientOrderId client_order_id,
                  OnCanceled &&on_canceled) -> bool {
    std::uint32_t node_idx = kInvalidIndex;
    if (!client_orders_.eraseAndReturn(client_id, client_order_id, &node_idx)) [[unlikely]] {
      return false;
    }
    auto *node = orders_pool_.atIndex(node_idx);
    const auto level_idx = static_cast<std::uint32_t>(node->price_ticks - lower_tick_);
    auto &level = levels_[level_idx];
    const bool is_buy = node->side == simex::common::Side::BUY;

    simex::common::TickerId ticker_id = 0;
    if (!rare_meta_.empty()) [[unlikely]] {
      if (const auto it = rare_meta_.find(node_idx); it != rare_meta_.end()) {
        ticker_id = it->second.ticker_id;
        rare_meta_.erase(it);
      }
    }

    const CanceledOrderView view{node->client_id,      ticker_id,
                                 node->client_order_id, node->market_order_id,
                                 node->side,           node->position_effect,
                                 node->price_ticks,    node->orig_qty,
                                 node->leaves_qty,     node->rx_time};

    if (node->prev_idx != kInvalidIndex) {
      orders_pool_.atIndex(node->prev_idx)->next_idx = node->next_idx;
    } else {
      level.head = node->next_idx;
    }
    if (node->next_idx != kInvalidIndex) {
      orders_pool_.atIndex(node->next_idx)->prev_idx = node->prev_idx;
    } else {
      level.tail = node->prev_idx;
    }
    level.total_qty -= node->leaves_qty;
    if (market_index_active_) [[unlikely]] {
      market_orders_.erase(node->market_order_id);
    }
    --live_count_;
    orders_pool_.deallocate(node);

    if (level.head == kInvalidIndex) {
      if (is_buy) {
        bid_bits_.clear(level_idx);
        if (static_cast<std::int32_t>(level_idx) == best_bid_idx_) {
          best_bid_idx_ = bid_bits_.findHighest();
        }
      } else {
        ask_bits_.clear(level_idx);
        if (static_cast<std::int32_t>(level_idx) == best_ask_idx_) {
          best_ask_idx_ = ask_bits_.findLowest();
        }
      }
    }
    on_canceled(view);
    return true;
  }

  /// Lightweight zero-allocation matching loop invoking `on_fill(const PassiveFillView &)`.
  template <typename OnFill>
  auto matchFast(simex::common::Side aggressive_side, simex::common::OrderType order_type,
                 simex::common::PriceTicks limit_price, simex::common::Qty quantity,
                 OnFill &&on_fill) -> simex::common::Qty {
    simex::common::Qty leaves_qty = quantity;
    if (leaves_qty == 0) [[unlikely]] {
      return 0;
    }

    if (aggressive_side == simex::common::Side::BUY) {
      while (leaves_qty > 0 && best_ask_idx_ != kNoAsk) {
        const auto level_idx = static_cast<std::uint32_t>(best_ask_idx_);
        const auto passive_price = lower_tick_ + static_cast<simex::common::PriceTicks>(level_idx);
        if (order_type != simex::common::OrderType::MARKET && passive_price > limit_price) {
          break;
        }
        auto &level = levels_[level_idx];
        while (leaves_qty > 0 && level.head != kInvalidIndex) {
          const auto node_idx = level.head;
          auto *node = orders_pool_.atIndex(node_idx);
          const auto fill_qty = std::min(leaves_qty, node->leaves_qty);
          const auto remaining_after = node->leaves_qty - fill_qty;
          const bool fully_filled = (remaining_after == 0);
          simex::common::TickerId ticker_id = 0;
          if (!rare_meta_.empty()) [[unlikely]] {
            if (const auto it = rare_meta_.find(node_idx); it != rare_meta_.end()) {
              ticker_id = it->second.ticker_id;
            }
          }
          const PassiveFillView view{node->client_id,      ticker_id,
                                     node->client_order_id, node->market_order_id,
                                     node->side,           node->position_effect,
                                     node->price_ticks,    node->orig_qty,
                                     remaining_after,      fill_qty,
                                     node->rx_time,        fully_filled};
          leaves_qty -= fill_qty;
          node->leaves_qty = remaining_after;
          level.total_qty -= fill_qty;
          if (fully_filled) {
            unlinkAndDestroy(level, node_idx, node);
          }
          on_fill(view);
        }
        if (level.head == kInvalidIndex) {
          ask_bits_.clear(level_idx);
          best_ask_idx_ = ask_bits_.findLowest();
        }
      }
    } else {
      while (leaves_qty > 0 && best_bid_idx_ >= 0) {
        const auto level_idx = static_cast<std::uint32_t>(best_bid_idx_);
        const auto passive_price = lower_tick_ + static_cast<simex::common::PriceTicks>(level_idx);
        if (order_type != simex::common::OrderType::MARKET && passive_price < limit_price) {
          break;
        }
        auto &level = levels_[level_idx];
        while (leaves_qty > 0 && level.head != kInvalidIndex) {
          const auto node_idx = level.head;
          auto *node = orders_pool_.atIndex(node_idx);
          const auto fill_qty = std::min(leaves_qty, node->leaves_qty);
          const auto remaining_after = node->leaves_qty - fill_qty;
          const bool fully_filled = (remaining_after == 0);
          simex::common::TickerId ticker_id = 0;
          if (!rare_meta_.empty()) [[unlikely]] {
            if (const auto it = rare_meta_.find(node_idx); it != rare_meta_.end()) {
              ticker_id = it->second.ticker_id;
            }
          }
          const PassiveFillView view{node->client_id,      ticker_id,
                                     node->client_order_id, node->market_order_id,
                                     node->side,           node->position_effect,
                                     node->price_ticks,    node->orig_qty,
                                     remaining_after,      fill_qty,
                                     node->rx_time,        fully_filled};
          leaves_qty -= fill_qty;
          node->leaves_qty = remaining_after;
          level.total_qty -= fill_qty;
          if (fully_filled) {
            unlinkAndDestroy(level, node_idx, node);
          }
          on_fill(view);
        }
        if (level.head == kInvalidIndex) {
          bid_bits_.clear(level_idx);
          best_bid_idx_ = bid_bits_.findHighest();
        }
      }
    }
    return leaves_qty;
  }

  /// Accumulate per-tick resting volume across all active bid and ask levels in O(active levels).
  template <typename Fn>
  auto forEachActiveLevelVolume(Fn &&fn) const -> void {
    bid_bits_.forEachDesc([&](std::uint32_t idx) {
      fn(idx, levels_[idx].total_qty);
      return true;
    });
    ask_bits_.forEachAsc([&](std::uint32_t idx) {
      fn(idx, levels_[idx].total_qty);
      return true;
    });
  }

  /// Execute call-auction matching directly in-place on resting price levels,
  /// avoiding drain()/snapshot() vector copies and re-insertion of unmatched orders.
  template <typename OnAuctionMatch>
  auto matchAuctionInPlace(simex::common::PriceTicks auction_price,
                           OnAuctionMatch &&on_match) -> void {
    if (!has_price_band_ || auction_price < lower_tick_ || auction_price > upper_tick_) {
      return;
    }
    const auto auction_idx = static_cast<std::int32_t>(auction_price - lower_tick_);

    while (best_bid_idx_ >= auction_idx && best_ask_idx_ <= auction_idx) {
      const auto buy_level_idx = static_cast<std::uint32_t>(best_bid_idx_);
      const auto sell_level_idx = static_cast<std::uint32_t>(best_ask_idx_);
      auto &buy_level = levels_[buy_level_idx];
      auto &sell_level = levels_[sell_level_idx];

      while (buy_level.head != kInvalidIndex && sell_level.head != kInvalidIndex) {
        const auto buy_idx = buy_level.head;
        const auto sell_idx = sell_level.head;
        auto *buy = orders_pool_.atIndex(buy_idx);
        auto *sell = orders_pool_.atIndex(sell_idx);

        const auto fill_qty = std::min(buy->leaves_qty, sell->leaves_qty);
        const auto buy_rem = buy->leaves_qty - fill_qty;
        const auto sell_rem = sell->leaves_qty - fill_qty;
        const bool buy_done = (buy_rem == 0);
        const bool sell_done = (sell_rem == 0);

        simex::common::TickerId buy_ticker = 0;
        simex::common::TickerId sell_ticker = 0;
        if (!rare_meta_.empty()) [[unlikely]] {
          if (const auto it = rare_meta_.find(buy_idx); it != rare_meta_.end()) {
            buy_ticker = it->second.ticker_id;
          }
          if (const auto it = rare_meta_.find(sell_idx); it != rare_meta_.end()) {
            sell_ticker = it->second.ticker_id;
          }
        }

        const PassiveFillView buy_view{buy->client_id,      buy_ticker,
                                       buy->client_order_id, buy->market_order_id,
                                       buy->side,           buy->position_effect,
                                       buy->price_ticks,    buy->orig_qty,
                                       buy_rem,             fill_qty,
                                       buy->rx_time,        buy_done};
        const PassiveFillView sell_view{sell->client_id,      sell_ticker,
                                        sell->client_order_id, sell->market_order_id,
                                        sell->side,           sell->position_effect,
                                        sell->price_ticks,    sell->orig_qty,
                                        sell_rem,             fill_qty,
                                        sell->rx_time,        sell_done};

        buy->leaves_qty = buy_rem;
        sell->leaves_qty = sell_rem;
        buy_level.total_qty -= fill_qty;
        sell_level.total_qty -= fill_qty;

        if (buy_done) unlinkAndDestroy(buy_level, buy_idx, buy);
        if (sell_done) unlinkAndDestroy(sell_level, sell_idx, sell);

        on_match(buy_view, sell_view, fill_qty);
      }

      if (buy_level.head == kInvalidIndex) {
        bid_bits_.clear(buy_level_idx);
        best_bid_idx_ = bid_bits_.findHighest();
      }
      if (sell_level.head == kInvalidIndex) {
        ask_bits_.clear(sell_level_idx);
        best_ask_idx_ = ask_bits_.findLowest();
      }
    }
  }

  /// Zero-allocation matching loop invoking `on_fill(const PassiveFill &)` for
  /// each passive fill in price-time priority order. Returns remaining quantity.
  template <typename OnFill>
  auto matchWith(simex::common::Side aggressive_side, simex::common::OrderType order_type,
                 simex::common::PriceTicks limit_price, simex::common::Qty quantity,
                 OnFill &&on_fill) -> simex::common::Qty {
    simex::common::Qty leaves_qty = quantity;
    if (leaves_qty == 0) [[unlikely]] {
      return 0;
    }

    if (aggressive_side == simex::common::Side::BUY) {
      while (leaves_qty > 0 && best_ask_idx_ != kNoAsk) {
        const auto level_idx = static_cast<std::uint32_t>(best_ask_idx_);
        const auto passive_price = lower_tick_ + static_cast<simex::common::PriceTicks>(level_idx);
        if (order_type != simex::common::OrderType::MARKET && passive_price > limit_price) {
          break;
        }
        auto &level = levels_[level_idx];
        while (leaves_qty > 0 && level.head != kInvalidIndex) {
          const auto node_idx = level.head;
          auto *node = orders_pool_.atIndex(node_idx);
          const auto fill_qty = std::min(leaves_qty, node->leaves_qty);
          const bool fully_filled = (fill_qty == node->leaves_qty);
          PassiveFill fill{materialize(*node, node_idx), fill_qty, fully_filled};
          leaves_qty -= fill_qty;
          node->leaves_qty -= fill_qty;
          level.total_qty -= fill_qty;
          if (fully_filled) {
            unlinkAndDestroy(level, node_idx, node);
          }
          on_fill(fill);
        }
        if (level.head == kInvalidIndex) {
          ask_bits_.clear(level_idx);
          best_ask_idx_ = ask_bits_.findLowest();
        }
      }
    } else {
      while (leaves_qty > 0 && best_bid_idx_ >= 0) {
        const auto level_idx = static_cast<std::uint32_t>(best_bid_idx_);
        const auto passive_price = lower_tick_ + static_cast<simex::common::PriceTicks>(level_idx);
        if (order_type != simex::common::OrderType::MARKET && passive_price < limit_price) {
          break;
        }
        auto &level = levels_[level_idx];
        while (leaves_qty > 0 && level.head != kInvalidIndex) {
          const auto node_idx = level.head;
          auto *node = orders_pool_.atIndex(node_idx);
          const auto fill_qty = std::min(leaves_qty, node->leaves_qty);
          const bool fully_filled = (fill_qty == node->leaves_qty);
          PassiveFill fill{materialize(*node, node_idx), fill_qty, fully_filled};
          leaves_qty -= fill_qty;
          node->leaves_qty -= fill_qty;
          level.total_qty -= fill_qty;
          if (fully_filled) {
            unlinkAndDestroy(level, node_idx, node);
          }
          on_fill(fill);
        }
        if (level.head == kInvalidIndex) {
          bid_bits_.clear(level_idx);
          best_bid_idx_ = bid_bits_.findHighest();
        }
      }
    }
    return leaves_qty;
  }

  [[nodiscard]] auto snapshot() const -> std::vector<RestingOrder>;
  auto drain() -> std::vector<RestingOrder>;

 private:
  static constexpr std::int32_t kNoAsk = std::numeric_limits<std::int32_t>::max();

  /// Single-cache-line packed order node stored inside MemPool.
  struct alignas(64) OrderNode final {
    simex::common::MarketOrderId market_order_id = simex::common::INVALID_ORDER_ID;
    simex::common::ClientOrderId client_order_id = simex::common::INVALID_ORDER_ID;
    simex::common::PriceTicks price_ticks = simex::common::INVALID_PRICE_TICKS;
    simex::common::Nanos rx_time = 0;
    std::uint64_t arrival_index = 0;
    simex::common::ClientId client_id = simex::common::INVALID_CLIENT_ID;
    simex::common::Qty orig_qty = 0;
    simex::common::Qty leaves_qty = 0;
    std::uint32_t prev_idx = kInvalidIndex;
    std::uint32_t next_idx = kInvalidIndex;
    simex::common::Side side = simex::common::Side::BUY;
    simex::common::OrderType order_type = simex::common::OrderType::LIMIT;
    simex::common::TimeInForce time_in_force = simex::common::TimeInForce::DAY;
    simex::common::PositionEffect position_effect = simex::common::PositionEffect::OPEN;
  };
  static_assert(sizeof(OrderNode) == 64);

  /// Compact 16-byte price-level descriptor (4 levels per cache line).
  struct PriceLevel final {
    std::uint32_t head = kInvalidIndex;
    std::uint32_t tail = kInvalidIndex;
    std::uint64_t total_qty = 0;
  };
  static_assert(sizeof(PriceLevel) == 16);

  /// Two-level 64-bit hardware bitset supporting O(1) best-price queries via
  /// tzcnt/lzcnt (for <= 4096 price levels, summary has a single 64-bit word).
  class PriceBitset final {
   public:
    explicit PriceBitset(std::size_t num_bits)
        : words_((num_bits + 63U) / 64U, 0ULL),
          summary_((words_.size() + 63U) / 64U, 0ULL) {}

    auto set(std::uint32_t idx) noexcept -> void {
      const std::uint32_t w = idx >> 6U;
      words_[w] |= (1ULL << (idx & 63U));
      summary_[w >> 6U] |= (1ULL << (w & 63U));
    }

    auto clear(std::uint32_t idx) noexcept -> void {
      const std::uint32_t w = idx >> 6U;
      words_[w] &= ~(1ULL << (idx & 63U));
      if (words_[w] == 0ULL) {
        summary_[w >> 6U] &= ~(1ULL << (w & 63U));
      }
    }

    [[nodiscard]] auto test(std::uint32_t idx) const noexcept -> bool {
      return (words_[idx >> 6U] & (1ULL << (idx & 63U))) != 0ULL;
    }

    auto clearAll() noexcept -> void {
      for (std::size_t s = 0; s < summary_.size(); ++s) {
        std::uint64_t sw = summary_[s];
        while (sw != 0ULL) {
          const auto bit = static_cast<std::uint32_t>(std::countr_zero(sw));
          words_[(s << 6U) + bit] = 0ULL;
          sw &= sw - 1ULL;
        }
        summary_[s] = 0ULL;
      }
    }

    [[nodiscard]] auto findLowest() const noexcept -> std::int32_t {
      for (std::size_t s = 0; s < summary_.size(); ++s) {
        const std::uint64_t sw = summary_[s];
        if (sw != 0ULL) {
          const auto w = static_cast<std::uint32_t>((s << 6U) + std::countr_zero(sw));
          return static_cast<std::int32_t>((w << 6U) + std::countr_zero(words_[w]));
        }
      }
      return kNoAsk;
    }

    [[nodiscard]] auto findHighest() const noexcept -> std::int32_t {
      for (std::size_t s = summary_.size(); s > 0; --s) {
        const std::uint64_t sw = summary_[s - 1];
        if (sw != 0ULL) {
          const auto w =
              static_cast<std::uint32_t>(((s - 1) << 6U) + (63U - std::countl_zero(sw)));
          return static_cast<std::int32_t>((w << 6U) + (63U - std::countl_zero(words_[w])));
        }
      }
      return -1;
    }

    template <typename Fn>
    auto forEachAsc(Fn &&fn) const -> void {
      for (std::size_t s = 0; s < summary_.size(); ++s) {
        std::uint64_t sw = summary_[s];
        while (sw != 0ULL) {
          const auto sb = static_cast<std::uint32_t>(std::countr_zero(sw));
          const std::uint32_t w = static_cast<std::uint32_t>((s << 6U) + sb);
          std::uint64_t bits = words_[w];
          while (bits != 0ULL) {
            const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
            if (!fn((w << 6U) + b)) return;
            bits &= bits - 1ULL;
          }
          sw &= sw - 1ULL;
        }
      }
    }

    template <typename Fn>
    auto forEachDesc(Fn &&fn) const -> void {
      for (std::size_t s = summary_.size(); s > 0; --s) {
        std::uint64_t sw = summary_[s - 1];
        while (sw != 0ULL) {
          const auto sb = 63U - static_cast<std::uint32_t>(std::countl_zero(sw));
          const std::uint32_t w = static_cast<std::uint32_t>(((s - 1) << 6U) + sb);
          std::uint64_t bits = words_[w];
          while (bits != 0ULL) {
            const auto b = 63U - static_cast<std::uint32_t>(std::countl_zero(bits));
            if (!fn((w << 6U) + b)) return;
            bits ^= (1ULL << b);
          }
          sw ^= (1ULL << sb);
        }
      }
    }

   private:
    std::vector<std::uint64_t> words_;
    std::vector<std::uint64_t> summary_;
  };

  struct RareMeta final {
    simex::common::TickerId ticker_id = 0;
    simex::common::RequestType type = simex::common::RequestType::NEW;
  };

  [[nodiscard]] auto materialize(const OrderNode &node, std::uint32_t node_idx) const noexcept
      -> RestingOrder {
    simex::common::TickerId ticker_id = 0;
    simex::common::RequestType req_type = simex::common::RequestType::NEW;
    if (!rare_meta_.empty()) [[unlikely]] {
      if (const auto it = rare_meta_.find(node_idx); it != rare_meta_.end()) {
        ticker_id = it->second.ticker_id;
        req_type = it->second.type;
      }
    }
    return RestingOrder{
        ClientRequest{req_type, node.client_id, ticker_id, node.client_order_id, node.side,
                      node.order_type, node.time_in_force, node.position_effect, node.price_ticks,
                      node.orig_qty, node.rx_time},
        node.market_order_id,
        node.leaves_qty,
        node.arrival_index,
    };
  }

  auto unlinkAndDestroy(PriceLevel &level, std::uint32_t node_idx, OrderNode *node) noexcept
      -> void {
    if (node->prev_idx != kInvalidIndex) {
      orders_pool_.atIndex(node->prev_idx)->next_idx = node->next_idx;
    } else {
      level.head = node->next_idx;
    }
    if (node->next_idx != kInvalidIndex) {
      orders_pool_.atIndex(node->next_idx)->prev_idx = node->prev_idx;
    } else {
      level.tail = node->prev_idx;
    }
    if (market_index_active_) [[unlikely]] {
      market_orders_.erase(node->market_order_id);
    }
    client_orders_.erase(node->client_id, node->client_order_id);
    --live_count_;
    if (!rare_meta_.empty()) [[unlikely]] {
      rare_meta_.erase(node_idx);
    }
    orders_pool_.deallocate(node);
  }

  auto removeNode(std::uint32_t node_idx, bool erase_market, bool erase_client) -> RestingOrder;
  [[gnu::noinline, gnu::cold]] auto ensureMarketIndex() -> void;

  simex::common::InstrumentConfig config_;
  simex::common::MemPool<OrderNode> orders_pool_;
  simex::common::PriceTicks lower_tick_ = 0;
  simex::common::PriceTicks upper_tick_ = 0;
  bool has_price_band_ = false;
  bool market_index_active_ = false;
  std::int32_t best_bid_idx_ = -1;
  std::int32_t best_ask_idx_ = kNoAsk;
  std::size_t live_count_ = 0;
  simex::common::MarketOrderId max_market_order_id_seen_ = 0;
  std::vector<PriceLevel> levels_;
  PriceBitset bid_bits_;
  PriceBitset ask_bits_;
  simex::common::FlatIntMap<simex::common::MarketOrderId, std::uint32_t, kInvalidIndex>
      market_orders_;
  simex::common::ClientOrderMap<kInvalidIndex> client_orders_;
  std::unordered_map<std::uint32_t, RareMeta> rare_meta_;
};

}  // namespace simex::exchange
