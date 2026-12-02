# Snapshot Integration Tests

# Snapshot Integration Tests
add_executable(snapshot_integration_test
  snapshot_integration_test.cpp
)

target_link_libraries(snapshot_integration_test
  nvecd_server      # Includes all dependencies transitively
  nvecd_storage     # Snapshot functionality
  gtest_main
)

# RESOURCE_LOCK: Prevent parallel execution to avoid:
# - Port binding conflicts (server starts on random port)
# - File I/O conflicts (snapshot files in shared test directory)
gtest_discover_tests(snapshot_integration_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300  # 5 minutes timeout for large snapshot test
    LABELS integration
)

# WAL Crash-Recovery Integration Tests
add_executable(wal_recovery_integration_test
  wal_recovery_integration_test.cpp
)

target_link_libraries(wal_recovery_integration_test
  nvecd_server      # Includes dispatcher and all dependencies transitively
  nvecd_storage     # WAL, snapshot, checkpoint helpers
  gtest_main
)

gtest_discover_tests(wal_recovery_integration_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS integration
)

# WAL Server Restart Recovery (real NvecdServer startup auto-load + replay)
add_executable(wal_server_restart_recovery_test
  wal_server_restart_recovery_test.cpp
)

target_link_libraries(wal_server_restart_recovery_test
  nvecd_server      # Full server: startup recovery path
  nvecd_storage     # WAL, snapshot, checkpoint helpers
  gtest_main
)

gtest_discover_tests(wal_server_restart_recovery_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS integration
)

add_executable(wal_crash_recovery_test
  wal_crash_recovery_test.cpp
)
target_link_libraries(wal_crash_recovery_test
  nvecd_server
  nvecd_storage
  gtest_main
)
target_include_directories(wal_crash_recovery_test PRIVATE ${CMAKE_SOURCE_DIR}/tests/integration)
gtest_discover_tests(wal_crash_recovery_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS "integration;crash"
)

add_executable(snapshot_recovery_base_test
  snapshot_recovery_base_test.cpp
)
target_link_libraries(snapshot_recovery_base_test
  nvecd_server
  nvecd_storage
  gtest_main
)
target_include_directories(snapshot_recovery_base_test PRIVATE ${CMAKE_SOURCE_DIR}/tests/integration)
gtest_discover_tests(snapshot_recovery_base_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS integration
)

add_executable(decay_maintenance_recovery_test
  decay_maintenance_recovery_test.cpp
)
target_link_libraries(decay_maintenance_recovery_test
  nvecd_server
  nvecd_storage
  gtest_main
)
target_include_directories(decay_maintenance_recovery_test PRIVATE ${CMAKE_SOURCE_DIR}/tests/integration)
gtest_discover_tests(decay_maintenance_recovery_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS integration
)

add_executable(server_lifecycle_test
  server_lifecycle_test.cpp
)
target_link_libraries(server_lifecycle_test
  nvecd_server
  gtest_main
)
target_include_directories(server_lifecycle_test PRIVATE ${CMAKE_SOURCE_DIR}/tests/integration)
gtest_discover_tests(server_lifecycle_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 60
    LABELS integration
)

# Item deletion and popularity scores across snapshot and WAL recovery
add_executable(feed_recovery_test
  feed_recovery_test.cpp
)

target_link_libraries(feed_recovery_test
  nvecd_server
  nvecd_storage
  gtest_main
)

gtest_discover_tests(feed_recovery_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS integration
)

# Startup recovery of data directories written by release 0.7.0, read back through nvecd-cli
add_executable(release_0_7_0_recovery_test
  release_0_7_0_recovery_test.cpp
)
target_link_libraries(release_0_7_0_recovery_test
  nvecd_server
  nvecd_storage
  gtest_main
)
target_compile_definitions(release_0_7_0_recovery_test PRIVATE
  NVECD_RELEASE_0_7_0_FIXTURES="${PROJECT_SOURCE_DIR}/tests/storage/fixtures/release_0_7_0"
  NVECD_CLI_BINARY="$<TARGET_FILE:nvecd-cli>"
)
add_dependencies(release_0_7_0_recovery_test nvecd-cli)
gtest_discover_tests(release_0_7_0_recovery_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS integration
)

# Startup recovery over snapshots without a WAL checkpoint sidecar
add_executable(recovery_without_sidecar_test
  recovery_without_sidecar_test.cpp
)
target_link_libraries(recovery_without_sidecar_test
  nvecd_server
  nvecd_storage
  gtest_main
)
target_include_directories(recovery_without_sidecar_test PRIVATE ${CMAKE_SOURCE_DIR}/tests/integration)
gtest_discover_tests(recovery_without_sidecar_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 120
    LABELS integration
)
