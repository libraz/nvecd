/**
 * @file error_reply.h
 * @brief The one place a TCP error line is spelled
 *
 * Every failure reaches a TCP client as "ERROR <TOKEN> <text>", where TOKEN is
 * the class of the error (utils/error_class.h). A refusal still carried as text
 * leads with its token; the same split gives HTTP its "code" and "error".
 */

#pragma once

#include <string>
#include <string_view>

#include "utils/error.h"
#include "utils/error_class.h"

namespace nvecd::server {

/// A failure text split into its class and the words after the class token.
struct ClassedText {
  utils::ErrorClass error_class = utils::ErrorClass::kInternal;
  std::string_view text;
};

/// Split a text that leads with its class token; a text without one is INTERNAL and kept whole.
constexpr ClassedText SplitClassedText(std::string_view classed_text) {
  const auto space = classed_text.find(' ');
  if (space != std::string_view::npos) {
    if (const auto error_class = utils::ErrorClassFromToken(classed_text.substr(0, space))) {
      return {*error_class, classed_text.substr(space + 1)};
    }
  }
  return {utils::ErrorClass::kInternal, classed_text};
}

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

/// Error line of a refusal text that leads with its class token.
inline std::string FormatErrorReply(std::string_view classed_text) {
  const ClassedText split = SplitClassedText(classed_text);
  return FormatErrorReply(split.error_class, split.text);
}

}  // namespace nvecd::server
