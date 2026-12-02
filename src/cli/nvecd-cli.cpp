/**
 * @file nvecd-cli.cpp
 * @brief Command-line client for nvecd (redis-cli style)
 *
 * Exit status: 0 success, 1 the server answered ERROR, 2 usage error, 3 the
 * connection failed or was lost. Errors go to stderr. --raw writes each reply's
 * bytes exactly as received, CR LF line endings included; the default rendering
 * numbers search results, prints a GET value alone, shows an "OK <WORD>" line
 * through utils::kReplyWordTexts and every other line as it is. Help and
 * completion come from server/command_table.h.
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
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/nvecdclient.h"
#include "client/protocol_transport.h"
#include "server/command_table.h"
#include "utils/fd_guard.h"
#include "utils/response_words.h"
#include "version.h"

// Try to use readline if available
#ifdef HAVE_READLINE
#include <readline/history.h>
#include <readline/readline.h>
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define USE_READLINE 1
#endif

namespace {

namespace command_table = nvecd::server::command_table;
namespace transport = nvecd::client::transport;

// Buffer and string prefix size constants
constexpr size_t kReceiveBufferSize = 65536;  // Receive buffer size (64KB)
constexpr int kMaxWaitReadyRetries = 100;     // Maximum retries for --wait-ready (~5 minutes)
constexpr uint32_t kCliTimeoutMs = 5000;      // Interactive send/receive deadline

constexpr std::string_view kProgramName = "nvecd-cli";

/// Process exit status.
constexpr int kExitOk = 0;
constexpr int kExitServerError = 1;
constexpr int kExitUsage = 2;
constexpr int kExitTransport = 3;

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

/**
 * @brief Prints a status reply: an "OK <WORD> ..." first line through utils::kReplyWordTexts, the rest verbatim
 *
 * A word with a row shows the row's text, followed by any arguments after the word; any other "OK " line shows
 * without the "OK ". Every other first line is printed as it is.
 */
void PrintStatusReply(std::string_view reply) {
  std::string_view first_line;
  size_t next = 0;
  (void)transport::ReadResponseLine(reply, 0, first_line, next);
  const std::string_view word = nvecd::utils::ReplyWord(first_line);
  if (word.empty()) {
    std::cout << first_line << '\n';
  } else {
    std::string_view rest = first_line.substr(nvecd::utils::kOkPrefix.size());
    for (const auto& entry : nvecd::utils::kReplyWordTexts) {
      if (entry.word == word) {
        std::cout << entry.text;
        rest.remove_prefix(word.size());
        break;
      }
    }
    std::cout << rest << '\n';
  }
  PrintBlockLines(reply.substr(next));
}

/// Prints @p count "<id> <score>" rows from @p cursor as "<n>) <id> (score: <score>)"; returns the offset after them.
size_t PrintResultRows(std::string_view reply, size_t cursor, size_t count) {
  std::string_view line;
  size_t next = cursor;
  for (size_t i = 0; i < count && transport::ReadResponseLine(reply, cursor, line, next); ++i) {
    const std::string_view id = transport::NextToken(line);
    const std::string_view score = transport::NextToken(line);
    std::cout << (i + 1) << ") " << id << " (score: " << score << ")\n";
    cursor = next;
  }
  return cursor;
}

/// Renders a RESULTS reply with the scores as the server wrote them; false when the reply is malformed.
bool PrintSearchReply(std::string_view reply) {
  const auto parsed = transport::ParseSearchResponse(reply);
  if (!parsed) {
    return false;
  }
  std::string_view line;
  size_t next = 0;
  (void)transport::ReadResponseLine(reply, 0, line, next);
  std::cout << "(" << parsed->results.size() << " results)" << '\n';
  size_t cursor = PrintResultRows(reply, next, parsed->results.size());
  PrintBlockLines(parsed->explain_block);
  cursor += parsed->explain_block.size();
  if (parsed->explore_block) {
    (void)transport::ReadResponseLine(reply, cursor, line, next);
    std::cout << line << '\n';
    PrintResultRows(reply, next, parsed->explored.size());
  }
  PrintBlockLines(parsed->debug_block);
  return true;
}

/// The value of a one-row VARIABLES reply to GET, or nullopt for any other command or reply.
std::optional<std::string_view> GetScalar(std::string_view command, std::string_view reply) {
  if (!transport::EqualsAsciiIgnoreCase(transport::NextToken(command), "GET")) {
    return std::nullopt;
  }
  std::string_view header;
  std::string_view row;
  std::string_view end;
  size_t next = 0;
  if (!transport::ReadResponseLine(reply, 0, header, next) ||
      nvecd::utils::ReplyWord(header) != nvecd::utils::kReplyVariables ||
      !transport::ReadResponseLine(reply, next, row, next) || !transport::ReadResponseLine(reply, next, end, next) ||
      end != nvecd::utils::kEndLine || next != reply.size()) {
    return std::nullopt;
  }
  header.remove_prefix(nvecd::utils::kOkPrefix.size() + nvecd::utils::kReplyVariables.size());
  if (transport::NextToken(header) != "1" || !transport::NextToken(header).empty()) {
    return std::nullopt;
  }
  const size_t separator = row.find(": ");
  if (separator == std::string_view::npos) {
    return std::nullopt;
  }
  std::string_view value = row.substr(separator + 2);
  for (const std::string_view suffix : {std::string_view(" (mutable)"), std::string_view(" (immutable)")}) {
    if (value.size() >= suffix.size() && value.substr(value.size() - suffix.size()) == suffix) {
      value.remove_suffix(suffix.size());
      return value;
    }
  }
  return std::nullopt;
}

bool ValidatePassword(std::string* password, std::string* error) {
  if (password->empty()) {
    *error = "password is empty";
    return false;
  }
  if (password->size() > transport::kMaxPasswordBytes) {
    *error = "password exceeds " + std::to_string(transport::kMaxPasswordBytes) + " bytes";
    return false;
  }
  if (auto invalid = transport::ValidateNoFramingBytes(*password, "password")) {
    *error = *invalid;
    return false;
  }
  return true;
}

/// Strips leading and trailing blanks and line breaks in place.
void TrimWhitespace(std::string& line) {
  line.erase(0, line.find_first_not_of(" \t\r\n"));
  const auto pos = line.find_last_not_of(" \t\r\n");
  if (pos != std::string::npos) {
    line.erase(pos + 1);
  }
}

/**
 * @brief Parses @p text as a decimal integer in [@p min, @p max]
 *
 * @param name What the value is, for "Invalid <name>: <text> (must be <min> to <max>)" in @p error
 * @return The value, or nullopt with @p error set for any other input
 */
std::optional<long> ParseBoundedInt(const char* text, std::string_view name, long min, long max, std::string* error) {
  char* end = nullptr;
  errno = 0;
  const long value = std::strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || value < min || value > max) {
    *error = "Invalid " + std::string(name) + ": " + text + " (must be " + std::to_string(min) + " to " +
             std::to_string(max) + ")";
    return std::nullopt;
  }
  return value;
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
  password.resize(transport::kMaxPasswordBytes + 2);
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

/**
 * @brief Help text of one command form: verb, subcommand, positional arguments and every option it accepts
 *
 * The options take the place of command_table::kOptionsSlot in the synopsis, or follow it when it has none.
 */
std::string CommandHelpLine(const command_table::CommandSpec& spec) {
  std::string options;
  for (const auto& option : command_table::kSearchOptions) {
    if ((spec.search_options & option.bit) != 0) {
      options.append(" [").append(option.name).append("=").append(option.value_hint).append("]");
    }
  }
  std::string_view extra = spec.extra_options;
  for (std::string_view name = transport::NextToken(extra); !name.empty(); name = transport::NextToken(extra)) {
    options.append(" [").append(name).append("=<value>]");
  }

  std::string synopsis(spec.synopsis);
  if (const size_t slot = synopsis.find(command_table::kOptionsSlot); slot != std::string::npos) {
    // Each rendered option carries its own leading space, which replaces the slot's.
    size_t start = slot;
    size_t end = slot + command_table::kOptionsSlot.size();
    if (slot > 0 && synopsis[slot - 1] == ' ') {
      --start;
    } else if (!options.empty()) {
      options.erase(0, 1);
    } else if (end < synopsis.size() && synopsis[end] == ' ') {
      ++end;
    }
    synopsis.replace(start, end - start, options);
    options.clear();
  }
  std::string text(spec.verb);
  for (const std::string_view part : {spec.subcommand, std::string_view(synopsis)}) {
    if (!part.empty()) {
      text.append(" ").append(part);
    }
  }
  return text + options;
}

void PrintCommandList() {
  std::cout << "Commands:" << '\n';
  for (const auto& spec : command_table::kCommands) {
    std::cout << "  " << CommandHelpLine(spec) << '\n';
  }
}

#ifdef USE_READLINE
/// Whether kCommands[index] is the first row of its verb.
bool FirstRowOfVerb(size_t index) {
  for (size_t earlier = 0; earlier < index; ++earlier) {
    if (command_table::kCommands[earlier].verb == command_table::kCommands[index].verb) {
      return false;
    }
  }
  return true;
}

/// Whether @p line begins with the AUTH verb, in any letter case.
bool IsAuthLine(std::string_view line) {
  return transport::EqualsAsciiIgnoreCase(line.substr(0, 4), "AUTH");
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
    if (strncasecmp(name.c_str(), text, len) == 0) {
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

/// Offer @p keywords as the completions for the word being typed.
char** Complete(const char* text, std::vector<std::string> keywords) {
  if (keywords.empty()) {
    return nullptr;
  }
  current_keywords = std::move(keywords);
  return rl_completion_matches(text, KeywordGeneratorWrapper);
}

/// Option names, as "name=", that the command form @p spec accepts.
std::vector<std::string> OptionCompletions(const command_table::CommandSpec& spec) {
  std::vector<std::string> names;
  for (const auto& option : command_table::kSearchOptions) {
    if ((spec.search_options & option.bit) != 0) {
      names.push_back(std::string(option.name) + "=");
    }
  }
  std::string_view extra = spec.extra_options;
  for (std::string_view name = transport::NextToken(extra); !name.empty(); name = transport::NextToken(extra)) {
    names.push_back(std::string(name) + "=");
  }
  return names;
}

/**
 * @brief Completion function for readline: verbs, then subcommands, then option names
 */
char** CommandCompletion(const char* text, int start, int /* end */) {
  // Disable default filename completion
  rl_attempted_completion_over = 1;

  const std::vector<std::string> tokens = ParseTokens(std::string(rl_line_buffer, start));
  if (tokens.empty()) {
    std::vector<std::string> verbs;
    for (size_t i = 0; i < command_table::kCommands.size(); ++i) {
      if (FirstRowOfVerb(i)) {
        verbs.emplace_back(command_table::kCommands[i].verb);
      }
    }
    verbs.insert(verbs.end(), {"quit", "exit", "help"});
    return Complete(text, std::move(verbs));
  }

  std::vector<std::string> subcommands;
  const command_table::CommandSpec* form = nullptr;
  for (const auto& spec : command_table::kCommands) {
    if (!transport::EqualsAsciiIgnoreCase(spec.verb, tokens[0])) {
      continue;
    }
    if (spec.subcommand.empty()) {
      form = &spec;
    } else if (tokens.size() == 1) {
      subcommands.emplace_back(spec.subcommand);
    } else if (transport::EqualsAsciiIgnoreCase(spec.subcommand, tokens[1])) {
      form = &spec;
    }
  }
  if (!subcommands.empty()) {
    return Complete(text, std::move(subcommands));
  }
  if (form == nullptr) {
    return nullptr;
  }
  std::vector<std::string> options = OptionCompletions(*form);
  if (options.empty()) {
    // A file path argument falls back to readline's filename completion.
    rl_attempted_completion_over = form->synopsis.find("filepath") == std::string_view::npos ? 1 : 0;
    return nullptr;
  }
  rl_completion_append_character = '\0';
  return Complete(text, std::move(options));
}
#endif

struct Config {
  std::string host{nvecd::client::kDefaultHost};
  uint16_t port = nvecd::client::kDefaultPort;
  std::string socket_path;  // Unix domain socket path (empty = use TCP)
  bool interactive = true;
  bool raw = false;        // Print reply bytes verbatim
  int retry_count = 0;     // Number of retries (0 = no retry)
  int retry_interval = 3;  // Seconds between retries
  std::optional<std::string> password;
};

/// Outcome of sending one command.
struct Reply {
  enum class Kind {
    kReply,           ///< text holds the reply frame as received
    kRefused,         ///< The command was not sent; text says why
    kTransportError,  ///< The connection failed; text says how
  };
  Kind kind = Kind::kReply;
  std::string text;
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
        sock_ = nvecd::utils::FDGuard{transport::ConnectUnixSocket(config_.socket_path, kCliTimeoutMs)};
        connected = sock_.Get() >= 0;
        saved_errno = connected ? 0 : errno;
      } else {
        struct addrinfo* candidates = nullptr;
        if (auto resolve_error = transport::ResolveHostV4(config_.host, config_.port, &candidates)) {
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
          (void)transport::ConfigureNoSigpipe(sock_.Get());

          transport::ApplySocketTimeouts(sock_.Get(), kCliTimeoutMs);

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
  }

  [[nodiscard]] bool IsConnected() const { return sock_.Get() >= 0; }

  [[nodiscard]] Reply SendCommand(const std::string& command) const {
    // One call is exactly one command line: an embedded CR/LF would put a second
    // command on the wire and desynchronize every reply after it.
    if (auto invalid = transport::ValidateNoFramingBytes(command, "command")) {
      return {Reply::Kind::kRefused, *invalid};
    }
    if (!IsConnected()) {
      return {Reply::Kind::kTransportError, "Not connected"};
    }

    // Send command with \n
    std::string msg = command + "\n";
    int io_error = 0;
    if (!transport::SendAll(sock_.Get(), msg, &io_error)) {
      const int saved_errno = io_error;
      Disconnect();
      if (saved_errno == EPIPE || saved_errno == ECONNRESET) {
        return {Reply::Kind::kTransportError,
                "SERVER_DISCONNECTED: Connection lost while sending command. The server may have crashed or been "
                "shut down."};
      }
      return {Reply::Kind::kTransportError, "Failed to send command: " + std::string(strerror(saved_errno))};
    }

    // Receive response. A single recv() may return only part of a multi-line
    // SIM/SIMV response, so loop until length-aware framing reports completion.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
    char buffer[kReceiveBufferSize];

    const bool long_running = transport::IsLongRunningCommand(command);
    transport::ResponseScanner scanner;
    // Snapshot save/load/verify can legitimately outlast the interactive deadline.
    if (long_running) {
      transport::SetReceiveTimeout(sock_.Get(), transport::AdminReceiveTimeoutMs(kCliTimeoutMs));
    }
    const nvecd::utils::ScopeGuard restore_timeout([this, long_running]() {
      if (long_running && IsConnected()) {
        transport::SetReceiveTimeout(sock_.Get(), kCliTimeoutMs);
      }
    });
    while (true) {
      if (const auto response_length = transport::ScanResponseLength(response_buffer_, scanner)) {
        Reply reply{Reply::Kind::kReply, response_buffer_.substr(0, *response_length)};
        response_buffer_.erase(0, *response_length);
        return reply;
      }
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
      const ssize_t received = transport::ReceiveRetryingEintr(sock_.Get(), buffer, sizeof(buffer), &io_error);
      if (received <= 0) {
        const bool has_incomplete_response = !response_buffer_.empty();
        Disconnect();
        if (received == 0) {
          if (has_incomplete_response) {
            return {Reply::Kind::kTransportError, "Protocol response ended before its frame was complete"};
          }
          return {Reply::Kind::kTransportError,
                  "SERVER_DISCONNECTED: Server closed the connection. This usually means:\n"
                  "  1. Server was shut down gracefully\n"
                  "  2. Server crashed or encountered a fatal error\n"
                  "  3. Server restarted and dropped all connections"};
        }
        const int saved_errno = io_error;
        if (saved_errno == ECONNRESET) {
          return {Reply::Kind::kTransportError,
                  "SERVER_DISCONNECTED: Connection reset by server. The server may have crashed."};
        }
        if (transport::IsReceiveTimeout(saved_errno)) {
          return {Reply::Kind::kTransportError,
                  "SERVER_TIMEOUT: Server did not respond in time. It may be under heavy load or frozen."};
        }
        return {Reply::Kind::kTransportError, "Failed to receive response: " + std::string(strerror(saved_errno))};
      }

      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
      response_buffer_.append(buffer, static_cast<size_t>(received));
      if (response_buffer_.size() > transport::kMaxBufferedResponseBytes) {
        Disconnect();
        return {Reply::Kind::kTransportError, "Protocol response exceeds 64 MiB limit"};
      }
    }
  }

  /// Server address shown to the user: the socket path, or host:port.
  [[nodiscard]] std::string Endpoint() const {
    return config_.socket_path.empty() ? config_.host + ":" + std::to_string(config_.port) : config_.socket_path;
  }

  /**
   * @brief Read commands until quit, exit or end of input
   *
   * @return 0 when the session ends normally, 3 when the connection was lost and reconnecting failed
   */
  [[nodiscard]] int RunInteractive() {
    std::cout << "nvecd-cli " << Endpoint() << '\n';
    std::cout << "Type 'quit' or 'exit' to exit, 'help' for help" << '\n';
#ifdef USE_READLINE
    std::cout << "Use TAB for context-aware command completion" << '\n';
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

      TrimWhitespace(line);

      // A password must never reach the history.
      if (!line.empty() && !IsAuthLine(line)) {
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

      TrimWhitespace(line);
#endif

      if (line.empty()) {
        continue;
      }

      if (transport::EqualsAsciiIgnoreCase(line, "quit") || transport::EqualsAsciiIgnoreCase(line, "exit")) {
        std::cout << "Bye!" << '\n';
        break;
      }

      if (transport::EqualsAsciiIgnoreCase(line, "help")) {
        PrintHelp();
        continue;
      }

      (void)PrintReply(line, SendCommand(line));

      // A dropped socket gets one reconnect; the command that lost it is not sent again.
      if (!IsConnected()) {
        std::cerr << "Connection to server lost. Reconnecting to " << Endpoint() << "...\n";
        if (!Connect() || (config_.password.has_value() && Authenticate(*config_.password) != kExitOk)) {
          Disconnect();
          std::cerr << "Reconnect failed. Exiting.\n";
          return kExitTransport;
        }
        std::cerr << "Reconnected. The interrupted command may or may not have run.\n";
      }
    }
    return kExitOk;
  }

  /// Send one command, print its reply and return the process exit status for it.
  [[nodiscard]] int RunSingleCommand(const std::string& command) const {
    return PrintReply(command, SendCommand(command));
  }

  /// AUTH with @p password; prints nothing on success, the error otherwise. Returns an exit status.
  [[nodiscard]] int Authenticate(const std::string& password) const {
    const Reply reply = SendCommand("AUTH " + password);
    if (reply.kind == Reply::Kind::kReply && !transport::IsErrorResponse(reply.text)) {
      return kExitOk;
    }
    return PrintReply("AUTH", reply);
  }

 private:
  static void PrintHelp() {
    PrintCommandList();
    std::cout << '\n';
    std::cout << "Client commands:" << '\n';
    std::cout << "  quit, exit  Leave the session" << '\n';
    std::cout << "  help        Show this help" << '\n';
  }

  /// Print @p reply to @p command on stdout, or its error on stderr; returns the exit status it maps to.
  [[nodiscard]] int PrintReply(std::string_view command, const Reply& reply) const {
    int status = kExitOk;
    if (reply.kind == Reply::Kind::kRefused) {
      std::cerr << "(error) " << reply.text << '\n';
      status = kExitUsage;
    } else if (reply.kind == Reply::Kind::kTransportError) {
      std::cerr << "(error) " << reply.text << '\n';
      status = kExitTransport;
    } else if (transport::IsErrorResponse(reply.text)) {
      if (config_.raw) {
        std::cerr << reply.text;
      } else {
        std::string_view line = reply.text;
        line = line.substr(0, line.find_first_of("\r\n"));
        std::cerr << (line.rfind("ERROR", 0) == 0 ? "(error) " : "") << transport::ErrorBody(line) << '\n';
      }
      status = kExitServerError;
    } else if (config_.raw) {
      std::cout << reply.text;
    } else if (const std::string_view first_line =
                   std::string_view(reply.text).substr(0, reply.text.find_first_of("\r\n"));
               nvecd::utils::ReplyWord(first_line) == nvecd::utils::kReplyResults) {
      // A RESULTS reply renders as a search whichever command produced it.
      if (!PrintSearchReply(reply.text)) {
        std::cerr << "(error) Invalid search response" << '\n';
        status = kExitTransport;
      }
    } else if (const auto value = GetScalar(command, reply.text)) {
      std::cout << *value << '\n';
    } else {
      PrintStatusReply(reply.text);
    }

    // CRITICAL: Explicit flush required for popen() to capture output
    // Short responses like "OK\n" may not trigger automatic flush before process exit
    std::cout << std::flush;
    std::cerr << std::flush;
    return status;
  }

  Config config_;
  mutable nvecd::utils::FDGuard sock_;
  mutable std::string response_buffer_;
};

void PrintUsage(const char* program_name) {
  std::cout << "Usage: " << program_name << " [OPTIONS] [--] [COMMAND]" << '\n';
  std::cout << '\n';
  std::cout << "Options:" << '\n';
  std::cout << "  -h, --host HOST       Server hostname or IPv4 address (default: " << nvecd::client::kDefaultHost
            << ")" << '\n';
  std::cout << "  -p, --port PORT       Server port (default: " << nvecd::client::kDefaultPort << ")" << '\n';
  std::cout << "  -s, --socket PATH     Unix domain socket path (cannot be combined with -h/-p)" << '\n';
  std::cout << "  --retry N             Retry connection N times if refused (default: 0)" << '\n';
  std::cout << "  --wait-ready          Keep retrying until server is ready (max 100 attempts)" << '\n';
  std::cout << "  --password-file FILE  Read AUTH password from a private file" << '\n';
  std::cout << "  --password-env NAME   Read AUTH password from an environment variable" << '\n';
  std::cout << "  --raw                 Print replies exactly as the server sent them" << '\n';
  std::cout << "  --help                Show this help" << '\n';
  std::cout << "  --version             Show the version" << '\n';
  std::cout << "  --                    End of options; the rest is the command" << '\n';
  std::cout << '\n';
  std::cout << "Exit status: 0 success, 1 server error reply, 2 usage error, 3 connection failure" << '\n';
  std::cout << '\n';
  PrintCommandList();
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

/// Print "nvecd-cli: <text>" to stderr and return the usage exit status.
int UsageError(const std::string& text) {
  std::cerr << kProgramName << ": " << text << '\n';
  return kExitUsage;
}

}  // namespace

int main(int argc, char* argv[]) {
  // CRITICAL: Line-buffered stdout ensures output is flushed on newlines
  // Required for popen() to capture output before process termination
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  Config config;
  std::vector<std::string> command_args;
  bool tcp_endpoint_given = false;  // -h or -p present
  std::optional<std::string> password_file;
  std::optional<std::string> password_env;

  // Parse arguments
  int i = 1;
  for (; i < argc; ++i) {
    // Standard C main() argv access requires pointer arithmetic
    const std::string arg(argv[i]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (arg.empty() || arg[0] != '-') {
      break;
    }
    if (arg == "--") {
      ++i;
      break;
    }
    if (arg == "--help") {
      PrintUsage(argv[0]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      return kExitOk;
    }
    if (arg == "--version") {
      std::cout << kProgramName << " " << nvecd::Version::String() << '\n';
      return kExitOk;
    }
    if (arg == "--raw") {
      config.raw = true;
      continue;
    }
    if (arg == "--wait-ready") {
      config.retry_count = kMaxWaitReadyRetries;  // Max retries for --wait-ready (~5 minutes)
      continue;
    }
    const bool takes_value = arg == "-h" || arg == "--host" || arg == "-p" || arg == "--port" || arg == "-s" ||
                             arg == "--socket" || arg == "--retry" || arg == "--password-file" ||
                             arg == "--password-env";
    if (!takes_value) {
      return UsageError("unknown option '" + arg + "' (see " + std::string(kProgramName) + " --help)");
    }
    if (i + 1 >= argc) {
      return UsageError(arg + " requires a value");
    }
    const char* value = argv[++i];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    std::string error;
    if (arg == "-h" || arg == "--host") {
      config.host = value;
      tcp_endpoint_given = true;
    } else if (arg == "-p" || arg == "--port") {
      const auto port = ParseBoundedInt(value, "port", 1, std::numeric_limits<uint16_t>::max(), &error);
      if (!port) {
        return UsageError(arg + ": " + error);
      }
      config.port = static_cast<uint16_t>(*port);
      tcp_endpoint_given = true;
    } else if (arg == "-s" || arg == "--socket") {
      if (value[0] == '\0') {
        return UsageError(arg + " requires a value");
      }
      config.socket_path = value;
    } else if (arg == "--retry") {
      const auto retry = ParseBoundedInt(value, "retry count", 0, INT_MAX, &error);
      if (!retry) {
        return UsageError(arg + ": " + error);
      }
      config.retry_count = static_cast<int>(*retry);
    } else if (arg == "--password-file") {
      password_file = value;
    } else {
      password_env = value;
    }
  }
  for (; i < argc; ++i) {
    command_args.emplace_back(argv[i]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  }
  config.interactive = command_args.empty();

  if (!config.socket_path.empty() && tcp_endpoint_given) {
    return UsageError("-s cannot be combined with -h or -p");
  }
  if (password_file && password_env) {
    return UsageError("--password-file and --password-env are mutually exclusive");
  }
  if (password_file) {
    std::string error;
    auto password = ReadPasswordFile(*password_file, &error);
    if (!password) {
      return UsageError("--password-file: " + error);
    }
    config.password = std::move(*password);
  } else if (password_env) {
    const char* value = std::getenv(password_env->c_str());
    if (value == nullptr) {
      return UsageError("--password-env: environment variable is not set");
    }
    std::string password(value);
    std::string error;
    if (!ValidatePassword(&password, &error)) {
      return UsageError("--password-env: " + error);
    }
    config.password = std::move(password);
  }

  // An empty argument would vanish from the joined command line and shift the
  // arguments after it onto the wrong fields.
  std::string command;
  for (const std::string& arg : command_args) {
    if (arg.empty()) {
      return UsageError("empty command argument");
    }
    command += command.empty() ? arg : " " + arg;
  }
  if (auto invalid = transport::ValidateNoFramingBytes(command, "command")) {
    return UsageError(*invalid);
  }

  NvecdClient client(config);
  if (!client.Connect()) {
    return kExitTransport;
  }
  if (config.password.has_value()) {
    if (const int status = client.Authenticate(*config.password); status != kExitOk) {
      return status;
    }
  }

  if (config.interactive) {
    return client.RunInteractive();
  }
  return client.RunSingleCommand(command);
}
