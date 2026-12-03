/**
 * @file failure.h
 * @brief Failure-result constructors shared by the client translation units (not installed)
 */

#pragma once

#include <string>
#include <utility>

#include "client/error.h"
#include "utils/expected.h"

namespace nvecd::client::detail {

inline utils::Unexpected<Error> Fail(ErrorCode code, std::string message) {
  return utils::MakeUnexpected(Error(code, std::move(message)));
}

/// Failure result for a request the client refuses to send.
inline utils::Unexpected<Error> InvalidArgument(std::string message) {
  return Fail(ErrorCode::kInvalidClientArgument, std::move(message));
}

inline utils::Unexpected<Error> ProtocolError(std::string message) {
  return Fail(ErrorCode::kProtocolError, std::move(message));
}

}  // namespace nvecd::client::detail
