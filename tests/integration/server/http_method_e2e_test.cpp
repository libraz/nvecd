/**
 * @file http_method_e2e_test.cpp
 * @brief HTTP methods, Content-Type and request shape through a real server
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "../test_server_fixture.h"
#include "../test_tcp_client.h"

namespace {

constexpr const char* kPassword = "s3cret";
constexpr const char* kSimBody = R"json({"id":"a","top_k":5,"mode":"vectors"})json";
constexpr const char* kMalformedBody = "{not json";
constexpr const char* kIgnoredGetBody = R"json({"ignored":true})json";

using nlohmann::json;

/// One reply read off a raw connection.
struct RawReply {
  int status = 0;
  std::map<std::string, std::string> headers;  ///< lower-case names
  std::string body;

  std::string Header(const std::string& name) const {
    const auto found = headers.find(name);
    return found == headers.end() ? std::string() : found->second;
  }
};

/// One request written byte by byte; nothing is added beyond what is set here.
struct RawRequest {
  std::string method;
  std::string target;
  std::string body;
  std::optional<std::string> content_type;
  bool token = true;
};

std::string Lower(std::string text) {
  for (char& ch : text) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return text;
}

std::string Trim(const std::string& text) {
  const auto first = text.find_first_not_of(" \t");
  if (first == std::string::npos) {
    return "";
  }
  return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

/// Sends @p wire on a fresh connection and reads until the server closes it.
RawReply Exchange(uint16_t port, const std::string& wire) {
  RawReply reply;
  const int sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0) {
    return reply;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  timeval timeout{};
  timeout.tv_sec = 5;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  std::string received;
  if (connect(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
    size_t sent = 0;
    while (sent < wire.size()) {
      const ssize_t count = send(sock, wire.data() + sent, wire.size() - sent, 0);
      if (count <= 0) {
        break;
      }
      sent += static_cast<size_t>(count);
    }
    char chunk[1024];
    ssize_t count = 0;
    while ((count = recv(sock, chunk, sizeof(chunk), 0)) > 0) {
      received.append(chunk, static_cast<size_t>(count));
    }
  }
  close(sock);

  const auto head_end = received.find("\r\n\r\n");
  if (head_end == std::string::npos) {
    return reply;
  }
  reply.body = received.substr(head_end + 4);
  const std::string head = received.substr(0, head_end);
  size_t line_end = head.find("\r\n");
  const std::string status_line = head.substr(0, line_end);
  const auto space = status_line.find(' ');
  if (space != std::string::npos) {
    reply.status = std::atoi(status_line.c_str() + space + 1);
  }
  while (line_end != std::string::npos) {
    const size_t start = line_end + 2;
    line_end = head.find("\r\n", start);
    const std::string line = head.substr(start, line_end == std::string::npos ? std::string::npos : line_end - start);
    const auto colon = line.find(':');
    if (colon != std::string::npos) {
      reply.headers[Lower(line.substr(0, colon))] = Trim(line.substr(colon + 1));
    }
  }
  return reply;
}

RawReply Send(uint16_t port, const RawRequest& request) {
  std::string wire = request.method + " " + request.target + " HTTP/1.1\r\n";
  wire += "Host: 127.0.0.1\r\nConnection: close\r\n";
  if (request.token) {
    wire += std::string("Authorization: Bearer ") + kPassword + "\r\n";
  }
  if (request.content_type) {
    wire += "Content-Type: " + *request.content_type + "\r\n";
  }
  wire += "Content-Length: " + std::to_string(request.body.size()) + "\r\n\r\n" + request.body;
  return Exchange(port, wire);
}

/// What the server owes for one request.
enum class BodyKind : uint8_t {
  kIgnored,    ///< not asserted (a HEAD refusal)
  kEmpty,      ///< no body at all
  kStatusOk,   ///< {"status":"ok",...}
  kErrorBody,  ///< exactly {"error":<text>,"code":<code>}
};

struct Expected {
  int status = 0;
  BodyKind body_kind = BodyKind::kIgnored;
  std::string error;
  std::string code;
  std::string allow;  ///< empty: no Allow header is expected
};

enum class Route : uint8_t { kGet, kRequired, kOptional };
enum class ContentType : uint8_t { kJson, kJsonCharset, kJsonUpper, kNone, kTextPlain };
enum class Body : uint8_t { kEmpty, kValid, kMalformed };

struct Row {
  Route route;
  const char* method;
  ContentType content_type;
  Body body;
};

// Pairwise over route, method, content type and body, with the triples of route, content type and body
// covered as well.
constexpr std::array<Row, 48> kRows = {{
    {Route::kGet, "POST", ContentType::kTextPlain, Body::kMalformed},
    {Route::kRequired, "HEAD", ContentType::kJsonCharset, Body::kEmpty},
    {Route::kOptional, "GET", ContentType::kJsonCharset, Body::kMalformed},
    {Route::kRequired, "DELETE", ContentType::kNone, Body::kValid},
    {Route::kOptional, "DELETE", ContentType::kJson, Body::kEmpty},
    {Route::kOptional, "HEAD", ContentType::kJsonUpper, Body::kValid},
    {Route::kRequired, "PUT", ContentType::kJson, Body::kMalformed},
    {Route::kOptional, "PATCH", ContentType::kNone, Body::kMalformed},
    {Route::kGet, "GET", ContentType::kJsonUpper, Body::kEmpty},
    {Route::kRequired, "POST", ContentType::kTextPlain, Body::kEmpty},
    {Route::kGet, "DELETE", ContentType::kJsonUpper, Body::kMalformed},
    {Route::kGet, "HEAD", ContentType::kNone, Body::kValid},
    {Route::kOptional, "PUT", ContentType::kTextPlain, Body::kValid},
    {Route::kOptional, "POST", ContentType::kJsonUpper, Body::kMalformed},
    {Route::kRequired, "GET", ContentType::kJson, Body::kValid},
    {Route::kGet, "HEAD", ContentType::kJson, Body::kMalformed},
    {Route::kOptional, "PATCH", ContentType::kJsonUpper, Body::kEmpty},
    {Route::kGet, "PATCH", ContentType::kJsonCharset, Body::kValid},
    {Route::kRequired, "PATCH", ContentType::kJsonUpper, Body::kEmpty},
    {Route::kRequired, "PATCH", ContentType::kJson, Body::kEmpty},
    {Route::kGet, "PUT", ContentType::kNone, Body::kEmpty},
    {Route::kRequired, "POST", ContentType::kJsonCharset, Body::kValid},
    {Route::kRequired, "GET", ContentType::kNone, Body::kEmpty},
    {Route::kGet, "PUT", ContentType::kJsonCharset, Body::kEmpty},
    {Route::kOptional, "POST", ContentType::kJson, Body::kValid},
    {Route::kRequired, "GET", ContentType::kTextPlain, Body::kMalformed},
    {Route::kOptional, "PATCH", ContentType::kTextPlain, Body::kValid},
    {Route::kOptional, "PUT", ContentType::kJsonUpper, Body::kMalformed},
    {Route::kOptional, "GET", ContentType::kJson, Body::kMalformed},
    {Route::kOptional, "DELETE", ContentType::kJsonCharset, Body::kEmpty},
    {Route::kOptional, "GET", ContentType::kNone, Body::kValid},
    {Route::kGet, "DELETE", ContentType::kJson, Body::kValid},
    {Route::kGet, "PATCH", ContentType::kJsonUpper, Body::kValid},
    {Route::kRequired, "POST", ContentType::kNone, Body::kMalformed},
    {Route::kRequired, "HEAD", ContentType::kTextPlain, Body::kValid},
    {Route::kGet, "PUT", ContentType::kNone, Body::kMalformed},
    {Route::kOptional, "GET", ContentType::kTextPlain, Body::kMalformed},
    {Route::kOptional, "HEAD", ContentType::kJsonCharset, Body::kValid},
    {Route::kOptional, "GET", ContentType::kNone, Body::kEmpty},
    {Route::kOptional, "DELETE", ContentType::kTextPlain, Body::kMalformed},
    {Route::kGet, "PATCH", ContentType::kJsonCharset, Body::kMalformed},
    {Route::kRequired, "GET", ContentType::kJsonUpper, Body::kMalformed},
    {Route::kRequired, "PATCH", ContentType::kJsonCharset, Body::kMalformed},
    {Route::kGet, "GET", ContentType::kTextPlain, Body::kValid},
    {Route::kRequired, "HEAD", ContentType::kJsonUpper, Body::kValid},
    {Route::kGet, "PATCH", ContentType::kTextPlain, Body::kEmpty},
    {Route::kOptional, "DELETE", ContentType::kTextPlain, Body::kEmpty},
    {Route::kGet, "POST", ContentType::kJson, Body::kEmpty},
}};

const char* RouteName(Route route) {
  switch (route) {
    case Route::kGet:
      return "Get";
    case Route::kRequired:
      return "Required";
    case Route::kOptional:
      return "Optional";
  }
  return "";
}

const char* ContentTypeName(ContentType type) {
  switch (type) {
    case ContentType::kJson:
      return "Json";
    case ContentType::kJsonCharset:
      return "JsonCharset";
    case ContentType::kJsonUpper:
      return "JsonUpper";
    case ContentType::kNone:
      return "None";
    case ContentType::kTextPlain:
      return "TextPlain";
  }
  return "";
}

const char* BodyName(Body body) {
  switch (body) {
    case Body::kEmpty:
      return "Empty";
    case Body::kValid:
      return "Valid";
    case Body::kMalformed:
      return "Malformed";
  }
  return "";
}

std::string RowName(size_t index, const Row& row) {
  const std::string number = std::to_string(index + 1);
  return "Row" + std::string(number.size() < 2 ? "0" : "") + number + "_" + RouteName(row.route) + "_" + row.method +
         "_" + ContentTypeName(row.content_type) + "_" + BodyName(row.body);
}

std::string TargetOf(Route route) {
  switch (route) {
    case Route::kGet:
      return "/ctxget?ctx=u";
    case Route::kRequired:
      return "/sim";
    case Route::kOptional:
      return "/cache/clear";
  }
  return "";
}

std::optional<std::string> ContentTypeValue(ContentType type) {
  switch (type) {
    case ContentType::kJson:
      return "application/json";
    case ContentType::kJsonCharset:
      return "application/json; charset=utf-8";
    case ContentType::kJsonUpper:
      return "Application/JSON";
    case ContentType::kNone:
      return std::nullopt;
    case ContentType::kTextPlain:
      return "text/plain";
  }
  return std::nullopt;
}

std::string BodyOf(const Row& row) {
  switch (row.body) {
    case Body::kEmpty:
      return "";
    case Body::kMalformed:
      return kMalformedBody;
    case Body::kValid:
      switch (row.route) {
        case Route::kGet:
          return kIgnoredGetBody;
        case Route::kRequired:
          return kSimBody;
        case Route::kOptional:
          return "{}";
      }
  }
  return "";
}

/// The one place the row's answer is worked out.
Expected Oracle(const Row& row) {
  const std::string method = row.method;
  const bool is_get_route = row.route == Route::kGet;
  const bool head = method == "HEAD";

  const bool registered = is_get_route ? (method == "GET" || head) : method == "POST";
  if (!registered) {
    Expected refused;
    refused.status = 405;
    refused.body_kind = head ? BodyKind::kIgnored : BodyKind::kErrorBody;
    refused.error = "Method Not Allowed";
    refused.code = "SYNTAX";
    refused.allow = is_get_route ? "GET, HEAD" : "POST";
    return refused;
  }

  Expected answer;
  if (is_get_route) {
    answer.status = 200;
    answer.body_kind = head ? BodyKind::kEmpty : BodyKind::kStatusOk;
    return answer;
  }

  const bool json_type = row.content_type != ContentType::kNone && row.content_type != ContentType::kTextPlain;
  if (row.body != Body::kEmpty && !json_type) {
    answer.status = 415;
    answer.body_kind = BodyKind::kErrorBody;
    answer.error = "Content-Type must be application/json";
    answer.code = "SYNTAX";
    return answer;
  }
  if (row.body == Body::kMalformed || (row.body == Body::kEmpty && row.route == Route::kRequired)) {
    answer.status = 400;
    answer.body_kind = BodyKind::kErrorBody;
    answer.error = "Invalid JSON body";
    answer.code = "SYNTAX";
    return answer;
  }
  answer.status = 200;
  answer.body_kind = BodyKind::kStatusOk;
  return answer;
}

void ExpectAnswer(const Expected& expected, const RawReply& reply) {
  EXPECT_EQ(reply.status, expected.status) << reply.body;
  EXPECT_EQ(reply.Header("allow"), expected.allow);
  switch (expected.body_kind) {
    case BodyKind::kIgnored:
      return;
    case BodyKind::kEmpty:
      EXPECT_TRUE(reply.body.empty()) << reply.body;
      return;
    case BodyKind::kStatusOk: {
      const json body = json::parse(reply.body, nullptr, false);
      ASSERT_TRUE(body.is_object()) << reply.body;
      EXPECT_EQ(body.value("status", ""), "ok") << reply.body;
      return;
    }
    case BodyKind::kErrorBody: {
      const json body = json::parse(reply.body, nullptr, false);
      ASSERT_TRUE(body.is_object()) << reply.body;
      EXPECT_EQ(body, (json{{"error", expected.error}, {"code", expected.code}})) << reply.body;
      return;
    }
  }
}

void ExpectError(const RawReply& reply, int status, const std::string& code, const std::string& error) {
  EXPECT_EQ(reply.status, status) << reply.body;
  const json body = json::parse(reply.body, nullptr, false);
  ASSERT_TRUE(body.is_object()) << reply.body;
  EXPECT_EQ(body, (json{{"error", error}, {"code", code}})) << reply.body;
}

void ExpectMethodNotAllowed(const RawReply& reply, const std::string& allow) {
  ExpectError(reply, 405, "SYNTAX", "Method Not Allowed");
  EXPECT_EQ(reply.Header("allow"), allow);
}

void ExpectNotFound(const RawReply& reply) {
  ExpectError(reply, 404, "NOTFOUND", "Not Found");
}

/// Calls and failures of one command group as /info reports them.
struct GroupCount {
  uint64_t calls = 0;
  uint64_t failed = 0;
};

}  // namespace

class HttpMethodContentTypeE2E : public NvecdTestFixture, public ::testing::WithParamInterface<Row> {
 protected:
  void SetUp() override {
    SetUpServer(3);
    server_->Stop();
    StartHttp([](nvecd::config::Config&) {});
    ASSERT_FALSE(HasFailure());
    Seed();
  }

  void TearDown() override { TearDownServer(); }

  /// Restarts the server with HTTP on an ephemeral port after @p adjust edits the configuration.
  void StartHttp(const std::function<void(nvecd::config::Config&)>& adjust) {
    if (server_) {
      server_->Stop();
    }
    config_.api.http.enabled = true;
    config_.api.http.bind = "127.0.0.1";
    config_.api.http.port = 0;
    config_.network.allow_cidrs = {"127.0.0.1/32"};
    config_.security.requirepass = kPassword;
    adjust(config_);
    server_ = std::make_unique<nvecd::server::NvecdServer>(config_);
    ASSERT_TRUE(server_->Start().has_value());
    port_ = server_->GetPort();
    ASSERT_GT(server_->GetHttpPort(), 0);
  }

  /// An item with a vector for /sim and a context for /ctxget.
  void Seed() {
    TcpClient setup("127.0.0.1", port_);
    ASSERT_EQ(setup.SendCommand(std::string("AUTH ") + kPassword), "OK AUTH\r\n");
    ASSERT_EQ(setup.SendCommand("VECSET a 1.0 0.0 0.0"), "OK VECSET\r\n");
    ASSERT_EQ(setup.SendCommand("EVENT u ADD a 1"), "OK EVENT\r\n");
  }

  RawReply Request(const std::string& method, const std::string& target, const std::string& body = "",
                   std::optional<std::string> content_type = std::nullopt, bool token = true) {
    return Send(server_->GetHttpPort(), {method, target, body, std::move(content_type), token});
  }

  RawReply JsonRequest(const std::string& method, const std::string& target, const std::string& body = "{}") {
    return Request(method, target, body, "application/json");
  }

  GroupCount Group(const std::string& name) {
    const RawReply reply = Request("GET", "/info");
    const json info = json::parse(reply.body, nullptr, false);
    EXPECT_TRUE(info.is_object()) << reply.body;
    if (!info.is_object() || !info.contains("commandstats") || !info["commandstats"].contains(name)) {
      return {};
    }
    return {info["commandstats"][name]["calls"].get<uint64_t>(), info["commandstats"][name]["failed"].get<uint64_t>()};
  }

  uint64_t FailedCommands() {
    const json info = json::parse(Request("GET", "/info").body, nullptr, false);
    EXPECT_TRUE(info.is_object() && info.contains("stats"));
    return info.is_object() && info.contains("stats") ? info["stats"].value("failed_commands", uint64_t{0}) : 0;
  }
};

TEST_P(HttpMethodContentTypeE2E, ReplyFollowsTheRow) {
  const Row row = GetParam();
  const RawReply reply = Request(row.method, TargetOf(row.route), BodyOf(row), ContentTypeValue(row.content_type));
  ExpectAnswer(Oracle(row), reply);
}

INSTANTIATE_TEST_SUITE_P(Pairwise, HttpMethodContentTypeE2E, ::testing::ValuesIn(kRows),
                         [](const ::testing::TestParamInfo<Row>& info) { return RowName(info.index, info.param); });

TEST_F(HttpMethodContentTypeE2E, OptionsWithoutCorsIsMethodNotAllowed) {
  ExpectMethodNotAllowed(Request("OPTIONS", "/sim"), "POST");
  ExpectMethodNotAllowed(Request("OPTIONS", "/ctxget?ctx=u"), "GET, HEAD");
}

TEST_F(HttpMethodContentTypeE2E, OptionsWithCorsIsThePreflight) {
  StartHttp([](nvecd::config::Config& config) { config.api.http.cors_enabled = true; });
  ASSERT_FALSE(HasFailure());

  const RawReply preflight = Request("OPTIONS", "/sim");
  EXPECT_EQ(preflight.status, 204);
  EXPECT_EQ(preflight.Header("access-control-allow-methods"), "GET, POST, OPTIONS");

  ExpectMethodNotAllowed(JsonRequest("PUT", "/sim"), "POST, OPTIONS");
  ExpectMethodNotAllowed(JsonRequest("POST", "/ctxget?ctx=u"), "GET, HEAD, OPTIONS");
}

TEST_F(HttpMethodContentTypeE2E, UnknownPathIsNotFoundForEveryMethod) {
  for (const char* method : {"GET", "POST", "PUT"}) {
    SCOPED_TRACE(method);
    ExpectNotFound(JsonRequest(method, "/nope"));
  }
}

TEST_F(HttpMethodContentTypeE2E, RemovedRoutes) {
  ExpectMethodNotAllowed(JsonRequest("DELETE", "/vecset", R"json({"id":"a"})json"), "POST");
  ExpectNotFound(JsonRequest("DELETE", "/context", R"json({"ctx":"u"})json"));
  ExpectNotFound(Request("GET", "/context?ctx=u"));
  ExpectNotFound(JsonRequest("DELETE", "/item", R"json({"id":"a"})json"));
  ExpectMethodNotAllowed(JsonRequest("POST", "/dump/info", R"json({"filepath":"x.nvec"})json"), "GET, HEAD");
  ExpectMethodNotAllowed(JsonRequest("POST", "/dump/verify", R"json({"filepath":"x.nvec"})json"), "GET, HEAD");
  ExpectNotFound(JsonRequest("POST", "/debug/on"));
  ExpectNotFound(JsonRequest("POST", "/debug/off"));
}

TEST_F(HttpMethodContentTypeE2E, TraceAndConnectOnAKnownPathAreMethodNotAllowed) {
  ExpectMethodNotAllowed(Exchange(server_->GetHttpPort(),
                                  "TRACE /sim HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                                  "Connection: close\r\nContent-Length: 0\r\n\r\n"),
                         "POST");
  // Unverified: assumes the request line of CONNECT is parsed with "/sim" as its path.
  ExpectMethodNotAllowed(Exchange(server_->GetHttpPort(),
                                  "CONNECT /sim HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                                  "Connection: close\r\nContent-Length: 0\r\n\r\n"),
                         "POST");
}

TEST_F(HttpMethodContentTypeE2E, MethodNotAllowedNeedsNoCredentialsAndIsNotACommand) {
  const GroupCount cache_before = Group("cache");
  const uint64_t failed_before = FailedCommands();

  const RawReply reply = Request("PUT", "/cache/clear", "", std::nullopt, /*token=*/false);
  ExpectMethodNotAllowed(reply, "POST");

  const GroupCount cache_after = Group("cache");
  EXPECT_EQ(cache_after.calls, cache_before.calls);
  EXPECT_EQ(cache_after.failed, cache_before.failed);
  EXPECT_EQ(FailedCommands(), failed_before);
}

TEST_F(HttpMethodContentTypeE2E, AclDeniedClientGets403BeforeItsRequestIsRead) {
  StartHttp([](nvecd::config::Config& config) { config.network.allow_cidrs = {"10.0.0.0/8"}; });
  ASSERT_FALSE(HasFailure());

  // The refusal is sent when the connection is accepted, so it arrives without a request and names no method.
  const RawReply reply = Exchange(server_->GetHttpPort(), "");
  EXPECT_EQ(reply.status, 403) << reply.body;
  EXPECT_EQ(reply.Header("allow"), "");
  EXPECT_EQ(reply.Header("connection"), "close");
  const json body = json::parse(reply.body, nullptr, false);
  ASSERT_TRUE(body.is_object()) << reply.body;
  EXPECT_EQ(body.value("code", ""), "NOPERM");
}

TEST_F(HttpMethodContentTypeE2E, PostRouteWithAQueryStringIsRefused) {
  ExpectError(JsonRequest("POST", "/sim?x=1", kSimBody), 400, "SYNTAX", "Unknown field: x");
}

TEST_F(HttpMethodContentTypeE2E, ContentTypeIsCheckedBeforeTheQueryString) {
  ExpectError(Request("POST", "/sim?x=1", kSimBody, "text/plain"), 415, "SYNTAX",
              "Content-Type must be application/json");
}

TEST_F(HttpMethodContentTypeE2E, UnsupportedMediaTypeIsCountedAsAFailedCommand) {
  const GroupCount before = Group("sim");
  const uint64_t failed_before = FailedCommands();

  ExpectError(Request("POST", "/sim", kSimBody, "text/plain"), 415, "SYNTAX", "Content-Type must be application/json");

  const GroupCount after = Group("sim");
  EXPECT_EQ(after.calls, before.calls + 1);
  EXPECT_EQ(after.failed, before.failed + 1);
  EXPECT_EQ(FailedCommands(), failed_before + 1);
}
