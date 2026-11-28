/**
 * @file ring_buffer.h
 * @brief Fixed-size circular buffer for event history
 *
 * This template class implements a thread-unsafe ring buffer that overwrites
 * the oldest elements when full. Thread safety must be provided by the caller.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace nvecd::events {

/**
 * @brief Fixed-size circular buffer with automatic overwrite
 *
 * When the buffer reaches capacity, new elements overwrite the oldest ones.
 * This class is NOT thread-safe; external synchronization is required.
 *
 * @tparam T Element type to store
 */
template <typename T>
class RingBuffer {
 public:
  /**
   * @brief Construct a ring buffer with fixed capacity
   * @param capacity Maximum number of elements to store
   */
  explicit RingBuffer(size_t capacity);

  /**
   * @brief Add an element to the buffer
   *
   * If the buffer is full, this overwrites the oldest element.
   *
   * @param item Element to add
   */
  void Push(const T& item);

  /**
   * @brief Get all elements in insertion order
   *
   * Returns elements in the order they were inserted (oldest to newest).
   *
   * @return Vector containing all elements
   */
  std::vector<T> GetAll() const;

  /**
   * @brief Visit every element in insertion order without copying
   *
   * Same traversal order as GetAll(), but the elements are passed by const
   * reference instead of being materialized into a new vector. Read-only
   * accessors that run under a lock (memory accounting, statistics) use this so
   * they neither allocate nor deep-copy the stored elements while holding it.
   *
   * @tparam Visitor Callable invoked as visitor(const T&)
   * @param visitor Callable applied to each element, oldest first
   */
  template <typename Visitor>
  void ForEach(Visitor&& visitor) const;

  /**
   * @brief Remove every element matching @p pred, keeping the rest in order
   *
   * The survivors are compacted to the front, so the buffer is no longer full
   * afterwards whenever anything was removed.
   *
   * @tparam Pred Callable invoked as pred(const T&), true to remove
   * @param pred Removal predicate
   * @return Number of elements removed
   */
  template <typename Pred>
  size_t RemoveIf(Pred&& pred);

  /**
   * @brief Get current number of elements
   * @return Number of elements in buffer (0 to capacity)
   */
  size_t Size() const { return size_; }

  /**
   * @brief Get maximum capacity
   * @return Maximum number of elements buffer can hold
   */
  size_t Capacity() const { return capacity_; }

  /**
   * @brief Clear all elements
   */
  void Clear();

 private:
  std::vector<T> buffer_;  ///< Underlying storage
  size_t head_{0};         ///< Index where next element will be written
  size_t size_{0};         ///< Current number of elements
  size_t capacity_;        ///< Maximum capacity
};

// ============================================================================
// Template Implementation
// ============================================================================

template <typename T>
RingBuffer<T>::RingBuffer(size_t capacity) : buffer_(capacity), capacity_(capacity) {
  // Reserve capacity but don't initialize elements
}

template <typename T>
void RingBuffer<T>::Push(const T& item) {
  buffer_[head_] = item;
  head_ = (head_ + 1) % capacity_;

  if (size_ < capacity_) {
    ++size_;
  }
}

template <typename T>
std::vector<T> RingBuffer<T>::GetAll() const {
  if (size_ == 0) {
    return {};
  }

  std::vector<T> result;
  result.reserve(size_);

  if (size_ < capacity_) {
    // Buffer not yet full: elements are at [0, size_)
    for (size_t i = 0; i < size_; ++i) {
      result.push_back(buffer_[i]);
    }
  } else {
    // Buffer full: oldest element is at head_, wrap around
    for (size_t i = 0; i < capacity_; ++i) {
      size_t idx = (head_ + i) % capacity_;
      result.push_back(buffer_[idx]);
    }
  }

  return result;
}

template <typename T>
template <typename Visitor>
void RingBuffer<T>::ForEach(Visitor&& visitor) const {
  if (size_ == 0) {
    return;
  }

  if (size_ < capacity_) {
    // Buffer not yet full: elements are at [0, size_)
    for (size_t i = 0; i < size_; ++i) {
      visitor(buffer_[i]);
    }
    return;
  }

  // Buffer full: oldest element is at head_, wrap around
  for (size_t i = 0; i < capacity_; ++i) {
    const size_t idx = (head_ + i) % capacity_;
    visitor(buffer_[idx]);
  }
}

template <typename T>
template <typename Pred>
size_t RingBuffer<T>::RemoveIf(Pred&& pred) {
  // Find a match first so the common no-match call neither allocates nor copies.
  const size_t start = size_ < capacity_ ? 0 : head_;
  bool any_match = false;
  for (size_t i = 0; i < size_ && !any_match; ++i) {
    any_match = pred(buffer_[(start + i) % capacity_]);
  }
  if (!any_match) {
    return 0;
  }

  // Linearize a full buffer so the oldest element sits at index 0, then compact the survivors in place.
  const auto first = buffer_.begin();
  if (size_ == capacity_) {
    std::rotate(first, first + static_cast<std::ptrdiff_t>(head_), first + static_cast<std::ptrdiff_t>(capacity_));
  }
  const auto kept_end =
      std::remove_if(first, first + static_cast<std::ptrdiff_t>(size_), [&pred](const T& item) { return pred(item); });
  const auto kept = static_cast<size_t>(kept_end - first);
  const size_t removed = size_ - kept;
  size_ = kept;
  head_ = size_;  // at least one element went, so the not-full layout [0, size_) holds
  return removed;
}

template <typename T>
void RingBuffer<T>::Clear() {
  head_ = 0;
  size_ = 0;
}

}  // namespace nvecd::events
