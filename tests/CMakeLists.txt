# nvecd tests

include(GoogleTest)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_test(NAME docs_contract_test
  COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/docs_contract_test.py
          ${CMAKE_SOURCE_DIR}
          $<TARGET_FILE:nvecd-cli>
)
set_tests_properties(docs_contract_test PROPERTIES LABELS "docs")

add_test(NAME source_hygiene_test
  COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/source_hygiene_test.py
          ${CMAKE_SOURCE_DIR}
)
set_tests_properties(source_hygiene_test PROPERTIES LABELS "docs")

configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/install_consumer/install_consumer_smoke.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/install_consumer_smoke.cmake
  @ONLY
)
add_test(NAME install_consumer_smoke
  COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_BINARY_DIR}/install_consumer_smoke.cmake
)
set_tests_properties(install_consumer_smoke PROPERTIES LABELS "install" TIMEOUT 120)

# Include source directory
include_directories(${CMAKE_SOURCE_DIR}/src)

# Utility tests
add_executable(expected_test
  utils/expected_test.cpp
)
target_link_libraries(expected_test
  gtest_main
)
gtest_discover_tests(expected_test)

add_executable(error_class_test
  utils/error_class_test.cpp
)
target_link_libraries(error_class_test
  gtest_main
)
gtest_discover_tests(error_class_test)

add_executable(quoted_value_test
  utils/quoted_value_test.cpp
)
target_link_libraries(quoted_value_test
  gtest_main
)
gtest_discover_tests(quoted_value_test)

add_executable(network_utils_test
  utils/network_utils_test.cpp
)
target_link_libraries(network_utils_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(network_utils_test)

add_executable(memory_utils_test
  utils/memory_utils_test.cpp
)
target_link_libraries(memory_utils_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(memory_utils_test)

add_executable(path_utils_test
  utils/path_utils_test.cpp
)
target_link_libraries(path_utils_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(path_utils_test)

add_executable(decay_scheduler_test
  server/decay_scheduler_test.cpp
)
target_link_libraries(decay_scheduler_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(decay_scheduler_test)

add_executable(string_utils_test
  utils/string_utils_test.cpp
)
target_link_libraries(string_utils_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(string_utils_test)

add_executable(structured_log_test
  utils/structured_log_test.cpp
)
target_link_libraries(structured_log_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(structured_log_test)

add_executable(periodic_worker_test
  utils/periodic_worker_test.cpp
)
target_link_libraries(periodic_worker_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(periodic_worker_test)

add_executable(decay_scheduler_shutdown_test
  server/decay_scheduler_shutdown_test.cpp
)
target_link_libraries(decay_scheduler_shutdown_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(decay_scheduler_shutdown_test)

add_executable(log_level_test
  utils/log_level_test.cpp
)
target_link_libraries(log_level_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(log_level_test)

add_executable(flat_u32_map_test
  utils/flat_u32_map_test.cpp
)
target_link_libraries(flat_u32_map_test
  nvecd_utils
  gtest_main
)
gtest_discover_tests(flat_u32_map_test)

# Config tests
add_executable(config_test
  config/config_test.cpp
)
target_link_libraries(config_test
  nvecd_config
  gtest_main
)
# Copy test config file to build directory
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/config/test_config.yaml
  ${CMAKE_CURRENT_BINARY_DIR}/test_config.yaml
  COPYONLY
)
gtest_discover_tests(config_test
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

add_executable(runtime_variable_manager_test
  config/runtime_variable_manager_test.cpp
)
target_link_libraries(runtime_variable_manager_test
  nvecd_config
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(runtime_variable_manager_test)

add_executable(replication_config_test
  config/replication_config_test.cpp
)
target_link_libraries(replication_config_test
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(replication_config_test)

# Server tests
add_executable(command_parser_test
  server/command_parser_test.cpp
)
target_link_libraries(command_parser_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(command_parser_test)

add_executable(command_table_test
  server/command_table_test.cpp
)
target_link_libraries(command_table_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(command_table_test)

add_executable(argument_validation_test
  server/argument_validation_test.cpp
)
target_link_libraries(argument_validation_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(argument_validation_test)

add_executable(score_format_test
  server/score_format_test.cpp
)
target_link_libraries(score_format_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(score_format_test)

add_executable(io_reactor_test
  server/io_reactor_test.cpp
)
target_link_libraries(io_reactor_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(io_reactor_test
  PROPERTIES TIMEOUT 30
)

add_executable(protocol_framing_test
  server/protocol_framing_test.cpp
)
target_link_libraries(protocol_framing_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(protocol_framing_test)

add_executable(snapshot_coordinator_test
  server/snapshot_coordinator_test.cpp
)
target_link_libraries(snapshot_coordinator_test
  nvecd_server
  gtest_main
)
gtest_discover_tests(snapshot_coordinator_test
  PROPERTIES TIMEOUT 60
)

add_executable(command_stats_test
  server/command_stats_test.cpp
)
target_link_libraries(command_stats_test
  nvecd_server
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(command_stats_test)

add_executable(http_info_parity_test
  server/http_info_parity_test.cpp
)
target_link_libraries(http_info_parity_test
  nvecd_server
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(http_info_parity_test
  DISCOVERY_TIMEOUT 30
)

add_executable(introspection_parity_test
  server/introspection_parity_test.cpp
)
target_link_libraries(introspection_parity_test
  nvecd_server
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(introspection_parity_test
  DISCOVERY_TIMEOUT 30
)

add_executable(http_server_test
  server/http_server_test.cpp
)
target_link_libraries(http_server_test
  nvecd_server
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(http_server_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    LABELS "http"
)

add_executable(http_keepalive_test
  server/http_keepalive_test.cpp
)
target_link_libraries(http_keepalive_test
  nvecd_server
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(http_keepalive_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    LABELS "http"
)

add_executable(thread_pool_test
  server/thread_pool_test.cpp
)
target_link_libraries(thread_pool_test
  nvecd_server
  gtest
  gtest_main
)
gtest_discover_tests(thread_pool_test)

add_executable(server_stats_test
  server/server_stats_test.cpp
)
target_link_libraries(server_stats_test
  nvecd_server
  gtest
  gtest_main
)
gtest_discover_tests(server_stats_test)

add_executable(handler_test
  server/handlers/handler_test.cpp
)
target_link_libraries(handler_test
  nvecd_server
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
  gmock
)
gtest_discover_tests(handler_test)

add_executable(snapshot_scheduler_test
  server/snapshot_scheduler_test.cpp
)
target_link_libraries(snapshot_scheduler_test
  nvecd_server
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(snapshot_scheduler_test
  PROPERTIES TIMEOUT 30
)

add_executable(main_logging_test
  server/main_logging_test.cpp
)
target_link_libraries(main_logging_test
  nvecd_config
  gtest
  gtest_main
)
target_compile_definitions(main_logging_test PRIVATE NVECD_BINARY="$<TARGET_FILE:nvecd>")
add_dependencies(main_logging_test nvecd)
gtest_discover_tests(main_logging_test
  PROPERTIES TIMEOUT 60
)

add_executable(tcp_rate_limit_test
  server/tcp_rate_limit_test.cpp
)
target_link_libraries(tcp_rate_limit_test
  nvecd_server
  gtest
  gtest_main
)
gtest_discover_tests(tcp_rate_limit_test
  PROPERTIES TIMEOUT 30
)

add_executable(denial_log_limiter_test
  server/denial_log_limiter_test.cpp
)
target_link_libraries(denial_log_limiter_test
  nvecd_server
  gtest
  gtest_main
)
gtest_discover_tests(denial_log_limiter_test)

add_executable(rate_limiter_test
  server/rate_limiter_test.cpp
)
target_link_libraries(rate_limiter_test
  nvecd_server
  gtest
  gtest_main
)
gtest_discover_tests(rate_limiter_test)

add_executable(filter_parser_test
  server/filter_parser_test.cpp
)
target_link_libraries(filter_parser_test
  nvecd_server
  nvecd_vectors
  gtest
  gtest_main
)
gtest_discover_tests(filter_parser_test)

add_executable(request_dispatcher_test
  server/request_dispatcher_test.cpp
)
target_link_libraries(request_dispatcher_test
  nvecd_server
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(request_dispatcher_test)

add_executable(wal_codec_test
  server/wal_codec_test.cpp
)
target_link_libraries(wal_codec_test
  nvecd_server
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(wal_codec_test)

# Replication and write admission
add_executable(write_admission_test
  server/write_admission_test.cpp
)
target_link_libraries(write_admission_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(write_admission_test)

add_executable(memory_guard_test
  server/memory_guard_test.cpp
)
target_link_libraries(memory_guard_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(memory_guard_test)

add_executable(apply_replicated_test
  server/apply_replicated_test.cpp
)
target_link_libraries(apply_replicated_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(apply_replicated_test)

add_executable(replication_info_test
  server/replication_info_test.cpp
)
target_link_libraries(replication_info_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(replication_info_test)

add_executable(replication_handler_test
  server/handlers/replication_handler_test.cpp
)
target_link_libraries(replication_handler_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(replication_handler_test)

add_executable(replication_protocol_test
  server/replication/protocol_test.cpp
)
target_link_libraries(replication_protocol_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
target_compile_definitions(replication_protocol_test PRIVATE
  NVECD_REPLICATION_STREAM_V1_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/server/replication/fixtures/stream_v1.bin"
)
gtest_discover_tests(replication_protocol_test)

add_executable(replication_state_file_test
  server/replication/state_file_test.cpp
)
target_link_libraries(replication_state_file_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(replication_state_file_test)

add_executable(resync_decision_test
  server/replication/resync_decision_test.cpp
)
target_link_libraries(resync_decision_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(resync_decision_test)

add_executable(replication_socket_io_test
  server/replication/socket_io_test.cpp
)
target_link_libraries(replication_socket_io_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(replication_socket_io_test)

add_executable(replication_source_test
  server/replication/source_test.cpp
)
target_link_libraries(replication_source_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(replication_source_test
  PROPERTIES TIMEOUT 120
)

add_executable(replica_link_test
  server/replication/replica_link_test.cpp
)
target_link_libraries(replica_link_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
target_compile_definitions(replica_link_test PRIVATE
  NVECD_REPLICATION_STREAM_V1_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/server/replication/fixtures/stream_v1.bin"
)
gtest_discover_tests(replica_link_test
  PROPERTIES TIMEOUT 120
)

add_executable(replication_manager_test
  server/replication/manager_test.cpp
)
target_link_libraries(replication_manager_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(replication_manager_test
  PROPERTIES TIMEOUT 120
)

# Events tests
add_executable(event_store_test
  events/event_store_test.cpp
)
target_link_libraries(event_store_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(event_store_test)

add_executable(event_store_memory_test
  events/event_store_memory_test.cpp
)
target_link_libraries(event_store_memory_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(event_store_memory_test)

add_executable(item_id_table_test
  events/item_id_table_test.cpp
)
target_link_libraries(item_id_table_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(item_id_table_test)

add_executable(item_lifecycle_test
  events/item_lifecycle_test.cpp
)
target_link_libraries(item_lifecycle_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(item_lifecycle_test PROPERTIES LABELS "sanitizer;concurrency")

add_executable(dedup_cache_test
  events/dedup_cache_test.cpp
)
target_link_libraries(dedup_cache_test
  nvecd_events
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(dedup_cache_test)

add_executable(event_store_dedup_test
  events/event_store_dedup_test.cpp
)
target_link_libraries(event_store_dedup_test
  nvecd_events
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(event_store_dedup_test)

add_executable(event_type_test
  events/event_type_test.cpp
)
target_link_libraries(event_type_test
  nvecd_events
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(event_type_test)

add_executable(co_occurrence_index_test
  events/co_occurrence_index_test.cpp
)
target_link_libraries(co_occurrence_index_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(co_occurrence_index_test)

add_executable(co_occurrence_memory_test
  events/co_occurrence_memory_test.cpp
)
target_link_libraries(co_occurrence_memory_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(co_occurrence_memory_test)

add_executable(co_occurrence_temporal_test
  events/co_occurrence_temporal_test.cpp
)
target_link_libraries(co_occurrence_temporal_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(co_occurrence_temporal_test)

add_executable(co_occurrence_negative_test
  events/co_occurrence_negative_test.cpp
)
target_link_libraries(co_occurrence_negative_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(co_occurrence_negative_test)

add_executable(co_occurrence_pruning_test
  events/co_occurrence_pruning_test.cpp
)
target_link_libraries(co_occurrence_pruning_test
  nvecd_events
  gtest_main
)
gtest_discover_tests(co_occurrence_pruning_test)

add_executable(state_transition_test
  events/state_transition_test.cpp
)
target_link_libraries(state_transition_test
  nvecd_events
  nvecd_similarity
  gtest_main
)
gtest_discover_tests(state_transition_test)

# Vectors tests
add_executable(vector_store_test
  vectors/vector_store_test.cpp
)
target_link_libraries(vector_store_test
  nvecd_vectors
  gtest_main
)
gtest_discover_tests(vector_store_test)

# IVF index tests
add_executable(ivf_index_test
  vectors/ivf_index_test.cpp
)
target_link_libraries(ivf_index_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(ivf_index_test PROPERTIES LABELS "sanitizer;concurrency")

# HNSW index tests
add_executable(hnsw_index_test
  vectors/hnsw_index_test.cpp
)
target_link_libraries(hnsw_index_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(hnsw_index_test PROPERTIES LABELS "sanitizer;concurrency")

add_executable(hnsw_shared_matrix_test
  vectors/hnsw_shared_matrix_test.cpp
)
target_link_libraries(hnsw_shared_matrix_test
  nvecd_similarity
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(hnsw_shared_matrix_test)

add_executable(hnsw_visited_marks_test
  vectors/hnsw_visited_marks_test.cpp
)
target_link_libraries(hnsw_visited_marks_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(hnsw_visited_marks_test PROPERTIES LABELS "sanitizer;concurrency")

add_executable(ivf_index_training_concurrency_test
  vectors/ivf_index_training_concurrency_test.cpp
)
target_link_libraries(ivf_index_training_concurrency_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(ivf_index_training_concurrency_test PROPERTIES LABELS "sanitizer;concurrency")

add_executable(vector_store_compaction_generation_test
  vectors/vector_store_compaction_generation_test.cpp
)
target_link_libraries(vector_store_compaction_generation_test
  nvecd_vectors
  gtest_main
)
gtest_discover_tests(vector_store_compaction_generation_test)

# Shared ANN contract tests (every AnnIndex implementation)
add_executable(ann_contract_test
  vectors/ann_contract_test.cpp
)
target_link_libraries(ann_contract_test
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(ann_contract_test PROPERTIES LABELS "sanitizer;concurrency")

# Metadata filter tests
add_executable(metadata_filter_test
  vectors/metadata_filter_test.cpp
)
target_link_libraries(metadata_filter_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(metadata_filter_test)

# Metadata store tests
add_executable(metadata_store_test
  vectors/metadata_store_test.cpp
)
target_link_libraries(metadata_store_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(metadata_store_test)

# Tiered vector store tests
add_executable(tiered_vector_store_test
  vectors/tiered_vector_store_test.cpp
)
target_link_libraries(tiered_vector_store_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(tiered_vector_store_test
  PROPERTIES TIMEOUT 30 LABELS "sanitizer;concurrency"
)

# Quantizer tests
add_executable(quantizer_test
  vectors/quantizer_test.cpp
)
target_link_libraries(quantizer_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(quantizer_test)

# SIMD correctness tests
add_executable(distance_simd_test
  vectors/distance_simd_test.cpp
)
target_link_libraries(distance_simd_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
# The ISA kernels this case asserts are behind #ifdef, so without the flags the
# library's kernel translation unit is built with, the assertions for them
# compile away and the case reports success for a kernel it never called.
nvecd_target_simd_flags(distance_simd_test)
gtest_discover_tests(distance_simd_test)

# Distance function tests (high-level API)
add_executable(distance_functions_test
  vectors/distance_functions_test.cpp
)
target_link_libraries(distance_functions_test
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(distance_functions_test)

# Similarity tests
add_executable(similarity_engine_test
  similarity/similarity_engine_test.cpp
)
target_link_libraries(similarity_engine_test
  nvecd_similarity
  gtest_main
)
gtest_discover_tests(similarity_engine_test)

add_executable(similarity_engine_compaction_test
  similarity/similarity_engine_compaction_test.cpp
)
target_link_libraries(similarity_engine_compaction_test
  nvecd_similarity
  gtest_main
)
gtest_discover_tests(similarity_engine_compaction_test)

add_executable(adaptive_fusion_test
  similarity/adaptive_fusion_test.cpp
)
target_link_libraries(adaptive_fusion_test
  nvecd_similarity
  gtest_main
)
gtest_discover_tests(adaptive_fusion_test)

add_executable(concurrency_stress_test
  similarity/concurrency_stress_test.cpp
)
target_link_libraries(concurrency_stress_test
  nvecd_similarity
  gtest_main
)
gtest_discover_tests(concurrency_stress_test PROPERTIES LABELS "sanitizer;concurrency")

add_executable(seed_selection_test
  similarity/seed_selection_test.cpp
)
target_link_libraries(seed_selection_test
  nvecd_similarity
  gtest_main
)
gtest_discover_tests(seed_selection_test)

add_executable(recommend_test
  similarity/recommend_test.cpp
)
target_link_libraries(recommend_test
  nvecd_similarity
  gtest_main
)
gtest_discover_tests(recommend_test)

# Cache tests
add_executable(result_compressor_test
  cache/result_compressor_test.cpp
)
target_link_libraries(result_compressor_test
  nvecd_cache
  nvecd_similarity
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(result_compressor_test)

add_executable(similarity_cache_test
  cache/similarity_cache_test.cpp
)
target_link_libraries(similarity_cache_test
  nvecd_cache
  nvecd_similarity
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(similarity_cache_test)

add_executable(cache_key_test
  cache/cache_key_test.cpp
)
target_link_libraries(cache_key_test
  nvecd_cache
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(cache_key_test)

add_executable(cache_key_generator_test
  cache/cache_key_generator_test.cpp
)
target_link_libraries(cache_key_generator_test
  nvecd_cache
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(cache_key_generator_test)

add_executable(cache_policy_test
  cache/cache_policy_test.cpp
)
target_link_libraries(cache_policy_test
  nvecd_cache
  nvecd_similarity
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(cache_policy_test)

add_executable(md5_test
  cache/md5_test.cpp
)
target_link_libraries(md5_test
  nvecd_cache
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(md5_test)

# Client library tests
add_executable(nvecdclient_test
  client/nvecdclient_test.cpp
)
target_link_libraries(nvecdclient_test
  nvecdclient
  nvecd_server
  nvecd_config
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(nvecdclient_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES LABELS "client"
)

add_executable(nvecdclient_shape_test
  client/nvecdclient_shape_test.cpp
)
# detail::FormatMetasetCommand is not exported from the shipped library.
target_link_libraries(nvecdclient_shape_test
  nvecdclient_testing
  nvecd_server
  nvecd_config
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
target_compile_definitions(nvecdclient_shape_test PRIVATE
  NVECD_DUMP_HANDLER_SOURCE="${CMAKE_SOURCE_DIR}/src/server/handlers/dump_handler.cpp"
)
gtest_discover_tests(nvecdclient_shape_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES LABELS "client"
)

add_executable(readonly_retry_test
  client/readonly_retry_test.cpp
)
# Scripted peers only: no server libraries, so server-tree breakage cannot block it.
target_link_libraries(readonly_retry_test
  nvecdclient
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(readonly_retry_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES LABELS "client"
)

add_executable(nvecdclient_c_test
  client/nvecdclient_c_test.cpp
)
target_link_libraries(nvecdclient_c_test
  nvecdclient_testing
  nvecd_server
  nvecd_config
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(nvecdclient_c_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES LABELS "client"
)

add_executable(nvecd_cli_test
  client/nvecd_cli_test.cpp
)
target_link_libraries(nvecd_cli_test
  nvecd_server
  nvecd_config
  gtest
  gtest_main
)
target_compile_definitions(nvecd_cli_test PRIVATE NVECD_CLI_PATH="$<TARGET_FILE:nvecd-cli>")
add_dependencies(nvecd_cli_test nvecd-cli)
gtest_discover_tests(nvecd_cli_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES LABELS "client;e2e"
)

# Storage tests
add_executable(snapshot_format_v1_test
  storage/snapshot_format_v1_test.cpp
)
target_link_libraries(snapshot_format_v1_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
target_compile_definitions(snapshot_format_v1_test PRIVATE
  NVECD_SNAPSHOT_V1_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/storage/fixtures/snapshot_v1_compat.dmp"
  NVECD_SNAPSHOT_V2_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/storage/fixtures/snapshot_v2_compat.dmp"
)
gtest_discover_tests(snapshot_format_v1_test)

add_executable(snapshot_store_sections_test
  storage/snapshot_store_sections_test.cpp
)
target_link_libraries(snapshot_store_sections_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(snapshot_store_sections_test)

add_executable(wal_record_corruption_test
  storage/wal_record_corruption_test.cpp
)
target_link_libraries(wal_record_corruption_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(wal_record_corruption_test)

add_executable(snapshot_file_checksum_test
  storage/snapshot_file_checksum_test.cpp
)
target_link_libraries(snapshot_file_checksum_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(snapshot_file_checksum_test)

add_executable(snapshot_lock_test
  storage/snapshot_lock_test.cpp
)
target_link_libraries(snapshot_lock_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(snapshot_lock_test)

add_executable(wal_test
  storage/wal_test.cpp
)
target_link_libraries(wal_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(wal_test
  PROPERTIES TIMEOUT 30
)

add_executable(wal_rotation_failure_test
  storage/wal_rotation_failure_test.cpp
)
target_link_libraries(wal_rotation_failure_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(wal_rotation_failure_test
  PROPERTIES TIMEOUT 30
)

add_executable(wal_reader_test
  storage/wal_reader_test.cpp
)
target_link_libraries(wal_reader_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(wal_reader_test
  PROPERTIES TIMEOUT 30
)

add_executable(wal_replication_test
  storage/wal_replication_test.cpp
)
target_link_libraries(wal_replication_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(wal_replication_test
  PROPERTIES TIMEOUT 30
)

add_executable(snapshot_session_test
  storage/snapshot_session_test.cpp
)
target_link_libraries(snapshot_session_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(snapshot_session_test
  PROPERTIES TIMEOUT 120 LABELS integration
)

add_executable(snapshot_fork_test
  storage/snapshot_fork_test.cpp
)
target_link_libraries(snapshot_fork_test
  nvecd_storage
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(snapshot_fork_test
  PROPERTIES TIMEOUT 30 LABELS integration
)

# Unix socket tests
add_executable(connection_acceptor_unix_test
  server/connection_acceptor_unix_test.cpp
)
target_link_libraries(connection_acceptor_unix_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(connection_acceptor_unix_test
  PROPERTIES TIMEOUT 60
)

# Connection slots and per-address count shared by every listener
add_executable(connection_budget_test
  server/connection_budget_test.cpp
)
target_link_libraries(connection_budget_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(connection_budget_test
  PROPERTIES TIMEOUT 60
)

# Refusal written to a connection the acceptor closes
add_executable(connection_acceptor_refusal_test
  server/connection_acceptor_refusal_test.cpp
)
target_link_libraries(connection_acceptor_refusal_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(connection_acceptor_refusal_test
  PROPERTIES TIMEOUT 60
)

# TCP bind failure classification
add_executable(connection_acceptor_bind_test
  server/connection_acceptor_bind_test.cpp
)
target_link_libraries(connection_acceptor_bind_test
  nvecd_server
  nvecd_storage
  nvecd_cache
  nvecd_similarity
  nvecd_events
  nvecd_vectors
  nvecd_config
  nvecd_utils
  gtest
  gtest_main
)
gtest_discover_tests(connection_acceptor_bind_test
  PROPERTIES TIMEOUT 60
)

# Integration tests
add_subdirectory(integration)

# Benchmark tests (DISABLED by default, run with --gtest_also_run_disabled_tests)
add_subdirectory(benchmark)
