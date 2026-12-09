/**
 * @file refusal_log.h
 * @brief The log line of each connection or request refused before a handler runs, one shape on every listener
 *
 * The TCP, Unix-socket and replication acceptors, the HTTP accept handler, the
 * HTTP pre-routing checks, the TCP rate limit, the request and response buffer
 * limits, the saturated worker pool, authentication and the replication
 * handshake log a refusal only through a RefusalLog, so one refusal carries the
 * same event, type and fields whichever listener took it. Each owner holds its own RefusalLog, and each refusal type
 * logs through its own DenialLogLimiter keyed by the client address: a peer repeating a refusal, or many peers at once,
 * cannot flood the log. The lines held back are reported in suppressed_since_last_log; the refusal counters are kept by
 * the callers and stay exact.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "server/denial_log_limiter.h"
#include "utils/error.h"
#include "utils/error_class.h"
#include "utils/log_words.h"
#include "utils/network_utils.h"
#include "utils/structured_log.h"

namespace nvecd::server {

/// Rate-limited refusal logging for one listener or request path; safe to call from several threads.
class RefusalLog {
 public:
  using Clock = DenialLogLimiter::Clock;
  /// Time each refusal is recorded at; a test passes a clock it advances past a window.
  using ClockSource = std::function<Clock::time_point()>;

  RefusalLog() = default;
  explicit RefusalLog(ClockSource clock) : clock_(std::move(clock)) {}

  /// The connection budget had no free slot for @p client_ip: @p connections open against @p limit.
  void ConnectionLimitReached(std::string_view client_ip, size_t connections, size_t limit) {
    const auto decision = Decide(connection_limit_, client_ip);
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogConnectionLimitReached)
        .ClientIp(client_ip)
        .Field(utils::kLogFieldConnections, static_cast<uint64_t>(connections))
        .Field(utils::kLogFieldLimit, static_cast<uint64_t>(limit))
        .Field(utils::kLogFieldSuppressedSinceLastLog, decision.suppressed_count)
        .Warn();
  }

  /// @p client_ip is outside the allow-list; @p allow_list_empty adds the reason that every address is denied.
  void ConnectionRejectedAcl(std::string_view client_ip, const utils::Error& refusal, bool allow_list_empty) {
    LogAclRejection(connection_rejected_acl_, utils::kLogConnectionRejectedAcl, client_ip, refusal, allow_list_empty);
  }

  /// @p client_ip already holds @p connections against the per-address @p limit.
  void PerIpLimitReached(std::string_view client_ip, size_t connections, size_t limit) {
    const auto decision = Decide(per_ip_limit_, client_ip);
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogPerIpLimitReached)
        .ClientIp(client_ip)
        .Field(utils::kLogFieldConnections, static_cast<uint64_t>(connections))
        .Field(utils::kLogFieldLimit, static_cast<uint64_t>(limit))
        .Field(utils::kLogFieldSuppressedSinceLastLog, decision.suppressed_count)
        .Warn();
  }

  /// A request from @p client_ip was refused by the allow-list on its route; @p allow_list_empty as above.
  void RequestRejectedAcl(std::string_view client_ip, const utils::Error& refusal, bool allow_list_empty) {
    LogAclRejection(request_rejected_acl_, utils::kLogRequestRejectedAcl, client_ip, refusal, allow_list_empty);
  }

  /// A request from @p client_ip found its rate-limit bucket empty.
  void RequestRateLimited(std::string_view client_ip) {
    const auto decision = Decide(request_rate_limited_, client_ip);
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogRequestRateLimited)
        .ClientIp(client_ip)
        .Field(utils::kLogFieldSuppressedSinceLastLog, decision.suppressed_count)
        .Warn();
  }

  /// A request from @p client_ip outgrew the request buffer or the HTTP body limit and was refused.
  void RequestBufferLimitReached(std::string_view client_ip) {
    LogClientRefusal(request_buffer_limit_, utils::kLogRequestBufferLimitReached, client_ip);
  }

  /// A reply to @p client_ip did not fit the response buffer; the connection is closed.
  void ResponseBufferLimitReached(std::string_view client_ip) {
    LogClientRefusal(response_buffer_limit_, utils::kLogResponseBufferLimitReached, client_ip);
  }

  /// A request from @p client_ip was refused because the worker pool did not accept it.
  void RequestRejectedBusy(std::string_view client_ip) {
    LogClientRefusal(request_rejected_busy_, utils::kLogRequestRejectedBusy, client_ip);
  }

  /// A request from @p client_ip carried no password or a wrong one; @p refusal is NOAUTH or WRONGPASS.
  void RequestRejectedAuth(std::string_view client_ip, const utils::Error& refusal) {
    const auto decision = Decide(request_rejected_auth_, client_ip);
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogRequestRejectedAuth)
        .ClientIp(client_ip)
        .Field(utils::kLogFieldCode, utils::ErrorClassToken(utils::ClassifyErrorCode(refusal.code())))
        .Field(utils::kLogFieldSuppressedSinceLastLog, decision.suppressed_count)
        .Warn();
  }

  /// Replication session @p session from @p client_ip was refused at the handshake with @p refuse_code.
  void ReplicationHandshakeRefused(std::string_view client_ip, uint64_t session, std::string_view refuse_code) {
    const auto decision = Decide(replication_handshake_refused_, client_ip);
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(utils::kLogReplicationHandshakeRefused)
        .Field(utils::kLogFieldSession, session)
        .ClientIp(client_ip)
        .Field(utils::kLogFieldRefuseCode, refuse_code)
        .Field(utils::kLogFieldSuppressedSinceLastLog, decision.suppressed_count)
        .Warn();
  }

 private:
  DenialLogLimiter::Decision Decide(DenialLogLimiter& limiter, std::string_view client_ip) {
    return limiter.RecordAt(std::string(client_ip), clock_());
  }

  void LogClientRefusal(DenialLogLimiter& limiter, utils::LogType type, std::string_view client_ip) {
    const auto decision = Decide(limiter, client_ip);
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog()
        .Event(utils::kLogServerWarning)
        .Type(type)
        .ClientIp(client_ip)
        .Field(utils::kLogFieldSuppressedSinceLastLog, decision.suppressed_count)
        .Warn();
  }

  void LogAclRejection(DenialLogLimiter& limiter, utils::LogType type, std::string_view client_ip,
                       const utils::Error& refusal, bool allow_list_empty) {
    const auto decision = Decide(limiter, client_ip);
    if (!decision.should_log) {
      return;
    }
    utils::StructuredLog rejection;
    rejection.Event(utils::kLogServerWarning)
        .Type(type)
        .ClientIp(client_ip)
        .Field(utils::kLogFieldError, refusal.message());
    if (allow_list_empty) {
      rejection.Reason(utils::kLogReasonAllowCidrsEmpty);
    }
    rejection.Field(utils::kLogFieldSuppressedSinceLastLog, decision.suppressed_count).Warn();
  }

  ClockSource clock_ = &Clock::now;
  DenialLogLimiter connection_limit_;
  DenialLogLimiter connection_rejected_acl_;
  DenialLogLimiter per_ip_limit_;
  DenialLogLimiter request_rejected_acl_;
  DenialLogLimiter request_rate_limited_;
  DenialLogLimiter replication_handshake_refused_;
  DenialLogLimiter request_buffer_limit_;
  DenialLogLimiter response_buffer_limit_;
  DenialLogLimiter request_rejected_busy_;
  DenialLogLimiter request_rejected_auth_;
};

}  // namespace nvecd::server
