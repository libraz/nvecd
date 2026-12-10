/** @file reactor_connection.cpp */

#include "server/reactor_connection.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

#include "server/command_parser.h"
#include "server/error_reply.h"
#include "server/io_reactor.h"
#include "server/protocol_framing.h"
#include "server/refusal_log.h"
#include "server/refusals.h"
#include "server/thread_pool.h"
#include "utils/structured_log.h"

namespace nvecd::server {
namespace {
constexpr size_t kReadChunkBytes = 4096;
constexpr size_t kReadEventByteBudget = 64 * 1024;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

/// Command type of the first token of @p buffered, split as ClassifyRequest splits; never copies more than that token.
CommandType ClassifyFirstToken(std::string_view buffered) {
  const size_t start = buffered.find_first_not_of(" \t\n\v\f\r");
  if (start == std::string_view::npos)
    return CommandType::kUnknown;
  const size_t end = buffered.find_first_of(" \r\n", start);
  return ClassifyRequest(std::string(buffered.substr(start, end == std::string_view::npos ? end : end - start)));
}
}  // namespace

std::shared_ptr<ReactorConnection> ReactorConnection::Create(utils::FDGuard fd, IoReactor* reactor,
                                                             ThreadPool* thread_pool, IOConfig config,
                                                             RequestProcessor processor) {
  return std::shared_ptr<ReactorConnection>(
      new ReactorConnection(std::move(fd), reactor, thread_pool, config, std::move(processor)));
}

ReactorConnection::ReactorConnection(utils::FDGuard fd, IoReactor* reactor, ThreadPool* thread_pool, IOConfig config,
                                     RequestProcessor processor)
    : fd_(std::move(fd)),
      reactor_(reactor),
      thread_pool_(thread_pool),
      config_(config),
      processor_(std::move(processor)) {
  memory_budget_ = reactor_->MemoryBudget();
  context_.client_fd = Fd();
  sockaddr_storage peer{};
  socklen_t peer_len = sizeof(peer);
  if (::getpeername(Fd(), reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0) {
    if (peer.ss_family == AF_INET) {
      const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(&peer);
      context_.client_ip = utils::IPv4ToString(ntohl(ipv4->sin_addr.s_addr));
    } else if (peer.ss_family == AF_UNIX) {
      context_.client_ip = kUnixPeer;
    }
  }
  const auto now = std::chrono::steady_clock::now();
  created_at_.store(now, std::memory_order_relaxed);
  last_active_.store(now, std::memory_order_relaxed);
}

ReactorConnection::~ReactorConnection() {
  std::lock_guard<std::mutex> read_lock(read_mutex_);
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  memory_budget_->Release(accumulated_.size() + request_bytes_ + response_bytes_);
  // fd_ closes itself: the guard is the single owner of the client socket.
}

std::chrono::steady_clock::time_point ReactorConnection::LastActive() const {
  return last_active_.load(std::memory_order_relaxed);
}

std::chrono::steady_clock::time_point ReactorConnection::CreatedAt() const {
  return created_at_.load(std::memory_order_relaxed);
}

bool ReactorConnection::OnReadable() {
  last_active_.store(std::chrono::steady_clock::now(), std::memory_order_relaxed);

  std::array<char, kReadChunkBytes> chunk{};
  bool queued = false;
  size_t read_bytes = 0;
  while (!read_eof_.load(std::memory_order_acquire)) {
    {
      // A readiness event dispatched before the pause landed must not read more.
      std::lock_guard<std::mutex> lock(read_mutex_);
      if (read_paused_)
        break;
    }
    const ssize_t read = ::recv(Fd(), chunk.data(), chunk.size(), 0);
    if (read > 0) {
      read_bytes += static_cast<size_t>(read);
      // A closing connection answers nothing more: its bytes are discarded, and reading on still finds its EOF.
      if (close_after_flush_.load(std::memory_order_acquire)) {
        if (read_bytes >= kReadEventByteBudget)
          break;
        continue;
      }
      FrameStatus status = FrameStatus::kDrained;
      bool paused = false;
      CommandType rejected_type = CommandType::kUnknown;
      {
        std::lock_guard<std::mutex> lock(read_mutex_);
        if (!memory_budget_->TryAcquire(static_cast<size_t>(read))) {
          status = FrameStatus::kTooLarge;
          // A request that begins in this chunk is classified from the chunk.
          rejected_type =
              ClassifyFirstToken(accumulated_.empty() ? std::string_view(chunk.data(), static_cast<size_t>(read))
                                                      : std::string_view(accumulated_));
        } else {
          accumulated_.append(chunk.data(), static_cast<size_t>(read));
          status = FrameRequestsLocked(queued);
          paused = read_paused_;
          if (status == FrameStatus::kTooLarge || status == FrameStatus::kNoNewline)
            rejected_type = ClassifyFirstToken(accumulated_);
        }
      }
      if (status == FrameStatus::kTooLarge || status == FrameStatus::kNoNewline) {
        RejectRequest(status, rejected_type);
        return true;
      }
      if (paused)
        break;
      // Level-triggered readiness will report this fd again while the peer
      // still has data. Yield after a bounded turn so one streaming client
      // cannot monopolize the reactor thread.
      if (read_bytes >= kReadEventByteBudget)
        break;
      continue;
    }
    if (read == 0) {
      read_eof_.store(true, std::memory_order_release);
      reactor_->SetReadEnabled(Fd(), false);
      break;
    }
    if (errno == EINTR)
      continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK)
      break;
    return false;
  }

  if (queued && !ScheduleDrain())
    return false;
  if (read_eof_.load(std::memory_order_acquire) && !HasPendingRequests() && !drain_scheduled_.load()) {
    if (!HasPendingOutput())
      return false;
    CloseAfterFlush();
  }
  return true;
}

bool ReactorConnection::OverHighWatermarkLocked() const {
  return requests_.size() >= kPendingFramesHighWatermark || request_bytes_ >= config_.max_accumulated_bytes / 2;
}

bool ReactorConnection::UnderLowWatermarkLocked() const {
  return requests_.size() <= kPendingFramesLowWatermark && request_bytes_ <= config_.max_accumulated_bytes / 4;
}

void ReactorConnection::PauseReadsLocked() {
  if (read_paused_)
    return;
  read_paused_ = true;
  // Under read_mutex_, or DrainRequests could re-enable reads before this disable lands.
  reactor_->SetReadEnabled(Fd(), false);
}

void ReactorConnection::ResumeReadsLocked() {
  // Complete frames left in accumulated_ are framed once the queue empties; reads
  // stay off until then so the buffer cannot grow past what is already held.
  if (!read_paused_ || !UnderLowWatermarkLocked() || FindRequestFrame(accumulated_).has_value())
    return;
  read_paused_ = false;
  // Ordered against the high-watermark disable in PauseReadsLocked().
  reactor_->SetReadEnabled(Fd(), true);
}

ReactorConnection::FrameStatus ReactorConnection::FrameRequestsLocked(bool& queued) {
  const FrameStatus status = ExtractFramesLocked(queued);
  if (status == FrameStatus::kWatermark || OverHighWatermarkLocked())
    PauseReadsLocked();
  return status;
}

ReactorConnection::FrameStatus ReactorConnection::ExtractFramesLocked(bool& queued) {
  while (true) {
    const auto frame = FindRequestFrame(accumulated_);
    if (!frame.has_value()) {
      // A trailing CR may be the first half of a CRLF delimiter.
      size_t tail = accumulated_.size();
      if (tail > 0 && accumulated_.back() == '\r')
        --tail;
      return tail > config_.max_query_bytes ? FrameStatus::kNoNewline : FrameStatus::kDrained;
    }
    // Stop before the hard limits: the remaining bytes wait in accumulated_ with reads paused.
    if (OverHighWatermarkLocked())
      return FrameStatus::kWatermark;
    const size_t end = frame->request_size;
    const size_t delimiter = frame->delimiter_size;
    if (end > config_.max_query_bytes)
      return FrameStatus::kTooLarge;
    if (request_bytes_ + end > config_.max_accumulated_bytes)
      return request_bytes_ > 0 ? FrameStatus::kWatermark : FrameStatus::kTooLarge;
    std::string request = accumulated_.substr(0, end);
    // Framed request bytes move from accumulated_ to requests_; only
    // the delimiter leaves the logical buffered-byte accounting.
    memory_budget_->Release(delimiter);
    accumulated_.erase(0, end + delimiter);
    if (!request.empty()) {
      received_frame_.store(true, std::memory_order_release);
      request_bytes_ += request.size();
      requests_.push_back(std::move(request));
      queued = true;
    }
  }
}

void ReactorConnection::RejectRequest(FrameStatus status, CommandType type) {
  if (config_.stats != nullptr) {
    CommandStatsScope::CountRefusal(*config_.stats, &ServerStats::requests_refused_buffer_limit, type);
  }
  if (config_.refusal_log != nullptr) {
    config_.refusal_log->RequestBufferLimitReached(context_.client_ip);
  }
  (void)EnqueueResponse(FormatErrorReply(status == FrameStatus::kNoNewline ? refusal::UnterminatedRequestTooLarge()
                                                                           : refusal::RequestTooLarge()));
  CloseAfterFlush();
}

bool ReactorConnection::OnWritable() {
  {
    std::lock_guard<std::mutex> lock(write_mutex_);
    while (!responses_.empty()) {
      std::string& response = responses_.front();
      const ssize_t sent =
          ::send(Fd(), response.data() + response_offset_, response.size() - response_offset_, kSendFlags);
      if (sent > 0) {
        // A client that keeps reading is not idle, however slowly.
        last_active_.store(std::chrono::steady_clock::now(), std::memory_order_relaxed);
        response_offset_ += static_cast<size_t>(sent);
        response_bytes_ -= static_cast<size_t>(sent);
        memory_budget_->Release(static_cast<size_t>(sent));
        if (response_offset_ == response.size()) {
          responses_.pop_front();
          response_offset_ = 0;
        }
        continue;
      }
      if (sent < 0 && errno == EINTR)
        continue;
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return true;
      return false;
    }
    // Under the publication lock, or a response armed after the empty check would be disarmed.
    reactor_->DisarmWrite(Fd());
  }
  return !close_after_flush_.load(std::memory_order_acquire);
}

bool ReactorConnection::ScheduleDrain() {
  bool expected = false;
  if (!drain_scheduled_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    return true;
  if (thread_pool_ == nullptr || !thread_pool_->Submit([self = shared_from_this()] { self->DrainRequests(); })) {
    drain_scheduled_.store(false, std::memory_order_release);
    {
      // Each framed request is refused with the connection, as one failed command of its group, and discarded.
      std::lock_guard<std::mutex> lock(read_mutex_);
      if (config_.stats != nullptr) {
        for (const auto& request : requests_) {
          CommandStatsScope::CountRefusal(*config_.stats, &ServerStats::requests_refused_busy,
                                          ClassifyRequest(request));
        }
      }
      memory_budget_->Release(request_bytes_);
      request_bytes_ = 0;
      requests_.clear();
    }
    if (config_.refusal_log != nullptr) {
      config_.refusal_log->RequestRejectedBusy(context_.client_ip);
    }
    // Stay registered so the earlier replies are flushed before the close, whether or not this one fits.
    (void)EnqueueResponse(FormatErrorReply(refusal::WorkerPoolBusy()));
    CloseAfterFlush();
  }
  return true;
}

void ReactorConnection::DrainRequests() {
  while (true) {
    std::string request;
    FrameStatus status = FrameStatus::kDrained;
    {
      std::lock_guard<std::mutex> lock(read_mutex_);
      if (requests_.empty()) {
        // Frames held back by the watermark are framed once the queue has emptied.
        bool queued = false;
        status = FrameRequestsLocked(queued);
      }
      if (requests_.empty()) {
        drain_scheduled_.store(false, std::memory_order_release);
        ResumeReadsLocked();
        if (status == FrameStatus::kTooLarge || status == FrameStatus::kNoNewline)
          RejectRequest(status, ClassifyFirstToken(accumulated_));
        break;
      }
      request = std::move(requests_.front());
      request_bytes_ -= request.size();
      memory_budget_->Release(request.size());
      requests_.pop_front();
      ResumeReadsLocked();
    }
    std::string response;
    try {
      response = processor_(request, context_);
    } catch (const std::exception& error) {
      utils::StructuredLog()
          .Event(utils::kLogServerError)
          .Type(utils::kLogException)
          .Field(utils::kLogFieldFd, static_cast<int64_t>(Fd()))
          .ClientIp(context_.client_ip)
          .Field(utils::kLogFieldError, error.what())
          .Error();
      response = FormatErrorReply(refusal::Internal());
    } catch (...) {
      utils::StructuredLog()
          .Event(utils::kLogServerError)
          .Type(utils::kLogException)
          .Field(utils::kLogFieldFd, static_cast<int64_t>(Fd()))
          .ClientIp(context_.client_ip)
          .Field(utils::kLogFieldError, "unknown exception")
          .Error();
      response = FormatErrorReply(refusal::Internal());
    }
    const bool enqueued = EnqueueResponse(response);
    // Idle time starts when a request completes, not when it was read.
    last_active_.store(std::chrono::steady_clock::now(), std::memory_order_relaxed);
    // A handler that ends the connection gets its reply flushed, and no later request answered.
    if (!enqueued || context_.close_after_reply) {
      CloseAfterFlush();
      // The close is final: drop the backlog so the connection stops counting as busy.
      std::lock_guard<std::mutex> lock(read_mutex_);
      memory_budget_->Release(request_bytes_);
      request_bytes_ = 0;
      requests_.clear();
      drain_scheduled_.store(false, std::memory_order_release);
      return;
    }
  }
  if (read_eof_.load(std::memory_order_acquire) && !HasPendingRequests()) {
    CloseAfterFlush();
    if (!HasPendingOutput())
      reactor_->Unregister(Fd(), this);
  }
}

bool ReactorConnection::EnqueueResponse(const std::string& response) {
  std::string framed = nvecd::server::NormalizeResponse(response);
  {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (response_bytes_ + framed.size() > kMaxWriteQueueBytes || !memory_budget_->TryAcquire(framed.size())) {
      // Several replies can fail before the close; the connection is counted and logged once.
      if (!response_limit_reached_) {
        response_limit_reached_ = true;
        if (config_.stats != nullptr) {
          config_.stats->connections_closed_response_buffer_limit.fetch_add(1, std::memory_order_relaxed);
        }
        if (config_.refusal_log != nullptr) {
          config_.refusal_log->ResponseBufferLimitReached(context_.client_ip);
        }
      }
      return false;
    }
    response_bytes_ += framed.size();
    responses_.push_back(std::move(framed));
  }
  reactor_->ArmWrite(Fd());
  return true;
}

bool ReactorConnection::HasPendingOutput() const {
  std::lock_guard<std::mutex> lock(write_mutex_);
  return !responses_.empty();
}

bool ReactorConnection::HasRequestsInFlight() const {
  return drain_scheduled_.load(std::memory_order_acquire) || HasPendingRequests();
}

bool ReactorConnection::HasPendingRequests() const {
  std::lock_guard<std::mutex> lock(read_mutex_);
  return !requests_.empty();
}

void ReactorConnection::CloseAfterFlush() {
  close_after_flush_.store(true, std::memory_order_release);
  reactor_->SetReadEnabled(Fd(), false);
  reactor_->ArmWrite(Fd());
}

}  // namespace nvecd::server
