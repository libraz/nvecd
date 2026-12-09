/**
 * @file refusal_log.h
 * @brief The log line of each connection or request refused before a handler runs, one shape on every listener
 *
 * The TCP, Unix-socket and replication acceptors, the HTTP accept handler, the
 * HTTP pre-routing checks, the TCP rate limit, the request and response buffer
 * limits and the replication handshake log a refusal only through a RefusalLog,
 * so one refusal carries the same event, type and fields whichever listener
 * took it. Each owner holds its own RefusalLog, and each refusal type logs
 * through its own DenialLogLimiter keyed by the client address: a peer
 * repeating a refusal, or many peers at once, cannot flood the log. The lines
 * held back are reported in suppressed_since_last_log; the refusal counters are
 * kept by the callers and stay exact, except that request and response
 * buffer-limit refusals are not counted.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "server/denial_log_limiter.h"
#include "utils/error.h"
#include "utils/log_words.h"
#include "utils/network_utils.h"
#include "utils/structured_log.h"

namespace nvecd::server {

/// Field of every refusal line: lines of its type held back in the previous window.
inline constexpr const char* kSuppressedField = "suppressed_since_last_log";

/// Rate-limited refusal logging for one listener or request path; safe to call from several threads.
class RefusalLog {
 public:
  /// The connection budget had no free slot for @p client_ip: @p connections open against @p limit.
  void ConnectionLimitReached(std::string_view client_ip, size_t connections, size_t limit) {
    const auto decision = connection_limit_.Record(std::string(client_ip));
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogConnectionLimitReached)
        .ClientIp(client_ip)
        .Field("connections", static_cast<uint64_t>(connections))
        .Field("limit", static_cast<uint64_t>(limit))
        .Field(kSuppressedField, decision.suppressed_count)
        .Warn();
  }

  /// @p client_ip is outside the allow-list; @p allow_list_empty adds the reason that every address is denied.
  void ConnectionRejectedAcl(std::string_view client_ip, const utils::Error& refusal, bool allow_list_empty) {
    LogAclRejection(connection_rejected_acl_, utils::kLogConnectionRejectedAcl, client_ip, refusal, allow_list_empty);
  }

  /// @p client_ip already holds @p connections against the per-address @p limit.
  void PerIpLimitReached(std::string_view client_ip, size_t connections, size_t limit) {
    const auto decision = per_ip_limit_.Record(std::string(client_ip));
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogPerIpLimitReached)
        .ClientIp(client_ip)
        .Field("connections", static_cast<uint64_t>(connections))
        .Field("limit", static_cast<uint64_t>(limit))
        .Field(kSuppressedField, decision.suppressed_count)
        .Warn();
  }

  /// A request from @p client_ip was refused by the allow-list on its route; @p allow_list_empty as above.
  void RequestRejectedAcl(std::string_view client_ip, const utils::Error& refusal, bool allow_list_empty) {
    LogAclRejection(request_rejected_acl_, utils::kLogRequestRejectedAcl, client_ip, refusal, allow_list_empty);
  }

  /// A request from @p client_ip found its rate-limit bucket empty.
  void RequestRateLimited(std::string_view client_ip) {
    const auto decision = request_rate_limited_.Record(std::string(client_ip));
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogRequestRateLimited)
        .ClientIp(client_ip)
        .Field(kSuppressedField, decision.suppressed_count)
        .Warn();
  }

  /// A request from @p client_ip on connection @p fd outgrew the request buffer; the connection is closed.
  void RequestBufferLimitReached(std::string_view client_ip, int fd) {
    LogBufferLimit(request_buffer_limit_, utils::kLogRequestBufferLimitReached, client_ip, fd);
  }

  /// A reply to @p client_ip on connection @p fd did not fit the response buffer.
  void ResponseBufferLimitReached(std::string_view client_ip, int fd) {
    LogBufferLimit(response_buffer_limit_, utils::kLogResponseBufferLimitReached, client_ip, fd);
  }

  /// Replication session @p session from @p client_ip was refused at the handshake with @p code.
  void ReplicationHandshakeRefused(std::string_view client_ip, uint64_t session, std::string_view code) {
    const auto decision = replication_handshake_refused_.Record(std::string(client_ip));
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogReplicationHandshakeRefused)
        .Field("session", session)
        .ClientIp(client_ip)
        .Field("code", std::string(code))
        .Field(kSuppressedField, decision.suppressed_count)
        .Info();
  }

 private:
  static void LogBufferLimit(DenialLogLimiter& limiter, utils::LogType type, std::string_view client_ip, int fd) {
    const auto decision = limiter.Record(std::string(client_ip));
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(type)
        .ClientIp(client_ip)
        .Field("fd", static_cast<int64_t>(fd))
        .Field(kSuppressedField, decision.suppressed_count)
        .Warn();
  }

  static void LogAclRejection(DenialLogLimiter& limiter, utils::LogType type, std::string_view client_ip,
                              const utils::Error& refusal, bool allow_list_empty) {
    const auto decision = limiter.Record(std::string(client_ip));
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog rejection;
    rejection.Event(utils::kLogServerWarning).Type(type).ClientIp(client_ip).Field("error", refusal.message());
    if (allow_list_empty) {
      rejection.Field("reason", utils::kAclEmptyReason);
    }
    rejection.Field(kSuppressedField, decision.suppressed_count).Warn();
  }

  DenialLogLimiter connection_limit_;
  DenialLogLimiter connection_rejected_acl_;
  DenialLogLimiter per_ip_limit_;
  DenialLogLimiter request_rejected_acl_;
  DenialLogLimiter request_rate_limited_;
  DenialLogLimiter replication_handshake_refused_;
  DenialLogLimiter request_buffer_limit_;
  DenialLogLimiter response_buffer_limit_;
};

}  // namespace nvecd::server
