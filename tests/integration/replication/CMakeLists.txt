# Two-node replication tests
#
# Every test starts servers on OS-chosen ports and writes WAL and snapshot
# directories, so they share the lock the snapshot integration tests use.

add_executable(replication_e2e_test
  replication_e2e_test.cpp
)
target_link_libraries(replication_e2e_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(replication_e2e_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

add_executable(handover_e2e_test
  handover_e2e_test.cpp
)
target_link_libraries(handover_e2e_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(handover_e2e_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

add_executable(resync_e2e_test
  resync_e2e_test.cpp
)
target_link_libraries(resync_e2e_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(resync_e2e_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

add_executable(write_admission_e2e_test
  write_admission_e2e_test.cpp
)
target_link_libraries(write_admission_e2e_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(write_admission_e2e_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

add_executable(memory_limit_e2e_test
  memory_limit_e2e_test.cpp
)
target_link_libraries(memory_limit_e2e_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(memory_limit_e2e_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

add_executable(default_config_test
  default_config_test.cpp
)
target_link_libraries(default_config_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(default_config_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

add_executable(replication_support_test
  support_test.cpp
)
target_link_libraries(replication_support_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(replication_support_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

add_executable(full_sync_restart_e2e_test
  full_sync_restart_e2e_test.cpp
)
target_link_libraries(full_sync_restart_e2e_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
gtest_discover_tests(full_sync_restart_e2e_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)

# The primary runs as the server binary in a child process so it can be killed with SIGKILL
add_executable(crash_failover_e2e_test
  crash_failover_e2e_test.cpp
)
target_link_libraries(crash_failover_e2e_test
  nvecd_server
  nvecd_storage
  nvecdclient
  gtest_main
)
target_compile_definitions(crash_failover_e2e_test PRIVATE NVECD_BINARY="$<TARGET_FILE:nvecd>")
add_dependencies(crash_failover_e2e_test nvecd)
gtest_discover_tests(crash_failover_e2e_test
  DISCOVERY_MODE POST_BUILD
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    RESOURCE_LOCK server_port_and_storage_io
    TIMEOUT 300
    LABELS integration
)
