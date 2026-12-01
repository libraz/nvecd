# Benchmark Tests
add_executable(similarity_benchmark
  similarity_benchmark.cpp
)

target_link_libraries(similarity_benchmark
  nvecd_server
  nvecd_storage
  gtest_main
)

gtest_discover_tests(similarity_benchmark
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    TIMEOUT 600
    LABELS benchmark
)

add_executable(ann_recall_benchmark
  ann_recall_benchmark.cpp
)

target_link_libraries(ann_recall_benchmark
  nvecd_server
  nvecd_storage
  gtest_main
)

gtest_discover_tests(ann_recall_benchmark
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    TIMEOUT 1800
    LABELS benchmark
)

add_executable(feed_benchmark
  feed_benchmark.cpp
)

target_link_libraries(feed_benchmark
  nvecd_events
  gtest_main
)

gtest_discover_tests(feed_benchmark
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    TIMEOUT 1800
    LABELS benchmark
)

add_executable(stream_scale_benchmark
  stream_scale_benchmark.cpp
)

target_link_libraries(stream_scale_benchmark
  nvecd_storage
  nvecd_vectors
  nvecd_config
  nvecd_events
  nvecd_similarity
  gtest_main
)

gtest_discover_tests(stream_scale_benchmark
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    TIMEOUT 3600
    LABELS benchmark
)
