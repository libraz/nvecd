/**
 * @file http_status.h
 * @brief HTTP status codes the server replies with
 */

#pragma once

namespace nvecd::server {

inline constexpr int kHttpOk = 200;
inline constexpr int kHttpNoContent = 204;
inline constexpr int kHttpBadRequest = 400;
inline constexpr int kHttpUnauthorized = 401;
inline constexpr int kHttpForbidden = 403;
inline constexpr int kHttpNotFound = 404;
inline constexpr int kHttpConflict = 409;
inline constexpr int kHttpGone = 410;
inline constexpr int kHttpUnprocessableEntity = 422;
inline constexpr int kHttpTooManyRequests = 429;
inline constexpr int kHttpInternalServerError = 500;
inline constexpr int kHttpBadGateway = 502;
inline constexpr int kHttpServiceUnavailable = 503;
inline constexpr int kHttpGatewayTimeout = 504;
inline constexpr int kHttpInsufficientStorage = 507;

}  // namespace nvecd::server
