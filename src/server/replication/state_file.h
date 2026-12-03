/**
 * @file state_file.h
 * @brief Persistent replication state: role, source, lineage and pending flags
 *
 * The state lives in `<wal.dir>/replication.state` and is the authority for a
 * node's role across restarts. Layout (little-endian): magic "NRST", version
 * u16 = 1, body_len u32, crc32 u32 over the body, then the body:
 * role u8 (0 primary, 1 replica), flags u8 (bit0 sync_pending, bit1
 * discard_pending), source_host (len u8 + bytes), source_port u16,
 * handover_host (len u8 + bytes), handover_port u16, lineage_count u8, then
 * {history_id [16], first_seq u64} per entry, oldest first.
 *
 * Every write replaces the file atomically (temp file, fsync, rename, fsync
 * of the directory). StateStore keeps an in-memory copy and serializes its
 * readers and writers internally.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server::replication {

/// Role a node plays in replication.
enum class Role : uint8_t { kPrimary, kReplica };

/// Bytes in a run id or history id.
constexpr size_t kIdSize = 16;

/// A 128-bit run id or history id.
using Id128 = std::array<uint8_t, kIdSize>;

/// One history in a node's lineage: the history id and the first sequence written under it.
struct LineageEntry {
  Id128 history_id{};
  uint64_t first_seq = 0;
};

/// Lineage entries kept; the oldest are dropped beyond this.
constexpr size_t kMaxLineageEntries = 32;

/// Longest source or handover host the state file can hold, in bytes.
constexpr size_t kMaxHostBytes = 255;

/// Name of the state file inside the WAL directory.
constexpr const char* kStateFileName = "replication.state";

struct ReplicationState {
  Role role = Role::kPrimary;
  std::string source_host;  ///< Empty = no source
  uint16_t source_port = 0;
  std::string handover_host;  ///< Non-empty = a handover is unresolved
  uint16_t handover_port = 0;
  bool sync_pending = false;
  bool discard_pending = false;
  std::vector<LineageEntry> lineage;  ///< Oldest first; empty = no history

  bool handover_pending() const { return !handover_host.empty(); }
};

/// Drop the pending handover mark.
inline void ClearHandover(ReplicationState& state) {
  state.handover_host.clear();
  state.handover_port = 0;
}

/**
 * @brief The single reader and writer of the replication state file
 */
class StateStore {
 public:
  /**
   * @brief Load the state file from a WAL directory
   *
   * A missing file is not an error: exists() is false and Get() returns a
   * default state. A file with a bad magic, unknown version, bad CRC or a
   * body that does not parse fails with kReplicationStateCorrupt.
   */
  static utils::Expected<StateStore, utils::Error> Open(const std::string& wal_dir);

  /**
   * @brief Load for a `--standby` start and persist the result
   *
   * The node becomes a replica with no source, no pending handover and no
   * pending discard. A readable file keeps its lineage and sync_pending; a
   * missing one starts with an empty lineage; a corrupt one is overwritten
   * with an empty lineage and sync_pending set, since its data can no longer
   * be tied to a history.
   */
  static utils::Expected<StateStore, utils::Error> OpenStandby(const std::string& wal_dir);

  StateStore(StateStore&&) noexcept;
  StateStore& operator=(StateStore&&) noexcept;
  StateStore(const StateStore&) = delete;
  StateStore& operator=(const StateStore&) = delete;
  ~StateStore();

  /// True once the file exists on disk.
  bool exists() const;

  /**
   * @brief Keep later changes in memory only, until PersistFromNow()
   *
   * For a node that cannot be observed by a replica (no listener, no file
   * yet): its state is real but writing it would leave a file behind on a
   * server that never takes part in replication. Call only while !exists().
   */
  void HoldInMemory();

  /// Make the next Update() write the file, and every one after it.
  void PersistFromNow();

  /// False while changes are held in memory by HoldInMemory().
  bool persistent() const;

  /// Copy of the current state.
  ReplicationState Get() const;

  /**
   * @brief Apply a change and persist it before returning
   *
   * While held in memory (see HoldInMemory()) the change is validated and
   * applied to memory only.
   *
   * The lineage is trimmed to its newest kMaxLineageEntries entries. A host
   * longer than 255 bytes, or a lineage with a zero or decreasing first_seq,
   * fails with kInvalidArgument and changes nothing. A write failure before
   * the rename changes nothing; a failed directory fsync after it returns an
   * error with memory already matching the replaced file.
   */
  utils::Expected<void, utils::Error> Update(const std::function<void(ReplicationState&)>& mutate);

 private:
  struct Impl;
  explicit StateStore(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace nvecd::server::replication
