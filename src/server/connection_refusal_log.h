/**
 * @file connection_refusal_log.h
 * @brief The log line of each connection refused at accept, one shape on every listener
 *
 * The TCP, Unix-socket and replication acceptors and the HTTP accept handler
 * log a refused connection only through these functions, so one refusal
 * carries the same event and fields whichever listener took the socket.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "utils/error.h"
#include "utils/network_utils.h"
#include "utils/structured_log.h"

namespace nvecd::server::refusal_log {

/// The connection budget had no free slot: @p connections open against @p limit.
inline void ConnectionLimitReached(size_t connections, size_t limit) {
  utils::StructuredLog()
      .Event("server_warning")
      .Field("type", "connection_limit_reached")
      .Field("connections", static_cast<uint64_t>(connections))
      .Field("limit", static_cast<uint64_t>(limit))
      .Warn();
}

/// @p client_ip is outside the allow-list; @p allow_list_empty adds the reason that every address is denied.
inline void ConnectionRejectedAcl(std::string_view client_ip, const utils::Error& refusal, bool allow_list_empty) {
  utils::StructuredLog rejection;
  rejection.Event("server_warning")
      .Field("type", "connection_rejected_acl")
      .Field("client_ip", client_ip.empty() ? std::string_view("<unknown>") : client_ip)
      .Field("error", refusal.message());
  if (allow_list_empty) {
    rejection.Field("reason", utils::kAclEmptyReason);
  }
  rejection.Warn();
}

/// @p client_ip already holds @p connections against the per-address @p limit.
inline void PerIpLimitReached(std::string_view client_ip, size_t connections, size_t limit) {
  utils::StructuredLog()
      .Event("server_warning")
      .Field("type", "per_ip_limit_reached")
      .Field("client_ip", client_ip)
      .Field("connections", static_cast<uint64_t>(connections))
      .Field("limit", static_cast<uint64_t>(limit))
      .Warn();
}

}  // namespace nvecd::server::refusal_log
