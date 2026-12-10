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
#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "config/embedded_schema.h"
#include "utils/error.h"
#include "utils/structured_log.h"

using nlohmann::json;
using nlohmann::json_schema::json_validator;

namespace nvecd::config {

namespace {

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
    nlohmann::json json_object = nlohmann::json::object();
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
  auto parsed_schema = ParseEmbeddedSchema();
  if (!parsed_schema) {
    return utils::MakeUnexpected(parsed_schema.error());
  }
  const json& schema_json = *parsed_schema;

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
        .Event(utils::kLogConfigSecretFromEnv)
        .Field(utils::kLogFieldKey, secret.key)
        .Field(utils::kLogFieldEnvVar, secret.source)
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
    utils::StructuredLog().Event(utils::kLogConfigValidated).Field(utils::kLogFieldPath, path).Info();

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
