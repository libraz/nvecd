/**
 * @file reply_parsers.h
 * @brief Multi-line reply text to typed client results (not installed)
 */

#pragma once

#include <string_view>
#include <vector>

#include "client/error.h"
#include "client/nvecdclient.h"
#include "utils/expected.h"

namespace nvecd::client::detail {

utils::Expected<SearchResponse, Error> ParseSearchReply(std::string_view response);

/// Parse an "OK CTXGET <n>" block: n "<id> <score> <timestamp>" rows, then "END".
utils::Expected<std::vector<ContextState>, Error> ParseContextStates(std::string_view response);

/// Parse the INFO reply; unknown keys are skipped and a value that does not read is a ProtocolError.
utils::Expected<ServerInfo, Error> ParseServerInfo(std::string_view response);

/// Parse the DUMP STATUS reply; a key the client does not know is skipped.
utils::Expected<DumpStatus, Error> ParseDumpStatus(std::string_view response);

/// Parse the CACHE STATS reply; a key the client does not know is skipped.
utils::Expected<CacheStatistics, Error> ParseCacheStatistics(std::string_view response);

}  // namespace nvecd::client::detail
