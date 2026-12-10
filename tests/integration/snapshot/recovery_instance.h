/**
 * @file recovery_instance.h
 * @brief Shared dispatcher and WAL harness for recovery tests
 */

#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <utility>

#include "../../utils/private_directory.h"
#include "cache/similarity_cache.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/request_dispatcher.h"
#include "server/server_types.h"
#include "similarity/similarity_engine.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::test {

/// Stores, dispatcher and WAL wired the way NvecdServer wires them.
struct RecoveryInstance {
  server::ServerStats stats;
  std::atomic<bool> loading{false};
  std::atomic<bool> read_only{false};
  std::unique_ptr<config::Config> config;
  std::unique_ptr<events::EventStore> event_store;
  std::unique_ptr<events::CoOccurrenceIndex> co_index;
  std::unique_ptr<vectors::VectorStore> vector_store;
  std::unique_ptr<vectors::MetadataStore> metadata_store;
  std::unique_ptr<similarity::SimilarityEngine> similarity_engine;
  std::unique_ptr<cache::SimilarityCache> cache;
  std::unique_ptr<config::RuntimeVariableManager> variable_manager;
  storage::WriteAheadLog wal;

  alignas(
      server::HandlerContext) char ctx_storage[sizeof(server::HandlerContext)]{};  // NOLINT(modernize-avoid-c-arrays)
  server::HandlerContext* ctx = nullptr;
  std::unique_ptr<server::RequestDispatcher> dispatcher;

  explicit RecoveryInstance(const std::string& dump_dir, const config::EventsConfig& events_cfg = {}) {
    config = std::make_unique<config::Config>();
    config->snapshot.mode = "lock";
    // The store decides what an event evicts and the dispatcher builds its ingest options from config->events.
    config->events = events_cfg;

    event_store = std::make_unique<events::EventStore>(events_cfg);
    co_index = std::make_unique<events::CoOccurrenceIndex>();

    config::VectorsConfig vectors_cfg;
    vector_store = std::make_unique<vectors::VectorStore>(vectors_cfg);
    metadata_store = std::make_unique<vectors::MetadataStore>();

    config::SimilarityConfig sim_cfg;
    similarity_engine = std::make_unique<similarity::SimilarityEngine>(
        event_store.get(), co_index.get(), vector_store.get(), sim_cfg, vectors_cfg, metadata_store.get());

    cache = std::make_unique<cache::SimilarityCache>(1024 * 1024, 0, 0);

    auto manager_result = config::RuntimeVariableManager::Create(*config);
    variable_manager = std::move(*manager_result);

    ctx = new (ctx_storage) server::HandlerContext{/*.event_store=*/event_store.get(),
                                                   /*.co_index=*/co_index.get(),
                                                   /*.vector_store=*/vector_store.get(),
                                                   /*.metadata_store=*/metadata_store.get(),
                                                   /*.similarity_engine=*/similarity_engine.get(),
                                                   /*.cache=*/{},
                                                   /*.variable_manager=*/variable_manager.get(),
                                                   /*.stats=*/stats,
                                                   /*.config=*/config.get(),
                                                   /*.loading=*/loading,
                                                   /*.read_only=*/read_only,
                                                   /*.dump_dir=*/dump_dir,
                                                   /*.requirepass=*/"",
                                                   /*.config_dir=*/""};
    ctx->cache.store(cache.get(), std::memory_order_release);

    dispatcher = std::make_unique<server::RequestDispatcher>(*ctx);
  }

  ~RecoveryInstance() {
    dispatcher.reset();
    if (wal.IsOpen()) {
      wal.Close();
    }
    if (ctx != nullptr) {
      ctx->~HandlerContext();
      ctx = nullptr;
    }
  }

  void OpenWal(const std::string& wal_dir) {
    storage::WriteAheadLog::Config wal_config;
    wal_config.dir = wal_dir;
    wal_config.sync_on_write = true;
    auto opened = wal.Open(wal_config);
    ASSERT_TRUE(opened.has_value()) << opened.error().message();
  }

  void EnableWalForLiveWrites() { ctx->wal = &wal; }

  /// Replay with the WAL unpublished; as in NvecdServer, the callback result propagates and a refused record stops it.
  utils::Expected<uint64_t, utils::Error> TryReplay(uint64_t from) {
    ctx->wal = nullptr;
    return wal.Replay(from, [this](const storage::WalRecord& record) { return dispatcher->ReplayRecord(record); });
  }

  uint64_t Replay(uint64_t from) {
    auto replayed = TryReplay(from);
    EXPECT_TRUE(replayed.has_value()) << replayed.error().message();
    return replayed ? *replayed : 0;
  }

  std::string Dispatch(const std::string& request) {
    server::ConnectionContext conn_ctx;
    conn_ctx.authenticated = true;
    return dispatcher->Dispatch(request + "\r\n", conn_ctx);
  }
};

inline std::string MakeTempDir(const std::string& prefix, const std::string& tag, bool clear_existing) {
  namespace fs = std::filesystem;
  auto base = fs::temp_directory_path() /
              (prefix + "_" + tag + "_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_" +
               std::to_string(reinterpret_cast<std::uintptr_t>(&tag)));
  if (clear_existing) {
    fs::remove_all(base);
  }
  nvecd::test::CreatePrivateDirectories(base);
  return base.string();
}

}  // namespace nvecd::test
