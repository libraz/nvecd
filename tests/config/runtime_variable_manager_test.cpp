/**
 * @file runtime_variable_manager_test.cpp
 * @brief Unit tests for RuntimeVariableManager
 */

#include "config/runtime_variable_manager.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "cache/similarity_cache_controller.h"
#include "config/config_help.h"
#include "utils/error.h"

using namespace nvecd::config;

/**
 * @brief Helper to create a default Config for testing
 */
static Config MakeDefaultConfig() {
  Config config;
  config.logging.level = "info";
  config.logging.json = true;
  config.logging.file = "/var/log/nvecd.log";
  config.cache.enabled = true;
  config.cache.min_query_cost_ms = 10.0;
  config.cache.ttl_sec = 3600;
  config.cache.max_memory_bytes = 32 * 1024 * 1024;
  config.cache.compression_enabled = true;
  config.cache.eviction_batch_size = 10;
  config.api.tcp.bind = "127.0.0.1";
  config.api.tcp.port = 11017;
  config.api.http.enabled = false;
  config.api.http.bind = "0.0.0.0";
  config.api.http.port = 8080;
  config.events.context_buffer_size = 50;
  config.vectors.index_presize_dimension = 768;
  config.vectors.distance_metric = "cosine";
  config.similarity.fusion_vector_weight = 0.6;
  config.snapshot.dir = "/tmp/snapshots";
  config.perf.thread_pool_size = 8;
  return config;
}

static std::unique_ptr<nvecd::cache::SimilarityCacheController> AttachCacheController(
    RuntimeVariableManager& manager, const Config& config, std::atomic<nvecd::cache::SimilarityCache*>& publication) {
  auto controller = std::make_unique<nvecd::cache::SimilarityCacheController>(
      config.cache.max_memory_bytes, config.cache.min_query_cost_ms, config.cache.ttl_sec,
      config.cache.compression_enabled, static_cast<size_t>(config.cache.eviction_batch_size), config.cache.enabled,
      &publication);
  manager.SetCacheController(controller.get());
  return controller;
}

// ============================================================================
// Factory: Create()
// ============================================================================

TEST(RuntimeVariableManagerTest, Create_ReturnsValidManager) {
  Config config = MakeDefaultConfig();
  auto result = RuntimeVariableManager::Create(config);
  ASSERT_TRUE(result) << "Create() failed: " << result.error().message();
  EXPECT_NE(*result, nullptr);
}

// ============================================================================
// GetVariable: known mutable variables
// ============================================================================

TEST(RuntimeVariableManagerTest, GetVariable_LoggingLevel) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("logging.level");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "info");
}

TEST(RuntimeVariableManagerTest, GetVariable_LoggingJson) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("logging.json");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "true");
}

TEST(RuntimeVariableManagerTest, GetVariable_CacheEnabled) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("cache.enabled");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "true");
}

TEST(RuntimeVariableManagerTest, GetVariable_CacheMinQueryCostMs) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("cache.min_query_cost_ms");
  ASSERT_TRUE(val) << val.error().message();
  // The shortest round-trippable spelling, the same one SET stores.
  EXPECT_EQ(*val, "10");
}

TEST(RuntimeVariableManagerTest, DoubleVariablesRoundTripBeforeAndAfterSet) {
  Config config = MakeDefaultConfig();
  config.events.decay_factor = 0.99;
  config.events.min_support = 0.0000005;
  auto manager = *RuntimeVariableManager::Create(config);

  auto alpha = manager->GetVariable("events.decay_factor");
  ASSERT_TRUE(alpha) << alpha.error().message();
  EXPECT_EQ(*alpha, "0.99");
  auto support = manager->GetVariable("events.min_support");
  ASSERT_TRUE(support) << support.error().message();
  EXPECT_EQ(std::stod(*support), 0.0000005);

  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);
  auto initial = manager->GetVariable("cache.min_query_cost_ms");
  ASSERT_TRUE(initial);
  ASSERT_TRUE(manager->SetVariable("cache.min_query_cost_ms", *initial));
  auto after = manager->GetVariable("cache.min_query_cost_ms");
  ASSERT_TRUE(after);
  EXPECT_EQ(*after, *initial);
}

TEST(RuntimeVariableManagerTest, GetVariable_CacheTtlSec) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("cache.ttl_sec");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "3600");
}

// ============================================================================
// GetVariable: immutable variables from base config
// ============================================================================

TEST(RuntimeVariableManagerTest, GetVariable_ImmutableApiTcpPort) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("api.tcp.port");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "11017");
}

TEST(RuntimeVariableManagerTest, GetVariable_ImmutableApiTcpEnabled) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  auto val = manager->GetVariable("api.tcp.enabled");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "true");

  config.api.tcp.enabled = false;
  config.api.http.enabled = true;
  auto disabled = (*RuntimeVariableManager::Create(config))->GetVariable("api.tcp.enabled");
  ASSERT_TRUE(disabled) << disabled.error().message();
  EXPECT_EQ(*disabled, "false");
}

TEST(RuntimeVariableManagerTest, GetVariable_ImmutableEventsRetractOnEvict) {
  Config config = MakeDefaultConfig();
  auto val = (*RuntimeVariableManager::Create(config))->GetVariable("events.retract_on_evict");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "false");

  config.events.retract_on_evict = true;
  auto manager = *RuntimeVariableManager::Create(config);
  auto enabled = manager->GetVariable("events.retract_on_evict");
  ASSERT_TRUE(enabled) << enabled.error().message();
  EXPECT_EQ(*enabled, "true");
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("events.retract_on_evict"));
  EXPECT_FALSE(manager->SetVariable("events.retract_on_evict", "false"));
}

TEST(RuntimeVariableManagerTest, GetVariable_ImmutableEventsSeedRecencyFloor) {
  Config config = MakeDefaultConfig();
  auto val = (*RuntimeVariableManager::Create(config))->GetVariable("events.seed_recency_floor");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(std::stod(*val), 1e-6);

  config.events.seed_recency_floor = 0.25;
  auto manager = *RuntimeVariableManager::Create(config);
  auto set = manager->GetVariable("events.seed_recency_floor");
  ASSERT_TRUE(set) << set.error().message();
  EXPECT_EQ(*set, "0.25");
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("events.seed_recency_floor"));
  EXPECT_FALSE(manager->SetVariable("events.seed_recency_floor", "0.5"));
}

TEST(RuntimeVariableManagerTest, GetVariable_ImmutableVectorsDimension) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("vectors.index_presize_dimension");
  ASSERT_TRUE(val) << val.error().message();
  EXPECT_EQ(*val, "768");
}

TEST(RuntimeVariableManagerTest, GetVariable_UsesSchemaPerformancePrefix) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto canonical = manager->GetVariable("performance.thread_pool_size");
  ASSERT_TRUE(canonical) << canonical.error().message();
  EXPECT_EQ(*canonical, "8");
}

TEST(RuntimeVariableManagerTest, GetVariable_KnownEmptyAndSensitiveValuesAreHandledSafely) {
  Config config = MakeDefaultConfig();
  config.api.unix_socket.path.clear();
  config.network.allow_cidrs = {"127.0.0.0/8", "10.0.0.0/8"};
  config.security.requirepass = "not-exposed";
  config.wal.enabled = true;
  auto manager = *RuntimeVariableManager::Create(config);

  auto socket_path = manager->GetVariable("api.unix_socket.path");
  ASSERT_TRUE(socket_path) << socket_path.error().message();
  EXPECT_TRUE(socket_path->empty());

  EXPECT_EQ(*manager->GetVariable("network.allow_cidrs"), "127.0.0.0/8,10.0.0.0/8");
  EXPECT_EQ(*manager->GetVariable("security.requirepass"), "***");
  EXPECT_EQ(*manager->GetVariable("wal.enabled"), "true");
}

TEST(RuntimeVariableManagerTest, GetVariable_MonitoringAllowCidrsIsImmutableAndJoinedLikeAllowCidrs) {
  Config config = MakeDefaultConfig();
  auto defaulted = *RuntimeVariableManager::Create(config);
  auto empty = defaulted->GetVariable("network.monitoring_allow_cidrs");
  ASSERT_TRUE(empty) << empty.error().message();
  EXPECT_TRUE(empty->empty());

  config.network.monitoring_allow_cidrs = {"127.0.0.0/8", "10.0.0.0/8"};
  auto manager = *RuntimeVariableManager::Create(config);
  EXPECT_EQ(*manager->GetVariable("network.monitoring_allow_cidrs"), "127.0.0.0/8,10.0.0.0/8");

  EXPECT_FALSE(RuntimeVariableManager::IsMutable("network.allow_cidrs"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("network.monitoring_allow_cidrs"));
  EXPECT_FALSE(manager->SetVariable("network.monitoring_allow_cidrs", "10.0.0.0/8"));
}

// ============================================================================
// GetVariable: unknown variable fails
// ============================================================================

TEST(RuntimeVariableManagerTest, GetVariable_UnknownVariable_ReturnsError) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto val = manager->GetVariable("nonexistent.variable");
  ASSERT_FALSE(val);
  EXPECT_EQ(val.error().code(), nvecd::utils::ErrorCode::kNotFound);
  EXPECT_EQ(val.error().message(), "Unknown variable: nonexistent.variable");
}

// ============================================================================
// SetVariable: mutable variables succeed
// ============================================================================

TEST(RuntimeVariableManagerTest, SetVariable_LoggingLevel_Debug) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("logging.level", "debug");
  ASSERT_TRUE(result) << result.error().message();

  auto val = manager->GetVariable("logging.level");
  ASSERT_TRUE(val);
  EXPECT_EQ(*val, "debug");
}

TEST(RuntimeVariableManagerTest, SetVariable_LoggingLevel_AllLevels) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  for (const auto& level : {"trace", "debug", "info", "warn", "error"}) {
    auto result = manager->SetVariable("logging.level", level);
    ASSERT_TRUE(result) << "Failed for level '" << level << "': " << result.error().message();

    auto val = manager->GetVariable("logging.level");
    ASSERT_TRUE(val);
    EXPECT_EQ(*val, level);
  }
}

TEST(RuntimeVariableManagerTest, SetVariable_LoggingLevel_InvalidValue_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("logging.level", "verbose");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheEnabled_Toggle) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);

  // Disable cache
  auto result = manager->SetVariable("cache.enabled", "false");
  ASSERT_TRUE(result) << result.error().message();
  EXPECT_FALSE(controller->IsEnabled());
  EXPECT_EQ(publication.load(), nullptr);

  auto val = manager->GetVariable("cache.enabled");
  ASSERT_TRUE(val);
  EXPECT_EQ(*val, "false");

  // Re-enable cache
  result = manager->SetVariable("cache.enabled", "true");
  ASSERT_TRUE(result) << result.error().message();
  EXPECT_TRUE(controller->IsEnabled());
  EXPECT_EQ(publication.load(), &controller->Cache());

  val = manager->GetVariable("cache.enabled");
  ASSERT_TRUE(val);
  EXPECT_EQ(*val, "true");
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheEnabled_InvalidValue_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("cache.enabled", "maybe");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheTtlSec) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);

  auto result = manager->SetVariable("cache.ttl_sec", "7200");
  ASSERT_TRUE(result) << result.error().message();

  auto val = manager->GetVariable("cache.ttl_sec");
  ASSERT_TRUE(val);
  EXPECT_EQ(*val, "7200");
  EXPECT_EQ(controller->Cache().GetTtl(), 7200);
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheTtlSec_Negative_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("cache.ttl_sec", "-1");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheTtlSec_InvalidInt_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("cache.ttl_sec", "abc");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheMinQueryCostMs) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);

  auto result = manager->SetVariable("cache.min_query_cost_ms", "5.5");
  ASSERT_TRUE(result) << result.error().message();

  auto val = manager->GetVariable("cache.min_query_cost_ms");
  ASSERT_TRUE(val);
  EXPECT_EQ(*val, "5.5");
  EXPECT_DOUBLE_EQ(controller->Cache().GetMinQueryCost(), 5.5);
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheMinQueryCostMs_Negative_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("cache.min_query_cost_ms", "-1.0");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_CacheMinQueryCostMs_NonFinite_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  EXPECT_FALSE(manager->SetVariable("cache.min_query_cost_ms", "nan"));
  EXPECT_FALSE(manager->SetVariable("cache.min_query_cost_ms", "inf"));
}

TEST(RuntimeVariableManagerTest, SetVariable_LoggingJson_Toggle) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("logging.json", "false");
  ASSERT_TRUE(result) << result.error().message();

  auto val = manager->GetVariable("logging.json");
  ASSERT_TRUE(val);
  EXPECT_EQ(*val, "false");
}

TEST(RuntimeVariableManagerTest, SetVariable_CanonicalizesAcceptedValueAliases) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);

  ASSERT_TRUE(manager->SetVariable("cache.enabled", "on"));
  EXPECT_EQ(*manager->GetVariable("cache.enabled"), "true");

  ASSERT_TRUE(manager->SetVariable("logging.json", "0"));
  EXPECT_EQ(*manager->GetVariable("logging.json"), "false");

  // The same boolean words the config file accepts.
  ASSERT_TRUE(manager->SetVariable("logging.json", "Yes"));
  EXPECT_EQ(*manager->GetVariable("logging.json"), "true");
  ASSERT_TRUE(manager->SetVariable("logging.json", "OFF"));
  EXPECT_EQ(*manager->GetVariable("logging.json"), "false");

  ASSERT_TRUE(manager->SetVariable("cache.min_query_cost_ms", "5.5000"));
  EXPECT_EQ(*manager->GetVariable("cache.min_query_cost_ms"), "5.5");
}

// ============================================================================
// SetVariable: immutable variables fail
// ============================================================================

TEST(RuntimeVariableManagerTest, SetVariable_ImmutableApiTcpPort_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("api.tcp.port", "9999");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_ImmutableVectorsDimension_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("vectors.index_presize_dimension", "512");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_ImmutableCacheMaxMemory_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("cache.max_memory_mb", "1024");
  EXPECT_FALSE(result);
}

TEST(RuntimeVariableManagerTest, SetVariable_ImmutableSnapshotDir_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("snapshot.dir", "/new/path");
  EXPECT_FALSE(result);
}

// ============================================================================
// SetVariable: refusal texts
// ============================================================================

TEST(RuntimeVariableManagerTest, SetVariable_RefusalsNameTheVariableTheValueAndTheAcceptedSet) {
  struct Row {
    const char* name;
    const char* value;
    const char* message;
  };
  const Row rows[] = {
      {"cache.ttl_sec", "abc", "Invalid cache.ttl_sec: abc (must be 0 or greater)"},
      {"cache.ttl_sec", "-1", "Invalid cache.ttl_sec: -1 (must be 0 or greater)"},
      {"cache.min_query_cost_ms", "-1", "Invalid cache.min_query_cost_ms: -1 (must be 0 or greater)"},
      {"cache.min_query_cost_ms", "fast", "Invalid cache.min_query_cost_ms: fast (must be 0 or greater)"},
      {"memory.limit_mb", "x", "Invalid memory.limit_mb: x (must be 0 to 16777216)"},
      {"memory.limit_mb", "16777217", "Invalid memory.limit_mb: 16777217 (must be 0 to 16777216)"},
      {"replication.wal_retain_mb", "1048577", "Invalid replication.wal_retain_mb: 1048577 (must be 0 to 1048576)"},
      {"replication.max_lag_mb", "-1", "Invalid replication.max_lag_mb: -1 (must be 0 to 1048576)"},
      {"cache.enabled", "maybe", "Invalid cache.enabled value: maybe (must be true, false, on, off, yes, no, 1 or 0)"},
      {"logging.json", "2", "Invalid logging.json value: 2 (must be true, false, on, off, yes, no, 1 or 0)"},
      {"logging.level", "verbose", "Invalid logging.level value: verbose (must be trace, debug, info, warn or error)"},
  };
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  for (const Row& row : rows) {
    SCOPED_TRACE(std::string(row.name) + "=" + row.value);
    auto result = manager->SetVariable(row.name, row.value);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
    EXPECT_EQ(result.error().message(), row.message);
  }
}

TEST(RuntimeVariableManagerTest, CacheControllerRefusalsUseTheSameTexts) {
  Config config = MakeDefaultConfig();
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto manager = *RuntimeVariableManager::Create(config);
  auto controller = AttachCacheController(*manager, config, publication);

  auto ttl = controller->SetTtl(-1);
  ASSERT_FALSE(ttl);
  EXPECT_EQ(ttl.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
  EXPECT_EQ(ttl.error().message(), "Invalid cache.ttl_sec: -1 (must be 0 or greater)");

  auto cost = controller->SetMinQueryCost(-1.0);
  ASSERT_FALSE(cost);
  EXPECT_EQ(cost.error().message(), "Invalid cache.min_query_cost_ms: -1 (must be 0 or greater)");

  auto not_a_number = controller->SetMinQueryCost(std::numeric_limits<double>::quiet_NaN());
  ASSERT_FALSE(not_a_number);
  EXPECT_EQ(not_a_number.error().message(), "Invalid cache.min_query_cost_ms: nan (must be 0 or greater)");
}

TEST(RuntimeVariableManagerTest, SetVariable_BooleanWordsIgnoreCase) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  for (const auto& [word, expected] :
       {std::pair<const char*, const char*>{"TRUE", "true"}, {"Off", "false"}, {"yes", "true"}, {"0", "false"}}) {
    auto result = manager->SetVariable("logging.json", word);
    ASSERT_TRUE(result) << word << ": " << result.error().message();
    auto val = manager->GetVariable("logging.json");
    ASSERT_TRUE(val);
    EXPECT_EQ(*val, expected) << word;
  }
}

// ============================================================================
// SetVariable: unknown variables fail
// ============================================================================

TEST(RuntimeVariableManagerTest, SetVariable_UnknownVariable_Fails) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("nonexistent.variable", "value");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kNotFound);
  EXPECT_EQ(result.error().message(), "Unknown variable: nonexistent.variable");
}

TEST(RuntimeVariableManagerTest, SetVariable_ImmutableVariable_IsInvalidArgumentNotNotFound) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto result = manager->SetVariable("api.tcp.port", "9999");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kInvalidArgument);
}

// ============================================================================
// IsMutable
// ============================================================================

TEST(RuntimeVariableManagerTest, IsMutable_MutableVariables) {
  EXPECT_TRUE(RuntimeVariableManager::IsMutable("logging.level"));
  EXPECT_TRUE(RuntimeVariableManager::IsMutable("logging.json"));
  EXPECT_TRUE(RuntimeVariableManager::IsMutable("cache.enabled"));
  EXPECT_TRUE(RuntimeVariableManager::IsMutable("cache.min_query_cost_ms"));
  EXPECT_TRUE(RuntimeVariableManager::IsMutable("cache.ttl_sec"));
}

TEST(RuntimeVariableManagerTest, IsMutable_ImmutableVariables) {
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("api.tcp.port"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("api.tcp.bind"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("api.tcp.enabled"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("vectors.index_presize_dimension"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("cache.max_memory_mb"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("snapshot.dir"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("snapshot.mode"));
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("performance.thread_pool_size"));
}

TEST(RuntimeVariableManagerTest, IsMutable_UnknownVariable) {
  EXPECT_FALSE(RuntimeVariableManager::IsMutable("nonexistent.variable"));
}

namespace {

const std::vector<std::pair<std::string, std::string>>& RenamedVariables() {
  static const std::vector<std::pair<std::string, std::string>> kRenamed = {
      {"api.tcp.enable", "api.tcp.enabled"},
      {"api.http.enable", "api.http.enabled"},
      {"api.http.enable_cors", "api.http.cors_enabled"},
      {"api.rate_limiting.enable", "api.rate_limiting.enabled"},
      {"replication.listen.enable", "replication.listen.enabled"},
      {"cache.ttl_seconds", "cache.ttl_sec"},
      {"vectors.default_dimension", "vectors.index_presize_dimension"},
      {"similarity.fusion_alpha", "similarity.fusion_vector_weight"},
      {"similarity.fusion_beta", "similarity.fusion_event_weight"},
      {"similarity.adaptive_min_alpha", "similarity.adaptive_min_vector_weight"},
      {"similarity.adaptive_max_alpha", "similarity.adaptive_max_vector_weight"},
      {"events.decay_alpha", "events.decay_factor"},
      {"events.ctx_buffer_size", "events.context_buffer_size"},
      {"wal.max_file_size", "wal.max_file_size_bytes"},
      {"performance.max_query_length", "performance.max_query_bytes"},
      {"performance.recv_buffer_size", "performance.recv_buffer_bytes"},
      {"performance.send_buffer_size", "performance.send_buffer_bytes"},
  };
  return kRenamed;
}

}  // namespace

TEST(RuntimeVariableManagerTest, RenamedVariables_OldNamesAreUnknownAndNewNamesWork) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  const auto all = manager->GetAllVariables();

  for (const auto& [old_name, new_name] : RenamedVariables()) {
    SCOPED_TRACE(old_name);
    const std::string expected = "Unknown variable: " + old_name;

    auto got = manager->GetVariable(old_name);
    ASSERT_FALSE(got);
    EXPECT_EQ(got.error().code(), nvecd::utils::ErrorCode::kNotFound);
    EXPECT_EQ(got.error().message(), expected);

    auto set = manager->SetVariable(old_name, "1");
    ASSERT_FALSE(set);
    EXPECT_EQ(set.error().code(), nvecd::utils::ErrorCode::kNotFound);
    EXPECT_EQ(set.error().message(), expected);

    EXPECT_FALSE(RuntimeVariableManager::IsMutable(old_name));
    EXPECT_EQ(all.count(old_name), 0U);

    auto current = manager->GetVariable(new_name);
    ASSERT_TRUE(current) << new_name << ": " << current.error().message();
    EXPECT_EQ(all.count(new_name), 1U) << new_name;
  }
}

TEST(RuntimeVariableManagerTest, RenamedVariables_IvfEnabledIsUnknown) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto got = manager->GetVariable("similarity.ivf_enabled");
  ASSERT_FALSE(got);
  EXPECT_EQ(got.error().message(), "Unknown variable: similarity.ivf_enabled");
  EXPECT_FALSE(manager->SetVariable("similarity.ivf_enabled", "true"));
  EXPECT_EQ(manager->GetAllVariables().count("similarity.ivf_enabled"), 0U);
}

TEST(RuntimeVariableManagerTest, PerfPrefixIsAnUnknownVariable) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  const auto got = manager->GetVariable("perf.max_connections");
  ASSERT_FALSE(got);
  EXPECT_EQ(got.error().code(), nvecd::utils::ErrorCode::kNotFound);
  EXPECT_EQ(got.error().message(), "Unknown variable: perf.max_connections");

  const auto set = manager->SetVariable("perf.max_connections", "1");
  ASSERT_FALSE(set);
  EXPECT_EQ(set.error().code(), nvecd::utils::ErrorCode::kNotFound);
  EXPECT_EQ(set.error().message(), "Unknown variable: perf.max_connections");

  EXPECT_FALSE(RuntimeVariableManager::IsMutable("perf.max_connections"));
  EXPECT_TRUE(manager->GetAllVariables("perf.%").empty());
  EXPECT_TRUE(manager->GetAllVariables("perf.").empty());
  EXPECT_EQ(manager->GetAllVariables().count("perf.max_connections"), 0U);
}

// ============================================================================
// GetAllVariables
// ============================================================================

TEST(RuntimeVariableManagerTest, GetAllVariables_ReturnsAllKnownVariables) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto all_vars = manager->GetAllVariables();
  // Should contain both mutable and immutable variables
  EXPECT_FALSE(all_vars.empty());

  // Check a few known variables are present
  EXPECT_NE(all_vars.find("logging.level"), all_vars.end());
  EXPECT_NE(all_vars.find("cache.enabled"), all_vars.end());
  EXPECT_NE(all_vars.find("api.tcp.port"), all_vars.end());
  EXPECT_NE(all_vars.find("vectors.index_presize_dimension"), all_vars.end());
  EXPECT_NE(all_vars.find("performance.thread_pool_size"), all_vars.end());
  EXPECT_EQ(all_vars.find("perf.thread_pool_size"), all_vars.end());
  EXPECT_NE(all_vars.find("wal.include_vectors"), all_vars.end());
}

/**
 * @brief Every declared variable has a resolver
 *
 * The mutability table and the value resolver are two independent lists of the
 * same names. A name present in the first and missing from the second answers
 * CONFIG GET with an empty string and a success status, which the caller cannot
 * tell apart from a variable that is genuinely unset.
 */
TEST(RuntimeVariableManagerTest, GetAllVariables_EveryDeclaredVariableResolves) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto all_vars = manager->GetAllVariables();
  ASSERT_FALSE(all_vars.empty());

  for (const auto& [name, info] : all_vars) {
    auto value = manager->GetVariable(name);
    ASSERT_TRUE(value) << "declared variable has no resolver: " << name << " (" << value.error().message() << ")";
    EXPECT_EQ(*value, info.value) << "CONFIG GET and SHOW VARIABLES disagree for " << name;
  }
}

namespace {

/// Every field behind a declared variable, set away from its default.
Config MakeGoldenConfig() {
  Config config;
  config.logging.level = "warn";
  config.logging.json = false;
  config.logging.file = "/var/log/nvecd/golden.log";
  config.cache.enabled = false;
  config.cache.max_memory_bytes = 48 * 1024 * 1024;
  config.cache.min_query_cost_ms = 10.0;
  config.cache.ttl_sec = 900;
  config.cache.compression_enabled = false;
  config.cache.eviction_batch_size = 17;
  config.api.tcp.enabled = false;
  config.api.tcp.bind = "10.0.0.1";
  config.api.tcp.port = 21017;
  config.api.http.enabled = true;
  config.api.http.bind = "10.0.0.2";
  config.api.http.port = 18080;
  config.api.http.cors_enabled = true;
  config.api.http.cors_allow_origin = "https://example.test";
  config.api.http.timeout_sec = 45;
  config.api.unix_socket.path = "/run/nvecd/golden.sock";
  config.api.rate_limiting.enabled = true;
  config.api.rate_limiting.capacity = 250;
  config.api.rate_limiting.refill_rate = 7;
  config.api.rate_limiting.max_clients = 4321;
  config.events.context_buffer_size = 64;
  config.events.max_contexts = 5000;
  config.events.retract_on_evict = true;
  config.events.max_neighbors_per_item = 300;
  config.events.min_support = 0.25;
  config.events.decay_interval_sec = 7200;
  config.events.decay_factor = 0.99;
  config.events.dedup_window_sec = 30;
  config.events.dedup_cache_size = 2048;
  config.events.temporal_cooccurrence = true;
  config.events.temporal_half_life_sec = 86400.0;
  config.events.seed_recency_floor = 1e-6;
  config.events.negative_signals = true;
  config.events.negative_weight = 0.35;
  config.vectors.index_presize_dimension = 384;
  config.vectors.distance_metric = "l2";
  config.similarity.default_top_k = 15;
  config.similarity.max_top_k = 500;
  config.similarity.fusion_vector_weight = 0.6;
  config.similarity.fusion_event_weight = 0.4;
  config.similarity.sample_size = 1000;
  config.similarity.adaptive_fusion = true;
  config.similarity.adaptive_min_vector_weight = 0.125;
  config.similarity.adaptive_max_vector_weight = 0.75;
  config.similarity.adaptive_maturity_threshold = 40;
  config.similarity.index_type = "hnsw";
  config.similarity.ivf_nlist = 512;
  config.similarity.ivf_nprobe = 12;
  config.similarity.ivf_train_threshold = 20000;
  config.similarity.ivf_seal_threshold = 200000;
  config.similarity.hnsw_m = 24;
  config.similarity.hnsw_ef_construction = 320;
  config.similarity.hnsw_ef_search = 72;
  config.similarity.hnsw_max_elements = 500000;
  config.snapshot.dir = "/srv/nvecd/snapshots";
  config.snapshot.default_filename = "golden.dmp";
  config.snapshot.interval_sec = 600;
  config.snapshot.retain = 5;
  config.snapshot.mode = "lock";
  config.perf.thread_pool_size = 6;
  config.perf.max_connections = 2000;
  config.perf.max_connections_per_ip = 25;
  config.perf.connection_timeout_sec = 120;
  config.perf.recv_buffer_bytes = 262144;
  config.perf.send_buffer_bytes = 131072;
  config.perf.max_query_bytes = 65536;
  config.perf.shutdown_timeout_ms = 4500;
  config.perf.reactor_max_total_buffered_bytes = 134217728;
  config.network.allow_cidrs = {"10.0.0.0/8", "192.168.0.0/16"};
  config.network.monitoring_allow_cidrs = {"127.0.0.1/32"};
  config.security.requirepass = "golden-secret";
  config.wal.enabled = true;
  config.wal.dir = "/srv/nvecd/wal";
  config.wal.max_file_size_bytes = 268435456;
  config.wal.sync_on_write = true;
  config.wal.sync_interval_ms = 250;
  config.wal.include_vectors = false;
  config.replication.listen.enabled = true;
  config.replication.listen.bind = "10.0.0.3";
  config.replication.listen.port = 12017;
  config.replication.password = "replica-secret";
  config.replication.timeout_ms = 9000;
  config.replication.wal_retain_mb = 128;
  config.replication.max_lag_mb = 256;
  config.replication.initial_role = "replica";
  config.memory.limit_mb = 1536;
  return config;
}

/// The exact text SHOW VARIABLES and CONFIG GET give for MakeGoldenConfig().
const std::map<std::string, std::string>& GoldenVariables() {
  static const std::map<std::string, std::string> kGolden = {
      {"api.http.bind", "10.0.0.2"},
      {"api.http.cors_allow_origin", "https://example.test"},
      {"api.http.cors_enabled", "true"},
      {"api.http.enabled", "true"},
      {"api.http.port", "18080"},
      {"api.http.timeout_sec", "45"},
      {"api.rate_limiting.capacity", "250"},
      {"api.rate_limiting.enabled", "true"},
      {"api.rate_limiting.max_clients", "4321"},
      {"api.rate_limiting.refill_rate", "7"},
      {"api.tcp.bind", "10.0.0.1"},
      {"api.tcp.enabled", "false"},
      {"api.tcp.port", "21017"},
      {"api.unix_socket.path", "/run/nvecd/golden.sock"},
      {"cache.compression_enabled", "false"},
      {"cache.enabled", "false"},
      {"cache.eviction_batch_size", "17"},
      {"cache.max_memory_mb", "48"},
      {"cache.min_query_cost_ms", "10"},
      {"cache.ttl_sec", "900"},
      {"events.context_buffer_size", "64"},
      {"events.decay_factor", "0.99"},
      {"events.decay_interval_sec", "7200"},
      {"events.dedup_cache_size", "2048"},
      {"events.dedup_window_sec", "30"},
      {"events.max_contexts", "5000"},
      {"events.max_neighbors_per_item", "300"},
      {"events.min_support", "0.25"},
      {"events.negative_signals", "true"},
      {"events.negative_weight", "0.35"},
      {"events.retract_on_evict", "true"},
      {"events.seed_recency_floor", "1e-06"},
      {"events.temporal_cooccurrence", "true"},
      {"events.temporal_half_life_sec", "86400"},
      {"logging.file", "/var/log/nvecd/golden.log"},
      {"logging.json", "false"},
      {"logging.level", "warn"},
      {"memory.limit_mb", "1536"},
      {"network.allow_cidrs", "10.0.0.0/8,192.168.0.0/16"},
      {"network.monitoring_allow_cidrs", "127.0.0.1/32"},
      {"performance.connection_timeout_sec", "120"},
      {"performance.max_connections", "2000"},
      {"performance.max_connections_per_ip", "25"},
      {"performance.max_query_bytes", "65536"},
      {"performance.reactor_max_total_buffered_bytes", "134217728"},
      {"performance.recv_buffer_bytes", "262144"},
      {"performance.send_buffer_bytes", "131072"},
      {"performance.shutdown_timeout_ms", "4500"},
      {"performance.thread_pool_size", "6"},
      {"replication.initial_role", "replica"},
      {"replication.listen.bind", "10.0.0.3"},
      {"replication.listen.enabled", "true"},
      {"replication.listen.port", "12017"},
      {"replication.max_lag_mb", "256"},
      {"replication.password", "***"},
      {"replication.timeout_ms", "9000"},
      {"replication.wal_retain_mb", "128"},
      {"security.requirepass", "***"},
      {"similarity.adaptive_fusion", "true"},
      {"similarity.adaptive_maturity_threshold", "40"},
      {"similarity.adaptive_max_vector_weight", "0.75"},
      {"similarity.adaptive_min_vector_weight", "0.125"},
      {"similarity.default_top_k", "15"},
      {"similarity.fusion_event_weight", "0.4"},
      {"similarity.fusion_vector_weight", "0.6"},
      {"similarity.hnsw_ef_construction", "320"},
      {"similarity.hnsw_ef_search", "72"},
      {"similarity.hnsw_m", "24"},
      {"similarity.hnsw_max_elements", "500000"},
      {"similarity.index_type", "hnsw"},
      {"similarity.ivf_nlist", "512"},
      {"similarity.ivf_nprobe", "12"},
      {"similarity.ivf_seal_threshold", "200000"},
      {"similarity.ivf_train_threshold", "20000"},
      {"similarity.max_top_k", "500"},
      {"similarity.sample_size", "1000"},
      {"snapshot.default_filename", "golden.dmp"},
      {"snapshot.dir", "/srv/nvecd/snapshots"},
      {"snapshot.interval_sec", "600"},
      {"snapshot.mode", "lock"},
      {"snapshot.retain", "5"},
      {"vectors.distance_metric", "l2"},
      {"vectors.index_presize_dimension", "384"},
      {"wal.dir", "/srv/nvecd/wal"},
      {"wal.enabled", "true"},
      {"wal.include_vectors", "false"},
      {"wal.max_file_size_bytes", "268435456"},
      {"wal.sync_interval_ms", "250"},
      {"wal.sync_on_write", "true"},
  };
  return kGolden;
}

void ExpectVariablesEqual(const RuntimeVariableManager& manager, const std::map<std::string, std::string>& expected) {
  const auto all_vars = manager.GetAllVariables();
  std::map<std::string, std::string> shown;
  for (const auto& [name, info] : all_vars) {
    shown.emplace(name, info.value);
  }
  EXPECT_EQ(shown, expected);
  for (const auto& [name, value] : expected) {
    auto got = manager.GetVariable(name);
    ASSERT_TRUE(got) << name << ": " << got.error().message();
    EXPECT_EQ(*got, value) << name;
  }
}

}  // namespace

TEST(RuntimeVariableManagerTest, GetAllVariables_GoldenTextForEveryVariable) {
  auto manager = *RuntimeVariableManager::Create(MakeGoldenConfig());
  ExpectVariablesEqual(*manager, GoldenVariables());
}

TEST(RuntimeVariableManagerTest, GetAllVariables_GoldenTextForEmptyStringsSecretsAndLists) {
  Config config = MakeGoldenConfig();
  config.logging.file.clear();
  config.api.http.cors_allow_origin.clear();
  config.api.unix_socket.path.clear();
  config.network.allow_cidrs.clear();
  config.network.monitoring_allow_cidrs.clear();
  config.security.requirepass.clear();
  config.replication.password.clear();
  auto manager = *RuntimeVariableManager::Create(config);

  auto expected = GoldenVariables();
  for (const char* name : {"logging.file", "api.http.cors_allow_origin", "api.unix_socket.path", "network.allow_cidrs",
                           "network.monitoring_allow_cidrs", "security.requirepass", "replication.password"}) {
    expected.at(name) = "";
  }
  ExpectVariablesEqual(*manager, expected);
}

TEST(RuntimeVariableManagerTest, GetAllVariables_GoldenTextFollowsARuntimeSet) {
  auto manager = *RuntimeVariableManager::Create(MakeGoldenConfig());
  ASSERT_TRUE(manager->SetVariable("logging.level", "debug"));
  ASSERT_TRUE(manager->SetVariable("logging.json", "true"));

  auto expected = GoldenVariables();
  expected.at("logging.level") = "debug";
  expected.at("logging.json") = "true";
  ExpectVariablesEqual(*manager, expected);
}

/**
 * @brief Variables mask exactly the names CONFIG SHOW masks
 *
 * A new key the masking rule matches lands in the expected set here, so its
 * author has to confirm it is masked on every surface.
 */
TEST(RuntimeVariableManagerTest, GetAllVariables_EverySensitiveVariableIsMasked) {
  auto manager = *RuntimeVariableManager::Create(MakeGoldenConfig());

  std::set<std::string> sensitive;
  for (const auto& [name, info] : manager->GetAllVariables()) {
    if (!IsSensitiveField(name)) {
      continue;
    }
    sensitive.insert(name);
    EXPECT_EQ(info.value, "***") << "SHOW VARIABLES discloses " << name;
    auto value = manager->GetVariable(name);
    ASSERT_TRUE(value) << name;
    EXPECT_EQ(*value, "***") << "CONFIG GET discloses " << name;
  }
  EXPECT_EQ(sensitive, (std::set<std::string>{"replication.password", "security.requirepass"}));
}

TEST(RuntimeVariableManagerTest, GetAllVariables_MutabilityFlagCorrect) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto all_vars = manager->GetAllVariables();

  // Mutable variables should have mutable_ == true
  EXPECT_TRUE(all_vars.at("logging.level").mutable_);
  EXPECT_TRUE(all_vars.at("cache.enabled").mutable_);

  // Immutable variables should have mutable_ == false
  EXPECT_FALSE(all_vars.at("api.tcp.port").mutable_);
  EXPECT_FALSE(all_vars.at("vectors.index_presize_dimension").mutable_);
}

TEST(RuntimeVariableManagerTest, GetAllVariables_PrefixFilter_Logging) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto logging_vars = manager->GetAllVariables("logging");
  EXPECT_FALSE(logging_vars.empty());

  for (const auto& [name, info] : logging_vars) {
    EXPECT_EQ(name.find("logging"), 0U) << "Variable '" << name << "' does not start with 'logging'";
  }
}

TEST(RuntimeVariableManagerTest, GetAllVariables_PrefixFilter_Cache) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto cache_vars = manager->GetAllVariables("cache");
  EXPECT_FALSE(cache_vars.empty());

  for (const auto& [name, info] : cache_vars) {
    EXPECT_EQ(name.find("cache"), 0U) << "Variable '" << name << "' does not start with 'cache'";
  }
}

TEST(RuntimeVariableManagerTest, GetAllVariables_PrefixFilter_NoMatch) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto vars = manager->GetAllVariables("zzz_nonexistent");
  EXPECT_TRUE(vars.empty());
}

TEST(RuntimeVariableManagerTest, GetAllVariables_PerformancePrefixListsThePerformanceRows) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  const auto rows = manager->GetAllVariables("performance.");
  ASSERT_FALSE(rows.empty());
  for (const auto& [name, info] : rows) {
    EXPECT_EQ(name.rfind("performance.", 0), 0U) << name;
  }
}

TEST(RuntimeVariableManagerTest, GetVariable_IndexTypeReportsIvfFromFile) {
  std::ofstream("rvm_ivf_test_config.yaml") << "similarity:\n  index_type: ivf\n";
  auto config = LoadConfig("rvm_ivf_test_config.yaml");
  std::remove("rvm_ivf_test_config.yaml");
  ASSERT_TRUE(config) << config.error().message();
  auto manager = *RuntimeVariableManager::Create(*config);

  EXPECT_EQ(*manager->GetVariable("similarity.index_type"), "ivf");
  EXPECT_EQ(manager->GetAllVariables("similarity.index_type").at("similarity.index_type").value, "ivf");
}

// ============================================================================
// SetVariable updates reflected in GetAllVariables
// ============================================================================

TEST(RuntimeVariableManagerTest, SetVariable_ReflectedInGetAllVariables) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);

  auto set_result = manager->SetVariable("logging.level", "debug");
  ASSERT_TRUE(set_result) << set_result.error().message();

  auto all_vars = manager->GetAllVariables();
  EXPECT_EQ(all_vars.at("logging.level").value, "debug");
}

// ============================================================================
// Cache controller integration
// ============================================================================

TEST(RuntimeVariableManagerTest, CacheControllerAppliesToggleAndPublication) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);

  auto result = manager->SetVariable("cache.enabled", "false");
  ASSERT_TRUE(result) << result.error().message();
  EXPECT_FALSE(controller->IsEnabled());
  EXPECT_EQ(publication.load(), nullptr);
}

TEST(RuntimeVariableManagerTest, StartupDisabledCacheCanBeTunedAndEnabledWithoutRecreation) {
  Config config = MakeDefaultConfig();
  config.cache.enabled = false;
  auto manager = *RuntimeVariableManager::Create(config);
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);

  EXPECT_FALSE(controller->IsEnabled());
  EXPECT_EQ(publication.load(), nullptr);
  auto* const retained_instance = &controller->Cache();

  ASSERT_TRUE(manager->SetVariable("cache.ttl_sec", "31"));
  ASSERT_TRUE(manager->SetVariable("cache.min_query_cost_ms", "3.75"));
  ASSERT_TRUE(manager->SetVariable("cache.enabled", "true"));

  EXPECT_TRUE(controller->IsEnabled());
  EXPECT_EQ(publication.load(), retained_instance);
  EXPECT_EQ(controller->Cache().GetTtl(), 31);
  EXPECT_DOUBLE_EQ(controller->Cache().GetMinQueryCost(), 3.75);
  EXPECT_EQ(*manager->GetVariable("cache.enabled"), "true");
}

TEST(RuntimeVariableManagerTest, CacheChangeKeepsIntrospectionAndEffectiveStateConsistent) {
  Config config = MakeDefaultConfig();
  auto manager = *RuntimeVariableManager::Create(config);
  std::atomic<nvecd::cache::SimilarityCache*> publication{nullptr};
  auto controller = AttachCacheController(*manager, config, publication);

  ASSERT_TRUE(manager->SetVariable("cache.enabled", "false"));
  EXPECT_EQ(*manager->GetVariable("cache.enabled"), "false");
  EXPECT_FALSE(controller->IsEnabled());

  ASSERT_TRUE(manager->SetVariable("cache.ttl_sec", "17"));
  ASSERT_TRUE(manager->SetVariable("cache.min_query_cost_ms", "2.25"));
  EXPECT_EQ(*manager->GetVariable("cache.ttl_sec"), "17");
  EXPECT_EQ(*manager->GetVariable("cache.min_query_cost_ms"), "2.25");
  EXPECT_EQ(controller->Cache().GetTtl(), 17);
  EXPECT_DOUBLE_EQ(controller->Cache().GetMinQueryCost(), 2.25);
}
