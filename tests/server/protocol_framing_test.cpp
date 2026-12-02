/**
 * @file protocol_framing_test.cpp
 * @brief Wire framing of handler output, checked against the client's reply scanner
 */

#include "server/protocol_framing.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "client/protocol_transport.h"

namespace nvecd::server {
namespace {

namespace transport = nvecd::client::transport;

/// Length of the first complete reply in @p wire as the client frames @p command.
std::optional<size_t> ClientReplyLength(const std::string& wire, std::string_view command) {
  return transport::CompleteResponseLength(wire, transport::FrameForCommand(command, false));
}

TEST(ProtocolFramingTest, EmptyBulkValueKeepsItsPayloadLine) {
  const std::string framed = NormalizeResponse("$0\r\n\r\n");
  EXPECT_EQ(framed, "$0\r\n\r\n");

  // A reply pipelined behind it must not be absorbed into the bulk value.
  const std::string wire = framed + NormalizeResponse("+OK\r\n");
  const auto first = ClientReplyLength(wire, "GET logging.file");
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, framed.size());
  EXPECT_EQ(wire.substr(*first), "+OK\r\n");
}

TEST(ProtocolFramingTest, BulkPayloadIsCopiedVerbatimSoItsLengthHolds) {
  EXPECT_EQ(NormalizeResponse("$3\r\na\nb\r\n"), "$3\r\na\nb\r\n");
  EXPECT_EQ(NormalizeResponse("*2\r\n$3\r\nx=1\r\n$0\r\n\r\n"), "*2\r\n$3\r\nx=1\r\n$0\r\n\r\n");
}

TEST(ProtocolFramingTest, MultiLineErrorBecomesOneLine) {
  const std::string framed = NormalizeResponse("ERROR first\n\nsecond\r\nthird\n");
  EXPECT_EQ(framed, "ERROR first second third\r\n");

  const std::string next = NormalizeResponse("OK INFO\r\nversion: x\r\nEND\r\n");
  const std::string wire = framed + next;
  const auto first = ClientReplyLength(wire, "CONFIG VERIFY bad.yaml");
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, framed.size());
  EXPECT_EQ(ClientReplyLength(wire.substr(*first), "INFO").value_or(0), next.size());
}

TEST(ProtocolFramingTest, LineEndingsBecomeCrlfWithoutDroppingLines) {
  EXPECT_EQ(NormalizeResponse("OK"), "OK\r\n");
  EXPECT_EQ(NormalizeResponse("OK\n"), "OK\r\n");
  EXPECT_EQ(NormalizeResponse("+OK\nkey: v\n\nEND\r\n"), "+OK\r\nkey: v\r\n\r\nEND\r\n");
  EXPECT_EQ(NormalizeResponse(""), "\r\n");
}

TEST(ProtocolFramingTest, ExploreBlockSitsBetweenExplainAndDebug) {
  const std::string reply = NormalizeResponse(
      "OK RESULTS 1\r\nitem 0.9\r\n# EXPLAIN 1\r\nitem event_score=2\r\n"
      "# EXPLORE 1\r\ncold 0.4\r\n# DEBUG 1\r\nmode: fusion\r\n");
  const std::string next = NormalizeResponse("OK RESULTS 0\r\n");
  const std::string wire = reply + next;
  const auto frame = transport::FrameForCommand("REC reader 1 explain=on explore=0.5:3", true);

  // Each block boundary short of the DEBUG block leaves the reply incomplete.
  for (const std::string_view boundary : {"# EXPLORE 1\r\n", "cold 0.4\r\n", "# DEBUG 1\r\n"}) {
    const size_t end = reply.find(boundary) + boundary.size();
    EXPECT_FALSE(transport::CompleteResponseLength(reply.substr(0, end), frame).has_value()) << boundary;
  }
  const auto first = transport::CompleteResponseLength(wire, frame);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, reply.size());
  EXPECT_EQ(wire.substr(*first), next);

  const auto parsed = transport::ParseSearchResponse(reply);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->explain_block, "# EXPLAIN 1\r\nitem event_score=2\r\n");
  ASSERT_EQ(parsed->explored.size(), 1U);
  EXPECT_EQ(parsed->explored[0].id, "cold");
  EXPECT_EQ(parsed->debug_block, "# DEBUG 1\r\nmode: fusion\r\n");

  // EXPLORE ahead of EXPLAIN, or DEBUG ahead of EXPLORE, is not a search reply.
  EXPECT_FALSE(transport::ParseSearchResponse(
      "OK RESULTS 1\r\nitem 0.9\r\n# EXPLORE 0\r\n# EXPLAIN 1\r\nitem event_score=2\r\n"));
  EXPECT_FALSE(
      transport::ParseSearchResponse("OK RESULTS 1\r\nitem 0.9\r\n# DEBUG 1\r\nmode: fusion\r\n# EXPLORE 0\r\n"));
}

TEST(ProtocolFramingTest, IncrementalScannerFindsTheExploreFrameAtEverySplit) {
  struct Case {
    std::string command;
    std::string reply;
    bool debug;
  };
  std::vector<Case> cases;
  // Every combination of explain on/off, DEBUG on/off and an empty or two-row EXPLORE block.
  for (const bool explain : {false, true}) {
    for (const bool debug : {false, true}) {
      for (const bool rows : {false, true}) {
        std::string command = "REC reader 3 explore=0.5:3";
        std::string reply = "OK RESULTS 1\r\nitem 0.9\r\n";
        if (explain) {
          command += " explain=on";
          reply += "# EXPLAIN 1\r\nitem event_score=2\r\n";
        }
        reply += rows ? "# EXPLORE 2\r\ncold1 0.4\r\ncold2 0.3\r\n" : "# EXPLORE 0\r\n";
        if (debug) {
          reply += "# DEBUG 1\r\nmode: fusion\r\n";
        }
        cases.push_back({command, reply, debug});
      }
    }
  }
  cases.push_back({"REC reader 3 explore=nan:1", "ERROR ARG Invalid explore value: nan:1\r\n", true});
  cases.push_back({"REC nobody 3 explore=0.5:3", "OK RESULTS 0\r\n# EXPLORE 0\r\n", false});

  for (const auto& [command, reply, debug] : cases) {
    const auto frame = transport::FrameForCommand(command, debug);
    for (size_t split = 1; split < reply.size(); ++split) {
      transport::ResponseScanner scanner(frame);
      std::string accumulated = reply.substr(0, split);
      EXPECT_FALSE(transport::ScanResponseLength(accumulated, scanner).has_value())
          << command << " reported complete at split " << split;
      accumulated.append(reply.substr(split));
      EXPECT_EQ(transport::ScanResponseLength(accumulated, scanner), reply.size())
          << command << " failed at split " << split;
    }

    transport::ResponseScanner scanner(frame);
    std::string accumulated;
    for (size_t index = 0; index < reply.size(); ++index) {
      accumulated.push_back(reply[index]);
      const auto length = transport::ScanResponseLength(accumulated, scanner);
      if (index + 1 < reply.size()) {
        EXPECT_FALSE(length.has_value()) << command << " reported complete after byte " << index;
      } else {
        EXPECT_EQ(length, reply.size()) << command;
      }
    }
  }
}

}  // namespace
}  // namespace nvecd::server
