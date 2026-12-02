/**
 * @file metaset_wire.h
 * @brief METASET serialization shared by the C++ and C clients (not installed)
 */

#pragma once

#include <string>
#include <vector>

#include "client/error.h"
#include "client/nvecdclient.h"

namespace nvecd::client::detail {

/// One METASET pair as it goes on the wire: a string value is quoted, any other is sent bare.
struct MetadataToken {
  std::string key;
  std::string value;
  bool is_string = false;
};

/**
 * @brief Build "METASET <id> [<key:value,...>]"; no pairs builds the clearing form
 *
 * Refused with ErrorCode::kInvalidClientArgument, using the server's text where
 * it has one: an invalid id or key, and a bare value that is empty or contains
 * a space or a quote.
 */
Expected<std::string> FormatMetasetCommand(const std::string& id, const std::vector<MetadataToken>& pairs);

/// Send a command built by FormatMetasetCommand and check the METASET reply.
Expected<void> SendMetaset(const NvecdClient& client, const std::string& id, const std::vector<MetadataToken>& pairs);

}  // namespace nvecd::client::detail
