/**
 * @file debug_handler.cpp
 * @brief DEBUG command handler implementation
 */

#include "server/handlers/debug_handler.h"

#include <sstream>

#include "utils/response_words.h"

namespace nvecd::server::handlers {

utils::Expected<std::string, utils::Error> HandleDebugOn(ConnectionContext& ctx) {
  ctx.debug_mode = true;
  return std::string(utils::kOkPrefix) + std::string(utils::kReplyDebugOn) + "\r\n";
}

utils::Expected<std::string, utils::Error> HandleDebugOff(ConnectionContext& ctx) {
  ctx.debug_mode = false;
  return std::string(utils::kOkPrefix) + std::string(utils::kReplyDebugOff) + "\r\n";
}

std::string FormatSimDebugBlock(const std::string& mode, double query_time_ms, int candidate_count, int result_count) {
  // Emitted only when the connection has DEBUG mode enabled. The block follows
  // the result rows and any EXPLAIN/EXPLORE block, before the reply's END line,
  // with CRLF line endings. Fields mirror the documented debug output: a timing
  // figure and the candidate/result counts for the query.
  const auto query_time_us = static_cast<long long>(query_time_ms * 1000.0);
  std::ostringstream oss;
  // The field count lets a parser step over the block without knowing its fields.
  oss << "# DEBUG 4\r\n";
  oss << "mode: " << mode << "\r\n";
  oss << "query_time_us: " << query_time_us << "\r\n";
  oss << "candidates: " << candidate_count << "\r\n";
  oss << "results: " << result_count << "\r\n";
  return oss.str();
}

}  // namespace nvecd::server::handlers
