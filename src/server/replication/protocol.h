/**
 * @file protocol.h
 * @brief Replication stream v1: frame layout, payload structs and their codec
 *
 * A frame is `[type u8][length u32][crc32 u32][payload]`, little-endian, with
 * the CRC (the WAL's CRC32) over the payload only. Payload layouts per type
 * are fixed by stream version 1; RECORDS carries WAL records exactly as they
 * sit on disk. Type 5 is unassigned.
 *
 * Decoders take one payload and reject anything short, oversized or out of
 * range with kReplicationProtocolError. A HELLO of this protocol version with
 * trailing bytes is rejected; trailing bytes of a HELLO from a newer version
 * are ignored, which is how later versions may extend it.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "server/replication/state_file.h"
#include "storage/wal.h"
#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::server::replication {

constexpr uint16_t kProtocolVersion = 1;

/// type(1) + length(4) + crc32(4).
constexpr size_t kFrameHeaderSize = 9;

/// Largest payload a frame may declare: one maximal WAL record always fits.
constexpr uint32_t kMaxFramePayload = storage::kMaxWalRecordBodySize + 65536U;

/// Bytes of snapshot data per SNAPSHOT_CHUNK, and the size a RECORDS frame is cut at.
constexpr size_t kStreamChunkBytes = 1024U * 1024U;

enum class FrameType : uint8_t {
  kHello = 1,
  kContinue = 2,
  kFullSync = 3,
  kRefuse = 4,
  kSnapshotChunk = 6,
  kSnapshotEnd = 7,
  kRecords = 8,
  kHeartbeat = 9,
  kAck = 10,
  kPromote = 11,
  kPromoted = 12,
  kReject = 13,
};

/// Whether @p type is a FrameType value; 0, 5 and anything past kReject are not.
constexpr bool IsAssignedFrameType(uint8_t type) {
  return type != 0 && type != 5 && type <= static_cast<uint8_t>(FrameType::kReject);
}

/// HELLO flag bits.
constexpr uint8_t kHelloFlagDiscard = 0x01;
constexpr uint8_t kHelloFlagHasLocalData = 0x02;
constexpr uint8_t kHelloFlagProbe = 0x04;

enum class RefuseCode : uint8_t {
  kMalformed = 1,
  kAuth = 2,
  kSelf = 3,
  kNotPrimary = 4,
  kVersion = 5,
  kDimension = 6,
  kDiverged = 7,
  kUnknownHistory = 8,
  kBusy = 9,
  kAcl = 10,       ///< The primary's network.allow_cidrs does not admit this replica
  kCapacity = 11,  ///< The primary's replication listener is at its connection limit
};

enum class RejectCode : uint8_t {
  kNotFollowing = 1,
  kPositionMismatch = 2,
  kLoading = 3,
  kDurabilityFailed = 4,
  kWindowExceeded = 5,
};

/// Name of a refusal (`malformed`, `unknown_history`, ...), as link states, errors and logs show it; never encoded.
const char* RefuseCodeName(RefuseCode code);

/// Name of a PROMOTE rejection (`not_following`, `loading`, ...); `unknown` for an unassigned code; never encoded.
const char* RejectCodeName(uint8_t code);

/// HELLO (replica -> primary): everything a replica tells the primary about itself.
struct HelloFields {
  uint16_t proto = kProtocolVersion;
  Id128 run_id{};
  uint8_t flags = 0;  ///< kHelloFlag* bits
  uint16_t wal_ver_min = 0;
  uint16_t wal_ver_max = 0;
  uint16_t snap_ver_min = 0;
  uint16_t snap_ver_max = 0;
  uint64_t applied_seq = 0;
  std::vector<LineageEntry> lineage;  ///< Oldest first; empty = no history
  uint64_t events_fingerprint = 0;
  uint32_t dimension = 0;    ///< 0 = not yet fixed
  uint16_t listen_port = 0;  ///< 0 = no listener
  std::string node_version;  ///< At most 255 bytes
  std::string password;      ///< At most 65535 bytes
};

/// CONTINUE (primary -> replica).
struct ContinueFrame {
  uint16_t proto = kProtocolVersion;
  Id128 run_id{};
  uint64_t start_seq = 0;
  uint64_t durable_seq = 0;
  std::vector<LineageEntry> lineage;
  uint64_t events_fingerprint = 0;
};

/// FULLSYNC (primary -> replica): the CONTINUE fields, then the snapshot being sent.
struct FullSyncFrame {
  ContinueFrame header;  ///< start_seq = checkpoint_seq + 1
  uint64_t checkpoint_seq = 0;
  uint64_t snapshot_size = 0;
};

struct RefuseFrame {
  RefuseCode code = RefuseCode::kMalformed;
  std::string detail;  ///< `host:port` of the primary for kNotPrimary
};

struct SnapshotChunkFrame {
  uint64_t offset = 0;
  std::vector<uint8_t> data;  ///< At most kStreamChunkBytes
};

struct SnapshotEndFrame {
  uint64_t total = 0;
};

struct RecordsFrame {
  uint64_t first_seq = 0;
  uint32_t count = 0;
  std::vector<uint8_t> raw;  ///< `count` WAL records as stored on disk
};

struct HeartbeatFrame {
  uint64_t durable_seq = 0;
  uint64_t send_time_us = 0;
};

struct AckFrame {
  uint64_t applied_seq = 0;
  uint64_t echo_time_us = 0;  ///< send_time_us of the latest HEARTBEAT
};

struct PromoteFrame {
  uint64_t final_seq = 0;
  Id128 history_id{};
  uint32_t window_ms = 0;
};

struct PromotedFrame {
  Id128 new_history_id{};
  uint64_t first_seq = 0;
};

struct RejectFrame {
  RejectCode code = RejectCode::kNotFollowing;
  uint64_t applied_seq = 0;
};

/// Frame header as read off the stream.
struct FrameHeader {
  FrameType type = FrameType::kHello;
  uint32_t length = 0;
  uint32_t crc32 = 0;
};

/**
 * @brief Parse the kFrameHeaderSize bytes at `data`
 *
 * Fails on an unknown type or a length above kMaxFramePayload, so the caller
 * never reads the payload of a frame it must drop.
 */
utils::Expected<FrameHeader, utils::Error> DecodeFrameHeader(const uint8_t* data);

/// Check a payload against its header's length and CRC.
utils::Expected<void, utils::Error> VerifyPayload(const FrameHeader& header, const uint8_t* payload, size_t size);

/// Whole frames (header and payload), ready to write to the socket.
std::vector<uint8_t> EncodeFrame(const HelloFields& frame);
std::vector<uint8_t> EncodeFrame(const ContinueFrame& frame);
std::vector<uint8_t> EncodeFrame(const FullSyncFrame& frame);
std::vector<uint8_t> EncodeFrame(const RefuseFrame& frame);
std::vector<uint8_t> EncodeFrame(const SnapshotChunkFrame& frame);
std::vector<uint8_t> EncodeFrame(const SnapshotEndFrame& frame);
std::vector<uint8_t> EncodeFrame(const RecordsFrame& frame);
std::vector<uint8_t> EncodeFrame(const HeartbeatFrame& frame);
std::vector<uint8_t> EncodeFrame(const AckFrame& frame);
std::vector<uint8_t> EncodeFrame(const PromoteFrame& frame);
std::vector<uint8_t> EncodeFrame(const PromotedFrame& frame);
std::vector<uint8_t> EncodeFrame(const RejectFrame& frame);

/// The REFUSE frame the replication listener sends at accept: `acl` for an address denial, `capacity` otherwise.
RefuseFrame AcceptRefusalFrame(const utils::Error& refusal);

/// Payload decoders; `data` and `size` are the payload only.
utils::Expected<HelloFields, utils::Error> DecodeHello(const uint8_t* data, size_t size);
utils::Expected<ContinueFrame, utils::Error> DecodeContinue(const uint8_t* data, size_t size);
utils::Expected<FullSyncFrame, utils::Error> DecodeFullSync(const uint8_t* data, size_t size);
utils::Expected<RefuseFrame, utils::Error> DecodeRefuse(const uint8_t* data, size_t size);
utils::Expected<SnapshotChunkFrame, utils::Error> DecodeSnapshotChunk(const uint8_t* data, size_t size);
utils::Expected<SnapshotEndFrame, utils::Error> DecodeSnapshotEnd(const uint8_t* data, size_t size);
utils::Expected<RecordsFrame, utils::Error> DecodeRecords(const uint8_t* data, size_t size);
utils::Expected<HeartbeatFrame, utils::Error> DecodeHeartbeat(const uint8_t* data, size_t size);
utils::Expected<AckFrame, utils::Error> DecodeAck(const uint8_t* data, size_t size);
utils::Expected<PromoteFrame, utils::Error> DecodePromote(const uint8_t* data, size_t size);
utils::Expected<PromotedFrame, utils::Error> DecodePromoted(const uint8_t* data, size_t size);
utils::Expected<RejectFrame, utils::Error> DecodeReject(const uint8_t* data, size_t size);

/// A fresh random 128-bit id (run ids and history ids).
Id128 RandomId128();

/// 32 lowercase hex digits.
std::string IdToHex(const Id128& id);

}  // namespace nvecd::server::replication
