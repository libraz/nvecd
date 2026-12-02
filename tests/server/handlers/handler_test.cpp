/**
 * @file handler_test.cpp
 * @brief Unit tests for server command handlers
 *
 * Tests all handler types: cache, info, debug, admin, and variable handlers.
 * Uses real objects for the main fixture (HandlerTest) to exercise actual
 * handler logic. A separate fixture (HandlerNullTest) tests null-pointer
 * error paths.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "cache/cache_key.h"
#include "cache/similarity_cache.h"
#include "cache/similarity_cache_controller.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/command_parser.h"
#include "server/handlers/admin_handler.h"
#include "server/handlers/cache_handler.h"
#include "server/handlers/debug_handler.h"
#include "server/handlers/dump_handler.h"
#include "server/handlers/info_handler.h"
#include "server/handlers/variable_handler.h"
#include "server/replication/control.h"
#include "server/request_dispatcher.h"
#include "server/server_types.h"
#include "similarity/similarity_engine.h"
#include "storage/snapshot_format_v1.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"
#include "utils/error.h"
#include "utils/error_class.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"
#include "version.h"

using namespace nvecd::server;
using namespace nvecd::server::handlers;
using ::testing::HasSubstr;
using ::testing::Not;

// ============================================================================
// Main test fixture with real objects
// ============================================================================

class HandlerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dump_dir_ = std::filesystem::temp_directory_path() / ("nvecd_handler_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dump_dir_);
    std::filesystem::create_directories(dump_dir_);
    std::filesystem::permissions(dump_dir_, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);

    // Create real objects for all handler dependencies
    config_ = std::make_unique<nvecd::config::Config>();
    config_->cache.enabled = true;

    nvecd::config::EventsConfig events_cfg;
    event_store_ = std::make_unique<nvecd::events::EventStore>(events_cfg);

    co_index_ = std::make_unique<nvecd::events::CoOccurrenceIndex>();

    nvecd::config::VectorsConfig vectors_cfg;
    vector_store_ = std::make_unique<nvecd::vectors::VectorStore>(vectors_cfg);
    metadata_store_ = std::make_unique<nvecd::vectors::MetadataStore>();

    nvecd::config::SimilarityConfig sim_cfg;
    ConfigureSimilarity(sim_cfg);
    similarity_engine_ = std::make_unique<nvecd::similarity::SimilarityEngine>(
        event_store_.get(), co_index_.get(), vector_store_.get(), sim_cfg, vectors_cfg);

    auto manager_result = nvecd::config::RuntimeVariableManager::Create(*config_);
    ASSERT_TRUE(manager_result.has_value()) << "Failed to create RuntimeVariableManager";
    variable_manager_ = std::move(*manager_result);

    // Construct HandlerContext in-place (non-copyable, non-movable due to atomics)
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
                                             /*.dump_dir=*/dump_dir_.string(),
                                             /*.requirepass=*/"",
                                             /*.config_dir=*/""};
    cache_controller_ =
        std::make_unique<nvecd::cache::SimilarityCacheController>(1024 * 1024, 0, 0, true, 1, true, &ctx_->cache);
    cache_ = &cache_controller_->Cache();
    variable_manager_->SetCacheController(cache_controller_.get());
    ctx_->cache_controller = cache_controller_.get();
    ctx_->write_serialization_gate = &write_serialization_gate_;
  }

  void TearDown() override {
    cache_controller_.reset();
    if (ctx_ != nullptr) {
      ctx_->~HandlerContext();
      ctx_ = nullptr;
    }
    std::filesystem::remove_all(dump_dir_);
  }

  /// Hook for fixtures that run the engine with a non-default index.
  virtual void ConfigureSimilarity(nvecd::config::SimilarityConfig& /*similarity_config*/) {}

  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::unique_ptr<nvecd::config::Config> config_;
  std::unique_ptr<nvecd::events::EventStore> event_store_;
  std::unique_ptr<nvecd::events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<nvecd::vectors::VectorStore> vector_store_;
  std::unique_ptr<nvecd::vectors::MetadataStore> metadata_store_;
  std::unique_ptr<nvecd::similarity::SimilarityEngine> similarity_engine_;
  nvecd::cache::SimilarityCache* cache_ = nullptr;
  std::unique_ptr<nvecd::cache::SimilarityCacheController> cache_controller_;
  std::unique_ptr<nvecd::config::RuntimeVariableManager> variable_manager_;
  std::filesystem::path dump_dir_;
  std::mutex write_serialization_gate_;

  // Placement-new storage for HandlerContext (avoids copy/move of atomics)
  alignas(HandlerContext) char ctx_storage_[sizeof(HandlerContext)]{};  // NOLINT(modernize-avoid-c-arrays)
  HandlerContext* ctx_ = nullptr;
};

// ============================================================================
// ANN index synchronisation through the production load and write paths
// ============================================================================

class HandlerAnnTest : public HandlerTest, public ::testing::WithParamInterface<std::string> {
 protected:
  void ConfigureSimilarity(nvecd::config::SimilarityConfig& similarity_config) override {
    similarity_config.index_type = GetParam();
    similarity_config.ivf_nlist = 2;
    similarity_config.ivf_nprobe = 2;
    similarity_config.ivf_train_threshold = 4;
    similarity_config.ivf_seal_threshold = 100000;
  }

  /// Wait until the index answers queries and an IVF write buffer is published.
  bool WaitUntilReady() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
      if (similarity_engine_->IsAnnIndexReady() && similarity_engine_->GetIvfUnsealedCount() == 0) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  }

  static std::vector<float> Row(size_t index) {
    const auto angle = static_cast<float>(index) * 0.4F;
    return {std::cos(angle), std::sin(angle), 0.5F};
  }

  Command VecsetCommand(const std::string& id, std::vector<float> vector) {
    Command command;
    command.type = CommandType::kVecset;
    command.id = id;
    command.dimension = static_cast<int>(vector.size());
    command.vector = std::move(vector);
    return command;
  }

  Command VecdelCommand(const std::string& id) {
    Command command;
    command.type = CommandType::kVecdel;
    command.id = id;
    return command;
  }

  std::unordered_set<std::string> SearchIds(int top_k) {
    auto results = similarity_engine_->SearchByVector({1.0F, 0.0F, 0.5F}, top_k);
    EXPECT_TRUE(results.has_value());
    std::unordered_set<std::string> ids;
    if (results.has_value()) {
      for (const auto& result : results->results) {
        ids.insert(result.item_id);
      }
    }
    return ids;
  }
};

INSTANTIATE_TEST_SUITE_P(Indexes, HandlerAnnTest, ::testing::Values("hnsw", "ivf"));

TEST_P(HandlerAnnTest, DumpLoadRebuildsAnnIndexFromRestoredStore) {
  constexpr size_t kCount = 8;
  for (size_t i = 0; i < kCount; ++i) {
    ASSERT_TRUE(vector_store_->SetVector("item" + std::to_string(i), Row(i)).has_value());
  }
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  const std::string dump_path = (dump_dir_ / "ann_roundtrip.dmp").string();
  ASSERT_TRUE(HandleDumpSave(*ctx_, dump_path).has_value());
  vector_store_->Clear();

  auto load_result = HandleDumpLoad(*ctx_, dump_path);
  ASSERT_TRUE(load_result.has_value()) << load_result.error().message();

  ASSERT_TRUE(WaitUntilReady());
  EXPECT_EQ(similarity_engine_->GetAnnGeneration(), vector_store_->GetGeneration());
  EXPECT_EQ(SearchIds(static_cast<int>(kCount)).size(), kCount);
}

TEST_P(HandlerAnnTest, VecsetOverwriteAndVecdelKeepAnnInSync) {
  constexpr size_t kCount = 8;
  for (size_t i = 0; i < kCount; ++i) {
    ASSERT_TRUE(ApplyWrite(*ctx_, VecsetCommand("item" + std::to_string(i), Row(i))).has_value());
  }
  ASSERT_TRUE(WaitUntilReady());

  ASSERT_TRUE(ApplyWrite(*ctx_, VecsetCommand("item3", Row(30))).has_value());
  const uint64_t rebuilds = similarity_engine_->GetAnnRebuildCount();
  ASSERT_TRUE(ApplyWrite(*ctx_, VecdelCommand("item5")).has_value());

  ASSERT_TRUE(WaitUntilReady());
  EXPECT_EQ(similarity_engine_->GetAnnRebuildCount(), rebuilds);
  EXPECT_EQ(similarity_engine_->GetAnnGeneration(), vector_store_->GetGeneration());
  const auto ids = SearchIds(static_cast<int>(kCount));
  EXPECT_EQ(ids.size(), kCount - 1);
  EXPECT_EQ(ids.count("item5"), 0U);
}

// An id that would break line framing is refused before any state change: the
// store stays empty and the server does not fall into fail-stop.
TEST_P(HandlerAnnTest, VecsetWithFramingBreakingIdIsRejectedWithoutSideEffects) {
  for (const std::string bad : {std::string("a b"), std::string("a\r\nb"), std::string("a\x7f")}) {
    auto outcome = ApplyWrite(*ctx_, VecsetCommand(bad, Row(1)));
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
  }
  EXPECT_EQ(vector_store_->GetVectorCount(), 0U);
  EXPECT_FALSE(read_only_.load());
}

// Fusion with both weights at zero has nothing to rank by, so configuration
// validation refuses it instead of letting fusion queries come back empty.
TEST(FusionWeightValidationTest, RejectsZeroSumOfWeights) {
  nvecd::config::Config config;
  config.similarity.fusion_alpha = 0.0;
  config.similarity.fusion_beta = 0.0;
  auto zero = nvecd::config::ValidateConfig(config);
  ASSERT_FALSE(zero.has_value());
  EXPECT_EQ(zero.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);

  config.similarity.fusion_beta = 0.1;
  EXPECT_TRUE(nvecd::config::ValidateConfig(config).has_value());
}

// ============================================================================
// Null-pointer test fixture for error path coverage
// ============================================================================

class HandlerNullTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Minimal fixture with null pointers to test error paths
    nvecd::config::EventsConfig events_cfg;
    event_store_ = std::make_unique<nvecd::events::EventStore>(events_cfg);

    nvecd::config::VectorsConfig vectors_cfg;
    vector_store_ = std::make_unique<nvecd::vectors::VectorStore>(vectors_cfg);

    ctx_ = new (ctx_storage_) HandlerContext{/*.event_store=*/event_store_.get(),
                                             /*.co_index=*/nullptr,
                                             /*.vector_store=*/vector_store_.get(),
                                             /*.metadata_store=*/nullptr,
                                             /*.similarity_engine=*/nullptr,
                                             /*.cache=*/{},
                                             /*.variable_manager=*/nullptr,
                                             /*.stats=*/stats_,
                                             /*.config=*/nullptr,
                                             /*.loading=*/loading_,
                                             /*.read_only=*/read_only_,
                                             /*.dump_dir=*/"",
                                             /*.requirepass=*/"",
                                             /*.config_dir=*/""};
  }

  void TearDown() override {
    if (ctx_ != nullptr) {
      ctx_->~HandlerContext();
      ctx_ = nullptr;
    }
  }

  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::unique_ptr<nvecd::events::EventStore> event_store_;
  std::unique_ptr<nvecd::vectors::VectorStore> vector_store_;

  alignas(HandlerContext) char ctx_storage_[sizeof(HandlerContext)]{};  // NOLINT(modernize-avoid-c-arrays)
  HandlerContext* ctx_ = nullptr;
};

// ============================================================================
// Cache Handler Tests (real cache)
// ============================================================================

TEST_F(HandlerTest, CacheStats_WithCache_ReturnsStats) {
  auto result = HandleCacheStats(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("cache_enabled: true"));
  EXPECT_THAT(*result, HasSubstr("cache_entries:"));
  EXPECT_THAT(*result, HasSubstr("cache_hits:"));
  EXPECT_THAT(*result, HasSubstr("cache_misses:"));
  EXPECT_THAT(*result, HasSubstr("cache_hit_rate:"));
  EXPECT_THAT(*result, HasSubstr("evictions:"));
}

TEST_F(HandlerTest, CacheClear_WithCache_Succeeds) {
  auto result = HandleCacheClear(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("CACHE_CLEARED"));
}

TEST_F(HandlerTest, CacheEnable_WithCache_Enables) {
  ASSERT_TRUE(variable_manager_->SetVariable("cache.enabled", "false"));

  auto result = HandleCacheEnable(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("CACHE_ENABLED"));
  EXPECT_TRUE(cache_->IsEnabled());
}

TEST_F(HandlerTest, CacheDisable_WithCache_Disables) {
  auto result = HandleCacheDisable(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("CACHE_DISABLED"));
  EXPECT_FALSE(cache_->IsEnabled());
  EXPECT_EQ(ctx_->cache.load(), nullptr);
  EXPECT_EQ(*variable_manager_->GetVariable("cache.enabled"), "false");

  ASSERT_TRUE(variable_manager_->SetVariable("cache.ttl_seconds", "23"));
  ASSERT_TRUE(variable_manager_->SetVariable("cache.min_query_cost_ms", "1.75"));
  EXPECT_EQ(cache_->GetTtl(), 23);
  EXPECT_DOUBLE_EQ(cache_->GetMinQueryCost(), 1.75);

  result = HandleCacheEnable(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(ctx_->cache.load(), cache_);
  EXPECT_EQ(*variable_manager_->GetVariable("cache.enabled"), "true");

  auto stats_result = HandleCacheStats(*ctx_);
  ASSERT_TRUE(stats_result);
  EXPECT_THAT(*stats_result, HasSubstr("ttl_seconds: 23"));
  EXPECT_THAT(*stats_result, HasSubstr("min_query_cost_ms: 1.75"));
}

// ============================================================================
// Cache Handler Null Tests
// ============================================================================

TEST_F(HandlerNullTest, CacheStats_NullCache_ReturnsDisabled) {
  auto result = HandleCacheStats(*ctx_);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInternalError);
}

TEST_F(HandlerNullTest, CacheClear_NullCache_ReturnsNoCache) {
  auto result = HandleCacheClear(*ctx_);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInternalError);
}

TEST_F(HandlerNullTest, CacheEnable_NullCache_ReturnsNoInstance) {
  auto result = HandleCacheEnable(*ctx_);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInternalError);
}

TEST_F(HandlerNullTest, CacheDisable_NullCache_ReturnsNoInstance) {
  auto result = HandleCacheDisable(*ctx_);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInternalError);
}

// ============================================================================
// Info Handler Tests (real objects)
// ============================================================================

TEST_F(HandlerTest, Info_ReturnsVersionFromVersionClass) {
  auto result = HandleInfo(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("version: " + nvecd::Version::String()));
}

TEST_F(HandlerTest, Info_ContainsAllSections) {
  auto result = HandleInfo(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("# Server"));
  EXPECT_THAT(*result, HasSubstr("# Stats"));
  EXPECT_THAT(*result, HasSubstr("# Memory"));
  EXPECT_THAT(*result, HasSubstr("# Cache"));
  EXPECT_THAT(*result, HasSubstr("# Data"));
  EXPECT_THAT(*result, HasSubstr("# Maintenance"));
}

TEST_F(HandlerTest, Info_GoldenEnvelopeMatchesMygramOracle) {
  auto result = HandleInfo(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->find("OK INFO"), 0U);
  ASSERT_GE(result->size(), 5U);
  EXPECT_EQ(result->substr(result->size() - 5), "END\r\n");
}

TEST_F(HandlerTest, Info_ContainsUptimeAndCommandStats) {
  auto result = HandleInfo(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("uptime_seconds:"));
  EXPECT_THAT(*result, HasSubstr("total_commands_processed:"));
  EXPECT_THAT(*result, HasSubstr("active_connections:"));
}

TEST_F(HandlerTest, Info_WithCache_ShowsCacheStats) {
  auto result = HandleInfo(*ctx_);
  ASSERT_TRUE(result.has_value());
  // With a real cache, stats should reflect "enabled" state
  EXPECT_THAT(*result, HasSubstr("cache_entries: 0"));
  EXPECT_THAT(*result, HasSubstr("cache_hits: 0"));
  EXPECT_THAT(*result, HasSubstr("cache_misses: 0"));
}

TEST_F(HandlerTest, Info_DisabledCacheReportsTheFiguresCacheStatsReports) {
  ASSERT_TRUE(cache_->Insert(nvecd::cache::CacheKey{1, 2}, {{"item1", 1.0F}}, 1.0));
  ASSERT_TRUE(cache_->Lookup(nvecd::cache::CacheKey{1, 2}).has_value());
  ASSERT_FALSE(cache_->Lookup(nvecd::cache::CacheKey{3, 4}).has_value());
  ASSERT_TRUE(HandleCacheDisable(*ctx_).has_value());

  auto info = HandleInfo(*ctx_);
  auto cache_stats = HandleCacheStats(*ctx_);
  ASSERT_TRUE(info.has_value());
  ASSERT_TRUE(cache_stats.has_value());
  for (const char* line : {"cache_entries: 1\n", "cache_hits: 1\n", "cache_misses: 1\n"}) {
    EXPECT_THAT(*info, HasSubstr(line));
    EXPECT_THAT(*cache_stats, HasSubstr(line));
  }
}

TEST_F(HandlerTest, Info_UsedMemoryIsTheVectorMatrixFigure) {
  ASSERT_TRUE(vector_store_->SetVector("item1", {1.0F, 0.0F, 0.0F}).has_value());
  const uint64_t expected = vector_store_->GetVectorCount() * vector_store_->GetDimension() * sizeof(float);
  ASSERT_GT(expected, 0U);
  EXPECT_EQ(VectorMatrixBytes(*ctx_), expected);
  EXPECT_EQ(GatherMemoryFigures(*ctx_).vector_matrix_bytes, expected);
  auto info = HandleInfo(*ctx_);
  ASSERT_TRUE(info.has_value());
  EXPECT_THAT(*info, HasSubstr("used_memory_bytes: " + std::to_string(expected) + "\n"));
}

TEST_F(HandlerTest, Info_ContainsDynamicMemoryHealth) {
  auto result = HandleInfo(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("memory_health:"));
  bool has_valid_health = result->find("memory_health: HEALTHY") != std::string::npos ||
                          result->find("memory_health: WARNING") != std::string::npos ||
                          result->find("memory_health: CRITICAL") != std::string::npos;
  EXPECT_TRUE(has_valid_health);
}

TEST_F(HandlerNullTest, Info_NullCache_ShowsZeroCacheStats) {
  auto result = HandleInfo(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("cache_entries: 0"));
  EXPECT_THAT(*result, HasSubstr("cache_hits: 0"));
  EXPECT_THAT(*result, HasSubstr("cache_misses: 0"));
}

// ============================================================================
// Debug Handler Tests
// ============================================================================

TEST_F(HandlerTest, DebugOn_SetsDebugModeTrue) {
  ConnectionContext conn_ctx;
  conn_ctx.debug_mode = false;

  auto result = HandleDebugOn(conn_ctx);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "OK DEBUG_ON\r\n");
  EXPECT_TRUE(conn_ctx.debug_mode);
}

TEST_F(HandlerTest, DebugOff_SetsDebugModeFalse) {
  ConnectionContext conn_ctx;
  conn_ctx.debug_mode = true;

  auto result = HandleDebugOff(conn_ctx);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "OK DEBUG_OFF\r\n");
  EXPECT_FALSE(conn_ctx.debug_mode);
}

// ============================================================================
// Admin Handler Tests
// ============================================================================

TEST_F(HandlerTest, ConfigHelp_EmptyPath_ReturnsTopLevel) {
  auto result = HandleConfigHelp("");
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("+OK"));
}

TEST_F(HandlerTest, ConfigShow_GoldenEnvelopeMatchesMygramOracle) {
  auto result = HandleConfigShow(config_.get(), "");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->find("+OK"), 0U);
  ASSERT_GE(result->size(), 5U);
  EXPECT_EQ(result->substr(result->size() - 5), "END\r\n");
}

TEST_F(HandlerTest, ConfigHelp_InvalidPath_ReturnsError) {
  auto result = HandleConfigHelp("nonexistent.invalid.path");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kNotFound);
}

TEST_F(HandlerTest, ConfigVerify_EmptyFilepath_ReturnsError) {
  auto result = HandleConfigVerify(*ctx_, "");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
  EXPECT_THAT(result.error().message(), HasSubstr("requires a filepath"));
}

TEST_F(HandlerTest, ConfigVerify_NonexistentFile_ReturnsError) {
  auto result = HandleConfigVerify(*ctx_, "/tmp/nonexistent_config_12345.yaml");
  ASSERT_FALSE(result.has_value());
}

TEST_F(HandlerTest, ConfigVerify_PathOutsideAllowedRoot_IsNotAnExistenceOracle) {
  // A readable file that exists but is not YAML, and a path that does not
  // exist, must be indistinguishable when both are outside the allowed root:
  // otherwise the command answers questions about the filesystem.
  const std::filesystem::path outside = std::filesystem::temp_directory_path() / "nvecd_config_verify_probe.yaml";
  {
    std::ofstream out(outside);
    ASSERT_TRUE(out.is_open());
    out << "{{not yaml";
  }

  auto existing = HandleConfigVerify(*ctx_, outside.string());
  auto missing = HandleConfigVerify(*ctx_, (outside.string() + ".absent"));
  std::filesystem::remove(outside);

  ASSERT_FALSE(existing.has_value());
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(existing.error().code(), nvecd::utils::ErrorCode::kPermissionDenied);
  EXPECT_EQ(existing.error().code(), missing.error().code());
  EXPECT_EQ(existing.error().message(), missing.error().message());
  EXPECT_THAT(existing.error().message(), Not(HasSubstr(outside.string())));
}

TEST_F(HandlerTest, ConfigVerify_TraversalOutOfAllowedRootIsRejected) {
  auto result = HandleConfigVerify(*ctx_, "../../etc/passwd");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kPermissionDenied);
}

TEST_F(HandlerTest, ConfigVerify_FileInsideAllowedRootIsAccepted) {
  const std::filesystem::path inside = dump_dir_ / "verifiable.yaml";
  {
    std::ofstream out(inside);
    ASSERT_TRUE(out.is_open());
    out << "vectors:\n  default_dimension: 3\n";
  }

  auto result = HandleConfigVerify(*ctx_, inside.string());
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_THAT(*result, HasSubstr("Configuration is valid"));
}

TEST_F(HandlerTest, ConfigVerify_UnopenablePathsInsideTheRootGiveTheSharedMessage) {
  std::filesystem::create_directories(dump_dir_ / "subdir");
  const std::filesystem::path unreadable = dump_dir_ / "unreadable.yaml";
  {
    std::ofstream out(unreadable);
    out << "vectors:\n  default_dimension: 3\n";
  }
  std::filesystem::permissions(unreadable, std::filesystem::perms::none);

  std::vector<std::string> paths = {".", "./", dump_dir_.string(), "subdir"};
  if (::geteuid() != 0) {
    paths.push_back(unreadable.string());
  }
  for (const auto& path : paths) {
    auto result = HandleConfigVerify(*ctx_, path);
    ASSERT_FALSE(result.has_value()) << path;
    EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kPermissionDenied) << path;
    EXPECT_EQ(result.error().message(), "Configuration file is not accessible") << path;
  }
  std::filesystem::permissions(unreadable, std::filesystem::perms::owner_all);
}

TEST_F(HandlerTest, ConfigVerify_ANameContainingTwoDotsIsNotTraversal) {
  const std::filesystem::path inside = dump_dir_ / "nightly..v2.yaml";
  {
    std::ofstream out(inside);
    ASSERT_TRUE(out.is_open());
    out << "vectors:\n  default_dimension: 3\n";
  }
  auto result = HandleConfigVerify(*ctx_, "nightly..v2.yaml");
  ASSERT_TRUE(result.has_value()) << result.error().message();
}

TEST_F(HandlerTest, ConfigVerify_SchemaViolationCarriesThePrefixOnce) {
  const std::filesystem::path inside = dump_dir_ / "schema_invalid.yaml";
  {
    std::ofstream out(inside);
    ASSERT_TRUE(out.is_open());
    out << "vectors:\n  default_dimension: 999999\n";
  }
  auto result = HandleConfigVerify(*ctx_, inside.string());
  ASSERT_FALSE(result.has_value());
  const std::string& message = result.error().message();
  EXPECT_EQ(message.rfind("Configuration validation failed: ", 0), 0U) << message;
  EXPECT_EQ(message.find("Configuration validation failed", 1), std::string::npos) << message;
  EXPECT_EQ(message.find_first_of("\r\n"), std::string::npos) << message;
}

// ============================================================================
// Dump Handler Tests
// ============================================================================

TEST_F(HandlerTest, DumpStatus_GoldenEnvelopeMatchesMygramOracle) {
  auto result = HandleDumpStatus(*ctx_);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "OK DUMP_STATUS\r\nstatus: idle\r\nEND\r\n");
}

TEST_F(HandlerNullTest, DumpSave_NullConfig_ReturnsError) {
  auto result = HandleDumpSave(*ctx_, "");
  ASSERT_FALSE(result.has_value());
  EXPECT_THAT(result.error().message(), HasSubstr("configuration is not available"));
}

TEST_F(HandlerNullTest, DumpSave_NullCoIndex_ReturnsError) {
  nvecd::config::Config config;
  ctx_->config = &config;
  // co_index is nullptr in HandlerNullTest fixture
  auto result = HandleDumpSave(*ctx_, "");
  ASSERT_FALSE(result.has_value());
  EXPECT_THAT(result.error().message(), HasSubstr("required stores not initialized"));
}

TEST_F(HandlerTest, DumpLoad_EmptyFilepath_ReturnsError) {
  auto result = HandleDumpLoad(*ctx_, "");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
  EXPECT_THAT(result.error().message(), HasSubstr("requires a filepath"));
}

TEST_F(HandlerTest, DumpVerify_EmptyFilepath_ReturnsError) {
  auto result = HandleDumpVerify("", "");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
  EXPECT_THAT(result.error().message(), HasSubstr("requires a filepath"));
}

TEST_F(HandlerTest, DumpInfo_EmptyFilepath_ReturnsError) {
  auto result = HandleDumpInfo("", "");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
  EXPECT_THAT(result.error().message(), HasSubstr("requires a filepath"));
}

TEST_F(HandlerTest, DumpVerify_NonexistentFile_ReturnsError) {
  auto result = HandleDumpVerify("/tmp", "/tmp/nonexistent_snapshot_12345.dmp");
  ASSERT_FALSE(result.has_value());
}

TEST_F(HandlerTest, DumpLoad_NonexistentFile_ReturnsError) {
  auto result = HandleDumpLoad(*ctx_, "/tmp/nonexistent_snapshot_12345.dmp");
  ASSERT_FALSE(result.has_value());
}

TEST_F(HandlerTest, DumpSave_WithValidData_Succeeds) {
  // Populate vector data
  vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f});

  // Use lock mode since fork_snapshot_writer is not available in test
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();

  const std::string dump_path = (dump_dir_ / "snapshot.dmp").string();
  auto result = HandleDumpSave(*ctx_, dump_path);
  ASSERT_TRUE(result.has_value()) << "DumpSave failed: " << (result.has_value() ? "" : result.error().message());
  EXPECT_THAT(*result, HasSubstr("DUMP_SAVED"));

  // Verify file was created
  EXPECT_TRUE(std::filesystem::exists(dump_path));

  // Clean up
  std::filesystem::remove(dump_path);
}

// A writer admitted before a lock-mode save latches the fail-stop while the
// save waits for it; the save releasing its own flag must not reopen writes.
TEST_F(HandlerTest, DumpSave_LockModeDoesNotClearADurabilityLatchSetDuringTheSave) {
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  const std::string dump_path = (dump_dir_ / "latched.nvec").string();

  auto admitted_writer = ctx_->snapshot_coordinator.AcquireStoreAccess(StoreAccess::kWrite);
  auto save = std::async(std::launch::async, [this, &dump_path] { return HandleDumpSave(*ctx_, dump_path); });
  while (!read_only_.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  nvecd::storage::WriteAheadLog closed_wal;
  ctx_->wal = &closed_wal;
  Command write;
  write.type = CommandType::kVecset;
  write.id = "in_flight";
  write.vector = {1.0F, 0.0F, 0.0F};
  ASSERT_FALSE(ApplyWrite(*ctx_, write).has_value());
  ctx_->wal = nullptr;
  admitted_writer.unlock();

  auto saved = save.get();
  ASSERT_TRUE(saved.has_value()) << saved.error().message();
  EXPECT_FALSE(read_only_.load(std::memory_order_acquire));
  EXPECT_TRUE(ctx_->durability_failed.load(std::memory_order_acquire));
  const WriteAdmission refusal =
      EvaluateWriteAdmission(CommandClass::kGrowthWrite, WriteOrigin::kClient, ReadAdmissionState(*ctx_));
  EXPECT_FALSE(refusal.admitted);
  EXPECT_EQ(refusal.error.code(), nvecd::utils::ErrorCode::kPersistenceFailed);
  EXPECT_EQ(refusal.error.message(), "Writes are refused until restart");
}

TEST_F(HandlerTest, DumpSave_WithoutPath_UsesConfiguredDefaultFilename) {
  vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f});
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  config_->snapshot.default_filename = "configured.nvec";

  auto result = HandleDumpSave(*ctx_, "");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_THAT(*result, HasSubstr("configured.nvec"));
  EXPECT_TRUE(std::filesystem::exists(dump_dir_ / "configured.nvec"));

  std::filesystem::remove(dump_dir_ / "configured.nvec");
}

TEST_F(HandlerTest, DumpSave_RejectsADefaultFilenameThatEscapesTheDumpDirectory) {
  // The name comes from a config file, so it gets the same containment check a
  // client-supplied path gets rather than being trusted.
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  config_->snapshot.default_filename = "../escaped.nvec";

  auto result = HandleDumpSave(*ctx_, "");
  ASSERT_FALSE(result.has_value());
  EXPECT_FALSE(std::filesystem::exists(dump_dir_.parent_path() / "escaped.nvec"));
}

TEST_F(HandlerTest, DumpLoad_RoundTrip_RestoresData) {
  // Populate data
  vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f});
  vector_store_->SetVector("item2", {0.4f, 0.5f, 0.6f});

  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();

  const std::string dump_path = (dump_dir_ / "roundtrip.dmp").string();

  // Save
  auto save_result = HandleDumpSave(*ctx_, dump_path);
  ASSERT_TRUE(save_result.has_value()) << "DumpSave failed: " << save_result.error().message();

  // Clear stores
  vector_store_->Clear();
  ASSERT_EQ(vector_store_->GetVectorCount(), 0u);

  // Load
  auto load_result = HandleDumpLoad(*ctx_, dump_path);
  ASSERT_TRUE(load_result.has_value()) << "DumpLoad failed: " << load_result.error().message();
  EXPECT_THAT(*load_result, HasSubstr("DUMP_LOADED"));

  // Verify data is restored
  EXPECT_GE(vector_store_->GetVectorCount(), 2u);
  auto vec1 = vector_store_->GetVector("item1");
  EXPECT_TRUE(vec1.has_value()) << "item1 should be restored after load";

  // Clean up
  std::filesystem::remove(dump_path);
}

TEST_F(HandlerTest, DumpLoad_IsSingleFlightAndTakesExclusiveSnapshotGate) {
  vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f});
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  const std::string dump_path = (dump_dir_ / "single_flight.dmp").string();
  ASSERT_TRUE(HandleDumpSave(*ctx_, dump_path).has_value());

  auto active_query = ctx_->snapshot_coordinator.AcquireStoreAccess(StoreAccess::kSearch);
  auto first_load = std::async(std::launch::async, [this, &dump_path] { return HandleDumpLoad(*ctx_, dump_path); });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (!loading_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT_TRUE(loading_.load(std::memory_order_acquire));
  EXPECT_EQ(first_load.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);

  auto second_load = HandleDumpLoad(*ctx_, dump_path);
  ASSERT_FALSE(second_load.has_value());
  EXPECT_EQ(second_load.error().code(), nvecd::utils::ErrorCode::kSnapshotAlreadyInProgress);
  EXPECT_EQ(second_load.error().message(), "Another snapshot is already in progress");

  active_query.unlock();
  ASSERT_TRUE(first_load.get().has_value());
  EXPECT_FALSE(loading_.load(std::memory_order_acquire));
}

namespace {
/// Control that records the live vector count when DUMP LOAD reports a replaced dataset.
class DatasetReplacedProbe : public replication::Control {
 public:
  explicit DatasetReplacedProbe(const nvecd::vectors::VectorStore* store) : store_(store) {}

  replication::ReplicationStatus GetStatus() const override { return {}; }
  replication::ControlResult Follow(const std::string& /*host*/, uint16_t /*port*/, bool /*discard*/) override {
    return {};
  }
  replication::ControlResult Promote(bool /*force*/) override { return {}; }
  replication::ControlResult Handover(const std::string& /*host*/, uint16_t /*port*/,
                                      uint32_t /*timeout_ms*/) override {
    return {};
  }
  nvecd::utils::Expected<void, nvecd::utils::Error> OnDatasetReplaced() override {
    vectors_at_call.push_back(store_->GetVectorCount());
    if (refuse) {
      return nvecd::utils::MakeUnexpected(
          nvecd::utils::MakeError(nvecd::utils::ErrorCode::kReplicationRoleConflict, "refused by the manager"));
    }
    return {};
  }

  bool refuse = false;
  std::vector<size_t> vectors_at_call;

 private:
  const nvecd::vectors::VectorStore* store_;
};
}  // namespace

TEST_F(HandlerTest, DumpLoad_JudgesAdmissionAgainUnderTheLoadSession) {
  vector_store_->SetVector("saved", {0.1f, 0.2f, 0.3f});
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  const std::string dump_path = (dump_dir_ / "rejudged.dmp").string();
  ASSERT_TRUE(HandleDumpSave(*ctx_, dump_path).has_value());
  vector_store_->SetVector("unsaved", {0.4f, 0.5f, 0.6f});

  // The dispatcher already admitted these; a role change has started since.
  struct Case {
    std::atomic<bool>* flag;
    nvecd::utils::ErrorCode code;
    const char* message;
  };
  for (const Case& refusal :
       {Case{&ctx_->role_change, nvecd::utils::ErrorCode::kWriteRefusedReadOnly, "Role change in progress"},
        Case{&ctx_->replica_role, nvecd::utils::ErrorCode::kReplicationRoleConflict,
             "DUMP LOAD is not allowed on a replica"}}) {
    refusal.flag->store(true);
    auto result = HandleDumpLoad(*ctx_, dump_path);
    refusal.flag->store(false);

    ASSERT_FALSE(result.has_value()) << refusal.message;
    EXPECT_EQ(result.error().code(), refusal.code);
    EXPECT_EQ(result.error().message(), refusal.message);
    EXPECT_TRUE(vector_store_->HasVector("unsaved"));
    EXPECT_FALSE(loading_.load());
  }
}

TEST_F(HandlerTest, DumpLoad_TellsReplicationBeforePublishing) {
  vector_store_->SetVector("saved", {0.1f, 0.2f, 0.3f});
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  const std::string dump_path = (dump_dir_ / "replaced.dmp").string();
  ASSERT_TRUE(HandleDumpSave(*ctx_, dump_path).has_value());
  vector_store_->SetVector("unsaved", {0.4f, 0.5f, 0.6f});
  DatasetReplacedProbe probe(vector_store_.get());
  ctx_->replication = &probe;

  ASSERT_TRUE(HandleDumpLoad(*ctx_, dump_path).has_value());
  EXPECT_EQ(probe.vectors_at_call, std::vector<size_t>{2});
  EXPECT_FALSE(vector_store_->HasVector("unsaved"));

  vector_store_->SetVector("unsaved", {0.4f, 0.5f, 0.6f});
  probe.refuse = true;
  auto refused = HandleDumpLoad(*ctx_, dump_path);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), nvecd::utils::ErrorCode::kReplicationRoleConflict);
  EXPECT_TRUE(vector_store_->HasVector("unsaved"));
  EXPECT_FALSE(loading_.load());
  ctx_->replication = nullptr;
}

TEST_F(HandlerTest, IsLocalDatasetEmptyCountsEveryStore) {
  EXPECT_TRUE(IsLocalDatasetEmpty(*ctx_));

  ASSERT_TRUE(event_store_->ApplyEvent("ctx", "item", 1, nvecd::events::EventType::ADD, 1000, 0.0).has_value());
  EXPECT_FALSE(IsLocalDatasetEmpty(*ctx_));
  event_store_->Clear();
  ASSERT_TRUE(IsLocalDatasetEmpty(*ctx_));

  vector_store_->SetVector("item", {0.1f, 0.2f, 0.3f});
  EXPECT_FALSE(IsLocalDatasetEmpty(*ctx_));
  vector_store_->Clear();
  ASSERT_TRUE(IsLocalDatasetEmpty(*ctx_));

  co_index_->SetScore("a", "b", 1.0F);
  EXPECT_FALSE(IsLocalDatasetEmpty(*ctx_));
  co_index_->Clear();
  ASSERT_TRUE(IsLocalDatasetEmpty(*ctx_));

  metadata_store_->Set("item", {{"k", std::string("v")}});
  EXPECT_FALSE(IsLocalDatasetEmpty(*ctx_));
}

TEST_F(HandlerTest, DumpLoad_InvalidatesCacheAndAdvancesVectorGeneration) {
  vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f});
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  const std::string dump_path = (dump_dir_ / "cache_generation.dmp").string();
  ASSERT_TRUE(HandleDumpSave(*ctx_, dump_path).has_value());

  ASSERT_TRUE(cache_->Insert(nvecd::cache::CacheKey{1, 2}, {{"item1", 1.0F}}, 1.0));
  ASSERT_EQ(cache_->GetStatistics().current_entries, 1U);
  ctx_->vector_generation.store(7, std::memory_order_release);
  ctx_->metadata_generation.store(9, std::memory_order_release);
  ctx_->dataset_generation.store(11, std::memory_order_release);

  ASSERT_TRUE(HandleDumpLoad(*ctx_, dump_path).has_value());
  EXPECT_EQ(ctx_->vector_generation.load(std::memory_order_acquire), 8U);
  EXPECT_EQ(ctx_->metadata_generation.load(std::memory_order_acquire), 10U);
  EXPECT_EQ(ctx_->dataset_generation.load(std::memory_order_acquire), 12U);
  EXPECT_EQ(cache_->GetStatistics().current_entries, 0U);
}

TEST_F(HandlerTest, DumpLoadFailureLeavesLiveStateAndCacheUnchanged) {
  ASSERT_TRUE(vector_store_->SetVector("live-item", {0.1f, 0.2f, 0.3f}).has_value());
  ASSERT_TRUE(cache_->Insert(nvecd::cache::CacheKey{1, 2}, {{"live-item", 1.0F}}, 1.0));
  ctx_->vector_generation.store(11, std::memory_order_release);
  ctx_->metadata_generation.store(12, std::memory_order_release);
  ctx_->dataset_generation.store(13, std::memory_order_release);

  auto result = HandleDumpLoad(*ctx_, (dump_dir_ / "missing.dmp").string());

  ASSERT_FALSE(result.has_value());
  EXPECT_TRUE(vector_store_->HasVector("live-item"));
  EXPECT_EQ(ctx_->vector_generation.load(std::memory_order_acquire), 11U);
  EXPECT_EQ(ctx_->metadata_generation.load(std::memory_order_acquire), 12U);
  EXPECT_EQ(ctx_->dataset_generation.load(std::memory_order_acquire), 13U);
  EXPECT_EQ(cache_->GetStatistics().current_entries, 1U);
}

TEST_F(HandlerTest, DumpLoadSemanticFailureIsAtomic) {
  ASSERT_TRUE(vector_store_->SetVector("live-item", {0.1f, 0.2f, 0.3f}).has_value());
  metadata_store_->Set("live-item", {{"state", std::string("live")}});
  ASSERT_TRUE(cache_->Insert(nvecd::cache::CacheKey{1, 2}, {{"live-item", 1.0F}}, 1.0));
  ctx_->vector_generation.store(13, std::memory_order_release);

  nvecd::events::EventStore snapshot_events(config_->events);
  nvecd::events::CoOccurrenceIndex snapshot_co;
  nvecd::vectors::VectorStore snapshot_vectors(config_->vectors);
  nvecd::vectors::MetadataStore invalid_metadata;
  ASSERT_TRUE(snapshot_vectors.SetVector("snapshot-item", {0.4f, 0.5f, 0.6f}).has_value());
  // A deleted item that still carries metadata fails the version 2 consistency check.
  snapshot_events.DeleteItem("deleted-item");
  invalid_metadata.Set("deleted-item", {{"state", std::string("invalid")}});
  const std::string dump_path = (dump_dir_ / "semantic_invalid.dmp").string();
  ASSERT_TRUE(nvecd::storage::snapshot_v1::WriteSnapshotV1(dump_path, *config_, snapshot_events, snapshot_co,
                                                           snapshot_vectors, nullptr, nullptr, &invalid_metadata)
                  .has_value());

  auto result = HandleDumpLoad(*ctx_, dump_path);

  ASSERT_FALSE(result.has_value());
  EXPECT_NE(result.error().message().find("Deleted item 'deleted-item' has live state"), std::string::npos);
  EXPECT_TRUE(vector_store_->HasVector("live-item"));
  EXPECT_FALSE(vector_store_->HasVector("snapshot-item"));
  ASSERT_TRUE(metadata_store_->Get("live-item").has_value());
  EXPECT_EQ(ctx_->vector_generation.load(std::memory_order_acquire), 13U);
  EXPECT_EQ(cache_->GetStatistics().current_entries, 1U);
}

TEST_F(HandlerTest, DumpLoadWithWalMakesLoadedSnapshotTheRecoveryBase) {
  const std::string root = ::testing::TempDir() + "/nvecd_dump_load_wal";
  const std::string dump_path = root + "/rollback.dmp";
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  nvecd::storage::WriteAheadLog wal;
  nvecd::storage::WriteAheadLog::Config wal_config;
  wal_config.directory = root + "/wal";
  ASSERT_TRUE(wal.Open(wal_config).has_value());
  ctx_->wal = &wal;
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = root;
  ctx_->dump_dir = root;
  vector_store_->SetVector("before", {0.1F, 0.2F, 0.3F});
  ASSERT_TRUE(HandleDumpSave(*ctx_, dump_path).has_value());

  // Simulate a durable mutation after the snapshot. A rollback load must move
  // the checkpoint past this record so a later restart does not replay it.
  const uint8_t payload = 0;
  ASSERT_TRUE(wal.Append(nvecd::storage::WalOpType::kEventAdd, &payload, 1).has_value());
  const uint64_t sequence_before_load = wal.CurrentSequence();

  vector_store_->Clear();
  ASSERT_TRUE(HandleDumpLoad(*ctx_, dump_path).has_value());
  auto checkpoint = nvecd::storage::ReadWalCheckpoint(dump_path);
  ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
  EXPECT_EQ(*checkpoint, sequence_before_load);
  EXPECT_TRUE(vector_store_->HasVector("before"));

  wal.Close();
  std::filesystem::remove_all(root);
}

TEST_F(HandlerTest, DumpLoadDurabilityFailureEntersFailStop) {
  const std::string dump_path = (dump_dir_ / "fail_stop.dmp").string();
  nvecd::storage::WriteAheadLog wal;
  nvecd::storage::WriteAheadLog::Config wal_config;
  wal_config.directory = (dump_dir_ / "wal").string();
  ASSERT_TRUE(wal.Open(wal_config).has_value());
  ctx_->wal = &wal;
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  ASSERT_TRUE(vector_store_->SetVector("snapshot-item", {0.1F, 0.2F, 0.3F}).has_value());
  ASSERT_TRUE(HandleDumpSave(*ctx_, dump_path).has_value());

  vector_store_->Clear();
  ASSERT_TRUE(vector_store_->SetVector("live-item", {0.4F, 0.5F, 0.6F}).has_value());
  // Force the checkpoint's atomic rename to fail independently of effective
  // UID. chmod-based failure injection is bypassed when Linux containers run
  // as root. A directory at the sidecar destination cannot be replaced by a
  // regular file through rename(2), even for root.
  const auto checkpoint_path = std::filesystem::path(dump_path + nvecd::storage::kWalCheckpointSuffix);
  std::filesystem::remove(checkpoint_path);
  std::filesystem::create_directory(checkpoint_path);
  auto result = HandleDumpLoad(*ctx_, dump_path);

  ASSERT_FALSE(result.has_value());
  EXPECT_TRUE(loading_.load(std::memory_order_acquire));
  EXPECT_TRUE(ctx_->durability_failed.load(std::memory_order_acquire));
  EXPECT_TRUE(vector_store_->HasVector("snapshot-item"));
  EXPECT_FALSE(vector_store_->HasVector("live-item"));
  wal.Close();
}

TEST_F(HandlerTest, DumpVerify_ValidFile_Succeeds) {
  // Populate and save data first
  vector_store_->SetVector("item1", {0.1f, 0.2f, 0.3f});

  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();

  const std::string dump_path = (dump_dir_ / "verify.dmp").string();
  auto save_result = HandleDumpSave(*ctx_, dump_path);
  ASSERT_TRUE(save_result.has_value()) << "DumpSave failed: " << save_result.error().message();

  // Verify the saved file
  auto verify_result = HandleDumpVerify(dump_dir_.string(), dump_path);
  ASSERT_TRUE(verify_result.has_value()) << "DumpVerify failed: " << verify_result.error().message();
  EXPECT_THAT(*verify_result, HasSubstr("DUMP_VERIFIED"));

  // Clean up
  std::filesystem::remove(dump_path);
}

// ============================================================================
// Variable Handler Tests (real RuntimeVariableManager from fixture)
// ============================================================================

namespace {

/// A parsed "OK VARIABLES <n>" reply: the announced count and the variable names in reply order.
struct VariablesReply {
  size_t announced = 0;
  std::vector<std::string> names;
  bool well_formed = false;
};

/// Split @p reply into its CRLF lines and check the VARIABLES framing (header, one line per name, END last).
VariablesReply ParseVariablesReply(const std::string& reply) {
  VariablesReply parsed;
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < reply.size()) {
    const size_t end = reply.find("\r\n", start);
    if (end == std::string::npos) {
      return parsed;
    }
    lines.push_back(reply.substr(start, end - start));
    start = end + 2;
  }
  const std::string header = "OK VARIABLES ";
  if (lines.size() < 2 || lines.front().rfind(header, 0) != 0 || lines.back() != "END") {
    return parsed;
  }
  parsed.announced = std::stoul(lines.front().substr(header.size()));
  for (size_t index = 1; index + 1 < lines.size(); ++index) {
    const size_t colon = lines[index].find(": ");
    if (colon == std::string::npos) {
      return parsed;
    }
    parsed.names.push_back(lines[index].substr(0, colon));
  }
  parsed.well_formed = parsed.announced == parsed.names.size();
  return parsed;
}

/// Reference SQL LIKE (ASCII case-insensitive, no escape) kept apart from the handler's matcher, built on std::regex.
bool ReferenceLike(const std::string& name, const std::string& pattern) {
  std::string expression;
  for (const char character : pattern) {
    if (character == '%') {
      expression += ".*";
    } else if (character == '_') {
      expression += ".";
    } else if (character == '.') {
      expression += "\\.";
    } else {
      expression += character;
    }
  }
  return std::regex_match(name, std::regex(expression, std::regex::icase));
}

/// The names in the manager's variable table that the reference LIKE selects for @p pattern, in sorted order.
std::vector<std::string> ExpectedLikeNames(const nvecd::config::RuntimeVariableManager& manager,
                                           const std::string& pattern) {
  const std::string canonical = nvecd::config::RuntimeVariableManager::CanonicalName(pattern);
  std::vector<std::string> names;
  for (const auto& [name, info] : manager.GetAllVariables()) {
    (void)info;
    if (ReferenceLike(name, canonical)) {
      names.push_back(name);
    }
  }
  return names;
}

/// One row of the LIKE model: how the pattern is derived from a real variable name.
struct LikeCase {
  std::string wildcard;     ///< none, percent, underscore, both
  std::string position;     ///< leading, middle, trailing
  std::string letter_case;  ///< same, different
  std::string expect;       ///< match, no_match
  std::string alias;        ///< none, perf
};

/// Build the LIKE pattern for @p c from the variable name @p target.
std::string BuildLikePattern(const LikeCase& c, const std::string& target) {
  const size_t n = target.size();
  const size_t head = 13;  // keeps the "performance." prefix intact for the alias rows
  std::string pattern = target;
  if (c.wildcard == "percent") {
    pattern = c.position == "leading"  ? "%" + target.substr(3)
              : c.position == "middle" ? target.substr(0, head) + "%" + target.substr(n - 3)
                                       : target.substr(0, n - 3) + "%";
  } else if (c.wildcard == "underscore") {
    pattern = c.position == "leading"  ? "_" + target.substr(1)
              : c.position == "middle" ? target.substr(0, n / 2) + "_" + target.substr(n / 2 + 1)
                                       : target.substr(0, n - 1) + "_";
  } else if (c.wildcard == "both") {
    pattern = c.position == "leading"  ? "%_" + target.substr(n - 4)
              : c.position == "middle" ? target.substr(0, head) + "%_" + target.substr(n - 3)
                                       : target.substr(0, n - 4) + "_%";
  }
  if (c.expect == "no_match") {
    // A character no variable name contains, in place of the last literal one.
    const size_t last_literal = pattern.find_last_not_of("%_");
    pattern[last_literal] = '#';
  }
  size_t case_from = 0;
  if (c.alias == "perf" && pattern.rfind("performance.", 0) == 0) {
    pattern = "perf." + pattern.substr(std::string("performance.").size());
    case_from = std::string("perf.").size();
  }
  if (c.letter_case == "different") {
    for (size_t index = case_from; index < pattern.size(); ++index) {
      pattern[index] = static_cast<char>(std::toupper(static_cast<unsigned char>(pattern[index])));
    }
  }
  return pattern;
}

}  // namespace

TEST_F(HandlerTest, HandleSet_WithManager_SetsVariable) {
  auto result = HandleSet(variable_manager_.get(), "logging.level", "debug");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "OK SET\r\n");
  EXPECT_EQ(*variable_manager_->GetVariable("logging.level"), "debug");
}

TEST_F(HandlerTest, HandleGet_WithManager_GetsVariable) {
  auto result = HandleGet(variable_manager_.get(), "logging.level");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "OK VARIABLES 1\r\nlogging.level: " + *variable_manager_->GetVariable("logging.level") +
                         " (mutable)\r\nEND\r\n");
}

TEST_F(HandlerTest, HandleGet_ImmutableVariable_ReportsImmutable) {
  auto result = HandleGet(variable_manager_.get(), "api.tcp.port");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "OK VARIABLES 1\r\napi.tcp.port: " + *variable_manager_->GetVariable("api.tcp.port") +
                         " (immutable)\r\nEND\r\n");
}

TEST_F(HandlerTest, HandleGet_LegacyAlias_ReportsCanonicalName) {
  auto result = HandleGet(variable_manager_.get(), "perf.thread_pool_size");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->rfind("OK VARIABLES 1\r\nperformance.thread_pool_size: ", 0), 0U) << *result;
  EXPECT_THAT(*result, HasSubstr(" (immutable)\r\nEND\r\n"));
}

TEST_F(HandlerTest, UnknownVariable_IsNotFoundOnGetAndSet) {
  const auto get = HandleGet(variable_manager_.get(), "no.such.variable");
  ASSERT_FALSE(get.has_value());
  EXPECT_EQ(get.error().code(), nvecd::utils::ErrorCode::kNotFound);
  EXPECT_EQ(get.error().message(), "Unknown variable: no.such.variable");
  EXPECT_EQ(nvecd::utils::ClassifyErrorCode(get.error().code()), nvecd::utils::ErrorClass::kNotFound);

  const auto set = HandleSet(variable_manager_.get(), "no.such.variable", "1");
  ASSERT_FALSE(set.has_value());
  EXPECT_EQ(set.error().code(), nvecd::utils::ErrorCode::kNotFound);
  EXPECT_EQ(set.error().message(), "Unknown variable: no.such.variable");
  EXPECT_EQ(nvecd::utils::ClassifyErrorCode(set.error().code()), nvecd::utils::ErrorClass::kNotFound);
}

TEST_F(HandlerTest, HandleShowVariables_WithManager_ReturnsList) {
  auto result = HandleShowVariables(variable_manager_.get());
  ASSERT_TRUE(result.has_value());
  const auto parsed = ParseVariablesReply(*result);
  ASSERT_TRUE(parsed.well_formed) << *result;
  const auto all = variable_manager_->GetAllVariables();
  EXPECT_EQ(parsed.announced, all.size());
  // The table is a sorted map, so the reply order is the map order.
  std::vector<std::string> expected;
  for (const auto& [name, info] : all) {
    (void)info;
    expected.push_back(name);
  }
  EXPECT_EQ(parsed.names, expected);
  EXPECT_THAT(*result, HasSubstr("\r\nlogging.level: "));
  EXPECT_THAT(*result, HasSubstr("api.tcp.port: "));
}

TEST_F(HandlerTest, HandleShowVariables_LineShowsValueAndMutability) {
  ASSERT_TRUE(variable_manager_->SetVariable("logging.level", "warn"));
  auto result = HandleShowVariables(variable_manager_.get(), "logging.level");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "OK VARIABLES 1\r\nlogging.level: warn (mutable)\r\nEND\r\n");
  result = HandleShowVariables(variable_manager_.get(), "api.tcp.port");
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasSubstr("\r\napi.tcp.port: "));
  EXPECT_THAT(*result, HasSubstr(" (immutable)\r\nEND\r\n"));
}

TEST_F(HandlerTest, HandleShowVariables_WithPattern_FiltersResults) {
  auto result = HandleShowVariables(variable_manager_.get(), "logging.%");
  ASSERT_TRUE(result.has_value());
  const auto expected_variables = variable_manager_->GetAllVariables("logging.");
  ASSERT_FALSE(expected_variables.empty());
  const auto parsed = ParseVariablesReply(*result);
  ASSERT_TRUE(parsed.well_formed) << *result;
  EXPECT_EQ(parsed.announced, expected_variables.size());
  for (const auto& [name, info] : expected_variables) {
    (void)info;
    EXPECT_THAT(*result, HasSubstr("\r\n" + name + ": "));
  }
  EXPECT_EQ(result->find("cache."), std::string::npos);
}

TEST_F(HandlerTest, HandleShowVariables_LikeSemantics) {
  const auto names_for = [this](const std::string& pattern) {
    auto result = HandleShowVariables(variable_manager_.get(), pattern);
    EXPECT_TRUE(result.has_value());
    const auto parsed = ParseVariablesReply(result.value_or(std::string()));
    EXPECT_TRUE(parsed.well_formed) << pattern;
    return parsed.names;
  };
  using Names = std::vector<std::string>;

  // No wildcard is an exact match over the whole name, so a bare group name finds nothing.
  auto bare = HandleShowVariables(variable_manager_.get(), "cache");
  ASSERT_TRUE(bare.has_value());
  EXPECT_EQ(*bare, "OK VARIABLES 0\r\nEND\r\n");

  // '%' matches an empty run as well as a long one.
  EXPECT_EQ(names_for("logging.level%"), Names({"logging.level"}));
  EXPECT_EQ(names_for("%logging.level"), Names({"logging.level"}));
  EXPECT_EQ(names_for("cache.%"), Names({"cache.compression_enabled", "cache.enabled", "cache.eviction_batch_size",
                                         "cache.max_memory_mb", "cache.min_query_cost_ms", "cache.ttl_seconds"}));
  EXPECT_EQ(names_for("%"), names_for(""));

  // '_' matches exactly one character.
  EXPECT_EQ(names_for("logging.jso_"), Names({"logging.json"}));
  EXPECT_EQ(names_for("logging.js_"), Names());
  EXPECT_EQ(names_for("logging.json_"), Names());
  EXPECT_EQ(names_for("snapshot.___"), Names({"snapshot.dir"}));

  // Matching ignores ASCII case.
  EXPECT_EQ(names_for("LOGGING.LEVEL"), Names({"logging.level"}));
  EXPECT_EQ(names_for("Cache.Ttl_Seconds"), Names({"cache.ttl_seconds"}));

  // The legacy "perf." spelling lists the performance rows.
  const Names performance = {"performance.connection_timeout_sec",
                             "performance.max_connections",
                             "performance.max_connections_per_ip",
                             "performance.max_query_length",
                             "performance.reactor_max_total_buffered_bytes",
                             "performance.recv_buffer_size",
                             "performance.send_buffer_size",
                             "performance.shutdown_timeout_ms",
                             "performance.thread_pool_size"};
  EXPECT_EQ(names_for("perf.%"), performance);
  EXPECT_EQ(names_for("performance.%"), performance);
}

TEST_F(HandlerTest, HandleShowVariables_LikeMatchesTheReferenceForEveryModelRow) {
  // Pairwise rows over wildcard kind, wildcard position, letter case, expected outcome and alias.
  const std::vector<LikeCase> rows = {
      {"none", "middle", "different", "match", "perf"},     {"both", "leading", "same", "match", "none"},
      {"percent", "trailing", "same", "no_match", "perf"},  {"underscore", "trailing", "different", "match", "none"},
      {"none", "trailing", "same", "no_match", "none"},     {"underscore", "leading", "different", "no_match", "none"},
      {"percent", "middle", "same", "match", "none"},       {"both", "middle", "different", "no_match", "perf"},
      {"percent", "middle", "different", "match", "perf"},  {"none", "leading", "same", "no_match", "none"},
      {"underscore", "middle", "same", "no_match", "perf"}, {"both", "trailing", "same", "match", "perf"},
      {"percent", "leading", "same", "no_match", "none"},
  };
  for (const LikeCase& c : rows) {
    const std::string target = c.alias == "perf" ? "performance.max_connections" : "similarity.max_top_k";
    const std::string pattern = BuildLikePattern(c, target);
    SCOPED_TRACE(c.wildcard + "/" + c.position + "/" + c.letter_case + "/" + c.expect + "/" + c.alias + " -> " +
                 pattern);

    const auto expected = ExpectedLikeNames(*variable_manager_, pattern);
    if (c.expect == "match") {
      EXPECT_NE(std::find(expected.begin(), expected.end(), target), expected.end());
    } else {
      EXPECT_TRUE(expected.empty());
    }

    auto result = HandleShowVariables(variable_manager_.get(), pattern);
    ASSERT_TRUE(result.has_value());
    const auto parsed = ParseVariablesReply(*result);
    ASSERT_TRUE(parsed.well_formed) << *result;
    EXPECT_EQ(parsed.names, expected);
  }
}

TEST_F(HandlerTest, HandleSet_ImmutableVariable_ReturnsError) {
  // Attempting to set an immutable variable should fail
  auto result = HandleSet(variable_manager_.get(), "api.tcp.port", "9999");
  ASSERT_FALSE(result.has_value());
}

// ============================================================================
// Variable Handler Null Tests
// ============================================================================

TEST_F(HandlerNullTest, HandleSet_NullManager_ReturnsError) {
  auto result = HandleSet(nullptr, "logging.level", "debug");
  ASSERT_FALSE(result.has_value());
  EXPECT_THAT(result.error().message(), HasSubstr("not initialized"));
}

TEST_F(HandlerNullTest, HandleGet_NullManager_ReturnsError) {
  auto result = HandleGet(nullptr, "logging.level");
  ASSERT_FALSE(result.has_value());
  EXPECT_THAT(result.error().message(), HasSubstr("not initialized"));
}

TEST_F(HandlerNullTest, HandleShowVariables_NullManager_ReturnsError) {
  auto result = HandleShowVariables(nullptr);
  ASSERT_FALSE(result.has_value());
  EXPECT_THAT(result.error().message(), HasSubstr("not initialized"));
}
