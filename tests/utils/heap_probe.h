/**
 * @file heap_probe.h
 * @brief Bytes the process heap currently has handed out, for memory-footprint tests
 *
 * A difference of two readings around a build step is the heap that step
 * keeps resident. glibc reports arena chunks and mmap-served chunks
 * separately; both are counted, since a large array is served by mmap and
 * would otherwise vanish from the reading.
 */

#pragma once

#include <cstddef>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#else
#error "HeapBytesInUse() needs glibc or macOS"
#endif

namespace nvecd::test {

/// Bytes currently allocated through malloc across every arena or zone.
inline size_t HeapBytesInUse() {
#if defined(__APPLE__)
  malloc_statistics_t stats{};
  malloc_zone_statistics(nullptr, &stats);
  return stats.size_in_use;
#else
  const struct mallinfo2 info = mallinfo2();
  return info.uordblks + info.hblkhd;
#endif
}

}  // namespace nvecd::test
