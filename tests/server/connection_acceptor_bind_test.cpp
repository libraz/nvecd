/**
 * @file connection_acceptor_bind_test.cpp
 * @brief Bind failure classification for the TCP and replication listeners
 *
 * A listener that cannot bind must say why. A port already held by another
 * server and an address that is no IPv4 literal are different operational
 * problems with different fixes, so they must not collapse into one code.
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <string>

#include "server/connection_acceptor.h"
#include "server/listener_errors.h"
#include "server/server_types.h"
#include "utils/error.h"

namespace {

class ConnectionAcceptorBindTest : public ::testing::Test {
 protected:
  /// TCP config on an ephemeral port, so the test never depends on a fixed one.
  static nvecd::server::ServerConfig MakeTcpConfig() {
    nvecd::server::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.max_connections = 10;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    return config;
  }
};

TEST_F(ConnectionAcceptorBindTest, SecondAcceptorOnTheSamePortReportsAddressInUse) {
  nvecd::server::ConnectionAcceptor first(MakeTcpConfig());

  auto started = first.Start();
  ASSERT_TRUE(started.has_value()) << "Start failed: " << started.error().message();
  const uint16_t port = first.GetPort();
  ASSERT_GT(port, 0) << "Acceptor did not report a bound port";

  auto duplicate_config = MakeTcpConfig();
  duplicate_config.port = port;
  nvecd::server::ConnectionAcceptor duplicate(duplicate_config);

  auto conflict = duplicate.Start();
  ASSERT_FALSE(conflict.has_value()) << "Second acceptor bound port " << port << " already held by the first";
  EXPECT_EQ(conflict.error().code(), nvecd::utils::ErrorCode::kNetworkAddressInUse) << conflict.error().to_string();
  EXPECT_EQ(conflict.error().message(),
            "Failed to bind to 127.0.0.1:" + std::to_string(port) + " (another server is listening on this address)");
  EXPECT_FALSE(duplicate.IsRunning());

  EXPECT_TRUE(first.IsRunning());
  first.Stop();
}

TEST_F(ConnectionAcceptorBindTest, BindAddressThatIsNoIPv4LiteralIsNotReportedAsAPortConflict) {
  for (const std::string host : {"not-an-address", "localhost", "::1", ""}) {
    auto config = MakeTcpConfig();
    config.host = host;
    nvecd::server::ConnectionAcceptor acceptor(config);

    auto started = acceptor.Start();
    ASSERT_FALSE(started.has_value()) << host;
    EXPECT_EQ(started.error().code(), nvecd::utils::ErrorCode::kNetworkInvalidBindAddress)
        << started.error().to_string();
    EXPECT_EQ(started.error().message(), "Invalid bind address: " + host);
    EXPECT_FALSE(acceptor.IsRunning()) << host;
  }
}

TEST(ListenerErrorTest, BindFailureTextNamesTheAddressAndTheCause) {
  auto denied = nvecd::server::listener_error::BindFailed("127.0.0.1", 80, EACCES);
  EXPECT_EQ(denied.code(), nvecd::utils::ErrorCode::kNetworkBindFailed);
  EXPECT_EQ(denied.message(), "Failed to bind to 127.0.0.1:80: Permission denied");

  // The HTTP listener library may fail without setting errno; the text then ends at the address.
  auto unexplained = nvecd::server::listener_error::BindFailed("127.0.0.1", 80, 0);
  EXPECT_EQ(unexplained.code(), nvecd::utils::ErrorCode::kNetworkBindFailed);
  EXPECT_EQ(unexplained.message(), "Failed to bind to 127.0.0.1:80");

  // A Unix socket names its path where an address and port would go.
  auto socket_denied = nvecd::server::listener_error::BindFailed("/run/nvecd/nvecd.sock", EACCES);
  EXPECT_EQ(socket_denied.code(), nvecd::utils::ErrorCode::kNetworkBindFailed);
  EXPECT_EQ(socket_denied.message(), "Failed to bind to /run/nvecd/nvecd.sock: Permission denied");
}

}  // namespace
