/**
 * @file http_status.h
 * @brief HTTP status codes the server replies with, and the status and Retry-After of each error class
 */

#pragma once

#include <string_view>

#include "utils/error_class.h"

namespace nvecd::server {

/// The `status` of every successful JSON body, the /health routes and component rows included.
inline constexpr std::string_view kStatusOk = "ok";
/// The `status` of a row that failed inside a batch reply.
inline constexpr std::string_view kStatusError = "error";

inline constexpr int kHttpOk = 200;
inline constexpr int kHttpNoContent = 204;
inline constexpr int kHttpBadRequest = 400;
inline constexpr int kHttpUnauthorized = 401;
inline constexpr int kHttpForbidden = 403;
inline constexpr int kHttpNotFound = 404;
inline constexpr int kHttpMethodNotAllowed = 405;
inline constexpr int kHttpConflict = 409;
inline constexpr int kHttpGone = 410;
inline constexpr int kHttpPayloadTooLarge = 413;
inline constexpr int kHttpUriTooLong = 414;
inline constexpr int kHttpUnsupportedMediaType = 415;
inline constexpr int kHttpRangeNotSatisfiable = 416;
inline constexpr int kHttpUnprocessableEntity = 422;
inline constexpr int kHttpTooManyRequests = 429;
inline constexpr int kHttpInternalServerError = 500;
inline constexpr int kHttpNotImplemented = 501;
inline constexpr int kHttpBadGateway = 502;
inline constexpr int kHttpServiceUnavailable = 503;
inline constexpr int kHttpGatewayTimeout = 504;
inline constexpr int kHttpInsufficientStorage = 507;

/// HTTP status an error class is answered with.
constexpr int ErrorClassHttpStatus(utils::ErrorClass error_class) {
  switch (error_class) {
    case utils::ErrorClass::kArg:
    case utils::ErrorClass::kSyntax:
      return kHttpBadRequest;
    case utils::ErrorClass::kNotFound:
      return kHttpNotFound;
    case utils::ErrorClass::kGone:
      return kHttpGone;
    case utils::ErrorClass::kNoAuth:
    case utils::ErrorClass::kWrongPass:
      return kHttpUnauthorized;
    case utils::ErrorClass::kNoPerm:
      return kHttpForbidden;
    case utils::ErrorClass::kConflict:
    case utils::ErrorClass::kSnapshotBusy:
      return kHttpConflict;
    case utils::ErrorClass::kCorrupt:
      return kHttpUnprocessableEntity;
    case utils::ErrorClass::kTooLarge:
      return kHttpPayloadTooLarge;
    case utils::ErrorClass::kRateLimit:
      return kHttpTooManyRequests;
    case utils::ErrorClass::kLoading:
    case utils::ErrorClass::kReadOnly:
    case utils::ErrorClass::kPersistence:
    case utils::ErrorClass::kServerBusy:
    case utils::ErrorClass::kShutdown:
      return kHttpServiceUnavailable;
    case utils::ErrorClass::kNoMemory:
      return kHttpInsufficientStorage;
    case utils::ErrorClass::kInternal:
      return kHttpInternalServerError;
  }
  return kHttpInternalServerError;
}

/// An error of @p error_class clears by waiting, so its HTTP reply carries `Retry-After: 1`.
constexpr bool ErrorClassRetryAfter(utils::ErrorClass error_class) {
  return error_class == utils::ErrorClass::kReadOnly || error_class == utils::ErrorClass::kLoading ||
         error_class == utils::ErrorClass::kServerBusy || error_class == utils::ErrorClass::kRateLimit;
}

/// Class of an error the HTTP layer answers itself, before any handler runs. Its status is the class's, except that a
/// method, media type, range or transfer coding the HTTP layer refuses keeps 405, 415, 416 or 501 as SYNTAX.
constexpr utils::ErrorClass TransportErrorClass(int status) {
  switch (status) {
    case kHttpNotFound:
      return utils::ErrorClass::kNotFound;
    case kHttpBadRequest:
    case kHttpMethodNotAllowed:
    case kHttpUnsupportedMediaType:
    case kHttpRangeNotSatisfiable:
    case kHttpNotImplemented:
      return utils::ErrorClass::kSyntax;
    default:
      return utils::ErrorClass::kInternal;
  }
}

}  // namespace nvecd::server
