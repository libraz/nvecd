/**
 * @file error_reply.h
 * @brief The one place a TCP error line is spelled
 *
 * Every failure reaches a TCP client as "ERROR <TOKEN> <text>", where TOKEN is
 * the class of the error (utils/error_class.h).
 */

#pragma once

#include <string>
#include <string_view>

#include "utils/error.h"
#include "utils/error_class.h"

namespace nvecd::server {

/// "ERROR <TOKEN> <text>\r\n".
inline std::string FormatErrorReply(utils::ErrorClass error_class, std::string_view text) {
  std::string line = "ERROR ";
  line += utils::ErrorClassToken(error_class);
  line += ' ';
  line += text;
  line += "\r\n";
  return line;
}

/// Error line of a typed error: the token is the class of its code.
inline std::string FormatErrorReply(const utils::Error& error) {
  return FormatErrorReply(utils::ClassifyErrorCode(error.code()), error.message());
}

}  // namespace nvecd::server
