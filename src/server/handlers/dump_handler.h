/**
 * @file dump_handler.h
 * @brief DUMP command handlers (SAVE, LOAD, VERIFY, INFO)
 *
 * Reference: ../mygram-db/src/server/handlers/dump_handler.h
 * Reusability: 90%
 */

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/replication/replica_link.h"
#include "server/replication/state_file.h"
#include "server/server_types.h"
#include "server/snapshot_coordinator.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server::handlers {

/**
 * @brief Co-occurrence index settings derived from the events configuration
 */
events::CoOccurrenceIndex::Config MakeCoOccurrenceConfig(const config::EventsConfig& events);

/**
 * @brief Stores a snapshot is deserialized into before it replaces live state
 *
 * A corrupt or semantically invalid file can only touch these instances. Startup
 * recovery and DUMP LOAD both stage, read, then Publish().
 */
class StagedStores {
 public:
  /**
   * @param config Server configuration the stores are sized from
   * @param with_metadata Whether to stage a metadata store
   */
  StagedStores(const config::Config& config, bool with_metadata);

  /// Deserialize the snapshot at @p path into the staged stores.
  utils::Expected<void, utils::Error> Read(const std::string& path);

  /// @p error's message, followed by the integrity detail the last Read() reported.
  std::string Describe(const utils::Error& error) const;

  /**
   * @brief Swap the staged state into the live stores of @p ctx
   *
   * Optionally rebuilds the ANN index, then bumps the vector, metadata and dataset
   * generations and clears the similarity cache, so no search cached against the
   * old index outlives the swap. Startup passes false and rebuilds after WAL replay.
   * Callers hold whatever gates keep writers out.
   */
  void Publish(HandlerContext& ctx, bool rebuild_ann);

 private:
  events::EventStore event_store_;
  events::CoOccurrenceIndex co_index_;
  vectors::VectorStore vector_store_;
  std::unique_ptr<vectors::MetadataStore> metadata_store_;
  std::string integrity_message_;
};

/**
 * @brief Start a background fork snapshot of the live stores
 *
 * The one routine every fork capture goes through: DUMP SAVE in fork mode, the
 * auto-snapshot scheduler and WAL-off decay maintenance. It is admitted as a
 * brief snapshot session, so it refuses while any other session or child is in
 * flight or shutdown has begun, and it holds the write serialization gate
 * across the WAL sequence capture and fork(), so no write sits between its WAL
 * append and its store apply. The captured sequence therefore equals exactly
 * what the forked image contains.
 *
 * @param ctx Handler context (stores, config, fork writer, gates)
 * @param resolved_path Validated snapshot path
 * @return Success once the child exists, or an error
 */
utils::Expected<void, utils::Error> StartForkSnapshot(HandlerContext& ctx, const std::string& resolved_path);

/**
 * @brief Handle DUMP SAVE
 *
 * With no @p filepath the snapshot goes to `snapshot.default_filename` inside
 * the dump directory, and only to a timestamped name when that setting is
 * empty. Every form is resolved through ValidateDumpPath.
 *
 * @param ctx Handler context (stores, config, snapshot writer, WAL)
 * @param filepath Client-supplied path, or empty to use the configured default
 * @return Wire response, or an error
 */
utils::Expected<std::string, utils::Error> HandleDumpSave(HandlerContext& ctx, const std::string& filepath);

/**
 * @brief Handle DUMP LOAD command
 *
 * Loads a snapshot from the specified filepath into the stores as a snapshot
 * session, so loading is set for the whole operation and a concurrent save,
 * load or running fork child refuses it. Filepath is required. Write
 * admission is judged again once the session is held, so a role change that
 * started in between wins, and on a primary the replication manager is told
 * before the new data is published.
 *
 * @param ctx Handler context (must have event_store, co_index, vector_store)
 * @param filepath Source file path (must not be empty)
 * @return OK response with loaded path, or error
 */
utils::Expected<std::string, utils::Error> HandleDumpLoad(HandlerContext& ctx, const std::string& filepath);

/**
 * @brief Whether the node holds no data at all
 *
 * True when there are no event contexts, vectors, co-occurrence items or
 * metadata entries. The WAL position does not count.
 */
bool IsLocalDatasetEmpty(const HandlerContext& ctx);

/// Delete every WAL checkpoint sidecar in @p dir and fsync the directory.
utils::Expected<void, utils::Error> RemoveCheckpointSidecars(const std::string& dir);

/**
 * @brief Take a load session, retrying every second while another session or a fork child runs
 *
 * Any other refusal, such as shutdown, is returned.
 */
utils::Expected<SnapshotCoordinator::Load, utils::Error> BeginLoadWhenFree(HandlerContext& ctx);

/// Test hooks for LoadReplicatedSnapshot; empty by default.
struct ReplicatedLoadHooks {
  /// Called right after each step 2..9 completes, with the step number.
  std::function<void(int step)> after_step;
};

/**
 * @brief Install a snapshot received from the primary as this replica's dataset
 *
 * Runs the receiver half of a full sync after the snapshot has been received
 * into @p temp_path and its CRC verified, in this order:
 * 2. take the load session into @p load unless it is already there, retrying
 *    every second while another snapshot session or a fork child runs;
 * 3. persist sync_pending;
 * 4. delete every checkpoint sidecar in the snapshot directory and fsync it;
 * 5. reset the WAL so the next sequence is @p checkpoint_seq + 1;
 * 6. free the live stores, rename @p temp_path to an auto-snapshot name, read
 *    it and publish it with an ANN rebuild;
 * 7. bind the renamed snapshot to @p checkpoint_seq as the recovery base;
 * 8. persist @p primary_lineage and clear sync_pending and discard_pending;
 * 9. end the load session.
 *
 * Any failure returns with @p load still held, so reads stay refused, and
 * with sync_pending still persisted once step 3 succeeded. A failed state
 * update also latches durability_failed.
 *
 * @param ctx Handler context whose stores, WAL and snapshot directory are replaced
 * @param temp_path Verified snapshot as received
 * @param checkpoint_seq WAL sequence the snapshot contains
 * @param primary_lineage The primary's lineage from the FULLSYNC frame
 * @param callbacks Persistent-state access (state, update_state)
 * @param load The manager's load-session slot
 * @param hooks Test hooks
 */
utils::Expected<void, utils::Error> LoadReplicatedSnapshot(
    HandlerContext& ctx, const std::string& temp_path, uint64_t checkpoint_seq,
    const std::vector<replication::LineageEntry>& primary_lineage, const replication::LinkCallbacks& callbacks,
    std::optional<SnapshotCoordinator::Load>& load, const ReplicatedLoadHooks& hooks = {});

/**
 * @brief Handle DUMP VERIFY command
 *
 * Verifies the integrity of a snapshot file. Filepath is required.
 *
 * @param dump_dir The dump directory for path validation
 * @param filepath Snapshot file path to verify (must not be empty)
 * @return OK response on success, or error with integrity details
 */
utils::Expected<std::string, utils::Error> HandleDumpVerify(const std::string& dump_dir, const std::string& filepath);

/**
 * @brief Handle DUMP INFO command
 *
 * Reads and returns metadata from a snapshot file. Filepath is required.
 *
 * @param dump_dir The dump directory for path validation
 * @param filepath Snapshot file path to inspect (must not be empty)
 * @return Formatted snapshot info response, or error
 */
utils::Expected<std::string, utils::Error> HandleDumpInfo(const std::string& dump_dir, const std::string& filepath);

/**
 * @brief Handle DUMP STATUS command
 *
 * Returns the status of the background fork snapshot operation.
 *
 * @param ctx Handler context (must have fork_snapshot_writer)
 * @return Formatted status response, or error
 */
utils::Expected<std::string, utils::Error> HandleDumpStatus(HandlerContext& ctx);

}  // namespace nvecd::server::handlers
