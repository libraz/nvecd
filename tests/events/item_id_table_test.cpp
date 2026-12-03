/**
 * @file item_id_table_test.cpp
 * @brief ItemIdTable checked against a std::unordered_map of reference counts over fixed-seed random sequences
 */

#include "events/item_id_table.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "../utils/heap_probe.h"

namespace nvecd::events {
namespace {

std::string NameOf(uint32_t index) {
  // Both inline-buffer and heap-allocated lengths.
  return index % 3 == 0 ? "i" + std::to_string(index) : "item-with-a-longer-name-" + std::to_string(index);
}

TEST(ItemIdTableTest, AcquireAssignsDenseIdsAndCountsReferences) {
  ItemIdTable table;
  const uint32_t first = table.Acquire("a");
  const uint32_t second = table.Acquire("b");
  EXPECT_EQ(first, 0U);
  EXPECT_EQ(second, 1U);
  EXPECT_EQ(table.Acquire("a"), first);
  EXPECT_EQ(table.LiveCount(), 2U);
  EXPECT_EQ(table.Name(first), "a");

  table.Release(first);
  ASSERT_EQ(table.Find("a"), first);
  table.Release(first);
  EXPECT_FALSE(table.Find("a").has_value());
  EXPECT_EQ(table.LiveCount(), 1U);
  EXPECT_EQ(table.SlotCount(), 2U);
}

TEST(ItemIdTableTest, FindDoesNotChangeTheTable) {
  ItemIdTable table;
  EXPECT_FALSE(table.Find("missing").has_value());
  EXPECT_EQ(table.SlotCount(), 0U);
  EXPECT_EQ(table.MemoryUsage(), 0U);

  const uint32_t id = table.Acquire("x");
  const size_t memory = table.MemoryUsage();
  for (int i = 0; i < 100; ++i) {
    EXPECT_EQ(table.Find("x"), id);
    EXPECT_FALSE(table.Find("y" + std::to_string(i)).has_value());
  }
  EXPECT_EQ(table.LiveCount(), 1U);
  EXPECT_EQ(table.SlotCount(), 1U);
  EXPECT_EQ(table.MemoryUsage(), memory);
  // One Release still frees it: Find took no reference.
  table.Release(id);
  EXPECT_EQ(table.LiveCount(), 0U);
}

TEST(ItemIdTableTest, ReleasedIdsAreReusedLastInFirstOut) {
  ItemIdTable table;
  std::vector<uint32_t> ids;
  for (int i = 0; i < 5; ++i) {
    ids.push_back(table.Acquire(NameOf(i)));
  }
  table.Release(ids[1]);
  table.Release(ids[3]);
  EXPECT_EQ(table.Acquire("new-one"), ids[3]);
  EXPECT_EQ(table.Acquire("new-two"), ids[1]);
  EXPECT_EQ(table.Acquire("new-three"), 5U);
  EXPECT_EQ(table.Name(ids[3]), "new-one");
  EXPECT_EQ(table.Name(ids[1]), "new-two");
  EXPECT_EQ(table.SlotCount(), 6U);
}

TEST(ItemIdTableTest, ReleasedNameReturnsUnderAnotherIdWhenItsOldIdWasTaken) {
  ItemIdTable table;
  const uint32_t old_id = table.Acquire("gone");
  table.Acquire("kept");
  table.Release(old_id);
  EXPECT_EQ(table.Acquire("other"), old_id);
  const uint32_t new_id = table.Acquire("gone");
  EXPECT_NE(new_id, old_id);
  EXPECT_EQ(table.Name(old_id), "other");
  EXPECT_EQ(table.Name(new_id), "gone");
}

TEST(ItemIdTableTest, LastReleaseFreesEverythingAndRestartsIds) {
  ItemIdTable table;
  const size_t empty = table.MemoryUsage();
  for (int i = 0; i < 100; ++i) {
    table.Acquire(NameOf(i));
  }
  for (uint32_t id = 0; id < 100; ++id) {
    table.Release(id);
  }
  EXPECT_EQ(table.LiveCount(), 0U);
  EXPECT_EQ(table.SlotCount(), 0U);
  EXPECT_EQ(table.MemoryUsage(), empty);
  EXPECT_FALSE(table.Find(NameOf(5)).has_value());
  EXPECT_EQ(table.Acquire("fresh"), 0U);
  EXPECT_EQ(table.Acquire("second"), 1U);
}

TEST(ItemIdTableTest, HeldReferenceKeepsIdAcrossDropAndRecreate) {
  ItemIdTable table;
  // An operation pins the name, drops the only stored reference, then stores it again.
  const uint32_t stored = table.Acquire("only");
  const uint32_t held = table.Acquire("only");
  ASSERT_EQ(held, stored);
  table.Release(stored);
  EXPECT_EQ(table.LiveCount(), 1U);
  EXPECT_EQ(table.Acquire("only"), held);
  table.Release(held);
  EXPECT_EQ(table.Name(held), "only");
  EXPECT_EQ(table.SlotCount(), 1U);
  table.Release(held);
  EXPECT_EQ(table.LiveCount(), 0U);
}

TEST(ItemIdTableTest, RandomOperationsMatchReferenceCounts) {
  constexpr uint32_t kNames = 3000;
  std::mt19937 rng(29);
  std::uniform_int_distribution<uint32_t> name_dist(0, kNames - 1);
  std::uniform_int_distribution<int> op_dist(0, 99);

  ItemIdTable table;
  std::unordered_map<std::string, uint32_t> refs;
  std::unordered_map<std::string, uint32_t> ids;
  std::vector<uint32_t> freed;  // Mirror of the LIFO free list
  size_t slot_count = 0;

  for (int step = 0; step < 300'000; ++step) {
    const std::string name = NameOf(name_dist(rng));
    const int op = op_dist(rng);
    const auto live = refs.find(name);
    if (op < 50) {
      const uint32_t id = table.Acquire(name);
      if (live != refs.end()) {
        ASSERT_EQ(id, ids.at(name));
        ++live->second;
      } else {
        uint32_t expected = 0;
        if (!freed.empty()) {
          expected = freed.back();
          freed.pop_back();
        } else {
          expected = static_cast<uint32_t>(slot_count++);
        }
        ASSERT_EQ(id, expected);
        refs[name] = 1;
        ids[name] = id;
      }
    } else if (op < 90) {
      if (live == refs.end()) {
        continue;
      }
      const uint32_t id = ids.at(name);
      table.Release(id);
      if (--live->second == 0) {
        refs.erase(live);
        ids.erase(name);
        freed.push_back(id);
        if (refs.empty()) {
          // The last live id resets the table: ids restart at 0.
          freed.clear();
          slot_count = 0;
        }
      }
    } else {
      const auto found = table.Find(name);
      ASSERT_EQ(found.has_value(), live != refs.end());
      if (found) {
        ASSERT_EQ(*found, ids.at(name));
        ASSERT_EQ(table.Name(*found), name);
      }
    }
    ASSERT_EQ(table.LiveCount(), refs.size());
    ASSERT_EQ(table.SlotCount(), slot_count);
  }

  std::set<uint32_t> seen;
  for (const auto& [name, id] : ids) {
    ASSERT_EQ(table.Find(name), id);
    ASSERT_EQ(table.Name(id), name);
    ASSERT_TRUE(seen.insert(id).second);
  }

  // Draining every reference empties the table.
  for (const auto& [name, count] : refs) {
    const uint32_t id = ids.at(name);
    for (uint32_t i = 0; i < count; ++i) {
      table.Release(id);
    }
  }
  EXPECT_EQ(table.LiveCount(), 0U);
  EXPECT_EQ(table.SlotCount(), 0U);
  EXPECT_EQ(table.MemoryUsage(), 0U);
  for (uint32_t index = 0; index < kNames; ++index) {
    ASSERT_FALSE(table.Find(NameOf(index)).has_value());
  }
}

TEST(ItemIdTableTest, MemoryUsageMatchesHeapGrowth) {
  if (!test::HeapProbeMeasuresThisBuild()) {
    GTEST_SKIP() << test::kHeapProbeSkipReason;
  }
  constexpr uint32_t kCount = 20'000;
  ItemIdTable table;
  std::vector<std::string> names;
  names.reserve(kCount);
  for (uint32_t index = 0; index < kCount; ++index) {
    names.push_back(NameOf(index));
  }
  const size_t with_names = test::HeapBytesInUse();
  for (const std::string& name : names) {
    table.Acquire(name);
  }
  const auto grown = static_cast<double>(test::HeapBytesInUse() - with_names);
  const auto reported = static_cast<double>(table.MemoryUsage());
  EXPECT_GT(grown, reported * 0.8);
  EXPECT_LT(grown, reported * 1.25);

  // Releasing the last live id gives every array back.
  for (uint32_t id = 0; id < kCount; ++id) {
    table.Release(id);
  }
  EXPECT_EQ(table.MemoryUsage(), 0U);
  EXPECT_EQ(table.SlotCount(), 0U);
  EXPECT_LT(test::HeapBytesInUse(), with_names + 64 * 1024);
}

}  // namespace
}  // namespace nvecd::events
