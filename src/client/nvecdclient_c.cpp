/**
 * @file nvecdclient_c.cpp
 * @brief C API wrapper over the C++ client
 *
 * Each exported function is a thin barrier around an *_impl body: no exception
 * crosses the C boundary. The wrapper owns only the per-(handle, thread) error
 * slots; command serialization is the C++ client's.
 */

// NOLINTBEGIN(readability-identifier-naming, cppcoreguidelines-owning-memory,
// cppcoreguidelines-no-malloc, readability-implicit-bool-conversion)

#include "client/nvecdclient_c.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "client/error.h"
#include "client/metaset_wire.h"
#include "client/nvecdclient.h"

using namespace nvecd::client;

#define NVECD_C_ASSERT_CODE(macro, code) \
  static_assert((macro) == static_cast<int>(ErrorCode::code), #macro " must equal ErrorCode::" #code)
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_NOT_CONNECTED, kNotConnected);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_CONNECTION_FAILED, kConnectionFailed);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_SEND_FAILED, kSendFailed);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_RECEIVE_FAILED, kReceiveFailed);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_TIMEOUT, kTimeout);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_ALREADY_CONNECTED, kAlreadyConnected);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_CONNECTION_CLOSED, kConnectionClosed);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT, kInvalidClientArgument);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_PROTOCOL_ERROR, kProtocolError);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_ARG, kArg);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_SYNTAX, kSyntax);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_NOT_FOUND, kNotFound);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_GONE, kGone);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_NO_AUTH, kNoAuth);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_WRONG_PASS, kWrongPass);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_NO_PERM, kNoPerm);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_CONFLICT, kConflict);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_SNAPSHOT_BUSY, kSnapshotBusy);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_CORRUPT, kCorrupt);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_TOO_LARGE, kTooLarge);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_RATE_LIMIT, kRateLimit);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_LOADING, kLoading);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_READ_ONLY, kReadOnly);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_PERSISTENCE, kPersistence);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_NO_MEMORY, kNoMemory);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_SERVER_BUSY, kServerBusy);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_SHUTDOWN, kShutdown);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_INTERNAL, kInternal);
NVECD_C_ASSERT_CODE(NVECDCLIENT_ERR_UNKNOWN_SERVER_ERROR, kUnknownServerError);
#undef NVECD_C_ASSERT_CODE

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

namespace {

/// The server's EVENT DEL arity text, sent back for a DEL carrying a score.
constexpr const char* kEventDelArityText = "EVENT DEL requires 3-4 arguments: <ctx> DEL <id> [timestamp=<value>]";

constexpr const char* kInvalidHandleText = "Invalid client handle";

/// Outcome of one thread's last call on a handle.
struct ErrorSlot {
  int code = NVECDCLIENT_OK;
  std::string message;
};

}  // namespace

// Opaque handle. A slot's node never moves once inserted, and only its own
// thread rewrites it, so get_last_error can hand out its c_str().
struct NvecdClient_C {
  std::unique_ptr<NvecdClient> client;
  mutable std::mutex error_mutex;
  mutable std::map<std::thread::id, ErrorSlot> error_slots;  ///< Guarded by error_mutex
};

namespace {

void record(NvecdClient_C* client, int code, std::string message) {
  const std::lock_guard<std::mutex> lock(client->error_mutex);
  ErrorSlot& slot = client->error_slots[std::this_thread::get_id()];
  slot.code = code;
  slot.message = std::move(message);
}

void record_ok(NvecdClient_C* client) {
  const std::lock_guard<std::mutex> lock(client->error_mutex);
  ErrorSlot& slot = client->error_slots[std::this_thread::get_id()];
  slot.code = NVECDCLIENT_OK;
  slot.message.clear();
}

void record_error(NvecdClient_C* client, const Error& error) {
  record(client, static_cast<int>(error.code()), error.message());
}

int fail(NvecdClient_C* client, int code, std::string message) {
  record(client, code, std::move(message));
  return -1;
}

int fail_argument(NvecdClient_C* client, std::string message) {
  return fail(client, NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT, std::move(message));
}

int fail_allocation(NvecdClient_C* client) {
  return fail(client, NVECDCLIENT_ERR_PROTOCOL_ERROR, "Memory allocation failed");
}

// Validate the handle and every required pointer; a refusal is recorded in the slot.
bool args_usable(NvecdClient_C* client, std::initializer_list<const void*> required) {
  if (client == nullptr) {
    return false;
  }
  bool usable = client->client != nullptr;
  for (const void* argument : required) {
    usable = usable && argument != nullptr;
  }
  if (!usable) {
    fail_argument(client, "Invalid argument: a required pointer is NULL");
  }
  return usable;
}

/**
 * @brief Read a caller's versioned struct into @p out
 *
 * @p out must already hold the *_init defaults. Copies min(struct_size, sizeof)
 * bytes; a struct_size below the first published layout is refused.
 */
template <typename T>
bool read_versioned(const T* in, T* out) {
  if (in->struct_size == 0 || in->struct_size < sizeof(T)) {
    return false;
  }
  const size_t size = in->struct_size < sizeof(T) ? in->struct_size : sizeof(T);
  std::memcpy(out, in, size);
  out->struct_size = sizeof(T);
  return true;
}

int fail_struct_size(NvecdClient_C* client, const char* name) {
  return fail_argument(client, std::string("Invalid struct_size of ") + name);
}

char* strdup_safe(const std::string& str) {
  char* result = static_cast<char*>(malloc(str.size() + 1));
  if (result != nullptr) {
    std::memcpy(result, str.c_str(), str.size() + 1);
  }
  return result;
}

// NULL for an empty string; false only when an allocation failed.
bool strdup_or_null(const std::string& str, char** out) {
  *out = nullptr;
  if (str.empty()) {
    return true;
  }
  *out = strdup_safe(str);
  return *out != nullptr;
}

int copy_string_result(NvecdClient_C* client, const std::string& value, char** out) {
  char* copy = strdup_safe(value);
  if (copy == nullptr) {
    return fail_allocation(client);
  }
  *out = copy;
  record_ok(client);
  return 0;
}

//
// Option translation
//

bool valid_mode(NvecdSearchMode_C mode) {
  return mode == NVECDCLIENT_MODE_EVENTS || mode == NVECDCLIENT_MODE_VECTORS || mode == NVECDCLIENT_MODE_FUSION;
}

SearchMode to_cpp_mode(NvecdSearchMode_C mode) {
  switch (mode) {
    case NVECDCLIENT_MODE_EVENTS:
      return SearchMode::kEvents;
    case NVECDCLIENT_MODE_VECTORS:
      return SearchMode::kVectors;
    case NVECDCLIENT_MODE_FUSION:
      return SearchMode::kFusion;
  }
  return SearchMode::kFusion;
}

std::string invalid_mode_text(NvecdSearchMode_C mode) {
  return "Invalid mode value: " + std::to_string(static_cast<int>(mode)) + " (must be events, vectors or fusion)";
}

/// The fields every options struct starts with, translated; false (with the slot set) on a refusal.
template <typename C>
bool read_filter_fields(NvecdClient_C* client, const C& in, FilterOptions* out) {
  if (in.filter != nullptr) {
    out->filter = in.filter;
  }
  if (in.exclude_count > 0) {
    if (in.exclude == nullptr) {
      fail_argument(client, "Invalid argument: exclude is NULL with a non-zero exclude_count");
      return false;
    }
    out->exclude.reserve(in.exclude_count);
    for (size_t i = 0; i < in.exclude_count; ++i) {
      if (in.exclude[i] == nullptr) {
        fail_argument(client, "Invalid argument: exclude element " + std::to_string(i) + " is NULL");
        return false;
      }
      out->exclude.emplace_back(in.exclude[i]);
    }
  }
  if (in.has_diversify != 0) {
    if (in.diversify_field == nullptr) {
      fail_argument(client, "Invalid argument: diversify_field is NULL with has_diversify set");
      return false;
    }
    out->diversify = Diversify{in.diversify_field, in.diversify_limit};
  }
  return true;
}

template <typename C>
void read_min_score(const C& in, SimvOptions* out) {
  if (in.has_min_score != 0) {
    out->min_score = in.min_score;
  }
}

template <typename C>
bool read_sim_fields(NvecdClient_C* client, const C& in, SimOptions* out) {
  if (!read_filter_fields(client, in, out)) {
    return false;
  }
  read_min_score(in, out);
  if (in.has_adaptive != 0) {
    out->adaptive = in.adaptive != 0;
  }
  out->explain = in.explain != 0;
  if (in.has_events_norm != 0) {
    switch (in.events_norm) {
      case NVECDCLIENT_EVENTS_NORM_NONE:
        out->events_norm = EventsNorm::kNone;
        break;
      case NVECDCLIENT_EVENTS_NORM_POPULARITY:
        out->events_norm = EventsNorm::kPopularity;
        break;
      default:
        fail_argument(client, "Invalid events_norm value: " + std::to_string(static_cast<int>(in.events_norm)) +
                                  " (must be none or popularity)");
        return false;
    }
  }
  if (in.has_fusion_method != 0) {
    switch (in.fusion_method) {
      case NVECDCLIENT_FUSION_LINEAR:
        out->fusion_method = FusionMethod::kLinear;
        break;
      case NVECDCLIENT_FUSION_RRF:
        out->fusion_method = FusionMethod::kRrf;
        break;
      default:
        fail_argument(client, "Invalid fusion_method value: " + std::to_string(static_cast<int>(in.fusion_method)) +
                                  " (must be linear or rrf)");
        return false;
    }
  }
  return true;
}

// Each to_cpp_* returns false with the slot set when the options are refused; NULL options give defaults.
bool to_cpp_filter_options(NvecdClient_C* client, const NvecdFilterOptions_C* options, FilterOptions* out) {
  if (options == nullptr) {
    return true;
  }
  NvecdFilterOptions_C in;
  nvecdclient_filter_options_init(&in);
  if (!read_versioned(options, &in)) {
    fail_struct_size(client, "NvecdFilterOptions_C");
    return false;
  }
  return read_filter_fields(client, in, out);
}

bool to_cpp_simv_options(NvecdClient_C* client, const NvecdSimvOptions_C* options, SimvOptions* out) {
  if (options == nullptr) {
    return true;
  }
  NvecdSimvOptions_C in;
  nvecdclient_simv_options_init(&in);
  if (!read_versioned(options, &in)) {
    fail_struct_size(client, "NvecdSimvOptions_C");
    return false;
  }
  if (!read_filter_fields(client, in, out)) {
    return false;
  }
  read_min_score(in, out);
  return true;
}

bool to_cpp_sim_options(NvecdClient_C* client, const NvecdSimOptions_C* options, SimOptions* out) {
  if (options == nullptr) {
    return true;
  }
  NvecdSimOptions_C in;
  nvecdclient_sim_options_init(&in);
  if (!read_versioned(options, &in)) {
    fail_struct_size(client, "NvecdSimOptions_C");
    return false;
  }
  return read_sim_fields(client, in, out);
}

bool to_cpp_rec_options(NvecdClient_C* client, const NvecdRecOptions_C* options, RecOptions* out) {
  if (options == nullptr) {
    return true;
  }
  NvecdRecOptions_C in;
  nvecdclient_rec_options_init(&in);
  if (!read_versioned(options, &in)) {
    fail_struct_size(client, "NvecdRecOptions_C");
    return false;
  }
  if (!read_sim_fields(client, in, out)) {
    return false;
  }
  if (in.has_max_seeds != 0) {
    out->max_seeds = in.max_seeds;
  }
  if (in.has_exclude_seen != 0) {
    out->exclude_seen = in.exclude_seen != 0;
  }
  if (in.has_explore != 0) {
    out->explore = Explore{in.explore_ratio, in.explore_max_popularity};
  }
  return true;
}

bool to_cpp_event_options(NvecdClient_C* client, const NvecdEventOptions_C* options, EventOptions* out) {
  if (options == nullptr) {
    return true;
  }
  NvecdEventOptions_C in;
  nvecdclient_event_options_init(&in);
  if (!read_versioned(options, &in)) {
    fail_struct_size(client, "NvecdEventOptions_C");
    return false;
  }
  if (in.has_timestamp != 0) {
    out->timestamp = in.timestamp;
  }
  return true;
}

//
// Result marshalling
//

void free_items(NvecdSearchResultItem_C* items, size_t count) {
  if (items == nullptr) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    free(items[i].id);
  }
  free(items);
}

// Copies @p src into a calloc'd array at *out; on failure the partial array stays at *out for the caller to free.
bool copy_items(const std::vector<SearchResultItem>& src, NvecdSearchResultItem_C** out) {
  if (src.empty()) {
    return true;
  }
  *out = static_cast<NvecdSearchResultItem_C*>(calloc(src.size(), sizeof(NvecdSearchResultItem_C)));
  if (*out == nullptr) {
    return false;
  }
  for (size_t i = 0; i < src.size(); ++i) {
    (*out)[i].id = strdup_safe(src[i].id);
    if ((*out)[i].id == nullptr) {
      return false;
    }
    (*out)[i].score = src[i].score;
  }
  return true;
}

void free_explain(NvecdExplain_C* rows, size_t count) {
  if (rows == nullptr) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    free(rows[i].id);
    if (rows[i].seeds != nullptr) {
      for (size_t seed = 0; seed < rows[i].seed_count; ++seed) {
        free(rows[i].seeds[seed]);
      }
      free(rows[i].seeds);
    }
  }
  free(rows);
}

void copy_optional(const std::optional<float>& value, float* out, int* has) {
  *has = value.has_value() ? 1 : 0;
  *out = value.value_or(0.0F);
}

// Same partial-ownership rule as copy_items.
bool copy_explain(const std::vector<Explain>& src, NvecdExplain_C** out) {
  if (src.empty()) {
    return true;
  }
  *out = static_cast<NvecdExplain_C*>(calloc(src.size(), sizeof(NvecdExplain_C)));
  if (*out == nullptr) {
    return false;
  }
  for (size_t i = 0; i < src.size(); ++i) {
    NvecdExplain_C& row = (*out)[i];
    row.id = strdup_safe(src[i].id);
    if (row.id == nullptr) {
      return false;
    }
    copy_optional(src[i].event_score, &row.event_score, &row.has_event_score);
    copy_optional(src[i].event_score_normalized, &row.event_score_normalized, &row.has_event_score_normalized);
    copy_optional(src[i].vector_score, &row.vector_score, &row.has_vector_score);
    copy_optional(src[i].vector_score_normalized, &row.vector_score_normalized, &row.has_vector_score_normalized);
    row.event_weight = src[i].event_weight;
    row.vector_weight = src[i].vector_weight;
    if (!src[i].seeds.empty()) {
      row.seeds = static_cast<char**>(calloc(src[i].seeds.size(), sizeof(char*)));
      if (row.seeds == nullptr) {
        return false;
      }
      row.seed_count = src[i].seeds.size();
      for (size_t seed = 0; seed < src[i].seeds.size(); ++seed) {
        row.seeds[seed] = strdup_safe(src[i].seeds[seed]);
        if (row.seeds[seed] == nullptr) {
          return false;
        }
      }
    }
  }
  return true;
}

void free_search_response(NvecdSearchResponse_C* result) {
  if (result == nullptr) {
    return;
  }
  free_items(result->results, result->count);
  free_explain(result->explain, result->explain_count);
  free_items(result->explored, result->explored_count);
  free(result->debug_mode);
  free(result);
}

int build_search_response(NvecdClient_C* client, const SearchResponse& src, NvecdSearchResponse_C** out) {
  auto* c_result = static_cast<NvecdSearchResponse_C*>(calloc(1, sizeof(NvecdSearchResponse_C)));
  if (c_result == nullptr) {
    return fail_allocation(client);
  }
  c_result->struct_size = sizeof(NvecdSearchResponse_C);
  // Counts are set first so a partial copy is freed in full.
  c_result->count = src.results.size();
  c_result->explain_count = src.explain.size();
  c_result->explored_count = src.explored.size();
  bool copied = copy_items(src.results, &c_result->results) && copy_explain(src.explain, &c_result->explain) &&
                copy_items(src.explored, &c_result->explored);
  if (copied && src.debug.has_value()) {
    c_result->has_debug = 1;
    c_result->debug_mode = strdup_safe(src.debug->mode);
    copied = c_result->debug_mode != nullptr;
    c_result->debug_query_time_us = src.debug->query_time_us;
    c_result->debug_candidates = src.debug->candidates;
    c_result->debug_results = src.debug->results;
  }
  if (!copied) {
    free_search_response(c_result);
    return fail_allocation(client);
  }
  *out = c_result;
  record_ok(client);
  return 0;
}

int finish_search(NvecdClient_C* client, const Expected<SearchResponse>& search, NvecdSearchResponse_C** out) {
  if (!search) {
    record_error(client, search.error());
    return -1;
  }
  return build_search_response(client, *search, out);
}

int finish_void(NvecdClient_C* client, const Expected<void>& result) {
  if (!result) {
    record_error(client, result.error());
    return -1;
  }
  record_ok(client);
  return 0;
}

int finish_string(NvecdClient_C* client, const Expected<std::string>& result, char** out) {
  if (!result) {
    record_error(client, result.error());
    return -1;
  }
  return copy_string_result(client, *result, out);
}

void free_context_states(NvecdContextStates_C* result) {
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

int build_context_states(NvecdClient_C* client, const std::vector<ContextState>& src, NvecdContextStates_C** out) {
  auto* c_result = static_cast<NvecdContextStates_C*>(calloc(1, sizeof(NvecdContextStates_C)));
  if (c_result == nullptr) {
    return fail_allocation(client);
  }
  c_result->struct_size = sizeof(NvecdContextStates_C);
  if (!src.empty()) {
    c_result->states = static_cast<NvecdContextState_C*>(calloc(src.size(), sizeof(NvecdContextState_C)));
    if (c_result->states == nullptr) {
      free_context_states(c_result);
      return fail_allocation(client);
    }
    c_result->count = src.size();
    for (size_t i = 0; i < src.size(); ++i) {
      c_result->states[i].id = strdup_safe(src[i].id);
      if (c_result->states[i].id == nullptr) {
        free_context_states(c_result);
        return fail_allocation(client);
      }
      c_result->states[i].score = src[i].score;
      c_result->states[i].timestamp = src[i].timestamp;
    }
  }
  *out = c_result;
  record_ok(client);
  return 0;
}

void free_dump_status(NvecdDumpStatus_C* status) {
  if (status == nullptr) {
    return;
  }
  free(status->filepath);
  free(status->error);
  free(status);
}

NvecdDumpState_C to_c_dump_state(DumpState state) {
  switch (state) {
    case DumpState::kIdle:
      return NVECDCLIENT_DUMP_IDLE;
    case DumpState::kInProgress:
      return NVECDCLIENT_DUMP_IN_PROGRESS;
    case DumpState::kCompleted:
      return NVECDCLIENT_DUMP_COMPLETED;
    case DumpState::kFailed:
      return NVECDCLIENT_DUMP_FAILED;
  }
  return NVECDCLIENT_DUMP_IDLE;
}

int build_dump_status(NvecdClient_C* client, const DumpStatus& src, NvecdDumpStatus_C** out) {
  auto* c_status = static_cast<NvecdDumpStatus_C*>(calloc(1, sizeof(NvecdDumpStatus_C)));
  if (c_status == nullptr) {
    return fail_allocation(client);
  }
  c_status->struct_size = sizeof(NvecdDumpStatus_C);
  c_status->status = to_c_dump_state(src.status);
  c_status->pid = src.pid;
  c_status->start_time = src.start_time;
  c_status->end_time = src.end_time;
  c_status->file_size = src.file_size;
  if (!strdup_or_null(src.filepath, &c_status->filepath) || !strdup_or_null(src.error, &c_status->error)) {
    free_dump_status(c_status);
    return fail_allocation(client);
  }
  *out = c_status;
  record_ok(client);
  return 0;
}

}  // namespace

// Implementation bodies are named *_impl; the barriers at the end of this file
// keep every exception, std::bad_alloc included, on the C++ side.

void nvecdclient_config_init_impl(NvecdClientConfig_C* config) {
  if (config == nullptr) {
    return;
  }
  const ClientConfig defaults;
  *config = NvecdClientConfig_C{};
  config->struct_size = sizeof(NvecdClientConfig_C);
  config->host = kDefaultHost.data();
  config->port = defaults.port;
  config->timeout_ms = defaults.timeout_ms;
  config->recv_buffer_bytes = defaults.recv_buffer_bytes;
  config->unix_socket_path = nullptr;
  config->readonly_retry_ms = defaults.readonly_retry_ms;
}

NvecdClient_C* nvecdclient_create_impl(const NvecdClientConfig_C* config) {
  if (config == nullptr) {
    return nullptr;
  }
  NvecdClientConfig_C in;
  nvecdclient_config_init_impl(&in);
  if (!read_versioned(config, &in)) {
    return nullptr;
  }
#ifdef NVECD_ENABLE_TEST_HOOKS
  nvecd::client::testing::MaybeFailCAllocationForTest();
#endif

  ClientConfig cpp_config;
  if (in.host != nullptr) {
    cpp_config.host = in.host;
  }
  if (in.port != 0) {
    cpp_config.port = in.port;
  }
  cpp_config.timeout_ms = in.timeout_ms;
  cpp_config.recv_buffer_bytes = in.recv_buffer_bytes;
  if (in.unix_socket_path != nullptr) {
    cpp_config.unix_socket_path = in.unix_socket_path;
  }
  cpp_config.readonly_retry_ms = in.readonly_retry_ms;

  auto client_c = std::make_unique<NvecdClient_C>();
  client_c->client = std::make_unique<NvecdClient>(std::move(cpp_config));
  return client_c.release();
}

void nvecdclient_destroy_impl(NvecdClient_C* client) {
  delete client;
}

int nvecdclient_connect_impl(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }
  return finish_void(client, client->client->Connect());
}

void nvecdclient_disconnect_impl(NvecdClient_C* client) {
  if (client == nullptr || client->client == nullptr) {
    return;
  }
  client->client->Disconnect();
  record_ok(client);
}

int nvecdclient_is_connected_impl(const NvecdClient_C* client) {
  if (client == nullptr || client->client == nullptr) {
    return 0;
  }
  return client->client->IsConnected() ? 1 : 0;
}

//
// Option initializers
//

void nvecdclient_event_options_init_impl(NvecdEventOptions_C* options) {
  if (options != nullptr) {
    *options = NvecdEventOptions_C{};
    options->struct_size = sizeof(NvecdEventOptions_C);
  }
}

void nvecdclient_filter_options_init_impl(NvecdFilterOptions_C* options) {
  if (options != nullptr) {
    *options = NvecdFilterOptions_C{};
    options->struct_size = sizeof(NvecdFilterOptions_C);
  }
}

void nvecdclient_simv_options_init_impl(NvecdSimvOptions_C* options) {
  if (options != nullptr) {
    *options = NvecdSimvOptions_C{};
    options->struct_size = sizeof(NvecdSimvOptions_C);
  }
}

void nvecdclient_sim_options_init_impl(NvecdSimOptions_C* options) {
  if (options != nullptr) {
    *options = NvecdSimOptions_C{};
    options->struct_size = sizeof(NvecdSimOptions_C);
  }
}

void nvecdclient_rec_options_init_impl(NvecdRecOptions_C* options) {
  if (options != nullptr) {
    *options = NvecdRecOptions_C{};
    options->struct_size = sizeof(NvecdRecOptions_C);
  }
}

//
// nvecd-specific commands
//

int nvecdclient_event_impl(NvecdClient_C* client, const char* ctx, NvecdEventType_C type, const char* id, int score,
                           const NvecdEventOptions_C* options) {
  if (!args_usable(client, {ctx, id})) {
    return -1;
  }
  EventOptions cpp_options;
  if (!to_cpp_event_options(client, options, &cpp_options)) {
    return -1;
  }
  switch (type) {
    case NVECDCLIENT_EVENT_ADD:
      return finish_void(client, client->client->Event(ctx, EventType::kAdd, id, score, cpp_options));
    case NVECDCLIENT_EVENT_SET:
      return finish_void(client, client->client->Event(ctx, EventType::kSet, id, score, cpp_options));
    case NVECDCLIENT_EVENT_DEL:
      if (score != 0) {
        return fail_argument(client, kEventDelArityText);
      }
      return finish_void(client, client->client->Event(ctx, EventType::kDel, id, cpp_options));
  }
  return fail_argument(client,
                       "Invalid type value: " + std::to_string(static_cast<int>(type)) + " (must be ADD, SET or DEL)");
}

int nvecdclient_vecset_impl(NvecdClient_C* client, const char* id, const float* vector, size_t dimension) {
  if (!args_usable(client, {id, vector})) {
    return -1;
  }
  return finish_void(client, client->client->Vecset(id, std::vector<float>(vector, vector + dimension)));
}

int nvecdclient_vecdel_impl(NvecdClient_C* client, const char* id) {
  if (!args_usable(client, {id})) {
    return -1;
  }
  return finish_void(client, client->client->Vecdel(id));
}

int nvecdclient_itemdel_impl(NvecdClient_C* client, const char* id) {
  if (!args_usable(client, {id})) {
    return -1;
  }
  return finish_void(client, client->client->Itemdel(id));
}

int nvecdclient_ctxdel_impl(NvecdClient_C* client, const char* ctx) {
  if (!args_usable(client, {ctx})) {
    return -1;
  }
  return finish_void(client, client->client->Ctxdel(ctx));
}

int nvecdclient_ctxget_impl(NvecdClient_C* client, const char* ctx, NvecdContextStates_C** result) {
  if (!args_usable(client, {ctx, result})) {
    return -1;
  }
  auto states = client->client->Ctxget(ctx);
  if (!states) {
    record_error(client, states.error());
    return -1;
  }
  return build_context_states(client, *states, result);
}

int nvecdclient_metaset_impl(NvecdClient_C* client, const char* id, const NvecdMetadataPair_C* pairs, size_t count) {
  if (!args_usable(client, {id})) {
    return -1;
  }
  if (count > 0 && pairs == nullptr) {
    return fail_argument(client, "Invalid argument: pairs is NULL with a non-zero count");
  }
  std::vector<detail::MetadataToken> tokens;
  tokens.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (pairs[i].key == nullptr || pairs[i].value == nullptr) {
      return fail_argument(client, "Invalid argument: metadata pair " + std::to_string(i) + " has a NULL key or value");
    }
    tokens.push_back(detail::MetadataToken{pairs[i].key, pairs[i].value, pairs[i].is_string != 0});
  }
  return finish_void(client, detail::SendMetaset(*client->client, id, tokens));
}

int nvecdclient_sim_impl(NvecdClient_C* client, const char* id, uint32_t top_k, NvecdSearchMode_C mode,
                         const NvecdSimOptions_C* options, NvecdSearchResponse_C** result) {
  if (!args_usable(client, {id, result})) {
    return -1;
  }
  if (!valid_mode(mode)) {
    return fail_argument(client, invalid_mode_text(mode));
  }
  SimOptions cpp_options;
  if (!to_cpp_sim_options(client, options, &cpp_options)) {
    return -1;
  }
  return finish_search(client, client->client->Sim(id, top_k, to_cpp_mode(mode), cpp_options), result);
}

int nvecdclient_simv_impl(NvecdClient_C* client, const float* vector, size_t dimension, uint32_t top_k,
                          const NvecdSimvOptions_C* options, NvecdSearchResponse_C** result) {
  if (!args_usable(client, {vector, result})) {
    return -1;
  }
  SimvOptions cpp_options;
  if (!to_cpp_simv_options(client, options, &cpp_options)) {
    return -1;
  }
  return finish_search(client, client->client->Simv(std::vector<float>(vector, vector + dimension), top_k, cpp_options),
                       result);
}

int nvecdclient_rec_impl(NvecdClient_C* client, const char* ctx, uint32_t top_k, NvecdSearchMode_C mode,
                         const NvecdRecOptions_C* options, NvecdSearchResponse_C** result) {
  if (!args_usable(client, {ctx, result})) {
    return -1;
  }
  if (!valid_mode(mode)) {
    return fail_argument(client, invalid_mode_text(mode));
  }
  RecOptions cpp_options;
  if (!to_cpp_rec_options(client, options, &cpp_options)) {
    return -1;
  }
  return finish_search(client, client->client->Rec(ctx, top_k, to_cpp_mode(mode), cpp_options), result);
}

int nvecdclient_top_impl(NvecdClient_C* client, uint32_t top_k, const NvecdFilterOptions_C* options,
                         NvecdSearchResponse_C** result) {
  if (!args_usable(client, {result})) {
    return -1;
  }
  FilterOptions cpp_options;
  if (!to_cpp_filter_options(client, options, &cpp_options)) {
    return -1;
  }
  return finish_search(client, client->client->Top(top_k, cpp_options), result);
}

//
// MygramDB-compatible commands
//

int nvecdclient_auth_impl(NvecdClient_C* client, const char* password) {
  if (!args_usable(client, {password})) {
    return -1;
  }
  return finish_void(client, client->client->Auth(password));
}

int nvecdclient_info_impl(NvecdClient_C* client, NvecdServerInfo_C** info) {
  if (!args_usable(client, {info})) {
    return -1;
  }
  auto cpp_result = client->client->Info();
  if (!cpp_result) {
    record_error(client, cpp_result.error());
    return -1;
  }

  auto* c_info = static_cast<NvecdServerInfo_C*>(calloc(1, sizeof(NvecdServerInfo_C)));
  if (c_info == nullptr) {
    return fail_allocation(client);
  }
  c_info->struct_size = sizeof(NvecdServerInfo_C);
  c_info->version = strdup_safe(cpp_result->version);
  if (c_info->version == nullptr) {
    free(c_info);
    return fail_allocation(client);
  }
  c_info->uptime_seconds = cpp_result->uptime_seconds;
  c_info->total_commands_processed = cpp_result->total_commands_processed;
  c_info->failed_commands = cpp_result->failed_commands;
  c_info->total_connections_received = cpp_result->total_connections_received;
  c_info->active_connections = cpp_result->active_connections;
  c_info->total_events = cpp_result->total_events;
  c_info->vectors = cpp_result->vectors;
  c_info->tracked_ids = cpp_result->tracked_ids;
  c_info->contexts = cpp_result->contexts;
  c_info->deleted_items = cpp_result->deleted_items;
  c_info->deleted_item_events_dropped = cpp_result->deleted_item_events_dropped;

  *info = c_info;
  record_ok(client);
  return 0;
}

int nvecdclient_get_config_impl(NvecdClient_C* client, char** config_str) {
  if (!args_usable(client, {config_str})) {
    return -1;
  }
  return finish_string(client, client->client->GetConfig(), config_str);
}

int nvecdclient_save_impl(NvecdClient_C* client, const char* filepath, char** saved_path, int* completed) {
  if (!args_usable(client, {saved_path, completed})) {
    return -1;
  }
  auto result = client->client->Save(filepath != nullptr ? filepath : "");
  if (!result) {
    record_error(client, result.error());
    return -1;
  }
  if (copy_string_result(client, result->filepath, saved_path) != 0) {
    return -1;
  }
  *completed = result->completed ? 1 : 0;
  return 0;
}

int nvecdclient_load_impl(NvecdClient_C* client, const char* filepath, char** loaded_path) {
  if (!args_usable(client, {filepath, loaded_path})) {
    return -1;
  }
  return finish_string(client, client->client->Load(filepath), loaded_path);
}

int nvecdclient_dump_verify_impl(NvecdClient_C* client, const char* filepath) {
  if (!args_usable(client, {filepath})) {
    return -1;
  }
  return finish_void(client, client->client->DumpVerify(filepath));
}

int nvecdclient_dump_info_impl(NvecdClient_C* client, const char* filepath, char** info_str) {
  if (!args_usable(client, {filepath, info_str})) {
    return -1;
  }
  return finish_string(client, client->client->DumpInfo(filepath), info_str);
}

int nvecdclient_dump_status_impl(NvecdClient_C* client, char** status_str) {
  if (!args_usable(client, {status_str})) {
    return -1;
  }
  return finish_string(client, client->client->DumpStatus(), status_str);
}

int nvecdclient_get_dump_status_impl(NvecdClient_C* client, NvecdDumpStatus_C** status) {
  if (!args_usable(client, {status})) {
    return -1;
  }
  auto cpp_result = client->client->GetDumpStatus();
  if (!cpp_result) {
    record_error(client, cpp_result.error());
    return -1;
  }
  return build_dump_status(client, *cpp_result, status);
}

int nvecdclient_cache_stats_impl(NvecdClient_C* client, char** stats_str) {
  if (!args_usable(client, {stats_str})) {
    return -1;
  }
  return finish_string(client, client->client->CacheStats(), stats_str);
}

int nvecdclient_get_cache_statistics_impl(NvecdClient_C* client, NvecdCacheStatistics_C** statistics) {
  if (!args_usable(client, {statistics})) {
    return -1;
  }
  auto cpp_result = client->client->GetCacheStatistics();
  if (!cpp_result) {
    record_error(client, cpp_result.error());
    return -1;
  }
  auto* c_stats = static_cast<NvecdCacheStatistics_C*>(calloc(1, sizeof(NvecdCacheStatistics_C)));
  if (c_stats == nullptr) {
    return fail_allocation(client);
  }
  const CacheStatistics& src = *cpp_result;
  c_stats->struct_size = sizeof(NvecdCacheStatistics_C);
  c_stats->cache_enabled = src.cache_enabled ? 1 : 0;
  c_stats->cache_entries = src.cache_entries;
  c_stats->cache_memory_bytes = src.cache_memory_bytes;
  c_stats->cache_memory_mb = src.cache_memory_mb;
  c_stats->min_query_cost_ms = src.min_query_cost_ms;
  c_stats->ttl_sec = src.ttl_sec;
  c_stats->compression_enabled = src.compression_enabled ? 1 : 0;
  c_stats->eviction_batch_size = src.eviction_batch_size;
  c_stats->max_memory_mb = src.max_memory_mb;
  c_stats->total_queries = src.total_queries;
  c_stats->cache_hits = src.cache_hits;
  c_stats->cache_misses = src.cache_misses;
  c_stats->cache_misses_invalidated = src.cache_misses_invalidated;
  c_stats->cache_misses_not_found = src.cache_misses_not_found;
  c_stats->cache_hit_rate = src.cache_hit_rate;
  c_stats->evictions = src.evictions;
  c_stats->ttl_expirations = src.ttl_expirations;
  c_stats->avg_hit_latency_ms = src.avg_hit_latency_ms;
  c_stats->avg_miss_latency_ms = src.avg_miss_latency_ms;
  c_stats->total_time_saved_ms = src.total_time_saved_ms;
  *statistics = c_stats;
  record_ok(client);
  return 0;
}

int nvecdclient_cache_clear_impl(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }
  return finish_void(client, client->client->CacheClear());
}

int nvecdclient_cache_enable_impl(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }
  return finish_void(client, client->client->CacheEnable());
}

int nvecdclient_cache_disable_impl(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }
  return finish_void(client, client->client->CacheDisable());
}

int nvecdclient_debug_on_impl(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }
  return finish_void(client, client->client->EnableDebug());
}

int nvecdclient_debug_off_impl(NvecdClient_C* client) {
  if (!args_usable(client, {})) {
    return -1;
  }
  return finish_void(client, client->client->DisableDebug());
}

int nvecdclient_send_command_impl(NvecdClient_C* client, const char* command, char** reply) {
  if (!args_usable(client, {command, reply})) {
    return -1;
  }
  return finish_string(client, client->client->SendCommand(command), reply);
}

//
// Errors
//

const char* nvecdclient_get_last_error_impl(const NvecdClient_C* client) {
  if (client == nullptr) {
    return kInvalidHandleText;
  }
  const std::lock_guard<std::mutex> lock(client->error_mutex);
  const auto slot = client->error_slots.find(std::this_thread::get_id());
  return slot == client->error_slots.end() ? "" : slot->second.message.c_str();
}

int nvecdclient_get_last_error_code_impl(const NvecdClient_C* client) {
  if (client == nullptr) {
    return NVECDCLIENT_ERR_INVALID_CLIENT_ARGUMENT;
  }
  const std::lock_guard<std::mutex> lock(client->error_mutex);
  const auto slot = client->error_slots.find(std::this_thread::get_id());
  return slot == client->error_slots.end() ? NVECDCLIENT_OK : slot->second.code;
}

//
// Freeing results
//

void nvecdclient_free_search_response_impl(NvecdSearchResponse_C* result) {
  free_search_response(result);
}

void nvecdclient_free_context_states_impl(NvecdContextStates_C* result) {
  free_context_states(result);
}

void nvecdclient_free_server_info_impl(NvecdServerInfo_C* info) {
  if (info == nullptr) {
    return;
  }
  free(info->version);
  free(info);
}

void nvecdclient_free_dump_status_impl(NvecdDumpStatus_C* status) {
  free_dump_status(status);
}

void nvecdclient_free_cache_statistics_impl(NvecdCacheStatistics_C* statistics) {
  free(statistics);
}

void nvecdclient_free_string_impl(char* str) {
  free(str);
}

//
// Exception barriers
//

namespace {

void record_c_api_exception(NvecdClient_C* client, bool out_of_memory) noexcept {
  if (client == nullptr) {
    return;
  }
  try {
    if (out_of_memory) {
      fail_allocation(client);
    } else {
      fail(client, NVECDCLIENT_ERR_PROTOCOL_ERROR, "Unhandled exception at C API boundary");
    }
  } catch (...) {
  }
}

}  // namespace

#define NVECD_C_INT_BARRIER(name, signature, arguments) \
  int name signature {                                  \
    try {                                               \
      return name##_impl arguments;                     \
    } catch (const std::bad_alloc&) {                   \
      record_c_api_exception(client, true);             \
    } catch (...) {                                     \
      record_c_api_exception(client, false);            \
    }                                                   \
    return -1;                                          \
  }

#define NVECD_C_OUT_BARRIER(name, signature, arguments, out_name) \
  int name signature {                                            \
    if (out_name != nullptr) {                                    \
      *out_name = nullptr;                                        \
    }                                                             \
    try {                                                         \
      return name##_impl arguments;                               \
    } catch (const std::bad_alloc&) {                             \
      record_c_api_exception(client, true);                       \
    } catch (...) {                                               \
      record_c_api_exception(client, false);                      \
    }                                                             \
    return -1;                                                    \
  }

#define NVECD_C_VOID_BARRIER(name, signature, arguments) \
  void name signature {                                  \
    try {                                                \
      name##_impl arguments;                             \
    } catch (...) {                                      \
    }                                                    \
  }

const char* nvecdclient_version(void) {
  return NVECDCLIENT_VERSION_STRING;
}

NVECD_C_VOID_BARRIER(nvecdclient_config_init, (NvecdClientConfig_C * config), (config))

NvecdClient_C* nvecdclient_create(const NvecdClientConfig_C* config) {
  try {
    return nvecdclient_create_impl(config);
  } catch (...) {
    return nullptr;
  }
}

NVECD_C_VOID_BARRIER(nvecdclient_destroy, (NvecdClient_C * client), (client))
NVECD_C_INT_BARRIER(nvecdclient_connect, (NvecdClient_C * client), (client))

void nvecdclient_disconnect(NvecdClient_C* client) {
  try {
    nvecdclient_disconnect_impl(client);
  } catch (const std::bad_alloc&) {
    record_c_api_exception(client, true);
  } catch (...) {
    record_c_api_exception(client, false);
  }
}

int nvecdclient_is_connected(const NvecdClient_C* client) {
  try {
    return nvecdclient_is_connected_impl(client);
  } catch (...) {
    return 0;
  }
}

NVECD_C_VOID_BARRIER(nvecdclient_event_options_init, (NvecdEventOptions_C * options), (options))
NVECD_C_VOID_BARRIER(nvecdclient_filter_options_init, (NvecdFilterOptions_C * options), (options))
NVECD_C_VOID_BARRIER(nvecdclient_simv_options_init, (NvecdSimvOptions_C * options), (options))
NVECD_C_VOID_BARRIER(nvecdclient_sim_options_init, (NvecdSimOptions_C * options), (options))
NVECD_C_VOID_BARRIER(nvecdclient_rec_options_init, (NvecdRecOptions_C * options), (options))

NVECD_C_INT_BARRIER(nvecdclient_event,
                    (NvecdClient_C * client, const char* ctx, NvecdEventType_C type, const char* id, int score,
                     const NvecdEventOptions_C* options),
                    (client, ctx, type, id, score, options))
NVECD_C_INT_BARRIER(nvecdclient_vecset, (NvecdClient_C * client, const char* id, const float* vector, size_t dimension),
                    (client, id, vector, dimension))
NVECD_C_INT_BARRIER(nvecdclient_vecdel, (NvecdClient_C * client, const char* id), (client, id))
NVECD_C_INT_BARRIER(nvecdclient_itemdel, (NvecdClient_C * client, const char* id), (client, id))
NVECD_C_INT_BARRIER(nvecdclient_ctxdel, (NvecdClient_C * client, const char* ctx), (client, ctx))
NVECD_C_OUT_BARRIER(nvecdclient_ctxget, (NvecdClient_C * client, const char* ctx, NvecdContextStates_C** result),
                    (client, ctx, result), result)
NVECD_C_INT_BARRIER(nvecdclient_metaset,
                    (NvecdClient_C * client, const char* id, const NvecdMetadataPair_C* pairs, size_t count),
                    (client, id, pairs, count))

NVECD_C_OUT_BARRIER(nvecdclient_sim,
                    (NvecdClient_C * client, const char* id, uint32_t top_k, NvecdSearchMode_C mode,
                     const NvecdSimOptions_C* options, NvecdSearchResponse_C** result),
                    (client, id, top_k, mode, options, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_simv,
                    (NvecdClient_C * client, const float* vector, size_t dimension, uint32_t top_k,
                     const NvecdSimvOptions_C* options, NvecdSearchResponse_C** result),
                    (client, vector, dimension, top_k, options, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_rec,
                    (NvecdClient_C * client, const char* ctx, uint32_t top_k, NvecdSearchMode_C mode,
                     const NvecdRecOptions_C* options, NvecdSearchResponse_C** result),
                    (client, ctx, top_k, mode, options, result), result)
NVECD_C_OUT_BARRIER(nvecdclient_top,
                    (NvecdClient_C * client, uint32_t top_k, const NvecdFilterOptions_C* options,
                     NvecdSearchResponse_C** result),
                    (client, top_k, options, result), result)

NVECD_C_INT_BARRIER(nvecdclient_auth, (NvecdClient_C * client, const char* password), (client, password))
NVECD_C_OUT_BARRIER(nvecdclient_info, (NvecdClient_C * client, NvecdServerInfo_C** info), (client, info), info)
NVECD_C_OUT_BARRIER(nvecdclient_get_config, (NvecdClient_C * client, char** config_str), (client, config_str),
                    config_str)

int nvecdclient_save(NvecdClient_C* client, const char* filepath, char** saved_path, int* completed) {
  if (saved_path != nullptr) {
    *saved_path = nullptr;
  }
  if (completed != nullptr) {
    *completed = 0;
  }
  try {
    return nvecdclient_save_impl(client, filepath, saved_path, completed);
  } catch (const std::bad_alloc&) {
    record_c_api_exception(client, true);
  } catch (...) {
    record_c_api_exception(client, false);
  }
  return -1;
}

NVECD_C_OUT_BARRIER(nvecdclient_load, (NvecdClient_C * client, const char* filepath, char** loaded_path),
                    (client, filepath, loaded_path), loaded_path)
NVECD_C_INT_BARRIER(nvecdclient_dump_verify, (NvecdClient_C * client, const char* filepath), (client, filepath))
NVECD_C_OUT_BARRIER(nvecdclient_dump_info, (NvecdClient_C * client, const char* filepath, char** info_str),
                    (client, filepath, info_str), info_str)
NVECD_C_OUT_BARRIER(nvecdclient_dump_status, (NvecdClient_C * client, char** status_str), (client, status_str),
                    status_str)
NVECD_C_OUT_BARRIER(nvecdclient_get_dump_status, (NvecdClient_C * client, NvecdDumpStatus_C** status), (client, status),
                    status)
NVECD_C_OUT_BARRIER(nvecdclient_cache_stats, (NvecdClient_C * client, char** stats_str), (client, stats_str), stats_str)
NVECD_C_OUT_BARRIER(nvecdclient_get_cache_statistics, (NvecdClient_C * client, NvecdCacheStatistics_C** statistics),
                    (client, statistics), statistics)

NVECD_C_INT_BARRIER(nvecdclient_cache_clear, (NvecdClient_C * client), (client))
NVECD_C_INT_BARRIER(nvecdclient_cache_enable, (NvecdClient_C * client), (client))
NVECD_C_INT_BARRIER(nvecdclient_cache_disable, (NvecdClient_C * client), (client))
NVECD_C_INT_BARRIER(nvecdclient_debug_on, (NvecdClient_C * client), (client))
NVECD_C_INT_BARRIER(nvecdclient_debug_off, (NvecdClient_C * client), (client))
NVECD_C_OUT_BARRIER(nvecdclient_send_command, (NvecdClient_C * client, const char* command, char** reply),
                    (client, command, reply), reply)

const char* nvecdclient_get_last_error(const NvecdClient_C* client) {
  try {
    return nvecdclient_get_last_error_impl(client);
  } catch (...) {
    return "Unhandled exception at C API boundary";
  }
}

int nvecdclient_get_last_error_code(const NvecdClient_C* client) {
  try {
    return nvecdclient_get_last_error_code_impl(client);
  } catch (...) {
    return NVECDCLIENT_ERR_PROTOCOL_ERROR;
  }
}

NVECD_C_VOID_BARRIER(nvecdclient_free_search_response, (NvecdSearchResponse_C * result), (result))
NVECD_C_VOID_BARRIER(nvecdclient_free_context_states, (NvecdContextStates_C * result), (result))
NVECD_C_VOID_BARRIER(nvecdclient_free_server_info, (NvecdServerInfo_C * info), (info))
NVECD_C_VOID_BARRIER(nvecdclient_free_dump_status, (NvecdDumpStatus_C * status), (status))
NVECD_C_VOID_BARRIER(nvecdclient_free_cache_statistics, (NvecdCacheStatistics_C * statistics), (statistics))
NVECD_C_VOID_BARRIER(nvecdclient_free_string, (char* str), (str))

#undef NVECD_C_INT_BARRIER
#undef NVECD_C_OUT_BARRIER
#undef NVECD_C_VOID_BARRIER

// NOLINTEND(readability-identifier-naming, cppcoreguidelines-owning-memory,
// cppcoreguidelines-no-malloc, readability-implicit-bool-conversion)
