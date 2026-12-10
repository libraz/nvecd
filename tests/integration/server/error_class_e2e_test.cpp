/**
 * @file error_class_e2e_test.cpp
 * @brief Every error reply carries its class token, the same one on TCP and HTTP
 */

#include <gtest/gtest.h>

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

const std::set<std::string>& KnownTokens() {
  static const std::set<std::string> tokens = {
      "ARG",         "SYNTAX",        "NOTFOUND",    "GONE",     "NOAUTH",    "WRONGPASS", "NOPERM",
      "CONFLICT",    "SNAPSHOT_BUSY", "CORRUPT",     "TOOLARGE", "RATELIMIT", "LOADING",   "READONLY",
      "PERSISTENCE", "NOMEMORY",      "SERVER_BUSY", "SHUTDOWN", "INTERNAL",
  };
  return tokens;
}

/// The word after "ERROR " in a one-line error reply, or empty when the reply is not one.
std::string TcpToken(const std::string& reply) {
  const std::string prefix = "ERROR ";
  if (reply.rfind(prefix, 0) != 0) {
    return "";
  }
  const auto end = reply.find_first_of(" \r\n", prefix.size());
  return reply.substr(prefix.size(), end == std::string::npos ? std::string::npos : end - prefix.size());
}

/// One failure provoked on both surfaces.
struct ParityCase {
  std::string token;
  int status;
  std::string tcp_command;
  std::string http_path;
  std::string http_body;
  bool http_credentials;
};

/// Failures with the same cause on TCP and HTTP; statuses follow the class table.
std::vector<ParityCase> ParityCases() {
  return {
      {"ARG", 400, "VECSET short 1.0 0.0", "/vecset", R"({"id":"short","vector":[1.0,0.0]})", true},
      {"NOTFOUND", 404, "DUMP LOAD missing.nvec", "/dump/load", R"({"filepath":"missing.nvec"})", true},
      {"GONE", 410, "VECSET gone 1.0 0.0 0.0", "/vecset", R"({"id":"gone","vector":[1.0,0.0,0.0]})", true},
      {"NOAUTH", 401, "VECSET open 1.0 0.0 0.0", "/vecset", R"({"id":"open","vector":[1.0,0.0,0.0]})", false},
      {"CONFLICT", 409, "REPLICATION PROMOTE", "/replication/promote", "{}", true},
      {"CORRUPT", 422, "DUMP LOAD broken.nvec", "/dump/load", R"({"filepath":"broken.nvec"})", true},
  };
}

}  // namespace

class ErrorClassE2E : public NvecdTestFixture {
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

    // A fixed dimension for ARG, a deleted id for GONE and an unreadable snapshot for CORRUPT.
    TcpClient setup("127.0.0.1", port_);
    ASSERT_EQ(setup.SendCommand(std::string("AUTH ") + kPassword), "OK AUTH\r\n");
    ASSERT_EQ(setup.SendCommand("VECSET pinned 1.0 0.0 0.0"), "OK VECSET\r\n");
    ASSERT_EQ(setup.SendCommand("EVENT c ADD gone 1"), "OK EVENT\r\n");
    ASSERT_EQ(setup.SendCommand("ITEMDEL gone"), "OK ITEMDEL\r\n");
    std::ofstream(test_dir_ / "broken.nvec") << "not a snapshot";
    // Private, so DUMP LOAD refuses the content rather than the mode whatever the umask.
    fs::permissions(test_dir_ / "broken.nvec", fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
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

  httplib::Result Post(const std::string& path, const std::string& body, bool credentials) {
    httplib::Client http("127.0.0.1", server_->GetHttpPort());
    if (credentials) {
      http.set_bearer_token_auth(kPassword);
    }
    return http.Post(path, body, "application/json");
  }
};

TEST_F(ErrorClassE2E, EveryErrorLineCarriesAKnownToken) {
  struct TcpCase {
    std::string token;
    std::string command;
    bool credentials;
  };
  std::vector<TcpCase> cases;
  for (const ParityCase& parity : ParityCases()) {
    cases.push_back({parity.token, parity.tcp_command, parity.http_credentials});
  }
  cases.push_back({"SYNTAX", "BOGUS", true});
  cases.push_back({"WRONGPASS", "AUTH wrong", false});

  for (const TcpCase& test_case : cases) {
    SCOPED_TRACE(test_case.command);
    auto client = Tcp(test_case.credentials);
    const std::string reply = client->SendCommand(test_case.command);
    const std::string token = TcpToken(reply);
    EXPECT_EQ(KnownTokens().count(token), 1U) << reply;
    EXPECT_EQ(token, test_case.token) << reply;
  }

  // An over-long request line is refused before it is parsed, and the connection closes.
  auto client = Tcp();
  const std::string reply = client->SendCommand("VECSET long " + std::string(2048, 'x'));
  EXPECT_EQ(TcpToken(reply), "TOOLARGE") << reply;
}

TEST_F(ErrorClassE2E, HttpCodeMatchesTheTcpToken) {
  for (const ParityCase& test_case : ParityCases()) {
    SCOPED_TRACE(test_case.http_path + " " + test_case.http_body);
    auto client = Tcp(test_case.http_credentials);
    const std::string tcp_token = TcpToken(client->SendCommand(test_case.tcp_command));

    const auto response = Post(test_case.http_path, test_case.http_body, test_case.http_credentials);
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, test_case.status) << response->body;
    const auto body = nlohmann::json::parse(response->body, nullptr, false);
    ASSERT_TRUE(body.is_object()) << response->body;
    ASSERT_TRUE(body.contains("code")) << response->body;
    EXPECT_EQ(body["code"], test_case.token) << response->body;
    EXPECT_EQ(body["code"], tcp_token) << response->body;
    ASSERT_TRUE(body.contains("error")) << response->body;
    const std::string error = body["error"];
    EXPECT_NE(error.rfind(test_case.token + " ", 0), 0U) << "the token is repeated in the text: " << error;
  }
}
