/**
 * @file error_class.h
 * @brief Client-facing error classes and the ErrorCode each one covers
 *
 * A class is what a client branches on; the ErrorCode stays the finer
 * internal distinction. Every code maps to exactly one class.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

#include "utils/error.h"

namespace nvecd::utils {

/// Client-facing error class; the token is the wire spelling.
enum class ErrorClass : std::uint8_t {
  kArg,
  kSyntax,
  kNotFound,
  kGone,
  kNoAuth,
  kWrongPass,
  kNoPerm,
  kConflict,
  kSnapshotBusy,
  kCorrupt,
  kTooLarge,
  kRateLimit,
  kLoading,
  kReadOnly,
  kPersistence,
  kNoMemory,
  kServerBusy,
  kShutdown,
  kInternal,
};

/// Every error class, in declaration order.
inline constexpr std::array<ErrorClass, 19> kAllErrorClasses = {
    ErrorClass::kArg,          ErrorClass::kSyntax,    ErrorClass::kNotFound,    ErrorClass::kGone,
    ErrorClass::kNoAuth,       ErrorClass::kWrongPass, ErrorClass::kNoPerm,      ErrorClass::kConflict,
    ErrorClass::kSnapshotBusy, ErrorClass::kCorrupt,   ErrorClass::kTooLarge,    ErrorClass::kRateLimit,
    ErrorClass::kLoading,      ErrorClass::kReadOnly,  ErrorClass::kPersistence, ErrorClass::kNoMemory,
    ErrorClass::kServerBusy,   ErrorClass::kShutdown,  ErrorClass::kInternal,
};

/// Wire token of an error class.
constexpr const char* ErrorClassToken(ErrorClass error_class) {
  switch (error_class) {
    case ErrorClass::kArg:
      return "ARG";
    case ErrorClass::kSyntax:
      return "SYNTAX";
    case ErrorClass::kNotFound:
      return "NOTFOUND";
    case ErrorClass::kGone:
      return "GONE";
    case ErrorClass::kNoAuth:
      return "NOAUTH";
    case ErrorClass::kWrongPass:
      return "WRONGPASS";
    case ErrorClass::kNoPerm:
      return "NOPERM";
    case ErrorClass::kConflict:
      return "CONFLICT";
    case ErrorClass::kSnapshotBusy:
      return "SNAPSHOT_BUSY";
    case ErrorClass::kCorrupt:
      return "CORRUPT";
    case ErrorClass::kTooLarge:
      return "TOOLARGE";
    case ErrorClass::kRateLimit:
      return "RATELIMIT";
    case ErrorClass::kLoading:
      return "LOADING";
    case ErrorClass::kReadOnly:
      return "READONLY";
    case ErrorClass::kPersistence:
      return "PERSISTENCE";
    case ErrorClass::kNoMemory:
      return "NOMEMORY";
    case ErrorClass::kServerBusy:
      return "SERVER_BUSY";
    case ErrorClass::kShutdown:
      return "SHUTDOWN";
    case ErrorClass::kInternal:
      return "INTERNAL";
  }
  return "INTERNAL";
}

/// Class an error code belongs to.
constexpr ErrorClass ClassifyErrorCode(ErrorCode code) {
  switch (code) {
    case ErrorCode::kInvalidArgument:
    case ErrorCode::kCommandInvalidArgument:
    case ErrorCode::kCommandInvalidTopK:
    case ErrorCode::kCommandInvalidVector:
    case ErrorCode::kEventInvalidScore:
    case ErrorCode::kVectorDimensionMismatch:
    case ErrorCode::kVectorInvalidDimension:
    case ErrorCode::kEventStoreError:
    case ErrorCode::kConfigInvalidValue:
      return ErrorClass::kArg;
    case ErrorCode::kCommandSyntaxError:
    case ErrorCode::kCommandParseError:
    case ErrorCode::kCommandUnknown:
      return ErrorClass::kSyntax;
    case ErrorCode::kNotFound:
    case ErrorCode::kVectorNotFound:
    case ErrorCode::kStorageFileNotFound:
    case ErrorCode::kConfigFileNotFound:
      return ErrorClass::kNotFound;
    case ErrorCode::kEventItemDeleted:
      return ErrorClass::kGone;
    case ErrorCode::kAuthRequired:
      return ErrorClass::kNoAuth;
    case ErrorCode::kAuthWrongPassword:
      return ErrorClass::kWrongPass;
    case ErrorCode::kPermissionDenied:
    case ErrorCode::kNetworkIPNotAllowed:
      return ErrorClass::kNoPerm;
    case ErrorCode::kReplicationRoleConflict:
      return ErrorClass::kConflict;
    case ErrorCode::kSnapshotAlreadyInProgress:
      return ErrorClass::kSnapshotBusy;
    case ErrorCode::kSnapshotLoadFailed:
    case ErrorCode::kSnapshotVerifyFailed:
    case ErrorCode::kSnapshotInfoFailed:
    case ErrorCode::kStorageCRCMismatch:
    case ErrorCode::kStorageVersionMismatch:
    case ErrorCode::kConfigValidationError:
    case ErrorCode::kConfigParseError:
    case ErrorCode::kConfigYamlError:
      return ErrorClass::kCorrupt;
    case ErrorCode::kCommandTooLong:
      return ErrorClass::kTooLarge;
    case ErrorCode::kNetworkRateLimited:
      return ErrorClass::kRateLimit;
    case ErrorCode::kServerLoading:
      return ErrorClass::kLoading;
    case ErrorCode::kWriteRefusedReadOnly:
      return ErrorClass::kReadOnly;
    case ErrorCode::kPersistenceFailed:
    case ErrorCode::kWalWriteError:
    case ErrorCode::kWalNotOpen:
    case ErrorCode::kWalRotationFailed:
      return ErrorClass::kPersistence;
    case ErrorCode::kMemoryLimitReached:
      return ErrorClass::kNoMemory;
    case ErrorCode::kServerBusy:
      return ErrorClass::kServerBusy;
    case ErrorCode::kServerShuttingDown:
    case ErrorCode::kCancelled:
      return ErrorClass::kShutdown;
    case ErrorCode::kSuccess:
    case ErrorCode::kNotImplemented:
    case ErrorCode::kInternalError:
    case ErrorCode::kIOError:
    case ErrorCode::kAlreadyExists:
    case ErrorCode::kEventDecayFailed:
    case ErrorCode::kEventCoOccurrenceError:
    case ErrorCode::kStorageReadError:
    case ErrorCode::kStorageWriteError:
    case ErrorCode::kStorageCorrupted:
    case ErrorCode::kStorageInvalidFormat:
    case ErrorCode::kStorageDumpReadError:
    case ErrorCode::kStorageDumpWriteError:
    case ErrorCode::kSnapshotSaveFailed:
    case ErrorCode::kSnapshotForkFailed:
    case ErrorCode::kSnapshotChildFailed:
    case ErrorCode::kWalReadError:
    case ErrorCode::kWalCRCMismatch:
    case ErrorCode::kWalCorrupted:
    case ErrorCode::kWalTruncateFailed:
    case ErrorCode::kWalSequenceGap:
    case ErrorCode::kReplicationStateCorrupt:
    case ErrorCode::kNetworkBindFailed:
    case ErrorCode::kNetworkListenFailed:
    case ErrorCode::kNetworkAlreadyRunning:
    case ErrorCode::kNetworkSocketCreationFailed:
    case ErrorCode::kNetworkInvalidBindAddress:
    case ErrorCode::kNetworkUnixSocketPathTooLong:
    case ErrorCode::kNetworkUnixSocketStale:
    case ErrorCode::kNetworkAddressInUse:
    case ErrorCode::kReplicationLinkLost:
    case ErrorCode::kReplicationProtocolError:
    case ErrorCode::kClientNotConnected:
    case ErrorCode::kClientConnectionFailed:
    case ErrorCode::kClientSendFailed:
    case ErrorCode::kClientReceiveFailed:
    case ErrorCode::kClientTimeout:
    case ErrorCode::kClientAlreadyConnected:
    case ErrorCode::kClientConnectionClosed:
    case ErrorCode::kClientInvalidArgument:
    case ErrorCode::kClientServerError:
    case ErrorCode::kClientProtocolError:
    case ErrorCode::kClientReadOnly:
    case ErrorCode::kCacheCompressionFailed:
    case ErrorCode::kCacheDecompressionFailed:
      return ErrorClass::kInternal;
  }
  return ErrorClass::kInternal;
}

/// Class whose wire token is @p token, if any.
constexpr std::optional<ErrorClass> ErrorClassFromToken(std::string_view token) {
  for (const ErrorClass error_class : kAllErrorClasses) {
    if (token == ErrorClassToken(error_class)) {
      return error_class;
    }
  }
  return std::nullopt;
}

}  // namespace nvecd::utils
