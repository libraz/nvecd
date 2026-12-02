/**
 * @file manager.cpp
 * @brief Replication manager: role changes, handover, start-up and status
 */

#include "server/replication/manager.h"

#include <netdb.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <set>
#include <utility>

#include "server/handlers/dump_handler.h"
#include "server/replication/config_fingerprint.h"
#include "server/server_types.h"
#include "storage/snapshot_format.h"
#include "storage/wal.h"
#include "utils/structured_log.h"
#include "vectors/vector_store.h"

namespace nvecd::server::replication {

namespace {

constexpr uint64_t kBytesPerMegabyte = 1024ULL * 1024ULL;
/// How often a PROMOTE frame waiting for the role mutex checks that its session is still open.
constexpr auto kRoleWaitSlice = std::chrono::milliseconds(50);

std::string Endpoint(const std::string& host, uint16_t port) {
  return host + ":" + std::to_string(port);
}

ControlResult Failure(ControlError error, std::string detail = {}) {
  ControlResult result;
  result.error = error;
  result.detail = std::move(detail);
  return result;
}

ControlResult Invalid(std::string message) {
  return Failure(ControlError::kInvalidState, std::move(message));
}

const char* RejectCodeName(uint8_t code) {
  switch (static_cast<RejectCode>(code)) {
    case RejectCode::kNotFollowing:
      return "not-following";
    case RejectCode::kPositionMismatch:
      return "position-mismatch";
    case RejectCode::kLoading:
      return "loading";
    case RejectCode::kDurabilityFailed:
      return "durability-failed";
    case RejectCode::kWindowExceeded:
      return "window-exceeded";
  }
  return "unknown";
}

/// Numeric addresses @p host resolves to; empty when it does not resolve.
std::set<std::string> ResolveAddresses(const std::string& host) {
  std::set<std::string> addresses;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  if (::getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0) {
    return addresses;
  }
  for (addrinfo* entry = found; entry != nullptr; entry = entry->ai_next) {
    std::array<char, NI_MAXHOST> text{};
    if (::getnameinfo(entry->ai_addr, entry->ai_addrlen, text.data(), text.size(), nullptr, 0, NI_NUMERICHOST) == 0) {
      addresses.emplace(text.data());
    }
  }
  ::freeaddrinfo(found);
  return addresses;
}

}  // namespace

utils::Expected<std::unique_ptr<Manager>, utils::Error> Manager::Open(HandlerContext* ctx, ManagerOptions options) {
  const std::string& wal_dir = ctx->config->wal.dir;
  std::error_code created_dir;
  std::filesystem::create_directories(wal_dir, created_dir);
  if (created_dir) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kStorageWriteError,
                         "Failed to create WAL directory " + wal_dir + ": " + created_dir.message()));
  }
  auto store = options.standby ? StateStore::OpenStandby(wal_dir) : StateStore::Open(wal_dir);
  if (!store) {
    return utils::MakeUnexpected(store.error());
  }
  std::unique_ptr<Manager> manager(new Manager(ctx, std::move(options), std::move(*store)));
  if (!manager->store_.exists()) {
    const bool replica = ctx->config->replication.initial_role == "replica";
    // A primary no replica can reach keeps its root history in memory until its first FOLLOW.
    if (!replica && !ctx->config->replication.listen.enable) {
      manager->store_.HoldInMemory();
    }
    auto initialized = manager->store_.Update([replica](ReplicationState& state) {
      state = ReplicationState{};
      state.role = replica ? Role::kReplica : Role::kPrimary;
      if (!replica) {
        state.lineage.push_back(LineageEntry{RandomId128(), 1});
      }
    });
    if (!initialized) {
      return utils::MakeUnexpected(initialized.error());
    }
  }
  return manager;
}

Manager::Manager(HandlerContext* ctx, ManagerOptions options, StateStore store)
    : ctx_(ctx),
      options_(std::move(options)),
      store_(std::move(store)),
      run_id_(RandomId128()),
      events_fingerprint_(EventsFingerprint(ctx->config->events)) {}

Manager::~Manager() {
  Stop();
}

bool Manager::SyncPending() const {
  return store_.Get().sync_pending;
}

utils::Expected<void, utils::Error> Manager::Start() {
  const std::lock_guard<std::timed_mutex> role(role_mutex_);
  const ReplicationState state = store_.Get();
  if (state.sync_pending) {
    // The interrupted sync left data of no known history: drop it and sync again from scratch.
    if (auto removed = handlers::RemoveCheckpointSidecars(ctx_->config->snapshot.dir); !removed) {
      return removed;
    }
    if (auto reset = ctx_->wal->Reset(0); !reset) {
      return reset;
    }
  }

  source_ = std::make_unique<Source>(
      ctx_, [this] { return View(); }, ctx_->config->replication.timeout_ms, options_.release_connection);
  source_->SetMaxLagBytes(ctx_->config->replication.max_lag_mb * kBytesPerMegabyte);
  source_ready_.store(true, std::memory_order_release);

  if (state.role == Role::kPrimary) {
    ctx_->replica_role.store(false, std::memory_order_release);
    return {};
  }
  ctx_->replica_role.store(true, std::memory_order_release);
  if (options_.set_decay_enabled) {
    options_.set_decay_enabled(false);
  }
  if (state.lineage.empty() || state.sync_pending) {
    auto load = handlers::BeginLoadWhenFree(*ctx_);
    if (!load) {
      return utils::MakeUnexpected(load.error());
    }
    load_slot_.emplace(std::move(*load));
  }
  if (!state.source_host.empty()) {
    StartLink(state.source_host, state.source_port);
  }
  return {};
}

void Manager::Stop() {
  const std::lock_guard<std::timed_mutex> role(role_mutex_);
  if (stopped_) {
    return;
  }
  stopped_ = true;
  StopLink();
  if (source_) {
    source_->Stop();
  }
  load_slot_.reset();
}

bool Manager::AcceptReplica(int fd, const std::string& peer_ip) {
  return source_ready_.load(std::memory_order_acquire) && source_->Accept(fd, peer_ip);
}

void Manager::SetMaxLagBytes(uint64_t bytes) {
  if (source_ready_.load(std::memory_order_acquire)) {
    source_->SetMaxLagBytes(bytes);
  }
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

ReplicationStatus Manager::GetStatus() const {
  const ReplicationState state = store_.Get();
  ReplicationStatus status;
  status.role = state.role == Role::kPrimary ? "primary" : "replica";
  if (!state.lineage.empty() && store_.persistent()) {
    status.replication_history_id = IdToHex(state.lineage.back().history_id);
  }
  if (ctx_->wal != nullptr) {
    status.wal_sequence = ctx_->wal->CurrentSequence();
    status.wal_durable_sequence = ctx_->wal->DurableSequence();
  }
  if (!state.source_host.empty()) {
    status.replication_source = Endpoint(state.source_host, state.source_port);
  }
  status.replication_link_state = "none";
  {
    const std::lock_guard<std::mutex> lock(link_mutex_);
    status.replication_full_syncs = retired_link_full_syncs_;
    if (link_) {
      const LinkStatus link = link_->Status();
      status.replication_full_syncs += link.full_syncs;
      status.replication_link_state = link.state;
      status.replication_applied_sequence = link.applied_seq;
      status.replication_lag_records = link.lag_records;
      status.replication_lag_ms = link.lag_ms;
      status.replication_config_mismatch = link.config_mismatch ? 1U : 0U;
    }
  }
  if (source_ready_.load(std::memory_order_acquire)) {
    status.replication_full_syncs += source_->FullSyncsServed();
    for (const ReplicaInfo& info : source_->Replicas()) {
      ReplicaStatus replica;
      replica.addr = Endpoint(info.peer_ip, info.listen_port);
      replica.state = info.streaming ? "streaming" : "syncing";
      replica.acked_sequence = info.acked_seq;
      replica.lag_records =
          status.wal_durable_sequence > info.acked_seq ? status.wal_durable_sequence - info.acked_seq : 0;
      replica.lag_ms = info.lag_ms;
      status.replication_config_mismatch |= info.config_mismatch ? 1U : 0U;
      status.replicas.push_back(std::move(replica));
    }
  }
  status.replication_replicas = status.replicas.size();
  status.replication_records_skipped = ctx_->stats.replication_records_skipped.load(std::memory_order_relaxed);
  if (handover_running_.load(std::memory_order_acquire)) {
    status.replication_handover_state = "in-progress";
  } else if (state.handover_pending()) {
    status.replication_handover_state = "unresolved";
  } else {
    status.replication_handover_state = "none";
  }
  {
    const std::lock_guard<std::mutex> lock(result_mutex_);
    status.replication_last_handover_result = last_handover_result_;
  }
  return status;
}

// ---------------------------------------------------------------------------
// Role changes
// ---------------------------------------------------------------------------

std::optional<std::string> Manager::RoleChangeBlocker() const {
  if (ctx_->durability_failed.load(std::memory_order_acquire)) {
    return "cannot change role: durability failed";
  }
  if (ctx_->read_only.load(std::memory_order_acquire)) {
    return "cannot change role: snapshot in progress";
  }
  // On a replica the load session is the manager's own (DUMP LOAD is refused there).
  if (ctx_->loading.load(std::memory_order_acquire) && !ctx_->replica_role.load(std::memory_order_acquire)) {
    return "cannot change role: loading";
  }
  return std::nullopt;
}

void Manager::EndRoleChange() {
  ctx_->role_change.store(false, std::memory_order_release);
  if (!ctx_->replica_role.load(std::memory_order_acquire) && options_.set_decay_enabled) {
    options_.set_decay_enabled(true);
  }
}

utils::Expected<void, utils::Error> Manager::Persist(const std::function<void(ReplicationState&)>& mutate) {
  auto updated = store_.Update(mutate);
  if (!updated) {
    ctx_->durability_failed.store(true, std::memory_order_release);
    utils::StructuredLog().Event("replication_state_write_failed").Field("error", updated.error().message()).Error();
  }
  return updated;
}

ControlResult Manager::Follow(const std::string& host, uint16_t port, bool discard) {
  std::unique_lock<std::timed_mutex> role(role_mutex_, std::try_to_lock);
  if (!role.owns_lock()) {
    return Failure(ControlError::kBusy);
  }
  if (stopped_) {
    return Invalid("cannot change role: shutting down");
  }
  const bool was_primary = !ctx_->replica_role.load(std::memory_order_acquire);
  ctx_->role_change.store(true, std::memory_order_release);
  if (auto blocker = RoleChangeBlocker()) {
    EndRoleChange();
    return Invalid(*blocker);
  }
  if (was_primary) {
    if (options_.set_decay_enabled) {
      options_.set_decay_enabled(false);
    }
    ctx_->snapshot_coordinator.DrainAdmittedWrites();
  }

  // The probe carries the HELLO the link would send, so the answer is the one the link will get.
  const ReplicationState state = store_.Get();
  HelloFields hello = BaseHello();
  if (discard) {
    hello.flags |= kHelloFlagDiscard;
  }
  if (!state.sync_pending) {
    hello.lineage = state.lineage;
    hello.applied_seq = ctx_->wal->CurrentSequence();
    if (!handlers::IsLocalDatasetEmpty(*ctx_)) {
      hello.flags |= kHelloFlagHasLocalData;
    }
  }
  const ProbeResult probe = ReplicaLink::Probe(host, port, hello, ctx_->config->replication.timeout_ms);
  if (probe.kind == ProbeResult::kCannotConnect) {
    EndRoleChange();
    return Failure(ControlError::kCannotConnect, probe.detail);
  }
  if (probe.kind == ProbeResult::kRefused) {
    EndRoleChange();
    const auto code = static_cast<RefuseCode>(probe.refuse_code);
    if (code == RefuseCode::kSelf) {
      return Failure(ControlError::kSelf);
    }
    return Failure(ControlError::kRefused, RefuseCodeName(code));
  }

  source_->CloseAll();
  store_.PersistFromNow();
  auto persisted = Persist([&](ReplicationState& next) {
    next.role = Role::kReplica;
    next.source_host = host;
    next.source_port = port;
    next.discard_pending = discard;
    next.handover_host.clear();
    next.handover_port = 0;
  });
  if (!persisted) {
    EndRoleChange();
    return Invalid("cannot change role: " + persisted.error().message());
  }
  ctx_->replica_role.store(true, std::memory_order_release);
  StartLink(host, port);
  ctx_->role_change.store(false, std::memory_order_release);

  ControlResult result;
  result.detail = probe.kind == ProbeResult::kContinue ? "continue" : "fullsync";
  result.peer = Endpoint(host, port);
  return result;
}

ControlResult Manager::Promote(bool force) {
  std::unique_lock<std::timed_mutex> role(role_mutex_, std::try_to_lock);
  if (!role.owns_lock()) {
    return Failure(ControlError::kBusy);
  }
  if (stopped_) {
    return Invalid("cannot change role: shutting down");
  }
  ReplicationState state = store_.Get();
  if (state.role == Role::kPrimary) {
    return Invalid("already primary");
  }
  if (state.handover_pending() && !force) {
    return Invalid("handover unresolved; promote " + Endpoint(state.handover_host, state.handover_port) +
                   " or use FORCE");
  }
  ctx_->role_change.store(true, std::memory_order_release);
  if (auto blocker = RoleChangeBlocker()) {
    EndRoleChange();
    return Invalid(*blocker);
  }
  bool syncing = state.sync_pending;
  {
    const std::lock_guard<std::mutex> lock(link_mutex_);
    syncing = syncing || (link_ && link_->Status().state == "syncing");
  }
  if (syncing) {
    EndRoleChange();
    return Invalid("cannot promote: loading");
  }

  StopLink();
  // A sync may have started between the check and the stop.
  state = store_.Get();
  auto resume = [&] {
    if (!state.source_host.empty() && !ctx_->durability_failed.load(std::memory_order_acquire)) {
      StartLink(state.source_host, state.source_port);
    }
    EndRoleChange();
  };
  if (state.sync_pending) {
    resume();
    return Invalid("cannot promote: loading");
  }
  if (auto synced = ctx_->wal->SyncNow(); !synced) {
    ctx_->durability_failed.store(true, std::memory_order_release);
    resume();
    return Invalid("cannot promote: " + synced.error().message());
  }

  const LineageEntry entry{RandomId128(), state.lineage.empty() ? 1 : ctx_->wal->CurrentSequence() + 1};
  auto persisted = Persist([&](ReplicationState& next) {
    next.role = Role::kPrimary;
    next.source_host.clear();
    next.source_port = 0;
    next.handover_host.clear();
    next.handover_port = 0;
    next.discard_pending = false;
    next.lineage.push_back(entry);
  });
  if (!persisted) {
    resume();
    return Invalid("cannot promote: " + persisted.error().message());
  }
  BecomePrimaryLocked();

  ControlResult result;
  result.detail = IdToHex(entry.history_id);
  result.sequence = entry.first_seq;
  return result;
}

void Manager::BecomePrimaryLocked() {
  load_slot_.reset();
  ctx_->replica_role.store(false, std::memory_order_release);
  ctx_->role_change.store(false, std::memory_order_release);
  if (options_.set_decay_enabled) {
    options_.set_decay_enabled(true);
  }
}

ControlResult Manager::Handover(const std::string& host, uint16_t port, uint32_t timeout_ms) {
  std::unique_lock<std::timed_mutex> role(role_mutex_, std::try_to_lock);
  if (!role.owns_lock()) {
    return Failure(ControlError::kBusy);
  }
  if (stopped_) {
    return Invalid("cannot change role: shutting down");
  }
  const ReplicationState state = store_.Get();
  if (state.role != Role::kPrimary) {
    return Invalid("not primary");
  }
  auto record = [this](std::string text) {
    const std::lock_guard<std::mutex> lock(result_mutex_);
    last_handover_result_ = std::move(text);
  };

  const std::set<std::string> addresses = ResolveAddresses(host);
  std::optional<ReplicaInfo> target;
  for (const ReplicaInfo& info : source_->Replicas()) {
    if (info.streaming && info.listen_port == port && addresses.count(info.peer_ip) != 0) {
      target = info;
      break;
    }
  }
  if (!target) {
    record("target is not a streaming replica");
    return Invalid("handover target is not a streaming replica");
  }

  ctx_->role_change.store(true, std::memory_order_release);
  if (auto blocker = RoleChangeBlocker()) {
    EndRoleChange();
    record(*blocker);
    return Invalid(*blocker);
  }
  handover_running_.store(true, std::memory_order_release);
  struct RunningFlag {
    std::atomic<bool>& flag;
    ~RunningFlag() { flag.store(false, std::memory_order_release); }
  } running{handover_running_};

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  if (options_.set_decay_enabled) {
    options_.set_decay_enabled(false);
  }
  ctx_->snapshot_coordinator.DrainAdmittedWrites();
  if (auto synced = ctx_->wal->SyncNow(); !synced) {
    ctx_->durability_failed.store(true, std::memory_order_release);
    EndRoleChange();
    record("failed: " + synced.error().message());
    return Invalid("handover failed: " + synced.error().message() + "; still primary");
  }
  const uint64_t final_seq = ctx_->wal->CurrentSequence();

  if (!source_->WaitAcked(target->session_id, final_seq, deadline)) {
    EndRoleChange();
    record("timed out");
    return Failure(ControlError::kTimeout);
  }

  const std::string peer = Endpoint(host, port);
  auto demoted = Persist([&](ReplicationState& next) {
    next.role = Role::kReplica;
    next.source_host = host;
    next.source_port = port;
    next.handover_host = host;
    next.handover_port = port;
    next.discard_pending = false;
  });
  if (!demoted) {
    EndRoleChange();
    record("failed: " + demoted.error().message());
    return Invalid("handover failed: " + demoted.error().message() + "; still primary");
  }
  ctx_->replica_role.store(true, std::memory_order_release);

  const auto remaining =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
  const auto window = static_cast<uint32_t>(std::max<int64_t>(1, remaining));
  const PromoteReply reply =
      source_->SendPromote(target->session_id, final_seq, state.lineage.back().history_id, window);

  switch (reply.outcome) {
    case PromoteReply::kPromoted: {
      // The state file already says replica of the new primary; failing to clear the pending mark only
      // leaves it for the link to clear once it connects.
      (void)Persist([](ReplicationState& next) {
        next.handover_host.clear();
        next.handover_port = 0;
      });
      source_->CloseAll();
      ctx_->role_change.store(false, std::memory_order_release);
      HelloFields hello = BaseHello();
      hello.lineage = store_.Get().lineage;
      hello.applied_seq = final_seq;
      hello.flags |= kHelloFlagHasLocalData;
      const ProbeResult probe = ReplicaLink::Probe(host, port, hello, ctx_->config->replication.timeout_ms);
      StartLink(host, port);
      ControlResult result;
      result.sequence = final_seq;
      result.peer = peer;
      result.follow_version_blocked =
          probe.kind == ProbeResult::kRefused && static_cast<RefuseCode>(probe.refuse_code) == RefuseCode::kVersion;
      record("ok final_seq=" + std::to_string(final_seq) + " primary=" + peer +
             (result.follow_version_blocked ? " follow=version-blocked" : ""));
      return result;
    }
    case PromoteReply::kRejected: {
      const std::string code = RejectCodeName(reply.reject_code);
      auto restored = Persist([](ReplicationState& next) {
        next.role = Role::kPrimary;
        next.source_host.clear();
        next.source_port = 0;
        next.handover_host.clear();
        next.handover_port = 0;
      });
      if (restored) {
        ctx_->replica_role.store(false, std::memory_order_release);
      }
      EndRoleChange();
      record("rejected: " + code);
      return Failure(ControlError::kRejected, code);
    }
    case PromoteReply::kNoReply:
      break;
  }
  // Unresolved: stay a replica of the target with the pending mark, and keep trying to follow it.
  ctx_->role_change.store(false, std::memory_order_release);
  StartLink(host, port);
  record("unresolved");
  return Failure(ControlError::kUnresolved);
}

utils::Expected<void, utils::Error> Manager::OnDatasetReplaced() {
  std::unique_lock<std::timed_mutex> role(role_mutex_, std::try_to_lock);
  if (!role.owns_lock() || ctx_->role_change.load(std::memory_order_acquire)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kReplicationRoleConflict, "Role change in progress"));
  }
  if (ctx_->replica_role.load(std::memory_order_acquire)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kReplicationRoleConflict, "DUMP LOAD is not allowed on a replica"));
  }
  // The loaded data starts a history of its own; replicas of the old one are refused from here on.
  const LineageEntry entry{RandomId128(), ctx_->wal->CurrentSequence() + 1};
  if (auto persisted = Persist([&](ReplicationState& next) { next.lineage = {entry}; }); !persisted) {
    return persisted;
  }
  source_->CloseAll();
  return {};
}

// ---------------------------------------------------------------------------
// Link and source plumbing
// ---------------------------------------------------------------------------

HelloFields Manager::BaseHello() const {
  HelloFields hello;
  hello.run_id = run_id_;
  hello.wal_ver_min = static_cast<uint16_t>(storage::kWalVersion);
  hello.wal_ver_max = static_cast<uint16_t>(storage::kWalVersion);
  hello.snap_ver_min = static_cast<uint16_t>(storage::snapshot_format::kMinSupportedVersion);
  hello.snap_ver_max = static_cast<uint16_t>(storage::snapshot_format::kMaxSupportedVersion);
  hello.events_fingerprint = events_fingerprint_;
  hello.dimension = static_cast<uint32_t>(ctx_->vector_store != nullptr ? ctx_->vector_store->GetDimension() : 0);
  hello.listen_port = options_.listen_port ? options_.listen_port() : 0;
  hello.node_version = options_.node_version;
  hello.password = ctx_->config->replication.password;
  return hello;
}

HandshakeView Manager::View() const {
  const ReplicationState state = store_.Get();
  HandshakeView view;
  view.is_primary = state.role == Role::kPrimary && !ctx_->replica_role.load(std::memory_order_acquire);
  view.role_change = ctx_->role_change.load(std::memory_order_acquire);
  view.run_id = run_id_;
  view.lineage = state.lineage;
  view.events_fingerprint = events_fingerprint_;
  view.dimension = static_cast<uint32_t>(ctx_->vector_store != nullptr ? ctx_->vector_store->GetDimension() : 0);
  view.password = ctx_->config->replication.password;
  if (!state.source_host.empty()) {
    view.own_source = Endpoint(state.source_host, state.source_port);
  }
  return view;
}

LinkCallbacks Manager::MakeLinkCallbacks() {
  LinkCallbacks callbacks;
  callbacks.state = [this] { return store_.Get(); };
  // Every state write the link makes follows an accepted handshake, which is what resolves a pending handover.
  callbacks.update_state = [this](const std::function<void(ReplicationState&)>& mutate) {
    return Persist([&mutate](ReplicationState& next) {
      mutate(next);
      next.handover_host.clear();
      next.handover_port = 0;
    });
  };
  callbacks.on_promote = [this](uint64_t final_seq, const std::array<uint8_t, 16>& history_id, uint32_t window_ms,
                                const std::function<bool()>& session_alive) {
    return OnPromote(final_seq, history_id, window_ms, session_alive);
  };
  callbacks.hello = [this] { return BaseHello(); };
  callbacks.load_slot = [this]() -> std::optional<SnapshotCoordinator::Load>& { return load_slot_; };
  return callbacks;
}

PromoteReply Manager::OnPromote(uint64_t final_seq, const std::array<uint8_t, 16>& history_id, uint32_t /*window_ms*/,
                                const std::function<bool()>& session_alive) {
  // An operator role change holding the mutex may be stopping this very link; waiting in slices lets
  // the closed session end the wait instead of deadlocking the join.
  std::unique_lock<std::timed_mutex> role(role_mutex_, std::defer_lock);
  while (!role.try_lock_for(kRoleWaitSlice)) {
    if (!session_alive()) {
      return PromoteReply{};
    }
  }
  auto reject = [](RejectCode code) {
    PromoteReply reply;
    reply.outcome = PromoteReply::kRejected;
    reply.reject_code = static_cast<uint8_t>(code);
    return reply;
  };

  const ReplicationState state = store_.Get();
  if (stopped_ || state.role != Role::kReplica || state.lineage.empty() ||
      state.lineage.back().history_id != history_id) {
    return reject(RejectCode::kNotFollowing);
  }
  if (ctx_->durability_failed.load(std::memory_order_acquire)) {
    return reject(RejectCode::kDurabilityFailed);
  }
  if (state.sync_pending || load_slot_.has_value()) {
    return reject(RejectCode::kLoading);
  }
  // A record appended but still being applied finishes before the position is judged.
  ctx_->snapshot_coordinator.DrainAdmittedWrites();
  if (ctx_->wal->CurrentSequence() != final_seq) {
    return reject(RejectCode::kPositionMismatch);
  }

  ctx_->role_change.store(true, std::memory_order_release);
  if (auto synced = ctx_->wal->SyncNow(); !synced) {
    ctx_->durability_failed.store(true, std::memory_order_release);
    ctx_->role_change.store(false, std::memory_order_release);
    return reject(RejectCode::kDurabilityFailed);
  }
  if (!session_alive()) {
    ctx_->role_change.store(false, std::memory_order_release);
    return reject(RejectCode::kWindowExceeded);
  }
  const LineageEntry entry{RandomId128(), final_seq + 1};
  auto persisted = Persist([&](ReplicationState& next) {
    next.role = Role::kPrimary;
    next.source_host.clear();
    next.source_port = 0;
    next.handover_host.clear();
    next.handover_port = 0;
    next.discard_pending = false;
    next.lineage.push_back(entry);
  });
  if (!persisted) {
    ctx_->role_change.store(false, std::memory_order_release);
    return reject(RejectCode::kDurabilityFailed);
  }
  BecomePrimaryLocked();
  utils::StructuredLog()
      .Event("replication_promoted")
      .Field("history_id", IdToHex(entry.history_id))
      .Field("first_seq", entry.first_seq)
      .Info();

  PromoteReply reply;
  reply.outcome = PromoteReply::kPromoted;
  reply.new_history_id = entry.history_id;
  reply.first_seq = entry.first_seq;
  return reply;
}

void Manager::StartLink(const std::string& host, uint16_t port) {
  StopLink();
  auto link = std::make_unique<ReplicaLink>(ctx_, MakeLinkCallbacks(), ctx_->config->replication.timeout_ms);
  link->Start(host, port);
  const std::lock_guard<std::mutex> lock(link_mutex_);
  link_ = std::move(link);
}

void Manager::StopLink() {
  std::unique_ptr<ReplicaLink> link;
  uint64_t counted = 0;
  {
    // Counted as the link leaves, so the status total never dips while it stops.
    const std::lock_guard<std::mutex> lock(link_mutex_);
    link = std::move(link_);
    if (link) {
      counted = link->Status().full_syncs;
      retired_link_full_syncs_ += counted;
    }
  }
  if (link) {
    link->Stop();
    const uint64_t late = link->Status().full_syncs - counted;
    const std::lock_guard<std::mutex> lock(link_mutex_);
    retired_link_full_syncs_ += late;
  }
}

}  // namespace nvecd::server::replication
