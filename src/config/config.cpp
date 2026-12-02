/**
 * @file config.cpp
 * @brief Configuration parser implementation for nvecd
 *
 * Reference: ../mygram-db/src/config/config.cpp
 * Reusability: 70% (YAML parsing pattern, adapted for nvecd-specific configs)
 */

#include "config/config.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <utility>

#include "config/config_schema_embedded.h"
#include "events/co_occurrence_index.h"
#include "storage/snapshot_format.h"
#include "utils/error.h"
#include "utils/log_level.h"
#include "utils/network_utils.h"
#include "utils/structured_log.h"
#include "utils/wire_limits.h"

using nlohmann::json;
using nlohmann::json_schema::json_validator;

namespace nvecd::config {

namespace {

constexpr int kMaxPortNumber = 65535;  // Maximum TCP/UDP port number

/**
 * @brief Convert YAML node to JSON (recursive)
 * Reference: ../mygram-db/src/config/config.cpp:YamlToJson
 *
 * @param yaml_node YAML node to convert
 * @return nlohmann::json JSON representation
 */
nlohmann::json YamlToJson(const YAML::Node& yaml_node) {
  if (yaml_node.IsNull()) {
    return {};
  }

  if (yaml_node.IsScalar()) {
    const std::string& scalar = yaml_node.Scalar();

    // Only a plain scalar is typed by its content; a quoted one (tag "!") is
    // a string by YAML semantics, so "12345" stays a string for the schema.
    if (yaml_node.Tag() != "?") {
      return scalar;
    }

    if (const auto boolean = ParseBoolLiteral(scalar)) {
      return *boolean;
    }

    // Try integer
    char* end = nullptr;
    errno = 0;
    long long ll_val = std::strtoll(scalar.c_str(), &end, 10);
    if (errno == 0 && end != scalar.c_str() && *end == '\0') {
      return static_cast<int64_t>(ll_val);
    }

    // Try double
    errno = 0;
    double d_val = std::strtod(scalar.c_str(), &end);
    if (errno == 0 && end != scalar.c_str() && *end == '\0') {
      return d_val;
    }

    // Default to string
    return scalar;
  }

  if (yaml_node.IsSequence()) {
    nlohmann::json json_array = nlohmann::json::array();
    for (const auto& item : yaml_node) {
      json_array.push_back(YamlToJson(item));
    }
    return json_array;
  }

  if (yaml_node.IsMap()) {
    nlohmann::json json_object;
    for (const auto& pair : yaml_node) {
      auto key = pair.first.as<std::string>();
      json_object[key] = YamlToJson(pair.second);
    }
    return json_object;
  }

  return {};
}

/**
 * @brief Convert a whole config document to JSON
 *
 * An empty or comments-only file is a null document; it is the empty mapping,
 * so every section takes its defaults.
 */
nlohmann::json DocumentToJson(const YAML::Node& root) {
  return root.IsNull() ? nlohmann::json::object() : YamlToJson(root);
}

/**
 * @brief A scalar that is well-formed YAML but does not fit the type it is read into
 *
 * yaml-cpp reports such a value as a YAML::TypedBadConversion that carries no
 * key, so LoadConfig's YAML::Exception handler can only call it a parser syntax
 * error. Carrying the key here keeps the diagnostic on the setting the operator
 * mistyped.
 */
class InvalidConfigValue : public std::runtime_error {
 public:
  InvalidConfigValue(const std::string& key, const std::string& scalar)
      : std::runtime_error("Invalid value for " + key + ": '" + scalar + "' is out of range for this setting") {}
};

/**
 * @brief Reads the scalars of one configuration section, naming the key on failure
 *
 * Every keyed read goes through here so that an out-of-range value is reported
 * as a configuration error naming its key, whichever section and whichever type
 * it belongs to.
 */
class ScalarReader {
 public:
  ScalarReader(YAML::Node node, std::string section) : node_(std::move(node)), section_(std::move(section)) {}

  /**
   * @brief Convert the value of @p key to T
   * @throws InvalidConfigValue when the value does not fit T
   */
  template <typename T>
  T As(const char* key) const {
    try {
      return node_[key].as<T>();
    } catch (const YAML::TypedBadConversion<T>&) {
      throw InvalidConfigValue(section_ + "." + key, node_[key].as<std::string>(""));
    }
  }

 private:
  const YAML::Node node_;
  const std::string section_;
};

/**
 * @brief Parse events configuration
 */
EventsConfig ParseEventsConfig(const YAML::Node& node) {
  EventsConfig config;
  const ScalarReader read(node, "events");

  if (node["ctx_buffer_size"]) {
    config.ctx_buffer_size = read.As<uint32_t>("ctx_buffer_size");
  }
  if (node["max_contexts"]) {
    config.max_contexts = read.As<uint32_t>("max_contexts");
  }
  if (node["retract_on_evict"]) {
    config.retract_on_evict = read.As<bool>("retract_on_evict");
  }
  if (node["max_neighbors_per_item"]) {
    config.max_neighbors_per_item = read.As<uint32_t>("max_neighbors_per_item");
  }
  if (node["min_support"]) {
    config.min_support = read.As<double>("min_support");
  }
  if (node["decay_interval_sec"]) {
    config.decay_interval_sec = read.As<uint32_t>("decay_interval_sec");
  }
  if (node["decay_alpha"]) {
    config.decay_alpha = read.As<double>("decay_alpha");
  }
  if (node["dedup_window_sec"]) {
    config.dedup_window_sec = read.As<uint32_t>("dedup_window_sec");
  }
  if (node["dedup_cache_size"]) {
    config.dedup_cache_size = read.As<uint32_t>("dedup_cache_size");
  }
  if (node["temporal_cooccurrence"]) {
    config.temporal_cooccurrence = read.As<bool>("temporal_cooccurrence");
  }
  if (node["temporal_half_life_sec"]) {
    config.temporal_half_life_sec = read.As<double>("temporal_half_life_sec");
  }
  if (node["seed_recency_floor"]) {
    config.seed_recency_floor = read.As<double>("seed_recency_floor");
  }
  if (node["negative_signals"]) {
    config.negative_signals = read.As<bool>("negative_signals");
  }
  if (node["negative_weight"]) {
    config.negative_weight = read.As<double>("negative_weight");
  }

  return config;
}

/**
 * @brief Parse vectors configuration
 */
VectorsConfig ParseVectorsConfig(const YAML::Node& node) {
  VectorsConfig config;
  const ScalarReader read(node, "vectors");

  if (node["default_dimension"]) {
    config.default_dimension = read.As<uint32_t>("default_dimension");
  }
  if (node["distance_metric"]) {
    config.distance_metric = read.As<std::string>("distance_metric");
  }

  return config;
}

/**
 * @brief Parse similarity configuration
 */
SimilarityConfig ParseSimilarityConfig(const YAML::Node& node) {
  SimilarityConfig config;
  const ScalarReader read(node, "similarity");

  if (node["default_top_k"]) {
    config.default_top_k = read.As<uint32_t>("default_top_k");
  }
  if (node["max_top_k"]) {
    config.max_top_k = read.As<uint32_t>("max_top_k");
  }
  if (node["fusion_alpha"]) {
    config.fusion_alpha = read.As<double>("fusion_alpha");
  }
  if (node["fusion_beta"]) {
    config.fusion_beta = read.As<double>("fusion_beta");
  }
  if (node["sample_size"]) {
    config.sample_size = read.As<uint32_t>("sample_size");
  }
  if (node["adaptive_fusion"]) {
    config.adaptive_fusion = read.As<bool>("adaptive_fusion");
  }
  if (node["adaptive_min_alpha"]) {
    config.adaptive_min_alpha = read.As<double>("adaptive_min_alpha");
  }
  if (node["adaptive_max_alpha"]) {
    config.adaptive_max_alpha = read.As<double>("adaptive_max_alpha");
  }
  if (node["adaptive_maturity_threshold"]) {
    config.adaptive_maturity_threshold = read.As<uint32_t>("adaptive_maturity_threshold");
  }
  if (node["index_type"]) {
    config.index_type = read.As<std::string>("index_type");
  }
  if (node["ivf_enabled"]) {
    config.ivf_enabled = read.As<bool>("ivf_enabled");
  }
  if (node["ivf_nlist"]) {
    config.ivf_nlist = read.As<uint32_t>("ivf_nlist");
  }
  if (node["ivf_nprobe"]) {
    config.ivf_nprobe = read.As<uint32_t>("ivf_nprobe");
  }
  if (node["ivf_train_threshold"]) {
    config.ivf_train_threshold = read.As<uint32_t>("ivf_train_threshold");
  }
  if (node["ivf_seal_threshold"]) {
    config.ivf_seal_threshold = read.As<uint32_t>("ivf_seal_threshold");
  }
  if (node["hnsw_m"]) {
    config.hnsw_m = read.As<uint32_t>("hnsw_m");
  }
  if (node["hnsw_ef_construction"]) {
    config.hnsw_ef_construction = read.As<uint32_t>("hnsw_ef_construction");
  }
  if (node["hnsw_ef_search"]) {
    config.hnsw_ef_search = read.As<uint32_t>("hnsw_ef_search");
  }
  if (node["hnsw_max_elements"]) {
    config.hnsw_max_elements = read.As<uint32_t>("hnsw_max_elements");
  }
  // The legacy flag selects IVF over flat; folding it here gives the engine and
  // every introspection surface the same index_type.
  if (config.ivf_enabled && config.index_type == "flat") {
    config.index_type = "ivf";
  }

  return config;
}

/**
 * @brief Parse snapshot configuration
 */
SnapshotConfig ParseSnapshotConfig(const YAML::Node& node) {
  SnapshotConfig config;
  const ScalarReader read(node, "snapshot");

  if (node["dir"]) {
    config.dir = read.As<std::string>("dir");
  }
  if (node["default_filename"]) {
    config.default_filename = read.As<std::string>("default_filename");
  }
  if (node["interval_sec"]) {
    config.interval_sec = read.As<int>("interval_sec");
  }
  if (node["retain"]) {
    config.retain = read.As<int>("retain");
  }
  if (node["mode"]) {
    config.mode = read.As<std::string>("mode");
  }

  return config;
}

/**
 * @brief Parse performance configuration
 */
PerformanceConfig ParsePerformanceConfig(const YAML::Node& node) {
  PerformanceConfig config;
  const ScalarReader read(node, "performance");

  if (node["thread_pool_size"]) {
    config.thread_pool_size = read.As<int>("thread_pool_size");
  }
  if (node["max_connections"]) {
    config.max_connections = read.As<int>("max_connections");
  }
  if (node["max_connections_per_ip"]) {
    config.max_connections_per_ip = read.As<int>("max_connections_per_ip");
  }
  if (node["connection_timeout_sec"]) {
    config.connection_timeout_sec = read.As<int>("connection_timeout_sec");
  }
  if (node["recv_buffer_size"]) {
    config.recv_buffer_size = read.As<int>("recv_buffer_size");
  }
  if (node["send_buffer_size"]) {
    config.send_buffer_size = read.As<int>("send_buffer_size");
  }
  if (node["max_query_length"]) {
    config.max_query_length = read.As<int>("max_query_length");
  }
  if (node["shutdown_timeout_ms"]) {
    config.shutdown_timeout_ms = read.As<int>("shutdown_timeout_ms");
  }
  if (node["reactor_max_total_buffered_bytes"]) {
    config.reactor_max_total_buffered_bytes = read.As<int>("reactor_max_total_buffered_bytes");
  }

  return config;
}

/**
 * @brief Parse API configuration
 */
ApiConfig ParseApiConfig(const YAML::Node& node) {
  ApiConfig config;

  // TCP configuration
  if (node["tcp"]) {
    const auto& tcp_node = node["tcp"];
    const ScalarReader read(tcp_node, "api.tcp");
    if (tcp_node["enable"]) {
      config.tcp.enable = read.As<bool>("enable");
    }
    if (tcp_node["bind"]) {
      config.tcp.bind = read.As<std::string>("bind");
    }
    if (tcp_node["port"]) {
      config.tcp.port = read.As<int>("port");
    }
  }

  // HTTP configuration
  if (node["http"]) {
    const auto& http_node = node["http"];
    const ScalarReader read(http_node, "api.http");
    if (http_node["enable"]) {
      config.http.enable = read.As<bool>("enable");
    }
    if (http_node["bind"]) {
      config.http.bind = read.As<std::string>("bind");
    }
    if (http_node["port"]) {
      config.http.port = read.As<int>("port");
    }
    if (http_node["enable_cors"]) {
      config.http.enable_cors = read.As<bool>("enable_cors");
    }
    if (http_node["cors_allow_origin"]) {
      config.http.cors_allow_origin = read.As<std::string>("cors_allow_origin");
    }
    if (http_node["timeout_sec"]) {
      config.http.timeout_sec = read.As<int>("timeout_sec");
    }
  }

  // Unix socket configuration
  if (node["unix_socket"]) {
    const auto& unix_node = node["unix_socket"];
    if (unix_node["path"]) {
      config.unix_socket.path = ScalarReader(unix_node, "api.unix_socket").As<std::string>("path");
    }
  }

  // Rate limiting configuration
  if (node["rate_limiting"]) {
    const auto& rl_node = node["rate_limiting"];
    const ScalarReader read(rl_node, "api.rate_limiting");
    if (rl_node["enable"]) {
      config.rate_limiting.enable = read.As<bool>("enable");
    }
    if (rl_node["capacity"]) {
      config.rate_limiting.capacity = read.As<int>("capacity");
    }
    if (rl_node["refill_rate"]) {
      config.rate_limiting.refill_rate = read.As<int>("refill_rate");
    }
    if (rl_node["max_clients"]) {
      config.rate_limiting.max_clients = read.As<int>("max_clients");
    }
  }

  return config;
}

/**
 * @brief Parse network configuration
 */
NetworkConfig ParseNetworkConfig(const YAML::Node& node) {
  NetworkConfig config;

  if (node["allow_cidrs"] && node["allow_cidrs"].IsSequence()) {
    for (const auto& cidr_node : node["allow_cidrs"]) {
      config.allow_cidrs.push_back(cidr_node.as<std::string>());
    }
  }
  if (node["monitoring_allow_cidrs"] && node["monitoring_allow_cidrs"].IsSequence()) {
    for (const auto& cidr_node : node["monitoring_allow_cidrs"]) {
      config.monitoring_allow_cidrs.push_back(cidr_node.as<std::string>());
    }
  }

  return config;
}

/**
 * @brief Parse logging configuration
 */
LoggingConfig ParseLoggingConfig(const YAML::Node& node) {
  LoggingConfig config;
  const ScalarReader read(node, "logging");

  if (node["level"]) {
    config.level = read.As<std::string>("level");
  }
  if (node["json"]) {
    config.json = read.As<bool>("json");
  }
  if (node["file"]) {
    config.file = read.As<std::string>("file");
  }

  return config;
}

/**
 * @brief Parse cache configuration
 */
CacheConfig ParseCacheConfig(const YAML::Node& node) {
  CacheConfig config;
  const ScalarReader read(node, "cache");

  if (node["enabled"]) {
    config.enabled = read.As<bool>("enabled");
  }
  if (node["max_memory_mb"]) {
    // Convert MB to bytes
    config.max_memory_bytes = static_cast<size_t>(read.As<int>("max_memory_mb")) * defaults::kBytesPerMB;
  }
  if (node["min_query_cost_ms"]) {
    config.min_query_cost_ms = read.As<double>("min_query_cost_ms");
  }
  if (node["ttl_seconds"]) {
    config.ttl_seconds = read.As<int>("ttl_seconds");
  }
  if (node["compression_enabled"]) {
    config.compression_enabled = read.As<bool>("compression_enabled");
  }
  if (node["eviction_batch_size"]) {
    config.eviction_batch_size = read.As<int>("eviction_batch_size");
  }

  return config;
}

/**
 * @brief Parse security configuration
 */
SecurityConfig ParseSecurityConfig(const YAML::Node& node) {
  SecurityConfig config;
  if (node["requirepass"]) {
    config.requirepass = ScalarReader(node, "security").As<std::string>("requirepass");
  }
  return config;
}

/**
 * @brief Parse WAL configuration
 */
WalConfig ParseWalConfig(const YAML::Node& node) {
  WalConfig config;
  const ScalarReader read(node, "wal");

  if (node["enabled"]) {
    config.enabled = read.As<bool>("enabled");
  }
  if (node["dir"]) {
    config.dir = read.As<std::string>("dir");
  }
  if (node["max_file_size"]) {
    config.max_file_size = read.As<uint64_t>("max_file_size");
  }
  if (node["sync_on_write"]) {
    config.sync_on_write = read.As<bool>("sync_on_write");
  }
  if (node["sync_interval_ms"]) {
    config.sync_interval_ms = read.As<uint32_t>("sync_interval_ms");
  }
  if (node["include_vectors"]) {
    config.include_vectors = read.As<bool>("include_vectors");
  }

  return config;
}

/**
 * @brief Parse replication configuration
 */
ReplicationConfig ParseReplicationConfig(const YAML::Node& node) {
  ReplicationConfig config;
  const ScalarReader read(node, "replication");

  if (node["listen"]) {
    const auto& listen_node = node["listen"];
    const ScalarReader listen_read(listen_node, "replication.listen");
    if (listen_node["enable"]) {
      config.listen.enable = listen_read.As<bool>("enable");
    }
    if (listen_node["bind"]) {
      config.listen.bind = listen_read.As<std::string>("bind");
    }
    if (listen_node["port"]) {
      config.listen.port = listen_read.As<int>("port");
    }
  }
  if (node["password"]) {
    config.password = read.As<std::string>("password");
  }
  if (node["timeout_ms"]) {
    config.timeout_ms = read.As<uint32_t>("timeout_ms");
  }
  if (node["wal_retain_mb"]) {
    config.wal_retain_mb = read.As<uint64_t>("wal_retain_mb");
  }
  if (node["max_lag_mb"]) {
    config.max_lag_mb = read.As<uint64_t>("max_lag_mb");
  }
  if (node["initial_role"]) {
    config.initial_role = read.As<std::string>("initial_role");
  }

  return config;
}

/**
 * @brief Parse memory guard configuration
 */
MemoryConfig ParseMemoryConfig(const YAML::Node& node) {
  MemoryConfig config;
  if (node["limit_mb"]) {
    config.limit_mb = ScalarReader(node, "memory").As<uint64_t>("limit_mb");
  }
  return config;
}

/**
 * @brief Validate configuration against JSON Schema
 * Reference: ../mygram-db/src/config/config.cpp:ValidateConfigJson
 *
 * @param config_json JSON representation of configuration
 * @return Expected<void, Error> with success or validation error
 */
utils::Expected<void, utils::Error> ValidateConfigSchema(const nlohmann::json& config_json) {
  // Parse embedded schema using non-throwing variant
  auto schema_json = json::parse(kConfigSchemaJson, nullptr, false);
  if (schema_json.is_discarded()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigParseError, "Failed to parse embedded JSON schema"));
  }

  // json_validator throws on validation failure — library boundary catch
  try {
    json_validator validator;
    validator.set_root_schema(schema_json);
    validator.validate(config_json);
    utils::StructuredLog().Event("config_validation").Field("status", "passed").Info();
  } catch (const std::exception& e) {
    // One line: the message travels as a single-line ERROR reply from CONFIG VERIFY.
    std::string detail = e.what();
    std::replace(detail.begin(), detail.end(), '\n', ' ');
    std::replace(detail.begin(), detail.end(), '\r', ' ');
    while (!detail.empty() && detail.back() == ' ') {
      detail.pop_back();
    }
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kConfigValidationError,
        "Configuration validation failed: " + detail + " (see CONFIG HELP <path> for the allowed values)"));
  }

  return {};
}

}  // namespace

utils::Expected<Config, utils::Error> LoadConfig(const std::string& path) {
  // Library boundary: yaml-cpp throws exceptions by design
  try {
    // Load YAML file
    YAML::Node root = YAML::LoadFile(path);

    // Convert to JSON for schema validation
    nlohmann::json config_json = DocumentToJson(root);

    // Validate against JSON Schema
    auto validation_result = ValidateConfigSchema(config_json);
    if (!validation_result) {
      return utils::MakeUnexpected(validation_result.error());
    }

    Config config;

    // Parse each section
    if (root["events"]) {
      config.events = ParseEventsConfig(root["events"]);
    }
    if (root["vectors"]) {
      config.vectors = ParseVectorsConfig(root["vectors"]);
    }
    if (root["similarity"]) {
      config.similarity = ParseSimilarityConfig(root["similarity"]);
    }
    if (root["snapshot"]) {
      config.snapshot = ParseSnapshotConfig(root["snapshot"]);
    }
    if (root["performance"]) {
      config.perf = ParsePerformanceConfig(root["performance"]);
    }
    if (root["api"]) {
      config.api = ParseApiConfig(root["api"]);
    }
    if (root["network"]) {
      config.network = ParseNetworkConfig(root["network"]);
    }
    if (root["logging"]) {
      config.logging = ParseLoggingConfig(root["logging"]);
    }
    if (root["cache"]) {
      config.cache = ParseCacheConfig(root["cache"]);
    }
    if (root["security"]) {
      config.security = ParseSecurityConfig(root["security"]);
    }
    if (root["wal"]) {
      config.wal = ParseWalConfig(root["wal"]);
    }

    if (root["replication"]) {
      config.replication = ParseReplicationConfig(root["replication"]);
      // Only the file can tell an omitted role from the default one, and a
      // node that joins replication must not silently start as primary.
      if (config.replication.listen.enable && !root["replication"]["initial_role"]) {
        return utils::MakeUnexpected(
            utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                             "replication.initial_role must be set when replication.listen.enable is true"));
      }
    }

    if (root["memory"]) {
      config.memory = ParseMemoryConfig(root["memory"]);
    }

    // Validate configuration (semantic validation)
    auto semantic_validation = ValidateConfig(config);
    if (!semantic_validation) {
      return utils::MakeUnexpected(semantic_validation.error());
    }

    return config;

  } catch (const InvalidConfigValue& e) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue, e.what()));
  } catch (const YAML::BadFile& e) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigFileNotFound,
                                                  "Failed to open config file: " + std::string(e.what())));
  } catch (const YAML::Exception& e) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigYamlError, "YAML parsing error: " + std::string(e.what())));
  } catch (const std::exception& e) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigParseError, "Configuration error: " + std::string(e.what())));
  }
}

utils::Expected<void, utils::Error> ValidateConfig(const Config& config) {
  const auto require_finite = [](double value, const char* name) -> utils::Expected<void, utils::Error> {
    if (std::isfinite(value)) {
      return {};
    }
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, std::string(name) + " must be finite"));
  };
  for (const auto& [value, name] : {std::pair{config.events.min_support, "events.min_support"},
                                    std::pair{config.events.decay_alpha, "events.decay_alpha"},
                                    std::pair{config.events.temporal_half_life_sec, "events.temporal_half_life_sec"},
                                    std::pair{config.events.seed_recency_floor, "events.seed_recency_floor"},
                                    std::pair{config.events.negative_weight, "events.negative_weight"},
                                    std::pair{config.similarity.fusion_alpha, "similarity.fusion_alpha"},
                                    std::pair{config.similarity.fusion_beta, "similarity.fusion_beta"},
                                    std::pair{config.similarity.adaptive_min_alpha, "similarity.adaptive_min_alpha"},
                                    std::pair{config.similarity.adaptive_max_alpha, "similarity.adaptive_max_alpha"},
                                    std::pair{config.cache.min_query_cost_ms, "cache.min_query_cost_ms"}}) {
    auto finite = require_finite(value, name);
    if (!finite) {
      return finite;
    }
  }

  // Validate events configuration
  if (config.events.ctx_buffer_size == 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "events.ctx_buffer_size must be greater than 0"));
  }
  if (config.events.min_support < 0.0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "events.min_support must not be negative"));
  }
  if (!events::IsValidDecayAlpha(config.events.decay_alpha)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "events.decay_alpha must be between 0.0 and 1.0"));
  }
  if (config.events.temporal_half_life_sec <= 0.0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "events.temporal_half_life_sec must be greater than 0"));
  }
  if (config.events.seed_recency_floor < defaults::kSeedRecencyFloor || config.events.seed_recency_floor > 1.0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "events.seed_recency_floor must be between 1e-6 and 1.0"));
  }
  if (config.events.negative_weight < 0.0 || config.events.negative_weight > 1.0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "events.negative_weight must be between 0.0 and 1.0"));
  }

  // Validate vectors configuration
  if (config.vectors.default_dimension == 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "vectors.default_dimension must be greater than 0"));
  }
  if (config.vectors.distance_metric != "cosine" && config.vectors.distance_metric != "dot" &&
      config.vectors.distance_metric != "l2") {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kConfigInvalidValue,
        "vectors.distance_metric must be one of: cosine, dot, l2 (got: " + config.vectors.distance_metric + ")"));
  }

  // Validate similarity configuration
  if (config.similarity.default_top_k == 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.default_top_k must be greater than 0"));
  }
  if (config.similarity.max_top_k < config.similarity.default_top_k) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.max_top_k must be >= default_top_k"));
  }
  if (config.similarity.fusion_alpha < 0.0 || config.similarity.fusion_alpha > 1.0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.fusion_alpha must be between 0.0 and 1.0"));
  }
  if (config.similarity.fusion_beta < 0.0 || config.similarity.fusion_beta > 1.0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.fusion_beta must be between 0.0 and 1.0"));
  }
  if (config.similarity.fusion_alpha + config.similarity.fusion_beta <= 0.0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "similarity.fusion_alpha and fusion_beta must not both be 0"));
  }
  if (config.similarity.adaptive_min_alpha < 0.0 || config.similarity.adaptive_min_alpha > 1.0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "similarity.adaptive_min_alpha must be between 0.0 and 1.0"));
  }
  if (config.similarity.adaptive_max_alpha < 0.0 || config.similarity.adaptive_max_alpha > 1.0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "similarity.adaptive_max_alpha must be between 0.0 and 1.0"));
  }
  if (config.similarity.adaptive_min_alpha > config.similarity.adaptive_max_alpha) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "similarity.adaptive_min_alpha must be <= adaptive_max_alpha"));
  }
  if (config.similarity.adaptive_maturity_threshold == 0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "similarity.adaptive_maturity_threshold must be greater than 0"));
  }

  // Validate index_type
  const auto& idx_type = config.similarity.index_type;
  if (idx_type != "flat" && idx_type != "ivf" && idx_type != "hnsw") {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "similarity.index_type must be 'flat', 'ivf', or 'hnsw' (got: " + idx_type + ")"));
  }

  // Validate IVF configuration
  if (config.similarity.ivf_enabled || idx_type == "ivf") {
    if (config.similarity.ivf_nprobe == 0) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.ivf_nprobe must be greater than 0"));
    }
    if (config.similarity.ivf_train_threshold == 0) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                    "similarity.ivf_train_threshold must be greater than 0"));
    }
    if (config.similarity.ivf_nlist > 0 && config.similarity.ivf_nprobe > config.similarity.ivf_nlist) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                    "similarity.ivf_nprobe must be <= similarity.ivf_nlist"));
    }
  }

  // Validate HNSW configuration
  if (idx_type == "hnsw") {
    if (config.similarity.hnsw_m < 2) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.hnsw_m must be >= 2"));
    }
    if (config.similarity.hnsw_ef_construction == 0) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                    "similarity.hnsw_ef_construction must be greater than 0"));
    }
    if (config.similarity.hnsw_ef_search == 0) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.hnsw_ef_search must be greater than 0"));
    }
  }

  // Validate snapshot configuration
  if (config.snapshot.interval_sec < 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "snapshot.interval_sec must be >= 0 (0 = disabled)"));
  }
  if (config.snapshot.retain < 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "snapshot.retain must be >= 0"));
  }
  if (config.snapshot.mode != "fork" && config.snapshot.mode != "lock") {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "snapshot.mode must be 'fork' or 'lock' (got: " + config.snapshot.mode + ")"));
  }
  // A default name recovery would not scan could checkpoint the WAL against an unrecoverable file.
  if (!config.snapshot.default_filename.empty() &&
      !storage::snapshot_format::IsRecoverableExtension(
          std::filesystem::path(config.snapshot.default_filename).extension().string())) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "snapshot.default_filename must end in " +
                                                      storage::snapshot_format::RecoverableExtensionList() +
                                                      " (got: " + config.snapshot.default_filename + ")"));
  }

  // Validate performance configuration
  if (config.perf.thread_pool_size < 0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "performance.thread_pool_size must be >= 0 (0 = auto-detect)"));
  }
  if (config.perf.max_connections <= 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "performance.max_connections must be greater than 0"));
  }
  if (config.perf.connection_timeout_sec <= 0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "performance.connection_timeout_sec must be greater than 0"));
  }
  if (config.perf.recv_buffer_size < 1024 || config.perf.recv_buffer_size > 1048576) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "performance.recv_buffer_size must be between 1024 and 1048576"));
  }
  if (config.perf.send_buffer_size < 1024 || config.perf.send_buffer_size > 16777216) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "performance.send_buffer_size must be between 1024 and 16777216"));
  }
  if (config.perf.max_query_length < 1024 || config.perf.max_query_length > 16777216) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "performance.max_query_length must be between 1024 and 16777216"));
  }
  if (config.perf.shutdown_timeout_ms < 100 || config.perf.shutdown_timeout_ms > 60000) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "performance.shutdown_timeout_ms must be between 100 and 60000"));
  }
  if (config.perf.reactor_max_total_buffered_bytes < 1024 * 1024 ||
      config.perf.reactor_max_total_buffered_bytes > 1024 * 1024 * 1024) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "performance.reactor_max_total_buffered_bytes must be between 1048576 and 1073741824"));
  }

  // Validate API configuration
  if (config.api.tcp.enable && (config.api.tcp.port <= 0 || config.api.tcp.port > kMaxPortNumber)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "api.tcp.port must be between 1 and 65535"));
  }
  if (config.api.http.enable && (config.api.http.port <= 0 || config.api.http.port > kMaxPortNumber)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "api.http.port must be between 1 and 65535"));
  }
  if (!config.api.tcp.enable && !config.api.http.enable && config.api.unix_socket.path.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "api: at least one of tcp, http or unix_socket must be enabled"));
  }
  if (config.api.http.timeout_sec < 1 || config.api.http.timeout_sec > 300) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "api.http.timeout_sec must be between 1 and 300"));
  }
  if (config.api.rate_limiting.enable) {
    if (config.api.rate_limiting.capacity <= 0) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "api.rate_limiting.capacity must be greater than 0"));
    }
    if (config.api.rate_limiting.refill_rate <= 0) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                    "api.rate_limiting.refill_rate must be greater than 0"));
    }
    if (config.api.rate_limiting.max_clients <= 0) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                    "api.rate_limiting.max_clients must be greater than 0"));
    }
  }

  // Validate network configuration: the ACL parser skips an entry it cannot read,
  // which would silently narrow access.
  const std::pair<const char*, const std::vector<std::string>*> cidr_lists[] = {
      {"network.allow_cidrs", &config.network.allow_cidrs},
      {"network.monitoring_allow_cidrs", &config.network.monitoring_allow_cidrs},
  };
  for (const auto& [key, cidrs] : cidr_lists) {
    for (const auto& cidr : *cidrs) {
      if (!utils::CIDR::Parse(cidr)) {
        return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                      std::string(key) + " entry is not a valid CIDR: " + cidr));
      }
    }
  }

  // Validate security configuration: a password no client can send over TCP AUTH
  // would lock every write and admin command.
  if (config.security.requirepass.size() > utils::kMaxPasswordBytes) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "security.requirepass exceeds " + std::to_string(utils::kMaxPasswordBytes) + " bytes"));
  }
  if (auto framing = utils::ValidateNoFramingBytes(config.security.requirepass, "security.requirepass")) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue, *framing));
  }

  // Validate logging configuration
  if (!utils::ParseLogLevel(config.logging.level)) {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kConfigInvalidValue,
        "logging.level must be one of: trace, debug, info, warn, error (got: " + config.logging.level + ")"));
  }

  // Validate cache configuration
  if (config.cache.max_memory_bytes == 0 && config.cache.enabled) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "cache.max_memory_mb must be greater than 0 when cache is enabled"));
  }
  if (config.cache.ttl_seconds < 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "cache.ttl_seconds must be >= 0 (0 = no TTL)"));
  }
  if (config.cache.min_query_cost_ms < 0.0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "cache.min_query_cost_ms must be >= 0"));
  }
  if (config.cache.eviction_batch_size <= 0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "cache.eviction_batch_size must be greater than 0"));
  }

  // Validate WAL configuration
  if (config.wal.enabled && config.wal.dir.empty()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "wal.dir must not be empty when wal.enabled is true"));
  }

  // Validate replication configuration
  const auto& replication = config.replication;
  if (replication.listen.bind.empty()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "replication.listen.bind must not be empty"));
  }
  if (std::any_of(replication.listen.bind.begin(), replication.listen.bind.end(),
                  [](char byte) { return static_cast<unsigned char>(byte) >= 0x80; })) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "replication.listen.bind must be ASCII"));
  }
  if (replication.listen.port < 0 || replication.listen.port > kMaxPortNumber) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "replication.listen.port must be between 0 and 65535"));
  }
  // The handshake carries the password behind a 16-bit length.
  if (replication.password.size() > std::numeric_limits<uint16_t>::max()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "replication.password exceeds 65535 bytes"));
  }
  if (replication.timeout_ms < defaults::kReplicationTimeoutMinMs ||
      replication.timeout_ms > defaults::kReplicationTimeoutMaxMs) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "replication.timeout_ms must be between " +
                                                      std::to_string(defaults::kReplicationTimeoutMinMs) + " and " +
                                                      std::to_string(defaults::kReplicationTimeoutMaxMs)));
  }
  for (const auto& [value, name] : {std::pair{replication.wal_retain_mb, "replication.wal_retain_mb"},
                                    std::pair{replication.max_lag_mb, "replication.max_lag_mb"}}) {
    if (value > defaults::kReplicationMbMax) {
      return utils::MakeUnexpected(utils::MakeError(
          utils::ErrorCode::kConfigInvalidValue,
          std::string(name) + " must be between 0 and " + std::to_string(defaults::kReplicationMbMax)));
    }
  }
  if (replication.initial_role != "primary" && replication.initial_role != "replica") {
    return utils::MakeUnexpected(utils::MakeError(
        utils::ErrorCode::kConfigInvalidValue,
        "replication.initial_role must be 'primary' or 'replica' (got: " + replication.initial_role + ")"));
  }
  // The stream ships WAL records as they are, so a replica can only rebuild
  // what the log holds.
  if (replication.listen.enable && !(config.wal.enabled && config.wal.include_vectors)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "replication.listen.enable requires wal.enabled and wal.include_vectors to be true"));
  }

  // Validate memory guard configuration
  if (config.memory.limit_mb > defaults::kMemoryLimitMbMax) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "memory.limit_mb must be between 0 and " + std::to_string(defaults::kMemoryLimitMbMax)));
  }

  return {};
}

std::optional<bool> ParseBoolLiteral(std::string_view text) {
  struct BoolWord {
    std::string_view lower;
    std::string_view capitalised;
    std::string_view upper;
    bool value;
  };
  static constexpr std::array<BoolWord, 6> kWords = {{
      {"true", "True", "TRUE", true},
      {"false", "False", "FALSE", false},
      {"yes", "Yes", "YES", true},
      {"no", "No", "NO", false},
      {"on", "On", "ON", true},
      {"off", "Off", "OFF", false},
  }};
  for (const auto& word : kWords) {
    if (text == word.lower || text == word.capitalised || text == word.upper) {
      return word.value;
    }
  }
  return std::nullopt;
}

}  // namespace nvecd::config
