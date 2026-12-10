/**
 * @file config_test.cpp
 * @brief Unit tests for configuration parser
 */

#include "config/config.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../server/log_capture.h"
#include "config/config_help.h"
#include "utils/log_words.h"

using namespace nvecd::config;

/**
 * @brief Test loading valid configuration file
 */
TEST(ConfigTest, LoadValidConfig) {
  auto config_result = LoadConfig("test_config.yaml");
  ASSERT_TRUE(config_result) << "Failed to load config: " << config_result.error().message();
  Config config = *config_result;

  // Events config
  EXPECT_EQ(config.events.context_buffer_size, 100);
  EXPECT_EQ(config.events.decay_interval_sec, 1800);
  EXPECT_DOUBLE_EQ(config.events.decay_factor, 0.95);

  // Vectors config
  EXPECT_EQ(config.vectors.index_presize_dimension, 384);
  EXPECT_EQ(config.vectors.distance_metric, "dot");

  // Similarity config
  EXPECT_EQ(config.similarity.default_top_k, 50);
  EXPECT_EQ(config.similarity.max_top_k, 500);
  EXPECT_DOUBLE_EQ(config.similarity.fusion_vector_weight, 0.7);
  EXPECT_DOUBLE_EQ(config.similarity.fusion_event_weight, 0.3);

  // Snapshot config
  EXPECT_EQ(config.snapshot.dir, "/tmp/nvecd_test_snapshots");
  EXPECT_EQ(config.snapshot.default_filename, "test.nvec");
  EXPECT_EQ(config.snapshot.interval_sec, 600);
  EXPECT_EQ(config.snapshot.retain, 5);
  EXPECT_EQ(config.snapshot.mode, "fork");

  // Performance config
  EXPECT_EQ(config.perf.thread_pool_size, 4);
  EXPECT_EQ(config.perf.max_connections, 500);
  EXPECT_EQ(config.perf.connection_timeout_sec, 60);
  EXPECT_EQ(config.perf.reactor_max_total_buffered_bytes, 32 * 1024 * 1024);

  // API config
  EXPECT_EQ(config.api.tcp.bind, "127.0.0.1");
  EXPECT_EQ(config.api.tcp.port, 12345);
  EXPECT_TRUE(config.api.http.enabled);
  EXPECT_EQ(config.api.http.bind, "0.0.0.0");
  EXPECT_EQ(config.api.http.port, 9090);
  EXPECT_TRUE(config.api.http.cors_enabled);
  EXPECT_EQ(config.api.http.cors_allow_origin, "https://example.com");

  // Rate limiting
  EXPECT_TRUE(config.api.rate_limiting.enabled);
  EXPECT_EQ(config.api.rate_limiting.capacity, 50);
  EXPECT_EQ(config.api.rate_limiting.refill_rate, 5);
  EXPECT_EQ(config.api.rate_limiting.max_clients, 1000);

  // Network config
  ASSERT_EQ(config.network.allow_cidrs.size(), 2);
  EXPECT_EQ(config.network.allow_cidrs[0], "127.0.0.1/32");
  EXPECT_EQ(config.network.allow_cidrs[1], "192.168.1.0/24");

  // Logging config
  EXPECT_EQ(config.logging.level, "debug");
  EXPECT_FALSE(config.logging.json);
  EXPECT_EQ(config.logging.file, "/tmp/nvecd_test.log");

  // Cache config
  EXPECT_FALSE(config.cache.enabled);
  EXPECT_EQ(config.cache.max_memory_bytes, 16 * 1024 * 1024);  // 16 MB in bytes
  EXPECT_DOUBLE_EQ(config.cache.min_query_cost_ms, 5.0);
  EXPECT_EQ(config.cache.ttl_sec, 1800);
  EXPECT_FALSE(config.cache.compression_enabled);
  EXPECT_EQ(config.cache.eviction_batch_size, 5);
}

/**
 * @brief Test loading non-existent configuration file
 */
TEST(ConfigTest, LoadNonExistentFile) {
  auto config_result = LoadConfig("nonexistent_config.yaml");
  EXPECT_FALSE(config_result);
  EXPECT_EQ(config_result.error().code(), nvecd::utils::ErrorCode::kConfigFileNotFound);
}

/**
 * @brief Test configuration validation with invalid values
 */
TEST(ConfigTest, ValidateInvalidConfig) {
  Config config;

  // Invalid: context_buffer_size = 0
  config.events.context_buffer_size = 0;
  auto result = ValidateConfig(config);
  EXPECT_FALSE(result);
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  EXPECT_EQ(result.error().message(), "Invalid events.context_buffer_size: 0 (must be 1 or greater)");

  // Fix and test invalid decay_factor
  config.events.context_buffer_size = 50;
  config.events.decay_factor = 1.5;  // > 1.0
  result = ValidateConfig(config);
  EXPECT_FALSE(result);
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  EXPECT_EQ(result.error().message(), "Invalid events.decay_factor: 1.5 (must be 0 to 1)");

  // Fix and test invalid distance metric
  config.events.decay_factor = 0.99;
  config.vectors.distance_metric = "invalid_metric";
  result = ValidateConfig(config);
  EXPECT_FALSE(result);
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  EXPECT_EQ(result.error().message(),
            "Invalid vectors.distance_metric value: invalid_metric (must be cosine, dot or l2)");

  // Fix and test invalid port
  config.vectors.distance_metric = "cosine";
  config.api.tcp.port = 99999;  // > 65535
  result = ValidateConfig(config);
  EXPECT_FALSE(result);
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  EXPECT_EQ(result.error().message(), "Invalid api.tcp.port: 99999 (must be 1 to 65535)");
}

TEST(ConfigTest, ValidateConfigNamesEnumKeysWithTheirAcceptedValues) {
  Config config;
  config.similarity.index_type = "annoy";
  auto index = ValidateConfig(config);
  ASSERT_FALSE(index);
  EXPECT_EQ(index.error().message(), "Invalid similarity.index_type value: annoy (must be hnsw, ivf or flat)");

  config = Config{};
  config.snapshot.mode = "copy";
  auto mode = ValidateConfig(config);
  ASSERT_FALSE(mode);
  EXPECT_EQ(mode.error().message(), "Invalid snapshot.mode value: copy (must be fork or lock)");

  config = Config{};
  config.logging.level = "verbose";
  auto level = ValidateConfig(config);
  ASSERT_FALSE(level);
  EXPECT_EQ(level.error().message(),
            "Invalid logging.level value: verbose (must be trace, debug, info, warn or error)");

  config = Config{};
  config.replication.initial_role = "observer";
  auto role = ValidateConfig(config);
  ASSERT_FALSE(role);
  EXPECT_EQ(role.error().message(), "Invalid replication.initial_role value: observer (must be primary or replica)");
}

/**
 * @brief Test valid configuration passes validation
 */
TEST(ConfigTest, ValidateValidConfig) {
  Config config;
  // Use default values from config.h

  auto result = ValidateConfig(config);
  EXPECT_TRUE(result) << "Validation failed: " << result.error().message();
}

TEST(ConfigTest, ValidateConfigRejectsNonFiniteNumericValues) {
  Config config;
  config.events.decay_factor = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(ValidateConfig(config));

  config = Config{};
  config.cache.min_query_cost_ms = std::numeric_limits<double>::infinity();
  EXPECT_FALSE(ValidateConfig(config));
}

/**
 * @brief Test loading configuration with minimal settings
 */
TEST(ConfigTest, LoadMinimalConfig) {
  // Create minimal config file
  const char* minimal_config = R"(
events:
  context_buffer_size: 10

vectors:
  index_presize_dimension: 128
)";

  std::ofstream ofs("minimal_test_config.yaml");
  ofs << minimal_config;
  ofs.close();

  auto config_result = LoadConfig("minimal_test_config.yaml");
  ASSERT_TRUE(config_result) << "Failed to load minimal config: " << config_result.error().message();

  Config config = *config_result;
  // Check specified values
  EXPECT_EQ(config.events.context_buffer_size, 10);
  EXPECT_EQ(config.vectors.index_presize_dimension, 128);

  // Check defaults are used for unspecified values
  EXPECT_EQ(config.events.decay_interval_sec, defaults::kDecayIntervalSec);
  EXPECT_DOUBLE_EQ(config.events.decay_factor, defaults::kDecayFactor);
  EXPECT_EQ(config.similarity.default_top_k, defaults::kDefaultTopK);

  // Cleanup
  std::remove("minimal_test_config.yaml");
}

/**
 * @brief Test that all documented flagship-feature keys pass JSON Schema validation
 *
 * Regression for the schema/parser drift where adaptive fusion, temporal
 * co-occurrence, negative signals, index_type and HNSW/IVF tuning keys were
 * read by the parser and documented in the README, but absent from
 * config-schema.json whose sections use additionalProperties:false. A config
 * enabling any of those documented features was rejected at startup.
 */
TEST(ConfigTest, LoadFlagshipFeatureConfig) {
  const char* flagship_config = R"(
events:
  max_contexts: 1000
  max_neighbors_per_item: 25
  min_support: 3.5
  temporal_cooccurrence: true
  temporal_half_life_sec: 43200.0
  negative_signals: true
  negative_weight: 0.3

similarity:
  adaptive_fusion: true
  adaptive_min_vector_weight: 0.2
  adaptive_max_vector_weight: 0.9
  adaptive_maturity_threshold: 40
  index_type: hnsw
  hnsw_m: 32
  hnsw_ef_construction: 256
  hnsw_ef_search: 64
  hnsw_max_elements: 100000
  ivf_seal_threshold: 50000
)";

  std::ofstream ofs("flagship_test_config.yaml");
  ofs << flagship_config;
  ofs.close();

  auto config_result = LoadConfig("flagship_test_config.yaml");
  ASSERT_TRUE(config_result) << "Flagship config rejected by schema: " << config_result.error().message();

  Config config = *config_result;
  EXPECT_TRUE(config.events.temporal_cooccurrence);
  EXPECT_EQ(config.events.max_contexts, 1000U);
  EXPECT_EQ(config.events.max_neighbors_per_item, 25U);
  EXPECT_DOUBLE_EQ(config.events.min_support, 3.5);
  EXPECT_DOUBLE_EQ(config.events.temporal_half_life_sec, 43200.0);
  EXPECT_TRUE(config.events.negative_signals);
  EXPECT_DOUBLE_EQ(config.events.negative_weight, 0.3);
  EXPECT_TRUE(config.similarity.adaptive_fusion);
  EXPECT_DOUBLE_EQ(config.similarity.adaptive_min_vector_weight, 0.2);
  EXPECT_DOUBLE_EQ(config.similarity.adaptive_max_vector_weight, 0.9);
  EXPECT_EQ(config.similarity.adaptive_maturity_threshold, 40U);
  EXPECT_EQ(config.similarity.index_type, "hnsw");
  EXPECT_EQ(config.similarity.hnsw_m, 32U);
  EXPECT_EQ(config.similarity.hnsw_ef_construction, 256U);
  EXPECT_EQ(config.similarity.hnsw_ef_search, 64U);
  EXPECT_EQ(config.similarity.hnsw_max_elements, 100000U);
  EXPECT_EQ(config.similarity.ivf_seal_threshold, 50000U);

  std::remove("flagship_test_config.yaml");
}

TEST(ConfigTest, DisplayConfigIncludesEmptyAndSensitiveRuntimeVariables) {
  Config config;
  config.cache.max_memory_bytes = 32 * 1024 * 1024;
  config.api.unix_socket.path.clear();
  config.logging.file.clear();
  config.security.requirepass = "never-display-this";

  auto display = FormatConfigForDisplay(config);
  ASSERT_TRUE(display) << display.error().message();

  EXPECT_NE(display->find("max_memory_mb: 32"), std::string::npos);
  EXPECT_NE(display->find("unix_socket:"), std::string::npos);
  EXPECT_NE(display->find("path: \"\""), std::string::npos);
  EXPECT_NE(display->find("allow_cidrs:"), std::string::npos);
  EXPECT_NE(display->find("requirepass: \"***\""), std::string::npos);
  EXPECT_EQ(display->find("never-display-this"), std::string::npos);
}

/**
 * @brief Test that a number too large for its setting is reported as a value error
 *
 * A mistyped digit is not a syntax error. Reporting one as kConfigYamlError
 * sends the operator to audit indentation, so every integer key states the
 * range it accepts and a value outside it must come back in the configuration
 * band naming the key that was rejected.
 */
TEST(ConfigTest, OutOfRangeNumberNamesTheKeyInsteadOfReportingASyntaxError) {
  struct Case {
    const char* yaml;
    const char* key;
  };
  const Case cases[] = {
      {"cache:\n  max_memory_mb: 9999999999\n", "max_memory_mb"},
      {"cache:\n  ttl_sec: 4294967296\n", "ttl_sec"},
      {"similarity:\n  hnsw_ef_search: 99999999999\n", "hnsw_ef_search"},
      {"similarity:\n  sample_size: 5000000000\n", "sample_size"},
      {"wal:\n  sync_interval_ms: 4294967296\n", "sync_interval_ms"},
      {"wal:\n  max_file_size_bytes: 184467440737095516160\n", "max_file_size_bytes"},
  };

  for (const auto& test_case : cases) {
    std::ofstream ofs("out_of_range_test_config.yaml");
    ofs << test_case.yaml;
    ofs.close();

    auto config_result = LoadConfig("out_of_range_test_config.yaml");
    ASSERT_FALSE(config_result) << "accepted an out-of-range value for " << test_case.key;

    const auto code = static_cast<uint16_t>(config_result.error().code());
    EXPECT_GE(code, 1000) << test_case.key;
    EXPECT_LT(code, 2000) << test_case.key;
    EXPECT_NE(config_result.error().code(), nvecd::utils::ErrorCode::kConfigYamlError)
        << test_case.key << " was reported as a YAML syntax error: " << config_result.error().message();
    EXPECT_NE(config_result.error().message().find(test_case.key), std::string::npos)
        << "error does not name the rejected key: " << config_result.error().message();

    std::remove("out_of_range_test_config.yaml");
  }
}

/**
 * @brief A quoted scalar is a string by YAML semantics, whatever it looks like
 */
TEST(ConfigTest, QuotedNumericAndBooleanScalarsStayStrings) {
  std::ofstream ofs("quoted_scalar_test_config.yaml");
  ofs << "security:\n  requirepass: \"12345\"\nlogging:\n  level: 'info'\n";
  ofs.close();
  auto config_result = LoadConfig("quoted_scalar_test_config.yaml");
  ASSERT_TRUE(config_result) << config_result.error().message();
  EXPECT_EQ(config_result->security.requirepass, "12345");

  std::ofstream bool_ofs("quoted_scalar_test_config.yaml");
  bool_ofs << "security:\n  requirepass: 'true'\n";
  bool_ofs.close();
  auto bool_result = LoadConfig("quoted_scalar_test_config.yaml");
  ASSERT_TRUE(bool_result) << bool_result.error().message();
  EXPECT_EQ(bool_result->security.requirepass, "true");

  // A plain scalar is still typed: a bare number where a string is required fails.
  std::ofstream plain_ofs("quoted_scalar_test_config.yaml");
  plain_ofs << "security:\n  requirepass: 12345\n";
  plain_ofs.close();
  EXPECT_FALSE(LoadConfig("quoted_scalar_test_config.yaml"));
  std::remove("quoted_scalar_test_config.yaml");
}

/**
 * @brief An empty mapping is an empty section and an empty sequence an empty list
 */
TEST(ConfigTest, EmptyMappingAndSequenceLoadAsDefaults) {
  std::ofstream ofs("empty_collection_test_config.yaml");
  ofs << "events: {}\nvectors: {}\nnetwork:\n  monitoring_allow_cidrs: []\n";
  ofs.close();
  auto config_result = LoadConfig("empty_collection_test_config.yaml");
  ASSERT_TRUE(config_result) << config_result.error().message();
  EXPECT_EQ(config_result->events.context_buffer_size, defaults::kContextBufferSize);
  EXPECT_EQ(config_result->vectors.index_presize_dimension, defaults::kIndexPresizeDimension);
  EXPECT_TRUE(config_result->network.monitoring_allow_cidrs.empty());
  std::remove("empty_collection_test_config.yaml");
}

/**
 * @brief Validation diagnostics never claim a constraint the schema lacks
 */
TEST(ConfigTest, ValidationErrorDoesNotClaimRequiredFields) {
  std::ofstream ofs("invalid_type_test_config.yaml");
  ofs << "events:\n  context_buffer_size: not-a-number\n";
  ofs.close();
  auto config_result = LoadConfig("invalid_type_test_config.yaml");
  ASSERT_FALSE(config_result);
  EXPECT_EQ(config_result.error().message().find("Missing required"), std::string::npos)
      << config_result.error().message();
  std::remove("invalid_type_test_config.yaml");
}

/**
 * @brief decay_factor accepts exactly the domain ApplyDecay and WAL replay accept
 */
TEST(ConfigTest, DecayFactorDomainIsZeroToOneInclusive) {
  Config config;
  config.events.decay_factor = 0.0;
  EXPECT_TRUE(ValidateConfig(config)) << "0 clears the index and is documented as valid";
  config.events.decay_factor = 1.0;
  EXPECT_TRUE(ValidateConfig(config));
  for (const double invalid : {-0.01, 1.01, std::numeric_limits<double>::quiet_NaN()}) {
    config.events.decay_factor = invalid;
    EXPECT_FALSE(ValidateConfig(config)) << invalid;
  }
}

/**
 * @brief Test loading configuration with invalid YAML syntax
 */
TEST(ConfigTest, LoadInvalidYAML) {
  // Create invalid YAML file
  const char* invalid_yaml = R"(
events:
  context_buffer_size: [unclosed array
  decay_factor: 0.99
)";

  std::ofstream ofs("invalid_test_config.yaml");
  ofs << invalid_yaml;
  ofs.close();

  auto config_result = LoadConfig("invalid_test_config.yaml");
  EXPECT_FALSE(config_result);
  EXPECT_EQ(config_result.error().code(), nvecd::utils::ErrorCode::kConfigYamlError);

  // Cleanup
  std::remove("invalid_test_config.yaml");
}

/**
 * @brief Test configuration defaults
 */
TEST(ConfigTest, DefaultValues) {
  Config config;

  // Events defaults
  EXPECT_EQ(config.events.context_buffer_size, defaults::kContextBufferSize);
  EXPECT_EQ(config.events.decay_interval_sec, defaults::kDecayIntervalSec);
  EXPECT_DOUBLE_EQ(config.events.decay_factor, defaults::kDecayFactor);

  // Vectors defaults
  EXPECT_EQ(config.vectors.index_presize_dimension, defaults::kIndexPresizeDimension);
  EXPECT_EQ(config.vectors.distance_metric, defaults::kVectorsDistanceMetric);

  // Similarity defaults
  EXPECT_EQ(config.similarity.default_top_k, defaults::kDefaultTopK);
  EXPECT_EQ(config.similarity.max_top_k, defaults::kMaxTopK);
  EXPECT_DOUBLE_EQ(config.similarity.fusion_vector_weight, defaults::kFusionVectorWeight);
  EXPECT_DOUBLE_EQ(config.similarity.fusion_event_weight, defaults::kFusionEventWeight);

  // API defaults
  EXPECT_EQ(config.api.tcp.port, defaults::kTcpPort);
  EXPECT_EQ(config.api.http.port, defaults::kHttpPort);
  EXPECT_FALSE(config.api.http.enabled);

  // Performance defaults
  EXPECT_EQ(config.perf.thread_pool_size, defaults::kThreadPoolSize);
  EXPECT_EQ(config.perf.max_connections, defaults::kMaxConnections);
  EXPECT_EQ(config.perf.connection_timeout_sec, defaults::kConnectionTimeoutSec);
}

/**
 * @brief Test snapshot mode validation
 */
TEST(ConfigTest, ValidateSnapshotMode) {
  Config config;  // Defaults are valid

  // Valid modes
  config.snapshot.mode = "fork";
  EXPECT_TRUE(ValidateConfig(config));

  config.snapshot.mode = "lock";
  EXPECT_TRUE(ValidateConfig(config));

  // Invalid mode
  config.snapshot.mode = "invalid";
  auto result = ValidateConfig(config);
  EXPECT_FALSE(result);
  EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
}

TEST(ConfigTest, ValidateSnapshotDefaultFilenameExtension) {
  Config config;
  for (const char* name : {"", "nvecd.nvec", "backup.dmp"}) {
    config.snapshot.default_filename = name;
    EXPECT_TRUE(ValidateConfig(config)) << name;
  }
  for (const char* name : {"nvecd.snapshot", "backup.bak", "noext"}) {
    config.snapshot.default_filename = name;
    auto result = ValidateConfig(config);
    ASSERT_FALSE(result) << name;
    EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  }
}

/**
 * @brief Test snapshot mode default value
 */
TEST(ConfigTest, SnapshotModeDefault) {
  Config config;
  EXPECT_EQ(config.snapshot.mode, "fork");
}

/**
 * @brief A file with no sections loads as the all-defaults Config
 */
TEST(ConfigTest, EmptyAndCommentsOnlyFilesLoadDefaults) {
  for (const char* content : {"", "# every section commented out\n# events:\n#   context_buffer_size: 10\n"}) {
    std::ofstream("empty_test_config.yaml") << content;
    auto config_result = LoadConfig("empty_test_config.yaml");
    ASSERT_TRUE(config_result) << config_result.error().message();
    EXPECT_EQ(config_result->events.context_buffer_size, defaults::kContextBufferSize);
    EXPECT_EQ(config_result->api.tcp.port, defaults::kTcpPort);
    EXPECT_EQ(config_result->network.allow_cidrs, std::vector<std::string>{"127.0.0.1/32"});
  }
  std::remove("empty_test_config.yaml");
}

/**
 * @brief The file accepts the same boolean words runtime SET does
 */
TEST(ConfigTest, BooleanWordsInFileMatchRuntimeSet) {
  std::ofstream("bool_alias_test_config.yaml") << "logging:\n  json: on\ncache:\n  enabled: No\n";
  auto config_result = LoadConfig("bool_alias_test_config.yaml");
  ASSERT_TRUE(config_result) << config_result.error().message();
  EXPECT_TRUE(config_result->logging.json);
  EXPECT_FALSE(config_result->cache.enabled);
  std::remove("bool_alias_test_config.yaml");

  for (const char* word : {"true", "True", "TRUE", "yes", "Yes", "on", "ON"}) {
    EXPECT_TRUE(ParseBoolLiteral(word) == std::optional<bool>(true)) << word;
  }
  for (const char* word : {"false", "False", "no", "NO", "off", "Off"}) {
    EXPECT_TRUE(ParseBoolLiteral(word) == std::optional<bool>(false)) << word;
  }
  for (const char* word : {"tRUE", "1", "0", "y", ""}) {
    EXPECT_FALSE(ParseBoolLiteral(word).has_value()) << word;
  }
}

/**
 * @brief A schema failure is one line, so CONFIG VERIFY can carry it as one ERROR reply
 */
TEST(ConfigTest, SchemaValidationErrorIsOneLine) {
  std::ofstream("schema_error_test_config.yaml") << "events:\n  context_buffer_size: not-a-number\n";
  auto config_result = LoadConfig("schema_error_test_config.yaml");
  ASSERT_FALSE(config_result);
  EXPECT_EQ(config_result.error().code(), nvecd::utils::ErrorCode::kConfigValidationError);
  EXPECT_EQ(config_result.error().message().find_first_of("\r\n"), std::string::npos)
      << config_result.error().message();
  std::remove("schema_error_test_config.yaml");
}

/**
 * @brief Every accepted allow_cidrs entry parses; a bad one fails the load instead of being skipped
 */
TEST(ConfigTest, MalformedCidrEntryFailsValidation) {
  std::ofstream("cidr_test_config.yaml") << "network:\n  allow_cidrs:\n    - \"127.0.0.1/32\"\n    - \"10.0.0.0/33\"\n";
  auto config_result = LoadConfig("cidr_test_config.yaml");
  ASSERT_FALSE(config_result);
  EXPECT_EQ(config_result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  EXPECT_NE(config_result.error().message().find("10.0.0.0/33"), std::string::npos) << config_result.error().message();
  std::remove("cidr_test_config.yaml");

  Config config;
  for (const char* bad : {"999.9.9.9/8", "10.0.0.0", "10.0.0.0/"}) {
    config.network.allow_cidrs = {"127.0.0.1/32", bad};
    EXPECT_FALSE(ValidateConfig(config)) << bad;
  }
  config.network.allow_cidrs = {"127.0.0.1/32", "192.168.0.0/16"};
  EXPECT_TRUE(ValidateConfig(config));
}

/**
 * @brief monitoring_allow_cidrs defaults to empty and is parsed from the network section
 */
TEST(ConfigTest, MonitoringAllowCidrsDefaultsEmptyAndLoads) {
  EXPECT_TRUE(Config{}.network.monitoring_allow_cidrs.empty());

  std::ofstream("monitoring_cidr_test_config.yaml")
      << "network:\n  allow_cidrs:\n    - \"10.0.0.0/8\"\n  monitoring_allow_cidrs:\n    - \"127.0.0.0/8\"\n";
  auto config_result = LoadConfig("monitoring_cidr_test_config.yaml");
  ASSERT_TRUE(config_result) << config_result.error().message();
  ASSERT_EQ(config_result->network.monitoring_allow_cidrs.size(), 1U);
  EXPECT_EQ(config_result->network.monitoring_allow_cidrs[0], "127.0.0.0/8");
  EXPECT_EQ(config_result->network.allow_cidrs, std::vector<std::string>{"10.0.0.0/8"});
  std::remove("monitoring_cidr_test_config.yaml");
}

/**
 * @brief monitoring_allow_cidrs is validated like allow_cidrs: /0 and /32 pass, /33 and non-CIDR entries fail
 */
TEST(ConfigTest, MonitoringAllowCidrsAreValidatedLikeAllowCidrs) {
  Config config;
  config.network.monitoring_allow_cidrs = {"0.0.0.0/0", "127.0.0.1/32"};
  EXPECT_TRUE(ValidateConfig(config));

  for (const char* bad : {"10.0.0.0/33", "999.9.9.9/8", "10.0.0.0", "10.0.0.0/"}) {
    config.network.monitoring_allow_cidrs = {"127.0.0.1/32", bad};
    auto result = ValidateConfig(config);
    ASSERT_FALSE(result) << bad;
    EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue) << bad;
    EXPECT_NE(result.error().message().find("network.monitoring_allow_cidrs"), std::string::npos)
        << result.error().message();
  }

  std::ofstream("monitoring_cidr_bad_config.yaml") << "network:\n  monitoring_allow_cidrs:\n    - \"10.0.0.0/33\"\n";
  EXPECT_FALSE(LoadConfig("monitoring_cidr_bad_config.yaml"));
  std::remove("monitoring_cidr_bad_config.yaml");
}

/**
 * @brief A non-array monitoring_allow_cidrs value does not silently load as a list
 */
TEST(ConfigTest, MonitoringAllowCidrsRejectsNonArrayString) {
  std::ofstream("monitoring_cidr_scalar_config.yaml") << "network:\n  monitoring_allow_cidrs: \"127.0.0.0/8\"\n";
  auto config_result = LoadConfig("monitoring_cidr_scalar_config.yaml");
  EXPECT_FALSE(config_result);
  std::remove("monitoring_cidr_scalar_config.yaml");
}

/**
 * @brief requirepass is accepted only when a TCP client can send it in AUTH
 */
TEST(ConfigTest, RequirepassMustBeSendableOverTcpAuth) {
  Config config;
  for (const std::string& bad :
       {std::string("pass\nword"), std::string("pass\rword"), std::string("pass\0word", 9), std::string(4097, 'a')}) {
    config.security.requirepass = bad;
    auto result = ValidateConfig(config);
    ASSERT_FALSE(result) << bad.size();
    EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  }
  config.security.requirepass = std::string(4096, 'a');
  EXPECT_TRUE(ValidateConfig(config));

  std::ofstream("requirepass_test_config.yaml") << "security:\n  requirepass: \"pass\\nword\"\n";
  EXPECT_FALSE(LoadConfig("requirepass_test_config.yaml"));
  std::remove("requirepass_test_config.yaml");
}

namespace {

/// One setting that moved: its former key, its current key (empty when removed) and a value valid for both.
struct RenamedKey {
  std::vector<std::string> section;  ///< Schema path of the enclosing object
  std::string old_key;
  std::string new_key;
  std::string value;
};

/// Render `section: { key: value }` as block-style YAML.
std::string NestedYaml(const std::vector<std::string>& section, const std::string& key, const std::string& value) {
  std::string yaml;
  std::string indent;
  for (const auto& name : section) {
    yaml += indent + name + ":\n";
    indent += "  ";
  }
  return yaml + indent + key + ": " + value + "\n";
}

std::string SectionPointer(const std::vector<std::string>& section) {
  std::string pointer;
  for (const auto& name : section) {
    pointer += "/" + name;
  }
  return pointer;
}

const std::vector<RenamedKey>& RenamedKeys() {
  static const std::vector<RenamedKey> kRenamed = {
      {{"api", "tcp"}, "enable", "enabled", "true"},
      {{"api", "http"}, "enable", "enabled", "true"},
      {{"api", "http"}, "enable_cors", "cors_enabled", "true"},
      {{"api", "rate_limiting"}, "enable", "enabled", "true"},
      {{"replication", "listen"}, "enable", "enabled", "false"},
      {{"cache"}, "ttl_seconds", "ttl_sec", "60"},
      {{"vectors"}, "default_dimension", "index_presize_dimension", "4"},
      {{"similarity"}, "fusion_alpha", "fusion_vector_weight", "0.5"},
      {{"similarity"}, "fusion_beta", "fusion_event_weight", "0.5"},
      {{"similarity"}, "adaptive_min_alpha", "adaptive_min_vector_weight", "0.2"},
      {{"similarity"}, "adaptive_max_alpha", "adaptive_max_vector_weight", "0.9"},
      {{"events"}, "decay_alpha", "decay_factor", "0.5"},
      {{"events"}, "ctx_buffer_size", "context_buffer_size", "10"},
      {{"wal"}, "max_file_size", "max_file_size_bytes", "67108864"},
      {{"performance"}, "max_query_length", "max_query_bytes", "4096"},
      {{"performance"}, "recv_buffer_size", "recv_buffer_bytes", "65536"},
      {{"performance"}, "send_buffer_size", "send_buffer_bytes", "65536"},
      {{"similarity"}, "ivf_enabled", "", "true"},
  };
  return kRenamed;
}

/// One file per test: ctest runs each case as its own process in a shared working directory.
std::string PerTestConfigPath(const std::string& prefix) {
  return prefix + ::testing::UnitTest::GetInstance()->current_test_info()->name() + ".yaml";
}

std::string RenamedKeyConfigPath() {
  return PerTestConfigPath("renamed_key_");
}

}  // namespace

/**
 * @brief A key under its former name is an ordinary unknown key of the strict schema, named with its section path
 */
TEST(ConfigTest, RejectsRenamedKeysByPath) {
  for (const auto& renamed : RenamedKeys()) {
    const std::string full_name = SectionPointer(renamed.section) + "/" + renamed.old_key;
    SCOPED_TRACE(full_name);
    std::ofstream(RenamedKeyConfigPath()) << NestedYaml(renamed.section, renamed.old_key, renamed.value);

    auto loaded = LoadConfig(RenamedKeyConfigPath());
    ASSERT_FALSE(loaded);
    EXPECT_EQ(loaded.error().code(), nvecd::utils::ErrorCode::kConfigValidationError);
    const std::string message = loaded.error().message();
    EXPECT_EQ(message.rfind("Configuration validation failed: At " + SectionPointer(renamed.section) + " of ", 0), 0U)
        << message;
    EXPECT_NE(message.find("validation failed for additional property '" + renamed.old_key +
                           "': instance invalid as per false-schema"),
              std::string::npos)
        << message;
    EXPECT_EQ(message.find_first_of("\r\n"), std::string::npos) << message;
  }
  std::remove(RenamedKeyConfigPath().c_str());
}

/**
 * @brief Every renamed key loads under its current name; the removed ivf_enabled switch is index_type: ivf
 */
TEST(ConfigTest, RenamedKeysLoadUnderTheirCurrentNames) {
  for (const auto& renamed : RenamedKeys()) {
    if (renamed.new_key.empty()) {
      continue;
    }
    SCOPED_TRACE(SectionPointer(renamed.section) + "/" + renamed.new_key);
    std::ofstream(RenamedKeyConfigPath()) << NestedYaml(renamed.section, renamed.new_key, renamed.value);
    auto loaded = LoadConfig(RenamedKeyConfigPath());
    EXPECT_TRUE(loaded) << loaded.error().message();
  }

  std::ofstream(RenamedKeyConfigPath()) << "similarity:\n  index_type: ivf\n";
  auto ivf = LoadConfig(RenamedKeyConfigPath());
  ASSERT_TRUE(ivf) << ivf.error().message();
  EXPECT_EQ(ivf->similarity.index_type, "ivf");
  std::remove(RenamedKeyConfigPath().c_str());
}

/**
 * @brief A configuration needs at least one listener: TCP, HTTP or the Unix socket
 */
TEST(ConfigTest, RejectsConfigWithNoListener) {
  Config config;
  EXPECT_TRUE(config.api.tcp.enabled);
  EXPECT_TRUE(ValidateConfig(config));

  config.api.tcp.enabled = false;
  auto none = ValidateConfig(config);
  ASSERT_FALSE(none);
  EXPECT_EQ(none.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
  EXPECT_EQ(none.error().message(), "api: at least one of tcp, http or unix_socket must be enabled");

  config.api.http.enabled = true;
  EXPECT_TRUE(ValidateConfig(config));
  config.api.http.enabled = false;
  config.api.unix_socket.path = "/tmp/nvecd_listener_test.sock";
  EXPECT_TRUE(ValidateConfig(config));

  std::ofstream("no_listener_test_config.yaml") << "api:\n  tcp:\n    enabled: false\n";
  auto loaded = LoadConfig("no_listener_test_config.yaml");
  ASSERT_FALSE(loaded);
  EXPECT_NE(loaded.error().message().find("at least one of tcp, http or unix_socket"), std::string::npos)
      << loaded.error().message();
  std::ofstream("no_listener_test_config.yaml") << "api:\n  tcp:\n    enabled: false\n  http:\n    enabled: true\n";
  loaded = LoadConfig("no_listener_test_config.yaml");
  ASSERT_TRUE(loaded) << loaded.error().message();
  EXPECT_FALSE(loaded->api.tcp.enabled);
  std::remove("no_listener_test_config.yaml");
}

/**
 * @brief Every bind key takes an IPv4 literal, refused at load with one text per key whether the listener is on or not
 */
TEST(ConfigTest, BindKeysTakeOnlyAnIPv4Literal) {
  struct Key {
    const char* name;
    std::string* (*field)(Config&);
    const char* yaml_prefix;
    const char* yaml_suffix;
  };
  const std::vector<Key> keys = {
      {"api.tcp.bind", [](Config& cfg) { return &cfg.api.tcp.bind; }, "api:\n  tcp:\n    bind: \"", "\"\n"},
      {"api.http.bind", [](Config& cfg) { return &cfg.api.http.bind; }, "api:\n  http:\n    bind: \"", "\"\n"},
      {"replication.listen.bind", [](Config& cfg) { return &cfg.replication.listen.bind; },
       "replication:\n  listen:\n    bind: \"", "\"\n"},
  };
  const std::vector<std::pair<std::string, std::string>> refused = {
      {"localhost", " must be an IPv4 address: localhost"},
      {"::1", " must be an IPv4 address: ::1"},
      {"", " must not be empty"},
  };
  for (const auto& key : keys) {
    for (const auto& [value, suffix] : refused) {
      const std::string expected = key.name + suffix;
      // The default enables TCP only; the flipped set enables HTTP and replication and disables TCP.
      for (const bool flipped : {false, true}) {
        Config config;
        if (flipped) {
          config.api.tcp.enabled = false;
          config.api.http.enabled = true;
          config.replication.listen.enabled = true;
          config.replication.initial_role = "primary";
          config.wal.enabled = true;
        }
        *key.field(config) = value;
        auto validated = ValidateConfig(config);
        ASSERT_FALSE(validated) << key.name << "=" << value << " flipped=" << flipped;
        EXPECT_EQ(validated.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
        EXPECT_EQ(validated.error().message(), expected);
      }

      std::ofstream("bind_key_test_config.yaml") << key.yaml_prefix << value << key.yaml_suffix;
      auto loaded = LoadConfig("bind_key_test_config.yaml");
      ASSERT_FALSE(loaded) << key.name << "=" << value;
      EXPECT_EQ(loaded.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue);
      EXPECT_EQ(loaded.error().message(), expected);
    }
    for (const std::string value : {"0.0.0.0", "10.0.0.1"}) {
      Config config;
      *key.field(config) = value;
      EXPECT_TRUE(ValidateConfig(config)) << key.name << "=" << value;
    }
  }
  std::remove("bind_key_test_config.yaml");
}

/**
 * @brief api.tcp.enabled is a boolean that defaults to true; no other type is accepted
 */
TEST(ConfigTest, TcpEnabledIsABooleanThatDefaultsToTrue) {
  std::ofstream("tcp_enable_test_config.yaml") << "api:\n  tcp:\n    port: 11018\n";
  auto loaded = LoadConfig("tcp_enable_test_config.yaml");
  ASSERT_TRUE(loaded) << loaded.error().message();
  EXPECT_TRUE(loaded->api.tcp.enabled);

  for (const char* value : {"\"false\"", "0", "1.5"}) {
    std::ofstream("tcp_enable_test_config.yaml")
        << "api:\n  tcp:\n    enabled: " << value << "\n  http:\n    enabled: true\n";
    auto bad = LoadConfig("tcp_enable_test_config.yaml");
    ASSERT_FALSE(bad) << value;
    EXPECT_EQ(bad.error().code(), nvecd::utils::ErrorCode::kConfigValidationError) << value;
  }
  std::remove("tcp_enable_test_config.yaml");
}

/**
 * @brief events.retract_on_evict is a boolean that defaults to false; no other type is accepted
 */
TEST(ConfigTest, RetractOnEvictIsABooleanThatDefaultsToFalse) {
  EXPECT_FALSE(Config{}.events.retract_on_evict);

  const auto load = [](const std::string& value) {
    std::ofstream("retract_on_evict_test_config.yaml") << "events:\n  retract_on_evict: " << value << "\n";
    return LoadConfig("retract_on_evict_test_config.yaml");
  };
  auto enabled = load("true");
  ASSERT_TRUE(enabled) << enabled.error().message();
  EXPECT_TRUE(enabled->events.retract_on_evict);
  auto disabled = load("false");
  ASSERT_TRUE(disabled) << disabled.error().message();
  EXPECT_FALSE(disabled->events.retract_on_evict);

  for (const char* value : {"\"yes\"", "1", "0", "1.5", "[true]"}) {
    auto bad = load(value);
    ASSERT_FALSE(bad) << value;
    EXPECT_EQ(bad.error().code(), nvecd::utils::ErrorCode::kConfigValidationError) << value;
  }
  std::remove("retract_on_evict_test_config.yaml");
}

/**
 * @brief events.seed_recency_floor defaults to 1e-6, accepts 1e-6 through 1 and nothing else
 */
TEST(ConfigTest, SeedRecencyFloorDefaultsToOneMillionthAndAcceptsOneMillionthThroughOne) {
  EXPECT_EQ(Config{}.events.seed_recency_floor, 1e-6);
  EXPECT_EQ(defaults::kSeedRecencyFloor, 1e-6);

  const auto load = [](const std::string& value) {
    std::ofstream("seed_recency_floor_test_config.yaml") << "events:\n  seed_recency_floor: " << value << "\n";
    return LoadConfig("seed_recency_floor_test_config.yaml");
  };
  for (const auto& [text, expected] : {std::pair{"1e-6", 1e-6}, std::pair{"0.25", 0.25}, std::pair{"1", 1.0}}) {
    auto accepted = load(text);
    ASSERT_TRUE(accepted) << text << ": " << accepted.error().message();
    EXPECT_EQ(accepted->events.seed_recency_floor, expected) << text;
  }

  for (const char* value : {"9e-7", "0", "-0.5", "1.0000001", "2", ".nan", ".inf", "-.inf", "\"0.5\"", "true"}) {
    EXPECT_FALSE(load(value)) << value;
  }
  std::remove("seed_recency_floor_test_config.yaml");
}

TEST(ConfigTest, ValidateConfigChecksTheSeedRecencyFloorRangeAndFiniteness) {
  Config config;
  for (const double bad : {9e-7, 0.0, 1.0000001, std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
    config.events.seed_recency_floor = bad;
    auto result = ValidateConfig(config);
    ASSERT_FALSE(result) << bad;
    EXPECT_EQ(result.error().code(), nvecd::utils::ErrorCode::kConfigInvalidValue) << bad;
  }
  for (const double good : {1e-6, 0.5, 1.0}) {
    config.events.seed_recency_floor = good;
    EXPECT_TRUE(ValidateConfig(config)) << good;
  }
}

/**
 * @brief events.max_contexts accepts 0 through 100000000 and nothing else
 */
TEST(ConfigTest, MaxContextsBoundary) {
  const auto load = [](const std::string& value) {
    std::ofstream("max_contexts_test_config.yaml") << "events:\n  max_contexts: " << value << "\n";
    return LoadConfig("max_contexts_test_config.yaml");
  };
  for (const char* value : {"0", "1", "100000000"}) {
    auto loaded = load(value);
    ASSERT_TRUE(loaded) << value << ": " << loaded.error().message();
  }
  EXPECT_EQ(load("100000000")->events.max_contexts, 100000000U);
  for (const char* value : {"100000001", "-1", "2147483648", "4294967296", "1.5", "true", "\"5\""}) {
    auto loaded = load(value);
    ASSERT_FALSE(loaded) << value;
    EXPECT_EQ(loaded.error().code(), nvecd::utils::ErrorCode::kConfigValidationError) << value;
  }
  std::remove("max_contexts_test_config.yaml");
}

/**
 * @brief allow_cidrs defaults to loopback; only an explicit empty list means deny-all
 */
TEST(ConfigTest, DefaultAllowCidrsIsLoopback) {
  const std::vector<std::string> loopback = {"127.0.0.1/32"};
  EXPECT_EQ(Config{}.network.allow_cidrs, loopback);

  std::ofstream("allow_cidrs_default_config.yaml") << "network:\n  monitoring_allow_cidrs:\n    - \"10.0.0.0/8\"\n";
  auto without_list = LoadConfig("allow_cidrs_default_config.yaml");
  std::remove("allow_cidrs_default_config.yaml");
  ASSERT_TRUE(without_list) << without_list.error().message();
  EXPECT_EQ(without_list->network.allow_cidrs, loopback);

  std::ofstream("allow_cidrs_empty_config.yaml") << "network:\n  allow_cidrs: []\n";
  auto explicit_empty = LoadConfig("allow_cidrs_empty_config.yaml");
  std::remove("allow_cidrs_empty_config.yaml");
  ASSERT_TRUE(explicit_empty) << explicit_empty.error().message();
  EXPECT_TRUE(explicit_empty->network.allow_cidrs.empty());
}

/**
 * @brief sample_size defaults to 0 (exact search) in the struct and in a file without the key
 */
TEST(ConfigTest, DefaultSampleSizeIsExact) {
  EXPECT_EQ(defaults::kSampleSize, 0U);
  EXPECT_EQ(Config{}.similarity.sample_size, 0U);

  std::ofstream("sample_size_default_config.yaml") << "similarity:\n  default_top_k: 5\n";
  auto loaded = LoadConfig("sample_size_default_config.yaml");
  std::remove("sample_size_default_config.yaml");
  ASSERT_TRUE(loaded) << loaded.error().message();
  EXPECT_EQ(loaded->similarity.sample_size, 0U);
}

namespace {

/// A lookup backed by a fixed map; names not in the map are unset.
EnvironmentLookup MapLookup(std::map<std::string, std::string> values) {
  return [values = std::move(values)](const char* name) -> std::optional<std::string> {
    auto found = values.find(name);
    if (found == values.end()) {
      return std::nullopt;
    }
    return found->second;
  };
}

std::string SecretsConfigPath() {
  return PerTestConfigPath("secrets_env_");
}

void WriteSecretsFile(const std::string& body) {
  std::ofstream(SecretsConfigPath()) << body;
}

}  // namespace

TEST(ConfigTest, SecretsFromEnvironmentOverrideTheFile) {
  WriteSecretsFile("security:\n  requirepass: \"from-file\"\nreplication:\n  password: \"file-repl\"\n");
  std::vector<EnvironmentSecret> used;
  auto loaded = LoadConfig(
      SecretsConfigPath(),
      MapLookup({{"NVECD_SECURITY_REQUIREPASS", "from-env"}, {"NVECD_REPLICATION_PASSWORD", "env-repl"}}), &used);
  std::remove(SecretsConfigPath().c_str());
  ASSERT_TRUE(loaded) << loaded.error().message();
  EXPECT_EQ(loaded->security.requirepass, "from-env");
  EXPECT_EQ(loaded->replication.password, "env-repl");
  const std::vector<EnvironmentSecret> both = {{"security.requirepass", "NVECD_SECURITY_REQUIREPASS"},
                                               {"replication.password", "NVECD_REPLICATION_PASSWORD"}};
  EXPECT_EQ(used, both);

  // A file without the keys still receives the environment values.
  WriteSecretsFile("logging:\n  level: info\n");
  auto bare = LoadConfig(SecretsConfigPath(), MapLookup({{"NVECD_SECURITY_REQUIREPASS", "only-env"}}), &used);
  std::remove(SecretsConfigPath().c_str());
  ASSERT_TRUE(bare) << bare.error().message();
  EXPECT_EQ(bare->security.requirepass, "only-env");
  EXPECT_TRUE(bare->replication.password.empty());
  EXPECT_EQ(used, (std::vector<EnvironmentSecret>{{"security.requirepass", "NVECD_SECURITY_REQUIREPASS"}}));

  Config config;
  const auto applied = ApplyEnvironmentSecrets(config, MapLookup({{"NVECD_REPLICATION_PASSWORD", "direct"}}));
  EXPECT_EQ(config.replication.password, "direct");
  EXPECT_TRUE(config.security.requirepass.empty());
  EXPECT_EQ(applied, (std::vector<EnvironmentSecret>{{"replication.password", "NVECD_REPLICATION_PASSWORD"}}));
}

TEST(ConfigTest, SecretFromEnvironmentLineNamesTheKeyAndTheVariableNotTheValue) {
  nvecd::test::DefaultLoggerSwap log;
  Config config;
  LogEnvironmentSecrets(ApplyEnvironmentSecrets(config, MapLookup({{"NVECD_SECURITY_REQUIREPASS", "s3cret"}})));

  const auto lines =
      log.LinesWith(std::string(R"("event":")") + std::string(nvecd::utils::kLogConfigSecretFromEnv.text) + "\"");
  ASSERT_EQ(lines.size(), 1U) << log.Logged();
  EXPECT_NE(lines[0].find(R"("key":"security.requirepass","env_var":"NVECD_SECURITY_REQUIREPASS"})"), std::string::npos)
      << lines[0];
  EXPECT_EQ(log.Logged().find("s3cret"), std::string::npos) << log.Logged();
}

TEST(ConfigTest, SecretsFromEnvironmentUnsetOrEmptyKeepTheFile) {
  WriteSecretsFile("security:\n  requirepass: \"from-file\"\nreplication:\n  password: \"file-repl\"\n");
  const std::vector<EnvironmentLookup> lookups = {
      MapLookup({}),
      MapLookup({{"NVECD_SECURITY_REQUIREPASS", ""}, {"NVECD_REPLICATION_PASSWORD", ""}}),
      MapLookup({{"NVECD_SECURITY_REQUIREPASS", ""}}),
  };
  for (const auto& lookup : lookups) {
    std::vector<EnvironmentSecret> used = {{"stale", "STALE"}};
    auto loaded = LoadConfig(SecretsConfigPath(), lookup, &used);
    ASSERT_TRUE(loaded) << loaded.error().message();
    EXPECT_EQ(loaded->security.requirepass, "from-file");
    EXPECT_EQ(loaded->replication.password, "file-repl");
    EXPECT_TRUE(used.empty());
  }
  std::remove(SecretsConfigPath().c_str());

  Config config;
  config.security.requirepass = "kept";
  EXPECT_TRUE(ApplyEnvironmentSecrets(config, MapLookup({{"NVECD_SECURITY_REQUIREPASS", ""}})).empty());
  EXPECT_EQ(config.security.requirepass, "kept");
}

TEST(ConfigTest, SecretsFromEnvironmentAreValidatedLikeTheFile) {
  const std::string too_long(4097, 'a');
  const std::string with_newline = "pass\nword";
  for (const std::string& bad : {too_long, with_newline}) {
    Config invalid;
    invalid.security.requirepass = bad;
    auto from_struct = ValidateConfig(invalid);
    ASSERT_FALSE(from_struct) << bad.size();

    WriteSecretsFile("logging:\n  level: info\n");
    auto from_env = LoadConfig(SecretsConfigPath(), MapLookup({{"NVECD_SECURITY_REQUIREPASS", bad}}));
    std::remove(SecretsConfigPath().c_str());
    ASSERT_FALSE(from_env) << bad.size();
    EXPECT_EQ(from_env.error().code(), from_struct.error().code());
    EXPECT_EQ(from_env.error().message(), from_struct.error().message());
  }

  // The same value in the file fails with the same message.
  WriteSecretsFile("security:\n  requirepass: \"" + std::string(4097, 'a') + "\"\n");
  auto from_file = LoadConfig(SecretsConfigPath(), MapLookup({}));
  std::remove(SecretsConfigPath().c_str());
  ASSERT_FALSE(from_file);
  WriteSecretsFile("logging:\n  level: info\n");
  auto from_env = LoadConfig(SecretsConfigPath(), MapLookup({{"NVECD_SECURITY_REQUIREPASS", too_long}}));
  std::remove(SecretsConfigPath().c_str());
  ASSERT_FALSE(from_env);
  EXPECT_EQ(from_env.error().message(), from_file.error().message());

  // The environment value replaces a valid file value before validation, so it is what gets rejected.
  WriteSecretsFile("security:\n  requirepass: \"fine\"\n");
  auto replaced = LoadConfig(SecretsConfigPath(), MapLookup({{"NVECD_SECURITY_REQUIREPASS", too_long}}));
  std::remove(SecretsConfigPath().c_str());
  EXPECT_FALSE(replaced);
}

namespace {

/// Collects the dotted path of every leaf whose value is the mask.
void CollectMaskedPaths(const nlohmann::json& node, const std::string& path, std::set<std::string>& out) {
  if (node.is_object()) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      CollectMaskedPaths(it.value(), path.empty() ? it.key() : path + "." + it.key(), out);
    }
  } else if (node.is_string() && node.get<std::string>() == "***") {
    out.insert(path);
  }
}

}  // namespace

TEST(ConfigTest, MaskedConfigPathsAreExactlyTheSecrets) {
  std::set<std::string> masked;
  CollectMaskedPaths(ConfigToDisplayJson(Config{}), "", masked);
  const std::set<std::string> expected = {"replication.password", "security.requirepass"};
  EXPECT_EQ(masked, expected);
}

/**
 * @brief A file's allow_cidrs list replaces the default instead of extending it
 */
TEST(ConfigTest, FileAllowCidrsReplaceTheDefault) {
  std::ofstream("allow_cidrs_replace_config.yaml") << "network:\n  allow_cidrs:\n    - \"10.0.0.0/8\"\n";
  auto replaced = LoadConfig("allow_cidrs_replace_config.yaml");
  std::remove("allow_cidrs_replace_config.yaml");
  ASSERT_TRUE(replaced) << replaced.error().message();
  EXPECT_EQ(replaced->network.allow_cidrs, std::vector<std::string>{"10.0.0.0/8"});

  std::ofstream("allow_cidrs_replace_config.yaml")
      << "network:\n  allow_cidrs:\n    - \"10.0.0.0/8\"\n    - \"192.168.0.0/16\"\n";
  auto two = LoadConfig("allow_cidrs_replace_config.yaml");
  std::remove("allow_cidrs_replace_config.yaml");
  ASSERT_TRUE(two) << two.error().message();
  EXPECT_EQ(two->network.allow_cidrs, (std::vector<std::string>{"10.0.0.0/8", "192.168.0.0/16"}));

  std::ofstream("allow_cidrs_replace_config.yaml") << "network:\n  allow_cidrs: []\n";
  auto empty = LoadConfig("allow_cidrs_replace_config.yaml");
  std::remove("allow_cidrs_replace_config.yaml");
  ASSERT_TRUE(empty) << empty.error().message();
  EXPECT_TRUE(empty->network.allow_cidrs.empty());
}
