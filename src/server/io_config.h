/**
 * @file io_config.h
 * @brief Connection I/O limits and the request callback shared by the reactor
 */

#pragma once

#include <cstddef>
#include <functional>
#include <string>

namespace nvecd::server {

struct ConnectionContext;
class RefusalLog;
struct ServerStats;

inline constexpr size_t kDefaultMaxQueryLength = 1024 * 1024;           // 1MB
inline constexpr size_t kDefaultMaxAccumulatedBytes = 2 * 1024 * 1024;  // 2MB

/**
 * @brief Configuration for connection I/O handling
 */
struct IOConfig {
  size_t max_query_bytes = kDefaultMaxQueryLength;
  size_t max_accumulated_bytes = kDefaultMaxAccumulatedBytes;
  RefusalLog* refusal_log = nullptr;  ///< Logs buffer-limit refusals; null logs nothing
  ServerStats* stats = nullptr;       ///< Counts buffer-limit refusals; null counts nothing
};

/**
 * @brief Callback for processing complete requests
 * @param request The request string (without \r\n)
 * @param ctx Connection context (may be modified)
 * @return Response string (without \r\n)
 */
using RequestProcessor = std::function<std::string(const std::string&, ConnectionContext&)>;

}  // namespace nvecd::server
