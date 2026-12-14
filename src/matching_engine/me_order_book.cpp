#include "matching_engine/me_order_book.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace simex::exchange {

MEOrderBook::MEOrderBook(simex::common::InstrumentConfig config)
    : config_(std::move(config)),
      orders_pool_(config_.max_open_orders),
      levels_(config_.max_price_levels),
      bid_bits_(config_.max_price_levels),
      ask_bits_(config_.max_price_levels),
      market_orders_(16),
      client_orders_(256) {}

auto MEOrderBook::setPriceBand(simex::common::PriceTicks lower_tick,
                               simex::common::PriceTicks upper_tick) -> bool {
  if (live_count_ != 0 || lower_tick > upper_tick ||
      upper_tick - lower_tick + 1 > static_cast<simex::common::PriceTicks>(levels_.size())) {
    return false;
  }
  lower_tick_ = lower_tick;
  upper_tick_ = upper_tick;
  price_span_ = static_cast<std::uint64_t>(upper_tick - lower_tick);
  has_price_band_ = true;
  best_bid_idx_ = -1;
  best_ask_idx_ = kNoAsk;
  return true;
}

auto MEOrderBook::ensureMarketIndex() -> void {
  if (market_index_active_) return;
  market_orders_.reserve(live_count_ + 16);
  auto indexLevel = [&](std::uint32_t idx) {
    for (std::uint32_t curr = levels_[idx].head; curr != kInvalidIndex;) {
      const auto *node = orders_pool_.atIndex(curr);
      market_orders_.tryInsert(node->market_order_id, curr);
      curr = node->next_idx;
    }
    return true;
  };
  bid_bits_.forEachDesc(indexLevel);
  ask_bits_.forEachAsc(indexLevel);
  market_index_active_ = true;
}

auto MEOrderBook::addOrder(const ClientRequest &request,
                           simex::common::MarketOrderId market_order_id,
                           simex::common::Qty leaves_qty, std::uint64_t arrival_index) -> bool {
  if (!has_price_band_ || leaves_qty == 0 || market_order_id == simex::common::INVALID_ORDER_ID)
      [[unlikely]] {
    return false;
  }
  const auto offset = static_cast<std::uint64_t>(request.price_ticks - lower_tick_);
  if (request.price_ticks < lower_tick_ || offset > price_span_) [[unlikely]] {
    return false;
  }
  const auto level_idx = static_cast<std::uint32_t>(offset);
  const bool is_buy = request.side == simex::common::Side::BUY;

  if (is_buy ? ask_bits_.test(level_idx) : bid_bits_.test(level_idx)) [[unlikely]] {
    return false;
  }

  if (market_index_active_ || market_order_id <= max_market_order_id_seen_) [[unlikely]] {
    ensureMarketIndex();
    if (market_orders_.contains(market_order_id)) return false;
  }

  auto *node = orders_pool_.allocate();
  const std::uint32_t node_idx = orders_pool_.indexOf(node);
  if (!client_orders_.tryInsert(request.client_id, request.client_order_id, node_idx))
      [[unlikely]] {
    orders_pool_.deallocate(node);
    return false;
  }

  if (market_index_active_) [[unlikely]] {
    market_orders_.tryInsert(market_order_id, node_idx);
  }
  if (market_order_id > max_market_order_id_seen_) [[likely]] {
    max_market_order_id_seen_ = market_order_id;
  }

  node->market_order_id = market_order_id;
  node->client_order_id = request.client_order_id;
  node->price_ticks = request.price_ticks;
  node->rx_time = request.rx_time;
  node->arrival_index = arrival_index;
  node->client_id = request.client_id;
  node->orig_qty = request.qty;
  node->leaves_qty = leaves_qty;
  node->side = request.side;
  node->order_type = request.order_type;
  node->time_in_force = request.time_in_force;
  node->position_effect = request.position_effect;

  if (request.ticker_id != 0 || request.type != simex::common::RequestType::NEW) [[unlikely]] {
    rare_meta_.emplace(node_idx, RareMeta{request.ticker_id, request.type});
  }

  auto &level = levels_[level_idx];
  const bool was_empty = (level.head == kInvalidIndex);
  if (was_empty) {
    node->prev_idx = kInvalidIndex;
    node->next_idx = kInvalidIndex;
    level.head = node_idx;
    level.tail = node_idx;
    level.total_qty = leaves_qty;
    const auto signed_idx = static_cast<std::int32_t>(level_idx);
    if (is_buy) {
      bid_bits_.set(level_idx);
      best_bid_idx_ = std::max(best_bid_idx_, signed_idx);
    } else {
      ask_bits_.set(level_idx);
      best_ask_idx_ = std::min(best_ask_idx_, signed_idx);
    }
  } else {
    level.total_qty += leaves_qty;
    auto *tail_node = orders_pool_.atIndex(level.tail);
    const bool append_tail =
        (request.rx_time > tail_node->rx_time) ||
        (request.rx_time == tail_node->rx_time && arrival_index >= tail_node->arrival_index);
    if (append_tail) [[likely]] {
      node->prev_idx = level.tail;
      node->next_idx = kInvalidIndex;
      tail_node->next_idx = node_idx;
      level.tail = node_idx;
    } else {
      std::uint32_t curr_idx = tail_node->prev_idx;
      std::uint32_t after_idx = level.tail;
      while (curr_idx != kInvalidIndex) {
        const auto *curr = orders_pool_.atIndex(curr_idx);
        if (request.rx_time > curr->rx_time ||
            (request.rx_time == curr->rx_time && arrival_index >= curr->arrival_index)) {
          break;
        }
        after_idx = curr_idx;
        curr_idx = curr->prev_idx;
      }
      auto *after_node = orders_pool_.atIndex(after_idx);
      node->prev_idx = curr_idx;
      node->next_idx = after_idx;
      if (curr_idx != kInvalidIndex) {
        orders_pool_.atIndex(curr_idx)->next_idx = node_idx;
      } else {
        level.head = node_idx;
      }
      after_node->prev_idx = node_idx;
    }
  }

  ++live_count_;
  return true;
}

auto MEOrderBook::add(const RestingOrder &order) -> bool {
  return addOrder(order.request, order.market_order_id, order.leaves_qty, order.arrival_index);
}

auto MEOrderBook::removeNode(std::uint32_t node_idx, bool erase_market, bool erase_client)
    -> RestingOrder {
  auto *node = orders_pool_.atIndex(node_idx);
  const auto level_idx = static_cast<std::uint32_t>(node->price_ticks - lower_tick_);
  auto &level = levels_[level_idx];
  const bool is_buy = node->side == simex::common::Side::BUY;
  RestingOrder result = materialize(*node, node_idx);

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

  if (erase_market && market_index_active_) [[unlikely]] {
    market_orders_.erase(node->market_order_id);
  }
  if (erase_client) client_orders_.erase(node->client_id, node->client_order_id);
  --live_count_;
  if (!rare_meta_.empty()) [[unlikely]] {
    rare_meta_.erase(node_idx);
  }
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
  return result;
}

auto MEOrderBook::remove(simex::common::MarketOrderId market_order_id)
    -> std::optional<RestingOrder> {
  ensureMarketIndex();
  std::uint32_t node_idx = kInvalidIndex;
  if (!market_orders_.eraseAndReturn(market_order_id, &node_idx)) return std::nullopt;
  return removeNode(node_idx, false, true);
}

auto MEOrderBook::cancel(simex::common::ClientId client_id,
                         simex::common::ClientOrderId client_order_id)
    -> std::optional<RestingOrder> {
  std::uint32_t node_idx = kInvalidIndex;
  if (!client_orders_.eraseAndReturn(client_id, client_order_id, &node_idx)) return std::nullopt;
  return removeNode(node_idx, true, false);
}

auto MEOrderBook::contains(simex::common::ClientId client_id,
                           simex::common::ClientOrderId client_order_id) const noexcept -> bool {
  return client_orders_.contains(client_id, client_order_id);
}

auto MEOrderBook::availableQuantity(simex::common::Side aggressive_side,
                                    simex::common::OrderType order_type,
                                    simex::common::PriceTicks limit_price) const noexcept
    -> simex::common::Qty {
  constexpr auto kMaxQty = std::numeric_limits<simex::common::Qty>::max();
  std::uint64_t quantity = 0;

  if (aggressive_side == simex::common::Side::BUY) {
    if (best_ask_idx_ == kNoAsk) return 0;
    const auto best_price = lower_tick_ + static_cast<simex::common::PriceTicks>(best_ask_idx_);
    if (order_type != simex::common::OrderType::MARKET && best_price > limit_price) return 0;
    ask_bits_.forEachAsc([&](std::uint32_t idx) {
      const auto price = lower_tick_ + static_cast<simex::common::PriceTicks>(idx);
      if (order_type != simex::common::OrderType::MARKET && price > limit_price) return false;
      quantity += levels_[idx].total_qty;
      if (quantity >= kMaxQty) {
        quantity = kMaxQty;
        return false;
      }
      return true;
    });
  } else {
    if (best_bid_idx_ < 0) return 0;
    const auto best_price = lower_tick_ + static_cast<simex::common::PriceTicks>(best_bid_idx_);
    if (order_type != simex::common::OrderType::MARKET && best_price < limit_price) return 0;
    bid_bits_.forEachDesc([&](std::uint32_t idx) {
      const auto price = lower_tick_ + static_cast<simex::common::PriceTicks>(idx);
      if (order_type != simex::common::OrderType::MARKET && price < limit_price) return false;
      quantity += levels_[idx].total_qty;
      if (quantity >= kMaxQty) {
        quantity = kMaxQty;
        return false;
      }
      return true;
    });
  }
  return static_cast<simex::common::Qty>(quantity);
}

auto MEOrderBook::match(simex::common::Side aggressive_side, simex::common::OrderType order_type,
                        simex::common::PriceTicks limit_price, simex::common::Qty quantity)
    -> MatchResult {
  MatchResult result;
  result.leaves_qty = matchWith(aggressive_side, order_type, limit_price, quantity,
                                [&](const PassiveFill &fill) { result.fills.push_back(fill); });
  return result;
}

auto MEOrderBook::snapshot() const -> std::vector<RestingOrder> {
  std::vector<RestingOrder> result;
  result.reserve(live_count_);
  bid_bits_.forEachDesc([&](std::uint32_t idx) {
    for (std::uint32_t curr = levels_[idx].head; curr != kInvalidIndex;) {
      const auto *node = orders_pool_.atIndex(curr);
      result.push_back(materialize(*node, curr));
      curr = node->next_idx;
    }
    return true;
  });
  ask_bits_.forEachAsc([&](std::uint32_t idx) {
    for (std::uint32_t curr = levels_[idx].head; curr != kInvalidIndex;) {
      const auto *node = orders_pool_.atIndex(curr);
      result.push_back(materialize(*node, curr));
      curr = node->next_idx;
    }
    return true;
  });
  return result;
}

auto MEOrderBook::drain() -> std::vector<RestingOrder> {
  auto result = snapshot();
  bid_bits_.forEachDesc([&](std::uint32_t idx) {
    levels_[idx] = PriceLevel{};
    return true;
  });
  ask_bits_.forEachAsc([&](std::uint32_t idx) {
    levels_[idx] = PriceLevel{};
    return true;
  });
  bid_bits_.clearAll();
  ask_bits_.clearAll();
  orders_pool_.reset();
  if (market_index_active_) {
    market_orders_.clear();
  }
  client_orders_.clear();
  rare_meta_.clear();
  live_count_ = 0;
  best_bid_idx_ = -1;
  best_ask_idx_ = kNoAsk;
  return result;
}

}  // namespace simex::exchange
