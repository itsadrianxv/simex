#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace simex::common {

/// Cache-line size assumed for false-sharing isolation on x86-64 / ARM64.
inline constexpr std::size_t kCacheLineSize = 64;

/// Architecture-portable spin-wait hint for bounded polling loops.
inline auto cpuRelax() noexcept -> void {
#if defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#else
  std::this_thread::yield();
#endif
}

/// A bounded single-producer/single-consumer wait-free ring buffer.
///
/// Supports any positive capacity while rounding internal storage up to a
/// power of two so slot indexing uses a single bitwise AND instead of 64-bit
/// integer division. Producer and consumer indices live on separate cache
/// lines with cached peer-index shadows to avoid cross-core cache-coherence
/// traffic on steady-state pushes and pops.
template <typename T>
class LFQueue final {
 public:
  explicit LFQueue(std::size_t capacity)
      : capacity_(capacity),
        slot_count_(capacity == 0 ? 0 : std::bit_ceil(capacity)),
        mask_(slot_count_ == 0 ? 0 : slot_count_ - 1) {
    if (capacity == 0) throw std::invalid_argument("Queue capacity must be positive");
    const std::size_t bytes = slot_count_ * sizeof(Slot);
    constexpr std::size_t alignment = alignof(Slot) > kCacheLineSize ? alignof(Slot) : kCacheLineSize;
    slots_ = static_cast<Slot *>(::operator new(bytes, std::align_val_t{alignment}));
    // Pre-fault pages at startup to avoid runtime minor page faults on the hot path.
    std::memset(slots_, 0, bytes);
  }

  ~LFQueue() {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      const std::size_t r = read_index_.load(std::memory_order_relaxed);
      const std::size_t w = write_index_.load(std::memory_order_relaxed);
      for (std::size_t i = r; i != w; ++i) {
        std::destroy_at(slotPtr(i & mask_));
      }
    }
    constexpr std::size_t alignment = alignof(Slot) > kCacheLineSize ? alignof(Slot) : kCacheLineSize;
    ::operator delete(slots_, std::align_val_t{alignment});
  }

  LFQueue(const LFQueue &) = delete;
  LFQueue(LFQueue &&) = delete;
  auto operator=(const LFQueue &) -> LFQueue & = delete;
  auto operator=(LFQueue &&) -> LFQueue & = delete;

  [[nodiscard]] auto capacity() const noexcept -> std::size_t { return capacity_; }

  [[nodiscard]] auto size() const noexcept -> std::size_t {
    const std::size_t r = read_index_.load(std::memory_order_acquire);
    const std::size_t w = write_index_.load(std::memory_order_acquire);
    const std::size_t diff = w >= r ? (w - r) : 0;
    return diff > capacity_ ? capacity_ : diff;
  }

  [[nodiscard]] auto empty() const noexcept -> bool {
    return read_index_.load(std::memory_order_acquire) ==
           write_index_.load(std::memory_order_acquire);
  }

  [[nodiscard]] auto full() const noexcept -> bool { return size() >= capacity_; }

  auto tryPush(const T &value) noexcept(std::is_nothrow_copy_constructible_v<T> &&
                                        std::is_nothrow_copy_assignable_v<T>) -> bool {
    return emplaceImpl(value);
  }

  auto tryPush(T &&value) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                   std::is_nothrow_move_assignable_v<T>) -> bool {
    return emplaceImpl(std::move(value));
  }

  template <typename... Args>
  auto tryEmplace(Args &&...args) noexcept(std::is_nothrow_constructible_v<T, Args...>) -> bool {
    return emplaceImpl(std::forward<Args>(args)...);
  }

  auto tryPop(T *value) noexcept(std::is_nothrow_move_assignable_v<T>) -> bool {
    if (value == nullptr) [[unlikely]] {
      return false;
    }
    const std::size_t r = read_index_.load(std::memory_order_relaxed);
    if (r == cached_write_) [[unlikely]] {
      cached_write_ = write_index_.load(std::memory_order_acquire);
      if (r == cached_write_) {
        return false;
      }
    }
    T *slot = slotPtr(r & mask_);
    *value = std::move(*slot);
    if constexpr (!std::is_trivially_destructible_v<T>) {
      std::destroy_at(slot);
    }
    read_index_.store(r + 1, std::memory_order_release);
    return true;
  }

  /// Consume up to `max_count` items in FIFO order without copying into a
  /// stack temporary, publishing `read_index_` once for the batch.
  /// `fn(const T&)` returns `true` to continue draining or `false` to stop early.
  template <typename Fn>
  auto tryDrainBatch(std::size_t max_count, Fn &&fn) -> std::size_t {
    if (max_count == 0) return 0;
    const std::size_t r = read_index_.load(std::memory_order_relaxed);
    if (r == cached_write_) {
      cached_write_ = write_index_.load(std::memory_order_acquire);
      if (r == cached_write_) {
        return 0;
      }
    }
    const std::size_t available = cached_write_ - r;
    const std::size_t to_drain = available < max_count ? available : max_count;
    std::size_t drained = 0;
    try {
      for (; drained < to_drain; ++drained) {
        T *slot = slotPtr((r + drained) & mask_);
        const bool keep_going = fn(static_cast<const T &>(*slot));
        if constexpr (!std::is_trivially_destructible_v<T>) {
          std::destroy_at(slot);
        }
        if (!keep_going) {
          ++drained;
          break;
        }
      }
    } catch (...) {
      read_index_.store(r + drained, std::memory_order_release);
      throw;
    }
    read_index_.store(r + drained, std::memory_order_release);
    return drained;
  }

  /// Single-threaded batch drain for thread-private internal queues.
  /// Invokes fn(const T&) for each element in FIFO order, then resets the ring
  /// indices back to slot 0 so subsequent writes reuse the hot L1d prefix
  /// instead of streaming linearly through the entire backing array.
  template <typename Fn>
  auto drainSingleThreaded(Fn &&fn) -> std::size_t {
    const std::size_t r = read_index_.load(std::memory_order_relaxed);
    const std::size_t w = write_index_.load(std::memory_order_relaxed);
    const std::size_t count = w - r;
    if (count == 0) return 0;
    std::size_t i = r;
    try {
      for (; i != w; ++i) {
        T *slot = slotPtr(i & mask_);
        fn(static_cast<const T &>(*slot));
        if constexpr (!std::is_trivially_destructible_v<T>) {
          std::destroy_at(slot);
        }
      }
    } catch (...) {
      read_index_.store(i, std::memory_order_relaxed);
      cached_read_ = i;
      throw;
    }
    read_index_.store(0, std::memory_order_relaxed);
    write_index_.store(0, std::memory_order_relaxed);
    cached_read_ = 0;
    cached_write_ = 0;
    return count;
  }

  /// Single-threaded indexed access for thread-private internal queues before reset.
  [[nodiscard]] auto sizeSingleThreaded() const noexcept -> std::size_t {
    return write_index_.load(std::memory_order_relaxed) -
           read_index_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] auto atSingleThreaded(std::size_t offset) noexcept -> const T & {
    const std::size_t r = read_index_.load(std::memory_order_relaxed);
    return *slotPtr((r + offset) & mask_);
  }

  auto clearSingleThreaded() noexcept -> void {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      const std::size_t r = read_index_.load(std::memory_order_relaxed);
      const std::size_t w = write_index_.load(std::memory_order_relaxed);
      for (std::size_t i = r; i != w; ++i) {
        std::destroy_at(slotPtr(i & mask_));
      }
    }
    read_index_.store(0, std::memory_order_relaxed);
    write_index_.store(0, std::memory_order_relaxed);
    cached_read_ = 0;
    cached_write_ = 0;
  }

  /// Push `count` items generated by `producer(std::size_t index) -> const T&`
  /// with a single space check and a single release store to write_index_.
  template <typename ProducerFn>
  auto tryPushBatch(std::size_t count, ProducerFn &&producer) -> bool {
    if (count == 0) return true;
    if (count > capacity_) [[unlikely]] {
      return false;
    }
    const std::size_t w = write_index_.load(std::memory_order_relaxed);
    if (w - cached_read_ + count > capacity_) [[unlikely]] {
      cached_read_ = read_index_.load(std::memory_order_acquire);
      if (w - cached_read_ + count > capacity_) {
        return false;
      }
    }
    std::size_t constructed = 0;
    try {
      for (; constructed < count; ++constructed) {
        T *slot = reinterpret_cast<T *>(slots_[(w + constructed) & mask_].storage);
        std::construct_at(slot, producer(constructed));
      }
    } catch (...) {
      if constexpr (!std::is_trivially_destructible_v<T>) {
        for (std::size_t j = 0; j < constructed; ++j) {
          std::destroy_at(slotPtr((w + j) & mask_));
        }
      }
      throw;
    }
    write_index_.store(w + count, std::memory_order_release);
    return true;
  }

 private:
  static constexpr std::size_t kSlotAlignment =
      sizeof(T) >= 32 ? (alignof(T) > kCacheLineSize ? alignof(T) : kCacheLineSize) : alignof(T);
  struct alignas(kSlotAlignment) Slot {
    alignas(T) std::byte storage[sizeof(T)];
  };

  template <typename... Args>
  auto emplaceImpl(Args &&...args) -> bool {
    const std::size_t w = write_index_.load(std::memory_order_relaxed);
    if (w - cached_read_ == capacity_) [[unlikely]] {
      cached_read_ = read_index_.load(std::memory_order_acquire);
      if (w - cached_read_ == capacity_) {
        return false;
      }
    }
    T *slot = reinterpret_cast<T *>(slots_[w & mask_].storage);
    std::construct_at(slot, std::forward<Args>(args)...);
    write_index_.store(w + 1, std::memory_order_release);
    return true;
  }

  [[nodiscard]] auto slotPtr(std::size_t idx) noexcept -> T * {
    return std::launder(reinterpret_cast<T *>(slots_[idx].storage));
  }

  // Immutable metadata on its own cache line.
  alignas(kCacheLineSize) Slot *slots_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t slot_count_ = 0;
  std::size_t mask_ = 0;

  // Producer-only cache line.
  alignas(kCacheLineSize) std::atomic<std::size_t> write_index_{0};
  std::size_t cached_read_{0};

  // Consumer-only cache line.
  alignas(kCacheLineSize) std::atomic<std::size_t> read_index_{0};
  std::size_t cached_write_{0};
};

}  // namespace simex::common
