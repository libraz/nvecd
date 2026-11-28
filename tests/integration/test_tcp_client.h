/**
 * @file test_tcp_client.h
 * @brief Shared TCP client helper for integration tests
 */

#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <csignal>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/protocol_transport.h"

/**
 * @brief Simple TCP client for integration tests
 *
 * SendCommand returns exactly one complete reply however the server's bytes
 * are segmented; bytes past the reply stay buffered for the next command.
 */
class TcpClient {
 public:
  TcpClient(const std::string& host, uint16_t port) {
    // Ignore SIGPIPE globally (safe for test processes)
    signal(SIGPIPE, SIG_IGN);  // NOLINT(cert-err33-c)

    sock_ = socket(AF_INET, SOCK_STREAM, 0);
    if (sock_ < 0) {
      throw std::runtime_error("Failed to create socket");
    }

    struct sockaddr_in server_addr {};
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &server_addr.sin_addr);

    if (connect(sock_, reinterpret_cast<struct sockaddr*>(&server_addr), sizeof(server_addr)) < 0) {
      close(sock_);
      throw std::runtime_error("Failed to connect");
    }

    // Set recv timeout to avoid blocking indefinitely
    struct timeval tv {};
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  }

  ~TcpClient() { Close(); }

  // Non-copyable
  TcpClient(const TcpClient&) = delete;
  TcpClient& operator=(const TcpClient&) = delete;

  void Close() {
    if (sock_ >= 0) {
      close(sock_);
      sock_ = -1;
    }
  }

  bool IsConnected() const { return sock_ >= 0; }

  std::string SendCommand(const std::string& command) {
    std::string request = command + "\r\n";
    send(sock_, request.c_str(), request.length(), 0);

    const auto frame = nvecd::client::transport::FrameForCommand(command, debug_mode_);
    nvecd::client::transport::ResponseScanner scanner(frame);
    while (true) {
      const auto length = nvecd::client::transport::ScanResponseLength(buffer_, scanner);
      if (length) {
        std::string response = buffer_.substr(0, *length);
        buffer_.erase(0, *length);
        if (!response.empty() && response.back() == '\n' && response.find('\n') == response.size() - 1) {
          const std::string_view body = nvecd::client::transport::LineText(response, 0, response.size());
          nvecd::client::transport::UpdateDebugMode(body, debug_mode_);
        }
        return response;
      }
      char chunk[65536];
      ssize_t received = recv(sock_, chunk, sizeof(chunk), 0);
      if (received <= 0) {
        // Closed or timed out: hand back whatever arrived so the caller can fail on it.
        std::string partial = std::move(buffer_);
        buffer_.clear();
        return partial;
      }
      buffer_.append(chunk, static_cast<size_t>(received));
    }
  }

 private:
  int sock_ = -1;
  std::string buffer_;
  bool debug_mode_ = false;
};

/**
 * @brief Parse SIM/SIMV results into id/score pairs
 * Format: "OK RESULTS N\r\nid1 score1\r\nid2 score2\r\n"
 */
inline std::vector<std::pair<std::string, float>> ParseSimResults(const std::string& response) {
  std::vector<std::pair<std::string, float>> results;
  std::istringstream stream(response);
  std::string line;

  // Skip "OK RESULTS N" header line
  if (!std::getline(stream, line)) {
    return results;
  }

  // Parse "id score" lines
  while (std::getline(stream, line)) {
    // Remove \r if present
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    auto space_pos = line.find(' ');
    if (space_pos != std::string::npos) {
      std::string id = line.substr(0, space_pos);
      float score = std::stof(line.substr(space_pos + 1));
      results.emplace_back(id, score);
    }
  }
  return results;
}

/**
 * @brief Get result count from SIM response
 */
inline int GetResultCount(const std::string& response) {
  // Format: "OK RESULTS N\r\n..."
  auto pos = response.find("RESULTS ");
  if (pos == std::string::npos) {
    return -1;
  }
  pos += 8;  // Skip "RESULTS "
  auto end_pos = response.find('\r', pos);
  if (end_pos == std::string::npos) {
    end_pos = response.find('\n', pos);
  }
  if (end_pos == std::string::npos) {
    return -1;
  }
  return std::stoi(response.substr(pos, end_pos - pos));
}

/**
 * @brief Extract a field value from an INFO or CACHE STATS response
 * Looks for "key: value" pattern and returns the value string
 */
inline std::string ParseResponseField(const std::string& response, const std::string& key) {
  std::string search = key + ": ";
  auto pos = response.find(search);
  if (pos == std::string::npos) {
    search = key + ":";
    pos = response.find(search);
    if (pos == std::string::npos) {
      return "";
    }
  }
  pos += search.length();
  auto end_pos = response.find('\n', pos);
  if (end_pos == std::string::npos) {
    end_pos = response.length();
  }
  std::string value = response.substr(pos, end_pos - pos);
  // Trim \r
  if (!value.empty() && value.back() == '\r') {
    value.pop_back();
  }
  // Trim leading space
  if (!value.empty() && value.front() == ' ') {
    value = value.substr(1);
  }
  return value;
}

inline bool ContainsOK(const std::string& response) {
  return response.find("OK") == 0;
}

/// True when the reply is an error line; the wire spelling is an `ERROR` prefix.
inline bool ContainsError(const std::string& response) {
  return response.compare(0, 5, "ERROR") == 0;
}
