#pragma once

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "common/types.h"

namespace simex::common {

/// Zero-tombstone open-addressing flat hash map for 64-bit integer keys
/// (e.g. MarketOrderId -> uint32_t pool index) with Fibonacci shift hashing
/// and Knuth backward-shift deletion.
template <typename Key, typename Value, Value kEmptyValue>
class FlatIntMap final {
  static_assert(std::is_trivially_copyable_v<Key> && std::is_trivially_copyable_v<Value>,
                "FlatIntMap requires trivially copyable Key and Value types");

 public:
  struct Slot final {
    Key key{};
    Value value = kEmptyValue;
  };

  explicit FlatIntMap(std::size_t initial_capacity = 64) {
    rehash(std::bit_ceil(initial_capacity < 16 ? 16 : initial_capacity));
  }

  ~FlatIntMap() { deallocate(slots_); }

  FlatIntMap(const FlatIntMap &) = delete;
  auto operator=(const FlatIntMap &) -> FlatIntMap & = delete;

  [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }
  [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }

  auto reserve(std::size_t expected_elements) -> void {
    const std::size_t needed = expected_elements * 2 + 16;
    if (needed > capacity_) rehash(std::bit_ceil(needed));
  }

  auto clear() noexcept -> void {
    if (size_ == 0) return;
    for (std::size_t i = 0; i < capacity_; ++i) slots_[i].value = kEmptyValue;
    size_ = 0;
  }

  [[nodiscard]] auto find(Key key) noexcept -> Value * {
    std::size_t idx = hashIndex(key);
    for (;;) {
      auto &slot = slots_[idx];
      if (slot.value == kEmptyValue) return nullptr;
      if (slot.key == key) return &slot.value;
      idx = (idx + 1) & mask_;
    }
  }

  [[nodiscard]] auto find(Key key) const noexcept -> const Value * {
    std::size_t idx = hashIndex(key);
    for (;;) {
      const auto &slot = slots_[idx];
      if (slot.value == kEmptyValue) return nullptr;
      if (slot.key == key) return &slot.value;
      idx = (idx + 1) & mask_;
    }
  }

  [[nodiscard]] auto contains(Key key) const noexcept -> bool { return find(key) != nullptr; }

  auto tryInsert(Key key, Value value) -> bool {
    assert(value != kEmptyValue);
    if (size_ >= max_load_) [[unlikely]] {
      rehash(capacity_ * 2);
    }
    std::size_t idx = hashIndex(key);
    for (;;) {
      auto &slot = slots_[idx];
      if (slot.value == kEmptyValue) {
        slot.key = key;
        slot.value = value;
        ++size_;
        return true;
      }
      if (slot.key == key) return false;
      idx = (idx + 1) & mask_;
    }
  }

  auto insertOrAssign(Key key, Value value) -> void {
    assert(value != kEmptyValue);
    if (size_ >= max_load_) [[unlikely]] {
      rehash(capacity_ * 2);
    }
    std::size_t idx = hashIndex(key);
    for (;;) {
      auto &slot = slots_[idx];
      if (slot.value == kEmptyValue) {
        slot.key = key;
        slot.value = value;
        ++size_;
        return;
      }
      if (slot.key == key) {
        slot.value = value;
        return;
      }
      idx = (idx + 1) & mask_;
    }
  }

  auto erase(Key key) noexcept -> bool {
    std::size_t idx = hashIndex(key);
    for (;;) {
      auto &slot = slots_[idx];
      if (slot.value == kEmptyValue) return false;
      if (slot.key == key) {
        eraseAt(idx);
        return true;
      }
      idx = (idx + 1) & mask_;
    }
  }

  auto eraseAndReturn(Key key, Value *out) noexcept -> bool {
    std::size_t idx = hashIndex(key);
    for (;;) {
      auto &slot = slots_[idx];
      if (slot.value == kEmptyValue) return false;
      if (slot.key == key) {
        *out = slot.value;
        eraseAt(idx);
        return true;
      }
      idx = (idx + 1) & mask_;
    }
  }

  template <typename Fn>
  auto forEach(Fn &&fn) const -> void {
    if (size_ == 0) return;
    for (std::size_t i = 0; i < capacity_; ++i) {
      if (slots_[i].value != kEmptyValue) fn(slots_[i].key, slots_[i].value);
    }
  }

 private:
  static constexpr std::size_t kAlignment = 64;
  static constexpr std::uint64_t kFibMult = 11400714819323198485ULL;

  [[nodiscard]] auto hashIndex(Key key) const noexcept -> std::size_t {
    const std::uint64_t h = static_cast<std::uint64_t>(key) * kFibMult;
    return static_cast<std::size_t>(h >> shift_);
  }

  static auto allocate(std::size_t count) -> Slot * {
    auto *mem = static_cast<Slot *>(
        ::operator new(count * sizeof(Slot), std::align_val_t{kAlignment}));
    for (std::size_t i = 0; i < count; ++i) mem[i].value = kEmptyValue;
    return mem;
  }

  static auto deallocate(Slot *mem) noexcept -> void {
    if (mem != nullptr) ::operator delete(mem, std::align_val_t{kAlignment});
  }

  auto eraseAt(std::size_t hole) noexcept -> void {
    std::size_t curr = (hole + 1) & mask_;
    while (slots_[curr].value != kEmptyValue) {
      const std::size_t ideal = hashIndex(slots_[curr].key);
      if (((hole - ideal) & mask_) < ((curr - ideal) & mask_)) {
        slots_[hole] = slots_[curr];
        hole = curr;
      }
      curr = (curr + 1) & mask_;
    }
    slots_[hole].value = kEmptyValue;
    --size_;
  }

  auto rehash(std::size_t new_capacity) -> void {
    Slot *new_slots = allocate(new_capacity);
    const std::size_t new_mask = new_capacity - 1;
    const unsigned new_shift = 64U - static_cast<unsigned>(std::countr_zero(new_capacity));
    if (slots_ != nullptr) {
      for (std::size_t i = 0; i < capacity_; ++i) {
        if (slots_[i].value != kEmptyValue) {
          std::size_t idx =
              static_cast<std::size_t>((static_cast<std::uint64_t>(slots_[i].key) * kFibMult) >>
                                       new_shift);
          while (new_slots[idx].value != kEmptyValue) idx = (idx + 1) & new_mask;
          new_slots[idx] = slots_[i];
        }
      }
      deallocate(slots_);
    }
    slots_ = new_slots;
    capacity_ = new_capacity;
    mask_ = new_mask;
    shift_ = new_shift;
    max_load_ = new_capacity / 2;
  }

  Slot *slots_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t mask_ = 0;
  std::size_t size_ = 0;
  std::size_t max_load_ = 0;
  unsigned shift_ = 60;
};

/// 16-way SIMD SwissTable-style flat hash map keyed by (ClientId, ClientOrderId)
/// -> uint32_t value.
///
/// Packs 16-byte slots (4 per 64B cache line) alongside a 1-byte-per-slot
/// control array grouped into 16-byte aligned SIMD groups. Each lookup probes
/// 16 tags simultaneously via SSE2 `_mm_cmpeq_epi8` + `_mm_movemask_epi8`
/// ("Multiple Tests Single Branch"), eliminating collision branch
/// mispredictions and avoiding slot-array loads on negative lookups.
template <std::uint32_t kEmptyValue>
class ClientOrderMap final {
 public:
  struct Slot final {
    ClientOrderId client_order_id = 0;
    ClientId client_id = 0;
    std::uint32_t value = kEmptyValue;
  };
  static_assert(sizeof(Slot) == 16);

  explicit ClientOrderMap(std::size_t initial_capacity = 64) {
    rehash(std::bit_ceil(initial_capacity < 32 ? 32 : initial_capacity));
  }

  ~ClientOrderMap() { releaseMemory(); }

  ClientOrderMap(const ClientOrderMap &) = delete;
  auto operator=(const ClientOrderMap &) -> ClientOrderMap & = delete;

  [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }
  [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }

  auto reserve(std::size_t expected_elements) -> void {
    const std::size_t needed = (expected_elements * 16U) / 11U + 32U;
    if (needed > capacity_) rehash(std::bit_ceil(needed));
  }

  auto clear() noexcept -> void {
    if (size_ == 0 && growth_left_ == max_load_) return;
    std::memset(ctrl_, static_cast<unsigned char>(kCtrlEmpty), capacity_);
    size_ = 0;
    growth_left_ = max_load_;
    ++epoch_;
  }

  [[nodiscard]] auto find(ClientId client_id, ClientOrderId order_id) noexcept -> std::uint32_t * {
    const std::uint64_t h = mixKey(client_id, order_id);
    const std::int8_t h2 = tagFromHash(h);
    std::size_t group = groupFromHash(h);
    for (;;) {
      const std::size_t base = group << 4U;
      const auto g = loadGroup(base);
      std::uint32_t match = matchTag(g, h2);
      while (match != 0U) {
        const std::size_t pos = base + static_cast<std::size_t>(std::countr_zero(match));
        auto &slot = slots_[pos];
        if (slot.client_order_id == order_id && slot.client_id == client_id) [[likely]] {
          return &slot.value;
        }
        match &= match - 1U;
      }
      if (matchEmpty(g) != 0U) [[likely]] {
        return nullptr;
      }
      group = (group + 1U) & group_mask_;
    }
  }

  [[nodiscard]] auto find(ClientId client_id, ClientOrderId order_id) const noexcept
      -> const std::uint32_t * {
    const std::uint64_t h = mixKey(client_id, order_id);
    const std::int8_t h2 = tagFromHash(h);
    std::size_t group = groupFromHash(h);
    for (;;) {
      const std::size_t base = group << 4U;
      const auto g = loadGroup(base);
      std::uint32_t match = matchTag(g, h2);
      while (match != 0U) {
        const std::size_t pos = base + static_cast<std::size_t>(std::countr_zero(match));
        const auto &slot = slots_[pos];
        if (slot.client_order_id == order_id && slot.client_id == client_id) [[likely]] {
          return &slot.value;
        }
        match &= match - 1U;
      }
      if (matchEmpty(g) != 0U) [[likely]] {
        return nullptr;
      }
      group = (group + 1U) & group_mask_;
    }
  }

  struct SlotHint final {
    std::size_t pos = ~std::size_t{0};
    std::size_t epoch = 0;
    std::int8_t h2 = 0;
  };

  [[nodiscard]] auto contains(ClientId client_id, ClientOrderId order_id) const noexcept -> bool {
    return find(client_id, order_id) != nullptr;
  }

  /// Software-prefetch the primary 16-byte SIMD control group for (client_id, order_id).
  auto prefetch(ClientId client_id, ClientOrderId order_id) const noexcept -> void {
#if defined(__GNUC__) || defined(__clang__)
    const std::uint64_t h = mixKey(client_id, order_id);
    const std::size_t base = groupFromHash(h) << 4U;
    __builtin_prefetch(ctrl_ + base, 1, 3);
#else
    (void)client_id;
    (void)order_id;
#endif
  }

  /// Check whether (client_id, order_id) exists; when absent, record an
  /// insertion slot hint valid until the next rehash or insertion into `pos`.
  [[nodiscard]] auto containsWithHint(ClientId client_id, ClientOrderId order_id,
                                      SlotHint *hint) const noexcept -> bool {
    const std::uint64_t h = mixKey(client_id, order_id);
    const std::int8_t h2 = tagFromHash(h);
    std::size_t group = groupFromHash(h);
    std::size_t insert_pos = ~std::size_t{0};
    for (;;) {
      const std::size_t base = group << 4U;
      const auto g = loadGroup(base);
      std::uint32_t match = matchTag(g, h2);
      while (match != 0U) {
        const std::size_t pos = base + static_cast<std::size_t>(std::countr_zero(match));
        const auto &slot = slots_[pos];
        if (slot.client_order_id == order_id && slot.client_id == client_id) [[likely]] {
          return true;
        }
        match &= match - 1U;
      }
      if (insert_pos == ~std::size_t{0}) {
        const std::uint32_t avail = matchEmptyOrDeleted(g);
        if (avail != 0U) [[likely]] {
          insert_pos = base + static_cast<std::size_t>(std::countr_zero(avail));
        }
      }
      if (matchEmpty(g) != 0U) [[likely]] {
        hint->pos = insert_pos;
        hint->epoch = epoch_;
        hint->h2 = h2;
        return false;
      }
      group = (group + 1U) & group_mask_;
    }
  }

  /// Insert using a hint returned by `containsWithHint` when no rehash or
  /// conflicting insert intervened; otherwise falls back to `tryInsert`.
  auto insertWithHint(ClientId client_id, ClientOrderId order_id, std::uint32_t value,
                      const SlotHint &hint) -> bool {
    if (growth_left_ > 0 && hint.epoch == epoch_ && hint.pos < capacity_ &&
        ctrl_[hint.pos] < 0) [[likely]] {
      if (ctrl_[hint.pos] == kCtrlEmpty) {
        --growth_left_;
      }
      ctrl_[hint.pos] = hint.h2;
      slots_[hint.pos] = {order_id, client_id, value};
      ++size_;
      return true;
    }
    return tryInsert(client_id, order_id, value);
  }

  auto tryInsert(ClientId client_id, ClientOrderId order_id, std::uint32_t value) -> bool {
    if (growth_left_ == 0) [[unlikely]] {
      rehash(size_ >= max_load_ / 2 ? capacity_ * 2 : capacity_);
    }
    const std::uint64_t h = mixKey(client_id, order_id);
    const std::int8_t h2 = tagFromHash(h);
    std::size_t group = groupFromHash(h);
    std::size_t insert_pos = ~std::size_t{0};
    for (;;) {
      const std::size_t base = group << 4U;
      const auto g = loadGroup(base);
      std::uint32_t match = matchTag(g, h2);
      while (match != 0U) {
        const std::size_t pos = base + static_cast<std::size_t>(std::countr_zero(match));
        const auto &slot = slots_[pos];
        if (slot.client_order_id == order_id && slot.client_id == client_id) {
          return false;
        }
        match &= match - 1U;
      }
      if (insert_pos == ~std::size_t{0}) {
        const std::uint32_t avail = matchEmptyOrDeleted(g);
        if (avail != 0U) [[likely]] {
          insert_pos = base + static_cast<std::size_t>(std::countr_zero(avail));
        }
      }
      if (matchEmpty(g) != 0U) [[likely]] {
        if (ctrl_[insert_pos] == kCtrlEmpty) {
          --growth_left_;
        }
        ctrl_[insert_pos] = h2;
        slots_[insert_pos] = {order_id, client_id, value};
        ++size_;
        ++epoch_;
        return true;
      }
      group = (group + 1U) & group_mask_;
    }
  }

  auto erase(ClientId client_id, ClientOrderId order_id) noexcept -> bool {
    const std::uint64_t h = mixKey(client_id, order_id);
    const std::int8_t h2 = tagFromHash(h);
    std::size_t group = groupFromHash(h);
    for (;;) {
      const std::size_t base = group << 4U;
      const auto g = loadGroup(base);
      std::uint32_t match = matchTag(g, h2);
      while (match != 0U) {
        const std::size_t pos = base + static_cast<std::size_t>(std::countr_zero(match));
        const auto &slot = slots_[pos];
        if (slot.client_order_id == order_id && slot.client_id == client_id) [[likely]] {
          erasePos(pos, g);
          return true;
        }
        match &= match - 1U;
      }
      if (matchEmpty(g) != 0U) [[likely]] {
        return false;
      }
      group = (group + 1U) & group_mask_;
    }
  }

  auto eraseAndReturn(ClientId client_id, ClientOrderId order_id, std::uint32_t *out) noexcept
      -> bool {
    const std::uint64_t h = mixKey(client_id, order_id);
    const std::int8_t h2 = tagFromHash(h);
    std::size_t group = groupFromHash(h);
    for (;;) {
      const std::size_t base = group << 4U;
      const auto g = loadGroup(base);
      std::uint32_t match = matchTag(g, h2);
      while (match != 0U) {
        const std::size_t pos = base + static_cast<std::size_t>(std::countr_zero(match));
        const auto &slot = slots_[pos];
        if (slot.client_order_id == order_id && slot.client_id == client_id) [[likely]] {
          *out = slot.value;
          erasePos(pos, g);
          return true;
        }
        match &= match - 1U;
      }
      if (matchEmpty(g) != 0U) [[likely]] {
        return false;
      }
      group = (group + 1U) & group_mask_;
    }
  }

  /// Erase a slot whose `value` pointer was returned by `find()` without re-hashing.
  auto eraseByValuePtr(std::uint32_t *value_ptr) noexcept -> void {
    const auto byte_offset = reinterpret_cast<std::byte *>(value_ptr) -
                             reinterpret_cast<std::byte *>(slots_);
    const std::size_t pos = static_cast<std::size_t>(byte_offset) / sizeof(Slot);
    erasePos(pos, loadGroup(pos & ~std::size_t{15}));
  }

  template <typename Fn>
  auto forEach(Fn &&fn) const -> void {
    if (size_ == 0) return;
    for (std::size_t i = 0; i < capacity_; ++i) {
      if (ctrl_[i] >= 0) {
        fn(slots_[i].client_id, slots_[i].client_order_id, slots_[i].value);
      }
    }
  }

  [[nodiscard]] auto hasClient(ClientId client_id) const noexcept -> bool {
    if (size_ == 0) return false;
    for (std::size_t i = 0; i < capacity_; ++i) {
      if (ctrl_[i] >= 0 && slots_[i].client_id == client_id) return true;
    }
    return false;
  }

 private:
  static constexpr std::size_t kAlignment = 64;
  static constexpr std::int8_t kCtrlEmpty = static_cast<std::int8_t>(0x80);
  static constexpr std::int8_t kCtrlDeleted = static_cast<std::int8_t>(0xFE);
  static constexpr std::uint64_t kClientMult = 0xbf58476d1ce4e5b9ULL;
  static constexpr std::uint64_t kFibMult = 11400714819323198485ULL;

  [[nodiscard]] static auto mixKey(ClientId client_id, ClientOrderId order_id) noexcept
      -> std::uint64_t {
    const std::uint64_t k = order_id ^ (static_cast<std::uint64_t>(client_id) * kClientMult);
    const std::uint64_t h = k * kFibMult;
    return h ^ (h >> 32U);
  }

  [[nodiscard]] static auto tagFromHash(std::uint64_t h) noexcept -> std::int8_t {
    return static_cast<std::int8_t>(h & 0x7FU);
  }

  [[nodiscard]] auto groupFromHash(std::uint64_t h) const noexcept -> std::size_t {
    return static_cast<std::size_t>((h >> 7U) & group_mask_);
  }

#if defined(__SSE2__)
  using GroupVec = __m128i;
  [[nodiscard]] auto loadGroup(std::size_t base) const noexcept -> GroupVec {
    return _mm_load_si128(reinterpret_cast<const __m128i *>(ctrl_ + base));
  }
  [[nodiscard]] static auto matchTag(GroupVec g, std::int8_t tag) noexcept -> std::uint32_t {
    return static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(g, _mm_set1_epi8(tag))));
  }
  [[nodiscard]] static auto matchEmpty(GroupVec g) noexcept -> std::uint32_t {
    return static_cast<std::uint32_t>(
        _mm_movemask_epi8(_mm_cmpeq_epi8(g, _mm_set1_epi8(kCtrlEmpty))));
  }
  [[nodiscard]] static auto matchEmptyOrDeleted(GroupVec g) noexcept -> std::uint32_t {
    return static_cast<std::uint32_t>(_mm_movemask_epi8(g));
  }
#else
  using GroupVec = std::size_t;
  [[nodiscard]] auto loadGroup(std::size_t base) const noexcept -> GroupVec { return base; }
  [[nodiscard]] auto matchTag(GroupVec base, std::int8_t tag) const noexcept -> std::uint32_t {
    std::uint32_t mask = 0;
    for (std::size_t i = 0; i < 16; ++i) {
      if (ctrl_[base + i] == tag) mask |= (1U << i);
    }
    return mask;
  }
  [[nodiscard]] auto matchEmpty(GroupVec base) const noexcept -> std::uint32_t {
    std::uint32_t mask = 0;
    for (std::size_t i = 0; i < 16; ++i) {
      if (ctrl_[base + i] == kCtrlEmpty) mask |= (1U << i);
    }
    return mask;
  }
  [[nodiscard]] auto matchEmptyOrDeleted(GroupVec base) const noexcept -> std::uint32_t {
    std::uint32_t mask = 0;
    for (std::size_t i = 0; i < 16; ++i) {
      if (ctrl_[base + i] < 0) mask |= (1U << i);
    }
    return mask;
  }
#endif

  auto erasePos(std::size_t pos, GroupVec g) noexcept -> void {
    if (matchEmpty(g) != 0U) [[likely]] {
      ctrl_[pos] = kCtrlEmpty;
      ++growth_left_;
    } else {
      ctrl_[pos] = kCtrlDeleted;
    }
    --size_;
  }

  auto releaseMemory() noexcept -> void {
    if (raw_mem_ != nullptr) {
      ::operator delete(raw_mem_, std::align_val_t{kAlignment});
      raw_mem_ = nullptr;
      ctrl_ = nullptr;
      slots_ = nullptr;
    }
  }

  auto rehash(std::size_t new_capacity) -> void {
    // Single 64-byte-aligned allocation holding ctrl_ followed by slots_.
    const std::size_t ctrl_bytes = (new_capacity + 63U) & ~std::size_t{63};
    const std::size_t total_bytes = ctrl_bytes + new_capacity * sizeof(Slot);
    auto *new_raw = static_cast<std::byte *>(
        ::operator new(total_bytes, std::align_val_t{kAlignment}));
    auto *new_ctrl = reinterpret_cast<std::int8_t *>(new_raw);
    auto *new_slots = reinterpret_cast<Slot *>(new_raw + ctrl_bytes);
    std::memset(new_ctrl, static_cast<unsigned char>(kCtrlEmpty), new_capacity);

    const std::size_t new_group_mask = (new_capacity >> 4U) - 1U;
    std::size_t old_cap = capacity_;
    std::int8_t *old_ctrl = ctrl_;
    Slot *old_slots = slots_;
    std::byte *old_raw = raw_mem_;

    raw_mem_ = new_raw;
    ctrl_ = new_ctrl;
    slots_ = new_slots;
    capacity_ = new_capacity;
    group_mask_ = new_group_mask;
    // Keep load factor <= 68.75% (11/16 per group) so tables fit tighter in L2
    // while leaving ~5 empty slots per 16-byte SIMD group to keep single-group
    // probing and zero-tombstone erases predominant.
    max_load_ = (new_capacity * 11U) / 16U;
    growth_left_ = max_load_;
    size_ = 0;
    ++epoch_;

    if (old_raw != nullptr) {
      for (std::size_t i = 0; i < old_cap; ++i) {
        if (old_ctrl[i] >= 0) {
          const auto &s = old_slots[i];
          const std::uint64_t h = mixKey(s.client_id, s.client_order_id);
          const std::int8_t h2 = tagFromHash(h);
          std::size_t g = static_cast<std::size_t>((h >> 7U) & new_group_mask);
          for (;;) {
            const std::size_t base = g << 4U;
            const std::uint32_t empty = matchEmpty(loadGroup(base));
            if (empty != 0U) {
              const std::size_t pos = base + static_cast<std::size_t>(std::countr_zero(empty));
              ctrl_[pos] = h2;
              slots_[pos] = s;
              ++size_;
              --growth_left_;
              break;
            }
            g = (g + 1U) & new_group_mask;
          }
        }
      }
      ::operator delete(old_raw, std::align_val_t{kAlignment});
    }
  }

  std::byte *raw_mem_ = nullptr;
  std::int8_t *ctrl_ = nullptr;
  Slot *slots_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t group_mask_ = 0;
  std::size_t size_ = 0;
  std::size_t max_load_ = 0;
  std::size_t growth_left_ = 0;
  std::size_t epoch_ = 1;
};

}  // namespace simex::common
