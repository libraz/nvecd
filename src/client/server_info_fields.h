/**
 * @file server_info_fields.h
 * @brief INFO key of every numeric ServerInfo member, shared by the parser and its tests (not installed)
 */

#pragma once

#include <cstdint>
#include <string_view>

#include "client/nvecdclient.h"

namespace nvecd::client::detail {

/// One numeric ServerInfo member and the INFO key it holds; version is the only text member.
struct ServerInfoCounter {
  std::string_view key;
  uint64_t ServerInfo::*member;
};

// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
/// In member order, which is also the order of NvecdServerInfo_C.
inline constexpr ServerInfoCounter kServerInfoCounters[] = {
    {"uptime_seconds", &ServerInfo::uptime_seconds},
    {"total_commands_processed", &ServerInfo::total_commands_processed},
    {"failed_commands", &ServerInfo::failed_commands},
    {"total_connections_received", &ServerInfo::total_connections_received},
    {"active_connections", &ServerInfo::active_connections},
    {"total_events", &ServerInfo::total_events},
    {"vectors", &ServerInfo::vectors},
    {"tracked_ids", &ServerInfo::tracked_ids},
    {"contexts", &ServerInfo::contexts},
    {"deleted_items", &ServerInfo::deleted_items},
    {"deleted_item_events_dropped", &ServerInfo::deleted_item_events_dropped},
    {"http_connections_received", &ServerInfo::http_connections_received},
    {"http_active_connections", &ServerInfo::http_active_connections},
    {"connections_refused_limit", &ServerInfo::connections_refused_limit},
    {"connections_refused_acl", &ServerInfo::connections_refused_acl},
    {"connections_refused_per_ip", &ServerInfo::connections_refused_per_ip},
    {"busy_workers", &ServerInfo::busy_workers},
    {"queued_connections", &ServerInfo::queued_connections},
    {"http_busy_workers", &ServerInfo::http_busy_workers},
    {"event_commands", &ServerInfo::event_commands},
    {"sim_commands", &ServerInfo::sim_commands},
    {"vecset_commands", &ServerInfo::vecset_commands},
    {"wal_replay_records_skipped", &ServerInfo::wal_replay_records_skipped},
    {"dimension", &ServerInfo::dimension},
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)

}  // namespace nvecd::client::detail
