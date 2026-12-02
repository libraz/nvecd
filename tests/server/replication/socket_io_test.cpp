/**
 * @file socket_io_test.cpp
 * @brief Deadline-bounded frame I/O over a socketpair
 */

#include "server/replication/socket_io.h"

#include <gtest/gtest.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <future>
#include <thread>
#include <vector>

namespace nvecd::server::replication {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

/// Upper bound for anything a test expects to happen; never reached when the code is right.
constexpr milliseconds kWait{10000};

std::atomic<int> g_signals{0};

void CountSignal(int /*signo*/) {
  g_signals.fetch_add(1);
}

class ReplicationSocketIoTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds_), 0);
#ifdef SO_NOSIGPIPE
    const int on = 1;
    for (int fd : fds_) {
      ASSERT_EQ(::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)), 0);
    }
#endif
  }

  void TearDown() override {
    CloseWriter();
    if (fds_[0] >= 0) {
      ::close(fds_[0]);
    }
  }

  int reader() const { return fds_[0]; }
  int writer() const { return fds_[1]; }

  void CloseWriter() {
    if (fds_[1] >= 0) {
      ::close(fds_[1]);
      fds_[1] = -1;
    }
  }

  void Write(const uint8_t* data, size_t size) const {
    ASSERT_EQ(::send(writer(), data, size, 0), static_cast<ssize_t>(size));
  }

  /// Bytes queued on the reading end and not yet consumed.
  int Unread() const {
    int pending = -1;
    EXPECT_EQ(::ioctl(reader(), FIONREAD, &pending), 0);
    return pending;
  }

  /// Wait until the reader has consumed everything written so far, i.e. it is blocked waiting for more.
  bool WaitDrained() const {
    const auto deadline = Clock::now() + kWait;
    while (Unread() != 0) {
      if (Clock::now() >= deadline) {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }

  static std::vector<uint8_t> AckBytes(uint64_t applied_seq) {
    AckFrame ack;
    ack.applied_seq = applied_seq;
    ack.echo_time_us = 7;
    return EncodeFrame(ack);
  }

  static void SetLength(std::vector<uint8_t>& frame, uint32_t length) {
    for (size_t i = 0; i < 4; ++i) {
      frame[1 + i] = static_cast<uint8_t>((length >> (8 * i)) & 0xFFU);
    }
  }

  int fds_[2] = {-1, -1};
};

TEST_F(ReplicationSocketIoTest, SendAllAndReadFrameRoundTrip) {
  ASSERT_TRUE(SendAll(writer(), AckBytes(42)));
  auto frame = ReadFrame(reader(), Clock::now() + kWait);
  ASSERT_TRUE(frame) << frame.error().message();
  EXPECT_EQ(frame->type, FrameType::kAck);
  auto ack = DecodeAck(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(ack);
  EXPECT_EQ(ack->applied_seq, 42U);
  EXPECT_EQ(ack->echo_time_us, 7U);
}

TEST_F(ReplicationSocketIoTest, ReadFrameAssemblesShortReads) {
  const std::vector<uint8_t> bytes = AckBytes(9);
  auto pending = std::async(std::launch::async, [&] { return ReadFrame(reader(), Clock::now() + kWait); });

  // Part of the header, the rest of the header plus part of the payload, then the remainder; each piece is
  // consumed before the next is written, so every read returns short.
  const size_t cuts[] = {3, kFrameHeaderSize + 5, bytes.size()};
  size_t offset = 0;
  for (size_t cut : cuts) {
    Write(bytes.data() + offset, cut - offset);
    offset = cut;
    if (cut != bytes.size()) {
      ASSERT_TRUE(WaitDrained());
    }
  }
  auto frame = pending.get();
  ASSERT_TRUE(frame) << frame.error().message();
  EXPECT_EQ(frame->type, FrameType::kAck);
  auto ack = DecodeAck(frame->payload.data(), frame->payload.size());
  ASSERT_TRUE(ack);
  EXPECT_EQ(ack->applied_seq, 9U);
}

TEST_F(ReplicationSocketIoTest, ReadExactRetriesAfterEintr) {
  struct sigaction action {};
  action.sa_handler = CountSignal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;  // No SA_RESTART: a blocked poll returns EINTR.
  struct sigaction previous {};
  ASSERT_EQ(::sigaction(SIGUSR1, &action, &previous), 0);
  g_signals.store(0);

  std::promise<pthread_t> thread_id;
  auto thread_future = thread_id.get_future();
  std::array<uint8_t, 8> data{};
  auto pending = std::async(std::launch::async, [&] {
    thread_id.set_value(::pthread_self());
    return ReadExact(reader(), data.data(), data.size(), Clock::now() + kWait);
  });
  const pthread_t target = thread_future.get();

  // Half the bytes first; once they are consumed the reader is blocked waiting for the rest.
  const uint8_t bytes[] = {1, 2, 3, 4, 5, 6, 7, 8};
  Write(bytes, 4);
  ASSERT_TRUE(WaitDrained());
  for (int i = 1; i <= 3; ++i) {
    ASSERT_EQ(::pthread_kill(target, SIGUSR1), 0);
    const auto deadline = Clock::now() + kWait;
    while (g_signals.load() < i && Clock::now() < deadline) {
      std::this_thread::yield();
    }
    ASSERT_EQ(g_signals.load(), i);
  }
  Write(bytes + 4, 4);

  auto read = pending.get();
  ASSERT_EQ(::sigaction(SIGUSR1, &previous, nullptr), 0);
  ASSERT_TRUE(read) << read.error().message();
  for (size_t i = 0; i < data.size(); ++i) {
    EXPECT_EQ(data[i], bytes[i]);
  }
}

TEST_F(ReplicationSocketIoTest, DeadlineExpiryIsALostLink) {
  std::array<uint8_t, 4> data{};
  const auto started = Clock::now();
  auto read = ReadExact(reader(), data.data(), data.size(), started + milliseconds(50));
  const auto elapsed = Clock::now() - started;
  ASSERT_FALSE(read);
  EXPECT_EQ(read.error().code(), utils::ErrorCode::kReplicationLinkLost);
  EXPECT_GE(elapsed, milliseconds(50));
  EXPECT_LT(elapsed, kWait);

  // The deadline bounds a frame as a whole: a header with no payload behind it also expires.
  std::vector<uint8_t> bytes = AckBytes(1);
  Write(bytes.data(), kFrameHeaderSize);
  auto frame = ReadFrame(reader(), Clock::now() + milliseconds(50));
  ASSERT_FALSE(frame);
  EXPECT_EQ(frame.error().code(), utils::ErrorCode::kReplicationLinkLost);
}

TEST_F(ReplicationSocketIoTest, PeerClosingMidPayloadIsALostLink) {
  const std::vector<uint8_t> bytes = AckBytes(3);
  Write(bytes.data(), kFrameHeaderSize + 2);
  CloseWriter();
  auto frame = ReadFrame(reader(), Clock::now() + kWait);
  ASSERT_FALSE(frame);
  EXPECT_EQ(frame.error().code(), utils::ErrorCode::kReplicationLinkLost);
}

TEST_F(ReplicationSocketIoTest, PeerClosingMidHeaderIsALostLink) {
  const std::vector<uint8_t> bytes = AckBytes(3);
  Write(bytes.data(), kFrameHeaderSize - 4);
  CloseWriter();
  auto frame = ReadFrame(reader(), Clock::now() + kWait);
  ASSERT_FALSE(frame);
  EXPECT_EQ(frame.error().code(), utils::ErrorCode::kReplicationLinkLost);
}

TEST_F(ReplicationSocketIoTest, OversizedLengthIsRejectedBeforeThePayload) {
  std::vector<uint8_t> header = AckBytes(1);
  header.resize(kFrameHeaderSize);
  SetLength(header, kMaxFramePayload + 1);
  Write(header.data(), header.size());
  const uint8_t trailing[] = {0xA1, 0xA2, 0xA3};
  Write(trailing, sizeof(trailing));

  auto frame = ReadFrame(reader(), Clock::now() + kWait);
  ASSERT_FALSE(frame);
  EXPECT_EQ(frame.error().code(), utils::ErrorCode::kReplicationProtocolError);
  // Nothing past the header was consumed.
  EXPECT_EQ(Unread(), static_cast<int>(sizeof(trailing)));
}

TEST_F(ReplicationSocketIoTest, CrcMismatchIsAProtocolError) {
  std::vector<uint8_t> bytes = AckBytes(5);
  bytes.back() ^= 0xFFU;
  Write(bytes.data(), bytes.size());
  auto frame = ReadFrame(reader(), Clock::now() + kWait);
  ASSERT_FALSE(frame);
  EXPECT_EQ(frame.error().code(), utils::ErrorCode::kReplicationProtocolError);
}

TEST_F(ReplicationSocketIoTest, SendAllWritesPastTheSocketBuffer) {
  SnapshotChunkFrame chunk;
  chunk.data.assign(kStreamChunkBytes, 0x5A);
  const std::vector<uint8_t> bytes = EncodeFrame(chunk);
  auto pending = std::async(std::launch::async, [&] { return ReadFrame(reader(), Clock::now() + kWait); });
  ASSERT_TRUE(SendAll(writer(), bytes));
  auto frame = pending.get();
  ASSERT_TRUE(frame) << frame.error().message();
  EXPECT_EQ(frame->type, FrameType::kSnapshotChunk);
  EXPECT_EQ(frame->payload.size(), bytes.size() - kFrameHeaderSize);
}

TEST_F(ReplicationSocketIoTest, SendAllToAClosedPeerIsALostLink) {
  ::close(fds_[0]);
  fds_[0] = -1;
  auto sent = SendAll(writer(), AckBytes(1));
  ASSERT_FALSE(sent);
  EXPECT_EQ(sent.error().code(), utils::ErrorCode::kReplicationLinkLost);
}

}  // namespace
}  // namespace nvecd::server::replication
