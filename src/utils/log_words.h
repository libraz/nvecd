/**
 * @file log_words.h
 * @brief Every word a structured log line carries in its event or type field
 *
 * StructuredLog::Event and StructuredLog::Type take only a LogWord, and a
 * LogWord is built only here (source_hygiene_test check_log_word_owner), so a
 * word is spelled once and a log consumer can find every word in one file.
 * Event words name what happened; the umbrella words server_error and
 * server_warning take a type word for the detail.
 */

#pragma once

#include <string_view>

namespace nvecd::utils {

/// A word of the event or type field; constructed only in this file.
struct LogWord {
  constexpr explicit LogWord(std::string_view word) : text(word) {}
  std::string_view text;
};

// Event words.
inline constexpr LogWord kLogAnnIndexRebuiltFromStore{"ann_index_rebuilt_from_store"};
inline constexpr LogWord kLogCommandParseError{"command_parse_error"};
inline constexpr LogWord kLogConfigSecretFromEnv{"config_secret_from_env"};
inline constexpr LogWord kLogConfigValidation{"config_validation"};
inline constexpr LogWord kLogDecayClockUntrusted{"decay_clock_untrusted"};
inline constexpr LogWord kLogDecayMaintenanceFailed{"decay_maintenance_failed"};
inline constexpr LogWord kLogDecaySchedulerDisabled{"decay_scheduler_disabled"};
inline constexpr LogWord kLogDecaySchedulerStarting{"decay_scheduler_starting"};
inline constexpr LogWord kLogDecaySchedulerStopped{"decay_scheduler_stopped"};
inline constexpr LogWord kLogDecaySchedulerStopping{"decay_scheduler_stopping"};
inline constexpr LogWord kLogEventStoreError{"event_store_error"};
inline constexpr LogWord kLogExploreSourceFailed{"explore_source_failed"};
inline constexpr LogWord kLogFusionSourceFailed{"fusion_source_failed"};
inline constexpr LogWord kLogHnswIndexCreated{"hnsw_index_created"};
inline constexpr LogWord kLogIvfBufferSealed{"ivf_buffer_sealed"};
inline constexpr LogWord kLogIvfIndexCreated{"ivf_index_created"};
inline constexpr LogWord kLogIvfIndexTrained{"ivf_index_trained"};
inline constexpr LogWord kLogIvfKmeansConverged{"ivf_kmeans_converged"};
inline constexpr LogWord kLogIvfSealDeferred{"ivf_seal_deferred"};
inline constexpr LogWord kLogIvfTrainingCompleteAsync{"ivf_training_complete_async"};
inline constexpr LogWord kLogIvfTrainingDiscarded{"ivf_training_discarded"};
inline constexpr LogWord kLogIvfTrainingStartAsync{"ivf_training_start_async"};
inline constexpr LogWord kLogMergeFailed{"merge_failed"};
inline constexpr LogWord kLogMergeTriggered{"merge_triggered"};
inline constexpr LogWord kLogNetworkAclEmpty{"network_acl_empty"};
inline constexpr LogWord kLogRebuildFailed{"rebuild_failed"};
inline constexpr LogWord kLogRebuildTriggered{"rebuild_triggered"};
inline constexpr LogWord kLogReplicationApplyFailed{"replication_apply_failed"};
inline constexpr LogWord kLogReplicationApplyRejected{"replication_apply_rejected"};
inline constexpr LogWord kLogReplicationConfigMismatch{"replication_config_mismatch"};
inline constexpr LogWord kLogReplicationHandshakeRefused{"replication_handshake_refused"};
inline constexpr LogWord kLogReplicationLinkFailed{"replication_link_failed"};
inline constexpr LogWord kLogReplicationLinkRefused{"replication_link_refused"};
inline constexpr LogWord kLogReplicationPromoted{"replication_promoted"};
inline constexpr LogWord kLogReplicationRecordSkipped{"replication_record_skipped"};
inline constexpr LogWord kLogReplicationSessionClosed{"replication_session_closed"};
inline constexpr LogWord kLogReplicationSessionRefused{"replication_session_refused"};
inline constexpr LogWord kLogReplicationSnapshotRejected{"replication_snapshot_rejected"};
inline constexpr LogWord kLogReplicationSnapshotSent{"replication_snapshot_sent"};
inline constexpr LogWord kLogReplicationStateWriteFailed{"replication_state_write_failed"};
inline constexpr LogWord kLogServerError{"server_error"};
inline constexpr LogWord kLogServerWarning{"server_warning"};
inline constexpr LogWord kLogSnapshotDeferred{"snapshot_deferred"};
inline constexpr LogWord kLogSnapshotLimitsEnforced{"snapshot_limits_enforced"};
inline constexpr LogWord kLogSnapshotRefused{"snapshot_refused"};
inline constexpr LogWord kLogSnapshotRemovingAbandonedTemp{"snapshot_removing_abandoned_temp"};
inline constexpr LogWord kLogSnapshotRemovingOld{"snapshot_removing_old"};
inline constexpr LogWord kLogSnapshotSchedulerDisabled{"snapshot_scheduler_disabled"};
inline constexpr LogWord kLogSnapshotSchedulerStarting{"snapshot_scheduler_starting"};
inline constexpr LogWord kLogSnapshotSchedulerStopped{"snapshot_scheduler_stopped"};
inline constexpr LogWord kLogSnapshotSchedulerStopping{"snapshot_scheduler_stopping"};
inline constexpr LogWord kLogSnapshotStarted{"snapshot_started"};
inline constexpr LogWord kLogSnapshotTaking{"snapshot_taking"};
inline constexpr LogWord kLogStorageError{"storage_error"};
inline constexpr LogWord kLogStorageInfo{"storage_info"};
inline constexpr LogWord kLogStorageWarning{"storage_warning"};
inline constexpr LogWord kLogUnixSocketChmodWarning{"unix_socket_chmod_warning"};
inline constexpr LogWord kLogUnixSocketListening{"unix_socket_listening"};
inline constexpr LogWord kLogUnixSocketRemoved{"unix_socket_removed"};
inline constexpr LogWord kLogUnixSocketReplacementPreserved{"unix_socket_replacement_preserved"};
inline constexpr LogWord kLogUnixSocketStaleRemoved{"unix_socket_stale_removed"};
inline constexpr LogWord kLogVariableChanged{"variable_changed"};
inline constexpr LogWord kLogVectorStoreError{"vector_store_error"};
inline constexpr LogWord kLogWalAppendFailed{"wal_append_failed"};
inline constexpr LogWord kLogWalAsyncFsyncFailed{"wal_async_fsync_failed"};
inline constexpr LogWord kLogWalCloseFailed{"wal_close_failed"};
inline constexpr LogWord kLogWalCloseFsyncFailed{"wal_close_fsync_failed"};
inline constexpr LogWord kLogWalCrcMismatch{"wal_crc_mismatch"};
inline constexpr LogWord kLogWalOpened{"wal_opened"};
inline constexpr LogWord kLogWalRecordLengthInvalid{"wal_record_length_invalid"};
inline constexpr LogWord kLogWalReplayApplyFailed{"wal_replay_apply_failed"};
inline constexpr LogWord kLogWalReplayDecodeFailed{"wal_replay_decode_failed"};
inline constexpr LogWord kLogWalReplayRecordSkipped{"wal_replay_record_skipped"};
inline constexpr LogWord kLogWalReset{"wal_reset"};
inline constexpr LogWord kLogWalResetFailed{"wal_reset_failed"};
inline constexpr LogWord kLogWalSegmentPoisoned{"wal_segment_poisoned"};
inline constexpr LogWord kLogWalSyncFailed{"wal_sync_failed"};
inline constexpr LogWord kLogWalTruncated{"wal_truncated"};

// Type words, the detail under server_error and server_warning.
inline constexpr LogWord kLogAlreadyRunning{"already_running"};
inline constexpr LogWord kLogClientAddressParseFailed{"client_address_parse_failed"};
inline constexpr LogWord kLogConnectionLimitReached{"connection_limit_reached"};
inline constexpr LogWord kLogConnectionRejectedAcl{"connection_rejected_acl"};
inline constexpr LogWord kLogException{"exception"};
inline constexpr LogWord kLogInvalidCidrEntry{"invalid_cidr_entry"};
inline constexpr LogWord kLogPerIpLimitReached{"per_ip_limit_reached"};
inline constexpr LogWord kLogRequestRateLimited{"request_rate_limited"};
inline constexpr LogWord kLogRequestRejectedAcl{"request_rejected_acl"};
inline constexpr LogWord kLogTimeoutReached{"timeout_reached"};
inline constexpr LogWord kLogWorkerThreadException{"worker_thread_exception"};
inline constexpr LogWord kLogWorkerThreadUnknownException{"worker_thread_unknown_exception"};

}  // namespace nvecd::utils
