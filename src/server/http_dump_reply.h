/**
 * @file http_dump_reply.h
 * @brief Typed JSON form of the DUMP reply text
 */

#pragma once

#include <nlohmann/json.hpp>
#include <string>

#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server {

/// A DUMP SAVE reply as POST /dump/save reports it.
struct DumpReply {
  std::string path;
  bool completed = false;  ///< false while a background writer is still producing the file
};

/**
 * @brief Type a DUMP INFO or DUMP STATUS "key: value" block as a JSON object
 *
 * Each value takes the type its key declares (unsigned integer or boolean); any other key stays a
 * string. Lines without ": " (the reply's first line and END) are skipped.
 */
nlohmann::json DumpBlockToJson(const std::string& block);

/// Read a DUMP SAVE reply; @p fallback is the path when the reply names none, and a reply with
/// neither save word is an internal error.
utils::Expected<DumpReply, utils::Error> ReadDumpReply(const std::string& reply, const std::string& fallback);

/// Extract the resolved path a dump handler appends after its status keyword; @p fallback when the reply names none.
std::string ExtractDumpPath(const std::string& response, const std::string& fallback);

}  // namespace nvecd::server
