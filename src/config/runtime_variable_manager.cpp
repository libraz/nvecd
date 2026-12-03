/**
 * @file runtime_variable_manager.cpp
 * @brief Runtime variable manager implementation
 */

#include "config/runtime_variable_manager.h"

#include <spdlog/spdlog.h>

#include <charconv>
#include <cmath>
#include <functional>
#include <optional>
#include <shared_mutex>
#include <string_view>
#include <utility>

#include "cache/similarity_cache_controller.h"
#include "config/config_help.h"
#include "utils/log_level.h"
#include "utils/number_format.h"
#include "utils/structured_log.h"

namespace nvecd::config {

using utils::Error;
using utils::ErrorCode;
using utils::Expected;
using utils::MakeError;
using utils::MakeUnexpected;

namespace {

const char* BoolText(bool value) {
  return value ? "true" : "false";
}

/// A megabyte-valued variable: its upper bound and the typed field it feeds.
struct MegabyteVariable {
  std::string_view name;
  uint64_t max;
  uint64_t& (*field)(Config&);
};

constexpr MegabyteVariable kMegabyteVariables[] = {
    {"replication.wal_retain_mb", defaults::kReplicationMbMax,
     [](Config& config) -> uint64_t& { return config.replication.wal_retain_mb; }},
    {"replication.max_lag_mb", defaults::kReplicationMbMax,
     [](Config& config) -> uint64_t& { return config.replication.max_lag_mb; }},
    {"memory.limit_mb", defaults::kMemoryLimitMbMax,
     [](Config& config) -> uint64_t& { return config.memory.limit_mb; }},
};

const MegabyteVariable* FindMegabyteVariable(std::string_view name) {
  for (const auto& variable : kMegabyteVariables) {
    if (variable.name == name) {
      return &variable;
    }
  }
  return nullptr;
}

/// The cache controller, or the error every cache variable reports without one.
Expected<cache::SimilarityCacheController*, Error> RequireCacheController(
    cache::SimilarityCacheController* controller) {
  if (controller == nullptr) {
    return MakeUnexpected(MakeError(ErrorCode::kInternalError, "Cache controller is not initialized"));
  }
  return controller;
}

/// The node at a dotted path in the configuration tree, or nullptr.
const nlohmann::json* FindNode(const nlohmann::json& tree, std::string_view path) {
  const nlohmann::json* node = &tree;
  while (!path.empty()) {
    const size_t dot = path.find('.');
    const std::string key(path.substr(0, dot));
    path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    if (!node->is_object()) {
      return nullptr;
    }
    const auto child = node->find(key);
    if (child == node->end()) {
      return nullptr;
    }
    node = &*child;
  }
  return node;
}

/// A scalar or string-list leaf as SHOW VARIABLES prints it; nullopt for anything else.
std::optional<std::string> RenderLeaf(const nlohmann::json& leaf) {
  if (leaf.is_string()) {
    return leaf.get<std::string>();
  }
  if (leaf.is_boolean()) {
    return BoolText(leaf.get<bool>());
  }
  if (leaf.is_number_unsigned()) {
    return std::to_string(leaf.get<uint64_t>());
  }
  if (leaf.is_number_integer()) {
    return std::to_string(leaf.get<int64_t>());
  }
  if (leaf.is_number_float()) {
    return utils::FormatShortestDouble(leaf.get<double>());
  }
  if (leaf.is_array()) {
    std::string joined;
    bool first = true;
    for (const auto& element : leaf) {
      if (!element.is_string()) {
        return std::nullopt;
      }
      if (!first) {
        joined += ',';
      }
      first = false;
      joined += element.get<std::string>();
    }
    return joined;
  }
  return std::nullopt;
}

/**
 * @brief The text of one variable, or nullopt when the tree has no such leaf
 *
 * The secrets are rendered from the config, never from the tree that holds them.
 */
std::optional<std::string> ResolveVariable(const Config& config, const nlohmann::json& tree,
                                           const std::string& variable_name) {
  if (variable_name == "security.requirepass") {
    return config.security.requirepass.empty() ? "" : "***";
  }
  if (variable_name == "replication.password") {
    return config.replication.password.empty() ? "" : "***";
  }
  const nlohmann::json* leaf = FindNode(tree, variable_name);
  return leaf == nullptr ? std::nullopt : RenderLeaf(*leaf);
}

}  // namespace

// Mutable variables (can be changed at runtime)
static const std::map<std::string, bool> kVariableMutability = {
    // Logging
    {"logging.level", true},
    {"logging.json", true},   // nvecd uses json bool, not format string
    {"logging.file", false},  // Immutable (requires file handle reopening)

    // Cache
    {"cache.enabled", true},
    {"cache.min_query_cost_ms", true},
    {"cache.ttl_sec", true},
    {"cache.max_memory_mb", false},        // Immutable (memory allocation)
    {"cache.compression_enabled", false},  // Immutable
    {"cache.eviction_batch_size", false},  // Immutable

    // API TCP settings (all immutable - require socket rebind)
    {"api.tcp.enabled", false},
    {"api.tcp.bind", false},
    {"api.tcp.port", false},

    // API HTTP settings (all immutable)
    {"api.http.enabled", false},
    {"api.http.bind", false},
    {"api.http.port", false},
    {"api.http.cors_enabled", false},
    {"api.http.cors_allow_origin", false},

    // API rate limiting
    {"api.rate_limiting.enabled", false},  // Could be mutable in future
    {"api.rate_limiting.capacity", false},
    {"api.rate_limiting.refill_rate", false},
    {"api.rate_limiting.max_clients", false},

    // Event store (all immutable - data structures)
    {"events.context_buffer_size", false},
    {"events.max_contexts", false},
    {"events.retract_on_evict", false},
    {"events.max_neighbors_per_item", false},
    {"events.min_support", false},
    {"events.decay_factor", false},
    {"events.decay_interval_sec", false},
    {"events.dedup_window_sec", false},
    {"events.dedup_cache_size", false},
    {"events.temporal_cooccurrence", false},  // Feature flag (startup-only)
    {"events.negative_signals", false},       // Feature flag (startup-only)

    // Vector store (all immutable)
    {"vectors.index_presize_dimension", false},
    {"vectors.distance_metric", false},

    // Similarity (all immutable)
    {"similarity.fusion_vector_weight", false},
    {"similarity.fusion_event_weight", false},
    {"similarity.default_top_k", false},
    {"similarity.max_top_k", false},
    {"similarity.adaptive_fusion", false},  // Feature flag (startup-only)
    {"similarity.index_type", false},       // Active ANN index (startup-only)

    // Snapshot (all immutable)
    {"snapshot.dir", false},
    {"snapshot.default_filename", false},
    {"snapshot.interval_sec", false},
    {"snapshot.retain", false},
    {"snapshot.mode", false},

    // Performance (all immutable)
    {"performance.thread_pool_size", false},
    {"performance.max_connections", false},
    {"performance.max_connections_per_ip", false},
    {"performance.connection_timeout_sec", false},
    {"performance.recv_buffer_bytes", false},
    {"performance.send_buffer_bytes", false},
    {"performance.max_query_bytes", false},
    {"performance.shutdown_timeout_ms", false},
    {"performance.reactor_max_total_buffered_bytes", false},

    // API HTTP timeout (immutable)
    {"api.http.timeout_sec", false},
    {"api.unix_socket.path", false},
    {"events.temporal_half_life_sec", false},
    {"events.seed_recency_floor", false},
    {"events.negative_weight", false},
    {"similarity.sample_size", false},
    {"similarity.adaptive_min_vector_weight", false},
    {"similarity.adaptive_max_vector_weight", false},
    {"similarity.adaptive_maturity_threshold", false},
    {"similarity.ivf_nlist", false},
    {"similarity.ivf_nprobe", false},
    {"similarity.ivf_train_threshold", false},
    {"similarity.ivf_seal_threshold", false},
    {"similarity.hnsw_m", false},
    {"similarity.hnsw_ef_construction", false},
    {"similarity.hnsw_ef_search", false},
    {"similarity.hnsw_max_elements", false},
    {"network.allow_cidrs", false},
    {"network.monitoring_allow_cidrs", false},
    {"security.requirepass", false},
    {"wal.enabled", false},
    {"wal.dir", false},
    {"wal.max_file_size_bytes", false},
    {"wal.sync_on_write", false},
    {"wal.sync_interval_ms", false},
    {"wal.include_vectors", false},
    {"replication.listen.enabled", false},
    {"replication.listen.bind", false},
    {"replication.listen.port", false},
    {"replication.password", false},
    {"replication.timeout_ms", false},
    {"replication.wal_retain_mb", true},
    {"replication.max_lag_mb", true},
    {"replication.initial_role", false},
    {"memory.limit_mb", true},
};

RuntimeVariableManager::RuntimeVariableManager(ConstructorTag) {}

Expected<std::unique_ptr<RuntimeVariableManager>, Error> RuntimeVariableManager::Create(const Config& initial_config) {
  auto manager = std::make_unique<RuntimeVariableManager>(ConstructorTag{});
  manager->base_config_ = initial_config;
  return manager;
}

Expected<void, Error> RuntimeVariableManager::SetVariable(const std::string& variable_name, const std::string& value) {
  // Check if variable exists
  auto var_iter = kVariableMutability.find(variable_name);
  if (var_iter == kVariableMutability.end()) {
    return MakeUnexpected(MakeError(ErrorCode::kNotFound, "Unknown variable: " + variable_name));
  }

  // Check if variable is mutable
  if (!var_iter->second) {
    return MakeUnexpected(
        MakeError(ErrorCode::kInvalidArgument, "Variable '" + variable_name + "' is immutable (requires restart)"));
  }

  // Parse before changing process-wide component state, then store a canonical
  // representation. CONFIG SHOW and a subsequent CONFIG SET therefore round
  // trip regardless of whether callers used aliases such as "on" or "1".
  Expected<void, Error> result;
  std::string canonical_value;
  std::function<void()> store_typed_value;
  // Serializing the apply + map-update sequence prevents a slower component
  // callback from making the stored configuration disagree with the actual last-applied
  // setting when multiple CONFIG SET requests arrive concurrently.
  std::scoped_lock set_lock(set_mutex_);

  if (variable_name == "logging.level") {
    canonical_value = value;
    result = ApplyLoggingLevel(value);
    store_typed_value = [this, &canonical_value] { base_config_.logging.level = canonical_value; };
  } else if (variable_name == "logging.json") {
    auto json_enabled = ParseBool(variable_name, value);
    if (!json_enabled) {
      return MakeUnexpected(json_enabled.error());
    }
    canonical_value = BoolText(*json_enabled);
    result = ApplyLoggingJson(*json_enabled);
    store_typed_value = [this, json = *json_enabled] { base_config_.logging.json = json; };
  } else if (variable_name == "cache.enabled") {
    auto enabled = ParseBool(variable_name, value);
    if (!enabled) {
      return MakeUnexpected(enabled.error());
    }
    canonical_value = BoolText(*enabled);
    result = ApplyCacheEnabled(*enabled);
    store_typed_value = [this, enabled = *enabled] { base_config_.cache.enabled = enabled; };
  } else if (variable_name == "cache.min_query_cost_ms") {
    auto cost = ParseDouble(variable_name, value, 0.0);
    if (!cost) {
      return MakeUnexpected(cost.error());
    }
    canonical_value = utils::FormatShortestDouble(*cost);
    result = ApplyCacheMinQueryCost(*cost);
    store_typed_value = [this, cost = *cost] { base_config_.cache.min_query_cost_ms = cost; };
  } else if (variable_name == "cache.ttl_sec") {
    auto ttl = ParseInt(variable_name, value, 0);
    if (!ttl) {
      return MakeUnexpected(ttl.error());
    }
    canonical_value = std::to_string(*ttl);
    result = ApplyCacheTtl(*ttl);
    store_typed_value = [this, ttl = *ttl] { base_config_.cache.ttl_sec = ttl; };
  } else if (const MegabyteVariable* megabyte_variable = FindMegabyteVariable(variable_name)) {
    // Taken up by the listener; the bounds are the schema's.
    auto megabytes = ParseInt(variable_name, value, 0, static_cast<int>(megabyte_variable->max));
    if (!megabytes) {
      return MakeUnexpected(megabytes.error());
    }
    canonical_value = std::to_string(*megabytes);
    uint64_t* target = &megabyte_variable->field(base_config_);
    store_typed_value = [target, stored_megabytes = static_cast<uint64_t>(*megabytes)] { *target = stored_megabytes; };
  } else {
    return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, "Variable not implemented: " + variable_name));
  }

  if (!result) {
    return result;
  }

  {
    std::unique_lock lock(mutex_);
    // Keep the typed configuration in step so EffectiveConfig() reports what
    // is applied, not what the server started with.
    store_typed_value();
  }

  // Log the change
  utils::StructuredLog()
      .Event("variable_changed")
      .Field("variable", variable_name)
      .Field("value", canonical_value)
      .Info();

  if (change_listener_) {
    change_listener_(variable_name, canonical_value);
  }

  return {};
}

Expected<std::string, Error> RuntimeVariableManager::GetVariable(const std::string& variable_name) const {
  std::shared_lock lock(mutex_);
  if (kVariableMutability.find(variable_name) == kVariableMutability.end()) {
    return MakeUnexpected(MakeError(ErrorCode::kNotFound, "Unknown variable: " + variable_name));
  }
  auto value = ResolveVariable(base_config_, ConfigToJson(base_config_), variable_name);
  if (!value) {
    return MakeUnexpected(MakeError(ErrorCode::kInternalError, "No value resolver for variable: " + variable_name));
  }
  return *value;
}

Config RuntimeVariableManager::EffectiveConfig() const {
  std::shared_lock lock(mutex_);
  return base_config_;
}

std::map<std::string, VariableInfo> RuntimeVariableManager::GetAllVariables(const std::string& prefix) const {
  std::shared_lock lock(mutex_);
  std::map<std::string, VariableInfo> result;
  const nlohmann::json tree = ConfigToJson(base_config_);

  // Add all known variables
  for (const auto& [name, is_mutable] : kVariableMutability) {
    if (!prefix.empty() && name.find(prefix) != 0) {
      continue;  // Skip if doesn't match prefix
    }

    result[name] = {ResolveVariable(base_config_, tree, name).value_or(std::string{}), is_mutable};
  }

  return result;
}

bool RuntimeVariableManager::IsMutable(const std::string& variable_name) {
  auto var_iter = kVariableMutability.find(variable_name);
  return (var_iter != kVariableMutability.end()) && var_iter->second;
}

void RuntimeVariableManager::SetCacheController(cache::SimilarityCacheController* controller) {
  cache_controller_ = controller;
}

void RuntimeVariableManager::SetChangeListener(ChangeListener listener) {
  std::scoped_lock set_lock(set_mutex_);
  change_listener_ = std::move(listener);
}

// ========== Apply functions ==========

Expected<void, Error> RuntimeVariableManager::ApplyLoggingLevel(const std::string& value) {
  const auto level = utils::ParseLogLevel(value);
  if (!level) {
    return MakeUnexpected(
        MakeError(ErrorCode::kInvalidArgument,
                  InvalidEnumText("logging.level", value, {"trace", "debug", "info", "warn", "error"})));
  }

  spdlog::set_level(*level);
  return {};
}

Expected<void, Error> RuntimeVariableManager::ApplyLoggingJson(bool json) {
  utils::StructuredLog::SetFormat(json ? utils::LogFormat::JSON : utils::LogFormat::TEXT);
  return {};
}

Expected<void, Error> RuntimeVariableManager::ApplyCacheEnabled(bool value) {
  auto controller = RequireCacheController(cache_controller_);
  if (!controller) {
    return MakeUnexpected(controller.error());
  }
  return (*controller)->SetEnabled(value);
}

Expected<void, Error> RuntimeVariableManager::ApplyCacheMinQueryCost(double value) {
  auto controller = RequireCacheController(cache_controller_);
  if (!controller) {
    return MakeUnexpected(controller.error());
  }
  return (*controller)->SetMinQueryCost(value);
}

Expected<void, Error> RuntimeVariableManager::ApplyCacheTtl(int value) {
  auto controller = RequireCacheController(cache_controller_);
  if (!controller) {
    return MakeUnexpected(controller.error());
  }
  return (*controller)->SetTtl(value);
}

// ========== Parse helpers ==========

Expected<bool, Error> RuntimeVariableManager::ParseBool(const std::string& name, const std::string& value) {
  if (const auto boolean = ParseBooleanWord(value)) {
    return *boolean;
  }
  return MakeUnexpected(MakeError(ErrorCode::kInvalidArgument, InvalidBooleanText(name, value)));
}

Expected<int, Error> RuntimeVariableManager::ParseInt(const std::string& name, const std::string& value, int low,
                                                      std::optional<int> high) {
  int result = 0;
  auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (ec != std::errc{} || ptr != value.data() + value.size() || result < low || (high && result > *high)) {
    return MakeUnexpected(
        MakeError(ErrorCode::kInvalidArgument,
                  InvalidRangeText(name, value, std::to_string(low), high ? std::to_string(*high) : std::string())));
  }
  return result;
}

Expected<double, Error> RuntimeVariableManager::ParseDouble(const std::string& name, const std::string& value,
                                                            double low) {
  // std::stod throws on text that is not a number — library boundary catch
  try {
    size_t pos = 0;
    double result = std::stod(value, &pos);
    if (pos == value.size() && std::isfinite(result) && result >= low) {
      return result;
    }
  } catch (const std::exception&) {
  }
  return MakeUnexpected(
      MakeError(ErrorCode::kInvalidArgument, InvalidRangeText(name, value, utils::FormatShortestDouble(low))));
}

}  // namespace nvecd::config
