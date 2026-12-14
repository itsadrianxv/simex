#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "common/lf_queue.h"
#include "common/types.h"
#include "exchange/messages.h"
#include "front_clearing/front_clearing.h"
#include "matching_engine/me_order_book.h"

namespace simex::exchange {

class MatchingEngine final {
 public:
  MatchingEngine(simex::common::InstrumentConfig instrument_config,
                 FrontClearing *front_clearing,
                 ClientResponseQueue *responses,
                 MarketUpdateQueue *market_updates);

  auto setPhase(simex::common::SessionPhase phase) -> bool;
  [[nodiscard]] auto phase() const noexcept -> simex::common::SessionPhase { return phase_; }

  /// Seed the previous settlement and derive the current integer-tick price band.
  auto setReferencePrice(simex::common::PriceTicks previous_settlement_ticks) -> bool;
  auto onTradingDayRollover() -> bool;
  auto cancelAllAtDailyClose() -> bool;

  /// Process one already-sequenced request on the single matching thread.
  auto processClientRequest(const ClientRequest &request) -> bool;
  auto runCallAuction() -> bool;

  [[nodiscard]] auto previousTradePrice() const noexcept -> simex::common::PriceTicks {
    return previous_trade_price_;
  }
  [[nodiscard]] auto lowerPriceLimit() const noexcept -> simex::common::PriceTicks {
    return lower_price_limit_;
  }
  [[nodiscard]] auto upperPriceLimit() const noexcept -> simex::common::PriceTicks {
    return upper_price_limit_;
  }
  [[nodiscard]] auto book() const noexcept -> const MEOrderBook & { return book_; }
  [[nodiscard]] auto canonicalState() const -> std::string;

 private:
  auto processNew(const ClientRequest &request) -> bool;
  [[gnu::noinline]] auto processAggressiveNew(const ClientRequest &request) -> bool;
  auto processCancel(const ClientRequest &request) -> bool;
  auto validateNew(const ClientRequest &request) const noexcept -> simex::common::ReasonCode;

  [[nodiscard]] auto isSupported(const ClientRequest &request) const noexcept -> bool {
    const unsigned ot = static_cast<unsigned>(request.order_type);
    const unsigned tif = static_cast<unsigned>(request.time_in_force);
    if (ot >= 2U || tif >= 4U) [[unlikely]] {
      return false;
    }
    return ((supported_combo_mask_ >> ((ot << 2U) | tif)) & 1U) != 0U;
  }

  [[gnu::noinline, gnu::cold]] static auto throwResponseQueueFull() -> void;
  [[gnu::noinline, gnu::cold]] static auto throwMarketQueueFull() -> void;

  [[gnu::always_inline]] inline auto emitResponse(const ClientResponse &response) -> void {
    if (!responses_->tryPush(response)) [[unlikely]] {
      throwResponseQueueFull();
    }
  }

  [[gnu::always_inline]] inline auto emitMarketUpdate(const MarketUpdate &update) -> void {
    if (!market_updates_->tryPush(update)) [[unlikely]] {
      throwMarketQueueFull();
    }
  }

  [[nodiscard]] static auto medianPrice(simex::common::PriceTicks first,
                                        simex::common::PriceTicks second,
                                        simex::common::PriceTicks third) noexcept
      -> simex::common::PriceTicks {
    const auto lo = std::min(first, second);
    const auto hi = std::max(first, second);
    return std::clamp(third, lo, hi);
  }

  [[nodiscard]] auto tradePrice(const ClientRequest &aggressor,
                                simex::common::PriceTicks passive_price) const noexcept
      -> simex::common::PriceTicks {
    if (aggressor.order_type == simex::common::OrderType::MARKET) [[unlikely]] {
      return passive_price;
    }
    const auto buy_price =
        aggressor.side == simex::common::Side::BUY ? aggressor.price_ticks : passive_price;
    const auto sell_price =
        aggressor.side == simex::common::Side::SELL ? aggressor.price_ticks : passive_price;
    return medianPrice(buy_price, sell_price, previous_trade_price_);
  }

  [[nodiscard]] static auto clearingOrder(const ClientRequest &request) noexcept -> ClearingOrder {
    return {request.client_id, request.client_order_id, request.side, request.position_effect,
            request.qty};
  }

  [[nodiscard]] static auto clearingOrder(const RestingOrder &order) noexcept -> ClearingOrder {
    return clearingOrder(order.request);
  }

  [[nodiscard]] static auto clearingOrder(const MEOrderBook::PassiveFillView &view) noexcept
      -> ClearingOrder {
    return {view.client_id, view.client_order_id, view.side, view.position_effect, view.orig_qty};
  }

  [[nodiscard]] static auto clearingOrder(const MEOrderBook::CanceledOrderView &view) noexcept
      -> ClearingOrder {
    return {view.client_id, view.client_order_id, view.side, view.position_effect, view.orig_qty};
  }

  // Hot state placed first for tight L1d cache locality.
  FrontClearing *front_clearing_ = nullptr;
  ClientResponseQueue *responses_ = nullptr;
  MarketUpdateQueue *market_updates_ = nullptr;
  simex::common::PriceTicks previous_settlement_ticks_ = simex::common::INVALID_PRICE_TICKS;
  simex::common::PriceTicks previous_trade_price_ = simex::common::INVALID_PRICE_TICKS;
  simex::common::PriceTicks lower_price_limit_ = simex::common::INVALID_PRICE_TICKS;
  simex::common::PriceTicks upper_price_limit_ = simex::common::INVALID_PRICE_TICKS;
  std::uint64_t price_limit_span_ = 0;
  simex::common::PriceTicks tick_size_ = 1;
  simex::common::PriceTicks tick_mask_ = 0;  // Non-zero when tick_size_ is power of 2 > 1.
  simex::common::MarketOrderId next_market_order_id_ = 1;
  std::uint64_t next_arrival_index_ = 1;
  simex::common::SessionPhase phase_ = simex::common::SessionPhase::CLOSED;
  std::uint8_t supported_combo_mask_ = 0;
  std::uint8_t auction_order_type_mask_ = 0;
  std::uint8_t auction_tif_mask_ = 0;
  simex::common::InstrumentConfig instrument_config_;
  MEOrderBook book_;
};

}  // namespace simex::exchange
