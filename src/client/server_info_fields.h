/**
 * @file server_info_fields.h
 * @brief INFO key of every ServerInfo member, shared by the parser and its tests (not installed)
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "client/nvecdclient.h"

namespace nvecd::client::detail {

/// One ServerInfo member and the INFO key it holds.
struct ServerInfoField {
  using Member = std::variant<uint64_t ServerInfo::*, double ServerInfo::*, bool ServerInfo::*,
                              std::string ServerInfo::*, std::optional<uint64_t> ServerInfo::*,
                              std::optional<double> ServerInfo::*, std::optional<std::string> ServerInfo::*,
                              ReplicationRole ServerInfo::*, HandoverState ServerInfo::*, MemoryHealth ServerInfo::*>;
  std::string_view key;
  Member member;
};

// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
/// In member order, which is also the order of NvecdServerInfo_C.
inline constexpr ServerInfoField kServerInfoFields[] = {
    {"version", &ServerInfo::version},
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
    {"used_memory_bytes", &ServerInfo::used_memory_bytes},
    {"used_memory_human", &ServerInfo::used_memory_human},
    {"vector_matrix_bytes", &ServerInfo::vector_matrix_bytes},
    {"events_bytes", &ServerInfo::events_bytes},
    {"vectors_bytes", &ServerInfo::vectors_bytes},
    {"cooccurrence_bytes", &ServerInfo::cooccurrence_bytes},
    {"ann_index_bytes", &ServerInfo::ann_index_bytes},
    {"ann_stash_bytes", &ServerInfo::ann_stash_bytes},
    {"memory_limit_bytes", &ServerInfo::memory_limit_bytes},
    {"memory_limited", &ServerInfo::memory_limited},
    {"memory_health", &ServerInfo::memory_health},
    {"process_rss_bytes", &ServerInfo::process_rss_bytes},
    {"process_rss_human", &ServerInfo::process_rss_human},
    {"process_rss_peak_bytes", &ServerInfo::process_rss_peak_bytes},
    {"process_rss_peak_human", &ServerInfo::process_rss_peak_human},
    {"total_system_memory_bytes", &ServerInfo::total_system_memory_bytes},
    {"total_system_memory_human", &ServerInfo::total_system_memory_human},
    {"available_system_memory_bytes", &ServerInfo::available_system_memory_bytes},
    {"available_system_memory_human", &ServerInfo::available_system_memory_human},
    {"system_memory_usage_ratio", &ServerInfo::system_memory_usage_ratio},
    {"decay_runs", &ServerInfo::decay_runs},
    {"decay_last_duration_ms", &ServerInfo::decay_last_duration_ms},
    {"decay_last_timestamp", &ServerInfo::decay_last_timestamp},
    {"cooccurrence_pairs", &ServerInfo::cooccurrence_pairs},
    {"cooccurrence_sweep_passes", &ServerInfo::cooccurrence_sweep_passes},
    {"cooccurrence_sweep_removed", &ServerInfo::cooccurrence_sweep_removed},
    {"contexts_evicted", &ServerInfo::contexts_evicted},
    {"context_states_evicted", &ServerInfo::context_states_evicted},
    {"snapshot_last_size_bytes", &ServerInfo::snapshot_last_size_bytes},
    {"snapshot_last_duration_ms", &ServerInfo::snapshot_last_duration_ms},
    {"role", &ServerInfo::role},
    {"replication_history_id", &ServerInfo::replication_history_id},
    {"wal_sequence", &ServerInfo::wal_sequence},
    {"wal_durable_sequence", &ServerInfo::wal_durable_sequence},
    {"replication_source", &ServerInfo::replication_source},
    {"replication_link_state", &ServerInfo::replication_link_state},
    {"replication_applied_sequence", &ServerInfo::replication_applied_sequence},
    {"replication_lag_records", &ServerInfo::replication_lag_records},
    {"replication_lag_ms", &ServerInfo::replication_lag_ms},
    {"replication_replicas", &ServerInfo::replication_replicas},
    {"replication_config_mismatch", &ServerInfo::replication_config_mismatch},
    {"replication_records_skipped", &ServerInfo::replication_records_skipped},
    {"replication_full_syncs", &ServerInfo::replication_full_syncs},
    {"replication_connections_refused_limit", &ServerInfo::replication_connections_refused_limit},
    {"replication_connections_refused_acl", &ServerInfo::replication_connections_refused_acl},
    {"replication_handshakes_refused", &ServerInfo::replication_handshakes_refused},
    {"replication_handover_state", &ServerInfo::replication_handover_state},
    {"replication_last_handover_result", &ServerInfo::replication_last_handover_result},
    {"connections_closed_response_buffer_limit", &ServerInfo::connections_closed_response_buffer_limit},
    {"requests_refused_acl", &ServerInfo::requests_refused_acl},
    {"requests_refused_rate_limit", &ServerInfo::requests_refused_rate_limit},
    {"requests_refused_buffer_limit", &ServerInfo::requests_refused_buffer_limit},
    {"requests_refused_busy", &ServerInfo::requests_refused_busy},
    {"requests_refused_auth", &ServerInfo::requests_refused_auth},
    {"metadata_bytes", &ServerInfo::metadata_bytes},
    {"metadata_items", &ServerInfo::metadata_items},
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)

}  // namespace nvecd::client::detail
