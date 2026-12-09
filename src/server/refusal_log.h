/**
 * @file refusal_log.h
 * @brief The log line of each connection or request refused before a handler runs, one shape on every listener
 *
 * The TCP, Unix-socket and replication acceptors, the HTTP accept handler, the
 * HTTP pre-routing checks and the TCP rate limit log a refusal only through
 * these functions, so one refusal carries the same event, type and fields
 * whichever listener took it.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "utils/error.h"
#include "utils/log_words.h"
#include "utils/network_utils.h"
#include "utils/structured_log.h"

namespace nvecd::server::refusal_log {

/// The connection budget had no free slot: @p connections open against @p limit.
inline void ConnectionLimitReached(size_t connections, size_t limit) {
  utils::StructuredLog()
      .Event(utils::kLogServerWarning)
      .Type(utils::kLogConnectionLimitReached)
      .Field("connections", static_cast<uint64_t>(connections))
      .Field("limit", static_cast<uint64_t>(limit))
      .Warn();
}

/// @p client_ip is outside the allow-list; @p allow_list_empty adds the reason that every address is denied.
inline void ConnectionRejectedAcl(std::string_view client_ip, const utils::Error& refusal, bool allow_list_empty) {
  utils::StructuredLog rejection;
  rejection.Event(utils::kLogServerWarning)
      .Type(utils::kLogConnectionRejectedAcl)
      .ClientIp(client_ip)
      .Field("error", refusal.message());
  if (allow_list_empty) {
    rejection.Field("reason", utils::kAclEmptyReason);
  }
  rejection.Warn();
}

/// @p client_ip already holds @p connections against the per-address @p limit.
inline void PerIpLimitReached(std::string_view client_ip, size_t connections, size_t limit) {
  utils::StructuredLog()
      .Event(utils::kLogServerWarning)
      .Type(utils::kLogPerIpLimitReached)
      .ClientIp(client_ip)
      .Field("connections", static_cast<uint64_t>(connections))
      .Field("limit", static_cast<uint64_t>(limit))
      .Warn();
}

/// A request from @p client_ip was refused by the allow-list on its route; @p allow_list_empty as above.
inline void RequestRejectedAcl(std::string_view client_ip, const utils::Error& refusal, bool allow_list_empty) {
  utils::StructuredLog rejection;
  rejection.Event(utils::kLogServerWarning)
      .Type(utils::kLogRequestRejectedAcl)
      .ClientIp(client_ip)
      .Field("error", refusal.message());
  if (allow_list_empty) {
    rejection.Field("reason", utils::kAclEmptyReason);
  }
  rejection.Warn();
}

/// A request from @p client_ip found its rate-limit bucket empty.
inline void RequestRateLimited(std::string_view client_ip) {
  utils::StructuredLog().Event(utils::kLogServerWarning).Type(utils::kLogRequestRateLimited).ClientIp(client_ip).Warn();
}

}  // namespace nvecd::server::refusal_log
