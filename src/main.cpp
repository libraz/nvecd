/**
 * @file main.cpp
 * @brief Entry point for nvecd server
 */

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <csignal>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "config/config.h"
#include "config/config_help.h"
#include "server/nvecd_server.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "utils/log_level.h"
#include "utils/structured_log.h"
#include "vectors/distance_simd.h"
#include "version.h"

namespace {
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
volatile std::sig_atomic_t g_shutdown_requested = 0;

constexpr int kShutdownPollIntervalMs = 100;  // Main loop poll interval
constexpr int kExitUsage = 2;                 // Command-line usage error
constexpr std::string_view kConfigEquals = "--config=";

/**
 * @brief Signal handler for graceful shutdown
 * @param signal Signal number
 *
 * This handler is async-signal-safe: it only sets an atomic flag.
 */
void SignalHandler(int signal) {
  if (signal == SIGINT || signal == SIGTERM) {
    g_shutdown_requested = 1;
  }
}

/**
 * @brief Apply logging configuration from config
 *
 * Sets spdlog level, optional file output and then the log format, so the
 * format reaches the logger that writes the file. This mirrors the mappings
 * used by RuntimeVariableManager::ApplyLoggingLevel() and ApplyLoggingJson().
 *
 * @param config Loaded configuration
 * @param open_file_sink Whether to attach logging.file; a config check must
 *                       not touch the file a running server writes to
 * @return Success, or a configuration error when logging.file cannot be opened
 */
nvecd::utils::Expected<void, nvecd::utils::Error> ApplyLoggingConfig(const nvecd::config::Config& config,
                                                                     bool open_file_sink) {
  const auto level = nvecd::utils::ParseLogLevel(config.logging.level).value_or(spdlog::level::info);
  spdlog::set_level(level);

  // Configure file sink if specified
  if (open_file_sink && !config.logging.file.empty()) {
    std::shared_ptr<spdlog::sinks::basic_file_sink_mt> file_sink;
    try {
      // Append, so a restart keeps the log of the previous run.
      file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(config.logging.file, /*truncate=*/false);
    } catch (const spdlog::spdlog_ex& error) {
      return nvecd::utils::MakeUnexpected(nvecd::utils::MakeError(
          nvecd::utils::ErrorCode::kConfigInvalidValue,
          "Cannot open logging.file '" + config.logging.file + "': " + std::string(error.what())));
    }
    auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    auto logger = std::make_shared<spdlog::logger>("", spdlog::sinks_init_list{console_sink, file_sink});
    logger->set_level(level);
    spdlog::set_default_logger(logger);
  }
  nvecd::utils::ApplyLogFormat(config.logging.json ? nvecd::utils::LogFormat::JSON : nvecd::utils::LogFormat::TEXT);
  return {};
}

void PrintUsage(const char* program) {
  std::cout << "Usage: " << program << R"( [OPTIONS] [<config.yaml>]
       )" << program
            << R"( -c <config.yaml> [OPTIONS]

Options:
  -c, --config <file>            Configuration file path (also --config=<file>)
  -t, --config-test              Test configuration file and exit
      --standby                  Start as a replica with no source, overwriting the
                                 replication state (then REPLICATION FOLLOW ... DISCARD)
  -h, --help                     Show this help message
  -v, --version                  Show version information

Configuration file format:
  - YAML (.yaml, .yml) - recommended

Example:
  )" << program
            << R"( -c /etc/nvecd/config.yaml
  )" << program
            << R"( examples/config.yaml
)";
}

}  // namespace

/**
 * @brief Main entry point
 * @param argc Argument count
 * @param argv Argument values
 * @return Exit code
 */
int main(int argc, char* argv[]) {
  // Setup signal handlers
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

  // Setup logging
  spdlog::set_level(spdlog::level::info);  // Use info level for normal operation
  nvecd::utils::ApplyLogFormat(nvecd::utils::StructuredLog::GetFormat());

  // Parse command line arguments
  // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  bool config_test_mode = false;
  nvecd::server::ServerOptions server_options;
  const char* config_path = nullptr;

  std::string test_flag;
  const auto usage_error = [](const std::string& what) {
    std::cerr << "nvecd: " << what << " (see nvecd --help)\n";
    return kExitUsage;
  };

  // Handle help and version flags first
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      PrintUsage(argv[0]);
      return 0;
    }
    if (arg == "-v" || arg == "--version") {
      std::cout << "nvecd version " << nvecd::Version::String() << "\n";
      std::cout << "In-memory vector search engine with event-based co-occurrence tracking\n";
      return 0;
    }
    if (arg == "-t" || arg == "--config-test") {
      config_test_mode = true;
      test_flag = arg;
    } else if (arg == "--standby") {
      server_options.standby = true;
    } else if (arg == "-c" || arg == "--config" || arg.rfind(kConfigEquals, 0) == 0) {
      const bool inline_value = arg.rfind(kConfigEquals, 0) == 0;
      const char* value = nullptr;
      if (inline_value) {
        value = argv[i] + kConfigEquals.size();
        if (*value == '\0') {
          return usage_error("option '--config' requires a file path");
        }
      } else {
        if (i + 1 >= argc) {
          return usage_error("option '" + arg + "' requires a file path");
        }
        value = argv[++i];
      }
      if (config_path != nullptr) {
        return usage_error("more than one configuration file given");
      }
      config_path = value;
    } else if (arg[0] != '-') {
      // Positional argument: config file path
      if (config_path != nullptr) {
        return usage_error("more than one configuration file given");
      }
      config_path = argv[i];
    } else {
      return usage_error("unknown option '" + arg + "'");
    }
  }
  // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

  if (config_test_mode && config_path == nullptr) {
    return usage_error("option '" + test_flag + "' requires a configuration file");
  }

  using nvecd::utils::StructuredLog;
  const auto log_config_load_failed = [config_path](const std::string& error) {
    StructuredLog()
        .Event(nvecd::utils::kLogConfigLoadFailed)
        .Field(nvecd::utils::kLogFieldPath, config_path)
        .Field(nvecd::utils::kLogFieldError, error)
        .Error();
  };

  // Load configuration
  nvecd::config::Config config;
  if (config_path != nullptr) {
    std::vector<nvecd::config::EnvironmentSecret> secrets_used;
    auto config_result = nvecd::config::LoadConfig(config_path, nvecd::config::ProcessEnvironment, &secrets_used);
    if (!config_result) {
      log_config_load_failed(config_result.error().message());
      return 1;
    }
    config = *config_result;
    auto logging = ApplyLoggingConfig(config, /*open_file_sink=*/!config_test_mode);
    if (!logging) {
      log_config_load_failed(logging.error().message());
      return 1;
    }
    StructuredLog().Event(nvecd::utils::kLogConfigLoaded).Field(nvecd::utils::kLogFieldPath, config_path).Info();
    nvecd::config::LogEnvironmentSecrets(secrets_used);
    // CONFIG VERIFY is rooted here; the handler canonicalises it.
    std::error_code cwd_error;
    const auto config_file = std::filesystem::absolute(config_path, cwd_error);
    if (cwd_error) {
      log_config_load_failed(cwd_error.message());
      return 1;
    }
    server_options.config_dir = config_file.parent_path().string();

    // Config test mode: validate and exit
    if (config_test_mode) {
      auto display = nvecd::config::FormatConfigForDisplay(config);
      if (!display) {
        std::cerr << "Error: " << display.error().message() << "\n";
        return 1;
      }
      std::cout << "Configuration file is valid\n\n" << *display;
      return 0;
    }
  } else {
    // Config struct is default-initialized from config.h defaults.
    const auto secrets_used = nvecd::config::ApplyEnvironmentSecrets(config);
    auto valid = nvecd::config::ValidateConfig(config);
    if (!valid) {
      StructuredLog()
          .Event(nvecd::utils::kLogConfigValidation)
          .Status(nvecd::utils::kLogStatusFailed)
          .Field(nvecd::utils::kLogFieldError, valid.error().message())
          .Error();
      return 1;
    }
    // Defaults carry no logging.file, so this cannot fail.
    static_cast<void>(ApplyLoggingConfig(config, /*open_file_sink=*/true));
    StructuredLog().Event(nvecd::utils::kLogConfigLoaded).Info();
    nvecd::config::LogEnvironmentSecrets(secrets_used);
  }

  // Written once the logging configuration is applied, so it takes the configured format.
  StructuredLog()
      .Event(nvecd::utils::kLogServerStarting)
      .Field(nvecd::utils::kLogFieldVersion, nvecd::Version::String())
      .Field(nvecd::utils::kLogFieldSimd, nvecd::vectors::simd::GetImplementationName())
      .Info();

  // Create and start server
  nvecd::server::NvecdServer server(config, server_options);

  auto start_result = server.Start();
  if (!start_result) {
    StructuredLog()
        .Event(nvecd::utils::kLogServerStartFailed)
        .Field(nvecd::utils::kLogFieldError, start_result.error().message())
        .Error();
    std::cerr << "Error: " << start_result.error().message() << "\n";
    return 1;
  }

  StructuredLog().Event(nvecd::utils::kLogServerStarted).Info();

  // Main loop: wait for shutdown signal
  while (g_shutdown_requested == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(kShutdownPollIntervalMs));
  }

  StructuredLog().Event(nvecd::utils::kLogShutdownSignalReceived).Info();

  server.Stop();

  return 0;
}
