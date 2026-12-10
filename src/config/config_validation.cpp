/**
 * @file config_validation.cpp
 * @brief Semantic invariants of a built Config, independent of where it came from
 */

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "storage/snapshot_format.h"
#include "utils/error.h"
#include "utils/log_level.h"
#include "utils/network_utils.h"
#include "utils/number_format.h"
#include "utils/wire_limits.h"
#include "vectors/ann_index_factory.h"
#include "vectors/distance.h"

namespace nvecd::config {

namespace {

constexpr int kMaxPortNumber = 65535;  // Maximum TCP/UDP port number

/// True when @p word is a logging.level word.
constexpr bool IsLogLevelWord(std::string_view word) {
  for (const auto& entry : utils::kLogLevelWords) {
    if (entry.first == word) {
      return true;
    }
  }
  return false;
}
static_assert(IsLogLevelWord(defaults::kLoggingLevel), "logging.level defaults to one of its words");

/// True when @p value lies below @p low or above @p high (NaN is not outside).
template <typename T>
bool OutsideRange(T value, T low, T high) {
  return value < low || value > high;
}

/// A numeric bound as SET and the schema check word it.
template <typename T>
std::string RangeBound(T bound) {
  if constexpr (std::is_floating_point_v<T>) {
    return utils::FormatShortestDouble(bound);
  } else {
    return std::to_string(bound);
  }
}

/// A value outside its range, worded as SET and the schema check word it.
utils::Error RangeError(std::string_view name, const nlohmann::json& given, std::string_view low,
                        std::string_view high = {}) {
  return utils::MakeError(utils::ErrorCode::kConfigInvalidValue, InvalidRangeText(name, given.dump(), low, high));
}

/// The range error for @p value outside [@p low, @p high], or nullopt when it lies inside.
template <typename T>
std::optional<utils::Error> CheckRange(std::string_view name, T value, T low, T high) {
  if (!OutsideRange(value, low, high)) {
    return std::nullopt;
  }
  return RangeError(name, value, RangeBound(low), RangeBound(high));
}

/// A value outside a closed set, worded as SET and the schema check word it.
utils::Error EnumError(std::string_view name, std::string_view given, const std::vector<std::string_view>& allowed) {
  return utils::MakeError(utils::ErrorCode::kConfigInvalidValue, InvalidEnumText(name, given, allowed));
}

}  // namespace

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
  if (auto error =
          CheckRange("events.seed_recency_floor", config.events.seed_recency_floor, defaults::kSeedRecencyFloor, 1.0)) {
    return utils::MakeUnexpected(*error);
  }
  if (auto error = CheckRange("events.negative_weight", config.events.negative_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(*error);
  }

  // Validate vectors configuration
  if (config.vectors.index_presize_dimension == 0) {
    return utils::MakeUnexpected(
        RangeError("vectors.index_presize_dimension", config.vectors.index_presize_dimension, "1"));
  }
  if (!vectors::DistanceMetricFromString(config.vectors.distance_metric)) {
    return utils::MakeUnexpected(EnumError("vectors.distance_metric", config.vectors.distance_metric,
                                           {defaults::kVectorsDistanceMetricCosine, defaults::kVectorsDistanceMetricDot,
                                            defaults::kVectorsDistanceMetricL2}));
  }

  // Validate similarity configuration
  if (config.similarity.default_top_k == 0) {
    return utils::MakeUnexpected(RangeError("similarity.default_top_k", config.similarity.default_top_k, "1"));
  }
  if (config.similarity.max_top_k < config.similarity.default_top_k) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "similarity.max_top_k must be >= default_top_k"));
  }
  if (auto error = CheckRange("similarity.fusion_vector_weight", config.similarity.fusion_vector_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(*error);
  }
  if (auto error = CheckRange("similarity.fusion_event_weight", config.similarity.fusion_event_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(*error);
  }
  if (config.similarity.fusion_vector_weight + config.similarity.fusion_event_weight <= 0.0) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                         "similarity.fusion_vector_weight and fusion_event_weight must not both be 0"));
  }
  if (auto error =
          CheckRange("similarity.adaptive_min_vector_weight", config.similarity.adaptive_min_vector_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(*error);
  }
  if (auto error =
          CheckRange("similarity.adaptive_max_vector_weight", config.similarity.adaptive_max_vector_weight, 0.0, 1.0)) {
    return utils::MakeUnexpected(*error);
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
  const auto index_type = vectors::AnnIndexTypeFromString(config.similarity.index_type);
  if (!index_type) {
    return utils::MakeUnexpected(EnumError(
        "similarity.index_type", config.similarity.index_type,
        {defaults::kSimilarityIndexTypeHnsw, defaults::kSimilarityIndexTypeIvf, defaults::kSimilarityIndexTypeFlat}));
  }

  // Validate IVF configuration
  if (*index_type == vectors::AnnIndexType::kIvf) {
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
  if (*index_type == vectors::AnnIndexType::kHnsw) {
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
  if (config.snapshot.mode != defaults::kSnapshotModeFork && config.snapshot.mode != defaults::kSnapshotModeLock) {
    return utils::MakeUnexpected(
        EnumError("snapshot.mode", config.snapshot.mode, {defaults::kSnapshotModeFork, defaults::kSnapshotModeLock}));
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
  if (auto error = CheckRange("performance.recv_buffer_bytes", config.perf.recv_buffer_bytes, 1024, 1048576)) {
    return utils::MakeUnexpected(*error);
  }
  if (auto error = CheckRange("performance.send_buffer_bytes", config.perf.send_buffer_bytes, 1024, 16777216)) {
    return utils::MakeUnexpected(*error);
  }
  if (auto error = CheckRange("performance.max_query_bytes", config.perf.max_query_bytes, 1024, 16777216)) {
    return utils::MakeUnexpected(*error);
  }
  if (auto error = CheckRange("performance.shutdown_timeout_ms", config.perf.shutdown_timeout_ms, 100, 60000)) {
    return utils::MakeUnexpected(*error);
  }
  if (auto error =
          CheckRange("performance.reactor_max_total_buffered_bytes", config.perf.reactor_max_total_buffered_bytes,
                     static_cast<int>(defaults::kBytesPerMB), 1024 * static_cast<int>(defaults::kBytesPerMB))) {
    return utils::MakeUnexpected(*error);
  }

  // Every listener binds an IPv4 literal; "0.0.0.0" is the spelling for every interface.
  for (const auto& [bind, name] :
       {std::pair{&config.api.tcp.bind, "api.tcp.bind"}, std::pair{&config.api.http.bind, "api.http.bind"},
        std::pair{&config.replication.listen.bind, "replication.listen.bind"}}) {
    if (bind->empty()) {
      return utils::MakeUnexpected(
          utils::MakeError(utils::ErrorCode::kConfigInvalidValue, std::string(name) + " must not be empty"));
    }
    if (!utils::ParseIPv4(*bind)) {
      return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                    std::string(name) + " must be an IPv4 address: " + *bind));
    }
  }

  // Validate API configuration
  if (config.api.tcp.enabled) {
    if (auto error = CheckRange("api.tcp.port", config.api.tcp.port, 1, kMaxPortNumber)) {
      return utils::MakeUnexpected(*error);
    }
  }
  if (config.api.http.enabled) {
    if (auto error = CheckRange("api.http.port", config.api.http.port, 1, kMaxPortNumber)) {
      return utils::MakeUnexpected(*error);
    }
  }
  if (!config.api.tcp.enabled && !config.api.http.enabled && config.api.unix_socket.path.empty()) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kConfigInvalidValue,
                                                  "api: at least one of tcp, http or unix_socket must be enabled"));
  }
  if (auto error = CheckRange("api.http.timeout_sec", config.api.http.timeout_sec, 1, 300)) {
    return utils::MakeUnexpected(*error);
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
    return utils::MakeUnexpected(EnumError("logging.level", config.logging.level, utils::LogLevelNames()));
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
  if (auto error = CheckRange("replication.listen.port", replication.listen.port, 0, kMaxPortNumber)) {
    return utils::MakeUnexpected(*error);
  }
  // The handshake carries the password behind a 16-bit length.
  if (replication.password.size() > std::numeric_limits<uint16_t>::max()) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kConfigInvalidValue, "replication.password exceeds 65535 bytes"));
  }
  if (auto error = CheckRange("replication.timeout_ms", replication.timeout_ms, defaults::kReplicationTimeoutMinMs,
                              defaults::kReplicationTimeoutMaxMs)) {
    return utils::MakeUnexpected(*error);
  }
  for (const auto& [value, name] : {std::pair{replication.wal_retain_mb, "replication.wal_retain_mb"},
                                    std::pair{replication.max_lag_mb, "replication.max_lag_mb"}}) {
    if (value > defaults::kReplicationMbMax) {
      return utils::MakeUnexpected(RangeError(name, value, "0", std::to_string(defaults::kReplicationMbMax)));
    }
  }
  if (replication.initial_role != defaults::kReplicationRolePrimary &&
      replication.initial_role != defaults::kReplicationRoleReplica) {
    return utils::MakeUnexpected(EnumError("replication.initial_role", replication.initial_role,
                                           {defaults::kReplicationRolePrimary, defaults::kReplicationRoleReplica}));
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

}  // namespace nvecd::config
