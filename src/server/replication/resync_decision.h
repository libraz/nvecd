/**
 * @file resync_decision.h
 * @brief How a primary answers a replica's HELLO: continue, full sync or refuse
 *
 * A pure function of the decoded HELLO and a description of the local node,
 * evaluated in a fixed order: malformed, auth, self, not-primary, busy,
 * version, dimension, then the lineage checks. Authentication comes before
 * any check whose answer would describe the node to an unauthenticated peer.
 */

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "server/replication/protocol.h"
#include "server/replication/state_file.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server::replication {

/// The local node as the decision sees it.
struct ResyncLocal {
  std::array<uint8_t, 16> run_id{};
  bool is_primary = false;
  bool role_change = false;
  std::string own_source;  ///< `host:port` this node follows, sent with not-primary
  std::string password;    ///< replication.password; empty = no check
  std::vector<LineageEntry> lineage;
  uint64_t current_seq = 0;  ///< Last sequence written to the WAL
  uint64_t durable_seq = 0;  ///< Last sequence fsynced
  uint16_t protocol_version = kProtocolVersion;
  uint16_t wal_version = 0;
  uint16_t snapshot_version = 0;
  uint32_t dimension = 0;                         ///< 0 = not yet fixed
  std::function<bool(uint64_t seq)> is_retained;  ///< Whether the segment holding seq is on disk
};

struct ResyncDecision {
  enum class Kind : uint8_t { kContinue, kFullSync, kRefuse };
  Kind kind = Kind::kRefuse;
  uint64_t start_seq = 0;                      ///< kContinue: first sequence to send
  RefuseCode refuse = RefuseCode::kMalformed;  ///< kRefuse only
  std::string detail;                          ///< kRefuse with kNotPrimary: own_source
};

/**
 * @brief Decide the answer to a HELLO
 * @param hello The decoded HELLO, or the decode error (answered as malformed)
 */
ResyncDecision DecideResync(const utils::Expected<HelloFields, utils::Error>& hello, const ResyncLocal& local);

}  // namespace nvecd::server::replication
