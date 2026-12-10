/**
 * @file log_words.h
 * @brief Every word a structured log line carries in its event, type or operation field,
 *        every value of its component, listener, reason and status fields, and every field key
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

/// The key of a log field; constructed only in this file.
struct LogField {
  constexpr explicit LogField(std::string_view word) : text(word) {}
  std::string_view text;
};

/// The reason field, a closed classification of why something happened; constructed only in this file.
struct LogReason {
  constexpr explicit LogReason(std::string_view word) : text(word) {}
  std::string_view text;
};

/// The status field, a closed outcome word; constructed only in this file.
struct LogStatus {
  constexpr explicit LogStatus(std::string_view word) : text(word) {}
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
inline constexpr LogEvent kLogNetworkAclEmpty{"network_acl_empty"};
inline constexpr LogEvent kLogRecoverySkipped{"recovery_skipped"};
inline constexpr LogEvent kLogRecoverySnapshotLoaded{"recovery_snapshot_loaded"};
inline constexpr LogEvent kLogRecoverySnapshotSkipped{"recovery_snapshot_skipped"};
inline constexpr LogEvent kLogReplicationApplyFailed{"replication_apply_failed"};
inline constexpr LogEvent kLogReplicationApplyRejected{"replication_apply_rejected"};
inline constexpr LogEvent kLogReplicationConfigMismatch{"replication_config_mismatch"};
inline constexpr LogEvent kLogReplicationLinkFailed{"replication_link_failed"};
inline constexpr LogEvent kLogReplicationLinkRefused{"replication_link_refused"};
inline constexpr LogEvent kLogReplicationLinkStateChanged{"replication_link_state_changed"};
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
inline constexpr LogComponent kLogComponentMemoryLimit{"memory_limit"};
inline constexpr LogComponent kLogComponentMetadataStore{"metadata_store"};
inline constexpr LogComponent kLogComponentRateLimiter{"rate_limiter"};
inline constexpr LogComponent kLogComponentReplicationLink{"replication_link"};
inline constexpr LogComponent kLogComponentRequestDispatcher{"request_dispatcher"};
inline constexpr LogComponent kLogComponentRuntimeVariableManager{"runtime_variable_manager"};
inline constexpr LogComponent kLogComponentSimilarityEngine{"similarity_engine"};
inline constexpr LogComponent kLogComponentSnapshotScheduler{"snapshot_scheduler"};
inline constexpr LogComponent kLogComponentSnapshotWriter{"snapshot_writer"};
inline constexpr LogComponent kLogComponentThreadPool{"thread_pool"};
inline constexpr LogComponent kLogComponentVectorStore{"vector_store"};
inline constexpr LogComponent kLogComponentWal{"wal"};

// Listener values.
inline constexpr LogListener kLogListenerHttp{"http"};
inline constexpr LogListener kLogListenerReplication{"replication"};
inline constexpr LogListener kLogListenerTcp{"tcp"};
inline constexpr LogListener kLogListenerUnixSocket{"unix_socket"};

// Field keys.
inline constexpr LogField kLogFieldAction{"action"};
inline constexpr LogField kLogFieldActiveWorkers{"active_workers"};
inline constexpr LogField kLogFieldActualCrc{"actual_crc"};
inline constexpr LogField kLogFieldAlpha{"alpha"};
inline constexpr LogField kLogFieldBind{"bind"};
inline constexpr LogField kLogFieldBodyLength{"body_length"};
inline constexpr LogField kLogFieldBuffered{"buffered"};
inline constexpr LogField kLogFieldBytes{"bytes"};
inline constexpr LogField kLogFieldCapacity{"capacity"};
inline constexpr LogField kLogFieldCheckpoint{"checkpoint"};
inline constexpr LogField kLogFieldChildPid{"child_pid"};
inline constexpr LogField kLogFieldCidr{"cidr"};
inline constexpr LogField kLogFieldClientIp{"client_ip"};
inline constexpr LogField kLogFieldCode{"code"};
inline constexpr LogField kLogFieldCommand{"command"};
inline constexpr LogField kLogFieldComponent{"component"};
inline constexpr LogField kLogFieldConnections{"connections"};
inline constexpr LogField kLogFieldContextBufferSize{"context_buffer_size"};
inline constexpr LogField kLogFieldContextId{"context_id"};
inline constexpr LogField kLogFieldContexts{"contexts"};
inline constexpr LogField kLogFieldDecayIntervalSec{"decay_interval_sec"};
inline constexpr LogField kLogFieldDeletedFiles{"deleted_files"};
inline constexpr LogField kLogFieldDetail{"detail"};
inline constexpr LogField kLogFieldDimension{"dimension"};
inline constexpr LogField kLogFieldDirectory{"directory"};
inline constexpr LogField kLogFieldDiscardedTasks{"discarded_tasks"};
inline constexpr LogField kLogFieldElapsedMs{"elapsed_ms"};
inline constexpr LogField kLogFieldEnabled{"enabled"};
inline constexpr LogField kLogFieldEnvVar{"env_var"};
inline constexpr LogField kLogFieldError{"error"};
inline constexpr LogField kLogFieldEvent{"event"};
inline constexpr LogField kLogFieldExpectedCrc{"expected_crc"};
inline constexpr LogField kLogFieldFd{"fd"};
inline constexpr LogField kLogFieldFilepath{"filepath"};
inline constexpr LogField kLogFieldFiles{"files"};
inline constexpr LogField kLogFieldFirstDelaySec{"first_delay_sec"};
inline constexpr LogField kLogFieldFirstSequence{"first_sequence"};
inline constexpr LogField kLogFieldFloor{"floor"};
inline constexpr LogField kLogFieldFrameType{"frame_type"};
inline constexpr LogField kLogFieldFusionEventWeight{"fusion_event_weight"};
inline constexpr LogField kLogFieldFusionVectorWeight{"fusion_vector_weight"};
inline constexpr LogField kLogFieldHint{"hint"};
inline constexpr LogField kLogFieldHnswEfConstruction{"hnsw_ef_construction"};
inline constexpr LogField kLogFieldHnswEfSearch{"hnsw_ef_search"};
inline constexpr LogField kLogFieldHnswM{"hnsw_m"};
inline constexpr LogField kLogFieldInFlightRequests{"in_flight_requests"};
inline constexpr LogField kLogFieldIndexPresizeDimension{"index_presize_dimension"};
inline constexpr LogField kLogFieldIndexType{"index_type"};
inline constexpr LogField kLogFieldIndexed{"indexed"};
inline constexpr LogField kLogFieldIntervalSec{"interval_sec"};
inline constexpr LogField kLogFieldItemId{"item_id"};
inline constexpr LogField kLogFieldIterations{"iterations"};
inline constexpr LogField kLogFieldIvfNlist{"ivf_nlist"};
inline constexpr LogField kLogFieldIvfNprobe{"ivf_nprobe"};
inline constexpr LogField kLogFieldIvfSealThreshold{"ivf_seal_threshold"};
inline constexpr LogField kLogFieldIvfTrainThreshold{"ivf_train_threshold"};
inline constexpr LogField kLogFieldKey{"key"};
inline constexpr LogField kLogFieldLast{"last"};
inline constexpr LogField kLogFieldLevel{"level"};
inline constexpr LogField kLogFieldLimit{"limit"};
inline constexpr LogField kLogFieldListener{"listener"};
inline constexpr LogField kLogFieldMaxClients{"max_clients"};
inline constexpr LogField kLogFieldMaxDelta{"max_delta"};
inline constexpr LogField kLogFieldMaxMemoryMb{"max_memory_mb"};
inline constexpr LogField kLogFieldMessage{"message"};
inline constexpr LogField kLogFieldMethod{"method"};
inline constexpr LogField kLogFieldMinQueryCostMs{"min_query_cost_ms"};
inline constexpr LogField kLogFieldMode{"mode"};
inline constexpr LogField kLogFieldMultiplexer{"multiplexer"};
inline constexpr LogField kLogFieldNlist{"nlist"};
inline constexpr LogField kLogFieldNow{"now"};
inline constexpr LogField kLogFieldOperation{"operation"};
inline constexpr LogField kLogFieldOption{"option"};
inline constexpr LogField kLogFieldPath{"path"};
inline constexpr LogField kLogFieldPort{"port"};
inline constexpr LogField kLogFieldPosition{"position"};
inline constexpr LogField kLogFieldQueueSize{"queue_size"};
inline constexpr LogField kLogFieldReason{"reason"};
inline constexpr LogField kLogFieldRecords{"records"};
inline constexpr LogField kLogFieldRefillRate{"refill_rate"};
inline constexpr LogField kLogFieldRefuseCode{"refuse_code"};
inline constexpr LogField kLogFieldRemainingFiles{"remaining_files"};
inline constexpr LogField kLogFieldReplicationHistoryId{"replication_history_id"};
inline constexpr LogField kLogFieldReplicationLinkState{"replication_link_state"};
inline constexpr LogField kLogFieldReplicationRecordsSkipped{"replication_records_skipped"};
inline constexpr LogField kLogFieldRequested{"requested"};
inline constexpr LogField kLogFieldRetain{"retain"};
inline constexpr LogField kLogFieldRole{"role"};
inline constexpr LogField kLogFieldRoute{"route"};
inline constexpr LogField kLogFieldSamples{"samples"};
inline constexpr LogField kLogFieldSealed{"sealed"};
inline constexpr LogField kLogFieldSequence{"sequence"};
inline constexpr LogField kLogFieldSession{"session"};
inline constexpr LogField kLogFieldSimd{"simd"};
inline constexpr LogField kLogFieldSource{"source"};
inline constexpr LogField kLogFieldStates{"states"};
inline constexpr LogField kLogFieldStatus{"status"};
inline constexpr LogField kLogFieldSuppressedSinceLastLog{"suppressed_since_last_log"};
inline constexpr LogField kLogFieldThreadPoolSize{"thread_pool_size"};
inline constexpr LogField kLogFieldTime{"time"};
inline constexpr LogField kLogFieldTotalCommandsProcessed{"total_commands_processed"};
inline constexpr LogField kLogFieldTotalConnectionsReceived{"total_connections_received"};
inline constexpr LogField kLogFieldTrained{"trained"};
inline constexpr LogField kLogFieldTtlSec{"ttl_sec"};
inline constexpr LogField kLogFieldType{"type"};
inline constexpr LogField kLogFieldUpToSequence{"up_to_sequence"};
inline constexpr LogField kLogFieldValue{"value"};
inline constexpr LogField kLogFieldVariable{"variable"};
inline constexpr LogField kLogFieldVectors{"vectors"};
inline constexpr LogField kLogFieldVersion{"version"};
inline constexpr LogField kLogFieldWalReplayRecordsSkipped{"wal_replay_records_skipped"};
inline constexpr LogField kLogFieldWalSequence{"wal_sequence"};

// Reason values.
inline constexpr LogReason kLogReasonAllowCidrsEmpty{"allow_cidrs_empty"};
inline constexpr LogReason kLogReasonBackgroundSaveInProgress{"background_save_in_progress"};
inline constexpr LogReason kLogReasonCheckpointNotDurable{"checkpoint_not_durable"};
inline constexpr LogReason kLogReasonConfigNotAvailable{"config_not_available"};
inline constexpr LogReason kLogReasonCooccurrenceIndexNotAvailable{"cooccurrence_index_not_available"};
inline constexpr LogReason kLogReasonDecayIntervalSecZero{"decay_interval_sec_zero"};
inline constexpr LogReason kLogReasonFirstFrameNotHello{"first_frame_not_hello"};
inline constexpr LogReason kLogReasonFrameTypeUnexpected{"frame_type_unexpected"};
inline constexpr LogReason kLogReasonFullSyncInterrupted{"full_sync_interrupted"};
inline constexpr LogReason kLogReasonHelloNotReceived{"hello_not_received"};
inline constexpr LogReason kLogReasonIntervalSecZero{"interval_sec_zero"};
inline constexpr LogReason kLogReasonLoadInProgress{"load_in_progress"};
inline constexpr LogReason kLogReasonLockModeSaveInProgress{"lock_mode_save_in_progress"};
inline constexpr LogReason kLogReasonMaxLagExceeded{"max_lag_exceeded"};
inline constexpr LogReason kLogReasonPathNotAllowed{"path_not_allowed"};
inline constexpr LogReason kLogReasonPromotionAnswerUnexpected{"promotion_answer_unexpected"};
inline constexpr LogReason kLogReasonReceiverThreadStartFailed{"receiver_thread_start_failed"};
inline constexpr LogReason kLogReasonRecordsSequenceMismatch{"records_sequence_mismatch"};
inline constexpr LogReason kLogReasonRecordsTrailingBytes{"records_trailing_bytes"};
inline constexpr LogReason kLogReasonRecoveryBaseNotAvailable{"recovery_base_not_available"};
inline constexpr LogReason kLogReasonSnapshotReadFailed{"snapshot_read_failed"};
inline constexpr LogReason kLogReasonSnapshotStartFailed{"snapshot_start_failed"};
inline constexpr LogReason kLogReasonWalNotAvailable{"wal_not_available"};

// Status values.
inline constexpr LogStatus kLogStatusFailed{"failed"};
inline constexpr LogStatus kLogStatusPassed{"passed"};

}  // namespace nvecd::utils
