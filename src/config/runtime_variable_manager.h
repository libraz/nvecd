/**
 * @file runtime_variable_manager.h
 * @brief Runtime variable manager for SET/SHOW VARIABLES support
 */

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>

#include "config/config.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::cache {
class SimilarityCacheController;
}  // namespace nvecd::cache

namespace nvecd::config {

/**
 * @brief Runtime variable information
 */
struct VariableInfo {
  std::string value;     ///< Current value as string
  bool mutable_{false};  ///< True if variable can be changed at runtime
};

/**
 * @brief Runtime variable manager (SET/SHOW VARIABLES)
 *
 * Responsibilities:
 * - Store runtime-modifiable configuration variables
 * - Validate variable changes before applying
 * - Apply changes to active components (logging, cache)
 * - Provide SHOW VARIABLES functionality
 *
 * Thread Safety: Thread-safe (uses shared_mutex)
 *
 * Mutable Variables (can be changed at runtime):
 * - logging.level (trace/debug/info/warn/error)
 * - logging.json (true/false for JSON vs text format)
 * - cache.enabled (true/false)
 * - cache.min_query_cost_ms (>=0)
 * - cache.ttl_seconds (>=0)
 * - memory.limit_mb, replication.wal_retain_mb, replication.max_lag_mb
 *
 * Immutable Variables (require restart):
 * - api.tcp.*, api.http.* (socket binding)
 * - events.*, vectors.* (data structures)
 * - similarity.* (engine configuration)
 * - cache.max_memory_mb (memory allocation)
 * - snapshot.* (snapshot configuration)
 * - performance.* (performance tuning; the legacy perf.* alias is accepted)
 *
 * Feature flags are surfaced as immutable variables so operators can inspect
 * them via SHOW VARIABLES while SET attempts are rejected:
 * - events.temporal_cooccurrence, events.negative_signals
 * - similarity.adaptive_fusion, similarity.ivf_enabled
 * - similarity.index_type (active ANN index)
 */
class RuntimeVariableManager {
 public:
  /** @brief Passkey to allow make_unique with private constructor semantics */
  struct ConstructorTag {
   private:
    friend class RuntimeVariableManager;
    ConstructorTag() = default;
  };

  /** @brief Constructor accessible via ConstructorTag (use Create() factory) */
  explicit RuntimeVariableManager(ConstructorTag);

  /**
   * @brief Create manager from initial config
   * @param initial_config Initial configuration
   * @return Expected with unique_ptr or error
   */
  static utils::Expected<std::unique_ptr<RuntimeVariableManager>, utils::Error> Create(const Config& initial_config);

  RuntimeVariableManager(const RuntimeVariableManager&) = delete;
  RuntimeVariableManager& operator=(const RuntimeVariableManager&) = delete;
  RuntimeVariableManager(RuntimeVariableManager&&) = delete;
  RuntimeVariableManager& operator=(RuntimeVariableManager&&) = delete;
  ~RuntimeVariableManager() = default;

  /**
   * @brief Set runtime variable (SET command)
   * @param variable_name Dot-separated name (e.g., "logging.level")
   * @param value New value as string
   * @return Expected with void or error
   *
   * Examples:
   * - SetVariable("logging.level", "debug")
   * - SetVariable("cache.enabled", "true")
   * - SetVariable("cache.ttl_seconds", "7200")
   */
  utils::Expected<void, utils::Error> SetVariable(const std::string& variable_name, const std::string& value);

  /**
   * @brief Get variable value
   * @param variable_name Dot-separated name
   * @return Expected with value string or error
   */
  utils::Expected<std::string, utils::Error> GetVariable(const std::string& variable_name) const;

  /**
   * @brief The running configuration: startup values with every SET applied
   *
   * What CONFIG SHOW prints, so it agrees with GET for each mutable variable.
   */
  Config EffectiveConfig() const;

  /**
   * @brief Get all variables with mutability info (SHOW VARIABLES)
   * @param prefix Optional prefix filter (e.g., "logging", "cache")
   * @return Map of variable_name -> VariableInfo
   */
  std::map<std::string, VariableInfo> GetAllVariables(const std::string& prefix = "") const;

  /**
   * @brief Check if variable is mutable
   * @param variable_name Dot-separated name
   * @return True if variable can be changed at runtime
   */
  static bool IsMutable(const std::string& variable_name);

  /// The reported spelling of @p variable_name: the input-only "perf." prefix becomes "performance.".
  static std::string CanonicalName(const std::string& variable_name);

  /**
   * @brief Set the cache controller used for all runtime configuration updates
   * @param controller Pointer to SimilarityCacheController (non-owning)
   */
  void SetCacheController(cache::SimilarityCacheController* controller);

  /// Receives the canonical name and value of every applied SET.
  using ChangeListener = std::function<void(const std::string& name, const std::string& value)>;

  /**
   * @brief Register the listener told about every applied SET
   *
   * Lets components this library cannot depend on follow a runtime change.
   * The listener runs after the new value is visible to GetVariable(), in the
   * order the changes were applied, and must not call SetVariable().
   */
  void SetChangeListener(ChangeListener listener);

 private:
  RuntimeVariableManager() = default;

  // Thread-safe storage (readers-writer lock)
  mutable std::shared_mutex mutex_;

  // Serializes the externally visible apply + value-update transaction without
  // holding mutex_ while a cache callback or logger may call back into us.
  std::mutex set_mutex_;

  // Current runtime values (only mutable variables)
  std::map<std::string, std::string> runtime_values_;

  // Running config: startup values, with mutable variables updated on SET
  Config base_config_;

  // Component reference. Registered once during server initialization.
  cache::SimilarityCacheController* cache_controller_ = nullptr;  // Non-owning pointer

  // Guarded by set_mutex_, which also orders the notifications.
  ChangeListener change_listener_;

  /**
   * @brief Apply logging.level change
   */
  static utils::Expected<void, utils::Error> ApplyLoggingLevel(const std::string& value);

  /**
   * @brief Apply logging.format change
   */
  static utils::Expected<void, utils::Error> ApplyLoggingFormat(const std::string& value);

  /**
   * @brief Apply cache.enabled change
   */
  utils::Expected<void, utils::Error> ApplyCacheEnabled(bool value);

  /**
   * @brief Apply cache.min_query_cost_ms change
   */
  utils::Expected<void, utils::Error> ApplyCacheMinQueryCost(double value);

  /**
   * @brief Apply cache.ttl_seconds change
   */
  utils::Expected<void, utils::Error> ApplyCacheTtl(int value);

  /**
   * @brief Get current value for a variable (internal, no lock)
   * @return The value, or nullopt when the name has no resolver
   *
   * A name declared in the mutability table but left without a resolver would
   * otherwise answer with an empty string, which a caller cannot tell apart
   * from a variable that is genuinely unset.
   */
  std::optional<std::string> GetVariableInternal(const std::string& variable_name) const;

  /**
   * @brief Initialize runtime values from config
   */
  void InitializeRuntimeValues();

  /**
   * @brief Parse a boolean SET value: one of kBooleanWords, ASCII case-insensitive
   */
  static utils::Expected<bool, utils::Error> ParseBool(const std::string& name, const std::string& value);

  /**
   * @brief Parse an integer SET value in [low, high] (no upper bound without @p high)
   *
   * Text that is not an integer and an integer out of range get the same range text.
   */
  static utils::Expected<int, utils::Error> ParseInt(const std::string& name, const std::string& value, int low,
                                                     std::optional<int> high = std::nullopt);

  /**
   * @brief Parse a finite double SET value of at least @p low, with the same range text for any failure
   */
  static utils::Expected<double, utils::Error> ParseDouble(const std::string& name, const std::string& value,
                                                           double low);
};

}  // namespace nvecd::config
