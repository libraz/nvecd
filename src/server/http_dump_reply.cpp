/**
 * @file http_dump_reply.cpp
 * @brief Read DUMP reply text into typed JSON and DumpReply
 */

#include "server/http_dump_reply.h"

#include <array>
#include <cassert>
#include <charconv>
#include <sstream>
#include <string_view>

#include "utils/response_words.h"

using json = nlohmann::json;

namespace nvecd::server {

namespace {
enum class DumpFieldType : uint8_t { kString, kUnsigned, kBoolean };

/// Type of a DUMP INFO / DUMP STATUS field; a key not listed here is a string.
DumpFieldType DumpFieldTypeOf(std::string_view key) {
  static constexpr std::array<std::string_view, 8> kUnsignedKeys = {"version",   "stores", "flags",      "file_size",
                                                                    "timestamp", "pid",    "start_time", "end_time"};
  if (key == "has_statistics") {
    return DumpFieldType::kBoolean;
  }
  return std::find(kUnsignedKeys.begin(), kUnsignedKeys.end(), key) != kUnsignedKeys.end() ? DumpFieldType::kUnsigned
                                                                                           : DumpFieldType::kString;
}

/// The value typed by its key; one that does not read as its type stays the handler's text.
json DumpFieldValue(std::string_view key, const std::string& text) {
  switch (DumpFieldTypeOf(key)) {
    case DumpFieldType::kUnsigned: {
      uint64_t value = 0;
      const auto* last = text.data() + text.size();
      const auto [ptr, ec] = std::from_chars(text.data(), last, value);
      if (ec == std::errc() && ptr == last && !text.empty()) {
        return value;
      }
      assert(false && "a DUMP numeric field the handler wrote does not parse");
      return text;
    }
    case DumpFieldType::kBoolean:
      if (text == "true" || text == "false") {
        return text == "true";
      }
      assert(false && "a DUMP boolean field the handler wrote does not parse");
      return text;
    case DumpFieldType::kString:
      break;
  }
  return text;
}

}  // namespace

/// Extract the resolved path the dump handlers append after their status
/// keyword ("OK <VERB> <path>\r\n"). The path is the rest of the line, so a
/// path containing whitespace is returned whole.
std::string ExtractDumpPath(const std::string& response, const std::string& fallback) {
  if (response.compare(0, utils::kOkPrefix.size(), utils::kOkPrefix) != 0) {
    return fallback;
  }
  const size_t verb_end = response.find(' ', utils::kOkPrefix.size());
  if (verb_end == std::string::npos) {
    return fallback;
  }
  // DUMP INFO appends detail lines after the path; only the first line names it.
  const size_t line_end = response.find_first_of("\r\n", verb_end + 1);
  std::string path =
      response.substr(verb_end + 1, line_end == std::string::npos ? std::string::npos : line_end - verb_end - 1);
  return path.empty() ? fallback : path;
}

json DumpBlockToJson(const std::string& block) {
  json fields = json::object();
  std::istringstream iss(block);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const auto sep = line.find(": ");
    if (sep == std::string::npos) {
      continue;
    }
    const std::string key = line.substr(0, sep);
    fields[key] = DumpFieldValue(key, line.substr(sep + 2));
  }
  return fields;
}

utils::Expected<DumpReply, utils::Error> ReadDumpReply(const std::string& reply, const std::string& fallback) {
  const std::string_view word = utils::ReplyWord(std::string_view(reply).substr(0, reply.find_first_of("\r\n")));
  if (word != utils::kReplyDumpSaved && word != utils::kReplyDumpSaveStarted) {
    return utils::MakeUnexpected(
        utils::MakeError(utils::ErrorCode::kInternalError, "DUMP SAVE returned an unrecognized reply"));
  }
  return DumpReply{ExtractDumpPath(reply, fallback), word == utils::kReplyDumpSaved};
}

}  // namespace nvecd::server
