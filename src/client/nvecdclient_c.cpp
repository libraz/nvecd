/**
 * @file nvecdclient_c.cpp
 * @brief C API wrapper implementation
 *
 * Reference: ../mygram-db/src/client/mygramclient_c.cpp
 * Reusability: 85% (memory management, helper functions, error handling)
 * Adapted for: nvecd-specific C API (EVENT, VECSET, SIM, SIMV)
 *
 * This file implements a C API wrapper which requires manual memory management
 * and uses C naming conventions. All related warnings are suppressed for the entire file.
 */

// NOLINTBEGIN(readability-identifier-naming, cppcoreguidelines-owning-memory,
// cppcoreguidelines-no-malloc, readability-implicit-bool-conversion)

#include "client/nvecdclient_c.h"

#include <atomic>
#include <cassert>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/nvecdclient.h"

using namespace nvecd::client;

#ifdef NVECD_ENABLE_TEST_HOOKS
namespace nvecd::client::testing {
namespace {
std::atomic<bool> fail_next_c_allocation{false};
}

void FailNextCAllocationForTest() {
  fail_next_c_allocation.store(true, std::memory_order_release);
}

void MaybeFailCAllocationForTest() {
  if (fail_next_c_allocation.exchange(false, std::memory_order_acq_rel)) {
    throw std::bad_alloc();
  }
}
}  // namespace nvecd::client::testing
#endif

// Opaque handle structure.
//
// The C++ client already serializes commands on one instance, so the only
// mutable state the C wrapper adds is the error slot. Two threads failing at
// the same time on a shared handle would otherwise write and read one
// std::string without synchronization, so every access goes through
// error_mutex.
struct NvecdClient_C {
  std::unique_ptr<NvecdClient> client;
  mutable std::mutex error_mutex;
  std::string last_error;  ///< Guarded by error_mutex
};

// Record the message nvecdclient_get_last_error will report for this handle.
// Only Error values are accepted so every stored message is an
// Error::to_string() rendering that carries a code.
static void set_last_error(NvecdClient_C* client, const nvecd::utils::Error& error) {
  std::string message = error.to_string();
  const std::lock_guard<std::mutex> lock(client->error_mutex);
  client->last_error = std::move(message);
}

// Failures raised by the wrapper itself rather than the C++ client.
static void set_invalid_argument(NvecdClient_C* client) {
  set_last_error(client, nvecd::utils::Error(nvecd::utils::ErrorCode::kClientInvalidArgument, "Invalid argument"));
}

static void set_allocation_failed(NvecdClient_C* client) {
  set_last_error(client,
                 nvecd::utils::Error(nvecd::utils::ErrorCode::kClientProtocolError, "Memory allocation failed"));
}

// Validate the handle and every required pointer argument. A rejected call
// leaves its reason in the handle's error slot, so get_last_error never reports
// a message left over from an earlier call; a NULL handle has no slot and gets
// the fallback string from get_last_error instead.
static bool args_usable(NvecdClient_C* client, std::initializer_list<const void*> required) {
  if (client == nullptr) {
    return false;
  }
  bool usable = client->client != nullptr;
  for (const void* argument : required) {
    usable = usable && argument != nullptr;
  }
  if (!usable) {
    set_invalid_argument(client);
  }
  return usable;
}

// Helper: Allocate C string copy
static char* strdup_safe(const std::string& str) {
  char* result = static_cast<char*>(malloc(str.size() + 1));
  if (result != nullptr) {
    std::memcpy(result, str.c_str(), str.size() + 1);
  }
  return result;
}

// Transfer an owned string to a C out-parameter. Do not report success with a
// null output when allocation fails: callers otherwise cannot distinguish OOM
// from a valid empty response.
static int copy_string_result(const std::string& value, char** out, NvecdClient_C* client) {
  char* copy = strdup_safe(value);
  if (copy == nullptr) {
    set_allocation_failed(client);
    return -1;
  }
  *out = copy;
  return 0;
}

// Helper: Translate C search options to the C++ SearchOptions struct.
static SearchOptions to_cpp_options(const NvecdSearchOptions_C* options) {
  SearchOptions cpp_options;
  if (options == nullptr) {
    return cpp_options;
  }
  if (options->filter != nullptr) {
    cpp_options.filter = options->filter;
  }
  if (options->has_min_score != 0) {
    cpp_options.min_score = options->min_score;
  }
  if (options->has_adaptive != 0) {
    cpp_options.adaptive = (options->adaptive != 0);
  }
  if (options->exclude != nullptr && options->exclude[0] != '\0') {
    const std::string_view input(options->exclude);
    size_t start = 0;
    while (true) {
      const size_t end = input.find('|', start);
      if (end == std::string_view::npos) {
        cpp_options.exclude.emplace_back(input.substr(start));
        break;
      }
      cpp_options.exclude.emplace_back(input.substr(start, end - start));
      start = end + 1;
    }
  }
  if (options->diversify != nullptr) {
    cpp_options.diversify = options->diversify;
  }
  cpp_options.explain = options->explain != 0;
  return cpp_options;
}

static RecOptions to_cpp_rec_options(const NvecdRecOptions_C* options) {
  RecOptions cpp_options;
  if (options == nullptr) {
    return cpp_options;
  }
  cpp_options.search = to_cpp_options(&options->search);
  if (options->has_seeds != 0) {
    cpp_options.seeds = options->seeds;
  }
  if (options->has_exclude_seen != 0) {
    cpp_options.exclude_seen = options->exclude_seen != 0;
  }
  return cpp_options;
}

static void free_sim_response(NvecdSimResponse_C* result) {
  if (result == nullptr) {
    return;
  }
  if (result->results != nullptr) {
    for (size_t i = 0; i < result->count; ++i) {
      free(result->results[i].id);
    }
    free(result->results);
  }
  if (result->explain != nullptr) {
    for (size_t i = 0; i < result->count; ++i) {
      free(result->explain[i]);
    }
    free(result->explain);
  }
  free(result->mode);
  free(result);
}

// Helper: Marshal a C++ SimResponse into a freshly allocated C result struct.
// On success *out is set and 0 is returned; on allocation failure last_error is
// set, *out is left untouched, and -1 is returned. Ownership of the returned
// struct transfers to the caller (free via nvecdclient_free_sim_response).
static int build_sim_response(const SimResponse& src, NvecdSimResponse_C** out, NvecdClient_C* client) {
  // The response parser accepts an EXPLAIN block only when it has one line per result.
  assert(src.explain.empty() || src.explain.size() == src.results.size());

  auto* c_result = static_cast<NvecdSimResponse_C*>(calloc(1, sizeof(NvecdSimResponse_C)));
  if (c_result == nullptr) {
    set_allocation_failed(client);
    return -1;
  }

  c_result->count = src.results.size();
  c_result->mode = strdup_safe(src.mode);
  if (c_result->mode == nullptr) {
    free_sim_response(c_result);
    set_allocation_failed(client);
    return -1;
  }

  if (c_result->count > 0) {
    c_result->results = static_cast<NvecdSimResultItem_C*>(calloc(c_result->count, sizeof(NvecdSimResultItem_C)));
    if (c_result->results == nullptr) {
      free_sim_response(c_result);
      set_allocation_failed(client);
      return -1;
    }

    for (size_t i = 0; i < c_result->count; ++i) {
      c_result->results[i].id = strdup_safe(src.results[i].id);
      if (c_result->results[i].id == nullptr) {
        free_sim_response(c_result);
        set_allocation_failed(client);
        return -1;
      }
      c_result->results[i].score = src.results[i].score;
    }
  }

  if (!src.explain.empty()) {
    c_result->explain = static_cast<char**>(calloc(c_result->count, sizeof(char*)));
    if (c_result->explain == nullptr) {
      free_sim_response(c_result);
      set_allocation_failed(client);
      return -1;
    }
    for (size_t i = 0; i < c_result->count; ++i) {
      c_result->explain[i] = strdup_safe(src.explain[i]);
      if (c_result->explain[i] == nullptr) {
        free_sim_response(c_result);
        set_allocation_failed(client);
        return -1;
      }
    }
  }

  *out = c_result;
  return 0;
}

static void free_context_states(NvecdContextStates_C* result) {
  if (result == nullptr) {
    return;
  }
  if (result->states != nullptr) {
    for (size_t i = 0; i < result->count; ++i) {
      free(result->states[i].id);
    }
    free(result->states);
  }
  free(result);
}

// Helper: Marshal context states into a freshly allocated C result struct.
// On failure last_error is set, *out is left untouched, and -1 is returned.
static int build_context_states(const std::vector<ContextState>& src, NvecdContextStates_C** out,
                                NvecdClient_C* client) {
  auto* c_result = static_cast<NvecdContextStates_C*>(calloc(1, sizeof(NvecdContextStates_C)));
  if (c_result == nullptr) {
    set_allocation_failed(client);
    return -1;
  }

  if (!src.empty()) {
    c_result->states = static_cast<NvecdContextState_C*>(calloc(src.size(), sizeof(NvecdContextState_C)));
    if (c_result->states == nullptr) {
      free_context_states(c_result);
      set_allocation_failed(client);
      return -1;
    }
    c_result->count = src.size();
    for (size_t i = 0; i < src.size(); ++i) {
      c_result->states[i].id = strdup_safe(src[i].id);
      if (c_result->states[i].id == nullptr) {
        free_context_states(c_result);
        set_allocation_failed(client);
        return -1;
      }
      c_result->states[i].score = src[i].score;
      c_result->states[i].timestamp = src[i].timestamp;
    }
  }

  *out = c_result;
  return 0;
}

// Helper: Report a failed search through last_error, or marshal a successful one into *out.
static int finish_search(NvecdClient_C* client, const nvecd::utils::Expected<SimResponse, nvecd::utils::Error>& search,
                         NvecdSimResponse_C** out) {
  if (!search) {
    set_last_error(client, search.error());
    return -1;
  }
  return build_sim_response(*search, out, client);
}

// Helper: Run a client method whose only operand is an id.
static int run_id_command(NvecdClient_C* client, const char* id,
                          nvecd::utils::Expected<void, nvecd::utils::Error> (NvecdClient::*method)(const std::string&)
                              const) {
  if (!args_usable(client, {id})) {
    return -1;
  }

  auto result = ((*client->client).*method)(id);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }
  return 0;
}

// Keep implementation bodies separate from the exported C symbols. The
// wrappers at the end of this file establish one exception barrier for every
// entry point, including allocation-heavy std::string/std::vector paths.
#define nvecdclient_create nvecdclient_create_impl
#define nvecdclient_destroy nvecdclient_destroy_impl
#define nvecdclient_connect nvecdclient_connect_impl
#define nvecdclient_disconnect nvecdclient_disconnect_impl
#define nvecdclient_is_connected nvecdclient_is_connected_impl
#define nvecdclient_set_readonly_retry_ms nvecdclient_set_readonly_retry_ms_impl
#define nvecdclient_event nvecdclient_event_impl
#define nvecdclient_vecset nvecdclient_vecset_impl
#define nvecdclient_vecdel nvecdclient_vecdel_impl
#define nvecdclient_itemdel nvecdclient_itemdel_impl
#define nvecdclient_ctxdel nvecdclient_ctxdel_impl
#define nvecdclient_ctxget nvecdclient_ctxget_impl
#define nvecdclient_metaset nvecdclient_metaset_impl
#define nvecdclient_sim nvecdclient_sim_impl
#define nvecdclient_sim_ex nvecdclient_sim_ex_impl
#define nvecdclient_simv nvecdclient_simv_impl
#define nvecdclient_simv_ex nvecdclient_simv_ex_impl
#define nvecdclient_rec nvecdclient_rec_impl
#define nvecdclient_top nvecdclient_top_impl
#define nvecdclient_auth nvecdclient_auth_impl
#define nvecdclient_info nvecdclient_info_impl
#define nvecdclient_get_config nvecdclient_get_config_impl
#define nvecdclient_save nvecdclient_save_impl
#define nvecdclient_load nvecdclient_load_impl
#define nvecdclient_verify nvecdclient_verify_impl
#define nvecdclient_dump_info nvecdclient_dump_info_impl
#define nvecdclient_dump_status nvecdclient_dump_status_impl
#define nvecdclient_cache_stats nvecdclient_cache_stats_impl
#define nvecdclient_cache_clear nvecdclient_cache_clear_impl
#define nvecdclient_cache_enable nvecdclient_cache_enable_impl
#define nvecdclient_cache_disable nvecdclient_cache_disable_impl
#define nvecdclient_debug_on nvecdclient_debug_on_impl
#define nvecdclient_debug_off nvecdclient_debug_off_impl
#define nvecdclient_get_last_error nvecdclient_get_last_error_impl
#define nvecdclient_free_sim_response nvecdclient_free_sim_response_impl
#define nvecdclient_free_context_states nvecdclient_free_context_states_impl
#define nvecdclient_free_server_info nvecdclient_free_server_info_impl
#define nvecdclient_free_string nvecdclient_free_string_impl

int nvecdclient_sim_ex(NvecdClient_C* client, const char* id, uint32_t top_k, const char* mode,
                       const NvecdSearchOptions_C* options, NvecdSimResponse_C** result);
int nvecdclient_simv_ex(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k, const char* mode,
                        const NvecdSearchOptions_C* options, NvecdSimResponse_C** result);
int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k, const char* mode,
                    const NvecdRecOptions_C* options, NvecdSimResponse_C** result);
int nvecdclient_top(NvecdClient_C* client, uint32_t top_k, const NvecdSearchOptions_C* options,
                    NvecdSimResponse_C** result);

NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config) {
  if (config == nullptr) {
    return nullptr;
  }
#ifdef NVECD_ENABLE_TEST_HOOKS
  nvecd::client::testing::MaybeFailCAllocationForTest();
#endif

  auto* client_c = new (std::nothrow) NvecdClient_C();
  if (client_c == nullptr) {
    return nullptr;
  }
  std::unique_ptr<NvecdClient_C> client_holder(client_c);

  ClientConfig cpp_config;
  // Unset (NULL / zero) C fields keep the ClientConfig defaults.
  if (config->host != nullptr) {
    cpp_config.host = config->host;
  }
  if (config->port != 0) {
    cpp_config.port = config->port;
  }
  if (config->timeout_ms != 0) {
    cpp_config.timeout_ms = config->timeout_ms;
  }
  if (config->recv_buffer_size != 0) {
    cpp_config.recv_buffer_size = config->recv_buffer_size;
  }

  client_c->client = std::make_unique<NvecdClient>(cpp_config);

  return client_holder.release();
}

void nvecdclient_destroy(NvecdClient_C* client) {
  delete client;
}

int nvecdclient_connect(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }

  auto result = client->client->Connect();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

void nvecdclient_disconnect(NvecdClient_C* client) {
  if (client != nullptr && client->client != nullptr) {
    client->client->Disconnect();
  }
}

int nvecdclient_is_connected(const NvecdClient_C* client) {
  if (client == nullptr || client->client == nullptr) {
    return 0;
  }

  return client->client->IsConnected() ? 1 : 0;
}

int nvecdclient_set_readonly_retry_ms(NvecdClient_C* client, uint32_t ms) {
  if (!args_usable(client, {})) {
    return -1;
  }

  client->client->SetReadOnlyRetryMs(ms);
  return 0;
}

//
// nvecd-specific commands
//

int nvecdclient_event(NvecdClient_C* client, const char* ctx, const char* type, const char* id, int score) {
  if (!args_usable(client, {ctx, type, id})) {
    return -1;
  }

  auto result = client->client->Event(ctx, type, id, score);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_vecset(NvecdClient_C* client, const char* id, const float* vector, size_t dimension) {
  if (!args_usable(client, {id, vector})) {
    return -1;
  }

  std::vector<float> vec(vector, vector + dimension);
  auto result = client->client->Vecset(id, vec);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_vecdel(NvecdClient_C* client, const char* id) {
  return run_id_command(client, id, &NvecdClient::Vecdel);
}

int nvecdclient_itemdel(NvecdClient_C* client, const char* id) {
  return run_id_command(client, id, &NvecdClient::Itemdel);
}

int nvecdclient_ctxdel(NvecdClient_C* client, const char* ctx) {
  return run_id_command(client, ctx, &NvecdClient::Ctxdel);
}

int nvecdclient_ctxget(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result) {
  if (!args_usable(client, {ctx, result})) {
    return -1;
  }

  auto states = client->client->Ctxget(ctx);
  if (!states) {
    set_last_error(client, states.error());
    return -1;
  }
  return build_context_states(*states, result, client);
}

int nvecdclient_metaset(NvecdClient_C* client, const char* id, const char* metadata) {
  if (!args_usable(client, {id, metadata})) {
    return -1;
  }

  auto result = client->client->Metaset(id, metadata);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_sim(NvecdClient_C* client, const char* id, uint32_t top_k, const char* mode,
                    NvecdSimResponse_C** result) {
  return nvecdclient_sim_ex(client, id, top_k, mode, nullptr, result);
}

int nvecdclient_sim_ex(NvecdClient_C* client, const char* id, uint32_t top_k, const char* mode,
                       const NvecdSearchOptions_C* options, NvecdSimResponse_C** result) {
  if (!args_usable(client, {id, result})) {
    return -1;
  }

  std::string mode_str = (mode != nullptr) ? std::string(mode) : std::string(kModeFusion);
  return finish_search(client, client->client->Sim(id, top_k, mode_str, to_cpp_options(options)), result);
}

int nvecdclient_simv(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k, const char* mode,
                     NvecdSimResponse_C** result) {
  return nvecdclient_simv_ex(client, vector, dimension, top_k, mode, nullptr, result);
}

int nvecdclient_simv_ex(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k, const char* mode,
                        const NvecdSearchOptions_C* options, NvecdSimResponse_C** result) {
  if (!args_usable(client, {vector, result})) {
    return -1;
  }

  std::vector<float> vec(vector, vector + dimension);
  std::string mode_str = (mode != nullptr) ? std::string(mode) : std::string(kModeVectors);
  return finish_search(client, client->client->Simv(vec, top_k, mode_str, to_cpp_options(options)), result);
}

int nvecdclient_rec(NvecdClient_C* client, const char* ctx, uint32_t top_k, const char* mode,
                    const NvecdRecOptions_C* options, NvecdSimResponse_C** result) {
  if (!args_usable(client, {ctx, result})) {
    return -1;
  }

  std::string mode_str = (mode != nullptr) ? std::string(mode) : std::string(kModeFusion);
  return finish_search(client, client->client->Rec(ctx, top_k, mode_str, to_cpp_rec_options(options)), result);
}

int nvecdclient_top(NvecdClient_C* client, uint32_t top_k, const NvecdSearchOptions_C* options,
                    NvecdSimResponse_C** result) {
  if (!args_usable(client, {result})) {
    return -1;
  }

  return finish_search(client, client->client->Top(top_k, to_cpp_options(options)), result);
}

//
// MygramDB-compatible commands
//

int nvecdclient_auth(NvecdClient_C* client, const char* password) {
  if (!args_usable(client, {password})) {
    return -1;
  }

  auto result = client->client->Auth(password);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_info(NvecdClient_C* client, NvecdServerInfo_C** info) {
  if (!args_usable(client, {info})) {
    return -1;
  }

  auto cpp_result = client->client->Info();
  if (!cpp_result) {
    set_last_error(client, cpp_result.error());
    return -1;
  }

  // Allocate C result structure
  auto* c_info = static_cast<NvecdServerInfo_C*>(malloc(sizeof(NvecdServerInfo_C)));
  if (c_info == nullptr) {
    set_allocation_failed(client);
    return -1;
  }

  c_info->version = strdup_safe(cpp_result->version);
  if (c_info->version == nullptr) {
    free(c_info);
    set_allocation_failed(client);
    return -1;
  }
  c_info->uptime_seconds = cpp_result->uptime_seconds;
  c_info->total_commands_processed = cpp_result->total_commands_processed;
  c_info->failed_commands = cpp_result->failed_commands;
  c_info->total_connections = cpp_result->total_connections;
  c_info->active_connections = cpp_result->active_connections;
  c_info->event_count = cpp_result->event_count;
  c_info->vector_count = cpp_result->vector_count;
  c_info->id_count = cpp_result->id_count;
  c_info->ctx_count = cpp_result->ctx_count;
  c_info->deleted_items = cpp_result->deleted_items;
  c_info->deleted_item_events_dropped = cpp_result->deleted_item_events_dropped;

  *info = c_info;
  return 0;
}

int nvecdclient_get_config(NvecdClient_C* client, char** config_str) {
  if (!args_usable(client, {config_str})) {
    return -1;
  }

  auto result = client->client->GetConfig();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return copy_string_result(*result, config_str, client);
}

int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path) {
  if (!args_usable(client, {saved_path})) {
    return -1;
  }

  std::string filepath_str = (filepath != nullptr) ? filepath : "";
  auto result = client->client->Save(filepath_str);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  const int copy_status = copy_string_result(result->filepath, saved_path, client);
  if (copy_status != 0) {
    return copy_status;
  }
  // In fork mode the snapshot is still being written when the server answers.
  // Reporting that as a plain success would tell a backup script to copy a
  // file that does not exist yet, so it gets its own return code.
  return result->completed ? 0 : 1;
}

int nvecdclient_load(NvecdClient_C* client, const char* filepath, char** loaded_path) {
  if (!args_usable(client, {filepath, loaded_path})) {
    return -1;
  }

  auto result = client->client->Load(filepath);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return copy_string_result(*result, loaded_path, client);
}

int nvecdclient_verify(NvecdClient_C* client, const char* filepath, char** result_str) {
  if (!args_usable(client, {filepath, result_str})) {
    return -1;
  }

  auto result = client->client->Verify(filepath);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return copy_string_result(*result, result_str, client);
}

int nvecdclient_dump_info(NvecdClient_C* client, const char* filepath, char** info_str) {
  if (!args_usable(client, {filepath, info_str})) {
    return -1;
  }

  auto result = client->client->DumpInfo(filepath);
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return copy_string_result(*result, info_str, client);
}

int nvecdclient_dump_status(NvecdClient_C* client, char** status_str) {
  if (!args_usable(client, {status_str})) {
    return -1;
  }

  auto result = client->client->DumpStatus();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return copy_string_result(*result, status_str, client);
}

int nvecdclient_cache_stats(NvecdClient_C* client, char** stats_str) {
  if (!args_usable(client, {stats_str})) {
    return -1;
  }

  auto result = client->client->CacheStats();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return copy_string_result(*result, stats_str, client);
}

int nvecdclient_cache_clear(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }

  auto result = client->client->CacheClear();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_cache_enable(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }

  auto result = client->client->CacheEnable();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_cache_disable(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }

  auto result = client->client->CacheDisable();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_debug_on(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }

  auto result = client->client->EnableDebug();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

int nvecdclient_debug_off(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }

  auto result = client->client->DisableDebug();
  if (!result) {
    set_last_error(client, result.error());
    return -1;
  }

  return 0;
}

const char* nvecdclient_get_last_error(const NvecdClient_C* client) {
  if (client == nullptr) {
    return "Invalid client handle";
  }
  // Hand back a copy owned by the calling thread rather than a pointer into
  // the handle: another thread may replace the handle's message at any moment,
  // and reallocating that std::string would leave the caller holding freed
  // bytes. The copy stays valid until this thread asks again.
  static thread_local std::string reported_error;
  {
    const std::lock_guard<std::mutex> lock(client->error_mutex);
    reported_error = client->last_error;
  }
  return reported_error.c_str();
}

//
// Memory management functions
//

void nvecdclient_free_sim_response(NvecdSimResponse_C* result) {
  free_sim_response(result);
}

void nvecdclient_free_context_states(NvecdContextStates_C* result) {
  free_context_states(result);
}

void nvecdclient_free_server_info(NvecdServerInfo_C* info) {
  if (info == nullptr) {
    return;
  }

  free(info->version);
  free(info);
}

void nvecdclient_free_string(char* str) {
  free(str);
}

#undef nvecdclient_create
#undef nvecdclient_destroy
#undef nvecdclient_connect
#undef nvecdclient_disconnect
#undef nvecdclient_is_connected
#undef nvecdclient_set_readonly_retry_ms
#undef nvecdclient_event
#undef nvecdclient_vecset
#undef nvecdclient_vecdel
#undef nvecdclient_itemdel
#undef nvecdclient_ctxdel
#undef nvecdclient_ctxget
#undef nvecdclient_metaset
#undef nvecdclient_sim
#undef nvecdclient_sim_ex
#undef nvecdclient_simv
#undef nvecdclient_simv_ex
#undef nvecdclient_rec
#undef nvecdclient_top
#undef nvecdclient_auth
#undef nvecdclient_info
#undef nvecdclient_get_config
#undef nvecdclient_save
#undef nvecdclient_load
#undef nvecdclient_verify
#undef nvecdclient_dump_info
#undef nvecdclient_dump_status
#undef nvecdclient_cache_stats
#undef nvecdclient_cache_clear
#undef nvecdclient_cache_enable
#undef nvecdclient_cache_disable
#undef nvecdclient_debug_on
#undef nvecdclient_debug_off
#undef nvecdclient_get_last_error
#undef nvecdclient_free_sim_response
#undef nvecdclient_free_context_states
#undef nvecdclient_free_server_info
#undef nvecdclient_free_string

static void record_c_api_exception(NvecdClient_C* client) noexcept {
  if (client == nullptr) {
    return;
  }
  try {
    set_last_error(client, nvecd::utils::Error(nvecd::utils::ErrorCode::kClientProtocolError,
                                               "Unhandled exception at C API boundary"));
  } catch (...) {
  }
}

#define NVECD_C_INT_BARRIER(name, signature, arguments, client_arg) \
  int name signature {                                              \
    try {                                                           \
      return name##_impl arguments;                                 \
    } catch (...) {                                                 \
      record_c_api_exception(client_arg);                           \
      return -1;                                                    \
    }                                                               \
  }

NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config) {
  try {
    return nvecdclient_create_impl(config);
  } catch (...) {
    return nullptr;
  }
}

void nvecdclient_destroy(NvecdClient_C* client) {
  try {
    nvecdclient_destroy_impl(client);
  } catch (...) {
  }
}

#define NVECD_C_OUT_BARRIER(name, signature, arguments, out_name) \
  int name signature {                                            \
    if (out_name != nullptr) {                                    \
      *out_name = nullptr;                                        \
    }                                                             \
    try {                                                         \
      return name##_impl arguments;                               \
    } catch (...) {                                               \
      record_c_api_exception(client);                             \
      return -1;                                                  \
    }                                                             \
  }

NVECD_C_INT_BARRIER(nvecdclient_connect, (NvecdClient_C * client), (client), client)

void nvecdclient_disconnect(NvecdClient_C* client) {
  try {
    nvecdclient_disconnect_impl(client);
  } catch (...) {
    record_c_api_exception(client);
  }
}

int nvecdclient_is_connected(const NvecdClient_C* client) {
  try {
    return nvecdclient_is_connected_impl(client);
  } catch (...) {
    return 0;
  }
}

NVECD_C_INT_BARRIER(nvecdclient_set_readonly_retry_ms, (NvecdClient_C * client, uint32_t ms), (client, ms), client)

NVECD_C_INT_BARRIER(nvecdclient_event,
                    (NvecdClient_C * client, const char* ctx, const char* type, const char* id, int score),
                    (client, ctx, type, id, score), client)
NVECD_C_INT_BARRIER(nvecdclient_vecset, (NvecdClient_C * client, const char* id, const float* vector, size_t dimension),
                    (client, id, vector, dimension), client)
NVECD_C_INT_BARRIER(nvecdclient_vecdel, (NvecdClient_C * client, const char* id), (client, id), client)
NVECD_C_INT_BARRIER(nvecdclient_itemdel, (NvecdClient_C * client, const char* id), (client, id), client)
NVECD_C_INT_BARRIER(nvecdclient_ctxdel, (NvecdClient_C * client, const char* ctx), (client, ctx), client)
NVECD_C_OUT_BARRIER(nvecdclient_ctxget, (NvecdClient_C * client, const char* ctx, NvecdContextStates_C** result),
                    (client, ctx, result), result)
NVECD_C_INT_BARRIER(nvecdclient_metaset, (NvecdClient_C * client, const char* id, const char* metadata),
                    (client, id, metadata), client)

NVECD_C_OUT_BARRIER(nvecdclient_sim,
                    (NvecdClient_C * client, const char* id, uint32_t top_k, const char* mode,
                     NvecdSimResponse_C** result),
                    (client, id, top_k, mode, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_sim_ex,
                    (NvecdClient_C * client, const char* id, uint32_t top_k, const char* mode,
                     const NvecdSearchOptions_C* options, NvecdSimResponse_C** result),
                    (client, id, top_k, mode, options, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_simv,
                    (NvecdClient_C * client, const float* vector, size_t dimension, uint32_t top_k, const char* mode,
                     NvecdSimResponse_C** result),
                    (client, vector, dimension, top_k, mode, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_simv_ex,
                    (NvecdClient_C * client, const float* vector, size_t dimension, uint32_t top_k, const char* mode,
                     const NvecdSearchOptions_C* options, NvecdSimResponse_C** result),
                    (client, vector, dimension, top_k, mode, options, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_rec,
                    (NvecdClient_C * client, const char* ctx, uint32_t top_k, const char* mode,
                     const NvecdRecOptions_C* options, NvecdSimResponse_C** result),
                    (client, ctx, top_k, mode, options, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_top,
                    (NvecdClient_C * client, uint32_t top_k, const NvecdSearchOptions_C* options,
                     NvecdSimResponse_C** result),
                    (client, top_k, options, result), result)

NVECD_C_INT_BARRIER(nvecdclient_auth, (NvecdClient_C * client, const char* password), (client, password), client)

NVECD_C_OUT_BARRIER(nvecdclient_info, (NvecdClient_C * client, NvecdServerInfo_C** info), (client, info), info)

NVECD_C_OUT_BARRIER(nvecdclient_get_config, (NvecdClient_C * client, char** config_str), (client, config_str),
                    config_str)
NVECD_C_OUT_BARRIER(nvecdclient_save, (NvecdClient_C * client, const char* filepath, char** saved_path),
                    (client, filepath, saved_path), saved_path)
NVECD_C_OUT_BARRIER(nvecdclient_load, (NvecdClient_C * client, const char* filepath, char** loaded_path),
                    (client, filepath, loaded_path), loaded_path)
NVECD_C_OUT_BARRIER(nvecdclient_verify, (NvecdClient_C * client, const char* filepath, char** result_str),
                    (client, filepath, result_str), result_str)
NVECD_C_OUT_BARRIER(nvecdclient_dump_info, (NvecdClient_C * client, const char* filepath, char** info_str),
                    (client, filepath, info_str), info_str)
NVECD_C_OUT_BARRIER(nvecdclient_dump_status, (NvecdClient_C * client, char** status_str), (client, status_str),
                    status_str)
NVECD_C_OUT_BARRIER(nvecdclient_cache_stats, (NvecdClient_C * client, char** stats_str), (client, stats_str), stats_str)

NVECD_C_INT_BARRIER(nvecdclient_cache_clear, (NvecdClient_C * client), (client), client)
NVECD_C_INT_BARRIER(nvecdclient_cache_enable, (NvecdClient_C * client), (client), client)
NVECD_C_INT_BARRIER(nvecdclient_cache_disable, (NvecdClient_C * client), (client), client)
NVECD_C_INT_BARRIER(nvecdclient_debug_on, (NvecdClient_C * client), (client), client)
NVECD_C_INT_BARRIER(nvecdclient_debug_off, (NvecdClient_C * client), (client), client)

const char* nvecdclient_get_last_error(const NvecdClient_C* client) {
  try {
    return nvecdclient_get_last_error_impl(client);
  } catch (...) {
    return "Unhandled exception at C API boundary";
  }
}

void nvecdclient_free_sim_response(NvecdSimResponse_C* result) {
  try {
    nvecdclient_free_sim_response_impl(result);
  } catch (...) {
  }
}

void nvecdclient_free_context_states(NvecdContextStates_C* result) {
  try {
    nvecdclient_free_context_states_impl(result);
  } catch (...) {
  }
}

void nvecdclient_free_server_info(NvecdServerInfo_C* info) {
  try {
    nvecdclient_free_server_info_impl(info);
  } catch (...) {
  }
}

void nvecdclient_free_string(char* str) {
  try {
    nvecdclient_free_string_impl(str);
  } catch (...) {
  }
}

#undef NVECD_C_INT_BARRIER
#undef NVECD_C_OUT_BARRIER

// NOLINTEND(readability-identifier-naming, cppcoreguidelines-owning-memory,
// cppcoreguidelines-no-malloc, readability-implicit-bool-conversion)
