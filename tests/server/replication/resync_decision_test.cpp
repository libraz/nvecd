/**
 * @file resync_decision_test.cpp
 * @brief DecideResync: one test per decision step, lineage ranges and pairwise tables
 *
 * The decision order is malformed, auth, self, not-primary, busy, version,
 * dimension, then the lineage checks (known history in range, known history out
 * of range, unknown or no history). Expectations are derived from that order,
 * not from the implementation.
 */

#include "server/replication/resync_decision.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "server/replication/protocol.h"
#include "server/replication/state_file.h"

namespace nvecd::server::replication {
namespace {

using Id = std::array<uint8_t, 16>;
using Kind = ResyncDecision::Kind;

Id MakeId(uint8_t base) {
  Id id{};
  for (size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<uint8_t>(base + i);
  }
  return id;
}

const Id kOld = MakeId(0x10);
const Id kAncestor = MakeId(0x20);
const Id kTip = MakeId(0x30);
const Id kUnknown = MakeId(0x90);
const Id kLocalRun = MakeId(0xA0);
const Id kReplicaRun = MakeId(0xB0);

constexpr const char* kOwnSource = "10.0.0.9:11019";

// Local lineage: kOld [50,150], kAncestor [150,250], kTip [250,durable].
constexpr uint64_t kOldFirst = 51;
constexpr uint64_t kAncestorFirst = 151;
constexpr uint64_t kTipFirst = 251;

ResyncLocal BaseLocal() {
  ResyncLocal local;
  local.run_id = kLocalRun;
  local.is_primary = true;
  local.role_change = false;
  local.own_source = kOwnSource;
  local.password = "secret";
  local.lineage = {LineageEntry{kOld, kOldFirst}, LineageEntry{kAncestor, kAncestorFirst},
                   LineageEntry{kTip, kTipFirst}};
  local.current_seq = 300;
  local.durable_seq = 300;
  local.protocol_version = 1;
  local.wal_version = 1;
  local.snapshot_version = 3;
  local.dimension = 384;
  local.is_retained = [](uint64_t) { return true; };
  return local;
}

HelloFields BaseHello() {
  HelloFields h;
  h.proto = 1;
  h.run_id = kReplicaRun;
  h.flags = 0;
  h.wal_ver_min = 1;
  h.wal_ver_max = 1;
  h.snap_ver_min = 1;
  h.snap_ver_max = 3;
  h.applied_seq = 275;
  h.lineage = {LineageEntry{kOld, kOldFirst}, LineageEntry{kAncestor, kAncestorFirst}, LineageEntry{kTip, kTipFirst}};
  h.dimension = 384;
  h.password = "secret";
  return h;
}

ResyncDecision Decide(const HelloFields& hello, const ResyncLocal& local) {
  return DecideResync(utils::Expected<HelloFields, utils::Error>(hello), local);
}

void ExpectContinue(const ResyncDecision& d, uint64_t start_seq) {
  EXPECT_EQ(d.kind, Kind::kContinue);
  EXPECT_EQ(d.start_seq, start_seq);
}

void ExpectFullSync(const ResyncDecision& d) {
  EXPECT_EQ(d.kind, Kind::kFullSync);
}

void ExpectRefuse(const ResyncDecision& d, RefuseCode code, const std::string& detail = "") {
  ASSERT_EQ(d.kind, Kind::kRefuse);
  EXPECT_STREQ(RefuseCodeName(d.refuse), RefuseCodeName(code));
  EXPECT_EQ(d.detail, detail);
}

// ---------------------------------------------------------------------------
// One test per decision step
// ---------------------------------------------------------------------------

TEST(ResyncDecisionTest, BaselineContinuesFromReplicaPosition) {
  const auto d = Decide(BaseHello(), BaseLocal());
  ExpectContinue(d, 276);
}

TEST(ResyncDecisionTest, Step1MalformedHelloIsRefusedAsMalformed) {
  const utils::Expected<HelloFields, utils::Error> bad =
      utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kReplicationProtocolError, "bad hello"));
  ExpectRefuse(DecideResync(bad, BaseLocal()), RefuseCode::kMalformed);

  // Malformed wins over every local condition that would refuse a valid HELLO.
  ResyncLocal local = BaseLocal();
  local.is_primary = false;
  local.role_change = true;
  local.password = "other";
  local.dimension = 1;
  ExpectRefuse(DecideResync(bad, local), RefuseCode::kMalformed);
}

TEST(ResyncDecisionTest, Step2AuthWinsOverEveryLaterStep) {
  HelloFields hello = BaseHello();
  hello.password = "wrong";
  ExpectRefuse(Decide(hello, BaseLocal()), RefuseCode::kAuth);

  // Self, not-primary, busy, version, dimension and diverged all apply too.
  ResyncLocal local = BaseLocal();
  local.run_id = hello.run_id;
  local.is_primary = false;
  local.role_change = true;
  local.wal_version = 7;
  local.dimension = 3;
  hello.applied_seq = 301;
  ExpectRefuse(Decide(hello, local), RefuseCode::kAuth);
}

TEST(ResyncDecisionTest, Step2PasswordRules) {
  struct Case {
    const char* name;
    std::string local;
    std::string replica;
    bool accepted;
  };
  const std::vector<Case> cases = {
      {"both empty", "", "", true},
      {"empty local skips the check", "", "anything", true},
      {"non-empty local, empty replica", "secret", "", false},
      {"different", "secret", "Secret", false},
      {"longer replica", "secret", "secrets", false},
      {"shorter replica", "secret", "secre", false},
      {"equal", "secret", "secret", true},
      {"embedded NUL differs", std::string("a\0b", 3), std::string("a\0c", 3), false},
      {"embedded NUL equal", std::string("a\0b", 3), std::string("a\0b", 3), true},
      {"non-ASCII bytes equal", "\xc3\xa9\xff", "\xc3\xa9\xff", true},
      {"non-ASCII bytes differ", "\xc3\xa9\xff", "\xc3\xa9\xfe", false},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    ResyncLocal local = BaseLocal();
    local.password = c.local;
    HelloFields hello = BaseHello();
    hello.password = c.replica;
    const auto d = Decide(hello, local);
    if (c.accepted) {
      ExpectContinue(d, 276);
    } else {
      ExpectRefuse(d, RefuseCode::kAuth);
    }
  }
}

TEST(ResyncDecisionTest, Step3SelfWinsOverEveryLaterStep) {
  ResyncLocal local = BaseLocal();
  HelloFields hello = BaseHello();
  hello.run_id = local.run_id;
  ExpectRefuse(Decide(hello, local), RefuseCode::kSelf);

  local.is_primary = false;
  local.role_change = true;
  local.wal_version = 7;
  local.dimension = 3;
  hello.applied_seq = 301;
  ExpectRefuse(Decide(hello, local), RefuseCode::kSelf);
}

TEST(ResyncDecisionTest, Step4NotPrimaryCarriesOwnSource) {
  ResyncLocal local = BaseLocal();
  local.is_primary = false;
  ExpectRefuse(Decide(BaseHello(), local), RefuseCode::kNotPrimary, kOwnSource);

  local.role_change = true;
  local.wal_version = 7;
  local.dimension = 3;
  HelloFields hello = BaseHello();
  hello.applied_seq = 301;
  ExpectRefuse(Decide(hello, local), RefuseCode::kNotPrimary, kOwnSource);

  ResyncLocal no_source = BaseLocal();
  no_source.is_primary = false;
  no_source.own_source.clear();
  ExpectRefuse(Decide(BaseHello(), no_source), RefuseCode::kNotPrimary, "");
}

TEST(ResyncDecisionTest, Step5RoleChangeIsBusy) {
  ResyncLocal local = BaseLocal();
  local.role_change = true;
  ExpectRefuse(Decide(BaseHello(), local), RefuseCode::kBusy);

  local.wal_version = 7;
  local.dimension = 3;
  HelloFields hello = BaseHello();
  hello.applied_seq = 301;
  ExpectRefuse(Decide(hello, local), RefuseCode::kBusy);
}

TEST(ResyncDecisionTest, Step6VersionRanges) {
  struct Case {
    const char* name;
    uint16_t local_wal;
    uint16_t wal_min;
    uint16_t wal_max;
    uint16_t local_snap;
    uint16_t snap_min;
    uint16_t snap_max;
    uint16_t local_proto;
    uint16_t hello_proto;
    bool accepted;
  };
  const std::vector<Case> cases = {
      {"all inside", 3, 1, 5, 3, 1, 5, 2, 2, true},
      {"wal at min", 3, 3, 5, 3, 1, 5, 2, 2, true},
      {"wal at max", 3, 1, 3, 3, 1, 5, 2, 2, true},
      {"wal below min", 3, 4, 5, 3, 1, 5, 2, 2, false},
      {"wal above max", 3, 1, 2, 3, 1, 5, 2, 2, false},
      {"snapshot at min", 3, 1, 5, 3, 3, 5, 2, 2, true},
      {"snapshot at max", 3, 1, 5, 3, 1, 3, 2, 2, true},
      {"snapshot below min", 3, 1, 5, 3, 4, 5, 2, 2, false},
      {"snapshot above max", 3, 1, 5, 3, 1, 2, 2, 2, false},
      {"replica protocol newer", 3, 1, 5, 3, 1, 5, 2, 3, true},
      {"replica protocol older", 3, 1, 5, 3, 1, 5, 2, 1, false},
      {"both ranges outside", 3, 4, 5, 3, 4, 5, 2, 2, false},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    ResyncLocal local = BaseLocal();
    local.wal_version = c.local_wal;
    local.snapshot_version = c.local_snap;
    local.protocol_version = c.local_proto;
    HelloFields hello = BaseHello();
    hello.wal_ver_min = c.wal_min;
    hello.wal_ver_max = c.wal_max;
    hello.snap_ver_min = c.snap_min;
    hello.snap_ver_max = c.snap_max;
    hello.proto = c.hello_proto;
    const auto d = Decide(hello, local);
    if (c.accepted) {
      ExpectContinue(d, 276);
    } else {
      ExpectRefuse(d, RefuseCode::kVersion);
    }
  }
}

TEST(ResyncDecisionTest, Step6VersionWinsOverDimensionAndLineage) {
  ResyncLocal local = BaseLocal();
  local.wal_version = 9;
  local.dimension = 3;
  HelloFields hello = BaseHello();
  hello.applied_seq = 301;
  ExpectRefuse(Decide(hello, local), RefuseCode::kVersion);
}

TEST(ResyncDecisionTest, Step7DimensionRules) {
  struct Case {
    const char* name;
    uint32_t local;
    uint32_t replica;
    bool accepted;
  };
  const std::vector<Case> cases = {
      {"equal", 384, 384, true},           {"differ", 384, 128, false},         {"differ by one", 384, 385, false},
      {"local not fixed", 0, 128, true},   {"replica not fixed", 384, 0, true}, {"neither fixed", 0, 0, true},
      {"large equal", 65536, 65536, true},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    ResyncLocal local = BaseLocal();
    local.dimension = c.local;
    HelloFields hello = BaseHello();
    hello.dimension = c.replica;
    const auto d = Decide(hello, local);
    if (c.accepted) {
      ExpectContinue(d, 276);
    } else {
      ExpectRefuse(d, RefuseCode::kDimension);
    }
  }
}

TEST(ResyncDecisionTest, Step7DimensionWinsOverLineage) {
  ResyncLocal local = BaseLocal();
  local.dimension = 3;
  HelloFields hello = BaseHello();
  hello.applied_seq = 301;
  ExpectRefuse(Decide(hello, local), RefuseCode::kDimension);

  HelloFields unknown = BaseHello();
  unknown.lineage = {LineageEntry{kUnknown, 1}};
  unknown.flags = kHelloFlagHasLocalData;
  ExpectRefuse(Decide(unknown, local), RefuseCode::kDimension);
}

TEST(ResyncDecisionTest, Step8KnownHistoryInRangeContinuesWhenNextRecordRetained) {
  ResyncLocal local = BaseLocal();
  uint64_t asked = 0;
  local.is_retained = [&asked](uint64_t seq) {
    asked = seq;
    return true;
  };
  HelloFields hello = BaseHello();
  hello.applied_seq = 275;
  ExpectContinue(Decide(hello, local), 276);
  EXPECT_EQ(asked, 276U);
}

TEST(ResyncDecisionTest, Step8KnownHistoryInRangeFullSyncsWhenNextRecordGone) {
  ResyncLocal local = BaseLocal();
  uint64_t asked = 0;
  local.is_retained = [&asked](uint64_t seq) {
    asked = seq;
    return false;
  };
  HelloFields hello = BaseHello();
  hello.applied_seq = 275;
  ExpectFullSync(Decide(hello, local));
  EXPECT_EQ(asked, 276U);
}

TEST(ResyncDecisionTest, Step8PositionEqualToCurrentSequenceContinuesWithoutSegment) {
  ResyncLocal local = BaseLocal();
  local.is_retained = [](uint64_t) { return false; };
  HelloFields hello = BaseHello();
  hello.applied_seq = local.current_seq;
  ExpectContinue(Decide(hello, local), 301);
}

TEST(ResyncDecisionTest, Step8PositionJustBelowCurrentNeedsSegment) {
  ResyncLocal local = BaseLocal();
  local.is_retained = [](uint64_t) { return false; };
  HelloFields hello = BaseHello();
  hello.applied_seq = local.current_seq - 1;
  ExpectFullSync(Decide(hello, local));
}

TEST(ResyncDecisionTest, Step8TipUpperBoundIsDurableSequence) {
  ResyncLocal local = BaseLocal();
  local.current_seq = 300;
  local.durable_seq = 290;
  HelloFields hello = BaseHello();

  hello.applied_seq = 290;
  ExpectContinue(Decide(hello, local), 291);

  // Written but not yet fsynced: the replica cannot be ahead of the durable position.
  for (const uint64_t p : {uint64_t{291}, uint64_t{300}, uint64_t{301}}) {
    SCOPED_TRACE(p);
    hello.applied_seq = p;
    ExpectRefuse(Decide(hello, local), RefuseCode::kDiverged);
  }
}

TEST(ResyncDecisionTest, Step8ReplicaOnlyTailHistoryDecidesNotEarlierEntries) {
  HelloFields hello = BaseHello();
  hello.lineage = {LineageEntry{kUnknown, 1}, LineageEntry{kAncestor, kAncestorFirst}};
  hello.applied_seq = 200;
  ExpectContinue(Decide(hello, BaseLocal()), 201);

  HelloFields unknown_tail = BaseHello();
  unknown_tail.lineage = {LineageEntry{kOld, kOldFirst}, LineageEntry{kUnknown, 300}};
  unknown_tail.applied_seq = 120;
  unknown_tail.flags = kHelloFlagHasLocalData;
  ExpectRefuse(Decide(unknown_tail, BaseLocal()), RefuseCode::kUnknownHistory);
}

// ---------------------------------------------------------------------------
// Lineage ranges
// ---------------------------------------------------------------------------

TEST(ResyncDecisionTest, LineageThreeDeepRanges) {
  struct Range {
    const char* name;
    std::vector<LineageEntry> replica_lineage;
    uint64_t low;   // first_seq - 1
    uint64_t high;  // next first_seq - 1, or the durable sequence for the tip
  };
  ResyncLocal local = BaseLocal();
  local.current_seq = 300;
  local.durable_seq = 290;

  const std::vector<Range> ranges = {
      {"older ancestor", {LineageEntry{kOld, kOldFirst}}, 50, 150},
      {"ancestor", {LineageEntry{kOld, kOldFirst}, LineageEntry{kAncestor, kAncestorFirst}}, 150, 250},
      {"tip",
       {LineageEntry{kOld, kOldFirst}, LineageEntry{kAncestor, kAncestorFirst}, LineageEntry{kTip, kTipFirst}},
       250,
       290},
  };
  for (const auto& r : ranges) {
    SCOPED_TRACE(r.name);
    HelloFields hello = BaseHello();
    hello.lineage = r.replica_lineage;

    for (const uint64_t p : {r.low, r.low + 1, (r.low + r.high) / 2, r.high - 1, r.high}) {
      SCOPED_TRACE(p);
      hello.applied_seq = p;
      ExpectContinue(Decide(hello, local), p + 1);
    }
    for (const uint64_t p : {r.low - 1, r.high + 1}) {
      SCOPED_TRACE(p);
      hello.applied_seq = p;
      ExpectRefuse(Decide(hello, local), RefuseCode::kDiverged);
    }
  }
}

TEST(ResyncDecisionTest, LineageRangeEdgesAskForSegmentOfNextRecord) {
  ResyncLocal local = BaseLocal();
  std::vector<uint64_t> asked;
  local.is_retained = [&asked](uint64_t seq) {
    asked.push_back(seq);
    return false;
  };
  HelloFields hello = BaseHello();
  hello.lineage = {LineageEntry{kOld, kOldFirst}};

  hello.applied_seq = 50;
  ExpectFullSync(Decide(hello, local));
  hello.applied_seq = 150;
  ExpectFullSync(Decide(hello, local));
  EXPECT_EQ(asked, (std::vector<uint64_t>{51, 151}));
}

TEST(ResyncDecisionTest, RootHistoryStartsAtPositionZero) {
  ResyncLocal local = BaseLocal();
  local.lineage = {LineageEntry{kOld, 1}};
  local.current_seq = 5;
  local.durable_seq = 5;
  HelloFields hello = BaseHello();
  hello.lineage = {LineageEntry{kOld, 1}};

  hello.applied_seq = 0;
  ExpectContinue(Decide(hello, local), 1);

  local.is_retained = [](uint64_t) { return false; };
  ExpectFullSync(Decide(hello, local));

  hello.applied_seq = 5;
  ExpectContinue(Decide(hello, local), 6);

  hello.applied_seq = 6;
  ExpectRefuse(Decide(hello, local), RefuseCode::kDiverged);
  hello.flags = kHelloFlagDiscard;
  ExpectFullSync(Decide(hello, local));
}

TEST(ResyncDecisionTest, RootHistoryOnEmptyPrimaryContinuesFromOne) {
  ResyncLocal local = BaseLocal();
  local.lineage = {LineageEntry{kOld, 1}};
  local.current_seq = 0;
  local.durable_seq = 0;
  local.is_retained = [](uint64_t) { return false; };
  HelloFields hello = BaseHello();
  hello.lineage = {LineageEntry{kOld, 1}};
  hello.applied_seq = 0;
  ExpectContinue(Decide(hello, local), 1);
}

TEST(ResyncDecisionTest, OldPrimaryThatCrossedTwoPromotionsIsDiverged) {
  // History A ran to 120 on the old primary; the cluster promoted at 100 (B) and again at 110 (C).
  const Id history_a = MakeId(0x01);
  const Id history_b = MakeId(0x02);
  const Id history_c = MakeId(0x03);
  ResyncLocal local = BaseLocal();
  local.lineage = {LineageEntry{history_a, 1}, LineageEntry{history_b, 101}, LineageEntry{history_c, 111}};
  local.current_seq = 150;
  local.durable_seq = 150;

  HelloFields old_primary = BaseHello();
  old_primary.lineage = {LineageEntry{history_a, 1}};

  old_primary.applied_seq = 120;
  ExpectRefuse(Decide(old_primary, local), RefuseCode::kDiverged);
  old_primary.applied_seq = 101;
  ExpectRefuse(Decide(old_primary, local), RefuseCode::kDiverged);
  old_primary.applied_seq = 100;
  ExpectContinue(Decide(old_primary, local), 101);

  HelloFields after_first = BaseHello();
  after_first.lineage = {LineageEntry{history_a, 1}, LineageEntry{history_b, 101}};
  after_first.applied_seq = 115;
  ExpectRefuse(Decide(after_first, local), RefuseCode::kDiverged);
  after_first.applied_seq = 110;
  ExpectContinue(Decide(after_first, local), 111);

  old_primary.applied_seq = 120;
  old_primary.flags = kHelloFlagDiscard;
  ExpectFullSync(Decide(old_primary, local));
}

// ---------------------------------------------------------------------------
// Steps 9 and 10
// ---------------------------------------------------------------------------

TEST(ResyncDecisionTest, Step9OutOfRangeDivergedUnlessDiscard) {
  for (const uint64_t p : {uint64_t{249}, uint64_t{301}, uint64_t{0}, std::numeric_limits<uint64_t>::max()}) {
    SCOPED_TRACE(p);
    HelloFields hello = BaseHello();
    hello.applied_seq = p;
    ExpectRefuse(Decide(hello, BaseLocal()), RefuseCode::kDiverged);

    hello.flags = kHelloFlagDiscard;
    ExpectFullSync(Decide(hello, BaseLocal()));

    // Local data without the discard bit is still diverged; only DISCARD changes the answer.
    hello.flags = kHelloFlagHasLocalData;
    ExpectRefuse(Decide(hello, BaseLocal()), RefuseCode::kDiverged);
  }
}

TEST(ResyncDecisionTest, Step10UnknownHistoryRules) {
  struct Case {
    const char* name;
    std::vector<LineageEntry> lineage;
    uint8_t flags;
    bool full_sync;
  };
  const std::vector<Case> cases = {
      {"no history, empty local", {}, 0, true},
      {"no history, local data", {}, kHelloFlagHasLocalData, false},
      {"no history, local data, discard", {}, kHelloFlagHasLocalData | kHelloFlagDiscard, true},
      {"no history, discard only", {}, kHelloFlagDiscard, true},
      {"unknown history, empty local", {LineageEntry{kUnknown, 1}}, 0, true},
      {"unknown history, local data", {LineageEntry{kUnknown, 1}}, kHelloFlagHasLocalData, false},
      {"unknown history, local data, discard",
       {LineageEntry{kUnknown, 1}},
       kHelloFlagHasLocalData | kHelloFlagDiscard,
       true},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    HelloFields hello = BaseHello();
    hello.lineage = c.lineage;
    hello.flags = c.flags;
    hello.applied_seq = c.lineage.empty() ? 0 : 275;
    const auto d = Decide(hello, BaseLocal());
    if (c.full_sync) {
      ExpectFullSync(d);
    } else {
      ExpectRefuse(d, RefuseCode::kUnknownHistory);
    }
  }
}

TEST(ResyncDecisionTest, Step10DoesNotConsultSegments) {
  ResyncLocal local = BaseLocal();
  bool consulted = false;
  local.is_retained = [&consulted](uint64_t) {
    consulted = true;
    return true;
  };
  HelloFields hello = BaseHello();
  hello.lineage.clear();
  hello.applied_seq = 0;
  ExpectFullSync(Decide(hello, local));
  EXPECT_FALSE(consulted);
}

// ---------------------------------------------------------------------------
// Pairwise model: all eleven dimensions, seed 7
// ---------------------------------------------------------------------------

struct Arranged {
  HelloFields hello;
  ResyncLocal local;
};

/// Place a position name on a history's range: tip [250,300], ancestor [150,250], older [50,150].
uint64_t PositionOf(const std::string& history, const std::string& position) {
  const bool older = history == "older_ancestor";
  const bool ancestor = history == "ancestor";
  const uint64_t low = older ? 50 : (ancestor ? 150 : 250);
  const uint64_t high = older ? 150 : (ancestor ? 250 : 300);
  if (position == "below_range") {
    return low - 1;
  }
  if (position == "in_range") {
    return (low + high) / 2;
  }
  if (position == "at_upper_bound") {
    return high;
  }
  return high + 1;  // beyond
}

std::vector<LineageEntry> ReplicaLineageOf(const std::string& history) {
  if (history == "none") {
    return {};
  }
  if (history == "unknown") {
    return {LineageEntry{kUnknown, 1}};
  }
  if (history == "older_ancestor") {
    return {LineageEntry{kOld, kOldFirst}};
  }
  if (history == "ancestor") {
    return {LineageEntry{kOld, kOldFirst}, LineageEntry{kAncestor, kAncestorFirst}};
  }
  return {LineageEntry{kOld, kOldFirst}, LineageEntry{kAncestor, kAncestorFirst}, LineageEntry{kTip, kTipFirst}};
}

struct Row {
  const char* history;
  const char* position;
  const char* next_record;
  bool caught_up;
  const char* local_data;
  bool discard;
  const char* format;
  const char* auth;
  const char* peer;
  const char* self_state;
  const char* dimension;
  const char* expect;  ///< "C:<start_seq>", "F" or "R:<refuse name>"
};

Arranged Arrange(const Row& row) {
  Arranged a{BaseHello(), BaseLocal()};
  const std::string history = row.history;
  a.hello.lineage = ReplicaLineageOf(history);
  a.hello.applied_seq = history == "none" ? 0 : PositionOf(history, row.position);
  a.local.is_retained = [on_disk = std::string(row.next_record) == "on_disk"](uint64_t) { return on_disk; };
  a.hello.flags = static_cast<uint8_t>((std::string(row.local_data) == "present" ? kHelloFlagHasLocalData : 0) |
                                       (row.discard ? kHelloFlagDiscard : 0));
  const std::string format = row.format;
  if (format == "wal_out_of_range") {
    a.hello.wal_ver_min = 2;
    a.hello.wal_ver_max = 3;
  } else if (format == "snapshot_out_of_range") {
    a.hello.snap_ver_min = 1;
    a.hello.snap_ver_max = 2;
  } else if (format == "protocol_older") {
    a.local.protocol_version = 2;
    a.hello.proto = 1;
  }
  a.hello.password = std::string(row.auth) == "ok" ? "secret" : "wrong";
  if (std::string(row.peer) == "self") {
    a.hello.run_id = a.local.run_id;
  }
  const std::string self_state = row.self_state;
  a.local.is_primary = self_state != "replica";
  a.local.role_change = self_state == "role_change";
  a.hello.dimension = std::string(row.dimension) == "equal" ? 384 : 128;
  return a;
}

/// Check a decision against "F", "C:<start_seq>" or "R:<refuse name>"; only not-primary carries a detail.
void ExpectMatches(const ResyncDecision& d, const std::string& expect) {
  if (expect == "F") {
    ExpectFullSync(d);
  } else if (expect.rfind("C:", 0) == 0) {
    ExpectContinue(d, std::stoull(expect.substr(2)));
  } else {
    ASSERT_EQ(expect.rfind("R:", 0), 0U);
    const std::string name = expect.substr(2);
    ASSERT_EQ(d.kind, Kind::kRefuse);
    EXPECT_STREQ(RefuseCodeName(d.refuse), name.c_str());
    EXPECT_EQ(d.detail, name == "not-primary" ? std::string(kOwnSource) : std::string());
  }
}

TEST(ResyncDecisionTest, PairwiseAllDimensions) {
  const std::vector<Row> rows = {
      {"unknown", "at_upper_bound", "on_disk", false, "empty", false, "ok", "bad_password", "other", "primary", "equal",
       "R:auth"},
      {"same_as_tip", "at_upper_bound", "not_on_disk", true, "present", true, "wal_out_of_range", "ok", "self",
       "replica", "equal", "R:self"},
      {"ancestor", "below_range", "not_on_disk", false, "empty", false, "snapshot_out_of_range", "ok", "self",
       "role_change", "differs", "R:self"},
      {"same_as_tip", "at_upper_bound", "on_disk", true, "present", false, "snapshot_out_of_range", "bad_password",
       "other", "role_change", "differs", "R:auth"},
      {"unknown", "beyond", "not_on_disk", false, "empty", true, "protocol_older", "bad_password", "other", "replica",
       "differs", "R:auth"},
      {"none", "in_range", "on_disk", false, "present", false, "wal_out_of_range", "ok", "other", "replica", "differs",
       "R:not-primary"},
      {"ancestor", "in_range", "on_disk", false, "present", true, "protocol_older", "bad_password", "other", "primary",
       "equal", "R:auth"},
      {"same_as_tip", "at_upper_bound", "on_disk", true, "empty", false, "protocol_older", "bad_password", "self",
       "primary", "differs", "R:auth"},
      {"older_ancestor", "below_range", "on_disk", false, "present", true, "ok", "bad_password", "other", "role_change",
       "equal", "R:auth"},
      {"older_ancestor", "beyond", "on_disk", false, "empty", false, "wal_out_of_range", "ok", "self", "primary",
       "differs", "R:self"},
      {"none", "in_range", "on_disk", false, "empty", true, "ok", "bad_password", "self", "role_change", "equal",
       "R:auth"},
      {"unknown", "in_range", "not_on_disk", false, "present", false, "ok", "ok", "self", "role_change", "differs",
       "R:self"},
      {"none", "in_range", "not_on_disk", false, "empty", true, "protocol_older", "ok", "self", "primary", "equal",
       "R:self"},
      {"same_as_tip", "in_range", "on_disk", false, "empty", false, "ok", "ok", "other", "replica", "differs",
       "R:not-primary"},
      {"unknown", "below_range", "not_on_disk", false, "present", false, "snapshot_out_of_range", "ok", "self",
       "primary", "equal", "R:self"},
      {"older_ancestor", "in_range", "not_on_disk", false, "present", false, "snapshot_out_of_range", "ok", "self",
       "replica", "differs", "R:self"},
      {"same_as_tip", "beyond", "not_on_disk", false, "present", true, "snapshot_out_of_range", "ok", "other",
       "role_change", "equal", "R:busy"},
      {"older_ancestor", "below_range", "on_disk", false, "present", false, "protocol_older", "bad_password", "other",
       "role_change", "equal", "R:auth"},
      {"unknown", "below_range", "not_on_disk", false, "present", false, "wal_out_of_range", "bad_password", "other",
       "role_change", "equal", "R:auth"},
      {"ancestor", "beyond", "on_disk", false, "empty", false, "wal_out_of_range", "ok", "self", "primary", "equal",
       "R:self"},
      {"older_ancestor", "at_upper_bound", "not_on_disk", false, "present", false, "protocol_older", "ok", "other",
       "replica", "differs", "R:not-primary"},
      {"ancestor", "below_range", "on_disk", false, "empty", false, "ok", "bad_password", "self", "replica", "differs",
       "R:auth"},
      {"none", "in_range", "not_on_disk", false, "present", true, "snapshot_out_of_range", "ok", "self", "primary",
       "differs", "R:self"},
      {"older_ancestor", "beyond", "on_disk", false, "present", true, "ok", "ok", "other", "replica", "equal",
       "R:not-primary"},
      {"ancestor", "at_upper_bound", "not_on_disk", false, "present", false, "ok", "ok", "self", "replica", "equal",
       "R:self"},
      {"same_as_tip", "at_upper_bound", "on_disk", true, "present", false, "ok", "ok", "other", "replica", "equal",
       "R:not-primary"},
      {"same_as_tip", "below_range", "on_disk", false, "empty", false, "snapshot_out_of_range", "bad_password", "self",
       "replica", "differs", "R:auth"},
  };
  ASSERT_EQ(rows.size(), 27U);
  for (size_t i = 0; i < rows.size(); ++i) {
    SCOPED_TRACE(i);
    const Arranged a = Arrange(rows[i]);
    const ResyncDecision d = Decide(a.hello, a.local);
    ExpectMatches(d, rows[i].expect);
  }
}

// ---------------------------------------------------------------------------
// Pairwise model restricted to a node that passes the first five checks
// ---------------------------------------------------------------------------

TEST(ResyncDecisionTest, PairwiseLineageAndFormatWithGatesPassed) {
  // Rows: history, position, next_record, caught_up, local_data, discard, format, dimension, expectation.
  const std::vector<Row> rows = {
      {"unknown", "below_range", "on_disk", false, "empty", false, "ok", "ok", "other", "primary", "equal", "F"},
      {"same_as_tip", "at_upper_bound", "not_on_disk", true, "present", false, "protocol_older", "ok", "other",
       "primary", "differs", "R:version"},
      {"ancestor", "below_range", "not_on_disk", false, "present", true, "wal_out_of_range", "ok", "other", "primary",
       "equal", "R:version"},
      {"older_ancestor", "in_range", "not_on_disk", false, "empty", true, "snapshot_out_of_range", "ok", "other",
       "primary", "differs", "R:version"},
      {"same_as_tip", "beyond", "on_disk", false, "present", true, "ok", "ok", "other", "primary", "differs",
       "R:dimension"},
      {"same_as_tip", "at_upper_bound", "on_disk", true, "empty", true, "snapshot_out_of_range", "ok", "other",
       "primary", "equal", "R:version"},
      {"same_as_tip", "at_upper_bound", "on_disk", true, "empty", false, "wal_out_of_range", "ok", "other", "primary",
       "differs", "R:version"},
      {"unknown", "beyond", "not_on_disk", false, "empty", true, "protocol_older", "ok", "other", "primary", "equal",
       "R:version"},
      {"none", "in_range", "on_disk", false, "present", false, "protocol_older", "ok", "other", "primary", "equal",
       "R:version"},
      {"ancestor", "beyond", "on_disk", false, "present", false, "snapshot_out_of_range", "ok", "other", "primary",
       "differs", "R:version"},
      {"none", "in_range", "not_on_disk", false, "empty", true, "wal_out_of_range", "ok", "other", "primary", "equal",
       "R:version"},
      {"older_ancestor", "below_range", "on_disk", false, "present", false, "protocol_older", "ok", "other", "primary",
       "equal", "R:version"},
      {"unknown", "at_upper_bound", "on_disk", false, "present", false, "wal_out_of_range", "ok", "other", "primary",
       "equal", "R:version"},
      {"same_as_tip", "below_range", "on_disk", false, "empty", false, "snapshot_out_of_range", "ok", "other",
       "primary", "differs", "R:version"},
      {"ancestor", "in_range", "not_on_disk", false, "present", false, "ok", "ok", "other", "primary", "equal", "F"},
      {"unknown", "in_range", "on_disk", false, "present", true, "snapshot_out_of_range", "ok", "other", "primary",
       "differs", "R:version"},
      {"older_ancestor", "below_range", "not_on_disk", false, "present", false, "wal_out_of_range", "ok", "other",
       "primary", "differs", "R:version"},
      {"older_ancestor", "at_upper_bound", "not_on_disk", false, "present", false, "ok", "ok", "other", "primary",
       "equal", "F"},
      {"older_ancestor", "beyond", "not_on_disk", false, "empty", true, "wal_out_of_range", "ok", "other", "primary",
       "differs", "R:version"},
      {"none", "in_range", "on_disk", false, "empty", false, "ok", "ok", "other", "primary", "differs", "R:dimension"},
      {"same_as_tip", "in_range", "on_disk", false, "present", false, "ok", "ok", "other", "primary", "equal", "C:276"},
      {"same_as_tip", "at_upper_bound", "not_on_disk", true, "present", false, "ok", "ok", "other", "primary", "equal",
       "C:301"},
      {"none", "in_range", "on_disk", false, "present", false, "snapshot_out_of_range", "ok", "other", "primary",
       "equal", "R:version"},
      {"ancestor", "at_upper_bound", "on_disk", false, "empty", false, "protocol_older", "ok", "other", "primary",
       "differs", "R:version"},
  };
  ASSERT_EQ(rows.size(), 24U);
  for (size_t i = 0; i < rows.size(); ++i) {
    SCOPED_TRACE(i);
    const Arranged a = Arrange(rows[i]);
    const ResyncDecision d = Decide(a.hello, a.local);
    ExpectMatches(d, rows[i].expect);
  }
}

TEST(ResyncDecisionTest, LineageOutcomesByHistoryPositionAndSegment) {
  // Steps 8-10 for every history kind crossed with position, segment and discard, local data present.
  struct Case {
    const char* history;
    const char* position;
    bool on_disk;
    bool discard;
    const char* expect;
  };
  const std::vector<Case> cases = {
      {"same_as_tip", "below_range", true, false, "R:diverged"},
      {"same_as_tip", "below_range", true, true, "F"},
      {"same_as_tip", "in_range", true, false, "C:276"},
      {"same_as_tip", "in_range", false, false, "F"},
      {"same_as_tip", "in_range", false, true, "F"},
      {"same_as_tip", "at_upper_bound", false, false, "C:301"},
      {"same_as_tip", "beyond", true, false, "R:diverged"},
      {"same_as_tip", "beyond", true, true, "F"},
      {"ancestor", "below_range", false, false, "R:diverged"},
      {"ancestor", "in_range", true, false, "C:201"},
      {"ancestor", "in_range", false, false, "F"},
      {"ancestor", "at_upper_bound", true, false, "C:251"},
      {"ancestor", "beyond", true, true, "F"},
      {"older_ancestor", "below_range", true, false, "R:diverged"},
      {"older_ancestor", "in_range", true, false, "C:101"},
      {"older_ancestor", "at_upper_bound", true, false, "C:151"},
      {"older_ancestor", "at_upper_bound", false, false, "F"},
      {"older_ancestor", "beyond", false, false, "R:diverged"},
      {"unknown", "in_range", true, false, "R:unknown-history"},
      {"unknown", "in_range", true, true, "F"},
      {"none", "in_range", true, false, "R:unknown-history"},
      {"none", "in_range", false, true, "F"},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(std::string(c.history) + "/" + c.position + (c.on_disk ? "/on_disk" : "/not_on_disk") +
                 (c.discard ? "/discard" : ""));
    Row row{c.history, c.position, c.on_disk ? "on_disk" : "not_on_disk",
            false,     "present",  c.discard,
            "ok",      "ok",       "other",
            "primary", "equal",    c.expect};
    const Arranged a = Arrange(row);
    const ResyncDecision d = Decide(a.hello, a.local);
    ExpectMatches(d, c.expect);
  }
}

TEST(ResyncDecisionTest, AncestorWithEmptyRangeAcceptsOnlyItsStartPosition) {
  // Promotion and handover with no write between them: B and C both start at 11, so B spans [10, 10].
  const Id kA = MakeId(0x40);
  const Id kB = MakeId(0x50);
  const Id kC = MakeId(0x60);
  ResyncLocal local = BaseLocal();
  local.lineage = {LineageEntry{kA, 1}, LineageEntry{kB, 11}, LineageEntry{kC, 11}};
  local.current_seq = 20;
  local.durable_seq = 20;

  HelloFields hello = BaseHello();
  hello.flags = kHelloFlagHasLocalData;
  hello.lineage = {LineageEntry{kA, 1}, LineageEntry{kB, 11}};

  hello.applied_seq = 10;
  ExpectContinue(Decide(hello, local), 11);
  local.is_retained = [](uint64_t) { return false; };
  ExpectFullSync(Decide(hello, local));
  local.is_retained = [](uint64_t) { return true; };

  for (const uint64_t position : {uint64_t{9}, uint64_t{11}, uint64_t{20}}) {
    SCOPED_TRACE(position);
    hello.applied_seq = position;
    ExpectRefuse(Decide(hello, local), RefuseCode::kDiverged);
    hello.flags = kHelloFlagHasLocalData | kHelloFlagDiscard;
    ExpectFullSync(Decide(hello, local));
    hello.flags = kHelloFlagHasLocalData;
  }

  // The first history ends where B starts.
  hello.lineage = {LineageEntry{kA, 1}};
  hello.applied_seq = 10;
  ExpectContinue(Decide(hello, local), 11);
  hello.applied_seq = 11;
  ExpectRefuse(Decide(hello, local), RefuseCode::kDiverged);
}

}  // namespace
}  // namespace nvecd::server::replication
