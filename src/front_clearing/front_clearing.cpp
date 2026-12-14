#include "front_clearing/front_clearing.h"

#include <algorithm>
#include <limits>
#include <sstream>
#include <utility>

namespace simex::exchange {

FrontClearing::FrontClearing() : reservations_(256) {
  // Reserve full direct-account capacity up front so AccountState pointers held
  // by ActiveAggressive stay stable even if higher client IDs arrive later.
  direct_accounts_.reserve(kDirectAccountLimit);
}

auto FrontClearing::growOrOverflowAccount(simex::common::ClientId client_id) -> AccountState & {
  if (client_id < kDirectAccountLimit) {
    if (client_id >= direct_accounts_.size()) {
      const std::size_t new_size =
          std::min(kDirectAccountLimit, std::max<std::size_t>(64, client_id + 64));
      direct_accounts_.resize(new_size);
      direct_present_.resize(new_size, 0);
    }
    if (!direct_present_[client_id]) {
      direct_present_[client_id] = 1;
      active_direct_ids_.push_back(client_id);
    }
    return direct_accounts_[client_id];
  }
  return overflow_accounts_[client_id];
}

auto FrontClearing::findAccount(simex::common::ClientId client_id) noexcept -> AccountState * {
  if (client_id < kDirectAccountLimit) [[likely]] {
    if (client_id < direct_present_.size() && direct_present_[client_id]) {
      return &direct_accounts_[client_id];
    }
    return nullptr;
  }
  const auto it = overflow_accounts_.find(client_id);
  return it == overflow_accounts_.end() ? nullptr : &it->second;
}

auto FrontClearing::findAccount(simex::common::ClientId client_id) const noexcept
    -> const AccountState * {
  if (client_id < kDirectAccountLimit) [[likely]] {
    if (client_id < direct_present_.size() && direct_present_[client_id]) {
      return &direct_accounts_[client_id];
    }
    return nullptr;
  }
  const auto it = overflow_accounts_.find(client_id);
  return it == overflow_accounts_.end() ? nullptr : &it->second;
}

auto FrontClearing::beginAggressive(const ClearingOrder &order, ActiveAggressive *out)
    -> ClearingAdmission {
  if (order.client_id == simex::common::INVALID_CLIENT_ID ||
      order.client_order_id == simex::common::INVALID_ORDER_ID || order.qty == 0) [[unlikely]] {
    return {false, simex::common::ReasonCode::INVALID_QTY};
  }

  if (reservations_.containsWithHint(order.client_id, order.client_order_id, &out->slot_hint))
      [[unlikely]] {
    return {false, simex::common::ReasonCode::DUPLICATE_ORDER_ID};
  }

  out->client_id = order.client_id;
  out->client_order_id = order.client_order_id;
  out->remaining = order.qty;
  out->side = order.side;

  if (order.position_effect == simex::common::PositionEffect::OPEN) [[likely]] {
    out->is_open = true;
    out->close_bucket = 0;
    out->account_ptr = &getOrCreateAccount(order.client_id);
    return {true, simex::common::ReasonCode::NONE};
  }

  auto *account_state = findAccount(order.client_id);
  const std::size_t bucket = closeBucket(order.side, order.position_effect);
  if (account_state == nullptr || account_state->pos[bucket] < account_state->frozen[bucket] ||
      account_state->pos[bucket] - account_state->frozen[bucket] < order.qty) {
    return {false, order.position_effect == simex::common::PositionEffect::CLOSE_TODAY
                       ? simex::common::ReasonCode::INSUFFICIENT_CLOSE_TODAY
                       : simex::common::ReasonCode::INSUFFICIENT_CLOSE_YESTERDAY};
  }

  account_state->frozen[bucket] += order.qty;
  out->is_open = false;
  out->close_bucket = static_cast<std::uint8_t>(bucket);
  out->account_ptr = account_state;
  return {true, simex::common::ReasonCode::NONE};
}

auto FrontClearing::validateAndReserve(const ClearingOrder &order) -> ClearingAdmission {
  if (order.client_id == simex::common::INVALID_CLIENT_ID ||
      order.client_order_id == simex::common::INVALID_ORDER_ID || order.qty == 0) [[unlikely]] {
    return {false, simex::common::ReasonCode::INVALID_QTY};
  }

  if (order.position_effect == simex::common::PositionEffect::OPEN) [[likely]] {
    if (!reservations_.tryInsert(order.client_id, order.client_order_id, order.qty)) [[unlikely]] {
      return {false, simex::common::ReasonCode::DUPLICATE_ORDER_ID};
    }
    (void)getOrCreateAccount(order.client_id);
    return {true, simex::common::ReasonCode::NONE};
  }

  if (reservations_.contains(order.client_id, order.client_order_id)) [[unlikely]] {
    return {false, simex::common::ReasonCode::DUPLICATE_ORDER_ID};
  }

  auto *account_state = findAccount(order.client_id);
  const std::size_t bucket = closeBucket(order.side, order.position_effect);
  if (account_state == nullptr || account_state->pos[bucket] < account_state->frozen[bucket] ||
      account_state->pos[bucket] - account_state->frozen[bucket] < order.qty) {
    return {false, order.position_effect == simex::common::PositionEffect::CLOSE_TODAY
                       ? simex::common::ReasonCode::INSUFFICIENT_CLOSE_TODAY
                       : simex::common::ReasonCode::INSUFFICIENT_CLOSE_YESTERDAY};
  }

  account_state->frozen[bucket] += order.qty;
  reservations_.tryInsert(order.client_id, order.client_order_id, order.qty);
  return {true, simex::common::ReasonCode::NONE};
}

auto FrontClearing::onFill(const ClearingOrder &order, simex::common::Qty fill_qty) -> bool {
  if (fill_qty == 0 || fill_qty > order.qty) [[unlikely]] {
    return false;
  }

  auto *remaining = reservations_.find(order.client_id, order.client_order_id);
  if (remaining == nullptr || *remaining < fill_qty) [[unlikely]] {
    return false;
  }

  auto &account_state = getOrCreateAccount(order.client_id);
  if (order.position_effect == simex::common::PositionEffect::OPEN) [[likely]] {
    const std::size_t open_bucket = (order.side == simex::common::Side::BUY) ? 1U : 0U;
    account_state.pos[open_bucket] += fill_qty;
  } else {
    const std::size_t bucket = closeBucket(order.side, order.position_effect);
    if (account_state.pos[bucket] < fill_qty) [[unlikely]] {
      return false;
    }
    account_state.pos[bucket] -= fill_qty;
    account_state.frozen[bucket] -= fill_qty;
  }

  *remaining -= fill_qty;
  if (*remaining == 0) {
    reservations_.eraseByValuePtr(remaining);
  }
  return true;
}

auto FrontClearing::onCancel(const ClearingOrder &order, simex::common::Qty leaves_qty) -> bool {
  auto *remaining = reservations_.find(order.client_id, order.client_order_id);
  if (remaining == nullptr) [[unlikely]] {
    return order.position_effect == simex::common::PositionEffect::OPEN && leaves_qty == 0;
  }
  if (*remaining != leaves_qty) [[unlikely]] {
    return false;
  }

  if (order.position_effect != simex::common::PositionEffect::OPEN) [[unlikely]] {
    auto &account_state = getOrCreateAccount(order.client_id);
    const std::size_t bucket = closeBucket(order.side, order.position_effect);
    account_state.frozen[bucket] -= leaves_qty;
  }
  reservations_.eraseByValuePtr(remaining);
  return true;
}

auto FrontClearing::onTradingDayRollover() -> bool {
  if (!reservations_.empty()) {
    return false;
  }
  const auto roll = [](AccountState &st) {
    st.pos[3] = st.pos[1];  // long_yesterday = long_today
    st.pos[2] = st.pos[0];  // short_yesterday = short_today
    st.pos[1] = 0;          // long_today = 0
    st.pos[0] = 0;          // short_today = 0
    st.frozen[0] = 0;
    st.frozen[1] = 0;
    st.frozen[2] = 0;
    st.frozen[3] = 0;
  };
  for (const auto cid : active_direct_ids_) {
    roll(direct_accounts_[cid]);
  }
  for (auto &[client_id, account_state] : overflow_accounts_) {
    (void)client_id;
    roll(account_state);
  }
  return true;
}

auto FrontClearing::seedPosition(simex::common::ClientId client_id,
                                 const PositionState &position) -> bool {
  if (client_id == simex::common::INVALID_CLIENT_ID) return false;
  if (reservations_.hasClient(client_id)) return false;
  auto &account_state = getOrCreateAccount(client_id);
  if (account_state.frozen[0] != 0 || account_state.frozen[1] != 0 ||
      account_state.frozen[2] != 0 || account_state.frozen[3] != 0) {
    return false;
  }
  account_state.pos[1] = position.long_today;
  account_state.pos[3] = position.long_yesterday;
  account_state.pos[0] = position.short_today;
  account_state.pos[2] = position.short_yesterday;
  return true;
}

auto FrontClearing::canonicalState() const -> std::string {
  std::vector<simex::common::ClientId> client_ids;
  client_ids.reserve(active_direct_ids_.size() + overflow_accounts_.size());
  for (const auto cid : active_direct_ids_) client_ids.push_back(cid);
  for (const auto &[client_id, account_state] : overflow_accounts_) {
    (void)account_state;
    client_ids.push_back(client_id);
  }
  std::sort(client_ids.begin(), client_ids.end());

  std::ostringstream output;
  for (const auto client_id : client_ids) {
    const auto *st = findAccount(client_id);
    // Original order: long_today, long_yesterday, short_today, short_yesterday,
    // frozen_long_today, frozen_long_yesterday, frozen_short_today, frozen_short_yesterday.
    output << client_id << ':' << st->pos[1] << ':' << st->pos[3] << ':' << st->pos[0] << ':'
           << st->pos[2] << ':' << st->frozen[1] << ':' << st->frozen[3] << ':' << st->frozen[0]
           << ':' << st->frozen[2] << ';';
  }

  struct ResEntry {
    simex::common::ClientId client_id;
    simex::common::ClientOrderId client_order_id;
    std::uint32_t remaining;
  };
  std::vector<ResEntry> entries;
  entries.reserve(reservations_.size());
  reservations_.forEach([&](simex::common::ClientId cid, simex::common::ClientOrderId oid,
                            std::uint32_t rem) { entries.push_back({cid, oid, rem}); });
  std::sort(entries.begin(), entries.end(), [](const auto &left, const auto &right) {
    if (left.client_id != right.client_id) return left.client_id < right.client_id;
    return left.client_order_id < right.client_order_id;
  });
  for (const auto &entry : entries) {
    output << 'r' << entry.client_id << ':' << entry.client_order_id << ':' << entry.remaining
           << ';';
  }
  return output.str();
}

auto FrontClearing::position(simex::common::ClientId client_id) const noexcept -> PositionState {
  const auto *st = findAccount(client_id);
  return st == nullptr ? PositionState{} : toPositionState(*st);
}

auto FrontClearing::frozenCloseToday(simex::common::ClientId client_id,
                                     simex::common::Side side) const noexcept
    -> simex::common::Qty {
  const auto *st = findAccount(client_id);
  if (st == nullptr) return 0;
  return st->frozen[side == simex::common::Side::BUY ? 0U : 1U];
}

auto FrontClearing::frozenCloseYesterday(simex::common::ClientId client_id,
                                         simex::common::Side side) const noexcept
    -> simex::common::Qty {
  const auto *st = findAccount(client_id);
  if (st == nullptr) return 0;
  return st->frozen[side == simex::common::Side::BUY ? 2U : 3U];
}

}  // namespace simex::exchange
