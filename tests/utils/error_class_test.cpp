/**
 * @file error_class_test.cpp
 * @brief Error code to class token and HTTP status mapping
 */

#include "utils/error_class.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <vector>

#include "server/http_status.h"
#include "server/refusals.h"

using nvecd::server::ErrorClassHttpStatus;
using nvecd::server::ErrorClassRetryAfter;
using nvecd::utils::ClassifyErrorCode;
using nvecd::utils::ErrorClass;
using nvecd::utils::ErrorClassToken;
using nvecd::utils::ErrorCode;
using nvecd::utils::ErrorCodeToString;
using nvecd::utils::kAllErrorCodes;

namespace {

struct ClassRow {
  ErrorClass error_class;
  const char* token;
  int status;
  std::vector<ErrorCode> codes;
};

// The published table: each class, its token, its HTTP status and its codes.
const std::vector<ClassRow>& Table() {
  static const std::vector<ClassRow> table = {
      {ErrorClass::kArg,
       "ARG",
       400,
       {
           ErrorCode::kInvalidArgument,
           ErrorCode::kCommandInvalidArgument,
           ErrorCode::kCommandInvalidTopK,
           ErrorCode::kCommandInvalidVector,
           ErrorCode::kEventInvalidScore,
           ErrorCode::kVectorDimensionMismatch,
           ErrorCode::kVectorInvalidDimension,
           ErrorCode::kEventStoreError,
           ErrorCode::kConfigInvalidValue,
       }},
      {ErrorClass::kSyntax,
       "SYNTAX",
       400,
       {
           ErrorCode::kCommandSyntaxError,
           ErrorCode::kCommandParseError,
           ErrorCode::kCommandUnknown,
       }},
      {ErrorClass::kNotFound,
       "NOTFOUND",
       404,
       {
           ErrorCode::kNotFound,
           ErrorCode::kVectorNotFound,
           ErrorCode::kStorageFileNotFound,
           ErrorCode::kConfigFileNotFound,
       }},
      {ErrorClass::kGone,
       "GONE",
       410,
       {
           ErrorCode::kEventItemDeleted,
       }},
      {ErrorClass::kNoAuth,
       "NOAUTH",
       401,
       {
           ErrorCode::kAuthRequired,
       }},
      {ErrorClass::kWrongPass,
       "WRONGPASS",
       401,
       {
           ErrorCode::kAuthWrongPassword,
       }},
      {ErrorClass::kNoPerm,
       "NOPERM",
       403,
       {
           ErrorCode::kPermissionDenied,
           ErrorCode::kNetworkIPNotAllowed,
       }},
      {ErrorClass::kConflict,
       "CONFLICT",
       409,
       {
           ErrorCode::kReplicationRoleConflict,
       }},
      {ErrorClass::kSnapshotBusy,
       "SNAPSHOT_BUSY",
       409,
       {
           ErrorCode::kSnapshotAlreadyInProgress,
       }},
      {ErrorClass::kCorrupt,
       "CORRUPT",
       422,
       {
           ErrorCode::kSnapshotLoadFailed,
           ErrorCode::kSnapshotVerifyFailed,
           ErrorCode::kSnapshotInfoFailed,
           ErrorCode::kStorageCRCMismatch,
           ErrorCode::kStorageVersionMismatch,
           ErrorCode::kConfigValidationError,
           ErrorCode::kConfigParseError,
           ErrorCode::kConfigYamlError,
       }},
      {ErrorClass::kTooLarge,
       "TOOLARGE",
       413,
       {
           ErrorCode::kCommandTooLong,
       }},
      {ErrorClass::kRateLimit,
       "RATELIMIT",
       429,
       {
           ErrorCode::kNetworkRateLimited,
       }},
      {ErrorClass::kLoading,
       "LOADING",
       503,
       {
           ErrorCode::kServerLoading,
       }},
      {ErrorClass::kReadOnly,
       "READONLY",
       503,
       {
           ErrorCode::kWriteRefusedReadOnly,
       }},
      {ErrorClass::kPersistence,
       "PERSISTENCE",
       503,
       {
           ErrorCode::kPersistenceFailed,
           ErrorCode::kWalWriteError,
           ErrorCode::kWalNotOpen,
           ErrorCode::kWalRotationFailed,
       }},
      {ErrorClass::kNoMemory,
       "NOMEMORY",
       507,
       {
           ErrorCode::kMemoryLimitReached,
       }},
      {ErrorClass::kServerBusy,
       "SERVER_BUSY",
       503,
       {
           ErrorCode::kServerBusy,
       }},
      {ErrorClass::kShutdown,
       "SHUTDOWN",
       503,
       {
           ErrorCode::kServerShuttingDown,
           ErrorCode::kCancelled,
       }},
      {ErrorClass::kInternal,
       "INTERNAL",
       500,
       {
           ErrorCode::kSuccess,
           ErrorCode::kNotImplemented,
           ErrorCode::kInternalError,
           ErrorCode::kIOError,
           ErrorCode::kAlreadyExists,
           ErrorCode::kEventDecayFailed,
           ErrorCode::kEventCoOccurrenceError,
           ErrorCode::kStorageReadError,
           ErrorCode::kStorageWriteError,
           ErrorCode::kStorageCorrupted,
           ErrorCode::kStorageInvalidFormat,
           ErrorCode::kStorageDumpReadError,
           ErrorCode::kStorageDumpWriteError,
           ErrorCode::kSnapshotSaveFailed,
           ErrorCode::kSnapshotForkFailed,
           ErrorCode::kSnapshotChildFailed,
           ErrorCode::kWalReadError,
           ErrorCode::kWalCRCMismatch,
           ErrorCode::kWalCorrupted,
           ErrorCode::kWalTruncateFailed,
           ErrorCode::kWalSequenceGap,
           ErrorCode::kReplicationStateCorrupt,
           ErrorCode::kNetworkBindFailed,
           ErrorCode::kNetworkListenFailed,
           ErrorCode::kNetworkAlreadyRunning,
           ErrorCode::kNetworkSocketCreationFailed,
           ErrorCode::kNetworkInvalidBindAddress,
           ErrorCode::kNetworkUnixSocketPathTooLong,
           ErrorCode::kNetworkUnixSocketStale,
           ErrorCode::kNetworkAddressInUse,
           ErrorCode::kReplicationLinkLost,
           ErrorCode::kReplicationProtocolError,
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
       }},
  };
  return table;
}

void ExpectRow(ErrorClass error_class) {
  for (const ClassRow& row : Table()) {
    if (row.error_class != error_class) {
      continue;
    }
    EXPECT_STREQ(ErrorClassToken(error_class), row.token);
    EXPECT_EQ(ErrorClassHttpStatus(error_class), row.status);
    for (const ErrorCode code : row.codes) {
      EXPECT_EQ(ClassifyErrorCode(code), error_class) << ErrorCodeToString(code);
    }
    return;
  }
  ADD_FAILURE() << "class missing from the table: " << ErrorClassToken(error_class);
}

}  // namespace

TEST(ErrorClassTest, EveryCodeHasOneTokenAndOneStatus) {
  for (const ErrorCode code : kAllErrorCodes) {
    std::size_t listed = 0;
    const ClassRow* owner = nullptr;
    for (const ClassRow& row : Table()) {
      for (const ErrorCode listed_code : row.codes) {
        if (listed_code == code) {
          ++listed;
          owner = &row;
        }
      }
    }
    ASSERT_EQ(listed, 1U) << ErrorCodeToString(code);
    EXPECT_STREQ(ErrorClassToken(ClassifyErrorCode(code)), owner->token) << ErrorCodeToString(code);
    EXPECT_EQ(ErrorClassHttpStatus(ClassifyErrorCode(code)), owner->status) << ErrorCodeToString(code);
  }
}

TEST(ErrorClassTest, Arg) {
  ExpectRow(ErrorClass::kArg);
}

TEST(ErrorClassTest, Syntax) {
  ExpectRow(ErrorClass::kSyntax);
}

TEST(ErrorClassTest, NotFound) {
  ExpectRow(ErrorClass::kNotFound);
}

TEST(ErrorClassTest, Gone) {
  ExpectRow(ErrorClass::kGone);
}

TEST(ErrorClassTest, NoAuth) {
  ExpectRow(ErrorClass::kNoAuth);
}

TEST(ErrorClassTest, WrongPass) {
  ExpectRow(ErrorClass::kWrongPass);
}

TEST(ErrorClassTest, NoPerm) {
  ExpectRow(ErrorClass::kNoPerm);
}

TEST(ErrorClassTest, Conflict) {
  ExpectRow(ErrorClass::kConflict);
}

TEST(ErrorClassTest, SnapshotBusy) {
  ExpectRow(ErrorClass::kSnapshotBusy);
}

TEST(ErrorClassTest, Corrupt) {
  ExpectRow(ErrorClass::kCorrupt);
}

TEST(ErrorClassTest, TooLarge) {
  ExpectRow(ErrorClass::kTooLarge);
}

TEST(ErrorClassTest, RateLimit) {
  ExpectRow(ErrorClass::kRateLimit);
}

TEST(ErrorClassTest, Loading) {
  ExpectRow(ErrorClass::kLoading);
}

TEST(ErrorClassTest, ReadOnly) {
  ExpectRow(ErrorClass::kReadOnly);
}

TEST(ErrorClassTest, Persistence) {
  ExpectRow(ErrorClass::kPersistence);
}

TEST(ErrorClassTest, NoMemory) {
  ExpectRow(ErrorClass::kNoMemory);
}

TEST(ErrorClassTest, ServerBusy) {
  ExpectRow(ErrorClass::kServerBusy);
}

TEST(ErrorClassTest, Shutdown) {
  ExpectRow(ErrorClass::kShutdown);
}

TEST(ErrorClassTest, Internal) {
  ExpectRow(ErrorClass::kInternal);
}

TEST(ErrorClassTest, SnapshotBusyTextIsTheCodesDefaultText) {
  EXPECT_EQ(ErrorCodeToString(ErrorCode::kSnapshotAlreadyInProgress), nvecd::server::refusal::SnapshotBusy().message());
  EXPECT_EQ(nvecd::server::refusal::SnapshotBusy().message(), "Another snapshot is already in progress");
}

TEST(ErrorClassTest, RetryAfterIsSetOnlyForClassesThatClearByWaiting) {
  for (const ErrorClass error_class : nvecd::utils::kAllErrorClasses) {
    const bool waits = error_class == ErrorClass::kReadOnly || error_class == ErrorClass::kLoading ||
                       error_class == ErrorClass::kServerBusy || error_class == ErrorClass::kRateLimit;
    EXPECT_EQ(ErrorClassRetryAfter(error_class), waits) << ErrorClassToken(error_class);
  }
}
