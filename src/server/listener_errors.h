/**
 * @file listener_errors.h
 * @brief The bind failures of every listener (TCP, replication, HTTP, Unix socket), one code and one text for all
 */

#pragma once

#include <cerrno>
#include <cstring>
#include <string>

#include "utils/error.h"

namespace nvecd::server::listener_error {

/// The bind address is not an IPv4 literal.
inline utils::Error InvalidBindAddress(const std::string& bind) {
  return utils::MakeError(utils::ErrorCode::kNetworkInvalidBindAddress, "Invalid bind address: " + bind);
}

/// bind() on @p target (an address and port, or a socket path) failed with @p bind_errno; 0 when none was reported.
inline utils::Error BindFailed(const std::string& target, int bind_errno) {
  std::string text = "Failed to bind to " + target;
  if (bind_errno == EADDRINUSE) {
    return utils::MakeError(utils::ErrorCode::kNetworkAddressInUse,
                            text + " (another server is listening on this address)");
  }
  if (bind_errno != 0) {
    text += ": " + std::string(std::strerror(bind_errno));
  }
  return utils::MakeError(utils::ErrorCode::kNetworkBindFailed, text);
}

/// bind() on @p bind:@p port failed with @p bind_errno.
inline utils::Error BindFailed(const std::string& bind, int port, int bind_errno) {
  return BindFailed(bind + ":" + std::to_string(port), bind_errno);
}

}  // namespace nvecd::server::listener_error
