/**
 * @file replication_config_test.cpp
 * @brief The replication.* and memory.* configuration keys: defaults, ranges and runtime changes
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "config/config.h"
#include "config/config_help.h"
#include "config/runtime_variable_manager.h"

namespace nvecd::config {
namespace {

/// A configuration file that exists for the lifetime of the object.
class YamlFile {
 public:
  explicit YamlFile(const std::string& content) {
    static std::atomic<int> counter{0};
    path_ = (std::filesystem::temp_directory_path() /
             ("nvecd_replication_config_" + std::to_string(::getpid()) + "_" + std::to_string(counter++) + ".yaml"))
                .string();
    std::ofstream(path_) << content;
  }
  ~YamlFile() { std::filesystem::remove(path_); }
  YamlFile(const YamlFile&) = delete;
  YamlFile& operator=(const YamlFile&) = delete;
  YamlFile(YamlFile&&) = delete;
  YamlFile& operator=(YamlFile&&) = delete;

  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

utils::Expected<Config, utils::Error> Load(const std::string& yaml) {
  const YamlFile file(yaml);
  return LoadConfig(file.path());
}

/// WAL settings under which replication.listen.enabled is allowed.
constexpr const char* kReplicableWal = "wal:\n  enabled: true\n  include_vectors: true\n";

bool IsConfigurationBand(utils::ErrorCode code) {
  const auto value = static_cast<uint16_t>(code);
  return value >= 1000 && value < 2000;
}

TEST(ReplicationConfigTest, OmittedSectionsTakeTheDocumentedDefaults) {
  auto loaded = Load("logging:\n  level: info\n");
  ASSERT_TRUE(loaded) << loaded.error().message();

  for (const Config& config : {*loaded, Config{}}) {
    EXPECT_FALSE(config.replication.listen.enabled);
    EXPECT_EQ(config.replication.listen.bind, "127.0.0.1");
    EXPECT_EQ(config.replication.listen.port, 11019);
    EXPECT_EQ(config.replication.password, "");
    EXPECT_EQ(config.replication.timeout_ms, 10000U);
    EXPECT_EQ(config.replication.wal_retain_mb, 1024U);
    EXPECT_EQ(config.replication.max_lag_mb, 4096U);
    EXPECT_EQ(config.replication.initial_role, "primary");
    EXPECT_EQ(config.memory.limit_mb, 0U);
  }
}

TEST(ReplicationConfigTest, EveryKeyIsParsedIntoItsField) {
  auto loaded = Load(std::string(kReplicableWal) +
                     "replication:\n"
                     "  listen:\n"
                     "    enabled: true\n"
                     "    bind: \"0.0.0.0\"\n"
                     "    port: 12000\n"
                     "  password: \"s3cret\"\n"
                     "  timeout_ms: 5000\n"
                     "  wal_retain_mb: 7\n"
                     "  max_lag_mb: 9\n"
                     "  initial_role: replica\n"
                     "memory:\n"
                     "  limit_mb: 2048\n");
  ASSERT_TRUE(loaded) << loaded.error().message();
  EXPECT_TRUE(loaded->replication.listen.enabled);
  EXPECT_EQ(loaded->replication.listen.bind, "0.0.0.0");
  EXPECT_EQ(loaded->replication.listen.port, 12000);
  EXPECT_EQ(loaded->replication.password, "s3cret");
  EXPECT_EQ(loaded->replication.timeout_ms, 5000U);
  EXPECT_EQ(loaded->replication.wal_retain_mb, 7U);
  EXPECT_EQ(loaded->replication.max_lag_mb, 9U);
  EXPECT_EQ(loaded->replication.initial_role, "replica");
  EXPECT_EQ(loaded->memory.limit_mb, 2048U);
}

TEST(ReplicationConfigTest, RangeEndsAreAccepted) {
  const std::vector<std::string> accepted = {
      "replication:\n  listen:\n    port: 0\n",
      "replication:\n  listen:\n    port: 1\n",
      "replication:\n  listen:\n    port: 65535\n",
      "replication:\n  timeout_ms: 1000\n",
      "replication:\n  timeout_ms: 600000\n",
      "replication:\n  wal_retain_mb: 0\n",
      "replication:\n  wal_retain_mb: 1048576\n",
      "replication:\n  max_lag_mb: 0\n",
      "replication:\n  max_lag_mb: 1048576\n",
      "memory:\n  limit_mb: 0\n",
      "memory:\n  limit_mb: 16777216\n",
      "replication:\n  password: \"\"\n",
      "replication:\n  password: \"p\"\n",
      "replication:\n  password: \"pa ss\\u00fc\\u00e9\"\n",
      "replication:\n  initial_role: primary\n",
      "replication:\n  initial_role: replica\n",
      "replication:\n  listen:\n    bind: \"0.0.0.0\"\n",
  };
  for (const auto& yaml : accepted) {
    auto loaded = Load(yaml);
    EXPECT_TRUE(loaded) << yaml << " -> " << (loaded ? "" : loaded.error().message());
  }
}

TEST(ReplicationConfigTest, ValuesOutsideTheSchemaFailTheLoadNamingTheKey) {
  struct Case {
    std::string yaml;
    std::string key;
  };
  const std::vector<Case> rejected = {
      {"replication:\n  listen:\n    port: -1\n", "port"},
      {"replication:\n  listen:\n    port: 65536\n", "port"},
      {"replication:\n  listen:\n    port: 2147483648\n", "port"},
      {"replication:\n  listen:\n    port: 4294967296\n", "port"},
      {"replication:\n  listen:\n    port: 8080.5\n", "port"},
      {"replication:\n  listen:\n    port: true\n", "port"},
      {"replication:\n  listen:\n    port: nan\n", "port"},
      {"replication:\n  listen:\n    port: .inf\n", "port"},
      {"replication:\n  listen:\n    port: \"11019\"\n", "port"},
      {"replication:\n  listen:\n    port:\n", "port"},
      {"replication:\n  listen:\n    enabled: 1\n", "enabled"},
      {"replication:\n  listen:\n    enabled:\n", "enabled"},
      {"replication:\n  listen:\n    bind:\n", "bind"},
      {"replication:\n  listen:\n    bind: \"\"\n", "bind"},
      {"replication:\n  listen:\n    bind: \"\\u30db\\u30b9\\u30c8\"\n", "bind"},
      {"replication:\n  timeout_ms: 0\n", "timeout_ms"},
      {"replication:\n  timeout_ms: 999\n", "timeout_ms"},
      {"replication:\n  timeout_ms: 600001\n", "timeout_ms"},
      {"replication:\n  timeout_ms: -1\n", "timeout_ms"},
      {"replication:\n  timeout_ms: 4294967296\n", "timeout_ms"},
      {"replication:\n  timeout_ms:\n", "timeout_ms"},
      {"replication:\n  wal_retain_mb: -1\n", "wal_retain_mb"},
      {"replication:\n  wal_retain_mb: 1048577\n", "wal_retain_mb"},
      {"replication:\n  wal_retain_mb:\n", "wal_retain_mb"},
      {"replication:\n  max_lag_mb: -1\n", "max_lag_mb"},
      {"replication:\n  max_lag_mb: 1048577\n", "max_lag_mb"},
      {"replication:\n  max_lag_mb:\n", "max_lag_mb"},
      {"replication:\n  password:\n", "password"},
      {"replication:\n  password: 12\n", "password"},
      {"replication:\n  initial_role: standby\n", "initial_role"},
      {"replication:\n  initial_role:\n", "initial_role"},
      {"replication:\n  unknown_key: 1\n", "unknown_key"},
      {"replication:\n  listen:\n    unknown_key: 1\n", "unknown_key"},
      {"replication:\n", "replication"},
      {"memory:\n  limit_mb: -1\n", "limit_mb"},
      {"memory:\n  limit_mb: 16777217\n", "limit_mb"},
      {"memory:\n  limit_mb: 2147483648\n", "limit_mb"},
      {"memory:\n  limit_mb: 1.5\n", "limit_mb"},
      {"memory:\n  limit_mb:\n", "limit_mb"},
      {"memory:\n  unknown_key: 1\n", "unknown_key"},
      {"memory:\n", "memory"},
  };
  for (const auto& test_case : rejected) {
    auto loaded = Load(test_case.yaml);
    ASSERT_FALSE(loaded) << "accepted: " << test_case.yaml;
    EXPECT_TRUE(IsConfigurationBand(loaded.error().code())) << test_case.yaml << loaded.error().to_string();
    EXPECT_NE(loaded.error().message().find(test_case.key), std::string::npos)
        << test_case.yaml << " -> " << loaded.error().message();
  }
}

TEST(ReplicationConfigTest, ListenerRequiresReplicableWalAndAnExplicitRole) {
  // Every combination of the four inputs that decide whether the listener may open.
  const std::vector<std::pair<const char*, const char*>> roles = {
      {"", "omitted"}, {"  initial_role: primary\n", "primary"}, {"  initial_role: replica\n", "replica"}};
  for (const bool enable : {false, true}) {
    for (const bool wal_enabled : {false, true}) {
      for (const bool include_vectors : {false, true}) {
        for (const auto& [role_line, role_name] : roles) {
          const std::string yaml = std::string("wal:\n  enabled: ") + (wal_enabled ? "true" : "false") +
                                   "\n  include_vectors: " + (include_vectors ? "true" : "false") +
                                   "\nreplication:\n  listen:\n    enabled: " + (enable ? "true" : "false") + "\n" +
                                   role_line;
          const bool role_given = role_line[0] != '\0';
          const bool expected = !enable || (wal_enabled && include_vectors && role_given);
          auto loaded = Load(yaml);
          ASSERT_EQ(static_cast<bool>(loaded), expected)
              << "enable=" << enable << " wal.enabled=" << wal_enabled << " include_vectors=" << include_vectors
              << " initial_role=" << role_name << " -> " << (loaded ? "accepted" : loaded.error().message());
          if (!loaded) {
            EXPECT_EQ(loaded.error().code(), utils::ErrorCode::kConfigInvalidValue);
            const char* named = role_given ? "wal.include_vectors" : "replication.initial_role";
            EXPECT_NE(loaded.error().message().find(named), std::string::npos) << loaded.error().message();
          }
        }
      }
    }
  }
}

TEST(ReplicationConfigTest, StructValidationRejectsWhatTheLoaderRejects) {
  Config config;
  config.replication.listen.enabled = true;
  EXPECT_FALSE(ValidateConfig(config)) << "listener without a WAL";
  config.wal.enabled = true;
  EXPECT_TRUE(ValidateConfig(config));
  config.wal.include_vectors = false;
  EXPECT_FALSE(ValidateConfig(config)) << "listener with a WAL that omits vectors";
  config.wal.include_vectors = true;

  const std::vector<std::pair<const char*, void (*)(Config&)>> invalid = {
      {"port -1", [](Config& cfg) { cfg.replication.listen.port = -1; }},
      {"port 65536", [](Config& cfg) { cfg.replication.listen.port = 65536; }},
      {"empty bind", [](Config& cfg) { cfg.replication.listen.bind.clear(); }},
      {"non-ASCII bind", [](Config& cfg) { cfg.replication.listen.bind = "\xE3\x83\x9B"; }},
      {"timeout 999", [](Config& cfg) { cfg.replication.timeout_ms = 999; }},
      {"timeout 600001", [](Config& cfg) { cfg.replication.timeout_ms = 600001; }},
      {"wal_retain_mb 1048577", [](Config& cfg) { cfg.replication.wal_retain_mb = 1048577; }},
      {"max_lag_mb 1048577", [](Config& cfg) { cfg.replication.max_lag_mb = 1048577; }},
      {"initial_role standby", [](Config& cfg) { cfg.replication.initial_role = "standby"; }},
      {"password over 65535 bytes", [](Config& cfg) { cfg.replication.password.assign(65536, 'p'); }},
      {"limit_mb 16777217", [](Config& cfg) { cfg.memory.limit_mb = 16777217; }},
  };
  for (const auto& [name, mutate] : invalid) {
    Config broken = config;
    mutate(broken);
    auto result = ValidateConfig(broken);
    ASSERT_FALSE(result) << name;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kConfigInvalidValue) << name;
  }

  Config longest_password = config;
  longest_password.replication.password.assign(65535, 'p');
  EXPECT_TRUE(ValidateConfig(longest_password));
}

TEST(ReplicationConfigTest, PasswordIsMaskedEverywhereItIsRead) {
  Config config;
  config.replication.password = "s3cret";

  for (const std::string path : {"", "replication", "replication.password"}) {
    auto shown = FormatConfigForDisplay(config, path);
    ASSERT_TRUE(shown) << path;
    EXPECT_EQ(shown->find("s3cret"), std::string::npos) << path << ":\n" << *shown;
    EXPECT_NE(shown->find("***"), std::string::npos) << path << ":\n" << *shown;
  }

  auto manager = RuntimeVariableManager::Create(config);
  ASSERT_TRUE(manager);
  auto value = (*manager)->GetVariable("replication.password");
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, "***");
  EXPECT_EQ((*manager)->GetAllVariables("replication.")["replication.password"].value, "***");

  auto unset = RuntimeVariableManager::Create(Config{});
  ASSERT_TRUE(unset);
  EXPECT_EQ(*(*unset)->GetVariable("replication.password"), "");
}

TEST(ReplicationConfigTest, EveryKeyIsIntrospectableWithItsMutability) {
  Config config;
  config.replication.listen.bind = "10.0.0.1";
  config.replication.listen.port = 12000;
  config.replication.timeout_ms = 3000;
  config.replication.wal_retain_mb = 5;
  config.replication.max_lag_mb = 6;
  config.replication.initial_role = "replica";
  config.memory.limit_mb = 7;
  auto manager = RuntimeVariableManager::Create(config);
  ASSERT_TRUE(manager);

  const std::vector<std::tuple<const char*, const char*, bool>> expected = {
      {"replication.listen.enabled", "false", false},
      {"replication.listen.bind", "10.0.0.1", false},
      {"replication.listen.port", "12000", false},
      {"replication.password", "", false},
      {"replication.timeout_ms", "3000", false},
      {"replication.wal_retain_mb", "5", true},
      {"replication.max_lag_mb", "6", true},
      {"replication.initial_role", "replica", false},
      {"memory.limit_mb", "7", true},
  };
  auto all = (*manager)->GetAllVariables();
  for (const auto& [name, value, is_mutable] : expected) {
    auto read = (*manager)->GetVariable(name);
    ASSERT_TRUE(read) << name;
    EXPECT_EQ(*read, value) << name;
    ASSERT_EQ(all.count(name), 1U) << name;
    EXPECT_EQ(all[name].value, value) << name;
    EXPECT_EQ(all[name].mutable_, is_mutable) << name;
    EXPECT_EQ(RuntimeVariableManager::IsMutable(name), is_mutable) << name;
  }
}

TEST(ReplicationConfigTest, RuntimeChangesReachTheListenerInOrder) {
  auto manager = RuntimeVariableManager::Create(Config{});
  ASSERT_TRUE(manager);
  std::vector<std::pair<std::string, std::string>> notified;
  (*manager)->SetChangeListener(
      [&notified](const std::string& name, const std::string& value) { notified.emplace_back(name, value); });

  struct Change {
    const char* name;
    const char* input;
    const char* stored;
  };
  const std::vector<Change> changes = {
      {"memory.limit_mb", "2048", "2048"},
      {"memory.limit_mb", "0", "0"},
      {"memory.limit_mb", "16777216", "16777216"},
      {"replication.wal_retain_mb", "0", "0"},
      {"replication.wal_retain_mb", "1048576", "1048576"},
      {"replication.max_lag_mb", "0", "0"},
      {"replication.max_lag_mb", "1048576", "1048576"},
  };
  for (const auto& change : changes) {
    auto set = (*manager)->SetVariable(change.name, change.input);
    ASSERT_TRUE(set) << change.name << "=" << change.input << ": " << set.error().message();
    ASSERT_FALSE(notified.empty());
    EXPECT_EQ(notified.back(), std::make_pair(std::string(change.name), std::string(change.stored)));
    EXPECT_EQ(*(*manager)->GetVariable(change.name), change.stored);
  }
  EXPECT_EQ(notified.size(), changes.size());

  const Config effective = (*manager)->EffectiveConfig();
  EXPECT_EQ(effective.memory.limit_mb, 16777216U);
  EXPECT_EQ(effective.replication.wal_retain_mb, 1048576U);
  EXPECT_EQ(effective.replication.max_lag_mb, 1048576U);

  // Other mutable variables reach the listener too.
  ASSERT_TRUE((*manager)->SetVariable("logging.json", "on"));
  EXPECT_EQ(notified.back(), std::make_pair(std::string("logging.json"), std::string("true")));
}

TEST(ReplicationConfigTest, RejectedRuntimeChangesLeaveValueAndListenerUntouched) {
  Config config;
  config.memory.limit_mb = 100;
  config.replication.wal_retain_mb = 200;
  config.replication.max_lag_mb = 300;
  auto manager = RuntimeVariableManager::Create(config);
  ASSERT_TRUE(manager);
  int calls = 0;
  (*manager)->SetChangeListener([&calls](const std::string&, const std::string&) { ++calls; });

  const std::vector<std::pair<const char*, const char*>> rejected = {
      {"memory.limit_mb", "16777217"},
      {"memory.limit_mb", "-1"},
      {"memory.limit_mb", "1.5"},
      {"memory.limit_mb", "lots"},
      {"memory.limit_mb", ""},
      {"memory.limit_mb", "4294967296"},
      {"replication.wal_retain_mb", "1048577"},
      {"replication.wal_retain_mb", "-1"},
      {"replication.max_lag_mb", "1048577"},
      {"replication.max_lag_mb", "-0.5"},
      {"replication.timeout_ms", "5000"},
      {"replication.password", "x"},
      {"replication.listen.enabled", "true"},
      {"replication.listen.bind", "0.0.0.0"},
      {"replication.listen.port", "1"},
      {"replication.initial_role", "replica"},
  };
  for (const auto& [name, value] : rejected) {
    auto set = (*manager)->SetVariable(name, value);
    ASSERT_FALSE(set) << name << "=" << value;
    EXPECT_EQ(set.error().code(), utils::ErrorCode::kInvalidArgument) << name << "=" << value;
  }
  EXPECT_EQ(calls, 0);
  EXPECT_EQ(*(*manager)->GetVariable("memory.limit_mb"), "100");
  EXPECT_EQ(*(*manager)->GetVariable("replication.wal_retain_mb"), "200");
  EXPECT_EQ(*(*manager)->GetVariable("replication.max_lag_mb"), "300");

  auto out_of_range = (*manager)->SetVariable("memory.limit_mb", "16777217");
  ASSERT_FALSE(out_of_range);
  EXPECT_EQ(out_of_range.error().message(), "Invalid memory.limit_mb: 16777217 (must be 0 to 16777216)");
}

TEST(ReplicationConfigTest, ConfigShowListsBothSections) {
  Config config;
  config.memory.limit_mb = 512;
  config.replication.wal_retain_mb = 64;
  auto shown = FormatConfigForDisplay(config, "");
  ASSERT_TRUE(shown);
  for (const char* key : {"replication:", "listen:", "enabled:", "bind:", "port:", "password:", "timeout_ms:",
                          "wal_retain_mb: 64", "max_lag_mb:", "initial_role:", "memory:", "limit_mb: 512"}) {
    EXPECT_NE(shown->find(key), std::string::npos) << key << " missing from:\n" << *shown;
  }
}

}  // namespace
}  // namespace nvecd::config
