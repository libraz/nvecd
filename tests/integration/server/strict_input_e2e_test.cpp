/**
 * @file strict_input_e2e_test.cpp
 * @brief Strict option parsing, quoting and typed filters through a real server, on TCP and HTTP
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

#include "../test_server_fixture.h"
#include "../test_tcp_client.h"
#include "server/httplib_compat.h"

namespace {

constexpr const char* kPassword = "s3cret";

using nlohmann::json;

/// One HTTP answer: the status and the parsed body.
struct HttpAnswer {
  int status = 0;
  json body;
};

std::string Upper(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char byte) { return std::toupper(byte); });
  return text;
}

/// The error line a TCP refusal of @p token class with @p text is sent as.
std::string ErrorLine(const std::string& token, const std::string& text) {
  return "ERROR " + token + " " + text + "\r\n";
}

bool IsSearchReply(const std::string& reply) {
  return reply.rfind("OK RESULTS ", 0) == 0 && reply.size() >= 5 && reply.compare(reply.size() - 5, 5, "END\r\n") == 0;
}

/// One row of the option matrix.
struct MatrixRow {
  const char* surface;  ///< TCP or HTTP
  const char* command;  ///< SIM, SIMV, REC or TOP
  const char* option;
  const char* defect;  ///< none, duplicate, uppercase, no_effect, empty_element or unknown_name
};

// Pairwise over surface, command, option and defect; an empty element needs filter or exclude and a
// no-effect option needs SIM or REC.
constexpr MatrixRow kMatrix[] = {
    {"HTTP", "SIM", "exclude", "none"},
    {"TCP", "TOP", "events_norm", "uppercase"},
    {"TCP", "SIMV", "filter", "none"},
    {"HTTP", "REC", "filter", "duplicate"},
    {"HTTP", "TOP", "min_score", "unknown_name"},
    {"TCP", "SIMV", "fusion_method", "unknown_name"},
    {"TCP", "TOP", "exclude", "duplicate"},
    {"TCP", "REC", "exclude", "empty_element"},
    {"HTTP", "SIMV", "exclude", "uppercase"},
    {"HTTP", "REC", "events_norm", "none"},
    {"HTTP", "SIMV", "adaptive", "duplicate"},
    {"TCP", "SIMV", "min_score", "duplicate"},
    {"TCP", "SIM", "mode", "none"},
    {"HTTP", "REC", "fusion_method", "no_effect"},
    {"TCP", "SIM", "adaptive", "no_effect"},
    {"TCP", "SIM", "events_norm", "duplicate"},
    {"HTTP", "REC", "min_score", "uppercase"},
    {"HTTP", "TOP", "filter", "empty_element"},
    {"HTTP", "SIM", "min_score", "unknown_name"},
    {"HTTP", "TOP", "adaptive", "none"},
    {"HTTP", "SIMV", "events_norm", "unknown_name"},
    {"HTTP", "TOP", "mode", "duplicate"},
    {"TCP", "TOP", "fusion_method", "uppercase"},
    {"HTTP", "SIM", "events_norm", "no_effect"},
    {"TCP", "SIM", "filter", "uppercase"},
    {"HTTP", "SIMV", "mode", "uppercase"},
    {"TCP", "SIM", "exclude", "empty_element"},
    {"HTTP", "REC", "adaptive", "unknown_name"},
    {"TCP", "REC", "mode", "unknown_name"},
    {"HTTP", "SIMV", "fusion_method", "none"},
    {"HTTP", "REC", "adaptive", "uppercase"},
    {"TCP", "SIM", "fusion_method", "duplicate"},
    {"TCP", "SIMV", "filter", "unknown_name"},
    {"HTTP", "TOP", "exclude", "unknown_name"},
    {"TCP", "SIMV", "min_score", "none"},
    {"HTTP", "SIMV", "filter", "empty_element"},
};

bool IsTcp(const MatrixRow& row) {
  return std::string(row.surface) == "TCP";
}

/// Whether the command takes the option at all: mode, ranking and adaptive belong to SIM and REC, min_score
/// to SIM, SIMV and REC.
bool CommandTakesOption(const std::string& command, const std::string& option) {
  if (option == "filter" || option == "exclude") {
    return true;
  }
  if (command == "SIM" || command == "REC") {
    return true;
  }
  return command == "SIMV" && option == "min_score";
}

/// Enum and boolean values are spelled in upper case by the uppercase defect; the others keep their case.
bool ValueFollowsCase(const std::string& option) {
  return option == "mode" || option == "fusion_method" || option == "adaptive" || option == "events_norm";
}

std::string TcpValue(const std::string& option) {
  if (option == "filter") {
    return "category:a";
  }
  if (option == "exclude") {
    return "item2";
  }
  if (option == "mode") {
    return "events";
  }
  if (option == "fusion_method") {
    return "rrf";
  }
  if (option == "adaptive") {
    return "on";
  }
  if (option == "events_norm") {
    return "popularity";
  }
  return "0.1";  // min_score
}

std::string JsonValue(const std::string& option) {
  if (option == "filter") {
    return R"("category:a")";
  }
  if (option == "exclude") {
    return R"(["item2"])";
  }
  if (option == "adaptive") {
    return "true";
  }
  if (option == "min_score") {
    return "0.1";
  }
  return "\"" + TcpValue(option) + "\"";
}

std::string TcpToken(const std::string& name, const MatrixRow& row) {
  const std::string option = row.option;
  std::string value = TcpValue(option);
  if (std::string(row.defect) == "uppercase" && ValueFollowsCase(option)) {
    value = Upper(value);
  }
  return name + "=" + value;
}

/// The name the row sends: misspelled, upper-cased or as is.
std::string SentName(const MatrixRow& row) {
  const std::string defect = row.defect;
  if (defect == "unknown_name") {
    return std::string(row.option) + "x";
  }
  if (defect == "uppercase") {
    return Upper(row.option);
  }
  return row.option;
}

std::string TcpLine(const MatrixRow& row) {
  const std::string command = row.command;
  const std::string option = row.option;
  const std::string defect = row.defect;
  std::string options;
  if (defect == "empty_element") {
    options = option == "filter" ? " filter=a:1,,b:2" : " exclude=a||b";
  } else if (defect == "duplicate") {
    options = " " + TcpToken(option, row) + " " + TcpToken(option, row);
  } else if (defect == "no_effect") {
    options = std::string(option == "events_norm" ? " mode=vectors " : " mode=events ") + TcpToken(option, row);
  } else {
    options = " " + TcpToken(SentName(row), row);
  }
  if (command == "SIM") {
    return "SIM q 5" + options;
  }
  if (command == "SIMV") {
    return "SIMV 5" + options + " 1 0 0";
  }
  if (command == "REC") {
    return "REC u 5" + options;
  }
  return "TOP 5" + options;
}

std::string HttpPath(const std::string& command) {
  return command == "SIM" ? "/sim" : command == "SIMV" ? "/simv" : command == "REC" ? "/rec" : "/top";
}

std::string HttpBody(const MatrixRow& row) {
  const std::string command = row.command;
  const std::string option = row.option;
  const std::string defect = row.defect;
  std::string body = command == "SIM"    ? R"({"id":"q","top_k":5)"
                     : command == "SIMV" ? R"({"vector":[1,0,0],"top_k":5)"
                     : command == "REC"  ? R"({"ctx":"u","top_k":5)"
                                         : R"({"top_k":5)";
  const auto member = [&](const std::string& name) { return ",\"" + name + "\":" + JsonValue(option); };
  if (defect == "empty_element") {
    body += option == "filter" ? R"(,"filter":"a:1,,b:2")" : R"(,"exclude":["a",""])";
  } else if (defect == "duplicate") {
    body += member(option) + member(option);
  } else if (defect == "no_effect") {
    body += std::string(option == "events_norm" ? R"(,"mode":"vectors")" : R"(,"mode":"events")") + member(option);
  } else {
    body += member(SentName(row));
  }
  return body + "}";
}

/// What a row must answer: accepted, or the syntax error text.
struct Expectation {
  bool accepted = false;
  std::string text;
};

Expectation ExpectationFor(const MatrixRow& row) {
  const bool tcp = IsTcp(row);
  const std::string command = row.command;
  const std::string option = row.option;
  const std::string defect = row.defect;

  // A repeated member fails while the body is read, before any field is checked for being known.
  if (!tcp && defect == "duplicate") {
    return {false, "Field given more than once: " + option};
  }
  // A name the command does not take, a misspelling and (on HTTP, where names are exact) an upper-case name.
  if (!CommandTakesOption(command, option) || defect == "unknown_name" || (!tcp && defect == "uppercase")) {
    if (tcp) {
      return {false, "Invalid " + command + " option: " + TcpToken(SentName(row), row)};
    }
    return {false, "Unknown field: " + SentName(row)};
  }
  if (defect == "duplicate") {
    return {false, "Duplicate " + command + " option: " + option};
  }
  if (defect == "no_effect") {
    if (option == "events_norm") {
      return {false, tcp ? "events_norm= applies only to mode=events or mode=fusion"
                         : "events_norm applies only to mode events or mode fusion"};
    }
    return {false, option + (tcp ? "= applies only to mode=fusion" : " applies only to mode fusion")};
  }
  if (defect == "empty_element") {
    return {false, option == "filter" ? "filter contains an empty condition" : "exclude contains an empty ID"};
  }
  return {true, ""};
}

}  // namespace

class StrictInputE2E : public NvecdTestFixture {
 protected:
  void SetUp() override {
    SetUpServer(3);
    server_->Stop();
    config_.api.http.enabled = true;
    config_.api.http.bind = "127.0.0.1";
    config_.api.http.port = 0;
    config_.security.requirepass = kPassword;
    config_.perf.max_query_bytes = 1024;
    server_ = std::make_unique<nvecd::server::NvecdServer>(config_);
    ASSERT_TRUE(server_->Start().has_value());
    port_ = server_->GetPort();
    ASSERT_GT(server_->GetHttpPort(), 0);

    // A query item, neighbours that carry metadata and events, and a context whose seed is the query item.
    TcpClient setup("127.0.0.1", port_);
    ASSERT_EQ(setup.SendCommand(std::string("AUTH ") + kPassword), "OK AUTH\r\n");
    for (const char* command :
         {"VECSET q 1.0 0.0 0.0", "VECSET it 0.9 0.1 0.0", "VECSET item2 0.8 0.2 0.0", "VECSET item3 0.7 0.3 0.0",
          "EVENT ctx1 ADD q 100", "EVENT ctx1 ADD it 90", "EVENT ctx1 ADD item2 80", "EVENT ctx1 ADD item3 70",
          "EVENT u ADD q 10", "METASET q category:a", "METASET it category:a,rank:1", "METASET item2 category:b,rank:2",
          "METASET item3 category:a,rank:3"}) {
      ASSERT_EQ(setup.SendCommand(command).rfind("OK ", 0), 0U) << command;
    }
  }

  void TearDown() override { TearDownServer(); }

  /// A TCP connection, authenticated unless @p credentials is false.
  std::unique_ptr<TcpClient> Tcp(bool credentials = true) {
    auto client = std::make_unique<TcpClient>("127.0.0.1", port_);
    if (credentials) {
      EXPECT_EQ(client->SendCommand(std::string("AUTH ") + kPassword), "OK AUTH\r\n");
    }
    return client;
  }

  HttpAnswer Http(const std::string& path, const std::string& body) {
    httplib::Client http("127.0.0.1", server_->GetHttpPort());
    http.set_bearer_token_auth(kPassword);
    auto response = http.Post(path, body, "application/json");
    EXPECT_TRUE(response) << path << " " << body;
    if (!response) {
      return {};
    }
    return {response->status, json::parse(response->body, nullptr, false)};
  }

  HttpAnswer HttpJson(const std::string& path, const json& body) { return Http(path, body.dump()); }

  /// Assert an HTTP refusal with @p code and @p text.
  static void ExpectHttpError(const HttpAnswer& answer, const std::string& code, const std::string& text,
                              const std::string& label = "") {
    EXPECT_EQ(answer.status, 400) << label << " " << answer.body.dump();
    ASSERT_TRUE(answer.body.is_object()) << label;
    EXPECT_EQ(answer.body.value("code", ""), code) << label;
    EXPECT_EQ(answer.body.value("error", ""), text) << label;
  }

  /// The ids a vector search from q answers under @p options (each preceded by a space).
  std::set<std::string> Matches(TcpClient& tcp, const std::string& options) {
    const std::string reply = tcp.SendCommand("SIM q 50 mode=vectors" + options);
    EXPECT_TRUE(IsSearchReply(reply)) << options << " -> " << reply;
    std::set<std::string> ids;
    for (const auto& [id, score] : ParseSimResults(reply)) {
      ids.insert(id);
    }
    return ids;
  }
};

TEST_F(StrictInputE2E, Matrix) {
  auto tcp = Tcp();
  for (const MatrixRow& row : kMatrix) {
    const Expectation expected = ExpectationFor(row);
    if (IsTcp(row)) {
      const std::string line = TcpLine(row);
      SCOPED_TRACE(line);
      const std::string reply = tcp->SendCommand(line);
      if (expected.accepted) {
        EXPECT_TRUE(IsSearchReply(reply)) << reply;
      } else {
        EXPECT_EQ(reply, ErrorLine("SYNTAX", expected.text));
      }
    } else {
      const std::string path = HttpPath(row.command);
      const std::string body = HttpBody(row);
      SCOPED_TRACE(path + " " + body);
      const HttpAnswer answer = Http(path, body);
      if (expected.accepted) {
        EXPECT_EQ(answer.status, 200) << answer.body.dump();
      } else {
        ExpectHttpError(answer, "SYNTAX", expected.text);
      }
    }
  }
}

TEST_F(StrictInputE2E, EventsNormAppliesToEventsAndFusionOnBothSurfaces) {
  auto tcp = Tcp();
  for (const char* command :
       {"SIM q 5 mode=events events_norm=popularity", "REC u 5 mode=events events_norm=popularity",
        "SIM q 5 mode=fusion events_norm=popularity", "SIM q 5 events_norm=popularity"}) {
    EXPECT_TRUE(IsSearchReply(tcp->SendCommand(command))) << command;
  }
  EXPECT_EQ(Http("/sim", R"({"id":"q","top_k":5,"mode":"events","events_norm":"popularity"})").status, 200);
  EXPECT_EQ(Http("/rec", R"({"ctx":"u","top_k":5,"mode":"events","events_norm":"popularity"})").status, 200);
  EXPECT_EQ(Http("/rec", R"({"ctx":"u","top_k":5,"mode":"fusion","events_norm":"popularity"})").status, 200);
  EXPECT_EQ(Http("/sim", R"({"id":"q","top_k":5,"events_norm":"popularity"})").status, 200);
}

TEST_F(StrictInputE2E, TcpIgnoresCaseOfNamesAndEnumValuesWhileHttpMatchesThemExactly) {
  auto tcp = Tcp();
  EXPECT_TRUE(IsSearchReply(tcp->SendCommand("SIM q 5 MODE=EVENTS EVENTS_NORM=POPULARITY")));
  EXPECT_TRUE(IsSearchReply(tcp->SendCommand("SIM q 5 Mode=Fusion Fusion_Method=RRF")));
  EXPECT_EQ(tcp->SendCommand("SIM q 5 MODE=Vectorz"),
            ErrorLine("ARG", "Invalid mode value: Vectorz (must be events, vectors or fusion)"));

  ExpectHttpError(Http("/sim", R"({"id":"q","top_k":5,"mode":"Vectors"})"), "ARG",
                  "Invalid mode value: Vectors (must be events, vectors or fusion)");
  ExpectHttpError(Http("/sim", R"({"id":"q","top_k":5,"MODE":"vectors"})"), "SYNTAX", "Unknown field: MODE");
}

TEST_F(StrictInputE2E, AnUnknownEventTypeIsTheSameArgumentErrorOnBothSurfaces) {
  auto tcp = Tcp();
  EXPECT_EQ(tcp->SendCommand("EVENT c Bogus i 10"),
            ErrorLine("ARG", "Invalid type value: Bogus (must be ADD, SET or DEL)"));
  ExpectHttpError(Http("/event", R"({"ctx":"c","id":"i","type":"Bogus","score":10})"), "ARG",
                  "Invalid type value: Bogus (must be ADD, SET or DEL)");
}

TEST_F(StrictInputE2E, TcpBooleanOptionsTakeEightSpellings) {
  auto tcp = Tcp();
  for (const char* spelling : {"TRUE", "On", "yes", "1", "false", "OFF", "No", "0"}) {
    const std::string command = std::string("SIM q 5 mode=fusion adaptive=") + spelling;
    EXPECT_TRUE(IsSearchReply(tcp->SendCommand(command))) << command;
  }
  const std::string allowed = "(must be true, false, on, off, yes, no, 1 or 0)";
  EXPECT_EQ(tcp->SendCommand("SIM q 5 mode=fusion adaptive=2"),
            ErrorLine("ARG", "Invalid adaptive value: 2 " + allowed));
  EXPECT_EQ(tcp->SendCommand("SIM q 5 mode=fusion adaptive="), ErrorLine("ARG", "Invalid adaptive value:  " + allowed));

  ExpectHttpError(Http("/sim", R"({"id":"q","top_k":5,"adaptive":"true"})"), "ARG",
                  "Field 'adaptive' must be a boolean");
}

TEST_F(StrictInputE2E, HttpRefusesARepeatedMemberAtEveryDepth) {
  struct Row {
    const char* path;
    const char* body;
    const char* name;
  };
  const Row rows[] = {
      {"/sim", R"({"id":"q","top_k":5,"top_k":6})", "top_k"},
      {"/sim", R"({"id":"q","top_k":5,"diversify":{"field":"category","limit":1,"limit":2}})", "diversify.limit"},
      {"/rec", R"({"ctx":"u","top_k":5,"explore":{"ratio":0.1,"ratio":0.2,"max_popularity":1}})", "explore.ratio"},
      {"/metaset", R"({"id":"it","metadata":{"k":1,"k":2}})", "metadata.k"},
      {"/sim", R"({"id":"q","top_k":5,"filter":{"k":1,"k":2}})", "filter.k"},
      {"/sim", R"({"id":"q","top_k":5,"filter":{"price":{"gt":1,"gt":2}}})", "filter.price.gt"},
      {"/events", R"({"events":[{"ctx":"c","id":"x","type":"ADD","score":1,"score":2}]})", "score"},
  };
  for (const Row& row : rows) {
    SCOPED_TRACE(std::string(row.path) + " " + row.body);
    ExpectHttpError(Http(row.path, row.body), "SYNTAX", std::string("Field given more than once: ") + row.name);
  }
}

TEST_F(StrictInputE2E, SetAndConfigVerifyShareRangeText) {
  auto tcp = Tcp();
  const std::string set_reply = tcp->SendCommand("SET memory.limit_mb 16777217");
  const std::string set_prefix = "ERROR ARG ";
  ASSERT_EQ(set_reply.rfind(set_prefix, 0), 0U) << set_reply;
  const std::string set_text = set_reply.substr(set_prefix.size(), set_reply.size() - set_prefix.size() - 2);
  EXPECT_EQ(set_text, "Invalid memory.limit_mb: 16777217 (must be 0 to 16777216)");

  {
    std::ofstream file(test_dir_ / "range.yaml");
    file << "memory:\n  limit_mb: 16777217\n";
  }
  const std::string verify_reply = tcp->SendCommand("CONFIG VERIFY " + (test_dir_ / "range.yaml").string());
  // The token is the class the server gives a configuration failure; the sentence is what must agree.
  const auto sentence_start = verify_reply.find(' ', std::string("ERROR ").size());
  ASSERT_EQ(verify_reply.rfind("ERROR ", 0), 0U) << verify_reply;
  ASSERT_NE(sentence_start, std::string::npos) << verify_reply;
  const std::string verify_text = verify_reply.substr(sentence_start + 1, verify_reply.size() - sentence_start - 3);
  EXPECT_EQ(verify_text, "Configuration validation failed: " + set_text);
}

TEST_F(StrictInputE2E, SetAndConfigVerifyShareEnumText) {
  auto tcp = Tcp();
  const std::string text = "Invalid logging.level value: verbose (must be trace, debug, info, warn or error)";
  EXPECT_EQ(tcp->SendCommand("SET logging.level verbose"), ErrorLine("ARG", text));

  {
    std::ofstream file(test_dir_ / "level.yaml");
    file << "logging:\n  level: verbose\n";
  }
  const std::string verify_reply = tcp->SendCommand("CONFIG VERIFY " + (test_dir_ / "level.yaml").string());
  ASSERT_EQ(verify_reply.rfind("ERROR ", 0), 0U) << verify_reply;
  EXPECT_NE(verify_reply.find("Configuration validation failed: " + text + "\r\n"), std::string::npos) << verify_reply;
}

class QuotingE2E : public StrictInputE2E {};

TEST_F(QuotingE2E, EveryPlaceCarriesEveryContent) {
  struct Content {
    const char* raw;
    const char* quoted;
  };
  const Content contents[] = {
      {"007", R"x("007")x"}, {"true", R"x("true")x"}, {"a b", R"x("a b")x"},   {"a,b", R"x("a,b")x"},
      {"a|b", R"x("a|b")x"}, {"a\"b", R"x("a\"b")x"}, {"a\\b", R"x("a\\b")x"}, {"", R"x("")x"},
  };
  auto tcp = Tcp();
  for (const Content& content : contents) {
    const std::string raw = content.raw;
    const std::string quoted = content.quoted;
    SCOPED_TRACE("content [" + raw + "]");

    // METASET value.
    ASSERT_EQ(tcp->SendCommand("METASET it k:" + quoted), "OK METASET\r\n");
    EXPECT_EQ(Matches(*tcp, " filter=k:" + quoted).count("it"), 1U);
    if (raw == "007" || raw == "true") {
      EXPECT_EQ(Matches(*tcp, " filter=k:" + raw).count("it"), 0U) << "an unquoted value is a number or a boolean";
    }

    // Filter value, stored as a JSON string.
    ASSERT_EQ(HttpJson("/metaset", json{{"id", "it"}, {"metadata", {{"k", raw}}}}).status, 200);
    EXPECT_EQ(Matches(*tcp, " filter=k:" + quoted).count("it"), 1U);
    ASSERT_EQ(tcp->SendCommand("METASET it").rfind("OK ", 0), 0U);

    // Exclude element: the id is written bare where ids are positional and quoted inside exclude=.
    if (raw == "a b") {
      EXPECT_EQ(tcp->SendCommand("SIM q 50 mode=vectors exclude=" + quoted),
                ErrorLine("ARG", "ID must not contain whitespace or control characters"));
    } else if (raw.empty()) {
      EXPECT_EQ(tcp->SendCommand("SIM q 50 mode=vectors exclude=" + quoted),
                ErrorLine("SYNTAX", "exclude contains an empty ID"));
    } else {
      ASSERT_EQ(tcp->SendCommand("VECSET " + raw + " 0.95 0.05 0.0"), "OK VECSET\r\n");
      EXPECT_EQ(Matches(*tcp, "").count(raw), 1U);
      EXPECT_EQ(Matches(*tcp, " exclude=" + quoted).count(raw), 0U);
    }
  }
}

TEST_F(QuotingE2E, QuoteOutsideAContextIsAByte) {
  auto tcp = Tcp();
  const std::string id = R"x(sku:"42")x";
  EXPECT_EQ(tcp->SendCommand("EVENT c ADD " + id + " 5"), "OK EVENT\r\n");
  EXPECT_EQ(tcp->SendCommand("VECSET " + id + " 0.95 0.05 0.0"), "OK VECSET\r\n");
  EXPECT_EQ(tcp->SendCommand("SIM " + id + " 5").rfind("OK RESULTS ", 0), 0U);
  EXPECT_EQ(tcp->SendCommand("METASET " + id + " k:v"), "OK METASET\r\n");
  EXPECT_EQ(Matches(*tcp, "").count(id), 1U) << "the id keeps its quote bytes";
  EXPECT_EQ(tcp->SendCommand("ITEMDEL " + id), "OK ITEMDEL\r\n");

  EXPECT_EQ(tcp->SendCommand(R"x(SIM it 5 mode="events")x"),
            ErrorLine("ARG", R"x(Invalid mode value: "events" (must be events, vectors or fusion))x"));

  // A quote after 'a' opens nothing, so the literal value written over HTTP matches.
  ASSERT_EQ(HttpJson("/metaset", json{{"id", "it"}, {"metadata", {{"k", R"x(a"b")x"}}}}).status, 200);
  EXPECT_EQ(Matches(*tcp, R"x( filter=k:a"b")x").count("it"), 1U);
}

TEST_F(QuotingE2E, SpacesAndEscapesStayInsideAQuote) {
  auto tcp = Tcp();
  ASSERT_EQ(tcp->SendCommand(R"x(METASET it title:"red shoes",q:"a\"b",s:"a\\b")x"), "OK METASET\r\n");
  EXPECT_EQ(Matches(*tcp, R"x( filter=title:"red shoes")x").count("it"), 1U);
  EXPECT_EQ(Matches(*tcp, R"x( filter=q:"a\"b")x").count("it"), 1U);
  EXPECT_EQ(Matches(*tcp, R"x( filter=s:"a\\b")x").count("it"), 1U);
  EXPECT_EQ(Matches(*tcp, R"x( filter=title:"red")x").count("it"), 0U);

  EXPECT_EQ(tcp->SendCommand(R"x(SIM q 5 filter=k:"a\nb")x"), ErrorLine("SYNTAX", "Invalid escape in quoted value"));
}

TEST_F(QuotingE2E, AQuoteMustEndTheValue) {
  auto tcp = Tcp();
  EXPECT_EQ(tcp->SendCommand(R"x(SIM q 5 filter=k:"a"b)x"), ErrorLine("SYNTAX", "Unexpected text after quoted value"));
  EXPECT_EQ(tcp->SendCommand(R"x(SIM q 5 filter=k:"a)x"), ErrorLine("SYNTAX", "Unterminated quoted value"));

  EXPECT_TRUE(IsSearchReply(tcp->SendCommand(R"x(SIM q 5 filter=k:"a",j:1)x")));
  EXPECT_TRUE(IsSearchReply(tcp->SendCommand(R"x(SIM q 5 filter=k:in("a"|"b"))x")));
  EXPECT_TRUE(IsSearchReply(tcp->SendCommand(R"x(SIM q 5 exclude="a"|b)x")));
}

TEST_F(QuotingE2E, KeysCannotBeQuoted) {
  auto tcp = Tcp();
  const std::string refused = ErrorLine("SYNTAX", "Quoted value is not allowed here");
  EXPECT_EQ(tcp->SendCommand(R"x(SIM q 5 filter="k":1)x"), refused);
  EXPECT_EQ(tcp->SendCommand(R"x(SIM q 5 filter=k:1,"j":2)x"), refused);
  EXPECT_EQ(tcp->SendCommand(R"x(METASET it "k":1)x"), refused);
  EXPECT_EQ(tcp->SendCommand(R"x(METASET it j:1,"k":2)x"), refused);

  EXPECT_TRUE(IsSearchReply(tcp->SendCommand(R"x(SIM q 5 filter=k:in("a"|"b"))x")));
  EXPECT_TRUE(IsSearchReply(tcp->SendCommand(R"x(SIM q 5 filter=k:nin("a"|"b"))x")));
}

TEST_F(QuotingE2E, AQuotedValueIsAString) {
  auto tcp = Tcp();
  ASSERT_EQ(tcp->SendCommand(R"x(METASET it k:"1")x"), "OK METASET\r\n");
  EXPECT_EQ(Matches(*tcp, " filter=k:1").count("it"), 0U);
  EXPECT_EQ(Matches(*tcp, R"x( filter=k:"1")x").count("it"), 1U);

  ASSERT_EQ(tcp->SendCommand(R"x(METASET it k:"")x"), "OK METASET\r\n");
  EXPECT_EQ(Matches(*tcp, R"x( filter=k:"")x").count("it"), 1U);
  EXPECT_EQ(Matches(*tcp, R"x( filter=k:in(""))x").count("it"), 1U);

  EXPECT_EQ(tcp->SendCommand(R"x(SIM q 5 exclude="")x"), ErrorLine("SYNTAX", "exclude contains an empty ID"));
}

TEST_F(QuotingE2E, SimvVectorFollowsAQuotedFilter) {
  auto tcp = Tcp();
  ASSERT_EQ(tcp->SendCommand(R"x(METASET it title:"red shoes")x"), "OK METASET\r\n");
  const std::string reply = tcp->SendCommand(R"x(SIMV 5 filter=title:"red shoes" 1.0 0.0 0.0)x");
  ASSERT_TRUE(IsSearchReply(reply)) << reply;
  const auto rows = ParseSimResults(reply);
  ASSERT_EQ(rows.size(), 1U) << reply;
  EXPECT_EQ(rows[0].first, "it");
}

TEST_F(QuotingE2E, ExplainSeedsQuoteSpecialIds) {
  auto tcp = Tcp();
  const std::vector<std::string> seeds = {"s|pipe", "s\"quote", "s\\slash", "s,comma"};
  for (const std::string& seed : seeds) {
    ASSERT_EQ(tcp->SendCommand("EVENT peers ADD " + seed + " 50"), "OK EVENT\r\n") << seed;
    ASSERT_EQ(tcp->SendCommand("EVENT reader ADD " + seed + " 50"), "OK EVENT\r\n") << seed;
  }
  ASSERT_EQ(tcp->SendCommand("EVENT peers ADD peer1 50"), "OK EVENT\r\n");

  const std::string reply = tcp->SendCommand("REC reader 10 mode=events explain=on");
  const auto parsed = nvecd::client::transport::ParseSearchResponse(reply);
  ASSERT_TRUE(parsed.has_value()) << reply;
  std::string peer_row;
  for (const std::string_view row : parsed->explain) {
    if (row.rfind("peer1 ", 0) == 0) {
      peer_row = std::string(row);
    }
  }
  ASSERT_FALSE(peer_row.empty()) << reply;

  const auto decoded = nvecd::client::transport::ExplainRowSeeds(peer_row);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message() << " in " << peer_row;
  EXPECT_EQ(std::set<std::string>(decoded->begin(), decoded->end()), std::set<std::string>(seeds.begin(), seeds.end()))
      << peer_row;
}

TEST_F(QuotingE2E, MetasetWithoutPairsClearsMetadata) {
  auto tcp = Tcp();
  ASSERT_EQ(tcp->SendCommand("METASET it k:v"), "OK METASET\r\n");
  EXPECT_EQ(Matches(*tcp, " filter=k:v").count("it"), 1U);
  ASSERT_EQ(tcp->SendCommand("METASET it"), "OK METASET\r\n");
  EXPECT_EQ(Matches(*tcp, " filter=k:v").count("it"), 0U);

  ASSERT_EQ(tcp->SendCommand("METASET it k:v"), "OK METASET\r\n");
  EXPECT_EQ(Http("/metaset", R"({"id":"it","metadata":{}})").status, 200);
  EXPECT_EQ(Matches(*tcp, " filter=k:v").count("it"), 0U);
}

TEST_F(QuotingE2E, DuplicateMetadataKeyIsRefused) {
  auto tcp = Tcp();
  EXPECT_EQ(tcp->SendCommand("METASET it k:1,k:2"), ErrorLine("SYNTAX", "Duplicate metadata key: k"));
  EXPECT_TRUE(IsSearchReply(tcp->SendCommand("SIM q 5 filter=price>1,price<5")));
}

TEST_F(QuotingE2E, EmptyPairAndEmptyInValue) {
  auto tcp = Tcp();
  EXPECT_EQ(tcp->SendCommand("METASET it k:1,,j:2"), ErrorLine("SYNTAX", "metadata contains an empty pair"));
  EXPECT_EQ(tcp->SendCommand("SIM q 5 filter=k:in(a||b)"), ErrorLine("SYNTAX", "in() contains an empty value"));
  EXPECT_EQ(tcp->SendCommand("SIM q 5 filter=k:nin(a||b)"), ErrorLine("SYNTAX", "in() contains an empty value"));
}

class TypedFilterE2E : public StrictInputE2E {
 protected:
  void SetUp() override {
    StrictInputE2E::SetUp();
    auto tcp = Tcp();
    struct Item {
      const char* id;
      const char* vector;
      json metadata;
    };
    const Item items[] = {
        {"t_a",
         "0.99 0.01 0.0",
         {{"price", 10}, {"category", "books"}, {"code", "007"}, {"active", true}, {"title", "red shoes"}}},
        {"t_b", "0.98 0.02 0.0", {{"price", 20}, {"category", "toys"}, {"code", 7}, {"active", false}}},
        {"t_c", "0.97 0.03 0.0", {{"price", 30}, {"category", "a,b"}, {"code", "x"}}},
    };
    for (const Item& item : items) {
      ASSERT_EQ(tcp->SendCommand(std::string("VECSET ") + item.id + " " + item.vector), "OK VECSET\r\n");
      ASSERT_EQ(HttpJson("/metaset", json{{"id", item.id}, {"metadata", item.metadata}}).status, 200) << item.id;
    }
  }

  /// The seeded items a search under the filter (given as JSON text) answers, or an empty set on a refusal.
  std::set<std::string> Seeded(const std::string& filter_json, int* status = nullptr) {
    const HttpAnswer answer = Http("/sim", R"({"id":"q","top_k":50,"mode":"vectors","filter":)" + filter_json + "}");
    if (status != nullptr) {
      *status = answer.status;
    }
    std::set<std::string> ids;
    if (answer.status == 200) {
      for (const auto& row : answer.body["results"]) {
        const std::string id = row["id"].get<std::string>();
        if (id.rfind("t_", 0) == 0) {
          ids.insert(id);
        }
      }
    }
    return ids;
  }

  using Ids = std::set<std::string>;
};

TEST_F(TypedFilterE2E, ADirectValueMeansEqualityAndKeepsItsJsonType) {
  EXPECT_EQ(Seeded(R"({"category":"books"})"), (Ids{"t_a"}));
  EXPECT_EQ(Seeded(R"({"code":"007"})"), (Ids{"t_a"}));
  EXPECT_EQ(Seeded(R"({"code":7})"), (Ids{"t_b"}));
  EXPECT_EQ(Seeded(R"({"active":true})"), (Ids{"t_a"}));
}

TEST_F(TypedFilterE2E, EveryOperatorIsAccepted) {
  const auto contains = [&](const std::string& filter, const Ids& present, const Ids& absent) {
    SCOPED_TRACE(filter);
    const Ids found = Seeded(filter);
    for (const std::string& id : present) {
      EXPECT_EQ(found.count(id), 1U) << id;
    }
    for (const std::string& id : absent) {
      EXPECT_EQ(found.count(id), 0U) << id;
    }
  };
  contains(R"({"price":{"ne":10}})", {"t_b", "t_c"}, {"t_a"});
  contains(R"({"price":{"gt":10}})", {"t_b", "t_c"}, {"t_a"});
  contains(R"({"price":{"ge":20}})", {"t_b", "t_c"}, {"t_a"});
  contains(R"({"price":{"lt":20}})", {"t_a"}, {"t_b", "t_c"});
  contains(R"({"price":{"le":20}})", {"t_a", "t_b"}, {"t_c"});
  contains(R"({"category":{"in":["books","toys"]}})", {"t_a", "t_b"}, {"t_c"});
  contains(R"({"category":{"nin":["books"]}})", {"t_b", "t_c"}, {"t_a"});
  contains(R"({"category":{"in":["a,b"]}})", {"t_c"}, {"t_a", "t_b"});
}

TEST_F(TypedFilterE2E, SeveralOperatorsOnOneKeyAndTogether) {
  EXPECT_EQ(Seeded(R"({"price":{"gt":10,"lt":30}})"), (Ids{"t_b"}));
  EXPECT_EQ(Seeded(R"({"price":{"gt":10},"category":"toys"})"), (Ids{"t_b"}));
}

TEST_F(TypedFilterE2E, AnEmptyFilterIsNoFilter) {
  for (const char* filter : {"{}", R"("")"}) {
    int status = 0;
    EXPECT_EQ(Seeded(filter, &status), (Ids{"t_a", "t_b", "t_c"})) << filter;
    EXPECT_EQ(status, 200) << filter;
  }
}

TEST_F(TypedFilterE2E, AStringFilterTakesTheQuotingOfTheTcpForm) {
  EXPECT_EQ(Seeded(R"("title:\"red shoes\"")"), (Ids{"t_a"}));
  EXPECT_EQ(Seeded(R"("category:\"a,b\"")"), (Ids{"t_c"}));
}

TEST_F(TypedFilterE2E, ValueErrorsAreArgumentErrors) {
  struct Row {
    const char* filter;
    const char* message;
  };
  const Row rows[] = {
      {R"({"k":{"xx":1}})", "Field 'filter.k' has an unknown operator: xx"},
      {R"({"k":{}})", "Field 'filter.k' has no operators"},
      {R"({"k":{"in":5}})", "Field 'filter.k.in' must be a non-empty array"},
      {R"({"k":{"in":[]}})", "Field 'filter.k.in' must be a non-empty array"},
      {R"({"k":{"nin":"a"}})", "Field 'filter.k.nin' must be a non-empty array"},
      {R"({"k":{"nin":[]}})", "Field 'filter.k.nin' must be a non-empty array"},
      {R"({"k":null})", "Field 'filter.k' must be a string, number or boolean"},
      {R"({"k":[1]})", "Field 'filter.k' must be a string, number or boolean"},
      {R"({"k":{"gt":null}})", "Field 'filter.k.gt' must be a string, number or boolean"},
      {R"({"k":{"gt":[1]}})", "Field 'filter.k.gt' must be a string, number or boolean"},
      {R"({"k":{"gt":{}}})", "Field 'filter.k.gt' must be a string, number or boolean"},
      {R"({"k":{"in":[null]}})", "Field 'filter.k.in' must be a string, number or boolean"},
      {"5", "Field 'filter' must be a string or an object"},
  };
  for (const Row& row : rows) {
    SCOPED_TRACE(row.filter);
    ExpectHttpError(Http("/sim", R"({"id":"q","top_k":5,"mode":"vectors","filter":)" + std::string(row.filter) + "}"),
                    "ARG", row.message);
  }
}

TEST_F(TypedFilterE2E, ARepeatedOperatorIsASyntaxError) {
  ExpectHttpError(Http("/sim", R"({"id":"q","top_k":5,"filter":{"k":{"gt":1,"gt":2}}})"), "SYNTAX",
                  "Field given more than once: filter.k.gt");
}
