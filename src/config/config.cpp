/**
 * @file config.cpp
 * @brief Configuration parser implementation for nvecd
 */

#include "config/config.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>
#include <optional>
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

/// True when @p value lies below @p low or above @p high (NaN is not outside).
template <typename T>
bool OutsideRange(T value, T low, T high) {
  return value < low || value > high;
}

/// A value outside its range, worded as SET and the schema check word it.
utils::Error RangeError(std::string_view name, const nlohmann::json& given, std::string_view low,
                        std::string_view high = {}) {
  return utils::MakeError(utils::ErrorCode::kConfigInvalidValue, InvalidRangeText(name, given.dump(), low, high));
}

/// A value outside a closed set, worded as SET and the schema check word it.
utils::Error EnumError(std::string_view name, std::string_view given, const std::vector<std::string_view>& allowed) {
  return utils::MakeError(utils::ErrorCode::kConfigInvalidValue, InvalidEnumText(name, given, allowed));
}

/// A schema bound as SET words it: an integral float prints without its fraction.
std::string BoundText(const nlohmann::json& bound) {
  constexpr double kExactIntegerLimit = 9007199254740992.0;  // 2^53
  if (bound.is_number_float()) {
    const double value = bound.get<double>();
    if (std::floor(value) == value && std::fabs(value) < kExactIntegerLimit) {
      return std::to_string(static_cast<int64_t>(value));
    }
  }
  return bound.dump();
}

/**
 * @brief Schema error handler that words minimum, maximum and enum failures with the range and enum templates
 *
 * Keeps the first failure only, as the throwing handler does. A failure of any other keyword, or one
 * under an array element, keeps the library's own text.
 */
class ConfigSchemaErrorHandler : public nlohmann::json_schema::error_handler {
 public:
  explicit ConfigSchemaErrorHandler(const nlohmann::json& schema) : schema_(schema) {}

  void error(const nlohmann::json::json_pointer& ptr, const nlohmann::json& instance,
             const std::string& message) override {
    if (failed_) {
      return;
    }
    failed_ = true;
    if (auto worded = Word(ptr, instance, message)) {
      text_ = *worded;
      worded_ = true;
      return;
    }
    text_ = "At " + ptr.to_string() + " of " + instance.dump() + " - " + message;
  }

  bool failed() const { return failed_; }
  bool worded() const { return worded_; }
  const std::string& text() const { return text_; }

 private:
  std::optional<std::string> Word(nlohmann::json::json_pointer ptr, const nlohmann::json& instance,
                                  const std::string& message) const {
    std::vector<std::string> keys;
    while (!ptr.empty()) {
      keys.insert(keys.begin(), ptr.back());
      ptr.pop_back();
    }
    const nlohmann::json* leaf = &schema_;
    std::string name;
    for (const auto& key : keys) {
      auto properties = leaf->find("properties");
      if (properties == leaf->end() || !properties->contains(key)) {
        return std::nullopt;
      }
      leaf = &(*properties)[key];
      name += (name.empty() ? "" : ".") + key;
    }
    if (name.empty()) {
      return std::nullopt;
    }
    const bool out_of_range =
        message.rfind("instance exceeds maximum of ", 0) == 0 || message.rfind("instance is below minimum of ", 0) == 0;
    if (out_of_range && leaf->contains("minimum")) {
      const std::string high = leaf->contains("maximum") ? BoundText((*leaf)["maximum"]) : std::string();
      return InvalidRangeText(name, instance.dump(), BoundText((*leaf)["minimum"]), high);
    }
    if (message == "instance not found in required enum" && instance.is_string() && leaf->contains("enum")) {
      std::vector<std::string> words;
      for (const auto& word : (*leaf)["enum"]) {
        if (!word.is_string()) {
          return std::nullopt;
        }
        words.push_back(word.get<std::string>());
      }
      return InvalidEnumText(name, instance.get<std::string>(),
                             std::vector<std::string_view>(words.begin(), words.end()));
    }
    return std::nullopt;
  }

  const nlohmann::json& schema_;
  bool failed_ = false;
  bool worded_ = false;
  std::string text_;
};

/**
 * @brief Convert YAML node to JSON (recursive)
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

  /**
   * @brief Set @p out from @p key when the key is present; leave it untouched otherwise
   * @throws InvalidConfigValue when the value does not fit the type of @p out
   */
  template <typename T>
  void Assign(const char* key, T& out) const {
    if (node_[key]) {
      out = As<T>(key);
    }
  }

 private:
  const YAML::Node node_;
  const std::string section_;
};

/// Append every element of @p sequence to @p out; anything that is not a sequence is ignored.
void AppendStringSequence(const YAML::Node& sequence, std::vector<std::string>& out) {
  if (!sequence || !sequence.IsSequence()) {
    return;
  }
  for (const auto& item : sequence) {
    out.push_back(item.as<std::string>());
  }
}

/// Parse @p root[@p key] into @p out with @p parse when the section is present.
template <typename Section, typename Parser>
void ParseSectionIfPresent(const YAML::Node& root, const char* key, Section& out, Parser parse) {
  if (root[key]) {
    out = parse(root[key]);
  }
}

/**
 * @brief Parse events configuration
 */
EventsConfig ParseEventsConfig(const YAML::Node& node) {
  EventsConfig config;
  const ScalarReader read(node, "events");

  read.Assign("context_buffer_size", config.context_buffer_size);
  read.Assign("max_contexts", config.max_contexts);
  read.Assign("retract_on_evict", config.retract_on_evict);
  read.Assign("max_neighbors_per_item", config.max_neighbors_per_item);
  read.Assign("min_support", config.min_support);
  read.Assign("decay_interval_sec", config.decay_interval_sec);
  read.Assign("decay_factor", config.decay_factor);
  read.Assign("dedup_window_sec", config.dedup_window_sec);
  read.Assign("dedup_cache_size", config.dedup_cache_size);
  read.Assign("temporal_cooccurrence", config.temporal_cooccurrence);
  read.Assign("temporal_half_life_sec", config.temporal_half_life_sec);
  read.Assign("seed_recency_floor", config.seed_recency_floor);
  read.Assign("negative_signals", config.negative_signals);
  read.Assign("negative_weight", config.negative_weight);

  return config;
}

/**
 * @brief Parse vectors configuration
 */
VectorsConfig ParseVectorsConfig(const YAML::Node& node) {
  VectorsConfig config;
  const ScalarReader read(node, "vectors");

  read.Assign("index_presize_dimension", config.index_presize_dimension);
  read.Assign("distance_metric", config.distance_metric);

  return config;
}

/**
 * @brief Parse similarity configuration
 */
SimilarityConfig ParseSimilarityConfig(const YAML::Node& node) {
  SimilarityConfig config;
  const ScalarReader read(node, "similarity");

  read.Assign("default_top_k", config.default_top_k);
  read.Assign("max_top_k", config.max_top_k);
  read.Assign("fusion_vector_weight", config.fusion_vector_weight);
  read.Assign("fusion_event_weight", config.fusion_event_weight);
  read.Assign("sample_size", config.sample_size);
  read.Assign("adaptive_fusion", config.adaptive_fusion);
  read.Assign("adaptive_min_vector_weight", config.adaptive_min_vector_weight);
  read.Assign("adaptive_max_vector_weight", config.adaptive_max_vector_weight);
  read.Assign("adaptive_maturity_threshold", config.adaptive_maturity_threshold);
  read.Assign("index_type", config.index_type);
  read.Assign("ivf_nlist", config.ivf_nlist);
  read.Assign("ivf_nprobe", config.ivf_nprobe);
  read.Assign("ivf_train_threshold", config.ivf_train_threshold);
  read.Assign("ivf_seal_threshold", config.ivf_seal_threshold);
  read.Assign("hnsw_m", config.hnsw_m);
  read.Assign("hnsw_ef_construction", config.hnsw_ef_construction);
  read.Assign("hnsw_ef_search", config.hnsw_ef_search);
  read.Assign("hnsw_max_elements", config.hnsw_max_elements);

  return config;
}

/**
 * @brief Parse snapshot configuration
 */
SnapshotConfig ParseSnapshotConfig(const YAML::Node& node) {
  SnapshotConfig config;
  const ScalarReader read(node, "snapshot");

  read.Assign("dir", config.dir);
  read.Assign("default_filename", config.default_filename);
  read.Assign("interval_sec", config.interval_sec);
  read.Assign("retain", config.retain);
  read.Assign("mode", config.mode);

  return config;
}

/**
 * @brief Parse performance configuration
 */
PerformanceConfig ParsePerformanceConfig(const YAML::Node& node) {
  PerformanceConfig config;
  const ScalarReader read(node, "performance");

  read.Assign("thread_pool_size", config.thread_pool_size);
  read.Assign("max_connections", config.max_connections);
  read.Assign("max_connections_per_ip", config.max_connections_per_ip);
  read.Assign("connection_timeout_sec", config.connection_timeout_sec);
  read.Assign("recv_buffer_bytes", config.recv_buffer_bytes);
  read.Assign("send_buffer_bytes", config.send_buffer_bytes);
  read.Assign("max_query_bytes", config.max_query_bytes);
  read.Assign("shutdown_timeout_ms", config.shutdown_timeout_ms);
  read.Assign("reactor_max_total_buffered_bytes", config.reactor_max_total_buffered_bytes);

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
    read.Assign("enabled", config.tcp.enabled);
    read.Assign("bind", config.tcp.bind);
    read.Assign("port", config.tcp.port);
  }

  // HTTP configuration
  if (node["http"]) {
    const auto& http_node = node["http"];
    const ScalarReader read(http_node, "api.http");
    read.Assign("enabled", config.http.enabled);
    read.Assign("bind", config.http.bind);
    read.Assign("port", config.http.port);
    read.Assign("cors_enabled", config.http.cors_enabled);
    read.Assign("cors_allow_origin", config.http.cors_allow_origin);
    read.Assign("timeout_sec", config.http.timeout_sec);
  }

  // Unix socket configuration
  if (node["unix_socket"]) {
    ScalarReader(node["unix_socket"], "api.unix_socket").Assign("path", config.unix_socket.path);
  }

  // Rate limiting configuration
  if (node["rate_limiting"]) {
    const auto& rl_node = node["rate_limiting"];
    const ScalarReader read(rl_node, "api.rate_limiting");
    read.Assign("enabled", config.rate_limiting.enabled);
    read.Assign("capacity", config.rate_limiting.capacity);
    read.Assign("refill_rate", config.rate_limiting.refill_rate);
    read.Assign("max_clients", config.rate_limiting.max_clients);
  }

  return config;
}

/**
 * @brief Parse network configuration
 */
NetworkConfig ParseNetworkConfig(const YAML::Node& node) {
  NetworkConfig config;

  // A listed value replaces the loopback default; an explicit empty list denies all.
  if (node["allow_cidrs"]) {
    config.allow_cidrs.clear();
  }
  AppendStringSequence(node["allow_cidrs"], config.allow_cidrs);
  AppendStringSequence(node["monitoring_allow_cidrs"], config.monitoring_allow_cidrs);

  return config;
}

/**
 * @brief Parse logging configuration
 */
LoggingConfig ParseLoggingConfig(const YAML::Node& node) {
  LoggingConfig config;
  const ScalarReader read(node, "logging");

  read.Assign("level", config.level);
  read.Assign("json", config.json);
  read.Assign("file", config.file);

  return config;
}

/**
 * @brief Parse cache configuration
 */
CacheConfig ParseCacheConfig(const YAML::Node& node) {
  CacheConfig config;
  const ScalarReader read(node, "cache");

  read.Assign("enabled", config.enabled);
  if (node["max_memory_mb"]) {
    // Convert MB to bytes
    config.max_memory_bytes = static_cast<size_t>(read.As<int>("max_memory_mb")) * defaults::kBytesPerMB;
  }
  read.Assign("min_query_cost_ms", config.min_query_cost_ms);
  read.Assign("ttl_sec", config.ttl_sec);
  read.Assign("compression_enabled", config.compression_enabled);
  read.Assign("eviction_batch_size", config.eviction_batch_size);

  return config;
}

/**
 * @brief Parse security configuration
 */
SecurityConfig ParseSecurityConfig(const YAML::Node& node) {
  SecurityConfig config;
  ScalarReader(node, "security").Assign("requirepass", config.requirepass);
  return config;
}

/**
 * @brief Parse WAL configuration
 */
WalConfig ParseWalConfig(const YAML::Node& node) {
  WalConfig config;
  const ScalarReader read(node, "wal");

  read.Assign("enabled", config.enabled);
  read.Assign("dir", config.dir);
  read.Assign("max_file_size_bytes", config.max_file_size_bytes);
  read.Assign("sync_on_write", config.sync_on_write);
  read.Assign("sync_interval_ms", config.sync_interval_ms);
  read.Assign("include_vectors", config.include_vectors);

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
    listen_read.Assign("enabled", config.listen.enabled);
    listen_read.Assign("bind", config.listen.bind);
    listen_read.Assign("port", config.listen.port);
  }
  read.Assign("password", config.password);
  read.Assign("timeout_ms", config.timeout_ms);
  read.Assign("wal_retain_mb", config.wal_retain_mb);
  read.Assign("max_lag_mb", config.max_lag_mb);
  read.Assign("initial_role", config.initial_role);

  return config;
}

/**
 * @brief Parse memory guard configuration
 */
MemoryConfig ParseMemoryConfig(const YAML::Node& node) {
  MemoryConfig config;
  ScalarReader(node, "memory").Assign("limit_mb", config.limit_mb);
  return config;
}

/**
 * @brief Validate configuration against JSON Schema
 *
 * @param config_json JSON representation of configuration
 * @return Expected<void, Error> with success or validation error
 */
utils::Expected<void, utils::Error> ValidateConfigSchema(const nlohmann::json& config_json) {
  // Parse embedded schema using non-throwing variant
  auto schema_json = json::parse(kConfigSchemaJson, nullptr, false);
  if (schema_json.is_discarded()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "Failed to parse embedded JSON schema"));
  }

  // The validator throws on a schema it cannot read, not on a failing document — library boundary catch
  ConfigSchemaErrorHandler handler(schema_json);
  try {
    json_validator validator;
    validator.set_root_schema(schema_json);
    validator.validate(config_json, handler);
  } catch (const std::exception& e) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError,
                                                  "Failed to load embedded JSON schema: " + std::string(e.what())));
  }
  if (!handler.failed()) {
    utils::StructuredLog().Event("config_validation").Field("status", "passed").Info();
    return {};
  }
  // A worded failure reads exactly as SET reports the same value.
  if (handler.worded()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigValidationError,
                                                  "Configuration validation failed: " + handler.text()));
  }
  // One line: the message travels as a single-line ERROR reply from CONFIG VERIFY.
  std::string detail = handler.text();
  std::replace(detail.begin(), detail.end(), '\n', ' ');
  std::replace(detail.begin(), detail.end(), '\r', ' ');
  while (!detail.empty() && detail.back() == ' ') {
    detail.pop_back();
  }
  return utils::MakeUnexpected(utils::MakeError(
      utils::ErrorCode::kConfigValidationError,
      "Configuration validation failed: " + detail + " (see CONFIG HELP <path> for the allowed values)"));
}

}  // namespace

std::optional<std::string> ProcessEnvironment(const char* name) {
  const char* value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value);
}

std::vector<EnvironmentSecret> ApplyEnvironmentSecrets(Config& config, const EnvironmentLookup& lookup) {
  std::vector<EnvironmentSecret> applied;
  const auto apply = [&lookup, &applied](const char* variable, const char* key, std::string& target) {
    auto value = lookup(variable);
    if (!value || value->empty()) {
      return;
    }
    target = std::move(*value);
    applied.push_back({key, variable});
  };
  apply("NVECD_SECURITY_REQUIREPASS", "security.requirepass", config.security.requirepass);
  apply("NVECD_REPLICATION_PASSWORD", "replication.password", config.replication.password);
  return applied;
}

void LogEnvironmentSecrets(const std::vector<EnvironmentSecret>& secrets) {
  for (const auto& secret : secrets) {
    utils::StructuredLog()
        .Event("config_secret_from_env")
        .Field("key", secret.key)
        .Field("source", secret.source)
        .Info();
  }
}

utils::Expected<Config, utils::Error> LoadConfig(const std::string& path, const EnvironmentLookup& lookup,
                                                 std::vector<EnvironmentSecret>* secrets_used) {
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
    ParseSectionIfPresent(root, "events", config.events, ParseEventsConfig);
    ParseSectionIfPresent(root, "vectors", config.vectors, ParseVectorsConfig);
    ParseSectionIfPresent(root, "similarity", config.similarity, ParseSimilarityConfig);
    ParseSectionIfPresent(root, "snapshot", config.snapshot, ParseSnapshotConfig);
    ParseSectionIfPresent(root, "performance", config.perf, ParsePerformanceConfig);
    ParseSectionIfPresent(root, "api", config.api, ParseApiConfig);
    ParseSectionIfPresent(root, "network", config.network, ParseNetworkConfig);
    ParseSectionIfPresent(root, "logging", config.logging, ParseLoggingConfig);
    ParseSectionIfPresent(root, "cache", config.cache, ParseCacheConfig);
    ParseSectionIfPresent(root, "security", config.security, ParseSecurityConfig);
    ParseSectionIfPresent(root, "wal", config.wal, ParseWalConfig);

    if (root["replication"]) {
      config.replication = ParseReplicationConfig(root["replication"]);
      // Only the file can tell an omitted role from the default one, and a
      // node that joins replication must not silently start as primary.
      if (config.replication.listen.enabled && !root["replication"]["initial_role"]) {
        return utils::MakeUnexpected(
            utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                             "replication.initial_role must be set when replication.listen.enabled is true"));
      }
    }

    ParseSectionIfPresent(root, "memory", config.memory, ParseMemoryConfig);

    auto applied = ApplyEnvironmentSecrets(config, lookup);
    if (secrets_used != nullptr) {
      *secrets_used = std::move(applied);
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
  for (const auto& [value, name] :
       {std::pair{config.events.min_support, "events.min_support"},
        std::pair{config.events.decay_factor, "events.decay_factor"},
        std::pair{config.events.temporal_half_life_sec, "events.temporal_half_life_sec"},
        std::pair{config.events.seed_recency_floor, "events.seed_recency_floor"},
        std::pair{config.events.negative_weight, "events.negative_weight"},
        std::pair{config.similarity.fusion_vector_weight, "similarity.fusion_vector_weight"},
        std::pair{config.similarity.fusion_event_weight, "similarity.fusion_event_weight"},
        std::pair{config.similarity.adaptive_min_vector_weight, "similarity.adaptive_min_vector_weight"},
        std::pair{config.similarity.adaptive_max_vector_weight, "similarity.adaptive_max_vector_weight"},
        std::pair{config.cache.min_query_cost_ms, "cache.min_query_cost_ms"}}) {
    auto finite = require_finite(value, name);
    if (!finite) {
      return finite;
    }
  }

  // Validate events configuration
  if (config.events.context_buffer_size == 0) {
    return utils::MakeUnexpected(RangeError("events.context_buffer_size", config.events.context_buffer_size, "1"));
  }
  if (config.events.min_support < 0.0) {
    return utils::MakeUnexpected(RangeError("events.min_support", config.events.min_support, "0"));
  }
  if (!events::IsValidDecayAlpha(config.events.decay_factor)) {
    return utils::MakeUnexpected(RangeError("events.decay_factor", config.events.decay_factor, "0", "1"));
  }
  if (config.events.temporal_half_life_sec <= 0.0) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "events.temporal_half_life_sec must be greater than 0"));
  }
  if (OutsideRange(config.events.seed_recency_floor, defaults::kSeedRecencyFloor, 1.0)) {
    return utils::MakeUnexpected(
        RangeError("events.seed_recency_floor", config.events.seed_recency_floor, "1e-06", "1"));
  }
  if (OutsideRange(config.events.negative_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(RangeError("events.negative_weight", config.events.negative_weight, "0", "1"));
  }

  // Validate vectors configuration
  if (config.vectors.index_presize_dimension == 0) {
    return utils::MakeUnexpected(
        RangeError("vectors.index_presize_dimension", config.vectors.index_presize_dimension, "1"));
  }
  if (config.vectors.distance_metric != "cosine" && config.vectors.distance_metric != "dot" &&
      config.vectors.distance_metric != "l2") {
    return utils::MakeUnexpected(
        EnumError("vectors.distance_metric", config.vectors.distance_metric, {"cosine", "dot", "l2"}));
  }

  // Validate similarity configuration
  if (config.similarity.default_top_k == 0) {
    return utils::MakeUnexpected(RangeError("similarity.default_top_k", config.similarity.default_top_k, "1"));
  }
  if (config.similarity.max_top_k < config.similarity.default_top_k) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.max_top_k must be >= default_top_k"));
  }
  if (OutsideRange(config.similarity.fusion_vector_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(
        RangeError("similarity.fusion_vector_weight", config.similarity.fusion_vector_weight, "0", "1"));
  }
  if (OutsideRange(config.similarity.fusion_event_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(
        RangeError("similarity.fusion_event_weight", config.similarity.fusion_event_weight, "0", "1"));
  }
  if (config.similarity.fusion_vector_weight + config.similarity.fusion_event_weight <= 0.0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "similarity.fusion_vector_weight and fusion_event_weight must not both be 0"));
  }
  if (OutsideRange(config.similarity.adaptive_min_vector_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(
        RangeError("similarity.adaptive_min_vector_weight", config.similarity.adaptive_min_vector_weight, "0", "1"));
  }
  if (OutsideRange(config.similarity.adaptive_max_vector_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(
        RangeError("similarity.adaptive_max_vector_weight", config.similarity.adaptive_max_vector_weight, "0", "1"));
  }
  if (config.similarity.adaptive_min_vector_weight > config.similarity.adaptive_max_vector_weight) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "similarity.adaptive_min_vector_weight must be <= adaptive_max_vector_weight"));
  }
  if (config.similarity.adaptive_maturity_threshold == 0) {
    return utils::MakeUnexpected(
        RangeError("similarity.adaptive_maturity_threshold", config.similarity.adaptive_maturity_threshold, "1"));
  }

  // Validate index_type
  const auto& idx_type = config.similarity.index_type;
  if (idx_type != "flat" && idx_type != "ivf" && idx_type != "hnsw") {
    return utils::MakeUnexpected(EnumError("similarity.index_type", idx_type, {"hnsw", "ivf", "flat"}));
  }

  // Validate IVF configuration
  if (idx_type == "ivf") {
    if (config.similarity.ivf_nprobe == 0) {
      return utils::MakeUnexpected(RangeError("similarity.ivf_nprobe", config.similarity.ivf_nprobe, "1"));
    }
    if (config.similarity.ivf_train_threshold == 0) {
      return utils::MakeUnexpected(
          RangeError("similarity.ivf_train_threshold", config.similarity.ivf_train_threshold, "1"));
    }
    if (config.similarity.ivf_nlist > 0 && config.similarity.ivf_nprobe > config.similarity.ivf_nlist) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                    "similarity.ivf_nprobe must be <= similarity.ivf_nlist"));
    }
  }

  // Validate HNSW configuration
  if (idx_type == "hnsw") {
    if (config.similarity.hnsw_m < 2) {
      return utils::MakeUnexpected(RangeError("similarity.hnsw_m", config.similarity.hnsw_m, "2"));
    }
    if (config.similarity.hnsw_ef_construction == 0) {
      return utils::MakeUnexpected(
          RangeError("similarity.hnsw_ef_construction", config.similarity.hnsw_ef_construction, "1"));
    }
    if (config.similarity.hnsw_ef_search == 0) {
      return utils::MakeUnexpected(RangeError("similarity.hnsw_ef_search", config.similarity.hnsw_ef_search, "1"));
    }
  }

  // Validate snapshot configuration
  if (config.snapshot.interval_sec < 0) {
    return utils::MakeUnexpected(RangeError("snapshot.interval_sec", config.snapshot.interval_sec, "0"));
  }
  if (config.snapshot.retain < 0) {
    return utils::MakeUnexpected(RangeError("snapshot.retain", config.snapshot.retain, "0"));
  }
  if (config.snapshot.mode != "fork" && config.snapshot.mode != "lock") {
    return utils::MakeUnexpected(EnumError("snapshot.mode", config.snapshot.mode, {"fork", "lock"}));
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
    return utils::MakeUnexpected(RangeError("performance.thread_pool_size", config.perf.thread_pool_size, "0"));
  }
  if (config.perf.max_connections <= 0) {
    return utils::MakeUnexpected(RangeError("performance.max_connections", config.perf.max_connections, "1"));
  }
  if (config.perf.connection_timeout_sec <= 0) {
    return utils::MakeUnexpected(
        RangeError("performance.connection_timeout_sec", config.perf.connection_timeout_sec, "1"));
  }
  if (OutsideRange(config.perf.recv_buffer_bytes, 1024, 1048576)) {
    return utils::MakeUnexpected(
        RangeError("performance.recv_buffer_bytes", config.perf.recv_buffer_bytes, "1024", "1048576"));
  }
  if (OutsideRange(config.perf.send_buffer_bytes, 1024, 16777216)) {
    return utils::MakeUnexpected(
        RangeError("performance.send_buffer_bytes", config.perf.send_buffer_bytes, "1024", "16777216"));
  }
  if (OutsideRange(config.perf.max_query_bytes, 1024, 16777216)) {
    return utils::MakeUnexpected(
        RangeError("performance.max_query_bytes", config.perf.max_query_bytes, "1024", "16777216"));
  }
  if (OutsideRange(config.perf.shutdown_timeout_ms, 100, 60000)) {
    return utils::MakeUnexpected(
        RangeError("performance.shutdown_timeout_ms", config.perf.shutdown_timeout_ms, "100", "60000"));
  }
  if (OutsideRange(config.perf.reactor_max_total_buffered_bytes, static_cast<int>(defaults::kBytesPerMB),
                   1024 * static_cast<int>(defaults::kBytesPerMB))) {
    return utils::MakeUnexpected(RangeError("performance.reactor_max_total_buffered_bytes",
                                            config.perf.reactor_max_total_buffered_bytes, "1048576", "1073741824"));
  }

  // Validate API configuration
  if (config.api.tcp.enabled && (config.api.tcp.port <= 0 || config.api.tcp.port > kMaxPortNumber)) {
    return utils::MakeUnexpected(RangeError("api.tcp.port", config.api.tcp.port, "1", "65535"));
  }
  if (config.api.http.enabled && (config.api.http.port <= 0 || config.api.http.port > kMaxPortNumber)) {
    return utils::MakeUnexpected(RangeError("api.http.port", config.api.http.port, "1", "65535"));
  }
  if (!config.api.tcp.enabled && !config.api.http.enabled && config.api.unix_socket.path.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "api: at least one of tcp, http or unix_socket must be enabled"));
  }
  if (OutsideRange(config.api.http.timeout_sec, 1, 300)) {
    return utils::MakeUnexpected(RangeError("api.http.timeout_sec", config.api.http.timeout_sec, "1", "300"));
  }
  if (config.api.rate_limiting.enabled) {
    if (config.api.rate_limiting.capacity <= 0) {
      return utils::MakeUnexpected(RangeError("api.rate_limiting.capacity", config.api.rate_limiting.capacity, "1"));
    }
    if (config.api.rate_limiting.refill_rate <= 0) {
      return utils::MakeUnexpected(
          RangeError("api.rate_limiting.refill_rate", config.api.rate_limiting.refill_rate, "1"));
    }
    if (config.api.rate_limiting.max_clients <= 0) {
      return utils::MakeUnexpected(
          RangeError("api.rate_limiting.max_clients", config.api.rate_limiting.max_clients, "1"));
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
    return utils::MakeUnexpected(
        EnumError("logging.level", config.logging.level, {"trace", "debug", "info", "warn", "error"}));
  }

  // Validate cache configuration
  if (config.cache.max_memory_bytes == 0 && config.cache.enabled) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "cache.max_memory_mb must be greater than 0 when cache is enabled"));
  }
  if (config.cache.ttl_sec < 0) {
    return utils::MakeUnexpected(RangeError("cache.ttl_sec", config.cache.ttl_sec, "0"));
  }
  if (config.cache.min_query_cost_ms < 0.0) {
    return utils::MakeUnexpected(RangeError("cache.min_query_cost_ms", config.cache.min_query_cost_ms, "0"));
  }
  if (config.cache.eviction_batch_size <= 0) {
    return utils::MakeUnexpected(RangeError("cache.eviction_batch_size", config.cache.eviction_batch_size, "1"));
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
  if (OutsideRange(replication.listen.port, 0, kMaxPortNumber)) {
    return utils::MakeUnexpected(RangeError("replication.listen.port", replication.listen.port, "0", "65535"));
  }
  // The handshake carries the password behind a 16-bit length.
  if (replication.password.size() > std::numeric_limits<uint16_t>::max()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "replication.password exceeds 65535 bytes"));
  }
  if (OutsideRange(replication.timeout_ms, defaults::kReplicationTimeoutMinMs, defaults::kReplicationTimeoutMaxMs)) {
    return utils::MakeUnexpected(RangeError("replication.timeout_ms", replication.timeout_ms,
                                            std::to_string(defaults::kReplicationTimeoutMinMs),
                                            std::to_string(defaults::kReplicationTimeoutMaxMs)));
  }
  for (const auto& [value, name] : {std::pair{replication.wal_retain_mb, "replication.wal_retain_mb"},
                                    std::pair{replication.max_lag_mb, "replication.max_lag_mb"}}) {
    if (value > defaults::kReplicationMbMax) {
      return utils::MakeUnexpected(RangeError(name, value, "0", std::to_string(defaults::kReplicationMbMax)));
    }
  }
  if (replication.initial_role != "primary" && replication.initial_role != "replica") {
    return utils::MakeUnexpected(
        EnumError("replication.initial_role", replication.initial_role, {"primary", "replica"}));
  }
  // The stream ships WAL records as they are, so a replica can only rebuild
  // what the log holds.
  if (replication.listen.enabled && !(config.wal.enabled && config.wal.include_vectors)) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "replication.listen.enabled requires wal.enabled and wal.include_vectors to be true"));
  }

  // Validate memory guard configuration
  if (config.memory.limit_mb > defaults::kMemoryLimitMbMax) {
    return utils::MakeUnexpected(
        RangeError("memory.limit_mb", config.memory.limit_mb, "0", std::to_string(defaults::kMemoryLimitMbMax)));
  }

  return {};
}

std::optional<bool> ParseBooleanWord(std::string_view text) {
  for (size_t index = 0; index < kBooleanWords.size(); ++index) {
    const std::string_view word = kBooleanWords[index];
    if (word.size() == text.size() && std::equal(word.begin(), word.end(), text.begin(), [](char lhs, char rhs) {
          return lhs == std::tolower(static_cast<unsigned char>(rhs));
        })) {
      return index % 2 == 0;
    }
  }
  return std::nullopt;
}

std::string InvalidEnumText(std::string_view name, std::string_view given,
                            const std::vector<std::string_view>& allowed) {
  std::string text = "Invalid " + std::string(name) + " value: " + std::string(given) + " (must be ";
  for (size_t index = 0; index < allowed.size(); ++index) {
    if (index > 0) {
      text += index + 1 == allowed.size() ? " or " : ", ";
    }
    text += allowed[index];
  }
  return text + ")";
}

std::string InvalidBooleanText(std::string_view name, std::string_view given) {
  return InvalidEnumText(name, given, std::vector<std::string_view>(kBooleanWords.begin(), kBooleanWords.end()));
}

std::string InvalidRangeText(std::string_view name, std::string_view given, std::string_view lo, std::string_view hi) {
  std::string text = "Invalid " + std::string(name) + ": " + std::string(given) + " (must be " + std::string(lo);
  text += hi.empty() ? std::string(" or greater") : " to " + std::string(hi);
  return text + ")";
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
