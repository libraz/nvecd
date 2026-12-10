/**
 * @file protocol_transport.h
 * @brief Shared TCP response framing and reliable socket I/O for clients
 */

#pragma once

#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "utils/error.h"
#include "utils/expected.h"
#include "utils/quoted_value.h"
#include "utils/response_words.h"
#include "utils/wire_limits.h"

namespace nvecd::client::transport {

/**
 * @brief Incremental state for scanning one response from a socket.
 *
 * A scanner belongs to one request and is reused after every recv(). Its
 * cursor advances only through newly received bytes, so a large, segmented
 * response is scanned once instead of from its beginning after each packet.
 * The first line decides the framing (utils::IsMultiLineReplyHeader); the
 * command that was sent and the connection's DEBUG state play no part.
 */
struct ResponseScanner {
  enum class Mode { kHeader, kEndLines, kDone };

  Mode mode = Mode::kHeader;
  size_t scan_offset = 0;
  size_t line_start = 0;
  size_t completed_length = 0;
};

struct ParsedSearchResult {
  std::string id;
  float score = 0.0F;
};

/**
 * @brief Strictly parsed search response, with optional EXPLAIN, EXPLORE and DEBUG blocks before END.
 *
 * The explanation lines and the block views refer to the original response
 * string and remain valid for as long as that string does.
 */
struct ParsedSearchResponse {
  std::vector<ParsedSearchResult> results;
  std::vector<std::string_view> explain;     ///< Raw explanation lines in result order
  std::string_view explain_block;            ///< Complete EXPLAIN block, empty when absent
  std::vector<ParsedSearchResult> explored;  ///< EXPLORE rows in server order
  bool explore_block = false;                ///< Whether an EXPLORE block was present, even with no rows
  std::string_view debug_block;              ///< Complete DEBUG block, empty when absent
};

// Upper bound on the bytes a client buffers for one response. A peer that never
// completes a frame would otherwise grow the buffer without limit, so both the
// library and the CLI stop at the same point rather than at two limits that can
// drift apart.
constexpr size_t kMaxBufferedResponseMiB = 64;
constexpr size_t kMaxBufferedResponseBytes = kMaxBufferedResponseMiB * 1024U * 1024U;

// Receive deadline for DUMP SAVE, DUMP LOAD, DUMP VERIFY and every REPLICATION subcommand except STATUS, which can
// outlast a query by far; typed methods, SendCommand and nvecd-cli alike (IsLongRunningCommand).
constexpr uint32_t kAdminTimeoutMs = 3600U * 1000U;

/// Receive deadline for a long-running command: never shorter than the configured timeout.
constexpr uint32_t AdminReceiveTimeoutMs(uint32_t configured_timeout_ms) {
  return configured_timeout_ms > kAdminTimeoutMs ? configured_timeout_ms : kAdminTimeoutMs;
}

using nvecd::utils::kMaxPasswordBytes;
using nvecd::utils::ValidateNoFramingBytes;

constexpr std::string_view kErrorPrefix = "ERROR ";

inline bool EqualsAsciiIgnoreCase(std::string_view lhs, std::string_view rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (size_t index = 0; index < lhs.size(); ++index) {
    unsigned char left = static_cast<unsigned char>(lhs[index]);
    unsigned char right = static_cast<unsigned char>(rhs[index]);
    if (left >= 'a' && left <= 'z') {
      left = static_cast<unsigned char>(left - ('a' - 'A'));
    }
    if (right >= 'a' && right <= 'z') {
      right = static_cast<unsigned char>(right - ('a' - 'A'));
    }
    if (left != right) {
      return false;
    }
  }
  return true;
}

/// Line prefixes of the blocks that may follow a search reply's rows.
inline constexpr std::string_view kExplainPrefix = "# EXPLAIN ";
inline constexpr std::string_view kExplorePrefix = "# EXPLORE ";
inline constexpr std::string_view kDebugPrefix = "# DEBUG ";

inline std::string_view NextToken(std::string_view& input) {
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front())) != 0) {
    input.remove_prefix(1);
  }
  size_t length = 0;
  while (length < input.size() && std::isspace(static_cast<unsigned char>(input[length])) == 0) {
    ++length;
  }
  const std::string_view token = input.substr(0, length);
  input.remove_prefix(length);
  return token;
}

inline bool HasResponsePrefixToken(std::string_view response, std::string_view prefix) {
  return response.size() >= prefix.size() && response.substr(0, prefix.size()) == prefix &&
         (response.size() == prefix.size() || std::isspace(static_cast<unsigned char>(response[prefix.size()])) != 0);
}

/**
 * @brief Update per-connection DEBUG state only from the server's exact reply.
 *
 * DEBUG is connection state that a client repeats after a reconnect; it does
 * not change response framing.
 */
inline void UpdateDebugMode(std::string_view response, bool& debug_mode) {
  const std::string_view word = utils::ReplyWord(response);
  if (response.size() != utils::kOkPrefix.size() + word.size()) {
    return;
  }
  if (word == utils::kReplyDebugOn) {
    debug_mode = true;
  } else if (word == utils::kReplyDebugOff) {
    debug_mode = false;
  }
}

/**
 * @brief Whether a response line is an error reply.
 *
 * The server answers a failure with "ERROR <TOKEN> ...", and the Redis-style "-ERR ..."
 * and "(error) ..." spellings are accepted alongside it; clients also
 * synthesize "(error) ..." locally for transport failures they report through
 * the same channel. Response framing, error reporting and the DEBUG mode latch
 * all have to agree on what counts as an error, so they classify from this one
 * predicate rather than each spelling out the prefix list.
 */
inline bool IsErrorResponse(std::string_view response) {
  return response.rfind("ERROR", 0) == 0 || response.rfind("-ERR", 0) == 0 || response.rfind("(error)", 0) == 0;
}

/**
 * @brief The human-readable body of an error reply.
 *
 * Strips the "ERROR " prefix and keeps the class token in front of the text; a
 * reply without the prefix (a bare "ERROR", "-ERR ...") is returned whole.
 */
inline std::string_view ErrorBody(std::string_view response) {
  if (response.substr(0, kErrorPrefix.size()) == kErrorPrefix) {
    response.remove_prefix(kErrorPrefix.size());
  }
  return response;
}

/**
 * @brief Whether the server may take far longer than a query to answer @p command.
 *
 * DUMP SAVE, DUMP LOAD, DUMP VERIFY and every REPLICATION subcommand except STATUS qualify; the verb
 * tokens decide, case-insensitively and regardless of extra whitespace.
 */
inline bool IsLongRunningCommand(std::string_view command) {
  const std::string_view verb = NextToken(command);
  const std::string_view subcommand = NextToken(command);
  if (EqualsAsciiIgnoreCase(verb, "DUMP")) {
    return EqualsAsciiIgnoreCase(subcommand, "SAVE") || EqualsAsciiIgnoreCase(subcommand, "LOAD") ||
           EqualsAsciiIgnoreCase(subcommand, "VERIFY");
  }
  return EqualsAsciiIgnoreCase(verb, "REPLICATION") && !EqualsAsciiIgnoreCase(subcommand, "STATUS");
}

/// Parses the whole of @p text as a number; no sign prefix, whitespace or trailing bytes are accepted.
template <typename T>
std::optional<T> ParseNumber(std::string_view text) {
  T value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

/// Most result rows reserved up front from a count the peer announced.
constexpr size_t kMaxReservedRows = 256;

inline std::string_view LineText(const std::string& buffer, size_t start, size_t end) {
  size_t length = end - start - 1;
  if (length > 0 && buffer[start + length - 1] == '\r') {
    --length;
  }
  return std::string_view(buffer.data() + start, length);
}

inline bool ReadResponseLine(std::string_view response, size_t start, std::string_view& line, size_t& next) {
  if (start >= response.size()) {
    return false;
  }
  const size_t newline = response.find('\n', start);
  if (newline == std::string_view::npos) {
    line = response.substr(start);
    next = response.size();
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    return true;
  }
  size_t length = newline - start;
  if (length > 0 && response[start + length - 1] == '\r') {
    --length;
  }
  line = response.substr(start, length);
  next = newline + 1;
  return true;
}

/**
 * @brief Parse a complete search response, rejecting partial or malformed rows.
 */
inline std::optional<ParsedSearchResponse> ParseSearchResponse(std::string_view response) {
  std::string_view line;
  size_t cursor = 0;
  size_t next = 0;
  if (!ReadResponseLine(response, cursor, line, next)) {
    return std::nullopt;
  }

  std::string_view header = line;
  const std::string_view status = NextToken(header);
  const std::string_view results_token = NextToken(header);
  const std::string_view count_token = NextToken(header);
  if (status != "OK" || results_token != utils::kReplyResults || count_token.empty() || !NextToken(header).empty()) {
    return std::nullopt;
  }
  const auto parsed_count = ParseNumber<size_t>(count_token);
  if (!parsed_count) {
    return std::nullopt;
  }
  const size_t count = *parsed_count;

  // Reads @p row_count "<id> <score>" rows with a finite score into @p rows.
  const auto read_rows = [&response, &cursor, &line, &next](size_t row_count, std::vector<ParsedSearchResult>& rows) {
    rows.reserve(std::min<size_t>(row_count, kMaxReservedRows));
    for (size_t index = 0; index < row_count; ++index) {
      if (!ReadResponseLine(response, cursor, line, next)) {
        return false;
      }
      std::string_view row = line;
      const std::string_view id = NextToken(row);
      const std::string_view score_token = NextToken(row);
      if (id.empty() || score_token.empty() || !NextToken(row).empty()) {
        return false;
      }
      const auto score = ParseNumber<float>(score_token);
      if (!score || !std::isfinite(*score)) {
        return false;
      }
      rows.push_back({std::string(id), *score});
      cursor = next;
    }
    return true;
  };

  ParsedSearchResponse parsed;
  cursor = next;
  if (!read_rows(count, parsed.results)) {
    return std::nullopt;
  }

  const auto parse_block_count = [](std::string_view block_header, std::string_view block_name, size_t& field_count) {
    if (NextToken(block_header) != "#" || NextToken(block_header) != block_name) {
      return false;
    }
    const std::string_view field_count_token = NextToken(block_header);
    if (field_count_token.empty() || !NextToken(block_header).empty()) {
      return false;
    }
    const auto parsed_field_count = ParseNumber<size_t>(field_count_token);
    if (!parsed_field_count) {
      return false;
    }
    field_count = *parsed_field_count;
    return true;
  };
  // Advances past @p line_count lines, whatever they hold.
  const auto skip_lines = [&response, &cursor, &line, &next](size_t line_count, std::vector<std::string_view>* kept) {
    for (size_t index = 0; index < line_count; ++index) {
      if (!ReadResponseLine(response, cursor, line, next)) {
        return false;
      }
      if (kept != nullptr) {
        kept->push_back(line);
      }
      cursor = next;
    }
    return true;
  };

  size_t block_start = cursor;
  if (!ReadResponseLine(response, cursor, line, next)) {
    return std::nullopt;
  }
  size_t field_count = 0;
  if (line.rfind(kExplainPrefix, 0) == 0) {
    if (!parse_block_count(line, "EXPLAIN", field_count) || field_count != count) {
      return std::nullopt;
    }
    cursor = next;
    parsed.explain.reserve(field_count);
    if (!skip_lines(field_count, &parsed.explain)) {
      return std::nullopt;
    }
    parsed.explain_block = response.substr(block_start, cursor - block_start);
    block_start = cursor;
    if (!ReadResponseLine(response, cursor, line, next)) {
      return std::nullopt;
    }
  }

  if (line.rfind(kExplorePrefix, 0) == 0) {
    if (!parse_block_count(line, "EXPLORE", field_count)) {
      return std::nullopt;
    }
    cursor = next;
    if (!read_rows(field_count, parsed.explored)) {
      return std::nullopt;
    }
    parsed.explore_block = true;
    block_start = cursor;
    if (!ReadResponseLine(response, cursor, line, next)) {
      return std::nullopt;
    }
  }

  if (line.rfind(kDebugPrefix, 0) == 0) {
    if (!parse_block_count(line, "DEBUG", field_count)) {
      return std::nullopt;
    }
    cursor = next;
    if (!skip_lines(field_count, nullptr)) {
      return std::nullopt;
    }
    parsed.debug_block = response.substr(block_start, cursor - block_start);
    if (!ReadResponseLine(response, cursor, line, next)) {
      return std::nullopt;
    }
  }

  if (line != utils::kEndLine || next != response.size()) {
    return std::nullopt;
  }
  return parsed;
}

/// Field that opens the seed list at the end of an EXPLAIN row.
constexpr std::string_view kSeedsField = " seeds=";

/**
 * @brief Seed IDs of one EXPLAIN row (an entry of ParsedSearchResponse::explain)
 *
 * The seeds field is the row's last; an ID the server had to quote is
 * unquoted with the routine the server's parsers use.
 *
 * @return The IDs in order, empty when the row has no seeds field, or the quoting error
 */
inline utils::Expected<std::vector<std::string>, utils::Error> ExplainRowSeeds(std::string_view row) {
  const size_t id_end = row.find(' ');
  const size_t field = id_end == std::string_view::npos ? id_end : row.find(kSeedsField, id_end);
  if (field == std::string_view::npos) {
    return std::vector<std::string>();
  }
  return utils::DecodeSeedList(row.substr(field + kSeedsField.size()));
}

/**
 * @brief Length of the first complete response in @p buffer, or nullopt while it is incomplete.
 *
 * A first line that utils::IsMultiLineReplyHeader accepts opens a reply that
 * ends at the first line that is exactly utils::kEndLine, so a result row
 * "END <score>" does not end it. Any other first line is the whole reply.
 */
inline std::optional<size_t> ScanResponseLength(const std::string& buffer, ResponseScanner& scanner) {
  if (scanner.mode == ResponseScanner::Mode::kDone) {
    return scanner.completed_length;
  }
  while (true) {
    const size_t newline = buffer.find('\n', scanner.scan_offset);
    if (newline == std::string::npos) {
      scanner.scan_offset = buffer.size();
      return std::nullopt;
    }
    const size_t line_end = newline + 1;
    const std::string_view line = LineText(buffer, scanner.line_start, line_end);
    scanner.scan_offset = line_end;
    scanner.line_start = line_end;
    const bool opens_block = scanner.mode == ResponseScanner::Mode::kHeader && utils::IsMultiLineReplyHeader(line);
    if (opens_block) {
      scanner.mode = ResponseScanner::Mode::kEndLines;
      continue;
    }
    if (scanner.mode == ResponseScanner::Mode::kHeader || line == utils::kEndLine) {
      scanner.mode = ResponseScanner::Mode::kDone;
      scanner.completed_length = line_end;
      return line_end;
    }
  }
}

inline std::optional<size_t> CompleteResponseLength(const std::string& buffer) {
  ResponseScanner scanner;
  return ScanResponseLength(buffer, scanner);
}

/**
 * @brief Resolve a host given as either a hostname or a numeric IPv4 address.
 *
 * The host a caller supplies is documented as a hostname or a numeric address,
 * so resolution goes through getaddrinfo rather than a numeric-only parse:
 * "localhost" has to reach the server exactly as "127.0.0.1" does. The port
 * travels as a service string with AI_NUMERICSERV so no name lookup is
 * attempted for it.
 *
 * @param host Hostname or numeric IPv4 address.
 * @param port TCP port.
 * @param candidates Receives the resolved address list, which the caller frees
 *        with freeaddrinfo(). Only written when this function succeeds.
 * @return std::nullopt on success, otherwise the resolution failure message.
 */
inline std::optional<std::string> ResolveHostV4(const std::string& host, uint16_t port, struct addrinfo** candidates) {
  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_NUMERICSERV;

  const std::string service = std::to_string(port);
  const int status = ::getaddrinfo(host.c_str(), service.c_str(), &hints, candidates);
  if (status != 0) {
    return "Failed to resolve host " + host + ": " + gai_strerror(status);
  }
  if (*candidates == nullptr) {
    return "Failed to resolve host " + host + ": no address returned";
  }
  return std::nullopt;
}

/**
 * @brief Whether a receive error means the deadline expired rather than the
 *        connection failing.
 *
 * SO_RCVTIMEO expiry surfaces as EAGAIN/EWOULDBLOCK on some platforms and as
 * ETIMEDOUT on others. All of them leave the connection intact, which is what
 * separates a retryable timeout from a genuine receive failure. Every client
 * surface classifies from this one predicate: recognising a different set in
 * one of them makes them disagree about what happened on the same socket.
 */
inline bool IsReceiveTimeout(int error_code) {
  return error_code == EAGAIN || error_code == EWOULDBLOCK || error_code == ETIMEDOUT;
}

inline struct timeval MakeSocketTimeout(uint32_t timeout_ms) {
  struct timeval value = {};
  value.tv_sec = static_cast<decltype(value.tv_sec)>(timeout_ms / 1000U);
  value.tv_usec = static_cast<decltype(value.tv_usec)>((timeout_ms % 1000U) * 1000U);
  return value;
}

/// Set the receive deadline. Failure is non-critical: the socket just keeps its previous deadline.
inline void SetReceiveTimeout(int socket_fd, uint32_t timeout_ms) {
  const struct timeval value = MakeSocketTimeout(timeout_ms);
  (void)::setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));
}

/// Set the receive and send deadlines to the same value.
inline void ApplySocketTimeouts(int socket_fd, uint32_t timeout_ms) {
  SetReceiveTimeout(socket_fd, timeout_ms);
  const struct timeval value = MakeSocketTimeout(timeout_ms);
  (void)::setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &value, sizeof(value));
}

inline bool ConfigureNoSigpipe(int socket_fd) {
#ifdef SO_NOSIGPIPE
  const int enabled = 1;
  return ::setsockopt(socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == 0;
#else
  (void)socket_fd;
  return true;
#endif
}

/// Connects a stream socket to a Unix domain path. Returns the descriptor, or -1 with errno set
/// (ENAMETOOLONG when the path does not fit sockaddr_un).
inline int ConnectUnixSocket(const std::string& path, uint32_t timeout_ms) {
  struct sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  const int socket_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return -1;
  }
  (void)ConfigureNoSigpipe(socket_fd);
  ApplySocketTimeouts(socket_fd, timeout_ms);
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - Required for socket API
  if (::connect(socket_fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) < 0) {
    const int saved_errno = errno;
    ::close(socket_fd);
    errno = saved_errno;
    return -1;
  }
  return socket_fd;
}

inline bool SendAll(int socket_fd, std::string_view bytes, int* error_out = nullptr) {
  size_t offset = 0;
  while (offset < bytes.size()) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    const ssize_t sent = ::send(socket_fd, bytes.data() + offset, bytes.size() - offset, flags);
    if (sent > 0) {
      offset += static_cast<size_t>(sent);
      continue;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    const int saved_error = sent == 0 ? EPIPE : errno;
    if (error_out != nullptr) {
      *error_out = saved_error;
    }
    return false;
  }
  return true;
}

inline ssize_t ReceiveRetryingEintr(int socket_fd, void* buffer, size_t length, int* error_out = nullptr) {
  while (true) {
    // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection) round_trip_mutex_ serialises one exchange per socket
    const ssize_t received = ::recv(socket_fd, buffer, length, 0);
    if (received < 0 && errno == EINTR) {
      continue;
    }
    if (received < 0 && error_out != nullptr) {
      *error_out = errno;
    }
    return received;
  }
}

/// Outcome of ReceiveResponseFrame.
enum class ReceiveStatus {
  kFrame,             ///< One complete frame sits at the front of the pending buffer
  kClosed,            ///< The peer closed the connection with nothing pending
  kClosedIncomplete,  ///< The peer closed the connection inside a frame
  kOverflow,          ///< The pending buffer passed kMaxBufferedResponseBytes
  kError,             ///< recv() failed; ReceiveResult::error holds errno
};

struct ReceiveResult {
  ReceiveStatus status = ReceiveStatus::kError;
  size_t frame_length = 0;  ///< Bytes of the frame at the front of the pending buffer (kFrame only)
  int error = 0;            ///< errno of the failed recv() (kError only)
};

/**
 * @brief Receive until @p pending starts with one complete response frame.
 *
 * A long-running command gets the extended receive deadline for the duration of the call, and the
 * socket is back at @p configured_timeout_ms before this returns, on every status. The caller
 * copies the frame out of @p pending and erases it, and disconnects on any status but kFrame.
 *
 * @param scratch Receive buffer, @p scratch_size bytes
 */
inline ReceiveResult ReceiveResponseFrame(int socket_fd, std::string& pending, char* scratch, size_t scratch_size,
                                          bool long_running, uint32_t configured_timeout_ms) {
  if (long_running) {
    SetReceiveTimeout(socket_fd, AdminReceiveTimeoutMs(configured_timeout_ms));
  }
  ReceiveResult result;
  ResponseScanner scanner;
  while (true) {
    if (const auto response_length = ScanResponseLength(pending, scanner)) {
      result.status = ReceiveStatus::kFrame;
      result.frame_length = *response_length;
      break;
    }
    const bool has_incomplete_response = !pending.empty();
    int io_error = 0;
    const ssize_t received = ReceiveRetryingEintr(socket_fd, scratch, scratch_size, &io_error);
    if (received < 0) {
      result.status = ReceiveStatus::kError;
      result.error = io_error;
      break;
    }
    if (received == 0) {
      result.status = has_incomplete_response ? ReceiveStatus::kClosedIncomplete : ReceiveStatus::kClosed;
      break;
    }
    pending.append(scratch, static_cast<size_t>(received));
    if (pending.size() > kMaxBufferedResponseBytes) {
      result.status = ReceiveStatus::kOverflow;
      break;
    }
  }
  if (long_running) {
    SetReceiveTimeout(socket_fd, configured_timeout_ms);
  }
  return result;
}

}  // namespace nvecd::client::transport
