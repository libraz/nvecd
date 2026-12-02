/**
 * @file flat_u32_map_test.cpp
 * @brief FlatU32Map checked against std::unordered_map over fixed-seed random operation sequences
 */

#include "utils/flat_u32_map.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../utils/heap_probe.h"

namespace nvecd::utils {
namespace {

using Map = FlatU32Map<double>;

std::map<uint32_t, double> Contents(const Map& map) {
  std::map<uint32_t, double> out;
  map.ForEach([&](uint32_t key, const double& value) { EXPECT_TRUE(out.emplace(key, value).second); });
  return out;
}

void ExpectSameAs(const Map& map, const std::unordered_map<uint32_t, double>& oracle) {
  ASSERT_EQ(map.Size(), oracle.size());
  const std::map<uint32_t, double> expected(oracle.begin(), oracle.end());
  ASSERT_EQ(Contents(map), expected);
}

TEST(FlatU32MapTest, EmptyMapAllocatesNothing) {
  Map map;
  EXPECT_TRUE(map.Empty());
  EXPECT_EQ(map.Capacity(), 0U);
  EXPECT_EQ(map.MemoryUsage(), 0U);
  EXPECT_EQ(map.Find(7), nullptr);
  EXPECT_FALSE(map.Contains(7));
  EXPECT_FALSE(map.Erase(7));
  EXPECT_EQ(map.EraseIf([](uint32_t, const double&) { return true; }), 0U);
  EXPECT_LE(sizeof(Map), 3 * sizeof(void*));
}

TEST(FlatU32MapTest, TryEmplaceInsertsValueInitializedOnce) {
  Map map;
  auto [value, inserted] = map.TryEmplace(5);
  EXPECT_TRUE(inserted);
  EXPECT_EQ(*value, 0.0);
  *value = 2.5;
  auto [again, inserted_again] = map.TryEmplace(5);
  EXPECT_FALSE(inserted_again);
  EXPECT_EQ(*again, 2.5);
  map[5] += 1.0;
  EXPECT_EQ(*map.Find(5), 3.5);
  EXPECT_EQ(map.Size(), 1U);
}

TEST(FlatU32MapTest, RandomOperationsMatchUnorderedMap) {
  // Key ranges: dense small ids, and a sparse wide range whose keys collide in the low bits.
  for (const uint32_t key_space : {64U, 4096U, 0xFFFFFFF0U}) {
    SCOPED_TRACE(key_space);
    std::mt19937 rng(17 + key_space);
    std::uniform_int_distribution<uint32_t> key_dist(0, key_space);
    std::uniform_int_distribution<int> op_dist(0, 99);
    std::uniform_real_distribution<double> value_dist(-1.0, 1.0);

    Map map;
    std::unordered_map<uint32_t, double> oracle;
    for (int step = 0; step < 200'000; ++step) {
      const uint32_t key = key_space > 4096 ? key_dist(rng) & 0xFFFF0FFFU : key_dist(rng);
      const int op = op_dist(rng);
      if (op < 45) {
        const double value = value_dist(rng);
        map[key] += value;
        oracle[key] += value;
      } else if (op < 80) {
        ASSERT_EQ(map.Erase(key), oracle.erase(key) == 1);
      } else if (op < 98) {
        const double* found = map.Find(key);
        const auto it = oracle.find(key);
        ASSERT_EQ(found != nullptr, it != oracle.end());
        if (found != nullptr) {
          ASSERT_EQ(*found, it->second);
        }
      } else if (op == 98) {
        const double threshold = value_dist(rng);
        size_t expected_removed = 0;
        for (auto it = oracle.begin(); it != oracle.end();) {
          if (it->second < threshold) {
            it = oracle.erase(it);
            ++expected_removed;
          } else {
            ++it;
          }
        }
        ASSERT_EQ(map.EraseIf([&](uint32_t, const double& value) { return value < threshold; }), expected_removed);
      } else {
        map.ShrinkToFit();
      }
      ASSERT_EQ(map.Size(), oracle.size());
      if (step % 10'000 == 0) {
        ExpectSameAs(map, oracle);
      }
    }
    ExpectSameAs(map, oracle);
  }
}

TEST(FlatU32MapTest, LoadFactorBoundsCapacity) {
  Map map;
  for (uint32_t key = 0; key < 3000; ++key) {
    map[key * 7919U] = key;
    ASSERT_LE(map.Size() * 4, map.Capacity() * 3);
  }
  EXPECT_EQ(map.Capacity(), 4096U);
  EXPECT_EQ(map.MemoryUsage(), 4096U * (sizeof(uint32_t) + sizeof(double)));
}

TEST(FlatU32MapTest, ShrinkToFitReleasesCapacityAndKeepsEntries) {
  Map map;
  for (uint32_t key = 0; key < 1000; ++key) {
    map[key] = key;
  }
  map.EraseIf([](uint32_t key, const double&) { return key >= 10; });
  EXPECT_EQ(map.Capacity(), 2048U);
  map.ShrinkToFit();
  EXPECT_EQ(map.Capacity(), 16U);
  for (uint32_t key = 0; key < 10; ++key) {
    ASSERT_NE(map.Find(key), nullptr);
    EXPECT_EQ(*map.Find(key), key);
  }
  map.EraseIf([](uint32_t, const double&) { return true; });
  map.ShrinkToFit();
  EXPECT_EQ(map.Capacity(), 0U);
  EXPECT_EQ(map.MemoryUsage(), 0U);
}

TEST(FlatU32MapTest, ReserveAvoidsRehash) {
  Map map;
  map.Reserve(100);
  const size_t capacity = map.Capacity();
  EXPECT_GE(capacity * 3, 100U * 4);
  for (uint32_t key = 0; key < 100; ++key) {
    map[key] = 1.0;
  }
  EXPECT_EQ(map.Capacity(), capacity);
}

TEST(FlatU32MapTest, ClearFreesEverything) {
  Map map;
  for (uint32_t key = 0; key < 100; ++key) {
    map[key] = 1.0;
  }
  map.Clear();
  EXPECT_TRUE(map.Empty());
  EXPECT_EQ(map.MemoryUsage(), 0U);
  EXPECT_EQ(map.Find(3), nullptr);
  map[3] = 4.0;
  EXPECT_EQ(*map.Find(3), 4.0);
}

TEST(FlatU32MapTest, MoveTransfersEntriesAndEmptiesSource) {
  Map source;
  for (uint32_t key = 0; key < 50; ++key) {
    source[key] = key;
  }
  Map moved(std::move(source));
  EXPECT_EQ(moved.Size(), 50U);
  EXPECT_EQ(source.Size(), 0U);         // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(source.MemoryUsage(), 0U);  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  Map assigned;
  assigned[999] = 1.0;
  assigned = std::move(moved);
  EXPECT_EQ(assigned.Size(), 50U);
  EXPECT_FALSE(assigned.Contains(999));
  EXPECT_EQ(*assigned.Find(49), 49.0);

  std::vector<Map> rows(4);
  rows[1][7] = 7.0;
  rows.resize(1000);
  EXPECT_EQ(*rows[1].Find(7), 7.0);
}

TEST(FlatU32MapTest, MovableValuesSurviveRehashAndErase) {
  FlatU32Map<std::unique_ptr<int>> map;
  for (uint32_t key = 0; key < 500; ++key) {
    map[key] = std::make_unique<int>(static_cast<int>(key));
  }
  for (uint32_t key = 0; key < 500; key += 2) {
    ASSERT_TRUE(map.Erase(key));
  }
  for (uint32_t key = 1; key < 500; key += 2) {
    const auto* value = map.Find(key);
    ASSERT_NE(value, nullptr);
    ASSERT_NE(*value, nullptr);
    EXPECT_EQ(**value, static_cast<int>(key));
  }
}

TEST(FlatU32MapTest, MemoryUsageMatchesHeapGrowth) {
  if (!test::HeapProbeMeasuresThisBuild()) {
    GTEST_SKIP() << test::kHeapProbeSkipReason;
  }
  constexpr size_t kMaps = 2000;
  constexpr uint32_t kEntries = 40;
  const size_t before = test::HeapBytesInUse();
  {
    std::vector<Map> maps(kMaps);
    const size_t with_vector = test::HeapBytesInUse();
    size_t reported = 0;
    for (size_t row = 0; row < kMaps; ++row) {
      for (uint32_t key = 0; key < kEntries; ++key) {
        maps[row][static_cast<uint32_t>(row) * 131U + key] = 1.0;
      }
      reported += maps[row].MemoryUsage();
    }
    const auto grown = static_cast<double>(test::HeapBytesInUse() - with_vector);
    EXPECT_GT(grown, static_cast<double>(reported) * 0.9);
    EXPECT_LT(grown, static_cast<double>(reported) * 1.2);
  }
  EXPECT_LT(test::HeapBytesInUse(), before + 64 * 1024);
}

}  // namespace
}  // namespace nvecd::utils
