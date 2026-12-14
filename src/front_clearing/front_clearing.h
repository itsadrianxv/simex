#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/flat_hash_map.h"
#include "common/reason_code.h"
#include "common/types.h"

namespace simex::exchange {

struct PositionState final {
  simex::common::Qty long_today = 0;
  simex::common::Qty long_yesterday = 0;
  simex::common::Qty short_today = 0;
  simex::common::Qty short_yesterday = 0;
};

struct ClearingOrder final {
  simex::common::ClientId client_id = simex::common::INVALID_CLIENT_ID;
  simex::common::ClientOrderId client_order_id = simex::common::INVALID_ORDER_ID;
  simex::common::Side side = simex::common::Side::BUY;
  simex::common::PositionEffect position_effect = simex::common::PositionEffect::OPEN;
  simex::common::Qty qty = 0;
};

struct ClearingAdmission final {
  bool accepted = false;
  simex::common::ReasonCode reason = simex::common::ReasonCode::NONE;
};

/// Thin today/yesterday position reservation owned by the matching thread.
///
/// Accounts for dense client IDs (`< kDirectAccountLimit`) live in a flat
/// direct-indexed array for single-instruction L1d lookup, while live order
/// reservations live in a 16-byte-per-slot zero-tombstone ClientOrderMap so
/// steady-state validate/fill/cancel performs zero heap allocation.
class FrontClearing final {
 public:
  using ReservationHint = simex::common::ClientOrderMap<0>::SlotHint;

  struct ActiveAggressive final {
    simex::common::ClientId client_id = simex::common::INVALID_CLIENT_ID;
    simex::common::ClientOrderId client_order_id = simex::common::INVALID_ORDER_ID;
    simex::common::Qty remaining = 0;
    simex::common::Side side = simex::common::Side::BUY;
    bool is_open = true;
    std::uint8_t close_bucket = 0;
    ReservationHint slot_hint{};
    void *account_ptr = nullptr;
  };

  FrontClearing();

  auto validateAndReserve(const ClearingOrder &order) -> ClearingAdmission;
  auto beginAggressive(const ClearingOrder &order, ActiveAggressive *out) -> ClearingAdmission;

  /// Prefetch reservation hash-table lines for an upcoming cancel/fill lookup.
  auto prefetchOrder(simex::common::ClientId client_id,
                     simex::common::ClientOrderId client_order_id) const noexcept -> void {
    reservations_.prefetch(client_id, client_order_id);
  }

  [[gnu::always_inline]] inline auto onAggressiveFill(ActiveAggressive &active,
                                                      simex::common::Qty fill_qty) noexcept
      -> bool {
    if (fill_qty == 0 || fill_qty > active.remaining) [[unlikely]] {
      return false;
    }
    auto *acct = static_cast<AccountState *>(active.account_ptr);
    if (active.is_open) [[likely]] {
      const std::size_t open_bucket = (active.side == simex::common::Side::BUY) ? 1U : 0U;
      acct->pos[open_bucket] += fill_qty;
    } else {
      const std::size_t bucket = active.close_bucket;
      if (acct->pos[bucket] < fill_qty) [[unlikely]] {
        return false;
      }
      acct->pos[bucket] -= fill_qty;
      acct->frozen[bucket] -= fill_qty;
    }
    active.remaining -= fill_qty;
    return true;
  }

  [[gnu::always_inline]] inline auto commitResting(const ActiveAggressive &active) -> void {
    reservations_.insertWithHint(active.client_id, active.client_order_id, active.remaining,
                                 active.slot_hint);
  }

  [[gnu::always_inline]] inline auto releaseRemainder(const ActiveAggressive &active) noexcept
      -> void {
    if (!active.is_open) [[unlikely]] {
      auto *acct = static_cast<AccountState *>(active.account_ptr);
      acct->frozen[active.close_bucket] -= active.remaining;
    }
  }

  auto onFill(const ClearingOrder &order, simex::common::Qty fill_qty) -> bool;
  auto onCancel(const ClearingOrder &order, simex::common::Qty leaves_qty) -> bool;
  auto onTradingDayRollover() -> bool;
  auto seedPosition(simex::common::ClientId client_id, const PositionState &position) -> bool;
  [[nodiscard]] auto canonicalState() const -> std::string;

  [[nodiscard]] auto position(simex::common::ClientId client_id) const noexcept -> PositionState;
  [[nodiscard]] auto frozenCloseToday(simex::common::ClientId client_id,
                                      simex::common::Side side) const noexcept
      -> simex::common::Qty;
  [[nodiscard]] auto frozenCloseYesterday(simex::common::ClientId client_id,
                                          simex::common::Side side) const noexcept
      -> simex::common::Qty;

 private:
  static constexpr std::size_t kDirectAccountLimit = 4096;

  /// Compact 32-byte account state (2 accounts per 64-byte cache line).
  /// Indexed by close bucket:
  ///   0 = short_today     (CLOSE_TODAY + BUY)
  ///   1 = long_today      (CLOSE_TODAY + SELL)
  ///   2 = short_yesterday (CLOSE_YESTERDAY + BUY)
  ///   3 = long_yesterday  (CLOSE_YESTERDAY + SELL)
  struct AccountState final {
    simex::common::Qty pos[4]{0, 0, 0, 0};
    simex::common::Qty frozen[4]{0, 0, 0, 0};
  };
  static_assert(sizeof(AccountState) == 32);

  static constexpr auto closeBucket(simex::common::Side side,
                                    simex::common::PositionEffect effect) noexcept -> std::size_t {
    const std::size_t is_yesterday =
        (effect == simex::common::PositionEffect::CLOSE_YESTERDAY) ? 2U : 0U;
    const std::size_t is_sell = (side == simex::common::Side::SELL) ? 1U : 0U;
    return is_yesterday | is_sell;
  }

  static constexpr auto toPositionState(const AccountState &st) noexcept -> PositionState {
    return {st.pos[1], st.pos[3], st.pos[0], st.pos[2]};
  }

  [[gnu::noinline, gnu::cold]] auto growOrOverflowAccount(simex::common::ClientId client_id)
      -> AccountState &;

  [[gnu::always_inline]] inline auto getOrCreateAccount(simex::common::ClientId client_id)
      -> AccountState & {
    if (client_id < direct_present_.size() && direct_present_[client_id]) [[likely]] {
      return direct_accounts_[client_id];
    }
    return growOrOverflowAccount(client_id);
  }
  [[nodiscard]] auto findAccount(simex::common::ClientId client_id) noexcept -> AccountState *;
  [[nodiscard]] auto findAccount(simex::common::ClientId client_id) const noexcept
      -> const AccountState *;

  std::vector<AccountState> direct_accounts_;
  std::vector<std::uint8_t> direct_present_;
  std::vector<simex::common::ClientId> active_direct_ids_;
  std::unordered_map<simex::common::ClientId, AccountState> overflow_accounts_;
  // Live reservation remaining quantity is always > 0, so 0 is the empty sentinel.
  simex::common::ClientOrderMap<0> reservations_;
};

}  // namespace simex::exchange
