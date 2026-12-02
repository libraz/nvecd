/**
 * @file nvecd-cli.cpp
 * @brief Command-line client for nvecd (redis-cli style)
 *
 * Reference: ../mygram-db/src/cli/mygram-cli.cpp
 * Reusability: 75% (adapted for nvecd commands)
 */

#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/nvecdclient.h"
#include "client/protocol_transport.h"
#include "utils/fd_guard.h"

// Try to use readline if available
#ifdef HAVE_READLINE
#include <readline/history.h>
#include <readline/readline.h>
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define USE_READLINE 1
#endif

namespace {

// Buffer and string prefix size constants
constexpr size_t kReceiveBufferSize = 65536;  // Receive buffer size (64KB)
constexpr size_t kOkPrefixLength = 3;         // "OK " length
constexpr int kMaxWaitReadyRetries = 100;     // Maximum retries for --wait-ready (~5 minutes)
constexpr uint32_t kCliTimeoutMs = 5000;      // Interactive send/receive deadline

void PrintBlockLines(std::string_view block) {
  std::istringstream stream{std::string(block)};
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    std::cout << line << '\n';
  }
}

bool ValidatePassword(std::string* password, std::string* error) {
  if (password->empty()) {
    *error = "password is empty";
    return false;
  }
  if (password->size() > nvecd::client::transport::kMaxPasswordBytes) {
    *error = "password exceeds " + std::to_string(nvecd::client::transport::kMaxPasswordBytes) + " bytes";
    return false;
  }
  if (auto invalid = nvecd::client::transport::ValidateNoFramingBytes(*password, "password")) {
    *error = *invalid;
    return false;
  }
  return true;
}

std::optional<std::string> ReadPasswordFile(const std::string& path, std::string* error) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    *error = "cannot open password file: " + std::string(strerror(errno));
    return std::nullopt;
  }

  struct stat file_stat = {};
  if (::fstat(fd, &file_stat) != 0 || !S_ISREG(file_stat.st_mode)) {
    *error = "password file must be a regular file";
    ::close(fd);
    return std::nullopt;
  }
  if (file_stat.st_uid != ::geteuid() || (file_stat.st_mode & 077) != 0) {
    *error = "password file must be owned by the current user and mode 0600 or stricter";
    ::close(fd);
    return std::nullopt;
  }

  std::string password;
  password.resize(nvecd::client::transport::kMaxPasswordBytes + 2);
  const ssize_t count = ::read(fd, password.data(), password.size());
  const int read_error = errno;
  ::close(fd);
  if (count < 0) {
    *error = "cannot read password file: " + std::string(strerror(read_error));
    return std::nullopt;
  }
  password.resize(static_cast<size_t>(count));
  if (!password.empty() && password.back() == '\n') {
    password.pop_back();
    if (!password.empty() && password.back() == '\r') {
      password.pop_back();
    }
  }
  if (!ValidatePassword(&password, error)) {
    return std::nullopt;
  }
  return password;
}

#ifdef USE_READLINE
// Command list for tab completion
// NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-avoid-non-const-global-variables)
const char* command_list[] = {"EVENT", "VECSET",      "VECDEL", "ITEMDEL", "CTXDEL", "CTXGET", "METASET", "SIM",
                              "SIMV",  "REC",         "TOP",    "INFO",    "CONFIG", "CACHE",  "DUMP",    "DEBUG",
                              "AUTH",  "REPLICATION", "quit",   "exit",    "help",   nullptr};

/**
 * @brief Command name generator for readline completion
 */
char* CommandGenerator(const char* text, int state) {
  static int list_index;
  static int len;
  const char* name = nullptr;

  if (state == 0) {
    list_index = 0;
    len = static_cast<int>(strlen(text));
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
  while ((name = command_list[list_index++]) != nullptr) {
    if (strncasecmp(name, text, len) == 0) {
      // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
      return strdup(name);
    }
  }

  return nullptr;
}

/**
 * @brief Parse the input line and extract tokens
 */
std::vector<std::string> ParseTokens(const std::string& line) {
  std::vector<std::string> tokens;
  std::istringstream iss(line);
  std::string token;
  while (iss >> token) {
    tokens.push_back(token);
  }
  return tokens;
}

/**
 * @brief Generator for keyword completions
 */
char* KeywordGenerator(const std::vector<std::string>& keywords, const char* text, int state) {
  static size_t list_index;
  static int len;

  if (state == 0) {
    list_index = 0;
    len = static_cast<int>(strlen(text));
  }

  while (list_index < keywords.size()) {
    const std::string& name = keywords[list_index++];
    if (len == 0 || strncasecmp(name.c_str(), text, len) == 0) {
      // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
      return strdup(name.c_str());
    }
  }

  return nullptr;
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::vector<std::string> current_keywords;

char* KeywordGeneratorWrapper(const char* text, int state) {
  return KeywordGenerator(current_keywords, text, state);
}

/**
 * @brief Completion function for readline
 */
char** CommandCompletion(const char* text, int start, int /* end */) {
  // Disable default filename completion
  rl_attempted_completion_over = 1;

  // Get the full line buffer up to the cursor
  std::string line(rl_line_buffer, start);
  std::vector<std::string> tokens = ParseTokens(line);

  // First word: complete command name
  if (tokens.empty()) {
    return rl_completion_matches(text, CommandGenerator);
  }

  std::string command = tokens[0];
  // Convert to uppercase for comparison
  for (char& character : command) {
    character = static_cast<char>(toupper(character));
  }

  size_t token_count = tokens.size();

  // EVENT <ctx> ADD|SET|DEL <id> [<score>]
  if (command == "EVENT") {
    if (token_count == 1) {
      current_keywords = {"<context_id>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 2) {
      current_keywords = {"ADD", "SET", "DEL"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 3) {
      current_keywords = {"<item_id>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 4) {
      // Score is required for ADD/SET, omitted for DEL.
      std::string type = tokens[2];
      for (char& character : type) {
        character = static_cast<char>(toupper(character));
      }
      if (type == "DEL") {
        return nullptr;
      }
      current_keywords = {"<score>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // VECSET <id> <f1> <f2> ... <fN>
  if (command == "VECSET") {
    if (token_count == 1) {
      current_keywords = {"<item_id>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    current_keywords = {"<vector_values>"};
    return rl_completion_matches(text, KeywordGeneratorWrapper);
  }

  // VECDEL <id>
  if (command == "VECDEL") {
    if (token_count == 1) {
      current_keywords = {"<item_id>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // ITEMDEL <id>
  if (command == "ITEMDEL") {
    if (token_count == 1) {
      current_keywords = {"<item_id>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // CTXDEL <ctx>
  if (command == "CTXDEL") {
    if (token_count == 1) {
      current_keywords = {"<ctx>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // CTXGET <ctx>
  if (command == "CTXGET") {
    if (token_count == 1) {
      current_keywords = {"<ctx>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // METASET <id> <key:value[,key:value...]>
  if (command == "METASET") {
    if (token_count == 1) {
      current_keywords = {"<item_id>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    current_keywords = {"<key:value[,key:value...]>"};
    return rl_completion_matches(text, KeywordGeneratorWrapper);
  }

  // SIM <id> <top_k> [using=<mode>]
  if (command == "SIM") {
    if (token_count == 1) {
      current_keywords = {"<item_id>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 2) {
      current_keywords = {"<top_k>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 3) {
      current_keywords = {"using=vectors", "using=events", "using=fusion"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // REC <ctx> <top_k> [using=<mode>]
  if (command == "REC") {
    if (token_count == 1) {
      current_keywords = {"<ctx>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 2) {
      current_keywords = {"<top_k>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 3) {
      current_keywords = {"using=vectors", "using=events", "using=fusion"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // TOP <top_k>
  if (command == "TOP") {
    if (token_count == 1) {
      current_keywords = {"<top_k>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // SIMV <top_k> <f1> <f2> ... <fN>
  if (command == "SIMV") {
    if (token_count == 1) {
      current_keywords = {"<top_k>"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    current_keywords = {"<vector_values>"};
    return rl_completion_matches(text, KeywordGeneratorWrapper);
  }

  // CACHE STATS|CLEAR|ENABLE|DISABLE
  if (command == "CACHE") {
    if (token_count == 1) {
      current_keywords = {"STATS", "CLEAR", "ENABLE", "DISABLE"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // DUMP SAVE|LOAD|VERIFY|INFO [filename] | DUMP STATUS
  if (command == "DUMP") {
    if (token_count == 1) {
      current_keywords = {"SAVE", "LOAD", "VERIFY", "INFO", "STATUS"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    // Enable filename completion for DUMP commands
    rl_attempted_completion_over = 0;
    return nullptr;
  }

  // DEBUG ON|OFF
  if (command == "DEBUG") {
    if (token_count == 1) {
      current_keywords = {"ON", "OFF"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // REPLICATION STATUS | FOLLOW <host> <port> [DISCARD] | PROMOTE [FORCE] | HANDOVER <host> <port> <timeout_ms>
  if (command == "REPLICATION") {
    if (token_count == 1) {
      current_keywords = {"STATUS", "FOLLOW", "PROMOTE", "HANDOVER"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    std::string subcommand = tokens[1];
    for (char& character : subcommand) {
      character = static_cast<char>(toupper(character));
    }
    if (subcommand == "FOLLOW" && token_count == 4) {
      current_keywords = {"DISCARD"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (subcommand == "PROMOTE" && token_count == 2) {
      current_keywords = {"FORCE"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    return nullptr;
  }

  // INFO has no arguments.
  if (command == "INFO") {
    return nullptr;
  }

  // CONFIG SHOW [path] | HELP [path] | VERIFY <config_file>
  if (command == "CONFIG") {
    if (token_count == 1) {
      current_keywords = {"SHOW", "HELP", "VERIFY"};
      return rl_completion_matches(text, KeywordGeneratorWrapper);
    }
    if (token_count == 2) {
      std::string subcommand = tokens[1];
      for (char& character : subcommand) {
        character = static_cast<char>(toupper(character));
      }
      if (subcommand == "SHOW" || subcommand == "HELP") {
        current_keywords = {"<path>"};
        return rl_completion_matches(text, KeywordGeneratorWrapper);
      }
      if (subcommand == "VERIFY") {
        rl_attempted_completion_over = 0;
      }
    }
    return nullptr;
  }

  return nullptr;
}
#endif

struct Config {
  std::string host{nvecd::client::kDefaultHost};
  uint16_t port = nvecd::client::kDefaultPort;
  std::string socket_path;  // Unix domain socket path (empty = use TCP)
  bool interactive = true;
  int retry_count = 0;     // Number of retries (0 = no retry)
  int retry_interval = 3;  // Seconds between retries
  std::optional<std::string> password;
};

class NvecdClient {
 public:
  NvecdClient(Config config) : config_(std::move(config)) {}

  // Non-copyable (owns a socket file descriptor)
  NvecdClient(const NvecdClient&) = delete;
  NvecdClient& operator=(const NvecdClient&) = delete;

  // Movable: the descriptor lives in a move-only owning guard, so the defaulted
  // move operations leave the source holding no descriptor. Exactly one object
  // is ever responsible for closing a given fd, and a moved-from client reports
  // IsConnected() == false instead of aliasing the descriptor it gave away.
  NvecdClient(NvecdClient&&) = default;
  NvecdClient& operator=(NvecdClient&&) = default;

  ~NvecdClient() { Disconnect(); }

  bool Connect() {
    int attempts = 0;
    int max_attempts = 1 + config_.retry_count;

    while (attempts < max_attempts) {
      if (attempts > 0) {
        std::cerr << "\nRetrying in " << config_.retry_interval << " seconds... (attempt " << (attempts + 1) << "/"
                  << max_attempts << ")\n";
        sleep(config_.retry_interval);
      }

      bool connected = false;
      int saved_errno = 0;
      if (!config_.socket_path.empty()) {
        sock_ = nvecd::utils::FDGuard{nvecd::client::transport::ConnectUnixSocket(config_.socket_path, kCliTimeoutMs)};
        connected = sock_.Get() >= 0;
        saved_errno = connected ? 0 : errno;
      } else {
        struct addrinfo* candidates = nullptr;
        if (auto resolve_error = nvecd::client::transport::ResolveHostV4(config_.host, config_.port, &candidates)) {
          std::cerr << *resolve_error << '\n';
          sock_ = nvecd::utils::FDGuard{};
          return false;  // A name that does not resolve will not resolve on a retry
        }
        const nvecd::utils::ScopeGuard release_candidates([candidates]() { ::freeaddrinfo(candidates); });

        // Resolution can yield several addresses for one name; try them in order so
        // an unreachable first candidate does not fail an otherwise usable host.
        for (const struct addrinfo* candidate = candidates; candidate != nullptr; candidate = candidate->ai_next) {
          sock_ = nvecd::utils::FDGuard{socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol)};
          if (sock_.Get() < 0) {
            std::cerr << "Failed to create socket: " << strerror(errno) << '\n';
            continue;
          }
          (void)nvecd::client::transport::ConfigureNoSigpipe(sock_.Get());

          nvecd::client::transport::ApplySocketTimeouts(sock_.Get(), kCliTimeoutMs);

          if (connect(sock_.Get(), candidate->ai_addr, candidate->ai_addrlen) == 0) {
            connected = true;
            break;
          }
          // Read errno before the guard closes the descriptor, which may overwrite it.
          saved_errno = errno;
          sock_ = nvecd::utils::FDGuard{};
        }
      }

      if (!connected) {
        if (saved_errno == 0) {
          // No candidate survived socket creation; the message is already printed.
          attempts++;
          continue;
        }
        std::cerr << "Connection failed: " << strerror(saved_errno) << '\n';

        // Provide helpful hints based on error type
        if (!config_.socket_path.empty()) {
          if (saved_errno == ECONNREFUSED || saved_errno == ENOENT) {
            std::cerr << "\nCheck that the nvecd server is running and listening on " << config_.socket_path << "\n";
          }
        } else if (saved_errno == ECONNREFUSED) {
          std::cerr << "\nPossible reasons:\n";
          std::cerr << "  1. nvecd server is not running\n";
          std::cerr << "  2. Server is still initializing (loading snapshot)\n";
          std::cerr << "  3. Wrong port (check config.yaml - default is " << nvecd::client::kDefaultPort << ")\n";
          std::cerr << "\nTo check server status:\n";
          std::cerr << "  ps aux | grep nvecd\n";
          std::cerr << "  lsof -i -P | grep LISTEN | grep " << config_.port << "\n";
        } else if (saved_errno == ETIMEDOUT) {
          std::cerr << "\nServer is not responding. Check if the server is running and network is accessible.\n";
        } else if (saved_errno == ENETUNREACH || saved_errno == EHOSTUNREACH) {
          std::cerr << "\nNetwork is unreachable. Check hostname and network connectivity.\n";
        }

        // Only retry while the server is not ready yet: refused, or (Unix socket) not created yet
        const bool not_ready = saved_errno == ECONNREFUSED || (!config_.socket_path.empty() && saved_errno == ENOENT);
        if (!not_ready) {
          return false;
        }

        attempts++;
        continue;
      }

      // Connected successfully
      if (attempts > 0) {
        std::cerr << "\nConnected successfully after " << attempts << " retry(ies)!\n\n";
      }
      return true;
    }

    return false;
  }

  void Disconnect() const {
    // Move-assigning an empty guard closes the descriptor this client owns.
    sock_ = nvecd::utils::FDGuard{};
    response_buffer_.clear();
    debug_mode_ = false;
  }

  [[nodiscard]] bool IsConnected() const { return sock_.Get() >= 0; }

  [[nodiscard]] std::string SendCommand(const std::string& command) const {
    // One call is exactly one command line: an embedded CR/LF would put a second
    // command on the wire and desynchronize every reply after it.
    if (auto invalid = nvecd::client::transport::ValidateNoFramingBytes(command, "command")) {
      return "(error) " + *invalid;
    }
    if (!IsConnected()) {
      return "(error) Not connected";
    }

    // Send command with \n
    std::string msg = command + "\n";
    int io_error = 0;
    if (!nvecd::client::transport::SendAll(sock_.Get(), msg, &io_error)) {
      const int saved_errno = io_error;
      Disconnect();
      if (saved_errno == EPIPE || saved_errno == ECONNRESET) {
        return "(error) SERVER_DISCONNECTED: Connection lost while sending command. The server may have crashed or "
               "been shut down.";
      }
      return "(error) Failed to send command: " + std::string(strerror(saved_errno));
    }

    // Receive response. A single recv() may return only part of a multi-line
    // SIM/SIMV response, so loop until length-aware framing reports completion.
    std::string response;
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
    char buffer[kReceiveBufferSize];

    const auto frame = nvecd::client::transport::FrameForCommand(command, debug_mode_);
    nvecd::client::transport::ResponseScanner scanner(frame);
    // Snapshot save/load/verify can legitimately outlast the interactive deadline.
    if (frame.long_running) {
      nvecd::client::transport::SetReceiveTimeout(sock_.Get(),
                                                  nvecd::client::transport::AdminReceiveTimeoutMs(kCliTimeoutMs));
    }
    const nvecd::utils::ScopeGuard restore_timeout([this, &frame]() {
      if (frame.long_running && IsConnected()) {
        nvecd::client::transport::SetReceiveTimeout(sock_.Get(), kCliTimeoutMs);
      }
    });
    while (true) {
      if (const auto response_length = nvecd::client::transport::ScanResponseLength(response_buffer_, scanner)) {
        response.assign(response_buffer_.data(), *response_length);
        response_buffer_.erase(0, *response_length);
        break;
      }
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
      const ssize_t received =
          nvecd::client::transport::ReceiveRetryingEintr(sock_.Get(), buffer, sizeof(buffer), &io_error);
      if (received <= 0) {
        const bool has_incomplete_response = !response_buffer_.empty();
        Disconnect();
        if (received == 0) {
          if (has_incomplete_response) {
            return "(error) Protocol response ended before its frame was complete";
          }
          return "(error) SERVER_DISCONNECTED: Server closed the connection. This usually means:\n"
                 "  1. Server was shut down gracefully\n"
                 "  2. Server crashed or encountered a fatal error\n"
                 "  3. Server restarted and dropped all connections\n"
                 "\nTry reconnecting to check if the server is still running.";
        }
        const int saved_errno = io_error;
        if (saved_errno == ECONNRESET) {
          return "(error) SERVER_DISCONNECTED: Connection reset by server. The server may have crashed.";
        }
        if (nvecd::client::transport::IsReceiveTimeout(saved_errno)) {
          return "(error) SERVER_TIMEOUT: Server did not respond in time. It may be under heavy load or frozen.";
        }
        return "(error) Failed to receive response: " + std::string(strerror(saved_errno));
      }

      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
      response_buffer_.append(buffer, static_cast<size_t>(received));
      if (response_buffer_.size() > nvecd::client::transport::kMaxBufferedResponseBytes) {
        Disconnect();
        return "(error) Protocol response exceeds 64 MiB limit";
      }
    }

    // Remove trailing \r\n
    while (!response.empty() && (response.back() == '\n' || response.back() == '\r')) {
      response.pop_back();
    }

    nvecd::client::transport::UpdateDebugMode(response, debug_mode_);

    return response;
  }

  /// Server address shown to the user: the socket path, or host:port.
  [[nodiscard]] std::string Endpoint() const {
    return config_.socket_path.empty() ? config_.host + ":" + std::to_string(config_.port) : config_.socket_path;
  }

  void RunInteractive() const {
    std::cout << "nvecd-cli " << Endpoint() << '\n';
#ifdef USE_READLINE
    std::cout << "Type 'quit' or 'exit' to exit, 'help' for help" << '\n';
    std::cout << "Use TAB for context-aware command completion" << '\n';
#else
    std::cout << "Type 'quit' or 'exit' to exit, 'help' for help" << '\n';
#endif
    std::cout << '\n';

#ifdef USE_READLINE
    // Setup readline completion
    rl_attempted_completion_function = CommandCompletion;
#endif

    while (true) {
      // Read command
      std::string line;

#ifdef USE_READLINE
      // Use readline for better line editing and history
      std::string prompt = Endpoint() + "> ";
      // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
      char* raw_input = readline(prompt.c_str());

      if (raw_input == nullptr) {
        // EOF (Ctrl-D)
        std::cout << '\n';
        break;
      }

      // Use RAII to ensure memory is freed even if exception occurs
      // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
      std::unique_ptr<char, decltype(&free)> input(raw_input, &free);

      line = input.get();

      // Trim whitespace
      line.erase(0, line.find_first_not_of(" \t\r\n"));
      auto pos = line.find_last_not_of(" \t\r\n");
      if (pos != std::string::npos) {
        line.erase(pos + 1);
      }

      // Add to history if non-empty
      if (!line.empty()) {
        add_history(input.get());
      }
      // input is automatically freed by unique_ptr destructor
#else
      // Fallback to std::getline
      std::cout << Endpoint() << "> ";
      std::cout.flush();

      if (!std::getline(std::cin, line)) {
        break;  // EOF
      }

      // Trim whitespace
      line.erase(0, line.find_first_not_of(" \t\r\n"));
      auto pos = line.find_last_not_of(" \t\r\n");
      if (pos != std::string::npos) {
        line.erase(pos + 1);
      }
#endif

      if (line.empty()) {
        continue;
      }

      // Check for exit commands
      if (line == "quit" || line == "exit") {
        std::cout << "Bye!" << '\n';
        break;
      }

      // Check for help
      if (line == "help") {
        PrintHelp();
        continue;
      }

      // Send command and print response
      std::string response = SendCommand(line);

      // Every failure that drops the socket ends the session; no later command could succeed.
      if (!IsConnected()) {
        PrintResponse(response, false);
        std::cout << "\nConnection to server lost. Exiting...\n";
        break;
      }

      PrintResponse(response, nvecd::client::transport::FrameForCommand(line, false).similarity_search);
    }
  }

  /**
   * @brief Execute a single command and return a process exit code.
   *
   * Returns 0 when the server replied with success and non-zero when it
   * returned an error (or the connection failed), so the CLI is usable in
   * scripts and CI pipelines.
   *
   * @param command Command line to send.
   * @return 0 on success, 1 on an error response.
   */
  [[nodiscard]] int RunSingleCommand(const std::string& command) const {
    std::string response = SendCommand(command);
    const bool valid_response =
        PrintResponse(response, nvecd::client::transport::FrameForCommand(command, false).similarity_search);
    return !valid_response || nvecd::client::transport::IsErrorResponse(response) ? 1 : 0;
  }

  [[nodiscard]] bool Authenticate(const std::string& password) const {
    const std::string response = SendCommand("AUTH " + password);
    if (nvecd::client::transport::IsErrorResponse(response)) {
      PrintResponse(response, false);
      return false;
    }
    return true;
  }

 private:
  static void PrintHelp() {
    std::cout << "Available commands:" << '\n';
    std::cout << "  EVENT <ctx> ADD <id> <score>      - Track user behavior event" << '\n';
    std::cout << "  VECSET <id> <f1> <f2> ... <fN>    - Register or update vector" << '\n';
    std::cout << "  VECDEL <id>                       - Delete vector" << '\n';
    std::cout << "  ITEMDEL <id>                      - Permanently delete an item" << '\n';
    std::cout << "  CTXDEL <ctx>                      - Delete a context and retract its contribution" << '\n';
    std::cout << "  CTXGET <ctx>                      - Show a context's item states" << '\n';
    std::cout << "  METASET <id> <key:value[,..]>      - Register or update item metadata" << '\n';
    std::cout << "  SIM <id> <top_k> [using=<mode>]   - Search similar items by ID" << '\n';
    std::cout << "  SIMV <top_k> <f1> <f2> ... <fN>   - Search similar items by vector" << '\n';
    std::cout << "  REC <ctx> <top_k> [using=<mode>]  - Recommend items for a context" << '\n';
    std::cout << "  TOP <top_k>                       - Search popular items" << '\n';
    std::cout << "  INFO                               - Show server statistics" << '\n';
    std::cout << "  CONFIG SHOW [path]                 - Show current configuration" << '\n';
    std::cout << "  CONFIG HELP [path]                 - Show configuration help" << '\n';
    std::cout << "  CONFIG VERIFY <file>               - Validate a configuration file" << '\n';
    std::cout << "  CACHE STATS                        - Show cache statistics" << '\n';
    std::cout << "  CACHE CLEAR                        - Clear all cache entries" << '\n';
    std::cout << "  CACHE ENABLE                       - Enable the similarity cache" << '\n';
    std::cout << "  CACHE DISABLE                      - Disable the similarity cache" << '\n';
    std::cout << "  DUMP SAVE [filename]               - Save snapshot to disk" << '\n';
    std::cout << "  DUMP LOAD <filename>               - Load snapshot from disk" << '\n';
    std::cout << "  DUMP VERIFY <filename>             - Verify snapshot integrity" << '\n';
    std::cout << "  DUMP INFO <filename>               - Show snapshot metadata" << '\n';
    std::cout << "  DUMP STATUS                        - Show snapshot save progress" << '\n';
    std::cout << "  REPLICATION STATUS                 - Show role, lag and connected replicas" << '\n';
    std::cout << "  REPLICATION FOLLOW <host> <port> [DISCARD] - Become a replica of a primary" << '\n';
    std::cout << "  REPLICATION PROMOTE [FORCE]        - Become a primary" << '\n';
    std::cout << "  REPLICATION HANDOVER <host> <port> <timeout_ms> - Hand the primary role to a replica" << '\n';
    std::cout << "  AUTH <password>                    - Authenticate (see --password-file/--password-env)" << '\n';
    std::cout << "  DEBUG ON                           - Enable debug mode" << '\n';
    std::cout << "  DEBUG OFF                          - Disable debug mode" << '\n';
    std::cout << '\n';
    std::cout << "Search modes (for SIM command):" << '\n';
    std::cout << "  using=vectors  - Content-based similarity" << '\n';
    std::cout << "  using=events   - Behavior-based similarity (co-occurrence)" << '\n';
    std::cout << "  using=fusion   - Hybrid: vectors + events" << '\n';
    std::cout << '\n';
    std::cout << "Examples:" << '\n';
    std::cout << "  EVENT user_alice ADD product123 100          # Track purchase" << '\n';
    std::cout << "  VECSET product123 0.1 0.2 0.3 0.4            # Register 4-dim vector" << '\n';
    std::cout << "  METASET product123 category:electronics      # Register metadata" << '\n';
    std::cout << "  SIM product123 10 using=vectors              # Top-10 content similar" << '\n';
    std::cout << "  SIM product123 10 using=fusion               # Top-10 hybrid" << '\n';
    std::cout << "  SIMV 10 0.5 0.3 0.2 0.1                      # Search by query vector" << '\n';
    std::cout << '\n';
    std::cout << "Other commands:" << '\n';
    std::cout << "  quit/exit - Exit the client" << '\n';
    std::cout << "  help      - Show this help" << '\n';
  }

  static bool PrintResponse(const std::string& response, bool search_response) {
    // Parse response type
    if (search_response && !nvecd::client::transport::IsErrorResponse(response)) {
      // Search response: OK RESULTS <count>, then <count> "<id> <score>" lines.
      // EXPLAIN and DEBUG blocks after them are printed line by line.
      const auto parsed = nvecd::client::transport::ParseSearchResponse(response);
      if (!parsed) {
        std::cout << "(error) Invalid search response" << '\n' << std::flush;
        return false;
      }

      std::cout << "(" << parsed->results.size() << " results)" << '\n';

      for (size_t i = 0; i < parsed->results.size(); ++i) {
        std::cout << (i + 1) << ") " << parsed->results[i].id << " (score: " << parsed->results[i].score << ")\n";
      }

      PrintBlockLines(parsed->explain_block);
      PrintBlockLines(parsed->debug_block);
    } else if (response == "OK DEBUG_ON") {
      std::cout << "Debug mode enabled" << '\n';
    } else if (response == "OK DEBUG_OFF") {
      std::cout << "Debug mode disabled" << '\n';
    } else if (response.find("OK") == 0) {
      // Generic OK response - print everything after "OK "
      if (response.length() > kOkPrefixLength) {
        std::cout << response.substr(kOkPrefixLength) << '\n';
      } else {
        std::cout << "OK" << '\n';
      }
    } else if (response.find("ERROR") == 0) {
      // Error response
      std::cout << "(error) " << nvecd::client::transport::ErrorBody(response) << '\n';
    } else {
      // Unknown response
      std::cout << response << '\n';
    }

    // CRITICAL: Explicit flush required for popen() to capture output
    // Short responses like "OK\n" may not trigger automatic flush before process exit
    std::cout << std::flush;
    return true;
  }

  Config config_;
  mutable nvecd::utils::FDGuard sock_;
  mutable std::string response_buffer_;
  mutable bool debug_mode_{false};
};

void PrintUsage(const char* program_name) {
  std::cout << "Usage: " << program_name << " [OPTIONS] [COMMAND]" << '\n';
  std::cout << '\n';
  std::cout << "Options:" << '\n';
  std::cout << "  -h HOST         Server hostname or IPv4 address (default: " << nvecd::client::kDefaultHost << ")"
            << '\n';
  std::cout << "  -p PORT         Server port (default: " << nvecd::client::kDefaultPort << ")" << '\n';
  std::cout << "  -s SOCKET       Unix domain socket path (cannot be combined with -h/-p)" << '\n';
  std::cout << "  --retry N       Retry connection N times if refused (default: 0)" << '\n';
  std::cout << "  --wait-ready    Keep retrying until server is ready (max 100 attempts)" << '\n';
  std::cout << "  --password-file FILE  Read AUTH password from a private file" << '\n';
  std::cout << "  --password-env NAME   Read AUTH password from an environment variable" << '\n';
  std::cout << "  --help          Show this help" << '\n';
  std::cout << '\n';
  std::cout << "Examples:" << '\n';
  std::cout << "  " << program_name << "                           # Interactive mode" << '\n';
  std::cout << "  " << program_name << " -h localhost -p " << nvecd::client::kDefaultPort
            << "     # Connect to specific server" << '\n';
  std::cout << "  " << program_name << " -s /tmp/nvecd.sock INFO   # Connect over a Unix socket" << '\n';
  std::cout << "  " << program_name << " --retry 5 INFO            # Retry 5 times if server not ready" << '\n';
  std::cout << "  " << program_name << " --wait-ready INFO         # Wait until server is ready" << '\n';
  std::cout << "  " << program_name << " SIM product123 10         # Execute single command" << '\n';
}

}  // namespace

int main(int argc, char* argv[]) {
  // CRITICAL: Line-buffered stdout ensures output is flushed on newlines
  // Required for popen() to capture output before process termination
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  Config config;
  std::vector<std::string> command_args;
  bool tcp_endpoint_given = false;  // -h or -p present

  // Parse arguments
  for (int i = 1; i < argc; ++i) {
    // Standard C main() argv access requires pointer arithmetic
    std::string arg(argv[i]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)

    if (arg == "--help") {
      PrintUsage(argv[0]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      return 0;
    }
    if (arg == "-h") {
      if (i + 1 < argc) {
        config.host = argv[++i];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        tcp_endpoint_given = true;
      } else {
        std::cerr << "Error: -h requires an argument" << '\n';
        return 1;
      }
    } else if (arg == "-p") {
      if (i + 1 < argc) {
        ++i;
        const char* port_str = argv[i];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        char* end = nullptr;
        errno = 0;
        long port_val = std::strtol(port_str, &end, 10);
        if (errno != 0 || end == port_str || *end != '\0' || port_val < 0 || port_val > 65535) {
          std::cerr << "Error: Invalid port number" << '\n';
          return 1;
        }
        config.port = static_cast<uint16_t>(port_val);
        tcp_endpoint_given = true;
      } else {
        std::cerr << "Error: -p requires an argument" << '\n';
        return 1;
      }
    } else if (arg == "-s") {
      if (i + 1 < argc && argv[i + 1][0] != '\0') {  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        config.socket_path = argv[++i];              // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      } else {
        std::cerr << "Error: -s requires an argument" << '\n';
        return 1;
      }
    } else if (arg == "--retry") {
      if (i + 1 < argc) {
        ++i;
        const char* retry_str = argv[i];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        char* retry_end = nullptr;
        errno = 0;
        long retry_val = std::strtol(retry_str, &retry_end, 10);
        if (errno != 0 || retry_end == retry_str || *retry_end != '\0' || retry_val < 0 || retry_val > INT_MAX) {
          std::cerr << "Error: Invalid retry count" << '\n';
          return 1;
        }
        config.retry_count = static_cast<int>(retry_val);
      } else {
        std::cerr << "Error: --retry requires an argument" << '\n';
        return 1;
      }
    } else if (arg == "--wait-ready") {
      config.retry_count = kMaxWaitReadyRetries;  // Max retries for --wait-ready (~5 minutes)
    } else if (arg == "--password-file") {
      if (i + 1 >= argc || config.password.has_value()) {
        std::cerr << "Error: --password-file requires one exclusive secret source" << '\n';
        return 1;
      }
      std::string error;
      auto password = ReadPasswordFile(argv[++i],  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                                       &error);
      if (!password.has_value()) {
        std::cerr << "Error: " << error << '\n';
        return 1;
      }
      config.password = std::move(*password);
    } else if (arg == "--password-env") {
      if (i + 1 >= argc || config.password.has_value()) {
        std::cerr << "Error: --password-env requires one exclusive secret source" << '\n';
        return 1;
      }
      const char* variable_name = argv[++i];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      const char* value = std::getenv(variable_name);
      if (value == nullptr) {
        std::cerr << "Error: environment variable is not set" << '\n';
        return 1;
      }
      std::string password(value);
      std::string error;
      if (!ValidatePassword(&password, &error)) {
        std::cerr << "Error: " << error << '\n';
        return 1;
      }
      config.password = std::move(password);
    } else {
      // Assume remaining args are a command
      for (int j = i; j < argc; ++j) {
        command_args.emplace_back(argv[j]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      }
      config.interactive = false;
      break;
    }
  }

  if (!config.socket_path.empty() && tcp_endpoint_given) {
    std::cerr << "Error: -s cannot be combined with -h or -p" << '\n';
    return 1;
  }

  // An empty argument would vanish from the joined command line and shift the
  // arguments after it onto the wrong fields.
  for (const std::string& arg : command_args) {
    if (arg.empty()) {
      std::cerr << "Error: empty command argument" << '\n';
      return 1;
    }
  }

  // Create client and connect
  NvecdClient client(config);
  if (!client.Connect()) {
    return 1;
  }
  if (config.password.has_value() && !client.Authenticate(*config.password)) {
    return 1;
  }

  // Run interactive or single command mode
  if (config.interactive) {
    client.RunInteractive();
    return 0;
  }

  // Build command from args
  std::ostringstream command;
  for (size_t i = 0; i < command_args.size(); ++i) {
    if (i > 0) {
      command << " ";
    }
    command << command_args[i];
  }
  // Propagate an error response as a non-zero exit code for scripting/CI.
  return client.RunSingleCommand(command.str());
}
