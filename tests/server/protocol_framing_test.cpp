/**
 * @file protocol_framing_test.cpp
 * @brief Wire framing of handler output, checked against the client's reply scanner
 */

#include "server/protocol_framing.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../utils/private_directory.h"
#include "cache/similarity_cache_controller.h"
#include "client/protocol_transport.h"
#include "config/config.h"
#include "config/runtime_variable_manager.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "server/replication/control.h"
#include "server/request_dispatcher.h"
#include "server/server_types.h"
#include "similarity/similarity_engine.h"
#include "utils/response_words.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::server {
namespace {

namespace transport = nvecd::client::transport;

/// Length of the first complete reply in @p wire as the client frames it.
std::optional<size_t> ClientReplyLength(const std::string& wire) {
  return transport::CompleteResponseLength(wire);
}

TEST(ProtocolFramingTest, MultiLineErrorBecomesOneLine) {
  const std::string framed = NormalizeResponse("ERROR first\n\nsecond\r\nthird\n");
  EXPECT_EQ(framed, "ERROR first second third\r\n");

  const std::string next = NormalizeResponse("OK INFO\r\nversion: x\r\nEND\r\n");
  const std::string wire = framed + next;
  const auto first = ClientReplyLength(wire);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, framed.size());
  EXPECT_EQ(ClientReplyLength(wire.substr(*first)).value_or(0), next.size());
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
      "# EXPLORE 1\r\ncold 0.4\r\n# DEBUG 1\r\nmode: fusion\r\nEND\r\n");
  const std::string next = NormalizeResponse("OK RESULTS 0\r\nEND\r\n");
  const std::string wire = reply + next;

  // Each block boundary short of END leaves the reply incomplete.
  for (const std::string_view boundary : {"# EXPLORE 1\r\n", "cold 0.4\r\n", "# DEBUG 1\r\n", "mode: fusion\r\n"}) {
    const size_t end = reply.find(boundary) + boundary.size();
    EXPECT_FALSE(transport::CompleteResponseLength(reply.substr(0, end)).has_value()) << boundary;
  }
  const auto first = transport::CompleteResponseLength(wire);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, reply.size());
  EXPECT_EQ(wire.substr(*first), next);

  const auto parsed = transport::ParseSearchResponse(reply);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->explain_block, "# EXPLAIN 1\r\nitem event_score=2\r\n");
  ASSERT_EQ(parsed->explored.size(), 1U);
  EXPECT_EQ(parsed->explored[0].id, "cold");
  EXPECT_EQ(parsed->debug_block, "# DEBUG 1\r\nmode: fusion\r\n");

  // A search reply without its END line, or with anything after it, does not parse.
  EXPECT_FALSE(transport::ParseSearchResponse(reply.substr(0, reply.size() - 5)));
  EXPECT_FALSE(transport::ParseSearchResponse(reply + "extra\r\n"));

  // EXPLORE ahead of EXPLAIN, or DEBUG ahead of EXPLORE, is not a search reply.
  EXPECT_FALSE(transport::ParseSearchResponse(
      "OK RESULTS 1\r\nitem 0.9\r\n# EXPLORE 0\r\n# EXPLAIN 1\r\nitem event_score=2\r\nEND\r\n"));
  EXPECT_FALSE(transport::ParseSearchResponse(
      "OK RESULTS 1\r\nitem 0.9\r\n# DEBUG 1\r\nmode: fusion\r\n# EXPLORE 0\r\nEND\r\n"));
}

TEST(ProtocolFramingTest, ResultRowNamedEndDoesNotEndTheReply) {
  const std::string reply = "OK RESULTS 1\r\nEND 0.9\r\nEND\r\n";
  EXPECT_EQ(ClientReplyLength(reply + "OK SET\r\n"), reply.size());
  EXPECT_EQ(ClientReplyLength("OK RESULTS 1\r\nEND 0.9\r\n"), std::nullopt);
}

TEST(ProtocolFramingTest, IncrementalScannerFindsTheReplyEndAtEverySplit) {
  std::vector<std::string> replies;
  // Every combination of explain on/off, DEBUG on/off and an empty or two-row EXPLORE block.
  for (const bool explain : {false, true}) {
    for (const bool debug : {false, true}) {
      for (const bool rows : {false, true}) {
        std::string reply = "OK RESULTS 1\r\nitem 0.9\r\n";
        if (explain) {
          reply += "# EXPLAIN 1\r\nitem event_score=2\r\n";
        }
        reply += rows ? "# EXPLORE 2\r\ncold1 0.4\r\ncold2 0.3\r\n" : "# EXPLORE 0\r\n";
        if (debug) {
          reply += "# DEBUG 1\r\nmode: fusion\r\n";
        }
        replies.push_back(reply + "END\r\n");
      }
    }
  }
  replies.emplace_back("ERROR ARG Invalid explore value: nan:1\r\n");
  replies.emplace_back("OK RESULTS 0\r\n# EXPLORE 0\r\nEND\r\n");
  replies.emplace_back("OK RESULTS 0\r\nEND\r\n");
  replies.emplace_back("OK SET\r\n");

  for (const std::string& reply : replies) {
    for (size_t split = 1; split < reply.size(); ++split) {
      transport::ResponseScanner scanner;
      std::string accumulated = reply.substr(0, split);
      EXPECT_FALSE(transport::ScanResponseLength(accumulated, scanner).has_value())
          << reply << " reported complete at split " << split;
      accumulated.append(reply.substr(split));
      EXPECT_EQ(transport::ScanResponseLength(accumulated, scanner), reply.size())
          << reply << " failed at split " << split;
    }

    transport::ResponseScanner scanner;
    std::string accumulated;
    for (size_t index = 0; index < reply.size(); ++index) {
      accumulated.push_back(reply[index]);
      const auto length = transport::ScanResponseLength(accumulated, scanner);
      if (index + 1 < reply.size()) {
        EXPECT_FALSE(length.has_value()) << reply << " reported complete after byte " << index;
      } else {
        EXPECT_EQ(length, reply.size()) << reply;
      }
    }
  }
}

/// Replication control that reports a default status; the framing tests only read it.
class IdleReplicationControl : public replication::Control {
 public:
  replication::ReplicationStatus GetStatus() const override { return {}; }
  replication::ControlResult Follow(const std::string&, uint16_t, bool) override { return {}; }
  replication::ControlResult Promote(bool) override { return {}; }
  replication::ControlResult Handover(const std::string&, uint16_t, uint32_t) override { return {}; }
  utils::Expected<void, utils::Error> OnDatasetReplaced() override { return {}; }
};

/// First line of @p reply without its CRLF.
std::string FirstLine(const std::string& reply) {
  return reply.substr(0, reply.find("\r\n"));
}

bool EndsWithEndLine(const std::string& reply) {
  const std::string end = "\r\nEND\r\n";
  return reply.size() >= end.size() && reply.compare(reply.size() - end.size(), end.size(), end) == 0;
}

/// Dispatcher over small real stores, answering commands the way the connection layer frames them.
class ReplyFramingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dump_dir_ = std::filesystem::temp_directory_path() / ("nvecd_reply_framing_" + std::to_string(::getpid()));
    nvecd::test::CreatePrivateDirectories(dump_dir_);

    config_ = std::make_unique<nvecd::config::Config>();
    event_store_ = std::make_unique<nvecd::events::EventStore>(config_->events);
    co_index_ = std::make_unique<nvecd::events::CoOccurrenceIndex>();
    nvecd::config::VectorsConfig vectors_cfg;
    vector_store_ = std::make_unique<nvecd::vectors::VectorStore>(vectors_cfg);
    metadata_store_ = std::make_unique<nvecd::vectors::MetadataStore>();
    nvecd::config::SimilarityConfig sim_cfg;
    similarity_engine_ = std::make_unique<nvecd::similarity::SimilarityEngine>(
        event_store_.get(), co_index_.get(), vector_store_.get(), sim_cfg, vectors_cfg, metadata_store_.get());
    auto manager = nvecd::config::RuntimeVariableManager::Create(*config_);
    ASSERT_TRUE(manager.has_value());
    variable_manager_ = std::move(*manager);

    ctx_ = new (ctx_storage_) HandlerContext{/*.event_store=*/event_store_.get(),
                                             /*.co_index=*/co_index_.get(),
                                             /*.vector_store=*/vector_store_.get(),
                                             /*.metadata_store=*/metadata_store_.get(),
                                             /*.similarity_engine=*/similarity_engine_.get(),
                                             /*.cache=*/{},
                                             /*.variable_manager=*/variable_manager_.get(),
                                             /*.stats=*/stats_,
                                             /*.config=*/config_.get(),
                                             /*.loading=*/loading_,
                                             /*.read_only=*/read_only_,
                                             /*.dump_dir=*/dump_dir_.string(),
                                             /*.requirepass=*/"",
                                             /*.config_dir=*/""};
    cache_controller_ =
        std::make_unique<nvecd::cache::SimilarityCacheController>(1024 * 1024, 0, 0, true, 1, true, &ctx_->cache);
    variable_manager_->SetCacheController(cache_controller_.get());
    ctx_->cache_controller = cache_controller_.get();
    ctx_->write_serialization_gate = &write_serialization_gate_;
    ctx_->replication = &replication_;
    dispatcher_ = std::make_unique<RequestDispatcher>(*ctx_);
  }

  void TearDown() override {
    dispatcher_.reset();
    cache_controller_.reset();
    if (ctx_ != nullptr) {
      ctx_->~HandlerContext();
      ctx_ = nullptr;
    }
    std::filesystem::remove_all(dump_dir_);
  }

  /// The reply to @p request as it goes on the wire.
  std::string Send(const std::string& request, ConnectionContext& conn_ctx) {
    return NormalizeResponse(dispatcher_->Dispatch(request + "\r\n", conn_ctx));
  }

  /// Seed one context with an event and a few vectors so every search has rows.
  void Seed(ConnectionContext& conn_ctx) {
    for (const char* request :
         {"EVENT user ADD seed 10", "VECSET seed 1 0", "VECSET near1 1 0.1", "VECSET near2 1 0.2", "VECSET cold 1 1"}) {
      ASSERT_EQ(Send(request, conn_ctx).rfind("OK", 0), 0U) << request;
    }
  }

  ServerStats stats_;
  std::atomic<bool> loading_{false};
  std::atomic<bool> read_only_{false};
  std::mutex write_serialization_gate_;
  IdleReplicationControl replication_;
  std::filesystem::path dump_dir_;
  std::unique_ptr<nvecd::config::Config> config_;
  std::unique_ptr<nvecd::events::EventStore> event_store_;
  std::unique_ptr<nvecd::events::CoOccurrenceIndex> co_index_;
  std::unique_ptr<nvecd::vectors::VectorStore> vector_store_;
  std::unique_ptr<nvecd::vectors::MetadataStore> metadata_store_;
  std::unique_ptr<nvecd::similarity::SimilarityEngine> similarity_engine_;
  std::unique_ptr<nvecd::cache::SimilarityCacheController> cache_controller_;
  std::unique_ptr<nvecd::config::RuntimeVariableManager> variable_manager_;

  alignas(HandlerContext) char ctx_storage_[sizeof(HandlerContext)]{};  // NOLINT(modernize-avoid-c-arrays)
  HandlerContext* ctx_ = nullptr;
  std::unique_ptr<RequestDispatcher> dispatcher_;
};

TEST_F(ReplyFramingTest, SearchRepliesEndWithEnd) {
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = true;
  Seed(conn_ctx);

  const std::vector<std::string> requests = {
      "SIM seed 3 mode=vectors",
      "SIM seed 3 mode=vectors explain=on",
      "SIM ghost 3 mode=vectors",
      "SIMV 3 1 0",
      "SIMV 3 min_score=0 1 0",
      "REC user 3 mode=vectors",
      "REC user 3 mode=vectors explain=on",
      "REC user 2 mode=vectors explore=0.5:0",
      "REC user 2 mode=vectors explain=on explore=0.5:0",
      "REC nobody 3",
      "TOP 3",
      "TOP 3 exclude=none",
  };
  for (const bool debug : {false, true}) {
    ASSERT_EQ(Send(debug ? "DEBUG ON" : "DEBUG OFF", conn_ctx), debug ? "OK DEBUG_ON\r\n" : "OK DEBUG_OFF\r\n");
    for (const std::string& request : requests) {
      SCOPED_TRACE(request + (debug ? " (DEBUG ON)" : ""));
      const std::string reply = Send(request, conn_ctx);
      ASSERT_EQ(reply.rfind("OK RESULTS ", 0), 0U) << reply;
      ASSERT_TRUE(EndsWithEndLine(reply)) << reply;
      EXPECT_EQ(transport::CompleteResponseLength(reply), reply.size());
      // END is the last line: every block, the DEBUG one included, comes before it.
      const size_t end_at = reply.size() - 5;
      EXPECT_EQ(reply.find("\r\nEND\r\n") + 2, end_at);
      for (const char* block : {"# EXPLAIN", "# EXPLORE", "# DEBUG"}) {
        const size_t at = reply.find(block);
        if (at != std::string::npos) {
          EXPECT_LT(at, end_at) << block;
        }
      }
      EXPECT_EQ(reply.find("# DEBUG") != std::string::npos, debug);
      EXPECT_EQ(reply.find("# EXPLAIN") != std::string::npos, request.find("explain=on") != std::string::npos);
      EXPECT_EQ(reply.find("# EXPLORE") != std::string::npos, request.find("explore=") != std::string::npos);
      EXPECT_TRUE(transport::ParseSearchResponse(reply).has_value()) << reply;
    }
  }
}

TEST_F(ReplyFramingTest, MultiLineRepliesOpenWithAHeaderAndEndWithEnd) {
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = true;
  Seed(conn_ctx);
  // The fixture has no fork writer; a lock-mode save writes the snapshot inline.
  config_->snapshot.mode = "lock";
  config_->snapshot.dir = dump_dir_.string();
  ASSERT_EQ(Send("DUMP SAVE snap.nvec", conn_ctx).rfind("OK DUMP_SAVED", 0), 0U);

  struct Row {
    std::string request;
    std::string word;  ///< Expected reply word; empty for the "+OK" form.
  };
  const std::vector<Row> rows = {
      {"SIM seed 3 mode=vectors", "RESULTS"},
      {"SIMV 3 1 0", "RESULTS"},
      {"REC user 3 mode=vectors", "RESULTS"},
      {"TOP 3", "RESULTS"},
      {"SHOW VARIABLES", "VARIABLES"},
      {"SHOW VARIABLES LIKE cache", "VARIABLES"},
      {"GET logging.level", "VARIABLES"},
      {"CTXGET user", "CTXGET"},
      {"CACHE STATS", "CACHE_STATS"},
      {"INFO", "INFO"},
      {"DUMP INFO snap.nvec", "DUMP_INFO"},
      {"DUMP STATUS", "DUMP_STATUS"},
      {"REPLICATION STATUS", "REPLICATION_STATUS"},
      {"CONFIG SHOW logging.level", ""},
      {"CONFIG HELP", ""},
  };
  for (const Row& row : rows) {
    SCOPED_TRACE(row.request);
    const std::string reply = Send(row.request, conn_ctx);
    const std::string first = FirstLine(reply);
    EXPECT_TRUE(nvecd::utils::IsMultiLineReplyHeader(first)) << first;
    if (row.word.empty()) {
      EXPECT_EQ(first, nvecd::utils::kMultiLineOkLine);
    } else {
      EXPECT_EQ(nvecd::utils::ReplyWord(first), row.word) << first;
      const auto& words = nvecd::utils::kMultiLineReplyWords;
      EXPECT_NE(std::find(words.begin(), words.end(), nvecd::utils::ReplyWord(first)), words.end());
    }
    EXPECT_TRUE(EndsWithEndLine(reply)) << reply;
    EXPECT_EQ(transport::CompleteResponseLength(reply), reply.size()) << reply;
  }
}

TEST_F(ReplyFramingTest, SingleLineRepliesAreNotMultiLineHeaders) {
  ConnectionContext conn_ctx;
  conn_ctx.authenticated = false;
  ctx_->requirepass = "secret";

  const std::vector<std::pair<std::string, std::string>> rows = {
      {"AUTH secret", "OK AUTH"},
      {"SET logging.level warn", "OK SET"},
      {"DEBUG ON", "OK DEBUG_ON"},
      {"DEBUG OFF", "OK DEBUG_OFF"},
      {"GET no.such.variable", "ERROR NOTFOUND Unknown variable: no.such.variable"},
      {"SIM seed", "ERROR "},
  };
  for (const auto& [request, expected_prefix] : rows) {
    SCOPED_TRACE(request);
    const std::string reply = Send(request, conn_ctx);
    EXPECT_EQ(reply.rfind(expected_prefix, 0), 0U) << reply;
    EXPECT_FALSE(nvecd::utils::IsMultiLineReplyHeader(FirstLine(reply))) << reply;
    EXPECT_EQ(transport::CompleteResponseLength(reply), reply.size()) << reply;
    EXPECT_EQ(reply.find("\r\n"), reply.size() - 2) << reply;
  }

  // Sent without AUTH first, a write is refused on one line as well.
  ConnectionContext anonymous;
  const std::string refused = Send("VECSET open 1 0", anonymous);
  EXPECT_EQ(refused.rfind("ERROR NOAUTH", 0), 0U) << refused;
  EXPECT_FALSE(nvecd::utils::IsMultiLineReplyHeader(FirstLine(refused)));
}

TEST(ProtocolFramingTest, OnlyTheTableWordsOpenAMultiLineReply) {
  for (const std::string_view word : nvecd::utils::kMultiLineReplyWords) {
    EXPECT_TRUE(nvecd::utils::IsMultiLineReplyHeader("OK " + std::string(word))) << word;
    EXPECT_TRUE(nvecd::utils::IsMultiLineReplyHeader("OK " + std::string(word) + " 3")) << word;
  }
  EXPECT_TRUE(nvecd::utils::IsMultiLineReplyHeader("+OK"));
  for (const std::string_view line : {"OK", "OK SET", "OK AUTH", "OK AUTH no_password_required", "OK DEBUG_ON",
                                      "OK RESULTSX", "+OK extra", "ERROR NOTFOUND RESULTS", ""}) {
    EXPECT_FALSE(nvecd::utils::IsMultiLineReplyHeader(line)) << line;
  }
}

}  // namespace
}  // namespace nvecd::server
