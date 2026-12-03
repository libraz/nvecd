# nvecd source files

# Include directories
include_directories(${CMAKE_CURRENT_SOURCE_DIR})

# Utility library
add_library(nvecd_utils STATIC
  utils/network_utils.cpp
  utils/memory_utils.cpp
  utils/string_utils.cpp
)
target_link_libraries(nvecd_utils PUBLIC
  Threads::Threads
  spdlog
)

# version.h is generated from the project version so every reported version
# derives from one place.
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/version.h.in
  ${CMAKE_CURRENT_BINARY_DIR}/version.h
  @ONLY
)
target_include_directories(nvecd_utils PUBLIC ${CMAKE_CURRENT_BINARY_DIR})

# Server library
add_library(nvecd_server STATIC
  server/thread_pool.cpp
  server/connection_acceptor.cpp
  server/reactor/event_multiplexer.cpp
  server/io_reactor.cpp
  server/reactor_connection.cpp
  server/argument_validation.cpp
  server/command_parser.cpp
  server/handlers/admin_handler.cpp
  server/handlers/info_handler.cpp
  server/handlers/debug_handler.cpp
  server/handlers/variable_handler.cpp
  server/handlers/cache_handler.cpp
  server/handlers/dump_handler.cpp
  server/handlers/replication_handler.cpp
  server/filter_parser.cpp
  server/rate_limiter.cpp
  server/request_dispatcher.cpp
  server/write_execution.cpp
  server/query_execution.cpp
  server/write_admission.cpp
  server/memory_guard.cpp
  server/wal_codec.cpp
  server/snapshot_scheduler.cpp
  server/snapshot_coordinator.cpp
  server/decay_scheduler.cpp
  server/http_body_parser.cpp
  server/http_server.cpp
  server/http_store_routes.cpp
  server/http_admin_routes.cpp
  server/http_dump_reply.cpp
  server/nvecd_server.cpp
  server/replication/protocol.cpp
  server/replication/state_file.cpp
  server/replication/resync_decision.cpp
  server/replication/socket_io.cpp
  server/replication/source.cpp
  server/replication/replica_link.cpp
  server/replication/manager.cpp
)
target_link_libraries(nvecd_server PUBLIC
  nvecd_cache
  nvecd_config
  nvecd_events
  nvecd_vectors
  nvecd_similarity
  nvecd_storage
  nvecd_utils
  httplib
  nlohmann_json
  Threads::Threads
  spdlog
)

# Events library
add_library(nvecd_events STATIC
  events/event_store.cpp
  events/co_occurrence_index.cpp
  events/dedup_cache.cpp
)
target_link_libraries(nvecd_events PUBLIC
  nvecd_utils
  Threads::Threads
)

# Vectors library with SIMD support
add_library(nvecd_vectors STATIC
  vectors/vector_store.cpp
  vectors/ivf_index.cpp
  vectors/hnsw_index.cpp
  vectors/metadata_filter.cpp
  vectors/metadata_store.cpp
  vectors/tiered_vector_store.cpp
  vectors/merge_scheduler.cpp
  vectors/quantizer.cpp
  vectors/cpu_features.cpp
  # Holds the single definition of the kernel selection.
  vectors/distance_simd.cpp
)
target_link_libraries(nvecd_vectors PUBLIC
  nvecd_utils
  Threads::Threads
)

# Platform-specific SIMD kernels, with the ISA flag confined to the kernel
# source; see cmake/NvecdSimd.cmake.
nvecd_add_simd_kernels(nvecd_vectors)

# Similarity library
add_library(nvecd_similarity STATIC
  similarity/ann_index_maintenance.cpp
  similarity/recommendation.cpp
  similarity/seed_selection.cpp
  similarity/similarity_engine.cpp
)
target_link_libraries(nvecd_similarity PUBLIC
  nvecd_events
  nvecd_vectors
  nvecd_utils
  Threads::Threads
)

# Config library with JSON Schema support
# Generates embedded schema header at build time

# Read schema file content
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/config/config-schema.json SCHEMA_JSON_CONTENT)

# Configure the embedded header
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/config/config_schema_embedded.h.in
  ${CMAKE_CURRENT_BINARY_DIR}/config/config_schema_embedded.h
  @ONLY
)

# Make CMake reconfigure when schema file changes (enables auto-regeneration)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/config/config-schema.json
)

add_library(nvecd_config STATIC
  config/config.cpp
  config/config_validation.cpp
  config/config_help.cpp
  config/runtime_variable_manager.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/config/config_schema_embedded.h  # Add as source to track changes
)

target_include_directories(nvecd_config PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_BINARY_DIR}  # For generated header
)

target_link_libraries(nvecd_config PUBLIC
  nvecd_utils
  yaml-cpp
  nlohmann_json::nlohmann_json
  nlohmann_json_schema_validator
  spdlog
)

# Note: nvecd_cache is added after nvecd_cache is defined (below)
# This enables RuntimeVariableManager to access SimilarityCache

# Cache library
add_library(nvecd_cache STATIC
  cache/cache_key.cpp
  cache/cache_key_generator.cpp
  cache/md5.cpp
  cache/result_compressor.cpp
  cache/similarity_cache.cpp
  cache/similarity_cache_controller.cpp
)
target_link_libraries(nvecd_cache PUBLIC
  nvecd_utils
  lz4
  Threads::Threads
)

# Add nvecd_cache to nvecd_config now that it's defined
# (for RuntimeVariableManager to access SimilarityCache)
target_link_libraries(nvecd_config PUBLIC nvecd_cache)

# Storage library
add_library(nvecd_storage STATIC
  storage/fd_io.cpp
  storage/snapshot_format_v1.cpp
  storage/snapshot_events_codec.cpp
  storage/snapshot_vectors_codec.cpp
  storage/snapshot_fork.cpp
  storage/snapshot_lock.cpp
  storage/snapshot_session.cpp
  storage/wal.cpp
  storage/wal_checkpoint.cpp
  storage/wal_reader.cpp
)
target_link_libraries(nvecd_storage PUBLIC
  nvecd_config
  nvecd_events
  nvecd_vectors
  nvecd_utils
  ZLIB::ZLIB
  Threads::Threads
  spdlog
)

# Client library (C++ API)
set(NVECD_CLIENT_SOURCES
  client/nvecdclient.cpp
  client/reply_parsers.cpp
  client/nvecdclient_c.cpp
)
add_library(nvecdclient SHARED ${NVECD_CLIENT_SOURCES})
set(NVECD_CLIENT_TARGETS nvecdclient)
add_library(nvecd::client ALIAS nvecdclient)
target_include_directories(nvecdclient PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
  $<INSTALL_INTERFACE:include>
)
set_target_properties(nvecdclient PROPERTIES
  EXPORT_NAME client
  VERSION ${PROJECT_VERSION}
  SOVERSION 2
  # Only declarations marked NVECDCLIENT_API are exported.
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

# The same sources with the failure-injection hooks compiled in and default
# visibility, so tests can reach private seams. Never installed or exported.
if(BUILD_TESTS)
  add_library(nvecdclient_testing SHARED ${NVECD_CLIENT_SOURCES})
  target_include_directories(nvecdclient_testing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(nvecdclient_testing PRIVATE NVECD_ENABLE_TEST_HOOKS)
  list(APPEND NVECD_CLIENT_TARGETS nvecdclient_testing)
endif()
foreach(client_target ${NVECD_CLIENT_TARGETS})
  target_compile_features(${client_target} PUBLIC cxx_std_17)
  target_link_libraries(${client_target} PRIVATE nvecd_utils Threads::Threads)
endforeach()

# Main executable
add_executable(nvecd
  main.cpp
)
target_link_libraries(nvecd PRIVATE
  nvecd_server
  nvecd_config
)

# Install executable
install(TARGETS nvecd
  RUNTIME DESTINATION bin
)

# CLI executable (nvecd-cli)
add_executable(nvecd-cli
  cli/nvecd-cli.cpp
)
# Generated version.h lives in this directory's binary dir.
target_include_directories(nvecd-cli PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(nvecd-cli PRIVATE
  Threads::Threads
)

# Check for readline library (optional)
find_library(READLINE_LIBRARY readline)
if(READLINE_LIBRARY)
  target_link_libraries(nvecd-cli PRIVATE ${READLINE_LIBRARY})
  target_compile_definitions(nvecd-cli PRIVATE HAVE_READLINE)
  message(STATUS "readline library found - tab completion enabled")
else()
  message(STATUS "readline library not found - tab completion disabled")
endif()

# Install CLI executable
install(TARGETS nvecd-cli
  RUNTIME DESTINATION bin
)

# Install client library
install(TARGETS nvecdclient
  EXPORT nvecdTargets
  LIBRARY DESTINATION lib
  ARCHIVE DESTINATION lib
  RUNTIME DESTINATION bin
)
install(FILES
  client/nvecdclient.h
  client/nvecdclient_c.h
  DESTINATION include/nvecd
)
install(FILES
  client/error.h
  client/export.h
  DESTINATION include/nvecd/client
)
install(FILES
  utils/expected.h
  DESTINATION include/nvecd/utils
)
install(EXPORT nvecdTargets
  FILE nvecdTargets.cmake
  NAMESPACE nvecd::
  DESTINATION lib/cmake/nvecd
)

# A switch over an enumeration that omits `default:` is how several invariants
# here are kept whole: adding an enumerator must break the build at every place
# that decides something about it, instead of silently falling through. -Wswitch
# reports that as a warning, and a warning is advisory in a build that carries no
# -Werror, so it is promoted to an error for nvecd's own translation units.
#
# PRIVATE, and per target rather than in CMAKE_CXX_FLAGS, for two reasons: the
# vendored dependencies are compiled in this same build and their diagnostics
# are not ours to gate on, and a consumer of the installed client library must
# not inherit our warning policy. Narrow by design; not a step toward a blanket
# -Werror.
foreach(nvecd_target
  nvecd_utils nvecd_server nvecd_events nvecd_vectors nvecd_similarity
  nvecd_config nvecd_cache nvecd_storage ${NVECD_CLIENT_TARGETS} nvecd nvecd-cli
)
  target_compile_options(${nvecd_target} PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Werror=switch>
  )
endforeach()
