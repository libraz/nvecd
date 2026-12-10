/**
 * @file request_dispatcher_test.cpp
 * @brief Unit tests for RequestDispatcher command routing and auth
 */

#include "server/request_dispatcher.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "../utils/item_store_probes.h"
#include "cache/similarity_cache.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "log_capture.h"
#include "server/protocol_framing.h"
#include "server/refusal_log.h"
#include "server/server_types.h"
#include "server/wal_codec.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "utils/error_class.h"
#include "utils/log_words.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

using namespace nvecd::server;

// ============================================================================
// Test fixture (mirrors handler_test.cpp pattern)
// ============================================================================

class RequestDispatcherTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_ = std::make_unique<nvecd::config::Config>();
    config_->events = events_cfg_;
    event_store_ = std::make_unique<nvecd::events::EventStore>(events_cfg_);

    co_index_ = std::make_unique<nvecd::events::CoOccurrenceIndex>();

    nvecd::config::VectorsConfig vectors_cfg;
    vector_store_ = std::make_unique<nvecd::vectors::VectorStore>(vectors_cfg);
    metadata_store_ = std::make_unique<nvecd::vectors::MetadataStore>();

    nvecd::config::SimilarityConfig sim_cfg;
    similarity_engine_ = std::make_unique<nvecd::similarity::SimilarityEngine>(
        event_store_.get(), co_index_.get(), vector_store_.get(), sim_cfg, vectors_cfg, metadata_store_.get());

    cache_ = std::make_unique<nvecd::cache::SimilarityCache>(1024 * 1024, 0, 0);

    auto manager_result = nvecd::config::RuntimeVariableManager::Create(*config_);
    ASSERT_TRUE(manager_result.has_value()) << "Failed to create RuntimeVariableManager";
    variable_manager_ = std::move(*manager_result);

    // Construct HandlerContext via placement new (contains atomics)
    ctx_ = new (ctx_storage_) HandlerContext{/*.event_store=*/event_store_.get(),
                                             /*.co_index=*/co_index_.get(),
                                             /*.vector_store=*/vector_store_.get(),
                                             /*.metadata_store=*/metadata_store_.get(),
                                             /*.similarity_engine=*/similarity_engine_.get(),
                                             /*.cache=*/{},
                                             /*.variable_manager=*/variable_manager_.get(),
                                             /*.stats=*/stats_,
                                             /*.config=*/config_.get(),
                                             /*.loading=*/loading_,
                                             /*.read_only=*/read_only_,
                                             /*.dump_dir=*/"/tmp",
                                             /*.requirepass=*/"",
                                             /*.config_dir=*/""};
    ctx_->cache.store(cache_.get(), std::memory_order_release);
    ctx_->write_serialization_gate = &write_serialization_gate_;

    dispatcher_ = std::make_unique<RequestDispatcher>(*ctx_);
  }

  void TearDown() override {
    dispatcher_.reset();
    if (ctx_ != nullptr) {
      ctx_->~HandlerContext();
      ctx_ = nullptr;
    }
  }

  /// Helper: dispatch a command with a fresh ConnectionContext
  std::string Dispatch(const std::string& request) {
    ConnectionContext conn_ctx;
    conn_ctx.authenticated = false;
    return dispatcher_->Dispatch(request, conn_ctx);
  }

  /// Helper: dispatch with an explicit ConnectionContext
  std::string Dispatch(const std::string& request, ConnectionContext& conn_ctx) {
    return dispatcher_->Dispatch(request, conn_ctx);
  }

  /// Events settings both the store and the server read; set before SetUp to vary them.
  nvecd::config::EventsConfig events_cfg_;
  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex write_serialization_gate_;
  std::unique_ptr<nvecd::config::Config> config_;
  std::unique_ptr<nvecd::events::EventStore> event_store_;
  std::unique_ptr<nvecd::events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<nvecd::vectors::VectorStore> vector_store_;
  std::unique_ptr<nvecd::vectors::MetadataStore> metadata_store_;
  std::unique_ptr<nvecd::similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<nvecd::cache::SimilarityCache> cache_;
  std::unique_ptr<nvecd::config::RuntimeVariableManager> variable_manager_;

  alignas(HandlerContext) char ctx_storage_[sizeof(HandlerContext)]{};  // NOLINT(modernize-avoid-c-arrays)
  HandlerContext* ctx_ = nullptr;
  std::unique_ptr<RequestDispatcher> dispatcher_;
};

TEST_F(RequestDispatcherTest, ReplaysLegacyCoOccurrenceMaintenanceRecord) {
  // The 9-byte form carries no decay time; the record's own timestamp stands in for it.
  co_index_->SetScore("item1", "item2", 100.0F);
  nvecd::storage::WalRecord record;
  record.op = nvecd::storage::WalOpType::kCoOccurrenceMaintenance;
  record.timestamp_us = 1'700'000'000'900'000ULL;
  const double alpha = 0.5;
  record.payload.resize(sizeof(alpha) + sizeof(uint8_t));
  std::memcpy(record.payload.data(), &alpha, sizeof(alpha));
  record.payload[sizeof(alpha)] = 0;

  auto replayed = dispatcher_->ReplayRecord(record);
  ASSERT_TRUE(replayed.has_value()) << replayed.error().message();
  EXPECT_FLOAT_EQ(co_index_->GetScore("item1", "item2"), 50.0F);
  EXPECT_EQ(co_index_->GetLastDecayTime(), 1'700'000'000ULL);
}

TEST_F(RequestDispatcherTest, RejectsMalformedCoOccurrenceMaintenanceWalRecord) {
  nvecd::storage::WalRecord record;
  record.op = nvecd::storage::WalOpType::kCoOccurrenceMaintenance;
  record.payload = {0x00};
  EXPECT_FALSE(dispatcher_->ReplayRecord(record).has_value());
}

// ============================================================================
// Basic dispatch tests
// ============================================================================

TEST_F(RequestDispatcherTest, UnknownCommandReturnsError) {
  auto response = Dispatch("FOOBAR\r\n");
  EXPECT_NE(response.find("ERROR"), std::string::npos);
}

TEST_F(RequestDispatcherTest, EmptyRequestReturnsError) {
  auto response = Dispatch("");
  EXPECT_NE(response.find("ERROR"), std::string::npos);
}

TEST_F(RequestDispatcherTest, WalAppendFailureIsReturnedToClient) {
  // A non-open WAL deterministically rejects Append. The dispatcher must not
  // acknowledge the write as durable when that happens.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;

  auto response = Dispatch("VECSET durable_item 1 0 0\r\n");
  EXPECT_EQ(response, "ERROR PERSISTENCE Writes are refused until restart\r\n");
  EXPECT_FALSE(vector_store_->HasVector("durable_item"));
  EXPECT_TRUE(ctx_->durability_failed.load(std::memory_order_acquire));
  EXPECT_FALSE(read_only_.load(std::memory_order_acquire));
}

TEST_F(RequestDispatcherTest, WalFailureLeavesEveryMutationTypeUnchanged) {
  ASSERT_TRUE(vector_store_->SetVector("existing", {1.0F, 0.0F, 0.0F}).has_value());
  metadata_store_->Set("existing", {{"state", std::string("before")}});
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;

  EXPECT_EQ(Dispatch("EVENT ctx ADD new 10\r\n"), "ERROR PERSISTENCE Writes are refused until restart\r\n");
  ctx_->durability_failed.store(false, std::memory_order_release);
  EXPECT_EQ(Dispatch("METASET existing state:after\r\n"), "ERROR PERSISTENCE Writes are refused until restart\r\n");
  ctx_->durability_failed.store(false, std::memory_order_release);
  EXPECT_EQ(Dispatch("VECDEL existing\r\n"), "ERROR PERSISTENCE Writes are refused until restart\r\n");

  EXPECT_TRUE(event_store_->GetStates("ctx").empty());
  ASSERT_TRUE(metadata_store_->Get("existing").has_value());
  EXPECT_EQ(std::get<std::string>(metadata_store_->Get("existing")->at("state")), "before");
  EXPECT_TRUE(vector_store_->HasVector("existing"));
}

TEST_F(RequestDispatcherTest, WalCanExcludeVectorPayloads) {
  // include_vectors=false deliberately makes snapshots the vector durability
  // boundary. A non-open WAL must therefore not prevent a VECSET response.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  config_->wal.include_vectors = false;

  const auto response = Dispatch("VECSET snapshot_backed_item 1 0 0\r\n");
  EXPECT_NE(response.find("OK VECSET"), std::string::npos);
}

// ============================================================================
// Authentication tests
// ============================================================================

TEST_F(RequestDispatcherTest, AuthRequired_BlocksWriteWithoutAuth) {
  ctx_->requirepass = "secret123";

  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;

  auto response = Dispatch("EVENT ctx1 ADD item1 95\r\n", conn_ctx);
  EXPECT_EQ(response, "ERROR NOAUTH Authentication required\r\n");
}

namespace {

/// Every CommandType value, keyed by the privilege the protocol grants it.
/// Sized by CommandType::kCount so the table cannot silently fall behind the
/// enum: an added command type that is not listed here fails the size check
/// below, and a value listed twice or not at all fails the coverage check.
constexpr std::array<CommandType, 10> kWriteCommands = {
    CommandType::kEvent,       CommandType::kVecset,      CommandType::kVecdel, CommandType::kMetaset,
    CommandType::kItemdel,     CommandType::kCtxdel,      CommandType::kSet,    CommandType::kCacheClear,
    CommandType::kCacheEnable, CommandType::kCacheDisable};
constexpr std::array<CommandType, 9> kAdminCommands = {
    CommandType::kDumpSave,          CommandType::kDumpLoad,           CommandType::kDumpVerify,
    CommandType::kDumpInfo,          CommandType::kDumpStatus,         CommandType::kConfigVerify,
    CommandType::kReplicationFollow, CommandType::kReplicationPromote, CommandType::kReplicationHandover};
constexpr std::array<CommandType, 14> kReadCommands = {CommandType::kSim,           CommandType::kSimv,
                                                       CommandType::kRec,           CommandType::kTop,
                                                       CommandType::kCtxget,        CommandType::kInfo,
                                                       CommandType::kConfigHelp,    CommandType::kConfigShow,
                                                       CommandType::kDebugOn,       CommandType::kDebugOff,
                                                       CommandType::kCacheStats,    CommandType::kGet,
                                                       CommandType::kShowVariables, CommandType::kReplicationStatus};
/// Not reachable as a gated command: AUTH is answered before the gate, an
/// unparsed request never reaches a handler, and kCount is the sentinel. They
/// must nonetheless be classified fail-closed.
constexpr std::array<CommandType, 3> kNonDispatchable = {CommandType::kAuth, CommandType::kUnknown,
                                                         CommandType::kCount};

static_assert(kWriteCommands.size() + kAdminCommands.size() + kReadCommands.size() + kNonDispatchable.size() ==
                  static_cast<size_t>(CommandType::kCount) + 1,
              "every CommandType enumerator must be classified in exactly one privilege table");

bool Contains(const CommandType* begin, const CommandType* end, CommandType value) {
  return std::find(begin, end, value) != end;
}

}  // namespace

TEST(RequestDispatcherAuthTest, PrivilegeClassificationCoversEveryCommandType) {
  // Walk the enum itself, not a hand-written list: a newly added command type
  // that nobody classified appears here as an unclassified value and fails,
  // which is the drift the classification exists to prevent.
  for (size_t raw = 0; raw <= static_cast<size_t>(CommandType::kCount); ++raw) {
    const auto command = static_cast<CommandType>(raw);
    const int listed = static_cast<int>(Contains(kWriteCommands.begin(), kWriteCommands.end(), command)) +
                       static_cast<int>(Contains(kAdminCommands.begin(), kAdminCommands.end(), command)) +
                       static_cast<int>(Contains(kReadCommands.begin(), kReadCommands.end(), command)) +
                       static_cast<int>(Contains(kNonDispatchable.begin(), kNonDispatchable.end(), command));
    EXPECT_EQ(listed, 1) << "CommandType value " << raw << " is classified " << listed << " times";
  }

  for (const auto command : kWriteCommands) {
    EXPECT_EQ(GetCommandPrivilege(command), CommandPrivilege::kWrite) << CommandTypeToString(command);
  }
  for (const auto command : kAdminCommands) {
    EXPECT_EQ(GetCommandPrivilege(command), CommandPrivilege::kAdmin) << CommandTypeToString(command);
  }
  for (const auto command : kReadCommands) {
    EXPECT_EQ(GetCommandPrivilege(command), CommandPrivilege::kRead) << CommandTypeToString(command);
  }
}

TEST(RequestDispatcherAuthTest, UnclassifiedCommandTypeFailsClosed) {
  // The fallback an unclassified value reaches must never be an open read.
  for (const auto command : kNonDispatchable) {
    EXPECT_NE(GetCommandPrivilege(command), CommandPrivilege::kRead) << CommandTypeToString(command);
  }
  EXPECT_EQ(GetCommandPrivilege(static_cast<CommandType>(static_cast<uint8_t>(CommandType::kCount) + 1)),
            CommandPrivilege::kAdmin);
}

TEST_F(RequestDispatcherTest, AuthRequired_AllowsReadWithoutAuth) {
  ctx_->requirepass = "secret123";

  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;

  auto response = Dispatch("INFO\r\n", conn_ctx);
  // INFO is a read command; should not contain NOAUTH
  EXPECT_EQ(response.find("NOAUTH"), std::string::npos);
  // Should contain some info output (not an error about auth)
  EXPECT_NE(response.find("version:"), std::string::npos);
}

TEST_F(RequestDispatcherTest, AuthSuccess) {
  ctx_->requirepass = "correct_password";

  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;

  auto response = Dispatch("AUTH correct_password\r\n", conn_ctx);
  EXPECT_EQ(response, "OK AUTH\r\n");
  EXPECT_TRUE(conn_ctx.authenticated);
}

TEST_F(RequestDispatcherTest, AuthWithoutConfiguredPasswordSaysSo) {
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;

  EXPECT_EQ(Dispatch("AUTH anything\r\n", conn_ctx), "OK AUTH no_password_required\r\n");
}

TEST_F(RequestDispatcherTest, AuthPreservesLeadingTrailingAndRepeatedSpaces) {
  ctx_->requirepass = " leading  and trailing ";

  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;

  // One delimiter separates AUTH from the opaque password; the remaining
  // whitespace belongs to the configured secret and must survive parsing.
  auto response = Dispatch("AUTH  leading  and trailing \r\n", conn_ctx);
  EXPECT_EQ(response, "OK AUTH\r\n");
  EXPECT_TRUE(conn_ctx.authenticated);
}

TEST_F(RequestDispatcherTest, WriteIsRejectedWhileLockSnapshotIsInProgress) {
  read_only_.store(true);
  auto response = Dispatch("VECSET item 1 0\r\n");
  EXPECT_EQ(response, "ERROR READONLY Snapshot in progress\r\n");
}

TEST_F(RequestDispatcherTest, ReplicaRefusesClientWritesAndClosesTheConnection) {
  ctx_->replica_role.store(true);
  ConnectionContext conn_ctx;
  const std::string write = Dispatch("VECSET item 1 0\r\n", conn_ctx);
  EXPECT_EQ(write, "ERROR READONLY Replica; writes go to the primary\r\n");
  EXPECT_TRUE(conn_ctx.close_after_reply);
  EXPECT_FALSE(vector_store_->HasVector("item"));

  ConnectionContext load_ctx;
  const std::string load = Dispatch("DUMP LOAD snapshot.nvec\r\n", load_ctx);
  EXPECT_EQ(load, "ERROR CONFLICT DUMP LOAD is not allowed on a replica\r\n");
  EXPECT_FALSE(load_ctx.close_after_reply);

  ConnectionContext read_ctx;
  EXPECT_EQ(Dispatch("INFO\r\n", read_ctx).find("READONLY"), std::string::npos);
  EXPECT_FALSE(read_ctx.close_after_reply);
}

TEST_F(RequestDispatcherTest, RoleChangeRefusesWritesAndDumps) {
  ctx_->role_change.store(true);
  for (const char* request : {"VECSET item 1 0\r\n", "VECDEL item\r\n", "DUMP SAVE\r\n", "DUMP LOAD x.nvec\r\n"}) {
    SCOPED_TRACE(request);
    ConnectionContext conn_ctx;
    const std::string reply = Dispatch(request, conn_ctx);
    EXPECT_NE(reply.find("ERROR READONLY Role change in progress\r\n"), std::string::npos) << reply;
    EXPECT_FALSE(conn_ctx.close_after_reply);
  }
}

TEST_F(RequestDispatcherTest, ReplicationRoleChangesReportNotEnabledWithoutAControl) {
  for (const char* request :
       {"REPLICATION FOLLOW db1 7000\r\n", "REPLICATION PROMOTE\r\n", "REPLICATION HANDOVER db1 7000 1000\r\n"}) {
    SCOPED_TRACE(request);
    const std::string reply = Dispatch(request);
    EXPECT_EQ(reply.rfind("ERROR CONFLICT replication is not enabled", 0), 0U) << reply;
  }
  EXPECT_EQ(Dispatch("REPLICATION FOLLOW db1 0\r\n").rfind("ERROR ARG Invalid port: 0 (must be 1 to 65535)", 0), 0U);
}

TEST_F(RequestDispatcherTest, ReplicationStatusWithoutAControlReportsAPrimaryWithNoLink) {
  const std::string reply = Dispatch("REPLICATION STATUS\r\n");
  EXPECT_EQ(reply.rfind("OK REPLICATION_STATUS\n\n# Replication\nrole: primary\n", 0), 0U) << reply;
  EXPECT_NE(reply.find("replication_link_state: none\n"), std::string::npos) << reply;
  EXPECT_EQ(reply.substr(reply.size() - 5), "END\r\n");
}

TEST_F(RequestDispatcherTest, ReadsAndWritesAreRejectedWhileSnapshotLoadIsInProgress) {
  loading_.store(true, std::memory_order_release);

  EXPECT_EQ(Dispatch("VECSET item 1 0\r\n"), "ERROR LOADING Snapshot load in progress\r\n");
  EXPECT_EQ(Dispatch("SIM item 10 mode=vectors\r\n"), "ERROR LOADING Snapshot load in progress\r\n");
  EXPECT_FALSE(vector_store_->HasVector("item"));
}

TEST_F(RequestDispatcherTest, SnapshotWriteGateClosesCheckThenMutateRace) {
  // Hold the write gate exclusively with no flag published yet, as a write that
  // passed its first check before the session published its flag would see.
  auto load = ctx_->snapshot_coordinator.BeginLoad(nullptr);
  ASSERT_TRUE(load.has_value());
  auto publication = load->Publish();
  loading_.store(false, std::memory_order_release);
  auto pending_write = std::async(std::launch::async, [this] { return Dispatch("VECSET item 1 0\r\n"); });

  // The write acquired neither the gate nor the store mutation path while the
  // snapshot owns the exclusive barrier.
  EXPECT_EQ(pending_write.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  read_only_.store(true, std::memory_order_release);
  publication.searches.unlock();
  publication.writes.unlock();

  const std::string response = pending_write.get();
  EXPECT_NE(response.find("READONLY"), std::string::npos);
  EXPECT_FALSE(vector_store_->HasVector("item"));
  read_only_.store(false, std::memory_order_release);
}

TEST_F(RequestDispatcherTest, LockModeSaveRefusesWritesWithoutWaitingAndKeepsServingSearches) {
  ASSERT_NE(Dispatch("VECSET item1 1 0\r\n").find("OK"), std::string::npos);
  auto lock_save = ctx_->snapshot_coordinator.BeginLockSave(nullptr);
  ASSERT_TRUE(lock_save.has_value());

  auto write = std::async(std::launch::async, [this] { return Dispatch("VECSET item2 0 1\r\n"); });
  ASSERT_EQ(write.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_NE(write.get().find("READONLY"), std::string::npos);
  EXPECT_FALSE(vector_store_->HasVector("item2"));

  auto search = std::async(std::launch::async, [this] { return Dispatch("SIMV 1 1 0\r\n"); });
  ASSERT_EQ(search.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_NE(search.get().find("item1"), std::string::npos);
}

TEST_F(RequestDispatcherTest, WriteSerializationGateCoversMutationUntilWalAppend) {
  std::mutex gate;
  ctx_->write_serialization_gate = &gate;

  std::unique_lock<std::mutex> wal_order_guard(gate);
  auto pending_write = std::async(std::launch::async, [this] { return Dispatch("VECSET item 1 0\r\n"); });
  EXPECT_EQ(pending_write.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);

  wal_order_guard.unlock();
  EXPECT_NE(pending_write.get().find("OK VECSET"), std::string::npos);
  EXPECT_TRUE(vector_store_->HasVector("item"));
}

TEST_F(RequestDispatcherTest, VecdelKeepsMetadata) {
  ASSERT_NE(Dispatch("VECSET item 1 0\r\n").find("OK VECSET"), std::string::npos);
  ASSERT_NE(Dispatch("METASET item state:active\r\n").find("OK METASET"), std::string::npos);

  const auto response = Dispatch("VECDEL item\r\n");
  EXPECT_NE(response.find("OK VECDEL"), std::string::npos);
  EXPECT_FALSE(vector_store_->HasVector("item"));
  EXPECT_TRUE(metadata_store_->Get("item").has_value());
  EXPECT_EQ(Dispatch("VECDEL item\r\n"), "OK VECDEL\r\n");
  EXPECT_TRUE(metadata_store_->Get("item").has_value());
}

/// Fixture with an open write-ahead log, so a test can read the sequence a command left behind.
class RequestDispatcherWalTest : public RequestDispatcherTest {
 protected:
  void SetUp() override {
    RequestDispatcherTest::SetUp();
    std::string dir_template = (std::filesystem::temp_directory_path() / "nvecd_dispatcher_wal_XXXXXX").string();
    ASSERT_NE(mkdtemp(dir_template.data()), nullptr);
    wal_dir_ = dir_template;
    nvecd::storage::WriteAheadLog::Config wal_config;
    wal_config.dir = wal_dir_;
    ASSERT_TRUE(wal_.Open(wal_config).has_value());
    ctx_->wal = &wal_;
  }

  void TearDown() override {
    ctx_->wal = nullptr;
    wal_.Close();
    std::filesystem::remove_all(wal_dir_);
    RequestDispatcherTest::TearDown();
  }

  nvecd::storage::WriteAheadLog wal_;
  std::string wal_dir_;
};

TEST_F(RequestDispatcherWalTest, VecdelOfUnknownIdSucceedsAndAppendsNoWalRecord) {
  ASSERT_EQ(Dispatch("VECSET other 1 0\r\n"), "OK VECSET\r\n");
  const uint64_t sequence_before = wal_.CurrentSequence();
  const auto generation_before = vector_store_->GetGeneration();

  EXPECT_EQ(Dispatch("VECDEL ghost\r\n"), "OK VECDEL\r\n");

  EXPECT_EQ(wal_.CurrentSequence(), sequence_before);
  EXPECT_EQ(vector_store_->GetGeneration(), generation_before);
  EXPECT_TRUE(vector_store_->HasVector("other"));
  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));
}

TEST_F(RequestDispatcherWalTest, VecdelOfKnownIdAppendsOneWalRecord) {
  ASSERT_EQ(Dispatch("VECSET item 1 0\r\n"), "OK VECSET\r\n");
  const uint64_t sequence_before = wal_.CurrentSequence();

  EXPECT_EQ(Dispatch("VECDEL item\r\n"), "OK VECDEL\r\n");

  EXPECT_EQ(wal_.CurrentSequence(), sequence_before + 1);
  EXPECT_FALSE(vector_store_->HasVector("item"));

  // The id is gone now, so repeating the delete writes nothing more.
  EXPECT_EQ(Dispatch("VECDEL item\r\n"), "OK VECDEL\r\n");
  EXPECT_EQ(wal_.CurrentSequence(), sequence_before + 1);
}

TEST_F(RequestDispatcherWalTest, UnstampedDelIsLoggedWithTheStateTimestamp) {
  // A state stamped ahead of the server's clock.
  constexpr uint64_t kFuture = 4'000'000'000ULL;
  ASSERT_EQ(Dispatch("EVENT u SET item 40 timestamp=4000000000\r\n"), "OK EVENT\r\n");
  const uint64_t sequence_before = wal_.CurrentSequence();

  EXPECT_EQ(Dispatch("EVENT u DEL item\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(wal_.CurrentSequence(), sequence_before + 1);
  EXPECT_EQ(Dispatch("CTXGET u\r\n"), "OK CTXGET 1\r\nitem 0 4000000000\r\nEND\r\n");

  // The record carries the time the store applied, so replaying it reproduces the live state.
  std::vector<Command> logged;
  const auto replayed = wal_.Replay(sequence_before + 1, [&logged](const nvecd::storage::WalRecord& record) {
    auto decoded = DecodeWalRecord(record);
    ASSERT_TRUE(decoded.has_value());
    logged.push_back(*decoded);
  });
  ASSERT_TRUE(replayed.has_value());
  ASSERT_EQ(logged.size(), 1U);
  EXPECT_EQ(logged[0].event_type, nvecd::events::EventType::DEL);
  EXPECT_EQ(logged[0].timestamp, std::optional<uint64_t>(kFuture));

  nvecd::events::EventStore fresh(events_cfg_);
  ASSERT_TRUE(fresh.ReplayEvent("u", nvecd::events::Event("item", 40, kFuture, nvecd::events::EventType::SET), 0.0)
                  .has_value());
  const auto applied =
      fresh.ReplayEvent("u", nvecd::events::Event("item", 0, *logged[0].timestamp, nvecd::events::EventType::DEL), 0.0);
  ASSERT_TRUE(applied.has_value());
  EXPECT_FALSE(applied->deduped);
  const auto states = fresh.GetStates("u");
  ASSERT_EQ(states.size(), 1U);
  EXPECT_EQ(states[0].score, 0);
  EXPECT_EQ(states[0].timestamp, kFuture);
}

TEST_F(RequestDispatcherTest, AuthFailure) {
  ctx_->requirepass = "correct_password";

  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;

  auto response = Dispatch("AUTH wrong_password\r\n", conn_ctx);
  EXPECT_EQ(response, "ERROR WRONGPASS Invalid password\r\n");
  EXPECT_FALSE(conn_ctx.authenticated);
}

TEST_F(RequestDispatcherTest, EveryAuthenticationRefusalIsLoggedWithItsClass) {
  nvecd::test::DefaultLoggerSwap log;
  spdlog::default_logger()->set_level(spdlog::level::warn);  // the refusal is a warning, not an info line
  RefusalLog refusal_log;
  ctx_->requirepass = "correct_password";
  ctx_->refusal_log = &refusal_log;

  ConnectionContext gated;
  gated.client_ip = "10.0.0.1";
  EXPECT_EQ(Dispatch("EVENT ctx1 ADD item1 95\r\n", gated), "ERROR NOAUTH Authentication required\r\n");
  ConnectionContext wrong;
  wrong.client_ip = "10.0.0.2";
  EXPECT_EQ(Dispatch("AUTH wrong_password\r\n", wrong), "ERROR WRONGPASS Invalid password\r\n");

  const std::string type = R"("type":")" + std::string(nvecd::utils::kLogRequestRejectedAuth.text) + "\"";
  const auto lines = log.LinesWith(type);
  ASSERT_EQ(lines.size(), 2U) << log.Logged();
  EXPECT_NE(lines[0].find(R"("client_ip":"10.0.0.1")"), std::string::npos) << lines[0];
  EXPECT_NE(lines[0].find(std::string(R"("code":")") +
                          nvecd::utils::ErrorClassToken(nvecd::utils::ErrorClass::kNoAuth) + "\""),
            std::string::npos)
      << lines[0];
  EXPECT_NE(lines[1].find(R"("client_ip":"10.0.0.2")"), std::string::npos) << lines[1];
  EXPECT_NE(lines[1].find(std::string(R"("code":")") +
                          nvecd::utils::ErrorClassToken(nvecd::utils::ErrorClass::kWrongPass) + "\""),
            std::string::npos)
      << lines[1];
  EXPECT_EQ(stats_.failed_commands.load(), 2U);
  EXPECT_EQ(stats_.requests_refused_auth.load(), 2U);
}

TEST_F(RequestDispatcherTest, AuthenticationRefusalsAreCountedWithoutARefusalLog) {
  ctx_->requirepass = "correct_password";
  ASSERT_EQ(ctx_->refusal_log, nullptr);

  ConnectionContext conn_ctx;
  EXPECT_EQ(Dispatch("EVENT ctx1 ADD item1 95\r\n", conn_ctx), "ERROR NOAUTH Authentication required\r\n");
  EXPECT_EQ(Dispatch("AUTH wrong_password\r\n", conn_ctx), "ERROR WRONGPASS Invalid password\r\n");
  EXPECT_EQ(stats_.requests_refused_auth.load(), 2U);
  EXPECT_EQ(stats_.failed_commands.load(), 2U) << "each refusal is also one failed command, not two";
  EXPECT_EQ(Dispatch("AUTH correct_password\r\n", conn_ctx), "OK AUTH\r\n");
  EXPECT_EQ(stats_.requests_refused_auth.load(), 2U);
}

// ============================================================================
// Command response tests
// ============================================================================

TEST_F(RequestDispatcherTest, InfoCommandReturnsResponse) {
  auto response = Dispatch("INFO\r\n");
  // INFO should return server info with version and sections
  EXPECT_NE(response.find("version:"), std::string::npos);
  EXPECT_NE(response.find("# Server"), std::string::npos);
}

TEST_F(RequestDispatcherTest, StatsIncrementOnDispatch) {
  uint64_t before = stats_.total_commands.load();

  Dispatch("INFO\r\n");
  Dispatch("INFO\r\n");
  Dispatch("INFO\r\n");

  uint64_t after = stats_.total_commands.load();
  EXPECT_GE(after - before, 3u);
}

// ============================================================================
// Command accounting: owned by the RAII scope, not by handler bodies
// ============================================================================

TEST_F(RequestDispatcherTest, EveryDispatchExitAccountsExactlyOneCommand) {
  // One entry per exit path the dispatcher can take: parse failure, the
  // authorization gate, the snapshot gates, a handler error, and success.
  ctx_->requirepass = "secret123";
  read_only_.store(false, std::memory_order_release);

  struct Case {
    const char* request;
    bool expect_failure;
  };
  const std::array<Case, 5> cases = {Case{"NOT_A_COMMAND\r\n", true}, Case{"VECSET blocked 1 0\r\n", true},
                                     Case{"AUTH wrong\r\n", true}, Case{"AUTH secret123\r\n", false},
                                     Case{"INFO\r\n", false}};

  for (const auto& item : cases) {
    ConnectionContext conn_ctx;
    const uint64_t total_before = stats_.total_commands.load();
    const uint64_t failed_before = stats_.failed_commands.load();

    Dispatch(item.request, conn_ctx);

    EXPECT_EQ(stats_.total_commands.load(), total_before + 1) << item.request;
    EXPECT_EQ(stats_.failed_commands.load(), failed_before + (item.expect_failure ? 1U : 0U)) << item.request;
    EXPECT_LE(stats_.failed_commands.load(), stats_.total_commands.load()) << item.request;
  }
}

TEST_F(RequestDispatcherTest, MalformedRequestIsAccountedUnderTheGroupItsVerbNames) {
  const auto calls = [this](CommandGroup group) { return stats_.calls_by_group[GroupIndex(group)].load(); };
  const auto failed = [this](CommandGroup group) { return stats_.failed_by_group[GroupIndex(group)].load(); };

  EXPECT_EQ(Dispatch("SIM only_id\r\n").rfind("ERROR", 0), 0U);
  EXPECT_EQ(Dispatch("CONFIG BOGUS\r\n").rfind("ERROR", 0), 0U);
  EXPECT_EQ(Dispatch("NOT_A_COMMAND\r\n").rfind("ERROR", 0), 0U);
  EXPECT_EQ(calls(CommandGroup::kSim), 1U);
  EXPECT_EQ(failed(CommandGroup::kSim), 1U);
  EXPECT_EQ(calls(CommandGroup::kConfig), 1U);
  EXPECT_EQ(failed(CommandGroup::kConfig), 1U);
  EXPECT_EQ(calls(CommandGroup::kOther), 1U);
  EXPECT_EQ(failed(CommandGroup::kOther), 1U);
}

TEST_F(RequestDispatcherTest, RateLimitedRequestIsOneFailedCommandOfItsGroupAndOneRateLimitRefusal) {
  EXPECT_EQ(dispatcher_->RefuseRateLimited("VECSET item 1 0\r\n"), "ERROR RATELIMIT Rate limit exceeded\r\n");
  EXPECT_EQ(stats_.requests_refused_rate_limit.load(), 1U);
  EXPECT_EQ(stats_.total_commands.load(), 1U);
  EXPECT_EQ(stats_.failed_commands.load(), 1U);
  EXPECT_EQ(stats_.calls_by_group[GroupIndex(CommandGroup::kVecset)].load(), 1U);
  EXPECT_EQ(stats_.failed_by_group[GroupIndex(CommandGroup::kVecset)].load(), 1U);
  EXPECT_FALSE(vector_store_->HasVector("item"));
}

TEST_F(RequestDispatcherTest, ReadOnlyRejectionIsAccountedAsOneFailedCommand) {
  read_only_.store(true, std::memory_order_release);
  const uint64_t total_before = stats_.total_commands.load();
  const uint64_t failed_before = stats_.failed_commands.load();

  EXPECT_NE(Dispatch("VECSET item 1 0\r\n").find("READONLY"), std::string::npos);

  EXPECT_EQ(stats_.total_commands.load(), total_before + 1);
  EXPECT_EQ(stats_.failed_commands.load(), failed_before + 1);
}

// ============================================================================
// Write choke point: the dispatcher owns no write semantics of its own
// ============================================================================

TEST_F(RequestDispatcherTest, ApplyWriteProducesTheSameEffectsAsDispatchedWrites) {
  // The side-effect set of a write must not depend on the surface it arrived
  // on. Driving ApplyWrite directly, as the HTTP handlers do, must reach the
  // same stores, generations and cache state that a dispatched command does.
  ASSERT_NE(Dispatch("VECSET dispatched 1 0\r\n").find("OK VECSET"), std::string::npos);

  const auto vector_generation_before = ctx_->vector_generation.load();
  const auto metadata_generation_before = ctx_->metadata_generation.load();

  Command direct;
  direct.type = CommandType::kVecset;
  direct.id = "applied";
  direct.vector = {0.0F, 1.0F};
  auto outcome = ApplyWrite(*ctx_, direct);
  ASSERT_TRUE(outcome.has_value()) << outcome.error().message();
  EXPECT_EQ(outcome->type, CommandType::kVecset);
  EXPECT_EQ(outcome->dimension, 2U);

  EXPECT_TRUE(vector_store_->HasVector("applied"));
  EXPECT_EQ(ctx_->vector_generation.load(), vector_generation_before + 1);
  EXPECT_EQ(ctx_->metadata_generation.load(), metadata_generation_before);

  // ApplyWrite performs no command accounting: that belongs to the surface.
  const uint64_t total_before = stats_.total_commands.load();
  Command another;
  another.type = CommandType::kVecdel;
  another.id = "applied";
  ASSERT_TRUE(ApplyWrite(*ctx_, another).has_value());
  EXPECT_EQ(stats_.total_commands.load(), total_before);
}

TEST_F(RequestDispatcherTest, ApplyWriteRejectsNonWriteCommandTypes) {
  Command read_command;
  read_command.type = CommandType::kSim;
  read_command.id = "anything";

  auto outcome = ApplyWrite(*ctx_, read_command);
  ASSERT_FALSE(outcome.has_value());
  EXPECT_EQ(outcome.error().code(), nvecd::utils::ErrorCode::kCommandUnknown);
}

TEST_F(RequestDispatcherTest, DeleteBelowFragmentationThresholdDoesNotCompactTheStore) {
  // The store compacts itself once its documented fragmentation threshold is
  // reached. A single delete out of many must leave a tombstone in place
  // rather than rewriting the whole matrix on every VECDEL.
  for (int i = 0; i < 8; ++i) {
    ASSERT_NE(Dispatch("VECSET item" + std::to_string(i) + " 1 0\r\n").find("OK VECSET"), std::string::npos);
  }
  const size_t rows_before = vector_store_->GetCompactCount();

  ASSERT_NE(Dispatch("VECDEL item0\r\n").find("OK VECDEL"), std::string::npos);

  EXPECT_EQ(vector_store_->GetCompactCount(), rows_before);
  EXPECT_FALSE(vector_store_->HasVector("item0"));
  EXPECT_TRUE(vector_store_->HasVector("item7"));
}

TEST_F(RequestDispatcherTest, SimvCachedResultStillAppliesMinScore) {
  nvecd::cache::CachePolicy policy;
  policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kVectorSearch, policy);

  ASSERT_NE(Dispatch("VECSET item1 1 0\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET item2 0 1\r\n").find("OK"), std::string::npos);

  auto warm_response = Dispatch("SIMV 2 min_score=0 1 0\r\n");
  ASSERT_NE(warm_response.find("OK RESULTS 2"), std::string::npos);
  ASSERT_NE(warm_response.find("item1"), std::string::npos);
  ASSERT_NE(warm_response.find("item2"), std::string::npos);

  auto filtered_cached_response = Dispatch("SIMV 2 min_score=0.5 1 0\r\n");
  EXPECT_NE(filtered_cached_response.find("OK RESULTS 1"), std::string::npos);
  EXPECT_NE(filtered_cached_response.find("item1"), std::string::npos);
  EXPECT_EQ(filtered_cached_response.find("item2"), std::string::npos);
}

TEST_F(RequestDispatcherTest, SimvCacheKeyUsesFullVector) {
  nvecd::cache::CachePolicy policy;
  policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kVectorSearch, policy);

  ASSERT_NE(Dispatch("VECSET positive_tail 0 0 0 0 1\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET negative_tail 0 0 0 0 -1\r\n").find("OK"), std::string::npos);

  auto positive_response = Dispatch("SIMV 1 0 0 0 0 1\r\n");
  ASSERT_NE(positive_response.find("OK RESULTS 1"), std::string::npos);
  ASSERT_NE(positive_response.find("positive_tail"), std::string::npos);

  auto negative_response = Dispatch("SIMV 1 0 0 0 0 -1\r\n");
  EXPECT_NE(negative_response.find("OK RESULTS 1"), std::string::npos);
  EXPECT_NE(negative_response.find("negative_tail"), std::string::npos);
  EXPECT_EQ(negative_response.find("positive_tail"), std::string::npos);
}

TEST_F(RequestDispatcherTest, SimFilterUsesMetadataStore) {
  ASSERT_NE(Dispatch("VECSET query 1 0\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET active 0.9 0.1\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET draft 0.8 0.2\r\n").find("OK"), std::string::npos);

  metadata_store_->Set("active", {{"status", std::string("active")}});
  metadata_store_->Set("draft", {{"status", std::string("draft")}});

  auto response = Dispatch("SIM query 10 mode=vectors filter=status:draft\r\n");
  EXPECT_NE(response.find("OK RESULTS 1"), std::string::npos);
  EXPECT_NE(response.find("draft"), std::string::npos);
  EXPECT_EQ(response.find("active"), std::string::npos);
}

TEST_F(RequestDispatcherTest, MetasetStoresMetadataForFiltering) {
  ASSERT_NE(Dispatch("VECSET query 1 0\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET item1 0.9 0.1\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET item2 0.8 0.2\r\n").find("OK"), std::string::npos);

  EXPECT_NE(Dispatch("METASET item1 status:active,rank:10\r\n").find("OK METASET"), std::string::npos);
  EXPECT_NE(Dispatch("METASET item2 status:draft,rank:5\r\n").find("OK METASET"), std::string::npos);

  auto response = Dispatch("SIM query 10 mode=vectors filter=status:active\r\n");
  EXPECT_NE(response.find("OK RESULTS 1"), std::string::npos);
  EXPECT_NE(response.find("item1"), std::string::npos);
  EXPECT_EQ(response.find("item2"), std::string::npos);
}

TEST_F(RequestDispatcherTest, MetasetSucceedsWithoutAVector) {
  EXPECT_NE(Dispatch("METASET missing status:active\r\n").find("OK METASET"), std::string::npos);
  EXPECT_FALSE(vector_store_->HasVector("missing"));
  EXPECT_TRUE(metadata_store_->Get("missing").has_value());
}

TEST_F(RequestDispatcherTest, EventsFilterMatchesVectorlessItemMetadata) {
  ASSERT_NE(Dispatch("EVENT ctx1 ADD query 50\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT ctx1 ADD keep 50\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT ctx1 ADD drop 50\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("METASET keep status:active\r\n").find("OK METASET"), std::string::npos);
  ASSERT_NE(Dispatch("METASET drop status:draft\r\n").find("OK METASET"), std::string::npos);
  ASSERT_FALSE(vector_store_->HasVector("keep"));
  ASSERT_FALSE(vector_store_->HasVector("drop"));

  auto response = Dispatch("SIM query 10 mode=events filter=status:active\r\n");
  EXPECT_NE(response.find("OK RESULTS 1"), std::string::npos);
  EXPECT_NE(response.find("keep"), std::string::npos);
  EXPECT_EQ(response.find("drop"), std::string::npos);
}

TEST_F(RequestDispatcherTest, MutationsAdvanceVectorAndMetadataGenerations) {
  const auto vector_before = ctx_->vector_generation.load();
  const auto metadata_before = ctx_->metadata_generation.load();
  ASSERT_NE(Dispatch("VECSET item 1 0\r\n").find("OK"), std::string::npos);
  EXPECT_EQ(ctx_->vector_generation.load(), vector_before + 1);
  EXPECT_EQ(ctx_->metadata_generation.load(), metadata_before);

  ASSERT_NE(Dispatch("METASET item status:draft\r\n").find("OK"), std::string::npos);
  EXPECT_EQ(ctx_->metadata_generation.load(), metadata_before + 1);

  ASSERT_NE(Dispatch("VECDEL item\r\n").find("OK"), std::string::npos);
  EXPECT_EQ(ctx_->vector_generation.load(), vector_before + 2);
  EXPECT_EQ(ctx_->metadata_generation.load(), metadata_before + 1);
}

TEST_F(RequestDispatcherTest, MetadataCommitPreventsInflightFilteredResultReadmission) {
  ASSERT_TRUE(vector_store_->SetVector("active", {1.0F, 0.0F}).has_value());
  metadata_store_->Set("active", {{"status", std::string("active")}});
  const auto queries_before = cache_->GetStatistics().total_queries;

  std::unique_lock mutation_guard(write_serialization_gate_);
  auto query = std::async(std::launch::async, [this] { return Dispatch("SIMV 10 filter=status:active 1 0\r\n"); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (cache_->GetStatistics().total_queries == queries_before && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT_GT(cache_->GetStatistics().total_queries, queries_before);

  metadata_store_->Set("active", {{"status", std::string("draft")}});
  ctx_->metadata_generation.fetch_add(1, std::memory_order_acq_rel);
  cache_->Clear();
  mutation_guard.unlock();

  EXPECT_NE(query.get().find("OK"), std::string::npos);
  EXPECT_EQ(cache_->GetStatistics().current_entries, 0U);
}

TEST_F(RequestDispatcherTest, SimvFilterUsesMetadataStore) {
  ASSERT_NE(Dispatch("VECSET active 1 0\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET draft 0.9 0.1\r\n").find("OK"), std::string::npos);

  metadata_store_->Set("active", {{"status", std::string("active")}});
  metadata_store_->Set("draft", {{"status", std::string("draft")}});

  auto response = Dispatch("SIMV 10 filter=status:draft 1 0\r\n");
  EXPECT_NE(response.find("OK RESULTS 1"), std::string::npos);
  EXPECT_NE(response.find("draft"), std::string::npos);
  EXPECT_EQ(response.find("active"), std::string::npos);
}

// ============================================================================
// VECSET cache invalidation (new vector must appear in subsequent searches)
// ============================================================================

TEST_F(RequestDispatcherTest, VecsetInvalidatesCachedSimvResultsForNewVector) {
  nvecd::cache::CachePolicy policy;
  policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kVectorSearch, policy);

  ASSERT_NE(Dispatch("VECSET item1 1 0\r\n").find("OK"), std::string::npos);

  // Warm the cache for this query vector.
  auto warm = Dispatch("SIMV 10 min_score=0 1 0\r\n");
  ASSERT_NE(warm.find("OK RESULTS 1"), std::string::npos);
  ASSERT_NE(warm.find("item1"), std::string::npos);

  // Add a brand-new vector that should also match the query. The reverse index
  // cannot evict by item2 (no entry references it yet); the generation bump in
  // the cache key must invalidate the stale result.
  ASSERT_NE(Dispatch("VECSET item2 1 0\r\n").find("OK"), std::string::npos);

  auto again = Dispatch("SIMV 10 min_score=0 1 0\r\n");
  EXPECT_NE(again.find("OK RESULTS 2"), std::string::npos);
  EXPECT_NE(again.find("item1"), std::string::npos);
  EXPECT_NE(again.find("item2"), std::string::npos);
}

TEST_F(RequestDispatcherTest, VecsetInvalidatesCachedSimResultsForNewVector) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);

  ASSERT_NE(Dispatch("VECSET query 1 0\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET item1 1 0\r\n").find("OK"), std::string::npos);

  auto warm = Dispatch("SIM query 10 mode=vectors min_score=0\r\n");
  ASSERT_NE(warm.find("OK RESULTS 1"), std::string::npos);

  ASSERT_NE(Dispatch("VECSET item2 1 0\r\n").find("OK"), std::string::npos);

  auto again = Dispatch("SIM query 10 mode=vectors min_score=0\r\n");
  EXPECT_NE(again.find("OK RESULTS 2"), std::string::npos);
  EXPECT_NE(again.find("item2"), std::string::npos);
}

TEST_F(RequestDispatcherTest, VectorsSimCacheSurvivesUnrelatedEventMutation) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);

  ASSERT_NE(Dispatch("VECSET query 1 0\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET neighbor 0.9 0.1\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("SIM query 5 mode=vectors\r\n").find("OK RESULTS 1"), std::string::npos);

  ASSERT_NE(Dispatch("EVENT unrelated ADD event_a 10\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT unrelated ADD event_b 10\r\n").find("OK"), std::string::npos);

  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_NE(Dispatch("SIM query 5 mode=vectors\r\n").find("OK RESULTS 1"), std::string::npos);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before + 1);
}

/// Fixture whose store retracts what its buffer and context caps drop.
class RequestDispatcherRetractTest : public RequestDispatcherTest {
 protected:
  void SetUp() override {
    events_cfg_.context_buffer_size = 10;
    events_cfg_.max_contexts = 2;
    events_cfg_.retract_on_evict = true;
    RequestDispatcherTest::SetUp();
  }
};

TEST_F(RequestDispatcherRetractTest, EvictingAStateInvalidatesCachedAnswersForTheEvictedItem) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);

  for (const char* item : {"oldest", "i1", "i2", "i3", "i4", "i5", "i6", "i7", "i8", "i9"}) {
    ASSERT_NE(Dispatch(std::string("EVENT c ADD ") + item + " 100\r\n").find("OK"), std::string::npos) << item;
  }
  ASSERT_NE(Dispatch("SIM oldest 20 mode=events\r\n").find("OK RESULTS 9"), std::string::npos);
  const auto hits_warm = cache_->GetStatistics().cache_hits;
  ASSERT_NE(Dispatch("SIM oldest 20 mode=events\r\n").find("OK RESULTS 9"), std::string::npos);
  ASSERT_EQ(cache_->GetStatistics().cache_hits, hits_warm + 1);

  // A tenth item in the full context drops "oldest" and retracts everything it contributed.
  ASSERT_NE(Dispatch("EVENT c ADD newcomer 100\r\n").find("OK"), std::string::npos);
  ASSERT_EQ(event_store_->GetStatistics().states_evicted, 1U);

  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_EQ(Dispatch("SIM oldest 20 mode=events\r\n"), "OK RESULTS 0\r\nEND\r\n");
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before);
}

TEST_F(RequestDispatcherRetractTest, EvictingAContextInvalidatesCachedAnswersForItsItems) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);

  ASSERT_NE(Dispatch("EVENT old ADD a 100\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT old ADD b 100\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT mid ADD x 100\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("SIM a 10 mode=events\r\n").find("OK RESULTS 1"), std::string::npos);
  const auto hits_warm = cache_->GetStatistics().cache_hits;
  ASSERT_NE(Dispatch("SIM a 10 mode=events\r\n").find("OK RESULTS 1"), std::string::npos);
  ASSERT_EQ(cache_->GetStatistics().cache_hits, hits_warm + 1);

  // A third context evicts the least recently written one, "old", and retracts its pair.
  ASSERT_NE(Dispatch("EVENT new ADD y 100\r\n").find("OK"), std::string::npos);
  ASSERT_EQ(event_store_->GetStatistics().contexts_evicted, 1U);

  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_EQ(Dispatch("SIM a 10 mode=events\r\n"), "OK RESULTS 0\r\nEND\r\n");
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before);
}

TEST_F(RequestDispatcherTest, EventsSimCacheSurvivesUnrelatedVectorMutation) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);
  co_index_->SetScore("query", "neighbor", 1.0F);

  ASSERT_NE(Dispatch("SIM query 5 mode=events\r\n").find("OK RESULTS 1"), std::string::npos);
  ASSERT_NE(Dispatch("VECSET unrelated 0 1\r\n").find("OK"), std::string::npos);

  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_NE(Dispatch("SIM query 5 mode=events\r\n").find("OK RESULTS 1"), std::string::npos);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before + 1);
}

TEST_F(RequestDispatcherTest, FilteredSimCacheInvalidatesAfterMetadataGenerationChanges) {
  nvecd::cache::CachePolicy filtered_policy;
  filtered_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kFilteredSearch, filtered_policy);

  ASSERT_NE(Dispatch("VECSET item 1 0\r\n").find("OK"), std::string::npos);
  metadata_store_->Set("item", {{"status", std::string("active")}});
  ASSERT_NE(Dispatch("SIMV 5 filter=status:active 1 0\r\n").find("OK RESULTS 1"), std::string::npos);

  metadata_store_->Set("item", {{"status", std::string("draft")}});
  ctx_->metadata_generation.fetch_add(1, std::memory_order_acq_rel);
  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_EQ(Dispatch("SIMV 5 filter=status:active 1 0\r\n"), "OK RESULTS 0\r\nEND\r\n");
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before);
}

TEST_F(RequestDispatcherTest, DatasetReplacementGenerationInvalidatesWarmCacheKey) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);
  co_index_->SetScore("query", "neighbor", 1.0F);
  ASSERT_NE(Dispatch("SIM query 5 mode=events\r\n").find("OK RESULTS 1"), std::string::npos);

  ctx_->dataset_generation.fetch_add(1, std::memory_order_acq_rel);
  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_NE(Dispatch("SIM query 5 mode=events\r\n").find("OK RESULTS 1"), std::string::npos);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before);
}

// ============================================================================
// Score formatting (fixed 4-decimal precision on the TCP surface)
// ============================================================================

TEST_F(RequestDispatcherTest, SimvScoresUseFixedFourDecimalPrecision) {
  ASSERT_NE(Dispatch("VECSET item1 1 0\r\n").find("OK"), std::string::npos);

  auto response = Dispatch("SIMV 1 min_score=0 1 0\r\n");
  ASSERT_NE(response.find("OK RESULTS 1"), std::string::npos);
  // A self-identical cosine score of 1.0 must render as "1.0000".
  EXPECT_NE(response.find("item1 1.0000"), std::string::npos);
}

// ============================================================================
// Events-mode filter over-fetch and vectorless eligibility (H-11)
// ============================================================================

TEST_F(RequestDispatcherTest, EventsFilterKeepsVectorlessMatchesAndReachesTopK) {
  // Build co-occurrence between "query" and neighbors via EVENT in one context.
  ASSERT_NE(Dispatch("EVENT ctx1 ADD query 50\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT ctx1 ADD keep1 50\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT ctx1 ADD drop1 50\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT ctx1 ADD keep2 50\r\n").find("OK"), std::string::npos);
  ASSERT_NE(Dispatch("EVENT ctx1 ADD drop2 50\r\n").find("OK"), std::string::npos);

  // Tag neighbors with metadata. None of them has a stored vector, exercising
  // the cold-start (vectorless) path: matching keys off the item ID only.
  metadata_store_->Set("keep1", {{"status", std::string("active")}});
  metadata_store_->Set("drop1", {{"status", std::string("draft")}});
  metadata_store_->Set("keep2", {{"status", std::string("active")}});
  metadata_store_->Set("drop2", {{"status", std::string("draft")}});

  // Ask for top_k=2 active items. Without over-fetch, filtering after a top-2
  // truncation could drop below 2; the over-fetch must still deliver both.
  auto response = Dispatch("SIM query 2 mode=events filter=status:active\r\n");
  EXPECT_NE(response.find("OK RESULTS 2"), std::string::npos);
  EXPECT_NE(response.find("keep1"), std::string::npos);
  EXPECT_NE(response.find("keep2"), std::string::npos);
  EXPECT_EQ(response.find("drop1"), std::string::npos);
  EXPECT_EQ(response.find("drop2"), std::string::npos);
}

TEST_F(RequestDispatcherTest, EventsFilterExpandsBeyondFixedOversamplingPrefix) {
  for (int i = 0; i < 10; ++i) {
    const std::string id = "drop" + std::to_string(i);
    co_index_->SetScore("query", id, 1000.0F - static_cast<float>(i));
    metadata_store_->Set(id, {{"status", std::string("draft")}});
  }
  co_index_->SetScore("query", "keep1", 10.0F);
  co_index_->SetScore("query", "keep2", 9.0F);
  metadata_store_->Set("keep1", {{"status", std::string("active")}});
  metadata_store_->Set("keep2", {{"status", std::string("active")}});

  auto response = Dispatch("SIM query 2 mode=events filter=status:active\r\n");
  EXPECT_NE(response.find("OK RESULTS 2"), std::string::npos);
  EXPECT_NE(response.find("keep1"), std::string::npos);
  EXPECT_NE(response.find("keep2"), std::string::npos);
}

// ============================================================================
// Parse-time top_k validation wiring (#42)
// ============================================================================

TEST_F(RequestDispatcherTest, TopKAboveConfiguredMaxRejectedAtParseTime) {
  config_->similarity.max_top_k = 5;

  auto response = Dispatch("SIM item1 9999 mode=vectors\r\n");
  EXPECT_NE(response.find("ERROR"), std::string::npos);
  EXPECT_NE(response.find("exceeds maximum allowed"), std::string::npos);
}

// ============================================================================
// DEBUG mode output (M-4)
// ============================================================================

TEST_F(RequestDispatcherTest, DebugModeAppendsDebugBlockToSim) {
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = true;

  ASSERT_NE(Dispatch("VECSET item1 1 0\r\n", conn_ctx).find("OK"), std::string::npos);

  auto before = Dispatch("SIM item1 5 mode=vectors\r\n", conn_ctx);
  EXPECT_EQ(before.find("# DEBUG"), std::string::npos);

  ASSERT_EQ(Dispatch("DEBUG ON\r\n", conn_ctx), "OK DEBUG_ON\r\n");
  EXPECT_TRUE(conn_ctx.debug_mode);

  auto after = Dispatch("SIM item1 5 mode=vectors\r\n", conn_ctx);
  EXPECT_NE(after.find("# DEBUG"), std::string::npos);
  EXPECT_NE(after.find("query_time_us:"), std::string::npos);
  EXPECT_NE(after.find("mode: vectors"), std::string::npos);
}

// ============================================================================
// Ranking options: exploration rows and the popularity generation
// ============================================================================

namespace {

/// A context whose one seed sits at (1, 0): near1 and near2 are its two nearest neighbours,
/// cold is farther away (cosine 1/sqrt(2)), and none of the three has any popularity.
void SeedExploreScenario(const std::function<std::string(const std::string&)>& dispatch) {
  ASSERT_EQ(dispatch("EVENT user ADD seed 10\r\n"), "OK EVENT\r\n");
  for (const char* request :
       {"VECSET seed 1 0\r\n", "VECSET near1 1 0.1\r\n", "VECSET near2 1 0.2\r\n", "VECSET cold 1 1\r\n"}) {
    ASSERT_EQ(dispatch(request).rfind("OK", 0), 0U) << request;
  }
}

}  // namespace

TEST_F(RequestDispatcherTest, MinScoreLeavesExploredRowsAlone) {
  SeedExploreScenario([this](const std::string& request) { return Dispatch(request); });

  // top_k 2 with ratio 0.5 reserves one slot: near1 stays, near2 is cut, cold is explored.
  const auto kept = Dispatch("REC user 2 mode=vectors min_score=0.9 explore=0.5:0\r\n");
  EXPECT_EQ(kept.rfind("OK RESULTS 1\r\nnear1 ", 0), 0U) << kept;
  EXPECT_EQ(kept.find("near2"), std::string::npos) << kept;
  EXPECT_NE(kept.find("\r\n# EXPLORE 1\r\ncold 0.7071\r\n"), std::string::npos) << kept;

  // A threshold above every score empties the main rows and still leaves the explored row.
  const auto emptied = Dispatch("REC user 2 mode=vectors min_score=0.999 explore=0.5:0\r\n");
  EXPECT_EQ(emptied, "OK RESULTS 0\r\n# EXPLORE 1\r\ncold 0.7071\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, ExploreBlockFollowsExplain) {
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = true;
  SeedExploreScenario([this, &conn_ctx](const std::string& request) { return Dispatch(request, conn_ctx); });
  ASSERT_EQ(Dispatch("DEBUG ON\r\n", conn_ctx), "OK DEBUG_ON\r\n");

  const auto response = Dispatch("REC user 2 mode=vectors explain=on explore=0.5:0\r\n", conn_ctx);
  ASSERT_EQ(response.rfind("OK RESULTS 1\r\nnear1 ", 0), 0U) << response;
  const size_t explain = response.find("\r\n# EXPLAIN 1\r\nnear1 ");
  const size_t explore = response.find("\r\n# EXPLORE 1\r\ncold 0.7071\r\n");
  const size_t debug = response.find("\r\n# DEBUG 4\r\n");
  ASSERT_NE(explain, std::string::npos) << response;
  ASSERT_NE(explore, std::string::npos) << response;
  ASSERT_NE(debug, std::string::npos) << response;
  EXPECT_LT(explain, explore);
  EXPECT_LT(explore, debug);
  EXPECT_EQ(response.substr(response.size() - 5), "END\r\n") << response;
  EXPECT_LT(debug, response.size() - 5);
  // DEBUG counts the main rows only.
  EXPECT_NE(response.find("candidates: 1\r\nresults: 1\r\n"), std::string::npos) << response;

  // The block is present whenever the request carried explore=, with no row to report too.
  EXPECT_EQ(Dispatch("REC nobody 5 explore=0.5:0\r\n"), "OK RESULTS 0\r\n# EXPLORE 0\r\nEND\r\n");
  EXPECT_EQ(Dispatch("REC nobody 5 explain=on explore=0:0\r\n"),
            "OK RESULTS 0\r\n# EXPLAIN 0\r\n# EXPLORE 0\r\nEND\r\n");
  EXPECT_EQ(Dispatch("REC nobody 5\r\n"), "OK RESULTS 0\r\nEND\r\n");
  const auto without = Dispatch("REC user 2 mode=vectors explain=on\r\n");
  EXPECT_EQ(without.find("# EXPLORE"), std::string::npos) << without;
}

TEST_F(RequestDispatcherTest, NormalizedSimMissesAfterAPopularityOnlyChange) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);
  // outside is in the query's row but below the cached top 2, so no cached row names it.
  ASSERT_TRUE(co_index_->SetScore("query", "near1", 10.0).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "near2", 9.0).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "outside", 1.0).has_value());

  const auto warm = Dispatch("SIM query 2 mode=events events_norm=popularity\r\n");
  ASSERT_EQ(warm.rfind("OK RESULTS 2\r\n", 0), 0U) << warm;
  ASSERT_EQ(warm.find("outside"), std::string::npos) << warm;
  ASSERT_EQ(cache_->GetStatistics().current_entries, 1U);

  // A new context holding only outside changes its popularity and no edge.
  const auto edges = co_index_->GetGeneration();
  const auto popularity = co_index_->GetPopularityGeneration();
  ASSERT_EQ(Dispatch("EVENT solo ADD outside 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(co_index_->GetGeneration(), edges);
  ASSERT_GT(co_index_->GetPopularityGeneration(), popularity);

  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_EQ(Dispatch("SIM query 2 mode=events events_norm=popularity\r\n").rfind("OK RESULTS 2\r\n", 0), 0U);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before);
}

TEST_F(RequestDispatcherTest, RawSimSurvivesAPopularityOnlyChange) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);
  ASSERT_TRUE(co_index_->SetScore("query", "near1", 10.0).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "near2", 9.0).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "outside", 1.0).has_value());

  for (const char* request : {"SIM query 2 mode=events\r\n", "SIM query 2 mode=events events_norm=none\r\n"}) {
    const auto warm = Dispatch(request);
    ASSERT_EQ(warm.rfind("OK RESULTS 2\r\n", 0), 0U) << request << warm;
    ASSERT_EQ(warm.find("outside"), std::string::npos) << request << warm;
  }

  const auto edges = co_index_->GetGeneration();
  const auto popularity = co_index_->GetPopularityGeneration();
  ASSERT_EQ(Dispatch("EVENT solo ADD outside 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(co_index_->GetGeneration(), edges);
  ASSERT_GT(co_index_->GetPopularityGeneration(), popularity);

  // The default and the explicit none are one query, so both hit the one entry.
  for (const char* request : {"SIM query 2 mode=events\r\n", "SIM query 2 mode=events events_norm=none\r\n"}) {
    const auto hits_before = cache_->GetStatistics().cache_hits;
    EXPECT_EQ(Dispatch(request).rfind("OK RESULTS 2\r\n", 0), 0U) << request;
    EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before + 1) << request;
  }
}

// ============================================================================
// Read-only gate: one decision, store writes only, cause named
// ============================================================================

TEST_F(RequestDispatcherTest, SnapshotReadOnlyRefusesOnlyStoreWrites) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F}).has_value());
  read_only_.store(true, std::memory_order_release);

  for (const char* write : {"EVENT ctx ADD item 10", "VECSET item 1 0", "VECDEL item", "METASET item k:v"}) {
    EXPECT_EQ(Dispatch(std::string(write) + "\r\n"), "ERROR READONLY Snapshot in progress\r\n") << write;
  }
  // Diagnostic, admin and runtime commands reach their handlers.
  for (const char* other : {"INFO", "DUMP STATUS", "CACHE STATS", "GET cache.enabled", "SET logging.level info",
                            "SIM item 1 mode=vectors"}) {
    EXPECT_EQ(Dispatch(std::string(other) + "\r\n").find("READONLY"), std::string::npos) << other;
  }
}

TEST_F(RequestDispatcherTest, DurabilityLatchNamesItsOwnCause) {
  ctx_->durability_failed.store(true, std::memory_order_release);
  const std::string reply = Dispatch("VECSET item 1 0\r\n");
  EXPECT_EQ(reply, "ERROR PERSISTENCE Writes are refused until restart\r\n");
  EXPECT_EQ(Dispatch("DUMP STATUS\r\n").find("READONLY"), std::string::npos);

  // A snapshot clearing its own flag does not reopen writes.
  read_only_.store(true, std::memory_order_release);
  read_only_.store(false, std::memory_order_release);
  EXPECT_EQ(Dispatch("EVENT ctx ADD item 10\r\n"), "ERROR PERSISTENCE Writes are refused until restart\r\n");
}

// ============================================================================
// Shared argument validation reaches the store
// ============================================================================

TEST_F(RequestDispatcherTest, NegativeTimestampIsRejectedBeforeTheStore) {
  EXPECT_NE(Dispatch("EVENT ctx ADD item 10 timestamp=-1\r\n").find("ERROR ARG Invalid timestamp value: -1"),
            std::string::npos);
  EXPECT_TRUE(event_store_->GetStates("ctx").empty());
}

TEST_F(RequestDispatcherTest, MetasetRejectsNonEqualityPairsWithoutTouchingMetadata) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F}).has_value());
  metadata_store_->Set("item", {{"price", int64_t{5}}});
  const uint64_t generation = ctx_->metadata_generation.load();

  for (const char* request : {"METASET item price>10", "METASET item k=in(a|b)", "METASET item ,"}) {
    EXPECT_EQ(Dispatch(std::string(request) + "\r\n").rfind("ERROR", 0), 0U) << request;
  }
  ASSERT_TRUE(metadata_store_->Get("item").has_value());
  EXPECT_EQ(std::get<int64_t>(metadata_store_->Get("item")->at("price")), 5);
  EXPECT_EQ(ctx_->metadata_generation.load(), generation);
}

TEST_F(RequestDispatcherTest, NanMetadataStaysAStringAndNeverMatchesARange) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F}).has_value());
  ASSERT_NE(Dispatch("METASET item price:nan\r\n").find("OK METASET"), std::string::npos);
  EXPECT_EQ(std::get<std::string>(metadata_store_->Get("item")->at("price")), "nan");

  const std::string reply = Dispatch("SIMV 5 filter=price>5 1 0\r\n");
  EXPECT_EQ(reply, "OK RESULTS 0\r\nEND\r\n") << reply;
}

// ============================================================================
// Query cost covers the engine call only
// ============================================================================

TEST_F(RequestDispatcherTest, GateWaitIsNotCountedAsQueryCost) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F}).has_value());
  // Run one SIM miss while the generation gate is held for 150 ms, against a
  // cache admitting only queries that cost at least @p min_cost_ms.
  auto entries_after_gated_miss = [this](double min_cost_ms) {
    nvecd::cache::SimilarityCache cache(1024 * 1024, min_cost_ms, 0);
    ctx_->cache.store(&cache, std::memory_order_release);
    std::unique_lock gate(write_serialization_gate_);
    auto query = std::async(std::launch::async, [this] { return Dispatch("SIM item 5 mode=vectors\r\n"); });
    while (cache.GetStatistics().total_queries == 0 &&
           query.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    gate.unlock();
    EXPECT_NE(query.get().find("OK RESULTS"), std::string::npos);
    ctx_->cache.store(cache_.get(), std::memory_order_release);
    return cache.GetStatistics().current_entries;
  };

  EXPECT_EQ(entries_after_gated_miss(0.0), 1U);
  EXPECT_EQ(entries_after_gated_miss(50.0), 0U);
}

TEST_F(RequestDispatcherTest, SearchTheCacheWouldNotStoreTakesNoWriteGate) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F}).has_value());
  nvecd::cache::SimilarityCache below_threshold(1024 * 1024, 1.0e9, 0);
  nvecd::cache::SimilarityCache policy_off(1024 * 1024, 0.0, 0);
  nvecd::cache::CachePolicy disabled;
  disabled.enabled = false;
  policy_off.SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, disabled);

  for (auto* cache : {&below_threshold, &policy_off}) {
    ctx_->cache.store(cache, std::memory_order_release);
    std::unique_lock gate(write_serialization_gate_);
    auto query = std::async(std::launch::async, [this] { return Dispatch("SIM item 5 mode=vectors\r\n"); });
    const auto status = query.wait_for(std::chrono::seconds(5));
    gate.unlock();
    ASSERT_EQ(status, std::future_status::ready) << "search waited on the write gate";
    EXPECT_NE(query.get().find("OK RESULTS"), std::string::npos);
    EXPECT_EQ(cache->GetStatistics().current_entries, 0U);
  }
  ctx_->cache.store(cache_.get(), std::memory_order_release);
}

// ============================================================================
// WAL replay: decay domain, invalid logged ids, legacy METASET text
// ============================================================================

namespace {
nvecd::storage::WalRecord MaintenanceWalRecord(double alpha, uint64_t decay_time_sec = 0) {
  nvecd::storage::WalRecord record;
  record.op = nvecd::storage::WalOpType::kCoOccurrenceMaintenance;
  record.payload = EncodeMaintenance(alpha, decay_time_sec);
  return record;
}

nvecd::storage::WalRecord CommandRecord(const Command& cmd) {
  nvecd::storage::WalRecord record;
  record.op = WalOpForCommand(cmd);
  record.payload = EncodeCommand(cmd);
  return record;
}
}  // namespace

TEST_F(RequestDispatcherTest, ReplayAppliesEveryConfigValidDecayFactor) {
  // 0 is a config-valid decay factor that clears the index; the live path logs it.
  co_index_->SetScore("item1", "item2", 100.0F);
  auto cleared = dispatcher_->ReplayRecord(MaintenanceWalRecord(0.0));
  ASSERT_TRUE(cleared.has_value()) << cleared.error().message();
  EXPECT_FLOAT_EQ(co_index_->GetScore("item1", "item2"), 0.0F);

  co_index_->SetScore("item1", "item2", 100.0F);
  ASSERT_TRUE(dispatcher_->ReplayRecord(MaintenanceWalRecord(1.0)).has_value());
  EXPECT_FLOAT_EQ(co_index_->GetScore("item1", "item2"), 100.0F);

  for (const double invalid : {-0.1, 1.5, std::numeric_limits<double>::quiet_NaN()}) {
    auto rejected = dispatcher_->ReplayRecord(MaintenanceWalRecord(invalid));
    ASSERT_FALSE(rejected.has_value()) << invalid;
    EXPECT_EQ(rejected.error().code(), nvecd::utils::ErrorCode::kWalCorrupted);
  }
}

TEST_F(RequestDispatcherTest, ReplayedDecayAdvancesThePositionAndRecordsItsOwnTime) {
  co_index_->SetScore("item1", "item2", 100.0F);
  auto record = MaintenanceWalRecord(0.5, 1'700'000'000ULL);
  record.timestamp_us = 1'800'000'000'000'000ULL;  // the payload's time wins over the record's

  ASSERT_TRUE(dispatcher_->ReplayRecord(record).has_value());
  ASSERT_TRUE(dispatcher_->ReplayRecord(record).has_value());

  EXPECT_DOUBLE_EQ(co_index_->GetDecayLog(), 2.0 * -std::log(0.5));
  EXPECT_EQ(co_index_->GetLastDecayTime(), 1'700'000'000ULL);
  EXPECT_FLOAT_EQ(co_index_->GetScore("item1", "item2"), 25.0F);
}

TEST_F(RequestDispatcherTest, ReplayedEventIsStampedWithTheDecayPositionItFollows) {
  Command event;
  event.type = CommandType::kEvent;
  event.ctx = "u1";
  event.id = "a";
  event.score = 10;
  event.timestamp = 1000;

  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(event)).has_value());
  ASSERT_TRUE(dispatcher_->ReplayRecord(MaintenanceWalRecord(0.5, 2000)).has_value());
  event.id = "b";
  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(event)).has_value());

  const auto states = event_store_->GetStates("u1");
  ASSERT_EQ(states.size(), 2U);
  EXPECT_DOUBLE_EQ(states[0].decay_log, 0.0);
  EXPECT_DOUBLE_EQ(states[1].decay_log, -std::log(0.5));
  // The pair is weighted by the newer of the two positions, which nothing has decayed yet.
  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 100.0F);
}

TEST_F(RequestDispatcherTest, ReplaySkipsAndCountsALoggedVecsetWithAnInvalidId) {
  Command bad;
  bad.type = CommandType::kVecset;
  bad.id = "a\r\nb";
  bad.vector = {1.0F, 0.0F};
  Command good = bad;
  good.id = "good";

  auto skipped = dispatcher_->ReplayRecord(CommandRecord(bad));
  ASSERT_TRUE(skipped.has_value()) << skipped.error().message();
  EXPECT_EQ(stats_.wal_replay_records_skipped.load(), 1U);
  EXPECT_EQ(vector_store_->GetVectorCount(), 0U);

  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(good)).has_value());
  EXPECT_TRUE(vector_store_->HasVector("good"));
}

TEST_F(RequestDispatcherTest, ReplaySkipLineCarriesTheRunningTotalAndOnlyTheIdsTheRecordHas) {
  nvecd::test::DefaultLoggerSwap log;
  Command bad_vecset;
  bad_vecset.type = CommandType::kVecset;
  bad_vecset.id = "a\r\nb";
  bad_vecset.vector = {1.0F, 0.0F};
  Command anonymous_metaset;
  anonymous_metaset.type = CommandType::kMetaset;
  anonymous_metaset.filter_expr = "price>99";

  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(bad_vecset)).has_value());
  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(anonymous_metaset)).has_value());
  ASSERT_EQ(stats_.wal_replay_records_skipped.load(), 2U);

  const auto lines =
      log.LinesWith(std::string(R"("event":")") + std::string(nvecd::utils::kLogWalReplayRecordSkipped.text) + "\"");
  ASSERT_EQ(lines.size(), 2U) << log.Logged();
  EXPECT_NE(lines[0].find(R"("item_id":"a\r\nb","wal_replay_records_skipped":1,)"), std::string::npos) << lines[0];
  EXPECT_EQ(lines[0].find(R"("context_id")"), std::string::npos) << lines[0];
  EXPECT_NE(lines[1].find(R"("command":"METASET","wal_replay_records_skipped":2,)"), std::string::npos) << lines[1];
  EXPECT_EQ(lines[1].find(R"("item_id")"), std::string::npos) << lines[1];
}

TEST_F(RequestDispatcherTest, ReplayTypesLegacyMetasetTextWithTheMetasetGrammar) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F}).has_value());
  Command legacy;
  legacy.type = CommandType::kMetaset;
  legacy.id = "item";
  legacy.filter_expr = "category:books,price:12";
  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(legacy)).has_value());
  ASSERT_TRUE(metadata_store_->Get("item").has_value());
  EXPECT_EQ(std::get<int64_t>(metadata_store_->Get("item")->at("price")), 12);

  // A comparison was once reduced to its value; it is skipped, not stored.
  legacy.filter_expr = "price>99";
  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(legacy)).has_value());
  EXPECT_EQ(stats_.wal_replay_records_skipped.load(), 1U);
  EXPECT_EQ(std::get<int64_t>(metadata_store_->Get("item")->at("price")), 12);
}

TEST_F(RequestDispatcherTest, ReplayedLegacyMetasetKeepsTheOldRules) {
  ASSERT_TRUE(vector_store_->SetVector("item", {1.0F, 0.0F}).has_value());
  Command legacy;
  legacy.type = CommandType::kMetaset;
  legacy.id = "item";
  // A quote is an ordinary byte, empty conditions are skipped and a repeated key keeps its last value.
  legacy.filter_expr = R"x(k:"v",,j:1,j:2)x";
  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(legacy)).has_value());

  const auto stored = metadata_store_->Get("item");
  ASSERT_TRUE(stored.has_value());
  EXPECT_EQ(stored->size(), 2U);
  EXPECT_EQ(std::get<std::string>(stored->at("k")), R"x("v")x");
  EXPECT_EQ(std::get<int64_t>(stored->at("j")), 2);
  EXPECT_EQ(stats_.wal_replay_records_skipped.load(), 0U);
}

TEST_F(RequestDispatcherTest, ReplayAppliesEveryLoggedEventWhateverTheDedupCacheHolds) {
  // Live run with a one-entry dedup cache: "b" evicts "a", so the repeated ADD
  // of "a" inside the window is accepted and logged.
  nvecd::config::EventsConfig live_cfg;
  live_cfg.dedup_cache_size = 1;
  nvecd::events::EventStore live_store(live_cfg);
  nvecd::events::CoOccurrenceIndex live_index;
  ServerStats live_stats;
  std::atomic<bool> live_loading{false};
  std::atomic<bool> live_read_only{false};
  HandlerContext live_ctx{&live_store, &live_index,   nullptr,      nullptr,        nullptr, {}, nullptr,
                          live_stats,  config_.get(), live_loading, live_read_only, "",      "", ""};

  std::vector<Command> logged;
  for (const auto& [item, ts] : std::vector<std::pair<std::string, uint64_t>>{{"a", 1000}, {"b", 1001}, {"a", 1002}}) {
    Command cmd;
    cmd.type = CommandType::kEvent;
    cmd.ctx = "u1";
    cmd.id = item;
    cmd.score = 1;
    cmd.timestamp = ts;
    ASSERT_TRUE(ApplyWrite(live_ctx, cmd).has_value());
    logged.push_back(cmd);
  }
  // ADD accumulates into one state per item: "a" holds 1 + 1.
  const auto live_states = live_store.GetStates("u1");
  ASSERT_EQ(live_states.size(), 2U);
  ASSERT_EQ(live_states[1].item_id, "a");
  ASSERT_EQ(live_states[1].score, 2);

  // Replay into a store whose default dedup cache still holds "a".
  for (const auto& cmd : logged) {
    auto replayed = dispatcher_->ReplayRecord(CommandRecord(cmd));
    ASSERT_TRUE(replayed.has_value()) << replayed.error().message();
  }
  const auto replayed_states = event_store_->GetStates("u1");
  ASSERT_EQ(replayed_states.size(), 2U);
  EXPECT_EQ(replayed_states[0].item_id, "b");
  EXPECT_EQ(replayed_states[0].score, 1);
  EXPECT_EQ(replayed_states[1].item_id, "a");
  EXPECT_EQ(replayed_states[1].score, 2);
  EXPECT_EQ(replayed_states[1].timestamp, 1002U);
  EXPECT_FLOAT_EQ(live_index.GetScore("a", "b"), 2.0F);
  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 2.0F);
  EXPECT_EQ(stats_.wal_replay_records_skipped.load(), 0U);
}

TEST_F(RequestDispatcherTest, SchemaInvalidConfigVerifyIsOneErrorLineAndInfoStaysAligned) {
  const auto dir = std::filesystem::temp_directory_path() / ("nvecd_dispatch_verify_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  {
    std::ofstream out(dir / "bad.yaml");
    out << "vectors:\n  index_presize_dimension: 999999\n";
  }
  ctx_->config_dir = dir.string();

  const std::string verify = NormalizeResponse(Dispatch("CONFIG VERIFY bad.yaml\r\n"));
  const std::string info = NormalizeResponse(Dispatch("INFO\r\n"));
  std::filesystem::remove_all(dir);

  EXPECT_EQ(verify.rfind("ERROR CORRUPT Configuration validation failed: ", 0), 0U) << verify;
  EXPECT_EQ(verify.find("\r\n"), verify.size() - 2) << verify;
  EXPECT_EQ(verify.find("Configuration validation failed", 15), std::string::npos) << verify;
  EXPECT_EQ(info.rfind("OK INFO\r\n", 0), 0U) << info;
}

TEST_F(RequestDispatcherTest, ConfigShowReportsTheRunningValueAfterSet) {
  ASSERT_EQ(Dispatch("SET logging.level warn\r\n"), "OK SET\r\n");
  const std::string shown = Dispatch("CONFIG SHOW logging.level\r\n");
  const std::string got = Dispatch("GET logging.level\r\n");
  Dispatch("SET logging.level info\r\n");
  EXPECT_NE(shown.find("warn"), std::string::npos) << shown;
  EXPECT_EQ(got, "OK VARIABLES 1\r\nlogging.level: warn (mutable)\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, GetNamesTheCanonicalSpellingAndMutability) {
  const std::string reply = Dispatch("GET performance.thread_pool_size\r\n");
  EXPECT_EQ(reply.rfind("OK VARIABLES 1\r\nperformance.thread_pool_size: ", 0), 0U) << reply;
  const std::string suffix = " (immutable)\r\nEND\r\n";
  ASSERT_GE(reply.size(), suffix.size());
  EXPECT_EQ(reply.substr(reply.size() - suffix.size()), suffix) << reply;
}

TEST_F(RequestDispatcherTest, GetPerfPrefixIsAnUnknownVariable) {
  EXPECT_EQ(Dispatch("GET perf.thread_pool_size\r\n"), "ERROR NOTFOUND Unknown variable: perf.thread_pool_size\r\n");
}

TEST_F(RequestDispatcherTest, ShowVariablesListsSortedRowsThenEnd) {
  const std::string all = Dispatch("SHOW VARIABLES\r\n");
  const size_t count = variable_manager_->GetAllVariables().size();
  EXPECT_EQ(all.rfind("OK VARIABLES " + std::to_string(count) + "\r\n", 0), 0U) << all;
  EXPECT_EQ(all.substr(all.size() - 5), "END\r\n");

  EXPECT_EQ(Dispatch("SHOW VARIABLES LIKE cache\r\n"), "OK VARIABLES 0\r\nEND\r\n");
  EXPECT_EQ(Dispatch("SHOW VARIABLES LIKE logging.l%\r\n"),
            "OK VARIABLES 1\r\nlogging.level: info (mutable)\r\nEND\r\n");
  EXPECT_EQ(Dispatch("SHOW VARIABLES LIKE logging.%\r\n").rfind("OK VARIABLES 3\r\nlogging.file: ", 0), 0U);
}

TEST_F(RequestDispatcherTest, UnknownVariableIsNotFoundOnGetAndSet) {
  EXPECT_EQ(Dispatch("GET no.such.variable\r\n"), "ERROR NOTFOUND Unknown variable: no.such.variable\r\n");
  EXPECT_EQ(Dispatch("SET no.such.variable 1\r\n"), "ERROR NOTFOUND Unknown variable: no.such.variable\r\n");

  const auto get = variable_manager_->GetVariable("no.such.variable");
  const auto set = variable_manager_->SetVariable("no.such.variable", "1");
  ASSERT_FALSE(get.has_value());
  ASSERT_FALSE(set.has_value());
  EXPECT_EQ(nvecd::utils::ClassifyErrorCode(get.error().code()), nvecd::utils::ErrorClass::kNotFound);
  EXPECT_EQ(nvecd::utils::ClassifyErrorCode(set.error().code()), nvecd::utils::ErrorClass::kNotFound);
}

// ============================================================================
// ITEMDEL
// ============================================================================

TEST_F(RequestDispatcherTest, ItemdelRemovesItemFromEveryStore) {
  ASSERT_EQ(Dispatch("EVENT u1 ADD gone 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u1 ADD keep 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u2 ADD gone 5\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("VECSET gone 1 0\r\n"), "OK VECSET\r\n");
  ASSERT_EQ(Dispatch("VECSET keep 0 1\r\n"), "OK VECSET\r\n");
  ASSERT_EQ(Dispatch("METASET gone state:active\r\n"), "OK METASET\r\n");
  ASSERT_GT(co_index_->GetScore("gone", "keep"), 0.0F);
  ASSERT_TRUE(nvecd::test::HasItemScore(*co_index_, "gone"));
  ASSERT_EQ(event_store_->GetContextCount(), 2U);
  const auto vector_before = ctx_->vector_generation.load();
  const auto metadata_before = ctx_->metadata_generation.load();

  EXPECT_EQ(Dispatch("ITEMDEL gone\r\n"), "OK ITEMDEL\r\n");

  EXPECT_TRUE(event_store_->IsItemDeleted("gone"));
  EXPECT_FALSE(nvecd::test::BufferHolds(*event_store_, "u1", "gone"));
  EXPECT_TRUE(nvecd::test::BufferHolds(*event_store_, "u1", "keep"));
  EXPECT_TRUE(event_store_->GetStates("u2").empty());
  EXPECT_EQ(event_store_->GetContextCount(), 1U);
  EXPECT_FLOAT_EQ(co_index_->GetScore("gone", "keep"), 0.0F);
  EXPECT_FLOAT_EQ(co_index_->GetScore("keep", "gone"), 0.0F);
  EXPECT_EQ(co_index_->GetNeighborCount("gone"), 0U);
  EXPECT_EQ(co_index_->GetNeighborCount("keep"), 0U);
  EXPECT_FALSE(nvecd::test::HasItemScore(*co_index_, "gone"));
  EXPECT_TRUE(nvecd::test::HasItemScore(*co_index_, "keep"));
  EXPECT_FALSE(vector_store_->HasVector("gone"));
  EXPECT_TRUE(vector_store_->HasVector("keep"));
  EXPECT_FALSE(metadata_store_->Get("gone").has_value());
  EXPECT_EQ(ctx_->vector_generation.load(), vector_before + 1);
  EXPECT_EQ(ctx_->metadata_generation.load(), metadata_before + 1);
  EXPECT_EQ(event_store_->GetStatistics().deleted_items, 1U);
}

TEST_F(RequestDispatcherTest, ItemdelIsIdempotent) {
  ASSERT_EQ(Dispatch("VECSET item 1 0\r\n"), "OK VECSET\r\n");
  ASSERT_EQ(Dispatch("ITEMDEL item\r\n"), "OK ITEMDEL\r\n");
  const auto vector_before = ctx_->vector_generation.load();
  const auto metadata_before = ctx_->metadata_generation.load();
  const auto cooccurrence_before = co_index_->GetGeneration();

  // A repeat writes no WAL record: a closed log would otherwise fail and latch.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  EXPECT_EQ(Dispatch("ITEMDEL item\r\n"), "OK ITEMDEL\r\n");
  ctx_->wal = nullptr;

  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));
  EXPECT_TRUE(event_store_->IsItemDeleted("item"));
  EXPECT_EQ(event_store_->GetStatistics().deleted_items, 1U);
  EXPECT_EQ(ctx_->vector_generation.load(), vector_before);
  EXPECT_EQ(ctx_->metadata_generation.load(), metadata_before);
  EXPECT_EQ(co_index_->GetGeneration(), cooccurrence_before);
}

TEST_F(RequestDispatcherTest, ItemdelOfUnknownIdKeepsCacheAndGenerations) {
  nvecd::cache::CachePolicy item_policy;
  item_policy.enabled = true;
  cache_->SetSearchTypePolicy(nvecd::cache::SearchType::kItemSearch, item_policy);
  co_index_->SetScore("query", "neighbor", 1.0F);
  ASSERT_EQ(Dispatch("SIM query 5 mode=events\r\n").rfind("OK RESULTS 1", 0), 0U);
  ASSERT_EQ(cache_->GetStatistics().current_entries, 1U);
  const auto vector_before = ctx_->vector_generation.load();
  const auto metadata_before = ctx_->metadata_generation.load();
  const auto cooccurrence_before = co_index_->GetGeneration();

  EXPECT_EQ(Dispatch("ITEMDEL never_seen\r\n"), "OK ITEMDEL\r\n");

  EXPECT_TRUE(event_store_->IsItemDeleted("never_seen"));
  EXPECT_EQ(cache_->GetStatistics().current_entries, 1U);
  EXPECT_EQ(ctx_->vector_generation.load(), vector_before);
  EXPECT_EQ(ctx_->metadata_generation.load(), metadata_before);
  EXPECT_EQ(co_index_->GetGeneration(), cooccurrence_before);
  const auto hits_before = cache_->GetStatistics().cache_hits;
  EXPECT_EQ(Dispatch("SIM query 5 mode=events\r\n").rfind("OK RESULTS 1", 0), 0U);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before + 1);
}

TEST_F(RequestDispatcherTest, WritesToADeletedItemAreRefused) {
  ASSERT_EQ(Dispatch("ITEMDEL item\r\n"), "OK ITEMDEL\r\n");
  const auto before = event_store_->GetStatistics();

  EXPECT_EQ(Dispatch("VECSET item 1 0\r\n"), "ERROR GONE Item is deleted: item\r\n");
  EXPECT_EQ(Dispatch("METASET item state:active\r\n"), "ERROR GONE Item is deleted: item\r\n");
  EXPECT_EQ(Dispatch("VECDEL item\r\n"), "OK VECDEL\r\n");
  EXPECT_EQ(Dispatch("EVENT c ADD item 10\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT c SET item 20\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT c DEL item\r\n"), "OK EVENT\r\n");

  Command direct;
  direct.type = CommandType::kVecset;
  direct.id = "item";
  direct.vector = {1.0F, 0.0F};
  auto refused = ApplyWrite(*ctx_, direct);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), nvecd::utils::ErrorCode::kEventItemDeleted);

  EXPECT_FALSE(vector_store_->HasVector("item"));
  EXPECT_FALSE(metadata_store_->Get("item").has_value());
  EXPECT_TRUE(event_store_->GetStates("c").empty());
  const auto after = event_store_->GetStatistics();
  EXPECT_EQ(after.deleted_item_events_dropped, before.deleted_item_events_dropped + 3);
  EXPECT_EQ(after.total_events, before.total_events);
  EXPECT_EQ(after.deduped_events, before.deduped_events);
}

TEST_F(RequestDispatcherTest, LateEventCannotResurrectEdges) {
  ASSERT_EQ(Dispatch("EVENT u1 ADD a 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u1 ADD b 10\r\n"), "OK EVENT\r\n");
  ASSERT_GT(co_index_->GetScore("a", "b"), 0.0F);
  ASSERT_EQ(Dispatch("ITEMDEL b\r\n"), "OK ITEMDEL\r\n");

  EXPECT_EQ(Dispatch("EVENT u1 ADD b 10\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT u1 ADD c 10\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT u2 ADD b 5\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT u2 ADD a 5\r\n"), "OK EVENT\r\n");

  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 0.0F);
  EXPECT_FLOAT_EQ(co_index_->GetScore("b", "c"), 0.0F);
  EXPECT_EQ(co_index_->GetNeighborCount("b"), 0U);
  EXPECT_GT(co_index_->GetScore("a", "c"), 0.0F);
  EXPECT_FALSE(nvecd::test::BufferHolds(*event_store_, "u1", "b"));
  EXPECT_FALSE(nvecd::test::BufferHolds(*event_store_, "u2", "b"));
  EXPECT_FALSE(nvecd::test::HasItemScore(*co_index_, "b"));
}

TEST_F(RequestDispatcherTest, LateEventDoesNotLatchDurabilityFailure) {
  ASSERT_EQ(Dispatch("ITEMDEL b\r\n"), "OK ITEMDEL\r\n");

  // A dropped event writes no WAL record, so a closed log is never touched.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  EXPECT_EQ(Dispatch("EVENT u1 ADD b 10\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT u1 ADD b 10\r\n"), "OK EVENT\r\n");
  ctx_->wal = nullptr;

  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));
  EXPECT_EQ(event_store_->GetStatistics().deleted_item_events_dropped, 2U);
  EXPECT_EQ(Dispatch("VECSET other 1 0\r\n"), "OK VECSET\r\n");
}

// ============================================================================
// EVENT as a state transition
// ============================================================================

TEST_F(RequestDispatcherTest, EventVerbsMoveOneStatePerItem) {
  ASSERT_EQ(Dispatch("EVENT u ADD other 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u ADD item 30 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u ADD item 40 timestamp=1001\r\n"), "OK EVENT\r\n");

  auto states = event_store_->GetStates("u");
  ASSERT_EQ(states.size(), 2U);
  EXPECT_EQ(states[1].item_id, "item");
  EXPECT_EQ(states[1].score, 70);
  EXPECT_FLOAT_EQ(co_index_->GetScore("item", "other"), 700.0F);
  EXPECT_EQ(Dispatch("TOP 1\r\n"), "OK RESULTS 1\r\nitem 70.0000\r\nEND\r\n");

  // ADD saturates at 100.
  ASSERT_EQ(Dispatch("EVENT u ADD item 90 timestamp=1002\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(event_store_->GetStates("u")[1].score, 100);
  EXPECT_FLOAT_EQ(co_index_->GetScore("item", "other"), 1000.0F);

  // SET overwrites instead of adding.
  ASSERT_EQ(Dispatch("EVENT u SET item 20 timestamp=1003\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(event_store_->GetStates("u")[1].score, 20);
  EXPECT_FLOAT_EQ(co_index_->GetScore("item", "other"), 200.0F);
  EXPECT_EQ(Dispatch("TOP 1\r\n"), "OK RESULTS 1\r\nitem 20.0000\r\nEND\r\n");

  // DEL takes the score to 0 and keeps the state.
  ASSERT_EQ(Dispatch("EVENT u DEL item timestamp=1004\r\n"), "OK EVENT\r\n");
  states = event_store_->GetStates("u");
  ASSERT_EQ(states.size(), 2U);
  EXPECT_EQ(states[1].item_id, "item");
  EXPECT_EQ(states[1].score, 0);
  EXPECT_FLOAT_EQ(co_index_->GetScore("item", "other"), 0.0F);
  EXPECT_EQ(Dispatch("TOP 2\r\n"), "OK RESULTS 1\r\nother 10.0000\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, NoOpEventWritesNoWalRecord) {
  ASSERT_EQ(Dispatch("EVENT u SET item 20 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u DEL gone timestamp=1000\r\n"), "OK EVENT\r\n");
  const auto before = event_store_->GetStatistics();
  const auto generation_before = co_index_->GetGeneration();

  // A closed log rejects every append, so an acknowledged event wrote none.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  // Same score, same timestamp.
  EXPECT_EQ(Dispatch("EVENT u SET item 20 timestamp=1000\r\n"), "OK EVENT\r\n");
  // Same score and an older timestamp: the stored one is already the maximum.
  EXPECT_EQ(Dispatch("EVENT u SET item 20 timestamp=900\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT u DEL gone timestamp=1000\r\n"), "OK EVENT\r\n");
  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));

  // An event that does change the state reaches the log.
  EXPECT_EQ(Dispatch("EVENT u SET item 21 timestamp=1000\r\n"),
            "ERROR PERSISTENCE Writes are refused until restart\r\n");
  EXPECT_TRUE(ctx_->durability_failed.load(std::memory_order_acquire));
  ctx_->wal = nullptr;

  const auto states = event_store_->GetStates("u");
  ASSERT_EQ(states.size(), 2U);
  EXPECT_EQ(states[0].item_id, "item");
  EXPECT_EQ(states[0].score, 20);
  EXPECT_EQ(states[0].timestamp, 1000U);
  const auto after = event_store_->GetStatistics();
  EXPECT_EQ(after.deduped_events, before.deduped_events + 3);
  EXPECT_EQ(after.total_events, before.total_events);
  EXPECT_EQ(co_index_->GetGeneration(), generation_before);
}

TEST_F(RequestDispatcherTest, StaleSetWritesNoWalRecord) {
  ASSERT_EQ(Dispatch("EVENT u SET item 40 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u SET other 10 timestamp=1001\r\n"), "OK EVENT\r\n");
  const auto before = event_store_->GetStatistics();
  const auto generation_before = co_index_->GetGeneration();

  // A closed log rejects every append, so an acknowledged event wrote none.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  EXPECT_EQ(Dispatch("EVENT u SET item 80 timestamp=999\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT u DEL item timestamp=999\r\n"), "OK EVENT\r\n");
  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));
  ctx_->wal = nullptr;

  const auto after = event_store_->GetStatistics();
  EXPECT_EQ(after.total_events, before.total_events);
  EXPECT_EQ(after.deduped_events, before.deduped_events + 2);
  EXPECT_EQ(co_index_->GetGeneration(), generation_before);
  EXPECT_EQ(Dispatch("CTXGET u\r\n"), "OK CTXGET 2\r\nitem 40 1000\r\nother 10 1001\r\nEND\r\n");
}

// ============================================================================
// CTXDEL
// ============================================================================

TEST_F(RequestDispatcherTest, CtxdelRetractsEverythingTheContextContributed) {
  ASSERT_EQ(Dispatch("EVENT u1 ADD a 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u1 ADD b 20\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u2 ADD a 3\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u2 ADD b 4\r\n"), "OK EVENT\r\n");
  ASSERT_FLOAT_EQ(co_index_->GetScore("a", "b"), 212.0F);
  ASSERT_EQ(Dispatch("SIM a 5 mode=events\r\n"), "OK RESULTS 1\r\nb 212.0000\r\nEND\r\n");

  EXPECT_EQ(Dispatch("CTXDEL u1\r\n"), "OK CTXDEL\r\n");

  EXPECT_FALSE(event_store_->HasContext("u1"));
  EXPECT_TRUE(event_store_->HasContext("u2"));
  EXPECT_EQ(event_store_->GetStates("u2").size(), 2U);
  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 12.0F);
  // The cached SIM row for "a" is dropped with the retraction.
  EXPECT_EQ(Dispatch("SIM a 5 mode=events\r\n"), "OK RESULTS 1\r\nb 12.0000\r\nEND\r\n");
  EXPECT_EQ(Dispatch("TOP 2\r\n"), "OK RESULTS 2\r\nb 4.0000\r\na 3.0000\r\nEND\r\n");
  EXPECT_EQ(Dispatch("REC u1 5 mode=events\r\n"), "OK RESULTS 0\r\nEND\r\n");

  // The id is free again: a later event starts a fresh context.
  EXPECT_EQ(Dispatch("EVENT u1 ADD a 1\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(event_store_->GetStates("u1").size(), 1U);
}

TEST_F(RequestDispatcherTest, CtxdelOfUnknownContextWritesNoWalRecord) {
  ASSERT_EQ(Dispatch("EVENT u1 ADD a 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u1 ADD b 10\r\n"), "OK EVENT\r\n");
  const auto generation_before = co_index_->GetGeneration();

  // A closed log rejects every append, so an acknowledged removal wrote none.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  EXPECT_EQ(Dispatch("CTXDEL nobody\r\n"), "OK CTXDEL\r\n");
  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));

  // Removing a context that exists does reach the log, and a refused append leaves it in place.
  EXPECT_EQ(Dispatch("CTXDEL u1\r\n"), "ERROR PERSISTENCE Writes are refused until restart\r\n");
  EXPECT_TRUE(ctx_->durability_failed.load(std::memory_order_acquire));
  ctx_->wal = nullptr;

  EXPECT_EQ(event_store_->GetStates("u1").size(), 2U);
  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 100.0F);
  EXPECT_EQ(co_index_->GetGeneration(), generation_before);
}

TEST_F(RequestDispatcherTest, CtxdelRejectsMalformedRequests) {
  EXPECT_EQ(Dispatch("CTXDEL\r\n"), "ERROR SYNTAX CTXDEL requires 1 argument: <ctx>\r\n");
  EXPECT_EQ(Dispatch("CTXDEL a b\r\n"), "ERROR SYNTAX CTXDEL requires 1 argument: <ctx>\r\n");
}

TEST_F(RequestDispatcherTest, ReplayedCtxdelRemovesTheContextAndToleratesAMissingOne) {
  ASSERT_EQ(Dispatch("EVENT u1 ADD a 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u1 ADD b 10\r\n"), "OK EVENT\r\n");
  Command ctxdel;
  ctxdel.type = CommandType::kCtxdel;
  ctxdel.ctx = "u1";

  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(ctxdel)).has_value());
  EXPECT_FALSE(event_store_->HasContext("u1"));
  EXPECT_FLOAT_EQ(co_index_->GetScore("a", "b"), 0.0F);
  EXPECT_FALSE(nvecd::test::HasItemScore(*co_index_, "a"));

  ASSERT_TRUE(dispatcher_->ReplayRecord(CommandRecord(ctxdel)).has_value());
  EXPECT_EQ(stats_.wal_replay_records_skipped.load(), 0U);
}

// ============================================================================
// CTXGET
// ============================================================================

TEST_F(RequestDispatcherTest, CtxgetListsStatesOldestChangeFirst) {
  ASSERT_EQ(Dispatch("EVENT u ADD a 30 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u SET b 100 timestamp=1001\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u DEL c timestamp=1002\r\n"), "OK EVENT\r\n");
  // Changing "a" moves it behind the others.
  ASSERT_EQ(Dispatch("EVENT u ADD a 20 timestamp=1003\r\n"), "OK EVENT\r\n");

  EXPECT_EQ(Dispatch("CTXGET u\r\n"), "OK CTXGET 3\r\nb 100 1001\r\nc 0 1002\r\na 50 1003\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, CtxgetServesANonAsciiContextName) {
  ASSERT_EQ(Dispatch("EVENT \xE3\x81\x82 ADD seen 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("CTXGET \xE3\x81\x82\r\n"), "OK CTXGET 1\r\nseen 10 1000\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, CtxgetOfUnknownContextIsAnEmptyBlock) {
  EXPECT_EQ(Dispatch("CTXGET nobody\r\n"), "OK CTXGET 0\r\nEND\r\n");
  EXPECT_EQ(Dispatch("CTXGET 0\r\n"), "OK CTXGET 0\r\nEND\r\n");
  EXPECT_FALSE(event_store_->HasContext("nobody"));
}

TEST_F(RequestDispatcherTest, CtxgetRejectsMalformedRequests) {
  EXPECT_EQ(Dispatch("CTXGET\r\n"), "ERROR SYNTAX CTXGET requires 1 argument: <ctx>\r\n");
  EXPECT_EQ(Dispatch("CTXGET a b\r\n"), "ERROR SYNTAX CTXGET requires 1 argument: <ctx>\r\n");
  EXPECT_EQ(Dispatch("CTXGET a\x01\r\n"), "ERROR ARG " + ValidateContextId("a\x01").error().message() + "\r\n");
}

TEST_F(RequestDispatcherTest, CtxgetDoesNotChangeWriteRecency) {
  nvecd::config::EventsConfig capped = events_cfg_;
  capped.max_contexts = 2;
  nvecd::events::EventStore store(capped);
  ctx_->event_store = &store;
  config_->events = capped;

  ASSERT_EQ(Dispatch("EVENT older ADD a 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT newer ADD b 10 timestamp=1001\r\n"), "OK EVENT\r\n");
  // Reading the least recently written context does not save it from eviction.
  ASSERT_EQ(Dispatch("CTXGET older\r\n"), "OK CTXGET 1\r\na 10 1000\r\nEND\r\n");
  ASSERT_EQ(Dispatch("EVENT third ADD c 10 timestamp=1002\r\n"), "OK EVENT\r\n");

  EXPECT_FALSE(store.HasContext("older"));
  EXPECT_TRUE(store.HasContext("newer"));
  EXPECT_EQ(Dispatch("CTXGET older\r\n"), "OK CTXGET 0\r\nEND\r\n");
  EXPECT_EQ(Dispatch("CTXGET newer\r\n"), "OK CTXGET 1\r\nb 10 1001\r\nEND\r\n");
  ctx_->event_store = event_store_.get();
}

TEST_F(RequestDispatcherTest, ZeroScoreEventForANewContextAtTheContextLimitWritesNoWalRecord) {
  nvecd::config::EventsConfig capped = events_cfg_;
  capped.max_contexts = 2;
  nvecd::events::EventStore store(capped);
  ctx_->event_store = &store;
  config_->events = capped;

  ASSERT_EQ(Dispatch("EVENT older ADD a 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT newer ADD b 10 timestamp=1001\r\n"), "OK EVENT\r\n");
  const auto before = store.GetStatistics();
  const auto order_before = store.GetContextsByWriteRecency();

  // A closed log rejects every append, so an acknowledged event wrote none.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  EXPECT_EQ(Dispatch("EVENT fresh DEL x timestamp=2000\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT fresh SET x 0 timestamp=2000\r\n"), "OK EVENT\r\n");
  EXPECT_EQ(Dispatch("EVENT fresh ADD x 0 timestamp=2000\r\n"), "OK EVENT\r\n");
  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));
  ctx_->wal = nullptr;

  const auto after = store.GetStatistics();
  EXPECT_EQ(after.deduped_events, before.deduped_events + 3);
  EXPECT_EQ(after.total_events, before.total_events);
  EXPECT_EQ(after.contexts_evicted, before.contexts_evicted);
  EXPECT_FALSE(store.HasContext("fresh"));
  EXPECT_EQ(store.GetContextsByWriteRecency(), order_before);
  EXPECT_EQ(Dispatch("CTXGET fresh\r\n"), "OK CTXGET 0\r\nEND\r\n");
  EXPECT_EQ(Dispatch("CTXGET older\r\n"), "OK CTXGET 1\r\na 10 1000\r\nEND\r\n");

  // A positive score for the same new context still makes room for it.
  ASSERT_EQ(Dispatch("EVENT fresh SET x 10 timestamp=2000\r\n"), "OK EVENT\r\n");
  EXPECT_FALSE(store.HasContext("older"));
  EXPECT_EQ(Dispatch("CTXGET fresh\r\n"), "OK CTXGET 1\r\nx 10 2000\r\nEND\r\n");
  ctx_->event_store = event_store_.get();
}

TEST_F(RequestDispatcherTest, CtxgetWritesNothingAndLeavesTheIndexAlone) {
  ASSERT_EQ(Dispatch("EVENT u ADD a 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u ADD b 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  const auto generation_before = co_index_->GetGeneration();
  const auto events_before = event_store_->GetStatistics().total_events;

  // A closed log rejects every append, so a successful read wrote none.
  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  EXPECT_EQ(Dispatch("CTXGET u\r\n"), "OK CTXGET 2\r\na 10 1000\r\nb 10 1000\r\nEND\r\n");
  EXPECT_FALSE(ctx_->durability_failed.load(std::memory_order_acquire));
  ctx_->wal = nullptr;

  EXPECT_EQ(co_index_->GetGeneration(), generation_before);
  EXPECT_EQ(event_store_->GetStatistics().total_events, events_before);
}

TEST_F(RequestDispatcherTest, CtxgetIsReadWithoutAuthenticationAndDuringALockModeSave) {
  ASSERT_EQ(Dispatch("EVENT u ADD a 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  ctx_->requirepass = "secret123";
  read_only_.store(true, std::memory_order_release);

  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;
  EXPECT_EQ(Dispatch("CTXGET u\r\n", conn_ctx), "OK CTXGET 1\r\na 10 1000\r\nEND\r\n");
  read_only_.store(false, std::memory_order_release);
}

TEST_F(RequestDispatcherTest, CtxgetIsRefusedWhileASnapshotLoads) {
  loading_.store(true, std::memory_order_release);
  EXPECT_EQ(Dispatch("CTXGET u\r\n"), "ERROR LOADING Snapshot load in progress\r\n");
  loading_.store(false, std::memory_order_release);
}

TEST_F(RequestDispatcherTest, CtxgetIsCountedUnderItsOwnGroup) {
  ASSERT_EQ(Dispatch("CTXGET u\r\n"), "OK CTXGET 0\r\nEND\r\n");
  ASSERT_EQ(Dispatch("CTXGET\r\n").rfind("ERROR ", 0), 0U);

  EXPECT_NE(Dispatch("INFO\r\n").find("cmdstat_ctxget: calls=2,failed=1"), std::string::npos);
}

TEST_F(RequestDispatcherTest, CtxgetWithoutAnEventStoreReportsTheStoreError) {
  ctx_->event_store = nullptr;
  auto states = ReadContextStates(*ctx_, "u");
  ctx_->event_store = event_store_.get();
  ASSERT_FALSE(states.has_value());
  EXPECT_EQ(states.error().message(), "EventStore not initialized");
}

// ============================================================================
// REC, TOP and search options: cache bypass and the EXPLAIN block
// ============================================================================

namespace {
/// Split a CRLF-framed response into its lines (terminators removed).
std::vector<std::string> SplitResponseLines(const std::string& response) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < response.size()) {
    const size_t end = response.find("\r\n", start);
    if (end == std::string::npos) {
      lines.push_back(response.substr(start));
      break;
    }
    lines.push_back(response.substr(start, end - start));
    start = end + 2;
  }
  return lines;
}
}  // namespace

TEST_F(RequestDispatcherTest, RecReturnsRowsInSimFormat) {
  // With a 100 s half-life the older seed weighs 0.25 against 1.0, so the
  // decayed weights are 0.2 / 0.8 where the undecayed ones are 0.5 / 0.5.
  config_->events.temporal_half_life_sec = 100.0;
  ASSERT_EQ(Dispatch("EVENT u ADD seed_a 10 timestamp=1000\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u ADD seed_b 10 timestamp=1200\r\n"), "OK EVENT\r\n");
  ASSERT_TRUE(co_index_->SetScore("seed_a", "x_a", 10.0F).has_value());
  ASSERT_TRUE(co_index_->SetScore("seed_b", "x_b", 10.0F).has_value());

  nvecd::similarity::ContextQuery decayed;
  decayed.mode = nvecd::similarity::RecMode::kEvents;
  decayed.half_life_sec = 100.0;
  nvecd::similarity::ContextQuery undecayed = decayed;
  undecayed.half_life_sec = 0.0;
  auto decayed_rows = similarity_engine_->SearchByContext("u", 5, decayed);
  auto undecayed_rows = similarity_engine_->SearchByContext("u", 5, undecayed);
  ASSERT_TRUE(decayed_rows.has_value());
  ASSERT_TRUE(undecayed_rows.has_value());
  ASSERT_EQ(decayed_rows->results.size(), 2U);
  ASSERT_EQ(undecayed_rows->results.size(), 2U);
  ASSERT_EQ(decayed_rows->results[0].item_id, "x_b");
  ASSERT_EQ(undecayed_rows->results[0].item_id, "x_a");  // tie broken by id: decay must change the order

  EXPECT_EQ(Dispatch("REC u 5 mode=events\r\n"), "OK RESULTS 2\r\nx_b 8.0000\r\nx_a 2.0000\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, RecOfUnknownContextIsEmpty) {
  EXPECT_EQ(Dispatch("REC nobody 5\r\n"), "OK RESULTS 0\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, TopReturnsPopularityOrder) {
  ASSERT_EQ(Dispatch("EVENT u1 ADD low 1\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u1 ADD high 10\r\n"), "OK EVENT\r\n");
  ASSERT_EQ(Dispatch("EVENT u2 ADD mid 5\r\n"), "OK EVENT\r\n");

  EXPECT_EQ(Dispatch("TOP 3\r\n"), "OK RESULTS 3\r\nhigh 10.0000\r\nmid 5.0000\r\nlow 1.0000\r\nEND\r\n");
  EXPECT_EQ(Dispatch("TOP 3 exclude=high\r\n"), "OK RESULTS 2\r\nmid 5.0000\r\nlow 1.0000\r\nEND\r\n");

  // DEBUG names the mode TOP actually ran, the label HTTP /top reports.
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = true;
  ASSERT_EQ(Dispatch("DEBUG ON\r\n", conn_ctx), "OK DEBUG_ON\r\n");
  const std::string debug_response = Dispatch("TOP 3\r\n", conn_ctx);
  EXPECT_NE(debug_response.find("mode: popularity\r\n"), std::string::npos) << debug_response;
}

TEST_F(RequestDispatcherTest, ExcludeBypassesCache) {
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 4.0F).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "n2", 2.0F).has_value());

  ASSERT_EQ(Dispatch("SIM query 5 mode=events\r\n"), "OK RESULTS 2\r\nn1 4.0000\r\nn2 2.0000\r\nEND\r\n");
  ASSERT_EQ(cache_->GetStatistics().current_entries, 1U);
  ASSERT_EQ(Dispatch("SIM query 5 mode=events\r\n"), "OK RESULTS 2\r\nn1 4.0000\r\nn2 2.0000\r\nEND\r\n");
  const auto hits_before = cache_->GetStatistics().cache_hits;
  ASSERT_GT(hits_before, 0U);

  for (int run = 0; run < 2; ++run) {
    EXPECT_EQ(Dispatch("SIM query 5 mode=events exclude=n1\r\n"), "OK RESULTS 1\r\nn2 2.0000\r\nEND\r\n");
  }
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_before);
  EXPECT_EQ(cache_->GetStatistics().current_entries, 1U);
}

TEST_F(RequestDispatcherTest, ExplainBlockFollowsResults) {
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 4.0F).has_value());
  ASSERT_TRUE(co_index_->SetScore("query", "n2", 2.0F).has_value());

  const auto lines = SplitResponseLines(Dispatch("SIM query 5 mode=events explain=on\r\n"));
  ASSERT_EQ(lines.size(), 7U);
  EXPECT_EQ(lines[0], "OK RESULTS 2");
  EXPECT_EQ(lines[1], "n1 4.0000");
  EXPECT_EQ(lines[2], "n2 2.0000");
  EXPECT_EQ(lines[3], "# EXPLAIN 2");
  EXPECT_EQ(lines[4], "n1 event_score=4.0000 event_score_normalized=4.0000 event_weight=1.0000 vector_weight=0.0000");
  EXPECT_EQ(lines[5], "n2 event_score=2.0000 event_score_normalized=2.0000 event_weight=1.0000 vector_weight=0.0000");
  EXPECT_EQ(lines[6], "END");

  // A context search names the seeds behind each row.
  ASSERT_EQ(Dispatch("EVENT u ADD seed_a 5\r\n"), "OK EVENT\r\n");
  ASSERT_TRUE(co_index_->SetScore("seed_a", "x_a", 10.0F).has_value());
  const auto rec_lines = SplitResponseLines(Dispatch("REC u 5 mode=events explain=on\r\n"));
  ASSERT_EQ(rec_lines.size(), 5U);
  EXPECT_EQ(rec_lines[1], "x_a 10.0000");
  EXPECT_EQ(rec_lines[2], "# EXPLAIN 1");
  EXPECT_EQ(rec_lines[3],
            "x_a event_score=10.0000 event_score_normalized=10.0000 event_weight=1.0000 vector_weight=0.0000 "
            "seeds=seed_a");
  EXPECT_EQ(rec_lines[4], "END");
}

TEST_F(RequestDispatcherTest, ExplainBlockIsEmittedForZeroRows) {
  EXPECT_EQ(Dispatch("REC nobody 5 explain=on\r\n"), "OK RESULTS 0\r\n# EXPLAIN 0\r\nEND\r\n");

  // An unknown id is an empty result with an empty block.
  EXPECT_EQ(Dispatch("SIM ghost 5 mode=vectors explain=on\r\n"), "OK RESULTS 0\r\n# EXPLAIN 0\r\nEND\r\n");
}

TEST_F(RequestDispatcherTest, ExplainBypassesCache) {
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 4.0F).has_value());

  for (int run = 0; run < 2; ++run) {
    EXPECT_NE(Dispatch("SIM query 5 mode=events explain=on\r\n").find("# EXPLAIN 1"), std::string::npos);
  }
  EXPECT_EQ(cache_->GetStatistics().current_entries, 0U);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, 0U);

  // The same query without explain is cached, so the bypass above is the option's doing.
  ASSERT_EQ(Dispatch("SIM query 5 mode=events\r\n"), "OK RESULTS 1\r\nn1 4.0000\r\nEND\r\n");
  EXPECT_EQ(cache_->GetStatistics().current_entries, 1U);
}

TEST_F(RequestDispatcherTest, DiversifiedEntryIsInvalidatedByMetaset) {
  ASSERT_EQ(Dispatch("VECSET query 1 0\r\n"), "OK VECSET\r\n");
  ASSERT_EQ(Dispatch("VECSET a1 0.9 0.1\r\n"), "OK VECSET\r\n");
  ASSERT_EQ(Dispatch("VECSET a2 0.8 0.2\r\n"), "OK VECSET\r\n");
  ASSERT_EQ(Dispatch("VECSET b1 0.7 0.3\r\n"), "OK VECSET\r\n");
  ASSERT_EQ(Dispatch("METASET a1 brand:x\r\n"), "OK METASET\r\n");
  ASSERT_EQ(Dispatch("METASET a2 brand:x\r\n"), "OK METASET\r\n");
  ASSERT_EQ(Dispatch("METASET b1 brand:y\r\n"), "OK METASET\r\n");

  const std::string request = "SIM query 5 mode=vectors diversify=brand:1\r\n";
  const std::string warm = Dispatch(request);
  ASSERT_EQ(SplitResponseLines(warm).size(), 4U) << warm;  // header, a1 and b1 (one row per brand), END
  ASSERT_EQ(Dispatch(request), warm);
  const auto hits_warm = cache_->GetStatistics().cache_hits;
  ASSERT_GT(hits_warm, 0U);

  // Moving a2 to its own brand changes the diversified result without any filter in the query.
  ASSERT_EQ(Dispatch("METASET a2 brand:z\r\n"), "OK METASET\r\n");
  const std::string after = Dispatch(request);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, hits_warm);
  EXPECT_EQ(SplitResponseLines(after).size(), 5U) << after;  // header, a1, a2, b1, END
}

TEST_F(RequestDispatcherTest, RecAndTopAreNeverCached) {
  ASSERT_EQ(Dispatch("EVENT u ADD seed_a 5\r\n"), "OK EVENT\r\n");
  ASSERT_TRUE(co_index_->SetScore("seed_a", "x_a", 10.0F).has_value());

  for (int run = 0; run < 2; ++run) {
    EXPECT_EQ(Dispatch("REC u 5 mode=events\r\n"), "OK RESULTS 1\r\nx_a 10.0000\r\nEND\r\n");
    EXPECT_NE(Dispatch("TOP 3\r\n").find("OK RESULTS"), std::string::npos);
  }
  EXPECT_EQ(cache_->GetStatistics().current_entries, 0U);
  EXPECT_EQ(cache_->GetStatistics().cache_hits, 0U);
}

TEST_F(RequestDispatcherTest, DebugBlockFollowsExplainBlock) {
  ASSERT_TRUE(co_index_->SetScore("query", "n1", 4.0F).has_value());
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = true;
  ASSERT_EQ(Dispatch("DEBUG ON\r\n", conn_ctx), "OK DEBUG_ON\r\n");

  const std::string response = Dispatch("SIM query 5 mode=events explain=on\r\n", conn_ctx);
  const size_t results_at = response.find("OK RESULTS 1");
  const size_t explain_at = response.find("# EXPLAIN 1");
  const size_t debug_at = response.find("# DEBUG");
  ASSERT_NE(explain_at, std::string::npos) << response;
  ASSERT_NE(debug_at, std::string::npos) << response;
  EXPECT_EQ(results_at, 0U);
  EXPECT_LT(results_at, explain_at);
  EXPECT_LT(explain_at, debug_at);
  ASSERT_GE(response.size(), 5U);
  EXPECT_EQ(response.substr(response.size() - 5), "END\r\n") << response;
  EXPECT_LT(debug_at, response.size() - 5);
}
