#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <utility>

#include "common/macros.h"

namespace simex::common {

/// Fixed-capacity O(1) object pool backed by a 64-byte-aligned contiguous slab.
///
/// Freed slots are linked through an intrusive LIFO free-list overlaid onto
/// unused slot storage (zero per-slot metadata overhead), while never-used
/// slots are handed out sequentially via a bump index so construction avoids
/// touching unused memory and steady-state allocate/deallocate stays O(1)
/// with L1d-hot temporal locality.
template <typename T>
class MemPool final {
  static_assert(std::is_trivially_destructible_v<T>,
                "MemPool requires trivially destructible element types");

 public:
  static constexpr std::uint32_t kInvalidIndex = ~std::uint32_t{0};

  explicit MemPool(std::size_t num_elems) : capacity_(num_elems) {
    if (capacity_ > 0) {
      constexpr std::size_t alignment = alignof(Slot) > 64 ? alignof(Slot) : 64;
      store_ = static_cast<Slot *>(
          ::operator new(capacity_ * sizeof(Slot), std::align_val_t{alignment}));
    }
  }

  ~MemPool() {
    if (store_ != nullptr) {
      constexpr std::size_t alignment = alignof(Slot) > 64 ? alignof(Slot) : 64;
      ::operator delete(store_, std::align_val_t{alignment});
    }
  }

  /// Allocate an object in O(1) time from the LIFO free-list or bump frontier.
  template <typename... Args>
  auto allocate(Args &&...args) noexcept(std::is_nothrow_constructible_v<T, Args...>) -> T * {
    Slot *slot = nullptr;
    if (free_head_ != nullptr) [[likely]] {
      slot = free_head_;
      free_head_ = slot->next_free;
    } else {
      SIMEX_ASSERT(bump_index_ < capacity_, "Memory Pool out of space.");
      slot = &store_[bump_index_++];
    }
    return std::construct_at(reinterpret_cast<T *>(slot->storage), std::forward<Args>(args)...);
  }

  /// Return an object to the pool in O(1) time without calling its destructor.
  auto deallocate(const T *elem) noexcept -> void {
    const auto byte_offset = reinterpret_cast<const std::byte *>(elem) -
                             reinterpret_cast<const std::byte *>(store_);
    SIMEX_ASSERT(byte_offset >= 0 &&
                     static_cast<std::size_t>(byte_offset) % sizeof(Slot) == 0 &&
                     static_cast<std::size_t>(byte_offset) / sizeof(Slot) < capacity_,
                 "Element being deallocated does not belong to this Memory pool.");
    Slot *slot = &store_[static_cast<std::size_t>(byte_offset) / sizeof(Slot)];
    slot->next_free = free_head_;
    free_head_ = slot;
  }

  /// Reset all slots to free in O(1) time (for trivially destructible T).
  auto reset() noexcept -> void {
    free_head_ = nullptr;
    bump_index_ = 0;
  }

  [[nodiscard]] auto indexOf(const T *elem) const noexcept -> std::uint32_t {
    const auto byte_offset = reinterpret_cast<const std::byte *>(elem) -
                             reinterpret_cast<const std::byte *>(store_);
    return static_cast<std::uint32_t>(static_cast<std::size_t>(byte_offset) / sizeof(Slot));
  }

  [[nodiscard]] auto atIndex(std::uint32_t index) noexcept -> T * {
    return std::launder(reinterpret_cast<T *>(store_[index].storage));
  }

  [[nodiscard]] auto atIndex(std::uint32_t index) const noexcept -> const T * {
    return std::launder(reinterpret_cast<const T *>(store_[index].storage));
  }

  [[nodiscard]] auto capacity() const noexcept -> std::size_t { return capacity_; }

  MemPool() = delete;
  MemPool(const MemPool &) = delete;
  MemPool(const MemPool &&) = delete;
  auto operator=(const MemPool &) = delete;
  auto operator=(const MemPool &&) = delete;

 private:
  union Slot {
    alignas(T) std::byte storage[sizeof(T)];
    Slot *next_free;
  };
  static_assert(sizeof(Slot) >= sizeof(Slot *));

  Slot *store_ = nullptr;
  Slot *free_head_ = nullptr;
  std::size_t bump_index_ = 0;
  std::size_t capacity_ = 0;
};

}  // namespace simex::common
