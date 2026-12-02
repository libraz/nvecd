/**
 * @file main.cpp
 * @brief Entry point for nvecd server
 *
 * Reference: ../mygram-db/src/main.cpp
 * Reusability: 40% (simplified for initial version)
 */

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "config/config.h"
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
 * Sets spdlog level, structured log format, and optional file output
 * based on the loaded configuration. This mirrors the mappings used by
 * RuntimeVariableManager::ApplyLoggingLevel() and ApplyLoggingFormat().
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

  // Apply structured log format (JSON or text)
  nvecd::utils::StructuredLog::SetFormat(config.logging.json ? nvecd::utils::LogFormat::JSON
                                                             : nvecd::utils::LogFormat::TEXT);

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
    logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    spdlog::set_default_logger(logger);
  }
  return {};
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
  spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");

  // Parse command line arguments
  // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  bool config_test_mode = false;
  nvecd::server::ServerOptions server_options;
  const char* config_path = nullptr;

  // Handle help and version flags first
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      std::cout << "Usage: " << argv[0] << " [OPTIONS] [<config.yaml>]\n";
      std::cout << "       " << argv[0] << " -c <config.yaml> [OPTIONS]\n";
      std::cout << "\n";
      std::cout << "Options:\n";
      std::cout << "  -c, --config <file>            Configuration file path\n";
      std::cout << "  -t, --config-test              Test configuration file and exit\n";
      std::cout << "      --standby                  Start as a replica with no source, overwriting the\n";
      std::cout << "                                 replication state (then REPLICATION FOLLOW ... DISCARD)\n";
      std::cout << "  -h, --help                     Show this help message\n";
      std::cout << "  -v, --version                  Show version information\n";
      std::cout << "\n";
      std::cout << "Configuration file format:\n";
      std::cout << "  - YAML (.yaml, .yml) - recommended\n";
      std::cout << "\n";
      std::cout << "Example:\n";
      std::cout << "  " << argv[0] << " -c /etc/nvecd/config.yaml\n";
      std::cout << "  " << argv[0] << " examples/config.yaml\n";
      return 0;
    }
    if (arg == "-v" || arg == "--version") {
      std::cout << "nvecd version " << nvecd::Version::String() << "\n";
      std::cout << "In-memory vector search engine with event-based co-occurrence tracking\n";
      return 0;
    }
    if (arg == "-t" || arg == "--config-test") {
      config_test_mode = true;
    } else if (arg == "--standby") {
      server_options.standby = true;
    } else if (arg == "-c" || arg == "--config") {
      if (i + 1 >= argc) {
        std::cerr << "Error: " << arg << " requires a file path\n";
        return 1;
      }
      if (config_path != nullptr) {
        std::cerr << "Error: Multiple config files specified\n";
        return 1;
      }
      config_path = argv[++i];
    } else if (arg[0] != '-') {
      // Positional argument: config file path
      if (config_path == nullptr) {
        config_path = argv[i];
      } else {
        std::cerr << "Error: Multiple config files specified\n";
        return 1;
      }
    } else {
      std::cerr << "Error: Unknown option: " << arg << "\n";
      std::cerr << "Use -h or --help for usage information\n";
      return 1;
    }
  }
  // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

  if (config_test_mode && config_path == nullptr) {
    std::cerr << "Error: --config-test requires a configuration file (-c <file> or positional path)\n";
    return 1;
  }

  spdlog::info("nvecd server starting...");
  spdlog::info("Version: {}", nvecd::Version::String());
  spdlog::info("Vector SIMD: {}", nvecd::vectors::simd::GetImplementationName());

  // Load configuration
  nvecd::config::Config config;
  if (config_path != nullptr) {
    spdlog::info("Loading configuration from: {}", config_path);
    auto config_result = nvecd::config::LoadConfig(config_path);
    if (!config_result) {
      spdlog::error("Failed to load config: {}", config_result.error().message());
      return 1;
    }
    config = *config_result;
    auto logging = ApplyLoggingConfig(config, /*open_file_sink=*/!config_test_mode);
    if (!logging) {
      spdlog::error("Failed to apply logging config: {}", logging.error().message());
      return 1;
    }
    spdlog::info("Configuration loaded successfully");

    // Config test mode: validate and exit
    if (config_test_mode) {
      std::cout << "Configuration file is valid\n";
      std::cout << "\nConfiguration summary:\n";
      std::cout << "  Events:\n";
      std::cout << "    ctx_buffer_size: " << config.events.ctx_buffer_size << "\n";
      std::cout << "    decay_interval_sec: " << config.events.decay_interval_sec << "\n";
      std::cout << "    decay_alpha: " << config.events.decay_alpha << "\n";
      std::cout << "  Vectors:\n";
      std::cout << "    default_dimension: " << config.vectors.default_dimension << "\n";
      std::cout << "    distance_metric: " << config.vectors.distance_metric << "\n";
      std::cout << "  Similarity:\n";
      std::cout << "    default_top_k: " << config.similarity.default_top_k << "\n";
      std::cout << "    max_top_k: " << config.similarity.max_top_k << "\n";
      std::cout << "    fusion_alpha: " << config.similarity.fusion_alpha << "\n";
      std::cout << "    fusion_beta: " << config.similarity.fusion_beta << "\n";
      std::cout << "  API:\n";
      std::cout << "    tcp.enable: " << (config.api.tcp.enable ? "true" : "false") << "\n";
      std::cout << "    tcp.bind: " << config.api.tcp.bind << "\n";
      std::cout << "    tcp.port: " << config.api.tcp.port << "\n";
      std::cout << "    http.enable: " << (config.api.http.enable ? "true" : "false") << "\n";
      std::cout << "  Performance:\n";
      std::cout << "    thread_pool_size: " << config.perf.thread_pool_size << "\n";
      std::cout << "    max_connections: " << config.perf.max_connections << "\n";
      return 0;
    }
  } else {
    spdlog::info("No configuration file specified, using defaults");
    // Config struct is default-initialized from config.h defaults.
    // Only override: restrict network access to localhost when no config file is specified.
    config.network.allow_cidrs = {"127.0.0.1/32"};
    // Defaults carry no logging.file, so this cannot fail.
    static_cast<void>(ApplyLoggingConfig(config, /*open_file_sink=*/true));
  }

  // Create and start server
  nvecd::server::NvecdServer server(config, server_options);

  auto start_result = server.Start();
  if (!start_result) {
    spdlog::error("Failed to start server: {}", start_result.error().message());
    return 1;
  }

  spdlog::info("Server is running. Press Ctrl+C to stop.");
  if (config.api.tcp.enable) {
    spdlog::info("Listening on {}:{}", config.api.tcp.bind, server.GetPort());
  }

  // Main loop: wait for shutdown signal
  while (g_shutdown_requested == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(kShutdownPollIntervalMs));
  }

  spdlog::info("Shutdown signal received");

  // Stop server
  server.Stop();

  spdlog::info("Server stopped gracefully");

  return 0;
}
