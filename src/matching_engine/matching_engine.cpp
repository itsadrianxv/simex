#include "matching_engine/matching_engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <utility>
#include <vector>

namespace simex::exchange {

auto MatchingEngine::throwResponseQueueFull() -> void {
  throw std::logic_error("client response queue is full");
}

auto MatchingEngine::throwMarketQueueFull() -> void {
  throw std::logic_error("market update queue is full");
}

MatchingEngine::MatchingEngine(simex::common::InstrumentConfig instrument_config,
                               FrontClearing *front_clearing,
                               ClientResponseQueue *responses,
                               MarketUpdateQueue *market_updates)
    : front_clearing_(front_clearing),
      responses_(responses),
      market_updates_(market_updates),
      tick_size_(instrument_config.tick_size),
      instrument_config_(std::move(instrument_config)),
      book_(instrument_config_) {
  if (front_clearing_ == nullptr || responses_ == nullptr || market_updates_ == nullptr) {
    throw std::invalid_argument("MatchingEngine dependencies must not be null");
  }
  if (tick_size_ > 1 && (tick_size_ & (tick_size_ - 1)) == 0) {
    tick_mask_ = tick_size_ - 1;
  }
  for (const auto &combo : instrument_config_.supported_order_combinations) {
    const unsigned ot = static_cast<unsigned>(combo.order_type);
    const unsigned tif = static_cast<unsigned>(combo.time_in_force);
    if (ot < 2U && tif < 4U) {
      supported_combo_mask_ |= static_cast<std::uint8_t>(1U << ((ot << 2U) | tif));
    }
  }
  if (instrument_config_.auction_allowed_order_types.empty()) {
    auction_order_type_mask_ =
        static_cast<std::uint8_t>(1U << static_cast<unsigned>(simex::common::OrderType::LIMIT));
  } else {
    for (const auto ot : instrument_config_.auction_allowed_order_types) {
      if (static_cast<unsigned>(ot) < 8U) {
        auction_order_type_mask_ |= static_cast<std::uint8_t>(1U << static_cast<unsigned>(ot));
      }
    }
  }
  if (instrument_config_.auction_allowed_time_in_force.empty()) {
    auction_tif_mask_ =
        static_cast<std::uint8_t>(1U << static_cast<unsigned>(simex::common::TimeInForce::DAY));
  } else {
    for (const auto tif : instrument_config_.auction_allowed_time_in_force) {
      if (static_cast<unsigned>(tif) < 8U) {
        auction_tif_mask_ |= static_cast<std::uint8_t>(1U << static_cast<unsigned>(tif));
      }
    }
  }
}

auto MatchingEngine::setPhase(simex::common::SessionPhase phase) -> bool {
  if (phase == simex::common::SessionPhase::CLOSED && phase_ != simex::common::SessionPhase::CLOSED) {
    if (!cancelAllAtDailyClose()) return false;
  }
  if (phase == simex::common::SessionPhase::AUCTION_MATCH &&
      phase_ == simex::common::SessionPhase::AUCTION_SUBMIT) {
    phase_ = phase;
    return runCallAuction();
  }
  phase_ = phase;
  return true;
}

auto MatchingEngine::setReferencePrice(simex::common::PriceTicks previous_settlement_ticks) -> bool {
  if (previous_settlement_ticks <= 0 || !std::isfinite(instrument_config_.price_limit_percent)) {
    return false;
  }
  const auto lower = static_cast<simex::common::PriceTicks>(std::llround(
      static_cast<double>(previous_settlement_ticks) *
      (1.0 - instrument_config_.price_limit_percent)));
  const auto upper = static_cast<simex::common::PriceTicks>(std::llround(
      static_cast<double>(previous_settlement_ticks) *
      (1.0 + instrument_config_.price_limit_percent)));
  if (!book_.setPriceBand(lower, upper)) {
    return false;
  }
  lower_price_limit_ = lower;
  upper_price_limit_ = upper;
  price_limit_span_ = static_cast<std::uint64_t>(upper - lower);
  previous_settlement_ticks_ = previous_settlement_ticks;
  previous_trade_price_ = previous_settlement_ticks;
  return true;
}

auto MatchingEngine::onTradingDayRollover() -> bool {
  if (!cancelAllAtDailyClose() || !front_clearing_->onTradingDayRollover()) {
    return false;
  }
  phase_ = simex::common::SessionPhase::CLOSED;
  previous_settlement_ticks_ = simex::common::INVALID_PRICE_TICKS;
  previous_trade_price_ = simex::common::INVALID_PRICE_TICKS;
  lower_price_limit_ = simex::common::INVALID_PRICE_TICKS;
  upper_price_limit_ = simex::common::INVALID_PRICE_TICKS;
  price_limit_span_ = 0;
  return true;
}

auto MatchingEngine::cancelAllAtDailyClose() -> bool {
  const auto orders = book_.drain();
  for (const auto &order : orders) {
    if (!front_clearing_->onCancel(clearingOrder(order), order.leaves_qty)) {
      return false;
    }
    emitResponse({simex::common::ResponseType::CANCELED,
                  simex::common::ReasonCode::SESSION_END,
                  order.request.client_id,
                  order.request.ticker_id,
                  order.request.client_order_id,
                  order.market_order_id,
                  order.request.side,
                  order.request.position_effect,
                  order.request.price_ticks,
                  0,
                  0});
    emitMarketUpdate({simex::common::MarketUpdateType::CANCEL,
                      order.request.ticker_id,
                      order.market_order_id,
                      order.request.side,
                      order.request.price_ticks,
                      order.leaves_qty,
                      0,
                      order.request.rx_time});
  }
  return true;
}

auto MatchingEngine::processClientRequest(const ClientRequest &request) -> bool {
  return request.type == simex::common::RequestType::NEW ? processNew(request)
                                                         : processCancel(request);
}

auto MatchingEngine::canonicalState() const -> std::string {
  std::ostringstream output;
  output << static_cast<unsigned>(phase_) << ':' << previous_settlement_ticks_ << ':'
         << previous_trade_price_ << ':' << lower_price_limit_ << ':' << upper_price_limit_ << '|';
  for (const auto &order : book_.snapshot()) {
    output << order.request.client_id << ':' << order.request.client_order_id << ':'
           << order.market_order_id << ':' << static_cast<int>(order.request.side) << ':'
           << order.request.price_ticks << ':' << order.leaves_qty << ':'
           << order.request.rx_time << ':' << order.arrival_index << ';';
  }
  output << "|" << front_clearing_->canonicalState();
  return output.str();
}

auto MatchingEngine::runCallAuction() -> bool {
  if (phase_ != simex::common::SessionPhase::AUCTION_MATCH ||
      previous_settlement_ticks_ == simex::common::INVALID_PRICE_TICKS) {
    return false;
  }

  if (book_.empty()) return true;

  // Single O(active_levels + span) prefix/suffix sweep using zero-allocation stack storage
  // when the daily price band fits in 4096 ticks.
  const std::size_t band_size = static_cast<std::size_t>(price_limit_span_) + 1U;
  std::array<std::uint64_t, 4096> stack_vol;
  std::vector<std::uint64_t> heap_vol;
  std::uint64_t *vol_at_tick = nullptr;
  if (band_size <= stack_vol.size()) [[likely]] {
    std::memset(stack_vol.data(), 0, band_size * sizeof(std::uint64_t));
    vol_at_tick = stack_vol.data();
  } else {
    heap_vol.assign(band_size, 0ULL);
    vol_at_tick = heap_vol.data();
  }

  std::uint64_t total_vol = 0;
  std::size_t min_idx = band_size;
  std::size_t max_idx = 0;
  book_.forEachActiveLevelVolume([&](std::uint32_t idx, std::uint64_t qty) {
    vol_at_tick[idx] += qty;
    total_vol += qty;
    if (idx < min_idx) min_idx = idx;
    if (idx > max_idx) max_idx = idx;
  });

  bool have_best = false;
  simex::common::PriceTicks auction_price = lower_price_limit_;
  std::uint64_t best_exec = 0;
  std::uint64_t best_unmatched = 0;
  simex::common::PriceTicks best_distance = 0;
  std::uint64_t prefix_before = 0;

  for (std::size_t idx = min_idx; idx <= max_idx; ++idx) {
    const std::uint64_t v = vol_at_tick[idx];
    if (v == 0) continue;
    const std::uint64_t cand_buy = total_vol - prefix_before;
    const std::uint64_t cand_sell = prefix_before + v;
    prefix_before = cand_sell;

    const std::uint64_t cand_exec = std::min(cand_buy, cand_sell);
    const std::uint64_t cand_unmatched = cand_buy + cand_sell - 2ULL * cand_exec;
    const auto cand_price = lower_price_limit_ + static_cast<simex::common::PriceTicks>(idx);
    const auto cand_distance = std::llabs(cand_price - previous_settlement_ticks_);

    bool is_better = !have_best;
    if (!is_better) {
      if (cand_exec != best_exec) {
        is_better = cand_exec > best_exec;
      } else if (cand_unmatched != best_unmatched) {
        is_better = cand_unmatched < best_unmatched;
      } else if (cand_distance != best_distance) {
        is_better = cand_distance < best_distance;
      } else {
        is_better = cand_price < auction_price;
      }
    }
    if (is_better) {
      have_best = true;
      auction_price = cand_price;
      best_exec = cand_exec;
      best_unmatched = cand_unmatched;
      best_distance = cand_distance;
    }
  }

  book_.matchAuctionInPlace(
      auction_price,
      [&](const MEOrderBook::PassiveFillView &buy, const MEOrderBook::PassiveFillView &sell,
          simex::common::Qty fill_qty) {
        if (!front_clearing_->onFill(clearingOrder(buy), fill_qty) ||
            !front_clearing_->onFill(clearingOrder(sell), fill_qty)) [[unlikely]] {
          throw std::logic_error("front clearing rejected an auction fill");
        }
        emitResponse({simex::common::ResponseType::FILLED,
                      simex::common::ReasonCode::NONE,
                      buy.client_id,
                      buy.ticker_id,
                      buy.client_order_id,
                      buy.market_order_id,
                      buy.side,
                      buy.position_effect,
                      auction_price,
                      fill_qty,
                      buy.remaining_after_fill});
        emitResponse({simex::common::ResponseType::FILLED,
                      simex::common::ReasonCode::NONE,
                      sell.client_id,
                      sell.ticker_id,
                      sell.client_order_id,
                      sell.market_order_id,
                      sell.side,
                      sell.position_effect,
                      auction_price,
                      fill_qty,
                      sell.remaining_after_fill});
        emitMarketUpdate({simex::common::MarketUpdateType::TRADE,
                          0,
                          simex::common::INVALID_ORDER_ID,
                          simex::common::Side::BUY,
                          auction_price,
                          fill_qty,
                          0,
                          std::max(buy.rx_time, sell.rx_time)});
        if (buy.fully_filled) {
          emitMarketUpdate({simex::common::MarketUpdateType::CANCEL, 0, buy.market_order_id,
                            buy.side, buy.price_ticks, fill_qty, 0, buy.rx_time});
        } else {
          emitMarketUpdate({simex::common::MarketUpdateType::MODIFY, 0, buy.market_order_id,
                            buy.side, buy.price_ticks, fill_qty, buy.remaining_after_fill,
                            buy.rx_time});
        }
        if (sell.fully_filled) {
          emitMarketUpdate({simex::common::MarketUpdateType::CANCEL, 0, sell.market_order_id,
                            sell.side, sell.price_ticks, fill_qty, 0, sell.rx_time});
        } else {
          emitMarketUpdate({simex::common::MarketUpdateType::MODIFY, 0, sell.market_order_id,
                            sell.side, sell.price_ticks, fill_qty, sell.remaining_after_fill,
                            sell.rx_time});
        }
        previous_trade_price_ = auction_price;
      });
  return true;
}

auto MatchingEngine::validateNew(const ClientRequest &request) const noexcept
    -> simex::common::ReasonCode {
  if (request.client_id == simex::common::INVALID_CLIENT_ID ||
      request.client_order_id == simex::common::INVALID_ORDER_ID || request.qty == 0) [[unlikely]] {
    return simex::common::ReasonCode::INVALID_QTY;
  }
  if (request.ticker_id != 0 ||
      (request.side != simex::common::Side::BUY && request.side != simex::common::Side::SELL))
      [[unlikely]] {
    return simex::common::ReasonCode::INVALID_PRICE;
  }
  if (!isSupported(request)) [[unlikely]] {
    return simex::common::ReasonCode::ORDER_TYPE_NOT_ALLOWED;
  }
  if (phase_ != simex::common::SessionPhase::CONTINUOUS) [[unlikely]] {
    if (phase_ != simex::common::SessionPhase::AUCTION_SUBMIT) {
      return simex::common::ReasonCode::SESSION_CLOSED;
    }
    const bool type_ok = ((auction_order_type_mask_ >> static_cast<unsigned>(request.order_type)) &
                          1U) != 0U;
    const bool tif_ok =
        ((auction_tif_mask_ >> static_cast<unsigned>(request.time_in_force)) & 1U) != 0U;
    if (!type_ok || !tif_ok) {
      return simex::common::ReasonCode::ORDER_TYPE_NOT_ALLOWED;
    }
  }
  if (request.order_type == simex::common::OrderType::LIMIT) [[likely]] {
    if (request.price_ticks <= 0 || request.price_ticks == simex::common::INVALID_PRICE_TICKS)
        [[unlikely]] {
      return simex::common::ReasonCode::INVALID_TICK;
    }
    if (tick_size_ != 1) [[unlikely]] {
      const bool bad_tick =
          tick_mask_ != 0 ? ((request.price_ticks & tick_mask_) != 0)
                          : ((request.price_ticks % tick_size_) != 0);
      if (bad_tick) return simex::common::ReasonCode::INVALID_TICK;
    }
    if (previous_settlement_ticks_ == simex::common::INVALID_PRICE_TICKS) [[unlikely]] {
      return simex::common::ReasonCode::REFERENCE_PRICE_UNAVAILABLE;
    }
    if (static_cast<std::uint64_t>(request.price_ticks - lower_price_limit_) > price_limit_span_)
        [[unlikely]] {
      return simex::common::ReasonCode::PRICE_LIMIT_EXCEEDED;
    }
  }
  // Duplicate-ID checks for non-FOK orders are enforced by FrontClearing::beginAggressive()
  // (whose live reservation set is a superset of book_'s resting orders). FOK checks
  // before liquidity preflight so DUPLICATE_ORDER_ID takes precedence over FOK_NOT_FILLED.
  if (request.time_in_force == simex::common::TimeInForce::FOK) [[unlikely]] {
    if (book_.contains(request.client_id, request.client_order_id)) {
      return simex::common::ReasonCode::DUPLICATE_ORDER_ID;
    }
  }
  return simex::common::ReasonCode::NONE;
}

auto MatchingEngine::processNew(const ClientRequest &request) -> bool {
  const auto reason = validateNew(request);
  if (reason != simex::common::ReasonCode::NONE) [[unlikely]] {
    emitResponse({simex::common::ResponseType::REJECTED,
                  reason,
                  request.client_id,
                  request.ticker_id,
                  request.client_order_id,
                  simex::common::INVALID_ORDER_ID,
                  request.side,
                  request.position_effect,
                  request.price_ticks,
                  0,
                  request.qty});
    return true;
  }

  // Fast path for passive (non-crossing) LIMIT DAY orders and auction submissions:
  // skips aggressive matching codegen (keeping processNew compact in L1i/Op-Cache)
  // and commits the clearing reservation in a single FrontClearing call.
  const bool is_limit_day =
      request.order_type == simex::common::OrderType::LIMIT &&
      request.time_in_force == simex::common::TimeInForce::DAY;
  if (is_limit_day &&
      (phase_ == simex::common::SessionPhase::AUCTION_SUBMIT ||
       !book_.canCross(request.side, request.order_type, request.price_ticks))) [[likely]] {
    book_.prefetchOrder(request.client_id, request.client_order_id);
    const auto clearing_admission = front_clearing_->validateAndReserve(clearingOrder(request));
    if (!clearing_admission.accepted) [[unlikely]] {
      emitResponse({simex::common::ResponseType::REJECTED,
                    clearing_admission.reason,
                    request.client_id,
                    request.ticker_id,
                    request.client_order_id,
                    simex::common::INVALID_ORDER_ID,
                    request.side,
                    request.position_effect,
                    request.price_ticks,
                    0,
                    request.qty});
      return true;
    }
    const auto market_order_id = next_market_order_id_++;
    emitResponse({simex::common::ResponseType::ACCEPTED,
                  simex::common::ReasonCode::NONE,
                  request.client_id,
                  request.ticker_id,
                  request.client_order_id,
                  market_order_id,
                  request.side,
                  request.position_effect,
                  request.price_ticks,
                  0,
                  request.qty});
    if (!book_.addOrder(request, market_order_id, request.qty, next_arrival_index_++)) [[unlikely]] {
      throw std::logic_error("failed to add validated order to book");
    }
    emitMarketUpdate({simex::common::MarketUpdateType::ADD,
                      request.ticker_id,
                      market_order_id,
                      request.side,
                      request.price_ticks,
                      request.qty,
                      request.qty,
                      request.rx_time});
    return true;
  }

  return processAggressiveNew(request);
}

auto MatchingEngine::processAggressiveNew(const ClientRequest &request) -> bool {
  if (request.time_in_force == simex::common::TimeInForce::FOK) [[unlikely]] {
    const auto available =
        book_.availableQuantity(request.side, request.order_type, request.price_ticks);
    if (available < request.qty) {
      emitResponse({simex::common::ResponseType::REJECTED,
                    simex::common::ReasonCode::FOK_NOT_FILLED,
                    request.client_id,
                    request.ticker_id,
                    request.client_order_id,
                    simex::common::INVALID_ORDER_ID,
                    request.side,
                    request.position_effect,
                    request.price_ticks,
                    0,
                    request.qty});
      return true;
    }
  }

  const auto aggressive_clearing = clearingOrder(request);
  FrontClearing::ActiveAggressive active_clearing{};
  const auto clearing_admission =
      front_clearing_->beginAggressive(aggressive_clearing, &active_clearing);
  if (!clearing_admission.accepted) [[unlikely]] {
    emitResponse({simex::common::ResponseType::REJECTED,
                  clearing_admission.reason,
                  request.client_id,
                  request.ticker_id,
                  request.client_order_id,
                  simex::common::INVALID_ORDER_ID,
                  request.side,
                  request.position_effect,
                  request.price_ticks,
                  0,
                  request.qty});
    return true;
  }

  const auto market_order_id = next_market_order_id_++;
  emitResponse({simex::common::ResponseType::ACCEPTED,
                simex::common::ReasonCode::NONE,
                request.client_id,
                request.ticker_id,
                request.client_order_id,
                market_order_id,
                request.side,
                request.position_effect,
                request.price_ticks,
                0,
                request.qty});

  if (phase_ == simex::common::SessionPhase::AUCTION_SUBMIT) [[unlikely]] {
    front_clearing_->commitResting(active_clearing);
    if (!book_.addOrder(request, market_order_id, request.qty, next_arrival_index_++)) [[unlikely]] {
      throw std::logic_error("failed to add auction order to book");
    }
    emitMarketUpdate({simex::common::MarketUpdateType::ADD,
                      request.ticker_id,
                      market_order_id,
                      request.side,
                      request.price_ticks,
                      request.qty,
                      request.qty,
                      request.rx_time});
    return true;
  }

  auto leaves_qty = request.qty;
  book_.matchFast(
      request.side, request.order_type, request.price_ticks, request.qty,
      [&](const MEOrderBook::PassiveFillView &passive_fill) {
        leaves_qty -= passive_fill.fill_qty;
        const auto price = tradePrice(request, passive_fill.price_ticks);
        const auto passive_clearing = clearingOrder(passive_fill);
        if (!front_clearing_->onAggressiveFill(active_clearing, passive_fill.fill_qty) ||
            !front_clearing_->onFill(passive_clearing, passive_fill.fill_qty)) [[unlikely]] {
          throw std::logic_error("front clearing rejected a matched fill");
        }
        emitResponse({simex::common::ResponseType::FILLED,
                      simex::common::ReasonCode::NONE,
                      request.client_id,
                      request.ticker_id,
                      request.client_order_id,
                      market_order_id,
                      request.side,
                      request.position_effect,
                      price,
                      passive_fill.fill_qty,
                      leaves_qty});
        emitResponse({simex::common::ResponseType::FILLED,
                      simex::common::ReasonCode::NONE,
                      passive_fill.client_id,
                      passive_fill.ticker_id,
                      passive_fill.client_order_id,
                      passive_fill.market_order_id,
                      passive_fill.side,
                      passive_fill.position_effect,
                      price,
                      passive_fill.fill_qty,
                      passive_fill.remaining_after_fill});
        emitMarketUpdate({simex::common::MarketUpdateType::TRADE,
                          request.ticker_id,
                          simex::common::INVALID_ORDER_ID,
                          request.side,
                          price,
                          passive_fill.fill_qty,
                          0,
                          request.rx_time});
        if (passive_fill.fully_filled) {
          emitMarketUpdate({simex::common::MarketUpdateType::CANCEL,
                            passive_fill.ticker_id,
                            passive_fill.market_order_id,
                            passive_fill.side,
                            passive_fill.price_ticks,
                            passive_fill.fill_qty,
                            0,
                            passive_fill.rx_time});
        } else {
          emitMarketUpdate({simex::common::MarketUpdateType::MODIFY,
                            passive_fill.ticker_id,
                            passive_fill.market_order_id,
                            passive_fill.side,
                            passive_fill.price_ticks,
                            passive_fill.fill_qty,
                            passive_fill.remaining_after_fill,
                            passive_fill.rx_time});
        }
        previous_trade_price_ = price;
      });

  if (leaves_qty > 0) {
    if (request.order_type == simex::common::OrderType::LIMIT &&
        request.time_in_force == simex::common::TimeInForce::DAY) [[likely]] {
      front_clearing_->commitResting(active_clearing);
      if (!book_.addOrder(request, market_order_id, leaves_qty, next_arrival_index_++))
          [[unlikely]] {
        throw std::logic_error("failed to add validated order to book");
      }
      emitMarketUpdate({simex::common::MarketUpdateType::ADD,
                        request.ticker_id,
                        market_order_id,
                        request.side,
                        request.price_ticks,
                        leaves_qty,
                        leaves_qty,
                        request.rx_time});
    } else {
      front_clearing_->releaseRemainder(active_clearing);
      emitResponse({simex::common::ResponseType::CANCELED,
                    simex::common::ReasonCode::NONE,
                    request.client_id,
                    request.ticker_id,
                    request.client_order_id,
                    market_order_id,
                    request.side,
                    request.position_effect,
                    request.price_ticks,
                    0,
                    0});
    }
  }
  return true;
}

auto MatchingEngine::processCancel(const ClientRequest &request) -> bool {
  if (phase_ != simex::common::SessionPhase::CONTINUOUS &&
      phase_ != simex::common::SessionPhase::AUCTION_SUBMIT) [[unlikely]] {
    emitResponse({simex::common::ResponseType::CANCEL_REJECTED,
                  simex::common::ReasonCode::SESSION_CLOSED,
                  request.client_id,
                  request.ticker_id,
                  request.client_order_id,
                  simex::common::INVALID_ORDER_ID,
                  request.side,
                  request.position_effect,
                  simex::common::INVALID_PRICE_TICKS,
                  0,
                  0});
    return true;
  }
  front_clearing_->prefetchOrder(request.client_id, request.client_order_id);
  const bool found = book_.cancelWith(
      request.client_id, request.client_order_id,
      [&](const MEOrderBook::CanceledOrderView &canceled) {
        if (!front_clearing_->onCancel(clearingOrder(canceled), canceled.leaves_qty)) [[unlikely]] {
          throw std::logic_error("front clearing failed to release canceled order");
        }
        emitResponse({simex::common::ResponseType::CANCELED,
                      simex::common::ReasonCode::NONE,
                      canceled.client_id,
                      canceled.ticker_id,
                      canceled.client_order_id,
                      canceled.market_order_id,
                      canceled.side,
                      canceled.position_effect,
                      canceled.price_ticks,
                      0,
                      0});
        emitMarketUpdate({simex::common::MarketUpdateType::CANCEL,
                          canceled.ticker_id,
                          canceled.market_order_id,
                          canceled.side,
                          canceled.price_ticks,
                          canceled.leaves_qty,
                          0,
                          canceled.rx_time});
      });
  if (!found) [[unlikely]] {
    emitResponse({simex::common::ResponseType::CANCEL_REJECTED,
                  simex::common::ReasonCode::ORDER_NOT_FOUND,
                  request.client_id,
                  request.ticker_id,
                  request.client_order_id,
                  simex::common::INVALID_ORDER_ID,
                  request.side,
                  request.position_effect,
                  simex::common::INVALID_PRICE_TICKS,
                  0,
                  0});
  }
  return true;
}

}  // namespace simex::exchange
