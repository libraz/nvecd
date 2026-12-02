# Integration Tests
#
# These tests verify end-to-end functionality and component interactions

# Snapshot Integration Tests
add_subdirectory(snapshot)

# End-to-End Server Integration Tests
add_subdirectory(server)

# Two-node replication tests
add_subdirectory(replication)
