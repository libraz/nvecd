#include "server/replication/resync_decision.h"

#include "utils/string_utils.h"

namespace nvecd::server::replication {

namespace {

ResyncDecision Refuse(RefuseCode code, std::string detail = {}) {
  ResyncDecision d;
  d.kind = ResyncDecision::Kind::kRefuse;
  d.refuse = code;
  d.detail = std::move(detail);
  return d;
}

ResyncDecision FullSync() {
  ResyncDecision d;
  d.kind = ResyncDecision::Kind::kFullSync;
  return d;
}

ResyncDecision Continue(uint64_t start_seq) {
  ResyncDecision d;
  d.kind = ResyncDecision::Kind::kContinue;
  d.start_seq = start_seq;
  return d;
}

bool Outside(uint16_t value, uint16_t lo, uint16_t hi) {
  return value < lo || value > hi;
}

}  // namespace

ResyncDecision DecideResync(const utils::Expected<HelloFields, utils::Error>& hello_result, const ResyncLocal& local) {
  if (!hello_result) {
    return Refuse(RefuseCode::kMalformed);
  }
  const HelloFields& hello = *hello_result;

  if (!local.password.empty() && !utils::ConstantTimeEquals(local.password, hello.password)) {
    return Refuse(RefuseCode::kAuth);
  }
  if (hello.run_id == local.run_id) {
    return Refuse(RefuseCode::kSelf);
  }
  if (!local.is_primary) {
    return Refuse(RefuseCode::kNotPrimary, local.own_source);
  }
  if (local.role_change) {
    return Refuse(RefuseCode::kBusy);
  }
  if (Outside(local.wal_version, hello.wal_ver_min, hello.wal_ver_max) ||
      Outside(local.snapshot_version, hello.snap_ver_min, hello.snap_ver_max) || hello.proto < local.protocol_version) {
    return Refuse(RefuseCode::kVersion);
  }
  if (hello.dimension != 0 && local.dimension != 0 && hello.dimension != local.dimension) {
    return Refuse(RefuseCode::kDimension);
  }

  const bool discard = (hello.flags & kHelloFlagDiscard) != 0;
  const bool local_empty = (hello.flags & kHelloFlagHasLocalData) == 0;
  const uint64_t p = hello.applied_seq;
  const auto unknown_history = [&] {
    return (local_empty || discard) ? FullSync() : Refuse(RefuseCode::kUnknownHistory);
  };

  if (hello.lineage.empty()) {
    return unknown_history();
  }

  const LineageEntry& last = hello.lineage.back();
  size_t found = local.lineage.size();
  for (size_t i = 0; i < local.lineage.size(); ++i) {
    if (local.lineage[i].history_id == last.history_id) {
      found = i;
      break;
    }
  }
  if (found == local.lineage.size()) {
    return unknown_history();
  }

  // p must lie within [first_seq - 1, end of that history]; first_seq >= 1 in a valid lineage.
  const uint64_t lower = local.lineage[found].first_seq - 1;
  const bool is_last = found + 1 == local.lineage.size();
  const uint64_t upper = is_last ? local.durable_seq : local.lineage[found + 1].first_seq - 1;
  if (p < lower || p > upper) {
    return discard ? FullSync() : Refuse(RefuseCode::kDiverged);
  }

  // p + 1 would wrap; no real sequence gets here.
  if (p == UINT64_MAX) {
    return FullSync();
  }
  if (p == local.current_seq || (local.is_retained && local.is_retained(p + 1))) {
    return Continue(p + 1);
  }
  return FullSync();
}

}  // namespace nvecd::server::replication
