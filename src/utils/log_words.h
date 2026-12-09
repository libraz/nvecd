/**
 * @file log_words.h
 * @brief Every word a structured log line carries in its event, type or operation field,
 *        and every value of its component and listener fields
 *
 * Each block below has its own type, and each StructuredLog writer takes only
 * that type, so a word from the wrong block does not compile. The types are
 * constructed only here (source_hygiene_test check_log_word_owner), so a word
 * is spelled once and a log consumer can find every word in one file. Event
 * words name what happened; the umbrella words server_error and server_warning
 * take a type word for the detail. An operation word names the step that failed.
 */

#pragma once

#include <string_view>

namespace nvecd::utils {

/// The event field of a log line; constructed only in this file.
struct LogEvent {
  constexpr explicit LogEvent(std::string_view word) : text(word) {}
  std::string_view text;
};

/// The type field, the detail under server_error and server_warning; constructed only in this file.
struct LogType {
  constexpr explicit LogType(std::string_view word) : text(word) {}
  std::string_view text;
};

/// The operation field, the step that failed; constructed only in this file.
struct LogOperation {
  constexpr explicit LogOperation(std::string_view word) : text(word) {}
  std::string_view text;
};

/// The component field; constructed only in this file.
struct LogComponent {
  constexpr explicit LogComponent(std::string_view word) : text(word) {}
  std::string_view text;
};

/// The listener field; constructed only in this file.
struct LogListener {
  constexpr explicit LogListener(std::string_view word) : text(word) {}
  std::string_view text;
};

// Event words.
inline constexpr LogEvent kLogAnnIndexRebuiltFromStore{"ann_index_rebuilt_from_store"};
inline constexpr LogEvent kLogCommandParseError{"command_parse_error"};
inline constexpr LogEvent kLogComponentDisabled{"component_disabled"};
inline constexpr LogEvent kLogComponentInitialized{"component_initialized"};
inline constexpr LogEvent kLogComponentStarted{"component_started"};
inline constexpr LogEvent kLogComponentStopped{"component_stopped"};
inline constexpr LogEvent kLogConfigLoadFailed{"config_load_failed"};
inline constexpr LogEvent kLogConfigLoaded{"config_loaded"};
inline constexpr LogEvent kLogConfigSecretFromEnv{"config_secret_from_env"};
inline constexpr LogEvent kLogConfigValidation{"config_validation"};
inline constexpr LogEvent kLogDecayClockUntrusted{"decay_clock_untrusted"};
inline constexpr LogEvent kLogDecayMaintenanceFailed{"decay_maintenance_failed"};
inline constexpr LogEvent kLogEventStoreError{"event_store_error"};
inline constexpr LogEvent kLogExploreSourceFailed{"explore_source_failed"};
inline constexpr LogEvent kLogFusionSourceFailed{"fusion_source_failed"};
inline constexpr LogEvent kLogHnswIndexCreated{"hnsw_index_created"};
inline constexpr LogEvent kLogIvfBufferSealed{"ivf_buffer_sealed"};
inline constexpr LogEvent kLogIvfIndexCreated{"ivf_index_created"};
inline constexpr LogEvent kLogIvfIndexTrained{"ivf_index_trained"};
inline constexpr LogEvent kLogIvfKmeansConverged{"ivf_kmeans_converged"};
inline constexpr LogEvent kLogIvfSealDeferred{"ivf_seal_deferred"};
inline constexpr LogEvent kLogIvfTrainingCompleteAsync{"ivf_training_complete_async"};
inline constexpr LogEvent kLogIvfTrainingDiscarded{"ivf_training_discarded"};
inline constexpr LogEvent kLogIvfTrainingStartAsync{"ivf_training_start_async"};
inline constexpr LogEvent kLogListenerDisabled{"listener_disabled"};
inline constexpr LogEvent kLogListenerStartFailed{"listener_start_failed"};
inline constexpr LogEvent kLogListenerStarted{"listener_started"};
inline constexpr LogEvent kLogListenerStopped{"listener_stopped"};
inline constexpr LogEvent kLogMemoryReadFailed{"memory_read_failed"};
inline constexpr LogEvent kLogMergeFailed{"merge_failed"};
inline constexpr LogEvent kLogMergeTriggered{"merge_triggered"};
inline constexpr LogEvent kLogNetworkAclEmpty{"network_acl_empty"};
inline constexpr LogEvent kLogRebuildFailed{"rebuild_failed"};
inline constexpr LogEvent kLogRebuildTriggered{"rebuild_triggered"};
inline constexpr LogEvent kLogRecoverySkipped{"recovery_skipped"};
inline constexpr LogEvent kLogRecoverySnapshotLoaded{"recovery_snapshot_loaded"};
inline constexpr LogEvent kLogRecoverySnapshotSkipped{"recovery_snapshot_skipped"};
inline constexpr LogEvent kLogReplicationApplyFailed{"replication_apply_failed"};
inline constexpr LogEvent kLogReplicationApplyRejected{"replication_apply_rejected"};
inline constexpr LogEvent kLogReplicationConfigMismatch{"replication_config_mismatch"};
inline constexpr LogEvent kLogReplicationLinkFailed{"replication_link_failed"};
inline constexpr LogEvent kLogReplicationLinkRefused{"replication_link_refused"};
inline constexpr LogEvent kLogReplicationPromoted{"replication_promoted"};
inline constexpr LogEvent kLogReplicationRecordSkipped{"replication_record_skipped"};
inline constexpr LogEvent kLogReplicationSessionClosed{"replication_session_closed"};
inline constexpr LogEvent kLogReplicationSessionRefused{"replication_session_refused"};
inline constexpr LogEvent kLogReplicationSnapshotRejected{"replication_snapshot_rejected"};
inline constexpr LogEvent kLogReplicationSnapshotSent{"replication_snapshot_sent"};
inline constexpr LogEvent kLogReplicationStateOpenFailed{"replication_state_open_failed"};
inline constexpr LogEvent kLogReplicationStateWriteFailed{"replication_state_write_failed"};
inline constexpr LogEvent kLogServerError{"server_error"};
inline constexpr LogEvent kLogServerStartFailed{"server_start_failed"};
inline constexpr LogEvent kLogServerStarted{"server_started"};
inline constexpr LogEvent kLogServerStarting{"server_starting"};
inline constexpr LogEvent kLogServerStopped{"server_stopped"};
inline constexpr LogEvent kLogServerStopping{"server_stopping"};
inline constexpr LogEvent kLogServerWarning{"server_warning"};
inline constexpr LogEvent kLogShutdownSignalReceived{"shutdown_signal_received"};
inline constexpr LogEvent kLogSnapshotDeferred{"snapshot_deferred"};
inline constexpr LogEvent kLogSnapshotLimitsEnforced{"snapshot_limits_enforced"};
inline constexpr LogEvent kLogSnapshotRefused{"snapshot_refused"};
inline constexpr LogEvent kLogSnapshotRemovingAbandonedTemp{"snapshot_removing_abandoned_temp"};
inline constexpr LogEvent kLogSnapshotRemovingOld{"snapshot_removing_old"};
inline constexpr LogEvent kLogSnapshotStarted{"snapshot_started"};
inline constexpr LogEvent kLogSnapshotTaking{"snapshot_taking"};
inline constexpr LogEvent kLogStorageError{"storage_error"};
inline constexpr LogEvent kLogStorageInfo{"storage_info"};
inline constexpr LogEvent kLogStorageWarning{"storage_warning"};
inline constexpr LogEvent kLogUnixSocketChmodWarning{"unix_socket_chmod_warning"};
inline constexpr LogEvent kLogUnixSocketRemoved{"unix_socket_removed"};
inline constexpr LogEvent kLogUnixSocketReplacementPreserved{"unix_socket_replacement_preserved"};
inline constexpr LogEvent kLogUnixSocketStaleRemoved{"unix_socket_stale_removed"};
inline constexpr LogEvent kLogVariableChanged{"variable_changed"};
inline constexpr LogEvent kLogVectorStoreError{"vector_store_error"};
inline constexpr LogEvent kLogWalAppendFailed{"wal_append_failed"};
inline constexpr LogEvent kLogWalAsyncFsyncFailed{"wal_async_fsync_failed"};
inline constexpr LogEvent kLogWalCloseFailed{"wal_close_failed"};
inline constexpr LogEvent kLogWalCloseFsyncFailed{"wal_close_fsync_failed"};
inline constexpr LogEvent kLogWalCrcMismatch{"wal_crc_mismatch"};
inline constexpr LogEvent kLogWalOpenFailed{"wal_open_failed"};
inline constexpr LogEvent kLogWalOpened{"wal_opened"};
inline constexpr LogEvent kLogWalRecordLengthInvalid{"wal_record_length_invalid"};
inline constexpr LogEvent kLogWalReplayApplyFailed{"wal_replay_apply_failed"};
inline constexpr LogEvent kLogWalReplayDecodeFailed{"wal_replay_decode_failed"};
inline constexpr LogEvent kLogWalReplayFailed{"wal_replay_failed"};
inline constexpr LogEvent kLogWalReplayRecordSkipped{"wal_replay_record_skipped"};
inline constexpr LogEvent kLogWalReplayed{"wal_replayed"};
inline constexpr LogEvent kLogWalReset{"wal_reset"};
inline constexpr LogEvent kLogWalResetFailed{"wal_reset_failed"};
inline constexpr LogEvent kLogWalSegmentPoisoned{"wal_segment_poisoned"};
inline constexpr LogEvent kLogWalSyncFailed{"wal_sync_failed"};
inline constexpr LogEvent kLogWalTruncated{"wal_truncated"};

// Type words, the detail under server_error and server_warning.
inline constexpr LogType kLogAlreadyRunning{"already_running"};
inline constexpr LogType kLogClientAddressParseFailed{"client_address_parse_failed"};
inline constexpr LogType kLogConnectionLimitReached{"connection_limit_reached"};
inline constexpr LogType kLogConnectionRejectedAcl{"connection_rejected_acl"};
inline constexpr LogType kLogException{"exception"};
inline constexpr LogType kLogInvalidCidrEntry{"invalid_cidr_entry"};
inline constexpr LogType kLogPerIpLimitReached{"per_ip_limit_reached"};
inline constexpr LogType kLogReplicationHandshakeRefused{"replication_handshake_refused"};
inline constexpr LogType kLogRequestBufferLimitReached{"request_buffer_limit_reached"};
inline constexpr LogType kLogRequestRateLimited{"request_rate_limited"};
inline constexpr LogType kLogRequestRejectedAcl{"request_rejected_acl"};
inline constexpr LogType kLogRequestRejectedAuth{"request_rejected_auth"};
inline constexpr LogType kLogRequestRejectedBusy{"request_rejected_busy"};
inline constexpr LogType kLogResponseBufferLimitReached{"response_buffer_limit_reached"};
inline constexpr LogType kLogTimeoutReached{"timeout_reached"};

// Operation words.
inline constexpr LogOperation kLogOpAccept{"accept"};
inline constexpr LogOperation kLogOpAcceptFdExhaustion{"accept_fd_exhaustion"};
inline constexpr LogOperation kLogOpApplyEvent{"apply_event"};
inline constexpr LogOperation kLogOpConfigShow{"config_show"};
inline constexpr LogOperation kLogOpConfigVerify{"config_verify"};
inline constexpr LogOperation kLogOpConnectionAcceptorStart{"connection_acceptor_start"};
inline constexpr LogOperation kLogOpDumpInfo{"dump_info"};
inline constexpr LogOperation kLogOpDumpLoad{"dump_load"};
inline constexpr LogOperation kLogOpDumpLoadFailStop{"dump_load_fail_stop"};
inline constexpr LogOperation kLogOpDumpSave{"dump_save"};
inline constexpr LogOperation kLogOpDumpVerify{"dump_verify"};
inline constexpr LogOperation kLogOpHttpServerBind{"http_server_bind"};
inline constexpr LogOperation kLogOpHttpServerListen{"http_server_listen"};
inline constexpr LogOperation kLogOpHttpServerStart{"http_server_start"};
inline constexpr LogOperation kLogOpIoReactorArmWrite{"io_reactor_arm_write"};
inline constexpr LogOperation kLogOpIoReactorDisarmWrite{"io_reactor_disarm_write"};
inline constexpr LogOperation kLogOpIoReactorPoll{"io_reactor_poll"};
inline constexpr LogOperation kLogOpIoReactorRegister{"io_reactor_register"};
inline constexpr LogOperation kLogOpIoReactorUpdateReadInterest{"io_reactor_update_read_interest"};
inline constexpr LogOperation kLogOpReplayEvent{"replay_event"};
inline constexpr LogOperation kLogOpReplicatedLoad{"replicated_load"};
inline constexpr LogOperation kLogOpRestoreDimension{"restore_dimension"};
inline constexpr LogOperation kLogOpRestoreEvent{"restore_event"};
inline constexpr LogOperation kLogOpRestoreState{"restore_state"};
inline constexpr LogOperation kLogOpServerShutdown{"server_shutdown"};
inline constexpr LogOperation kLogOpSetVector{"set_vector"};
inline constexpr LogOperation kLogOpSetsockopt{"setsockopt"};
inline constexpr LogOperation kLogOpSnapshotCleanup{"snapshot_cleanup"};
inline constexpr LogOperation kLogOpSnapshotFork{"snapshot_fork"};
inline constexpr LogOperation kLogOpSnapshotLock{"snapshot_lock"};
inline constexpr LogOperation kLogOpSnapshotRead{"snapshot_read"};
inline constexpr LogOperation kLogOpSnapshotSave{"snapshot_save"};
inline constexpr LogOperation kLogOpSnapshotSession{"snapshot_session"};
inline constexpr LogOperation kLogOpSnapshotVerify{"snapshot_verify"};
inline constexpr LogOperation kLogOpSnapshotWrite{"snapshot_write"};
inline constexpr LogOperation kLogOpSocketBind{"socket_bind"};
inline constexpr LogOperation kLogOpSocketCreate{"socket_create"};
inline constexpr LogOperation kLogOpSocketListen{"socket_listen"};
inline constexpr LogOperation kLogOpSocketSetOptions{"socket_set_options"};
inline constexpr LogOperation kLogOpThreadPoolShutdown{"thread_pool_shutdown"};
inline constexpr LogOperation kLogOpValidateVector{"validate_vector"};

// Component values.
inline constexpr LogComponent kLogComponentCache{"cache"};
inline constexpr LogComponent kLogComponentCooccurrenceIndex{"cooccurrence_index"};
inline constexpr LogComponent kLogComponentDecayScheduler{"decay_scheduler"};
inline constexpr LogComponent kLogComponentEventStore{"event_store"};
inline constexpr LogComponent kLogComponentIoReactor{"io_reactor"};
inline constexpr LogComponent kLogComponentMergeScheduler{"merge_scheduler"};
inline constexpr LogComponent kLogComponentMetadataStore{"metadata_store"};
inline constexpr LogComponent kLogComponentRateLimiter{"rate_limiter"};
inline constexpr LogComponent kLogComponentRequestDispatcher{"request_dispatcher"};
inline constexpr LogComponent kLogComponentRuntimeVariableManager{"runtime_variable_manager"};
inline constexpr LogComponent kLogComponentSimilarityEngine{"similarity_engine"};
inline constexpr LogComponent kLogComponentSnapshotScheduler{"snapshot_scheduler"};
inline constexpr LogComponent kLogComponentSnapshotWriter{"snapshot_writer"};
inline constexpr LogComponent kLogComponentThreadPool{"thread_pool"};
inline constexpr LogComponent kLogComponentVectorStore{"vector_store"};

// Listener values.
inline constexpr LogListener kLogListenerHttp{"http"};
inline constexpr LogListener kLogListenerReplication{"replication"};
inline constexpr LogListener kLogListenerTcp{"tcp"};
inline constexpr LogListener kLogListenerUnixSocket{"unix_socket"};

}  // namespace nvecd::utils
