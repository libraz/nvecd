/**
 * @file error.h
 * @brief Error type returned by the nvecd client library
 *
 * Codes 7000-7099 are raised by the client itself (transport, local argument
 * checks); codes 7100-7118 are the server's error classes, one per wire token;
 * 7199 is a token this client version does not know. The C API exposes the
 * same numbers as NVECDCLIENT_ERR_* constants.
 */

#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "../utils/expected.h"

namespace nvecd::client {

/// Client error code; the 71xx values follow the server's error classes in table order.
enum class ErrorCode : std::uint16_t {
  kNotConnected = 7000,           ///< No connection is open
  kConnectionFailed = 7001,       ///< The connection could not be established
  kSendFailed = 7002,             ///< Sending the command failed
  kReceiveFailed = 7003,          ///< Receiving the reply failed
  kTimeout = 7005,                ///< No reply within timeout_ms
  kAlreadyConnected = 7006,       ///< Connect() on an open connection
  kConnectionClosed = 7008,       ///< The server closed the connection
  kInvalidClientArgument = 7009,  ///< Refused locally before anything was sent
  kProtocolError = 7011,          ///< The reply did not have the expected shape

  kArg = 7100,           ///< ARG: a value is invalid
  kSyntax = 7101,        ///< SYNTAX: the command is malformed
  kNotFound = 7102,      ///< NOTFOUND: the named thing does not exist
  kGone = 7103,          ///< GONE: write to a deleted item
  kNoAuth = 7104,        ///< NOAUTH: authentication required
  kWrongPass = 7105,     ///< WRONGPASS: wrong password
  kNoPerm = 7106,        ///< NOPERM: not permitted
  kConflict = 7107,      ///< CONFLICT: conflicts with the node's current role
  kSnapshotBusy = 7108,  ///< SNAPSHOT_BUSY: another snapshot is in progress
  kCorrupt = 7109,       ///< CORRUPT: the named file is unusable
  kTooLarge = 7110,      ///< TOOLARGE: request over a limit
  kRateLimit = 7111,     ///< RATELIMIT: rate limited
  kLoading = 7112,       ///< LOADING: snapshot load in progress
  kReadOnly = 7113,      ///< READONLY: writes temporarily refused
  kPersistence = 7114,   ///< PERSISTENCE: writes refused until restart
  kNoMemory = 7115,      ///< NOMEMORY: memory limit reached
  kServerBusy = 7116,    ///< SERVER_BUSY: connection or worker limit
  kShutdown = 7117,      ///< SHUTDOWN: server is shutting down
  kInternal = 7118,      ///< INTERNAL: any other server failure

  kUnknownServerError = 7199,  ///< A server error token this client does not know; the token is in context()
};

/**
 * @brief A failed client call
 *
 * message() is the human-readable text. For a server refusal it is the text
 * after the error token; for kUnknownServerError it keeps the token as its
 * first word, and context() holds the token alone.
 */
class Error {
 public:
  Error(ErrorCode code, std::string message, std::string context = {})
      : code_(code), message_(std::move(message)), context_(std::move(context)) {}

  [[nodiscard]] ErrorCode code() const { return code_; }
  [[nodiscard]] const std::string& message() const { return message_; }
  [[nodiscard]] const std::string& context() const { return context_; }

 private:
  // Expected<void> holds an unused Error on success; nothing else may build one without a code.
  template <typename T, typename E>
  friend class nvecd::utils::Expected;
  Error() : code_(ErrorCode::kInternal) {}

  ErrorCode code_;
  std::string message_;
  std::string context_;
};

/// Result of a client call: a value, or an Error.
template <typename T>
using Expected = nvecd::utils::Expected<T, Error>;

}  // namespace nvecd::client
