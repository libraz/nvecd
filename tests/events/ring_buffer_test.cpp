/**
 * @file ring_buffer_test.cpp
 * @brief Unit tests for RingBuffer
 */

#include "events/ring_buffer.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace nvecd::events {
namespace {

// ============================================================================
// Basic Operations
// ============================================================================

TEST(RingBufferTest, ConstructEmpty) {
  RingBuffer<int> buf(5);
  EXPECT_EQ(buf.Size(), 0);
  EXPECT_EQ(buf.Capacity(), 5);
  EXPECT_TRUE(buf.GetAll().empty());
}

TEST(RingBufferTest, PushSingleElement) {
  RingBuffer<int> buf(5);
  buf.Push(42);

  EXPECT_EQ(buf.Size(), 1);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 1);
  EXPECT_EQ(all[0], 42);
}

TEST(RingBufferTest, PushMultipleElements) {
  RingBuffer<int> buf(5);
  buf.Push(1);
  buf.Push(2);
  buf.Push(3);

  EXPECT_EQ(buf.Size(), 3);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0], 1);
  EXPECT_EQ(all[1], 2);
  EXPECT_EQ(all[2], 3);
}

TEST(RingBufferTest, PushToCapacity) {
  RingBuffer<int> buf(3);
  buf.Push(1);
  buf.Push(2);
  buf.Push(3);

  EXPECT_EQ(buf.Size(), 3);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0], 1);
  EXPECT_EQ(all[1], 2);
  EXPECT_EQ(all[2], 3);
}

// ============================================================================
// Overwrite Behavior
// ============================================================================

TEST(RingBufferTest, PushAndOverwrite) {
  RingBuffer<int> buf(3);
  buf.Push(1);
  buf.Push(2);
  buf.Push(3);
  buf.Push(4);  // Should overwrite oldest (1)

  EXPECT_EQ(buf.Size(), 3);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0], 2);
  EXPECT_EQ(all[1], 3);
  EXPECT_EQ(all[2], 4);
}

TEST(RingBufferTest, MultipleOverwrites) {
  RingBuffer<int> buf(3);
  for (int i = 1; i <= 10; ++i) {
    buf.Push(i);
  }

  EXPECT_EQ(buf.Size(), 3);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0], 8);
  EXPECT_EQ(all[1], 9);
  EXPECT_EQ(all[2], 10);
}

TEST(RingBufferTest, CompleteOverwriteCycle) {
  RingBuffer<int> buf(3);
  // Fill buffer
  buf.Push(1);
  buf.Push(2);
  buf.Push(3);
  // Overwrite exactly one cycle (3 more elements)
  buf.Push(4);
  buf.Push(5);
  buf.Push(6);

  EXPECT_EQ(buf.Size(), 3);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0], 4);
  EXPECT_EQ(all[1], 5);
  EXPECT_EQ(all[2], 6);
}

// ============================================================================
// Clear Operation
// ============================================================================

TEST(RingBufferTest, ClearEmptyBuffer) {
  RingBuffer<int> buf(5);
  buf.Clear();
  EXPECT_EQ(buf.Size(), 0);
  EXPECT_TRUE(buf.GetAll().empty());
}

TEST(RingBufferTest, ClearPartialBuffer) {
  RingBuffer<int> buf(5);
  buf.Push(1);
  buf.Push(2);
  buf.Clear();

  EXPECT_EQ(buf.Size(), 0);
  EXPECT_EQ(buf.Capacity(), 5);
  EXPECT_TRUE(buf.GetAll().empty());

  // Can reuse after clear
  buf.Push(10);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 1);
  EXPECT_EQ(all[0], 10);
}

TEST(RingBufferTest, ClearFullBuffer) {
  RingBuffer<int> buf(3);
  buf.Push(1);
  buf.Push(2);
  buf.Push(3);
  buf.Clear();

  EXPECT_EQ(buf.Size(), 0);
  EXPECT_TRUE(buf.GetAll().empty());
}

// ============================================================================
// Edge Cases
// ============================================================================

TEST(RingBufferTest, CapacityOne) {
  RingBuffer<int> buf(1);
  buf.Push(1);
  EXPECT_EQ(buf.Size(), 1);

  buf.Push(2);
  EXPECT_EQ(buf.Size(), 1);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 1);
  EXPECT_EQ(all[0], 2);
}

TEST(RingBufferTest, LargeCapacity) {
  const size_t capacity = 1000;
  RingBuffer<int> buf(capacity);

  for (size_t i = 0; i < capacity; ++i) {
    buf.Push(static_cast<int>(i));
  }

  EXPECT_EQ(buf.Size(), capacity);
  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), capacity);
  for (size_t i = 0; i < capacity; ++i) {
    EXPECT_EQ(all[i], static_cast<int>(i));
  }
}

// ============================================================================
// Non-POD Types
// ============================================================================

TEST(RingBufferTest, StringType) {
  RingBuffer<std::string> buf(3);
  buf.Push("hello");
  buf.Push("world");
  buf.Push("foo");

  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0], "hello");
  EXPECT_EQ(all[1], "world");
  EXPECT_EQ(all[2], "foo");

  buf.Push("bar");  // Overwrite "hello"
  all = buf.GetAll();
  ASSERT_EQ(all.size(), 3);
  EXPECT_EQ(all[0], "world");
  EXPECT_EQ(all[1], "foo");
  EXPECT_EQ(all[2], "bar");
}

struct TestStruct {
  int id;
  std::string name;

  bool operator==(const TestStruct& other) const { return id == other.id && name == other.name; }
};

TEST(RingBufferTest, StructType) {
  RingBuffer<TestStruct> buf(2);
  buf.Push({1, "alice"});
  buf.Push({2, "bob"});

  auto all = buf.GetAll();
  ASSERT_EQ(all.size(), 2);
  EXPECT_EQ(all[0].id, 1);
  EXPECT_EQ(all[0].name, "alice");
  EXPECT_EQ(all[1].id, 2);
  EXPECT_EQ(all[1].name, "bob");

  buf.Push({3, "charlie"});  // Overwrite {1, "alice"}
  all = buf.GetAll();
  ASSERT_EQ(all.size(), 2);
  EXPECT_EQ(all[0].id, 2);
  EXPECT_EQ(all[1].id, 3);
}

TEST(RingBufferTest, RemoveIfKeepsOrder) {
  RingBuffer<int> buf(4);
  for (int value = 1; value <= 6; ++value) {
    buf.Push(value);  // wrapped: holds 3 4 5 6
  }

  EXPECT_EQ(buf.RemoveIf([](int value) { return value % 2 == 0; }), 2U);
  EXPECT_EQ(buf.GetAll(), (std::vector<int>{3, 5}));
  EXPECT_EQ(buf.Size(), 2U);

  EXPECT_EQ(buf.RemoveIf([](int value) { return value > 100; }), 0U);
  EXPECT_EQ(buf.GetAll(), (std::vector<int>{3, 5}));

  // Eviction resumes from the oldest survivor once the buffer fills again.
  buf.Push(7);
  buf.Push(8);
  EXPECT_EQ(buf.GetAll(), (std::vector<int>{3, 5, 7, 8}));
  buf.Push(9);
  EXPECT_EQ(buf.GetAll(), (std::vector<int>{5, 7, 8, 9}));

  EXPECT_EQ(buf.RemoveIf([](int /*value*/) { return true; }), 4U);
  EXPECT_TRUE(buf.GetAll().empty());
  buf.Push(10);
  EXPECT_EQ(buf.GetAll(), (std::vector<int>{10}));
}

/// Element that counts copies and moves of it separately, constructions and assignments alike.
struct CopyCounted {
  static int copies;
  static int moves;
  int value = 0;

  CopyCounted() = default;
  explicit CopyCounted(int initial) : value(initial) {}
  CopyCounted(const CopyCounted& other) : value(other.value) { ++copies; }
  CopyCounted(CopyCounted&& other) noexcept : value(other.value) { ++moves; }
  CopyCounted& operator=(const CopyCounted& other) {
    value = other.value;
    ++copies;
    return *this;
  }
  CopyCounted& operator=(CopyCounted&& other) noexcept {
    value = other.value;
    ++moves;
    return *this;
  }
  ~CopyCounted() = default;
};

int CopyCounted::copies = 0;
int CopyCounted::moves = 0;

std::vector<int> Values(const RingBuffer<CopyCounted>& buf) {
  std::vector<int> values;
  buf.ForEach([&](const CopyCounted& item) { values.push_back(item.value); });
  return values;
}

TEST(RingBufferTest, RemoveIfWithoutMatchLeavesBufferUntouched) {
  RingBuffer<CopyCounted> buf(4);
  for (int value = 1; value <= 6; ++value) {
    buf.Push(CopyCounted(value));  // wrapped: holds 3 4 5 6
  }

  CopyCounted::copies = 0;
  CopyCounted::moves = 0;
  EXPECT_EQ(buf.RemoveIf([](const CopyCounted& item) { return item.value > 100; }), 0U);
  EXPECT_EQ(CopyCounted::copies, 0);
  EXPECT_EQ(CopyCounted::moves, 0);

  std::vector<int> values;
  buf.ForEach([&](const CopyCounted& item) { values.push_back(item.value); });
  EXPECT_EQ(values, (std::vector<int>{3, 4, 5, 6}));
  EXPECT_EQ(buf.Size(), 4U);

  // A match found past the wrap point still compacts in order.
  EXPECT_EQ(buf.RemoveIf([](const CopyCounted& item) { return item.value == 6; }), 1U);
  values.clear();
  buf.ForEach([&](const CopyCounted& item) { values.push_back(item.value); });
  EXPECT_EQ(values, (std::vector<int>{3, 4, 5}));
}

TEST(RingBufferTest, RemoveIfCompactsWithoutCopying) {
  // Full with a wrapped head: holds 4 5 6 7 8, oldest at slot 3.
  RingBuffer<CopyCounted> wrapped(5);
  for (int value = 1; value <= 8; ++value) {
    wrapped.Push(CopyCounted(value));
  }
  CopyCounted::copies = 0;
  EXPECT_EQ(wrapped.RemoveIf([](const CopyCounted& item) { return item.value % 2 == 0; }), 3U);
  EXPECT_EQ(CopyCounted::copies, 0);
  EXPECT_EQ(Values(wrapped), (std::vector<int>{5, 7}));
  EXPECT_EQ(wrapped.Size(), 2U);

  // Not full: holds 1 2 3 4.
  RingBuffer<CopyCounted> partial(6);
  for (int value = 1; value <= 4; ++value) {
    partial.Push(CopyCounted(value));
  }
  CopyCounted::copies = 0;
  EXPECT_EQ(partial.RemoveIf([](const CopyCounted& item) { return item.value == 2; }), 1U);
  EXPECT_EQ(CopyCounted::copies, 0);
  EXPECT_EQ(Values(partial), (std::vector<int>{1, 3, 4}));

  // A push after a removal lands after the survivors.
  wrapped.Push(CopyCounted(9));
  EXPECT_EQ(Values(wrapped), (std::vector<int>{5, 7, 9}));
}

}  // namespace
}  // namespace nvecd::events
