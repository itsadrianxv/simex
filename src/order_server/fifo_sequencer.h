#pragma once

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <vector>

#include "common/lf_queue.h"
#include "exchange/messages.h"

namespace simex::exchange {

/// Collects a batch of requests and publishes them in rx_time order.
class FIFOSequencer final {
 public:
  FIFOSequencer(simex::common::LFQueue<ClientRequest> *outgoing,
                std::size_t pending_capacity = 1024)
      : outgoing_(outgoing), pending_capacity_(pending_capacity) {
    if (outgoing_ == nullptr || pending_capacity_ == 0) {
      throw std::invalid_argument("FIFOSequencer requires a queue and capacity");
    }
    pending_.reserve(pending_capacity_);
  }

  auto addClientRequest(const ClientRequest &request) -> bool {
    if (pending_.size() >= pending_capacity_) [[unlikely]] {
      return false;
    }
    if (!pending_.empty() && request.rx_time < pending_.back().rx_time) {
      needs_sort_ = true;
    }
    pending_.push_back(request);
    return true;
  }

  auto sequenceAndPublish() -> bool {
    if (outgoing_->capacity() - outgoing_->size() < pending_.size()) [[unlikely]] {
      return false;
    }
    if (needs_sort_ && pending_.size() > 1) [[unlikely]] {
      std::stable_sort(pending_.begin(), pending_.end(),
                       [](const auto &left, const auto &right) {
                         return left.rx_time < right.rx_time;
                       });
    }
    for (const auto &request : pending_) {
      if (!outgoing_->tryPush(request)) [[unlikely]] {
        return false;
      }
    }
    pending_.clear();
    needs_sort_ = false;
    return true;
  }

  [[nodiscard]] auto pendingSize() const noexcept -> std::size_t { return pending_.size(); }

 private:
  simex::common::LFQueue<ClientRequest> *outgoing_ = nullptr;
  std::size_t pending_capacity_ = 0;
  std::vector<ClientRequest> pending_;
  bool needs_sort_ = false;
};

}  // namespace simex::exchange
