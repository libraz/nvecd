/**
 * @file wal_codec_test.cpp
 * @brief Round-trip and bounds tests for the WAL command codec
 */

#include "server/wal_codec.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "server/command_parser.h"
#include "storage/wal.h"
#include "storage/wal_checkpoint.h"

namespace nvecd::server {
namespace {

using events::EventType;
using storage::WalOpType;
using storage::WalRecord;

/// Build a WalRecord from an encoded command, mirroring what Append/Replay carry.
WalRecord MakeRecord(const Command& cmd) {
  WalRecord record;
  record.op = WalOpForCommand(cmd);
  auto payload = EncodeCommand(cmd);
  record.payload.assign(payload.begin(), payload.end());
  return record;
}

TEST(WalCodecTest, EventAddRoundTrip) {
  Command cmd;
  cmd.type = CommandType::kEvent;
  cmd.event_type = EventType::ADD;
  cmd.ctx = "session-42";
  cmd.id = "item-7";
  cmd.score = 5;
  cmd.timestamp = 1719400000ULL;

  EXPECT_EQ(WalOpForCommand(cmd), WalOpType::kEventAdd);

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->type, CommandType::kEvent);
  EXPECT_EQ(decoded->event_type, EventType::ADD);
  EXPECT_EQ(decoded->ctx, "session-42");
  EXPECT_EQ(decoded->id, "item-7");
  EXPECT_EQ(decoded->score, 5);
  ASSERT_TRUE(decoded->timestamp.has_value());
  EXPECT_EQ(decoded->timestamp.value(), 1719400000ULL);
}

TEST(WalCodecTest, EventPayloadUsesStableLittleEndianWireFixture) {
  Command cmd;
  cmd.type = CommandType::kEvent;
  cmd.event_type = EventType::ADD;
  cmd.ctx = "c";
  cmd.id = "i";
  cmd.score = -1;
  cmd.timestamp = 1ULL;

  // event_type:u8, ctx:string, id:string, score:i32, timestamp:u64. This
  // fixed fixture protects the durable payload format from accidental native-
  // endian or field-order changes that a round-trip test alone cannot catch.
  const std::vector<uint8_t> expected = {0x00,                                             // ADD
                                         0x01, 0x00, 0x00, 0x00,                           // ctx length
                                         'c',  0x01, 0x00, 0x00, 0x00,                     // id length
                                         'i',  0xFF, 0xFF, 0xFF, 0xFF,                     // score -1
                                         0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};  // timestamp

  EXPECT_EQ(EncodeCommand(cmd), expected);
}

TEST(WalCodecTest, EventDelMapsToDeleteOpAndNegativeScore) {
  Command cmd;
  cmd.type = CommandType::kEvent;
  cmd.event_type = EventType::DEL;
  cmd.ctx = "ctx";
  cmd.id = "id";
  cmd.score = -3;
  // No timestamp set: should decode to 0.

  EXPECT_EQ(WalOpForCommand(cmd), WalOpType::kEventDel);

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->event_type, EventType::DEL);
  EXPECT_EQ(decoded->score, -3);
  ASSERT_TRUE(decoded->timestamp.has_value());
  EXPECT_EQ(decoded->timestamp.value(), 0ULL);
}

TEST(WalCodecTest, VecsetMultiDimRoundTrip) {
  Command cmd;
  cmd.type = CommandType::kVecset;
  cmd.id = "vec-1";
  cmd.vector = {0.0F, -1.5F, 3.14159F, 1e9F, -2.71828F};

  EXPECT_EQ(WalOpForCommand(cmd), WalOpType::kVecSet);

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->type, CommandType::kVecset);
  EXPECT_EQ(decoded->id, "vec-1");
  ASSERT_EQ(decoded->vector.size(), cmd.vector.size());
  for (size_t i = 0; i < cmd.vector.size(); ++i) {
    EXPECT_FLOAT_EQ(decoded->vector[i], cmd.vector[i]) << "element " << i;
  }
  EXPECT_EQ(decoded->dimension, static_cast<int>(cmd.vector.size()));
}

TEST(WalCodecTest, VecsetWithMetadataRoundTripsAsSingleRecord) {
  Command cmd;
  cmd.type = CommandType::kVecset;
  cmd.id = "vec-with-metadata";
  cmd.vector = {1.0F, 2.0F};
  cmd.metadata = vectors::Metadata{{"category", std::string("news")}, {"rank", int64_t{3}}};

  auto decoded = DecodeWalRecord(MakeRecord(cmd));

  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  ASSERT_TRUE(decoded->metadata.has_value());
  EXPECT_EQ(std::get<std::string>(decoded->metadata->at("category")), "news");
  EXPECT_EQ(std::get<int64_t>(decoded->metadata->at("rank")), 3);
}

TEST(WalCodecTest, VecsetEmptyVectorRoundTrip) {
  Command cmd;
  cmd.type = CommandType::kVecset;
  cmd.id = "empty";

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->id, "empty");
  EXPECT_TRUE(decoded->vector.empty());
}

TEST(WalCodecTest, MetasetRoundTrip) {
  Command cmd;
  cmd.type = CommandType::kMetaset;
  cmd.id = "doc-9";
  cmd.filter_expr = "status:active,type:news";

  EXPECT_EQ(WalOpForCommand(cmd), WalOpType::kMetaSet);

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->type, CommandType::kMetaset);
  EXPECT_EQ(decoded->id, "doc-9");
  EXPECT_EQ(decoded->filter_expr, "status:active,type:news");
}

TEST(WalCodecTest, MetasetEmptyFilterRoundTrip) {
  Command cmd;
  cmd.type = CommandType::kMetaset;
  cmd.id = "doc-empty";
  cmd.filter_expr = "";

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->id, "doc-empty");
  EXPECT_TRUE(decoded->filter_expr.empty());
}

TEST(WalCodecTest, TypedHttpMetadataRoundTripsWithoutFilterGrammarLoss) {
  Command cmd;
  cmd.type = CommandType::kMetaset;
  cmd.id = "doc:with,delimiters";
  cmd.metadata = vectors::Metadata{{"text", std::string("comma,value:with:colons")},
                                   {"empty", std::string("")},
                                   {"count", int64_t{9007199254740991LL}},
                                   {"ratio", 0.12345678901234566},
                                   {"published", true}};

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  ASSERT_TRUE(decoded->metadata.has_value());
  EXPECT_TRUE(decoded->filter_expr.empty());
  EXPECT_EQ(*decoded->metadata, *cmd.metadata);
}

TEST(WalCodecTest, EncodeUnsupportedCommandReturnsEmpty) {
  Command cmd;
  cmd.type = CommandType::kSim;
  cmd.id = "x";
  EXPECT_TRUE(EncodeCommand(cmd).empty());
}

TEST(WalCodecTest, TruncatedEventPayloadReturnsError) {
  Command cmd;
  cmd.type = CommandType::kEvent;
  cmd.event_type = EventType::ADD;
  cmd.ctx = "ctx";
  cmd.id = "id";
  cmd.score = 1;
  cmd.timestamp = 123ULL;

  WalRecord record = MakeRecord(cmd);
  ASSERT_FALSE(record.payload.empty());
  // Drop the trailing bytes so the timestamp field is incomplete.
  record.payload.resize(record.payload.size() - 4);

  auto decoded = DecodeWalRecord(record);
  EXPECT_FALSE(decoded.has_value());
}

TEST(WalCodecTest, TruncatedVecsetPayloadReturnsError) {
  Command cmd;
  cmd.type = CommandType::kVecset;
  cmd.id = "vec";
  cmd.vector = {1.0F, 2.0F, 3.0F};

  WalRecord record = MakeRecord(cmd);
  // Claim 3 dims but cut off mid-vector.
  record.payload.resize(record.payload.size() - 6);

  auto decoded = DecodeWalRecord(record);
  EXPECT_FALSE(decoded.has_value());
}

TEST(WalCodecTest, VecsetImpossibleDimensionIsRejectedBeforeAllocation) {
  WalRecord record;
  record.op = WalOpType::kVecSet;
  // id="x", then dimension=UINT32_MAX with no vector body. The dimension is
  // CRC-valid at the file layer but must never reach vector::reserve().
  record.payload = {1, 0, 0, 0, 'x', 0xFF, 0xFF, 0xFF, 0xFF};

  auto decoded = DecodeWalRecord(record);
  ASSERT_FALSE(decoded.has_value());
  EXPECT_EQ(decoded.error().code(), utils::ErrorCode::kStorageCorrupted);
}

TEST(WalCodecTest, EmptyPayloadStringLengthReturnsError) {
  WalRecord record;
  record.op = WalOpType::kMetaSet;
  // No bytes at all: cannot even read the id length prefix.
  auto decoded = DecodeWalRecord(record);
  EXPECT_FALSE(decoded.has_value());
}

TEST(WalCheckpointTest, SidecarRoundTrip) {
  namespace fs = std::filesystem;
  const fs::path test_dir =
      fs::temp_directory_path() / ("nvecd_wal_checkpoint_roundtrip_" + std::to_string(::getpid()));
  fs::remove_all(test_dir);
  fs::create_directories(test_dir);
  fs::permissions(test_dir, fs::perms::owner_all, fs::perm_options::replace);
  const std::string snapshot_path = (test_dir / "snapshot.bin").string();
  {
    std::ofstream snapshot(snapshot_path, std::ios::binary);
    snapshot << "bound snapshot contents";
  }
  const uint64_t sequence = 0xA1B2C3D4E5F6ULL;

  auto write_result = storage::WriteWalCheckpoint(snapshot_path, sequence);
  ASSERT_TRUE(write_result.has_value()) << write_result.error().to_string();

  auto checkpoint = storage::ReadWalCheckpoint(snapshot_path);
  ASSERT_TRUE(checkpoint.has_value()) << checkpoint.error().message();
  EXPECT_EQ(*checkpoint, sequence);

  struct stat info {};
  const std::string sidecar_path = snapshot_path + storage::kWalCheckpointSuffix;
  ASSERT_EQ(::stat(sidecar_path.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & (S_IRWXG | S_IRWXO), 0);

  ::unlink(sidecar_path.c_str());
  EXPECT_FALSE(storage::ReadWalCheckpoint(snapshot_path).has_value());
  fs::remove_all(test_dir);
}

TEST(WalCheckpointTest, DoesNotFollowLegacyTemporaryFileSymlink) {
  namespace fs = std::filesystem;
  const fs::path test_dir = fs::temp_directory_path() / ("nvecd_wal_checkpoint_test_" + std::to_string(::getpid()));
  fs::remove_all(test_dir);
  fs::create_directories(test_dir);
  fs::permissions(test_dir, fs::perms::owner_all, fs::perm_options::replace);

  const std::string snapshot_path = (test_dir / "snapshot.dmp").string();
  {
    std::ofstream snapshot_file(snapshot_path);
    snapshot_file << "snapshot";
  }
  const fs::path victim = test_dir / "victim.txt";
  {
    std::ofstream victim_file(victim);
    victim_file << "do not overwrite";
  }

  const fs::path legacy_temporary_file = snapshot_path + ".tmp";
  std::error_code error;
  fs::create_symlink(victim, legacy_temporary_file, error);
  ASSERT_FALSE(error) << error.message();

  auto result = storage::WriteWalCheckpoint(snapshot_path, 42);
  ASSERT_TRUE(result.has_value()) << result.error().to_string();

  std::ifstream victim_file(victim);
  std::string victim_contents;
  std::getline(victim_file, victim_contents);
  EXPECT_EQ(victim_contents, "do not overwrite");

  fs::remove_all(test_dir);
}

TEST(WalCheckpointTest, RejectsMalformedUnboundAndUnsafeFrames) {
  namespace fs = std::filesystem;
  const fs::path test_dir = fs::temp_directory_path() / ("nvecd_wal_checkpoint_invalid_" + std::to_string(::getpid()));
  fs::remove_all(test_dir);
  fs::create_directories(test_dir);
  fs::permissions(test_dir, fs::perms::owner_all, fs::perm_options::replace);
  const fs::path snapshot = test_dir / "snapshot.nvec";
  {
    std::ofstream output(snapshot, std::ios::binary);
    output << "snapshot generation one";
  }
  const fs::path sidecar = snapshot.string() + storage::kWalCheckpointSuffix;

  ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot.string(), 7).has_value());
  fs::resize_file(sidecar, 8);
  EXPECT_FALSE(storage::ReadWalCheckpoint(snapshot.string()).has_value());

  ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot.string(), 7).has_value());
  {
    std::ofstream output(sidecar, std::ios::binary | std::ios::app);
    output.put('\0');
  }
  EXPECT_FALSE(storage::ReadWalCheckpoint(snapshot.string()).has_value());

  ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot.string(), 7).has_value());
  {
    std::array<uint8_t, 32> frame{};
    std::ifstream input(sidecar, std::ios::binary);
    input.read(reinterpret_cast<char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
    ASSERT_TRUE(input.good());
    std::fill(frame.begin() + 8, frame.begin() + 16, 0xFF);
    const uint32_t crc = static_cast<uint32_t>(crc32(0L, frame.data(), 28));
    for (size_t i = 0; i < sizeof(crc); ++i) {
      frame[28 + i] = static_cast<uint8_t>((crc >> (8 * i)) & 0xFFU);
    }
    std::ofstream output(sidecar, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
  }
  EXPECT_FALSE(storage::ReadWalCheckpoint(snapshot.string()).has_value());

  ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot.string(), 7).has_value());
  {
    std::fstream frame(sidecar, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(frame.is_open());
    frame.seekp(0);
    frame.put('\0');  // break magic and frame CRC
  }
  EXPECT_FALSE(storage::ReadWalCheckpoint(snapshot.string()).has_value());

  ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot.string(), 7).has_value());
  {
    std::ofstream output(snapshot, std::ios::binary | std::ios::trunc);
    output << "snapshot generation two";
  }
  EXPECT_FALSE(storage::ReadWalCheckpoint(snapshot.string()).has_value());

  EXPECT_FALSE(storage::WriteWalCheckpoint(snapshot.string(), std::numeric_limits<uint64_t>::max()).has_value());

  ASSERT_TRUE(storage::WriteWalCheckpoint(snapshot.string(), 7).has_value());
  const fs::path target = test_dir / "sidecar-target";
  fs::rename(sidecar, target);
  fs::create_symlink(target, sidecar);
  EXPECT_FALSE(storage::ReadWalCheckpoint(snapshot.string()).has_value());

  const fs::path snapshot_symlink = test_dir / "snapshot-link.nvec";
  fs::create_symlink(snapshot, snapshot_symlink);
  EXPECT_FALSE(storage::WriteWalCheckpoint(snapshot_symlink.string(), 7).has_value());
  fs::remove_all(test_dir);
}

TEST(WalCodecTest, OnlyOmittableVectorSubjectsCountAsAnIntendedReplayGap) {
  // `include_vectors: false` omits VECSET payloads, so only VECDEL can name a
  // vector nothing will ever restore; metadata belongs to the item and applies.
  EXPECT_TRUE(IsIntendedReplayGap(WalOpType::kVecDel, utils::ErrorCode::kVectorNotFound));
  EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kMetaSet, utils::ErrorCode::kVectorNotFound));

  // Everything else stays fail-closed even for the same error.
  EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kVecSet, utils::ErrorCode::kVectorNotFound));
  EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kEventAdd, utils::ErrorCode::kVectorNotFound));
  EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kEventDel, utils::ErrorCode::kVectorNotFound));
  EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kMetaDel, utils::ErrorCode::kVectorNotFound));
  EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kCoOccurrenceMaintenance, utils::ErrorCode::kVectorNotFound));
  EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kItemDel, utils::ErrorCode::kVectorNotFound));
}

TEST(WalCodecTest, DamageIsNeverAnIntendedReplayGap) {
  // A gap is defined by a missing vector and nothing else. Anything that says
  // the log does not describe what the server wrote must still stop recovery.
  for (const auto code : {utils::ErrorCode::kStorageCorrupted, utils::ErrorCode::kWalCorrupted,
                          utils::ErrorCode::kWalCRCMismatch, utils::ErrorCode::kStorageInvalidFormat,
                          utils::ErrorCode::kInvalidArgument, utils::ErrorCode::kInternalError}) {
    EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kVecDel, code));
    EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kMetaSet, code));
  }
}

TEST(WalCodecTest, ItemdelRoundTrips) {
  Command cmd;
  cmd.type = CommandType::kItemdel;
  cmd.id = "thread-9";

  EXPECT_EQ(WalOpForCommand(cmd), WalOpType::kItemDel);
  EXPECT_EQ(static_cast<uint8_t>(WalOpType::kItemDel), 8U);
  const auto record = MakeRecord(cmd);
  // str id: u32 length (little-endian) followed by the bytes.
  EXPECT_EQ(record.payload, (std::vector<uint8_t>{8, 0, 0, 0, 't', 'h', 'r', 'e', 'a', 'd', '-', '9'}));

  auto decoded = DecodeWalRecord(record);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->type, CommandType::kItemdel);
  EXPECT_EQ(decoded->id, "thread-9");

  auto truncated = record;
  truncated.payload.resize(6);
  EXPECT_FALSE(DecodeWalRecord(truncated).has_value());

  auto trailing = record;
  trailing.payload.push_back(0);
  auto rejected = DecodeWalRecord(trailing);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(rejected.error().code(), utils::ErrorCode::kStorageCorrupted);
}

/// Decode @p cmd's record with one extra byte appended and expect the trailing-bytes rejection for @p op.
void ExpectTrailingByteRejected(const Command& cmd, const std::string& op) {
  auto record = MakeRecord(cmd);
  ASSERT_TRUE(DecodeWalRecord(record).has_value()) << op;
  record.payload.push_back(0);
  auto rejected = DecodeWalRecord(record);
  ASSERT_FALSE(rejected.has_value()) << op;
  EXPECT_EQ(rejected.error().code(), utils::ErrorCode::kStorageCorrupted) << op;
  EXPECT_EQ(rejected.error().message(), op + " payload has trailing bytes");
}

TEST(WalCodecTest, VecdelRejectsTrailingBytes) {
  Command cmd;
  cmd.type = CommandType::kVecdel;
  cmd.id = "vec-1";
  ExpectTrailingByteRejected(cmd, "VECDEL");
}

TEST(WalCodecTest, EventRejectsTrailingBytes) {
  Command cmd;
  cmd.type = CommandType::kEvent;
  cmd.event_type = EventType::ADD;
  cmd.ctx = "session-42";
  cmd.id = "item-7";
  cmd.score = 5;
  cmd.timestamp = 1719400000ULL;
  ExpectTrailingByteRejected(cmd, "EVENT");
}

TEST(WalCodecTest, VecsetRejectsBytesAfterMetadata) {
  Command cmd;
  cmd.type = CommandType::kVecset;
  cmd.id = "vec-with-metadata";
  cmd.vector = {1.0F, 2.0F};
  cmd.metadata = vectors::Metadata{{"category", std::string("news")}};
  ExpectTrailingByteRejected(cmd, "VECSET");
}

TEST(WalCodecTest, MetasetRejectsTrailingBytesAfterEitherTail) {
  Command typed;
  typed.type = CommandType::kMetaset;
  typed.id = "doc-typed";
  typed.metadata = vectors::Metadata{{"status", std::string("active")}};
  ExpectTrailingByteRejected(typed, "METASET");

  Command legacy;
  legacy.type = CommandType::kMetaset;
  legacy.id = "doc-legacy";
  legacy.filter_expr = "status:active";
  ExpectTrailingByteRejected(legacy, "METASET");
}

TEST(WalCodecTest, ItemdelIsNeverAnIntendedReplayGap) {
  for (const auto code :
       {utils::ErrorCode::kVectorNotFound, utils::ErrorCode::kNotFound, utils::ErrorCode::kInvalidArgument,
        utils::ErrorCode::kCommandInvalidArgument, utils::ErrorCode::kCommandParseError,
        utils::ErrorCode::kEventItemDeleted, utils::ErrorCode::kEventStoreError, utils::ErrorCode::kStorageCorrupted,
        utils::ErrorCode::kInternalError}) {
    EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kItemDel, code)) << static_cast<int>(code);
  }
}

TEST(WalCodecTest, CtxdelRoundTrips) {
  Command cmd;
  cmd.type = CommandType::kCtxdel;
  cmd.ctx = "user-42";

  EXPECT_EQ(WalOpForCommand(cmd), WalOpType::kCtxDel);
  EXPECT_EQ(static_cast<uint8_t>(WalOpType::kCtxDel), 9);

  // str ctx: u32 length, then the bytes.
  const std::vector<uint8_t> expected = {0x07, 0x00, 0x00, 0x00, 'u', 's', 'e', 'r', '-', '4', '2'};
  EXPECT_EQ(EncodeCommand(cmd), expected);

  auto decoded = DecodeWalRecord(MakeRecord(cmd));
  ASSERT_TRUE(decoded.has_value()) << decoded.error().to_string();
  EXPECT_EQ(decoded->type, CommandType::kCtxdel);
  EXPECT_EQ(decoded->ctx, "user-42");
  EXPECT_TRUE(decoded->id.empty());
}

TEST(WalCodecTest, CtxdelRejectsTruncationAndTrailingBytes) {
  Command cmd;
  cmd.type = CommandType::kCtxdel;
  cmd.ctx = "user-42";
  ExpectTrailingByteRejected(cmd, "CTXDEL");

  auto record = MakeRecord(cmd);
  record.payload.pop_back();
  auto truncated = DecodeWalRecord(record);
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(truncated.error().code(), utils::ErrorCode::kStorageCorrupted);
}

TEST(WalCodecTest, CtxdelIsNeverAnIntendedReplayGap) {
  for (const auto code :
       {utils::ErrorCode::kVectorNotFound, utils::ErrorCode::kNotFound, utils::ErrorCode::kInvalidArgument,
        utils::ErrorCode::kCommandInvalidArgument, utils::ErrorCode::kCommandParseError,
        utils::ErrorCode::kEventItemDeleted, utils::ErrorCode::kEventStoreError, utils::ErrorCode::kStorageCorrupted,
        utils::ErrorCode::kInternalError}) {
    EXPECT_FALSE(IsIntendedReplayGap(WalOpType::kCtxDel, code)) << static_cast<int>(code);
  }
}

TEST(WalCodecTest, MaintenanceRecordIsLittleEndianAndNeverAsksForAPrune) {
  const auto payload = EncodeMaintenance(0.5, 0x0102030405060708ULL);
  ASSERT_EQ(kMaintenancePayloadSize, 17U);
  ASSERT_EQ(payload.size(), kMaintenancePayloadSize);
  // 0.5 is 0x3FE0000000000000: the high bytes sit at the end of the f64.
  EXPECT_EQ(payload[6], 0xE0);
  EXPECT_EQ(payload[7], 0x3F);
  EXPECT_EQ(payload[8], 0);
  const std::vector<uint8_t> time_bytes(payload.begin() + 9, payload.end());
  EXPECT_EQ(time_bytes, (std::vector<uint8_t>{0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01}));
}

TEST(WalCodecTest, MaintenanceDecodesBothPayloadSizes) {
  // The frame timestamp is a different second from the payload's, so the test shows which one is read.
  constexpr uint64_t kFrameTimestampUs = 1'700'000'123'999'999ULL;

  auto current = DecodeMaintenance(EncodeMaintenance(0.25, 1'800'000'000ULL), kFrameTimestampUs);
  ASSERT_TRUE(current.has_value()) << current.error().to_string();
  EXPECT_EQ(current->alpha, 0.25);
  EXPECT_FALSE(current->prune);
  EXPECT_EQ(current->decay_time_sec, 1'800'000'000ULL);

  // f64 alpha, u8 prune: the decay time comes from the record frame, in whole seconds.
  ASSERT_EQ(kLegacyMaintenancePayloadSize, 9U);
  auto legacy_payload = EncodeMaintenance(0.25, 0);
  legacy_payload.resize(kLegacyMaintenancePayloadSize);
  legacy_payload[8] = 1;
  auto legacy = DecodeMaintenance(legacy_payload, kFrameTimestampUs);
  ASSERT_TRUE(legacy.has_value()) << legacy.error().to_string();
  EXPECT_EQ(legacy->alpha, 0.25);
  EXPECT_TRUE(legacy->prune);
  EXPECT_EQ(legacy->decay_time_sec, 1'700'000'123ULL);

  // A current payload may still carry the prune flag an older writer set.
  auto pruning_payload = EncodeMaintenance(0.25, 1'800'000'000ULL);
  pruning_payload[8] = 1;
  auto pruning = DecodeMaintenance(pruning_payload, kFrameTimestampUs);
  ASSERT_TRUE(pruning.has_value());
  EXPECT_TRUE(pruning->prune);
  EXPECT_EQ(pruning->decay_time_sec, 1'800'000'000ULL);
}

TEST(WalCodecTest, MaintenanceRecordRejectsMalformedPayloads) {
  const auto payload = EncodeMaintenance(0.5, 1'800'000'000ULL);
  auto bad_flag = payload;
  bad_flag[8] = 2;
  EXPECT_EQ(DecodeMaintenance(bad_flag, 0).error().code(), utils::ErrorCode::kWalCorrupted);

  // Every size other than the two layouts, including one byte either side of each.
  for (const size_t size : {size_t{0}, size_t{8}, size_t{10}, size_t{16}, size_t{18}}) {
    auto resized = payload;
    resized.resize(size);
    EXPECT_EQ(DecodeMaintenance(resized, 0).error().code(), utils::ErrorCode::kWalCorrupted) << size;
  }

  EXPECT_EQ(DecodeMaintenance(EncodeMaintenance(2.0, 1), 0).error().code(), utils::ErrorCode::kWalCorrupted);
}

}  // namespace
}  // namespace nvecd::server
