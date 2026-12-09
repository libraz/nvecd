/**
 * @file reactor_connection.h
 * @brief Per-client state for the non-blocking TCP reactor.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "server/io_config.h"
#include "server/server_types.h"
#include "utils/fd_guard.h"

namespace nvecd::server {

class IoReactor;
class ReactorMemoryBudget;
class ThreadPool;

/**
 * @brief Per-client reactor state and the sole owner of the client socket.
 *
 * The client descriptor is held in a move-only utils::FDGuard, so close(2)
 * responsibility is expressed by the type: constructing a connection requires
 * handing the descriptor over, and the destructor is the only closer. Code that
 * still holds the raw descriptor number (for example the accept loop) must not
 * close it once a connection has been built from it.
 */
class ReactorConnection : public std::enable_shared_from_this<ReactorConnection> {
 public:
  /**
   * @brief Build a connection, taking ownership of @p fd.
   * @param fd Accepted client socket; close responsibility moves into the connection.
   */
  static std::shared_ptr<ReactorConnection> Create(utils::FDGuard fd, IoReactor* reactor, ThreadPool* thread_pool,
                                                   IOConfig config, RequestProcessor processor);
  ~ReactorConnection();
  ReactorConnection(const ReactorConnection&) = delete;
  ReactorConnection& operator=(const ReactorConnection&) = delete;

  /// Borrow the descriptor number for syscalls. Ownership stays with this object.
  int Fd() const { return fd_.Get(); }
  bool OnReadable();
  bool OnWritable();
  std::chrono::steady_clock::time_point LastActive() const;
  std::chrono::steady_clock::time_point CreatedAt() const;
  bool HasReceivedFrame() const { return received_frame_.load(std::memory_order_acquire); }
  /// A request queued or executing. Such a connection is busy, not idle,
  /// whatever its last socket activity; unflushed output alone does not count.
  bool HasRequestsInFlight() const;

 private:
  ReactorConnection(utils::FDGuard fd, IoReactor* reactor, ThreadPool* thread_pool, IOConfig config,
                    RequestProcessor processor);
  bool ScheduleDrain();
  void DrainRequests();
  bool EnqueueResponse(const std::string& response);
  bool HasPendingOutput() const;
  bool HasPendingRequests() const;
  void CloseAfterFlush();

  /// Outcome of framing the buffered bytes into queued requests.
  enum class FrameStatus {
    kDrained,    ///< No complete frame is left in accumulated_.
    kWatermark,  ///< A complete frame is left; the queue is over its watermark.
    kTooLarge,   ///< A terminated request exceeds the query limit or the byte budget.
    kNoNewline,  ///< The unterminated tail exceeds the query limit.
  };

  /// Frame accumulated_ into requests_ and pause reads when the queue is full.
  FrameStatus FrameRequestsLocked(bool& queued);
  FrameStatus ExtractFramesLocked(bool& queued);
  bool OverHighWatermarkLocked() const;
  bool UnderLowWatermarkLocked() const;
  void PauseReadsLocked();
  void ResumeReadsLocked();
  /// Answer a rejected request and close once the reply is flushed; @p type is the verb it began with.
  void RejectRequest(FrameStatus status, CommandType type);

  static constexpr size_t kPendingFramesHighWatermark = 768;
  static constexpr size_t kPendingFramesLowWatermark = 512;
  static constexpr size_t kMaxWriteQueueBytes = 16 * 1024 * 1024;

  utils::FDGuard fd_;
  IoReactor* reactor_;
  ThreadPool* thread_pool_;
  IOConfig config_;
  RequestProcessor processor_;
  ConnectionContext context_;

  mutable std::mutex read_mutex_;
  std::string accumulated_;
  std::deque<std::string> requests_;
  size_t request_bytes_ = 0;
  std::atomic<bool> drain_scheduled_{false};
  std::atomic<bool> read_eof_{false};
  bool read_paused_ = false;  // guarded by read_mutex_
  std::atomic<bool> received_frame_{false};

  mutable std::mutex write_mutex_;
  std::deque<std::string> responses_;
  size_t response_offset_ = 0;
  size_t response_bytes_ = 0;
  std::atomic<bool> close_after_flush_{false};
  bool response_limit_reached_ = false;  // guarded by write_mutex_
  std::atomic<std::chrono::steady_clock::time_point> last_active_;
  std::atomic<std::chrono::steady_clock::time_point> created_at_;
  std::shared_ptr<ReactorMemoryBudget> memory_budget_;
};

}  // namespace nvecd::server
