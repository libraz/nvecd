/**
 * @file error.h
 * @brief Common error types and error codes for nvecd
 *
 *
 * This file defines a unified error handling system using error codes and
 * structured error types. All modules should use these error types with
 * Expected<T, E> for consistent error handling.
 */

#pragma once

#include <array>
#include <cstdint>
#include <sstream>
#include <string>
#include <utility>

namespace nvecd::utils {

/**
 * @brief Error codes for all nvecd modules
 *
 * Error codes are organized by module using ranges:
 * - 0-999: General errors
 * - 1000-1999: Configuration errors
 * - 2000-2999: Event processing errors
 * - 3000-3999: Command parsing errors
 * - 4000-4999: Vector/Similarity errors
 * - 5000-5999: Storage/Snapshot errors
 * - 6000-6999: Network/Server errors
 * - 7000-7999: Client errors
 * - 8000-8999: Cache errors
 */
enum class ErrorCode : std::uint16_t {
  // ===== General Errors (0-999) =====
  kSuccess = 0,           ///< Operation succeeded (not an error)
  kInvalidArgument = 2,   ///< Invalid argument provided
  kNotImplemented = 4,    ///< Feature not implemented
  kInternalError = 5,     ///< Internal error
  kIOError = 6,           ///< I/O error (file read/write)
  kPermissionDenied = 7,  ///< Permission denied
  kNotFound = 8,          ///< Resource not found
  kAlreadyExists = 9,     ///< Resource already exists
  kCancelled = 11,        ///< Operation cancelled

  // ===== Configuration Errors (1000-1999) =====
  kConfigFileNotFound = 1000,     ///< Configuration file not found
  kConfigParseError = 1001,       ///< Failed to parse configuration file
  kConfigValidationError = 1002,  ///< Configuration validation failed
  kConfigInvalidValue = 1004,     ///< Invalid configuration value
  kConfigYamlError = 1006,        ///< YAML parsing error

  // ===== Event Processing Errors (2000-2999) =====
  kEventStoreError = 2000,         ///< General event store error
  kEventInvalidScore = 2002,       ///< Invalid score value
  kEventDecayFailed = 2004,        ///< Event decay operation failed
  kEventCoOccurrenceError = 2005,  ///< Co-occurrence index error
  kEventItemDeleted = 2006,        ///< Item id was permanently deleted

  // ===== Command Parsing Errors (3000-3999) =====
  kCommandSyntaxError = 3000,      ///< Command syntax error
  kCommandInvalidArgument = 3004,  ///< Invalid argument value
  kCommandTooLong = 3005,          ///< Command exceeds maximum length
  kCommandUnknown = 3006,          ///< Unknown command
  kCommandInvalidTopK = 3007,      ///< Invalid top_k value
  kCommandInvalidVector = 3009,    ///< Invalid vector format
  kCommandParseError = 3010,       ///< General command parsing error

  // ===== Vector/Similarity Errors (4000-4999) =====
  kVectorDimensionMismatch = 4000,  ///< Vector dimension mismatch
  kVectorNotFound = 4001,           ///< Vector not found
  kVectorInvalidDimension = 4002,   ///< Invalid vector dimension

  // ===== Storage/Snapshot Errors (5000-5999) =====
  kStorageFileNotFound = 5000,        ///< Snapshot file not found
  kStorageReadError = 5001,           ///< Failed to read from storage
  kStorageWriteError = 5002,          ///< Failed to write to storage
  kStorageCorrupted = 5003,           ///< Storage data corrupted
  kStorageCRCMismatch = 5004,         ///< CRC checksum mismatch
  kStorageVersionMismatch = 5005,     ///< Storage format version mismatch
  kStorageInvalidFormat = 5008,       ///< Invalid storage format
  kStorageDumpReadError = 5011,       ///< Failed to read from dump file
  kStorageDumpWriteError = 5012,      ///< Failed to write to dump file
  kSnapshotSaveFailed = 5013,         ///< Failed to save snapshot
  kSnapshotLoadFailed = 5014,         ///< Failed to load snapshot
  kSnapshotVerifyFailed = 5015,       ///< Snapshot verification failed
  kSnapshotInfoFailed = 5016,         ///< Failed to read snapshot info
  kSnapshotForkFailed = 5020,         ///< fork() system call failed
  kSnapshotAlreadyInProgress = 5021,  ///< Background snapshot already running
  kSnapshotChildFailed = 5022,        ///< Fork child process exited with error
  kWalWriteError = 5030,              ///< WAL write failed
  kWalReadError = 5031,               ///< WAL read failed
  kWalCRCMismatch = 5032,             ///< WAL record CRC mismatch
  kWalCorrupted = 5033,               ///< WAL file corrupted
  kWalRotationFailed = 5034,          ///< WAL file rotation failed
  kWalTruncateFailed = 5036,          ///< WAL truncate failed
  kWalNotOpen = 5037,                 ///< WAL not open
  kWalSequenceGap = 5038,             ///< WAL sequence does not continue the log
  kReplicationStateCorrupt = 5039,    ///< Replication state file unreadable or of an unknown version

  // ===== Network/Server Errors (6000-6999) =====
  kNetworkBindFailed = 6000,             ///< Failed to bind to port
  kNetworkListenFailed = 6001,           ///< Failed to listen on socket
  kNetworkIPNotAllowed = 6009,           ///< IP address not in allowed CIDRs
  kNetworkAlreadyRunning = 6011,         ///< Server already running
  kNetworkSocketCreationFailed = 6012,   ///< Failed to create socket
  kNetworkInvalidBindAddress = 6013,     ///< Invalid bind address
  kNetworkUnixSocketPathTooLong = 6014,  ///< Unix socket path exceeds system limit
  kNetworkUnixSocketStale = 6015,        ///< Another server is listening on the unix socket
  kNetworkRateLimited = 6016,            ///< Request rate limited
  kNetworkAddressInUse = 6017,           ///< Another process is already bound to this address
  kReplicationLinkLost = 6019,           ///< Replication connection failed, timed out or closed
  kReplicationProtocolError = 6020,      ///< Malformed replication frame
  kReplicationRoleConflict = 6021,       ///< Operation conflicts with the node's replication role
  kAuthRequired = 6022,                  ///< Request needs authentication first
  kAuthWrongPassword = 6023,             ///< Authentication password is wrong
  kServerLoading = 6024,                 ///< Server is loading a snapshot
  kWriteRefusedReadOnly = 6025,          ///< Writes are refused for now (replica, role change, lock-mode snapshot)
  kPersistenceFailed = 6026,             ///< Writes are refused until restart after a persistence failure
  kMemoryLimitReached = 6027,            ///< Memory limit reached
  kServerBusy = 6028,                    ///< Connection limit reached
  kServerShuttingDown = 6029,            ///< Server is shutting down

  // ===== Client Errors (7000-7999) =====
  kClientNotConnected = 7000,      ///< Client not connected
  kClientConnectionFailed = 7001,  ///< Failed to connect to server
  kClientSendFailed = 7002,        ///< Failed to send request
  kClientReceiveFailed = 7003,     ///< Failed to receive response
  kClientTimeout = 7005,           ///< Client operation timed out
  kClientAlreadyConnected = 7006,  ///< Already connected
  kClientConnectionClosed = 7008,  ///< Connection closed by server
  kClientInvalidArgument = 7009,   ///< Invalid argument provided
  kClientServerError = 7010,       ///< Server returned an error
  kClientProtocolError = 7011,     ///< Protocol error or unexpected response format
  kClientReadOnly = 7012,          ///< Writes stayed refused as read-only until the retry deadline

  // ===== Cache Errors (8000-8999) =====
  kCacheCompressionFailed = 8002,    ///< Cache compression failed
  kCacheDecompressionFailed = 8003,  ///< Cache decompression failed
};

/// Every ErrorCode enumerator, in declaration order.
inline constexpr std::array<ErrorCode, 88> kAllErrorCodes = {
    ErrorCode::kSuccess,
    ErrorCode::kInvalidArgument,
    ErrorCode::kNotImplemented,
    ErrorCode::kInternalError,
    ErrorCode::kIOError,
    ErrorCode::kPermissionDenied,
    ErrorCode::kNotFound,
    ErrorCode::kAlreadyExists,
    ErrorCode::kCancelled,
    ErrorCode::kConfigFileNotFound,
    ErrorCode::kConfigParseError,
    ErrorCode::kConfigValidationError,
    ErrorCode::kConfigInvalidValue,
    ErrorCode::kConfigYamlError,
    ErrorCode::kEventStoreError,
    ErrorCode::kEventInvalidScore,
    ErrorCode::kEventDecayFailed,
    ErrorCode::kEventCoOccurrenceError,
    ErrorCode::kEventItemDeleted,
    ErrorCode::kCommandSyntaxError,
    ErrorCode::kCommandInvalidArgument,
    ErrorCode::kCommandTooLong,
    ErrorCode::kCommandUnknown,
    ErrorCode::kCommandInvalidTopK,
    ErrorCode::kCommandInvalidVector,
    ErrorCode::kCommandParseError,
    ErrorCode::kVectorDimensionMismatch,
    ErrorCode::kVectorNotFound,
    ErrorCode::kVectorInvalidDimension,
    ErrorCode::kStorageFileNotFound,
    ErrorCode::kStorageReadError,
    ErrorCode::kStorageWriteError,
    ErrorCode::kStorageCorrupted,
    ErrorCode::kStorageCRCMismatch,
    ErrorCode::kStorageVersionMismatch,
    ErrorCode::kStorageInvalidFormat,
    ErrorCode::kStorageDumpReadError,
    ErrorCode::kStorageDumpWriteError,
    ErrorCode::kSnapshotSaveFailed,
    ErrorCode::kSnapshotLoadFailed,
    ErrorCode::kSnapshotVerifyFailed,
    ErrorCode::kSnapshotInfoFailed,
    ErrorCode::kSnapshotForkFailed,
    ErrorCode::kSnapshotAlreadyInProgress,
    ErrorCode::kSnapshotChildFailed,
    ErrorCode::kWalWriteError,
    ErrorCode::kWalReadError,
    ErrorCode::kWalCRCMismatch,
    ErrorCode::kWalCorrupted,
    ErrorCode::kWalRotationFailed,
    ErrorCode::kWalTruncateFailed,
    ErrorCode::kWalNotOpen,
    ErrorCode::kWalSequenceGap,
    ErrorCode::kReplicationStateCorrupt,
    ErrorCode::kNetworkBindFailed,
    ErrorCode::kNetworkListenFailed,
    ErrorCode::kNetworkIPNotAllowed,
    ErrorCode::kNetworkAlreadyRunning,
    ErrorCode::kNetworkSocketCreationFailed,
    ErrorCode::kNetworkInvalidBindAddress,
    ErrorCode::kNetworkUnixSocketPathTooLong,
    ErrorCode::kNetworkUnixSocketStale,
    ErrorCode::kNetworkRateLimited,
    ErrorCode::kNetworkAddressInUse,
    ErrorCode::kReplicationLinkLost,
    ErrorCode::kReplicationProtocolError,
    ErrorCode::kReplicationRoleConflict,
    ErrorCode::kAuthRequired,
    ErrorCode::kAuthWrongPassword,
    ErrorCode::kServerLoading,
    ErrorCode::kWriteRefusedReadOnly,
    ErrorCode::kPersistenceFailed,
    ErrorCode::kMemoryLimitReached,
    ErrorCode::kServerBusy,
    ErrorCode::kServerShuttingDown,
    ErrorCode::kClientNotConnected,
    ErrorCode::kClientConnectionFailed,
    ErrorCode::kClientSendFailed,
    ErrorCode::kClientReceiveFailed,
    ErrorCode::kClientTimeout,
    ErrorCode::kClientAlreadyConnected,
    ErrorCode::kClientConnectionClosed,
    ErrorCode::kClientInvalidArgument,
    ErrorCode::kClientServerError,
    ErrorCode::kClientProtocolError,
    ErrorCode::kClientReadOnly,
    ErrorCode::kCacheCompressionFailed,
    ErrorCode::kCacheDecompressionFailed,
};

/**
 * @brief Convert error code to string representation
 */
inline const char* ErrorCodeToString(ErrorCode code) {
  switch (code) {
    // General
    case ErrorCode::kSuccess:
      return "Success";
    case ErrorCode::kInvalidArgument:
      return "Invalid argument";
    case ErrorCode::kNotImplemented:
      return "Not implemented";
    case ErrorCode::kInternalError:
      return "Internal error";
    case ErrorCode::kIOError:
      return "I/O error";
    case ErrorCode::kPermissionDenied:
      return "Permission denied";
    case ErrorCode::kNotFound:
      return "Not found";
    case ErrorCode::kAlreadyExists:
      return "Already exists";
    case ErrorCode::kCancelled:
      return "Cancelled";

    // Configuration
    case ErrorCode::kConfigFileNotFound:
      return "Configuration file not found";
    case ErrorCode::kConfigParseError:
      return "Configuration parse error";
    case ErrorCode::kConfigValidationError:
      return "Configuration validation error";
    case ErrorCode::kConfigInvalidValue:
      return "Invalid configuration value";
    case ErrorCode::kConfigYamlError:
      return "YAML parsing error";

    // Event Processing
    case ErrorCode::kEventStoreError:
      return "Event store error";
    case ErrorCode::kEventInvalidScore:
      return "Invalid score value";
    case ErrorCode::kEventDecayFailed:
      return "Event decay failed";
    case ErrorCode::kEventCoOccurrenceError:
      return "Co-occurrence error";
    case ErrorCode::kEventItemDeleted:
      return "Item is deleted";

    // Command Parsing
    case ErrorCode::kCommandSyntaxError:
      return "Command syntax error";
    case ErrorCode::kCommandInvalidArgument:
      return "Invalid argument";
    case ErrorCode::kCommandTooLong:
      return "Command too long";
    case ErrorCode::kCommandUnknown:
      return "Unknown command";
    case ErrorCode::kCommandInvalidTopK:
      return "Invalid top_k";
    case ErrorCode::kCommandInvalidVector:
      return "Invalid vector";
    case ErrorCode::kCommandParseError:
      return "Command parse error";

    // Vector/Similarity
    case ErrorCode::kVectorDimensionMismatch:
      return "Vector dimension mismatch";
    case ErrorCode::kVectorNotFound:
      return "Vector not found";
    case ErrorCode::kVectorInvalidDimension:
      return "Invalid vector dimension";

    // Storage
    case ErrorCode::kStorageFileNotFound:
      return "Storage file not found";
    case ErrorCode::kStorageReadError:
      return "Storage read error";
    case ErrorCode::kStorageWriteError:
      return "Storage write error";
    case ErrorCode::kStorageCorrupted:
      return "Storage corrupted";
    case ErrorCode::kStorageCRCMismatch:
      return "CRC mismatch";
    case ErrorCode::kStorageVersionMismatch:
      return "Version mismatch";
    case ErrorCode::kStorageInvalidFormat:
      return "Invalid format";
    case ErrorCode::kStorageDumpReadError:
      return "Dump read error";
    case ErrorCode::kStorageDumpWriteError:
      return "Dump write error";
    case ErrorCode::kSnapshotSaveFailed:
      return "Snapshot save failed";
    case ErrorCode::kSnapshotLoadFailed:
      return "Snapshot load failed";
    case ErrorCode::kSnapshotVerifyFailed:
      return "Snapshot verify failed";
    case ErrorCode::kSnapshotInfoFailed:
      return "Snapshot info failed";
    case ErrorCode::kSnapshotForkFailed:
      return "Snapshot fork failed";
    case ErrorCode::kSnapshotAlreadyInProgress:
      return "Another snapshot is already in progress";
    case ErrorCode::kSnapshotChildFailed:
      return "Snapshot child process failed";
    case ErrorCode::kWalWriteError:
      return "WAL write error";
    case ErrorCode::kWalReadError:
      return "WAL read error";
    case ErrorCode::kWalCRCMismatch:
      return "WAL CRC mismatch";
    case ErrorCode::kWalCorrupted:
      return "WAL corrupted";
    case ErrorCode::kWalRotationFailed:
      return "WAL rotation failed";
    case ErrorCode::kWalTruncateFailed:
      return "WAL truncate failed";
    case ErrorCode::kWalNotOpen:
      return "WAL not open";
    case ErrorCode::kWalSequenceGap:
      return "WAL sequence gap";
    case ErrorCode::kReplicationStateCorrupt:
      return "Replication state corrupt";

    // Network
    case ErrorCode::kNetworkBindFailed:
      return "Bind failed";
    case ErrorCode::kNetworkListenFailed:
      return "Listen failed";
    case ErrorCode::kNetworkIPNotAllowed:
      return "IP not allowed";
    case ErrorCode::kNetworkAlreadyRunning:
      return "Server already running";
    case ErrorCode::kNetworkSocketCreationFailed:
      return "Socket creation failed";
    case ErrorCode::kNetworkInvalidBindAddress:
      return "Invalid bind address";
    case ErrorCode::kNetworkUnixSocketPathTooLong:
      return "Unix socket path too long";
    case ErrorCode::kNetworkUnixSocketStale:
      return "Unix socket already in use by another server";
    case ErrorCode::kNetworkRateLimited:
      return "Rate limited";
    case ErrorCode::kNetworkAddressInUse:
      return "Address already in use by another server";
    case ErrorCode::kReplicationLinkLost:
      return "Replication link lost";
    case ErrorCode::kReplicationProtocolError:
      return "Replication protocol error";
    case ErrorCode::kReplicationRoleConflict:
      return "Replication role conflict";
    case ErrorCode::kAuthRequired:
      return "Authentication required";
    case ErrorCode::kAuthWrongPassword:
      return "Wrong password";
    case ErrorCode::kServerLoading:
      return "Server loading";
    case ErrorCode::kWriteRefusedReadOnly:
      return "Writes refused (read-only)";
    case ErrorCode::kPersistenceFailed:
      return "Persistence failed";
    case ErrorCode::kMemoryLimitReached:
      return "Memory limit reached";
    case ErrorCode::kServerBusy:
      return "Server busy";
    case ErrorCode::kServerShuttingDown:
      return "Server shutting down";

    // Client
    case ErrorCode::kClientNotConnected:
      return "Not connected";
    case ErrorCode::kClientConnectionFailed:
      return "Connection failed";
    case ErrorCode::kClientSendFailed:
      return "Send failed";
    case ErrorCode::kClientReceiveFailed:
      return "Receive failed";
    case ErrorCode::kClientTimeout:
      return "Timeout";
    case ErrorCode::kClientAlreadyConnected:
      return "Already connected";
    case ErrorCode::kClientConnectionClosed:
      return "Connection closed";
    case ErrorCode::kClientInvalidArgument:
      return "Invalid argument";
    case ErrorCode::kClientServerError:
      return "Server error";
    case ErrorCode::kClientProtocolError:
      return "Protocol error";
    case ErrorCode::kClientReadOnly:
      return "Read-only";

    // Cache
    case ErrorCode::kCacheCompressionFailed:
      return "Cache compression failed";
    case ErrorCode::kCacheDecompressionFailed:
      return "Cache decompression failed";

    default:
      return "Unknown error code";
  }
}

/**
 * @brief Base error class for all nvecd errors
 *
 * This class provides a structured error with error code, message, and optional context.
 * It can be used with Expected<T, Error> for type-safe error handling.
 */
class Error {
 public:
  /**
   * @brief Default constructor (success/no error)
   */
  Error() : code_(ErrorCode::kSuccess) {}

  /**
   * @brief Construct with error code only
   */
  explicit Error(ErrorCode code) : code_(code), message_(ErrorCodeToString(code)) {}

  /**
   * @brief Construct with error code and custom message
   */
  Error(ErrorCode code, std::string message) : code_(code), message_(std::move(message)) {}

  /**
   * @brief Construct with error code, message, and context
   */
  Error(ErrorCode code, std::string message, std::string context)
      : code_(code), message_(std::move(message)), context_(std::move(context)) {}

  /**
   * @brief Get the error code
   */
  [[nodiscard]] ErrorCode code() const { return code_; }

  /**
   * @brief Get the error message
   */
  [[nodiscard]] const std::string& message() const { return message_; }

  /**
   * @brief Get the error context (optional additional information)
   */
  [[nodiscard]] const std::string& context() const { return context_; }

  /**
   * @brief Check if this represents an error (not success)
   */
  [[nodiscard]] bool is_error() const { return code_ != ErrorCode::kSuccess; }

  /**
   * @brief Get formatted error string including code, message, and context
   */
  [[nodiscard]] std::string to_string() const {
    std::ostringstream oss;
    oss << "[" << ErrorCodeToString(code_) << " (" << static_cast<int>(code_) << ")]";
    if (!message_.empty()) {
      oss << " " << message_;
    }
    if (!context_.empty()) {
      oss << " (context: " << context_ << ")";
    }
    return oss.str();
  }

  /**
   * @brief Implicit conversion to string (for compatibility)
   */
  operator std::string() const { return to_string(); }

  /**
   * @brief Get message as C string (for compatibility with legacy code)
   */
  [[nodiscard]] const char* what() const noexcept { return message_.c_str(); }

 private:
  ErrorCode code_;
  std::string message_;
  std::string context_;
};

/**
 * @brief Helper function to create an Error from ErrorCode
 */
inline Error MakeError(ErrorCode code) {
  return Error(code);
}

/**
 * @brief Helper function to create an Error with custom message
 */
inline Error MakeError(ErrorCode code, const std::string& message) {
  return {code, message};
}

/**
 * @brief Helper function to create an Error with message and context
 */
inline Error MakeError(ErrorCode code, const std::string& message, const std::string& context) {
  return {code, message, context};
}

/**
 * @brief Create an error with file and line information
 *
 * This is implemented as a constexpr template function for better type safety
 * and debuggability compared to a macro.
 *
 * @param code Error code
 * @param message Error message
 * @param file Source file (automatically filled by compiler)
 * @param line Line number (automatically filled by compiler)
 * @return Error object with context information
 */
template <typename... Args>
inline Error MakeErrorWithLocation(ErrorCode code, const std::string& message, const char* file = __builtin_FILE(),
                                   int line = __builtin_LINE()) {
  return {code, message, std::string(file) + ":" + std::to_string(line)};
}

// Keep macro for backward compatibility, but prefer MakeErrorWithLocation()
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define NVECD_ERROR(code, message) \
  nvecd::utils::MakeError(code, message, std::string(__FILE__) + ":" + std::to_string(__LINE__))

}  // namespace nvecd::utils
