/**
 * @file connection_budget.h
 * @brief Connection admission budget shared by every listener
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "server/server_types.h"

namespace nvecd::server {

/**
 * @brief Fixed-size pool of connection slots plus a per-address count
 *
 * Listeners that share one instance admit at most @p max connections in total,
 * and at most @p max_per_address from one IP address. Slot acquisition is a
 * single compare-and-swap, so concurrent accept threads can never hold more
 * than the limit. Every IP peer is counted whatever the per-address limit; a
 * peer that is not an IP address (a Unix-socket client) is never counted.
 *
 * Lock order: a caller holding its own connection-tracking mutex may call
 * ReleaseAddress(); the address mutex is always taken last.
 */
class ConnectionBudget {
 public:
  /// @p max_per_address 0 = no per-address limit.
  explicit ConnectionBudget(size_t max, size_t max_per_address = 0) : max_(max), max_per_address_(max_per_address) {}

  ConnectionBudget(const ConnectionBudget&) = delete;
  ConnectionBudget& operator=(const ConnectionBudget&) = delete;

  /// Take one slot; false when the budget is exhausted.
  bool TryAcquire() {
    size_t current = used_.load(std::memory_order_relaxed);
    while (current < max_) {
      if (used_.compare_exchange_weak(current, current + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }

  /// Return a slot taken by TryAcquire().
  void Release() { used_.fetch_sub(1, std::memory_order_acq_rel); }

  /**
   * @brief Count one more connection for @p peer; false when the per-address limit is reached
   *
   * A peer that is not an IP address is admitted without being counted.
   */
  bool TryAcquireAddress(std::string_view peer) {
    if (!IsIpPeer(peer)) {
      return true;
    }
    std::string key(peer);
    std::lock_guard<std::mutex> lock(address_mutex_);
    const auto found = by_address_.find(key);
    const size_t current = found == by_address_.end() ? 0 : found->second;
    if (max_per_address_ != 0 && current >= max_per_address_) {
      return false;
    }
    ++by_address_[std::move(key)];
    return true;
  }

  /// Undo one TryAcquireAddress() that returned true for @p peer.
  void ReleaseAddress(std::string_view peer) {
    if (!IsIpPeer(peer)) {
      return;
    }
    std::lock_guard<std::mutex> lock(address_mutex_);
    const auto found = by_address_.find(std::string(peer));
    if (found == by_address_.end()) {
      return;
    }
    if (--found->second == 0) {
      by_address_.erase(found);
    }
  }

  /// Connections currently counted for @p peer.
  size_t AddressCount(std::string_view peer) const {
    std::lock_guard<std::mutex> lock(address_mutex_);
    const auto found = by_address_.find(std::string(peer));
    return found == by_address_.end() ? 0 : found->second;
  }

  size_t Used() const { return used_.load(std::memory_order_acquire); }
  size_t Max() const { return max_; }
  size_t MaxPerAddress() const { return max_per_address_; }

 private:
  const size_t max_;
  const size_t max_per_address_;
  std::atomic<size_t> used_{0};
  mutable std::mutex address_mutex_;
  std::unordered_map<std::string, size_t> by_address_;
};

}  // namespace nvecd::server
