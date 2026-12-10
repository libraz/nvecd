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
#include <cstddef>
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
  record(client, NVECDCLIENT_OK, {});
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
  bool usable = true;
  for (const void* argument : required) {
    usable = usable && argument != nullptr;
  }
  if (!usable) {
    fail_argument(client, "Invalid argument: a required pointer is NULL");
  }
  return usable;
}

constexpr size_t round_up(size_t value, size_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

/// Size of each versioned struct's first published layout, from its last field then; later fields are only appended.
template <typename T>
struct FirstLayoutSize;

// When a field is appended, keep the named last field and relax the assert to <=.
#define NVECD_C_FIRST_LAYOUT(type, last_field)                                                                      \
  template <>                                                                                                       \
  struct FirstLayoutSize<type> {                                                                                    \
    static constexpr size_t value = round_up(offsetof(type, last_field) + sizeof(type::last_field), alignof(type)); \
  };                                                                                                                \
  static_assert(FirstLayoutSize<type>::value == sizeof(type), #type " layout changed")
NVECD_C_FIRST_LAYOUT(NvecdClientConfig_C, readonly_retry_ms);
NVECD_C_FIRST_LAYOUT(NvecdEventOptions_C, has_timestamp);
NVECD_C_FIRST_LAYOUT(NvecdFilterOptions_C, has_diversify);
NVECD_C_FIRST_LAYOUT(NvecdSimvOptions_C, has_min_score);
NVECD_C_FIRST_LAYOUT(NvecdSimOptions_C, has_fusion_method);
NVECD_C_FIRST_LAYOUT(NvecdRecOptions_C, has_explore);
#undef NVECD_C_FIRST_LAYOUT

/**
 * @brief Read a caller's versioned struct into @p out
 *
 * @p out must already hold the *_init defaults. Copies min(struct_size, sizeof)
 * bytes; a struct_size below the first published layout is refused.
 */
template <typename T>
bool read_versioned(const T* in, T* out) {
  if (in->struct_size < FirstLayoutSize<T>::value) {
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

// A present text, empty included, is copied; false only when the allocation failed.
bool copy_text(const std::string& src, char** out) {
  *out = strdup_safe(src);
  return *out != nullptr;
}

// NULL when the key was missing; false only when the allocation failed.
bool copy_optional_text(const std::optional<std::string>& src, char** out) {
  *out = nullptr;
  return !src || copy_text(*src, out);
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

std::optional<SearchMode> to_cpp_mode(NvecdSearchMode_C mode) {
  switch (mode) {
    case NVECDCLIENT_MODE_EVENTS:
      return SearchMode::kEvents;
    case NVECDCLIENT_MODE_VECTORS:
      return SearchMode::kVectors;
    case NVECDCLIENT_MODE_FUSION:
      return SearchMode::kFusion;
  }
  return std::nullopt;
}

std::optional<EventType> to_cpp_event_type(NvecdEventType_C type) {
  switch (type) {
    case NVECDCLIENT_EVENT_ADD:
      return EventType::kAdd;
    case NVECDCLIENT_EVENT_SET:
      return EventType::kSet;
    case NVECDCLIENT_EVENT_DEL:
      return EventType::kDel;
  }
  return std::nullopt;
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

/// Value-initialises a versioned struct and stamps its struct_size.
template <typename T>
void init_versioned(T* value) {
  if (value != nullptr) {
    *value = T{};
    value->struct_size = sizeof(T);
  }
}

/// Reads the caller's @p options into a defaulted copy and hands it to @p apply; NULL options keep the defaults.
template <typename C, typename Apply>
bool read_options(NvecdClient_C* client, const C* options, const char* name, Apply apply) {
  if (options == nullptr) {
    return true;
  }
  C in;
  init_versioned(&in);
  if (!read_versioned(options, &in)) {
    fail_struct_size(client, name);
    return false;
  }
  return apply(in);
}

// Each to_cpp_* returns false with the slot set when the options are refused; NULL options give defaults.
bool to_cpp_filter_options(NvecdClient_C* client, const NvecdFilterOptions_C* options, FilterOptions* out) {
  return read_options(client, options, "NvecdFilterOptions_C",
                      [&](const NvecdFilterOptions_C& in) { return read_filter_fields(client, in, out); });
}

bool to_cpp_simv_options(NvecdClient_C* client, const NvecdSimvOptions_C* options, SimvOptions* out) {
  return read_options(client, options, "NvecdSimvOptions_C", [&](const NvecdSimvOptions_C& in) {
    if (!read_filter_fields(client, in, out)) {
      return false;
    }
    read_min_score(in, out);
    return true;
  });
}

bool to_cpp_sim_options(NvecdClient_C* client, const NvecdSimOptions_C* options, SimOptions* out) {
  return read_options(client, options, "NvecdSimOptions_C",
                      [&](const NvecdSimOptions_C& in) { return read_sim_fields(client, in, out); });
}

bool to_cpp_rec_options(NvecdClient_C* client, const NvecdRecOptions_C* options, RecOptions* out) {
  return read_options(client, options, "NvecdRecOptions_C", [&](const NvecdRecOptions_C& in) {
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
  });
}

bool to_cpp_event_options(NvecdClient_C* client, const NvecdEventOptions_C* options, EventOptions* out) {
  return read_options(client, options, "NvecdEventOptions_C", [&](const NvecdEventOptions_C& in) {
    if (in.has_timestamp != 0) {
      out->timestamp = in.timestamp;
    }
    return true;
  });
}

//
// Result marshalling
//

/// A zeroed result struct with its struct_size set; NULL when the allocation fails.
template <typename T>
T* alloc_result() {
  auto* result = static_cast<T*>(calloc(1, sizeof(T)));
  if (result != nullptr) {
    result->struct_size = sizeof(T);
  }
  return result;
}

void free_items(NvecdSearchResultItem_C* items, size_t count) {
  if (items == nullptr) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    free(items[i].id);
  }
  free(items);
}

// Copies @p src into a calloc'd array at *out, one id per row and @p fill for the rest; on failure the partial
// array stays at *out for the caller to free.
template <typename CRow, typename Row, typename Fill>
bool copy_rows(const std::vector<Row>& src, CRow** out, Fill fill) {
  if (src.empty()) {
    return true;
  }
  *out = static_cast<CRow*>(calloc(src.size(), sizeof(CRow)));
  if (*out == nullptr) {
    return false;
  }
  for (size_t i = 0; i < src.size(); ++i) {
    (*out)[i].id = strdup_safe(src[i].id);
    if ((*out)[i].id == nullptr || !fill((*out)[i], src[i])) {
      return false;
    }
  }
  return true;
}

// Same partial-ownership rule as copy_rows; the count is set once the array exists.
bool copy_string_array(const std::vector<std::string>& src, char*** out, size_t* count) {
  if (src.empty()) {
    return true;
  }
  *out = static_cast<char**>(calloc(src.size(), sizeof(char*)));
  if (*out == nullptr) {
    return false;
  }
  *count = src.size();
  for (size_t i = 0; i < src.size(); ++i) {
    (*out)[i] = strdup_safe(src[i]);
    if ((*out)[i] == nullptr) {
      return false;
    }
  }
  return true;
}

void free_string_array(char** items, size_t count) {
  if (items == nullptr) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    free(items[i]);
  }
  free(items);
}

bool copy_items(const std::vector<SearchResultItem>& src, NvecdSearchResultItem_C** out) {
  return copy_rows(src, out, [](NvecdSearchResultItem_C& row, const SearchResultItem& item) {
    row.score = item.score;
    return true;
  });
}

void free_explain(NvecdExplain_C* rows, size_t count) {
  if (rows == nullptr) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    free(rows[i].id);
    free_string_array(rows[i].seeds, rows[i].seed_count);
  }
  free(rows);
}

void copy_optional(const std::optional<float>& value, float* out, int* has) {
  *has = value.has_value() ? 1 : 0;
  *out = value.value_or(0.0F);
}

bool copy_explain(const std::vector<Explain>& src, NvecdExplain_C** out) {
  return copy_rows(src, out, [](NvecdExplain_C& row, const Explain& explain) {
    copy_optional(explain.event_score, &row.event_score, &row.has_event_score);
    copy_optional(explain.event_score_normalized, &row.event_score_normalized, &row.has_event_score_normalized);
    copy_optional(explain.vector_score, &row.vector_score, &row.has_vector_score);
    copy_optional(explain.vector_score_normalized, &row.vector_score_normalized, &row.has_vector_score_normalized);
    row.event_weight = explain.event_weight;
    row.vector_weight = explain.vector_weight;
    return copy_string_array(explain.seeds, &row.seeds, &row.seed_count);
  });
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
  auto* c_result = alloc_result<NvecdSearchResponse_C>();
  if (c_result == nullptr) {
    return fail_allocation(client);
  }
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

// Records a failed @p result; otherwise returns what @p build makes of its value.
template <typename T, typename Build>
int finish_with(NvecdClient_C* client, const Expected<T>& result, Build build) {
  if (!result) {
    record_error(client, result.error());
    return -1;
  }
  return build(*result);
}

int finish_search(NvecdClient_C* client, const Expected<SearchResponse>& search, NvecdSearchResponse_C** out) {
  return finish_with(client, search,
                     [&](const SearchResponse& value) { return build_search_response(client, value, out); });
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
  return finish_with(client, result, [&](const std::string& value) { return copy_string_result(client, value, out); });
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
  auto* c_result = alloc_result<NvecdContextStates_C>();
  if (c_result == nullptr) {
    return fail_allocation(client);
  }
  // The count is set first so a partial copy is freed in full.
  c_result->count = src.size();
  const bool copied = copy_rows(src, &c_result->states, [](NvecdContextState_C& row, const ContextState& state) {
    row.score = state.score;
    row.timestamp = state.timestamp;
    return true;
  });
  if (!copied) {
    free_context_states(c_result);
    return fail_allocation(client);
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
  auto* c_status = alloc_result<NvecdDumpStatus_C>();
  if (c_status == nullptr) {
    return fail_allocation(client);
  }
  c_status->status = to_c_dump_state(src.status);
  c_status->pid = src.pid;
  c_status->start_time = src.start_time;
  c_status->end_time = src.end_time;
  c_status->file_size = src.file_size;
  if (!copy_optional_text(src.filepath, &c_status->filepath) || !copy_optional_text(src.error, &c_status->error)) {
    free_dump_status(c_status);
    return fail_allocation(client);
  }
  *out = c_status;
  record_ok(client);
  return 0;
}

void free_server_info(NvecdServerInfo_C* info) {
  if (info == nullptr) {
    return;
  }
  free(info->version);
  free(info->used_memory_human);
  free(info->process_rss_human);
  free(info->process_rss_peak_human);
  free(info->total_system_memory_human);
  free(info->available_system_memory_human);
  free(info->replication_history_id);
  free(info->replication_source);
  free(info->replication_link_state);
  free(info->replication_last_handover_result);
  free(info);
}

NvecdReplicationRole_C to_c_replication_role(ReplicationRole role) {
  switch (role) {
    case ReplicationRole::kPrimary:
      return NVECDCLIENT_ROLE_PRIMARY;
    case ReplicationRole::kReplica:
      return NVECDCLIENT_ROLE_REPLICA;
  }
  return NVECDCLIENT_ROLE_PRIMARY;
}

NvecdHandoverState_C to_c_handover_state(HandoverState state) {
  switch (state) {
    case HandoverState::kNone:
      return NVECDCLIENT_HANDOVER_NONE;
    case HandoverState::kInProgress:
      return NVECDCLIENT_HANDOVER_IN_PROGRESS;
    case HandoverState::kUnresolved:
      return NVECDCLIENT_HANDOVER_UNRESOLVED;
  }
  return NVECDCLIENT_HANDOVER_NONE;
}

NvecdMemoryHealth_C to_c_memory_health(MemoryHealth health) {
  switch (health) {
    case MemoryHealth::kHealthy:
      return NVECDCLIENT_MEMORY_HEALTHY;
    case MemoryHealth::kWarning:
      return NVECDCLIENT_MEMORY_WARNING;
    case MemoryHealth::kCritical:
      return NVECDCLIENT_MEMORY_CRITICAL;
    case MemoryHealth::kUnknown:
      return NVECDCLIENT_MEMORY_UNKNOWN;
  }
  return NVECDCLIENT_MEMORY_UNKNOWN;
}

template <typename T>
void copy_optional_number(const std::optional<T>& src, T* value, int* has) {
  *value = src.value_or(T{});
  *has = src.has_value() ? 1 : 0;
}

int build_server_info(NvecdClient_C* client, const ServerInfo& src, NvecdServerInfo_C** out) {
  auto* c_info = alloc_result<NvecdServerInfo_C>();
  if (c_info == nullptr) {
    return fail_allocation(client);
  }
  if (!copy_text(src.version, &c_info->version) || !copy_text(src.used_memory_human, &c_info->used_memory_human) ||
      !copy_text(src.replication_history_id, &c_info->replication_history_id) ||
      !copy_text(src.replication_source, &c_info->replication_source) ||
      !copy_text(src.replication_link_state, &c_info->replication_link_state) ||
      !copy_text(src.replication_last_handover_result, &c_info->replication_last_handover_result) ||
      !copy_optional_text(src.process_rss_human, &c_info->process_rss_human) ||
      !copy_optional_text(src.process_rss_peak_human, &c_info->process_rss_peak_human) ||
      !copy_optional_text(src.total_system_memory_human, &c_info->total_system_memory_human) ||
      !copy_optional_text(src.available_system_memory_human, &c_info->available_system_memory_human)) {
    free_server_info(c_info);
    return fail_allocation(client);
  }
  c_info->uptime_seconds = src.uptime_seconds;
  c_info->total_commands_processed = src.total_commands_processed;
  c_info->failed_commands = src.failed_commands;
  c_info->total_connections_received = src.total_connections_received;
  c_info->active_connections = src.active_connections;
  c_info->total_events = src.total_events;
  c_info->vectors = src.vectors;
  c_info->tracked_ids = src.tracked_ids;
  c_info->contexts = src.contexts;
  c_info->deleted_items = src.deleted_items;
  c_info->deleted_item_events_dropped = src.deleted_item_events_dropped;
  c_info->http_connections_received = src.http_connections_received;
  c_info->http_active_connections = src.http_active_connections;
  c_info->connections_refused_limit = src.connections_refused_limit;
  c_info->connections_refused_acl = src.connections_refused_acl;
  c_info->connections_refused_per_ip = src.connections_refused_per_ip;
  c_info->connections_closed_response_buffer_limit = src.connections_closed_response_buffer_limit;
  c_info->requests_refused_acl = src.requests_refused_acl;
  c_info->requests_refused_rate_limit = src.requests_refused_rate_limit;
  c_info->requests_refused_buffer_limit = src.requests_refused_buffer_limit;
  c_info->requests_refused_busy = src.requests_refused_busy;
  c_info->requests_refused_auth = src.requests_refused_auth;
  c_info->busy_workers = src.busy_workers;
  c_info->queued_connections = src.queued_connections;
  c_info->http_busy_workers = src.http_busy_workers;
  c_info->event_commands = src.event_commands;
  c_info->sim_commands = src.sim_commands;
  c_info->vecset_commands = src.vecset_commands;
  c_info->wal_replay_records_skipped = src.wal_replay_records_skipped;
  c_info->dimension = src.dimension;
  c_info->used_memory_bytes = src.used_memory_bytes;
  c_info->vector_matrix_bytes = src.vector_matrix_bytes;
  c_info->events_bytes = src.events_bytes;
  c_info->vectors_bytes = src.vectors_bytes;
  c_info->cooccurrence_bytes = src.cooccurrence_bytes;
  c_info->metadata_bytes = src.metadata_bytes;
  c_info->metadata_items = src.metadata_items;
  c_info->ann_index_bytes = src.ann_index_bytes;
  c_info->ann_stash_bytes = src.ann_stash_bytes;
  c_info->memory_limit_bytes = src.memory_limit_bytes;
  c_info->decay_runs = src.decay_runs;
  c_info->decay_last_duration_ms = src.decay_last_duration_ms;
  c_info->decay_last_timestamp = src.decay_last_timestamp;
  c_info->cooccurrence_pairs = src.cooccurrence_pairs;
  c_info->cooccurrence_sweep_passes = src.cooccurrence_sweep_passes;
  c_info->cooccurrence_sweep_removed = src.cooccurrence_sweep_removed;
  c_info->contexts_evicted = src.contexts_evicted;
  c_info->context_states_evicted = src.context_states_evicted;
  c_info->snapshot_last_size_bytes = src.snapshot_last_size_bytes;
  c_info->snapshot_last_duration_ms = src.snapshot_last_duration_ms;
  c_info->wal_sequence = src.wal_sequence;
  c_info->wal_durable_sequence = src.wal_durable_sequence;
  c_info->replication_applied_sequence = src.replication_applied_sequence;
  c_info->replication_lag_records = src.replication_lag_records;
  c_info->replication_lag_ms = src.replication_lag_ms;
  c_info->replication_replicas = src.replication_replicas;
  c_info->replication_records_skipped = src.replication_records_skipped;
  c_info->replication_full_syncs = src.replication_full_syncs;
  c_info->replication_connections_refused_limit = src.replication_connections_refused_limit;
  c_info->replication_connections_refused_acl = src.replication_connections_refused_acl;
  c_info->replication_handshakes_refused = src.replication_handshakes_refused;
  c_info->memory_limited = src.memory_limited ? 1 : 0;
  c_info->memory_health = to_c_memory_health(src.memory_health);
  copy_optional_number(src.process_rss_bytes, &c_info->process_rss_bytes, &c_info->has_process_rss_bytes);
  copy_optional_number(src.process_rss_peak_bytes, &c_info->process_rss_peak_bytes,
                       &c_info->has_process_rss_peak_bytes);
  copy_optional_number(src.total_system_memory_bytes, &c_info->total_system_memory_bytes,
                       &c_info->has_total_system_memory_bytes);
  copy_optional_number(src.available_system_memory_bytes, &c_info->available_system_memory_bytes,
                       &c_info->has_available_system_memory_bytes);
  copy_optional_number(src.system_memory_usage_ratio, &c_info->system_memory_usage_ratio,
                       &c_info->has_system_memory_usage_ratio);
  c_info->role = to_c_replication_role(src.role);
  c_info->replication_config_mismatch = src.replication_config_mismatch ? 1 : 0;
  c_info->replication_handover_state = to_c_handover_state(src.replication_handover_state);
  *out = c_info;
  record_ok(client);
  return 0;
}

int build_cache_statistics(NvecdClient_C* client, const CacheStatistics& src, NvecdCacheStatistics_C** out) {
  auto* c_stats = alloc_result<NvecdCacheStatistics_C>();
  if (c_stats == nullptr) {
    return fail_allocation(client);
  }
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
  *out = c_stats;
  record_ok(client);
  return 0;
}

/// Shared body of SIM and REC: validates the mode, translates the options and runs @p search.
template <typename COptions, typename CppOptions, typename Search>
int run_moded_search(NvecdClient_C* client, const char* key, NvecdSearchMode_C mode, const COptions* options,
                     bool (*to_cpp)(NvecdClient_C*, const COptions*, CppOptions*), NvecdSearchResponse_C** result,
                     Search search) {
  if (!args_usable(client, {key, result})) {
    return -1;
  }
  const std::optional<SearchMode> cpp_mode = to_cpp_mode(mode);
  if (!cpp_mode.has_value()) {
    return fail_argument(client, invalid_mode_text(mode));
  }
  CppOptions cpp_options;
  if (!to_cpp(client, options, &cpp_options)) {
    return -1;
  }
  return finish_search(client, search(*client->client, *cpp_mode, cpp_options), result);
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
  if (client == nullptr) {
    return;
  }
  client->client->Disconnect();
  record_ok(client);
}

int nvecdclient_is_connected_impl(const NvecdClient_C* client) {
  if (client == nullptr) {
    return 0;
  }
  return client->client->IsConnected() ? 1 : 0;
}

//
// Option initializers
//

void nvecdclient_event_options_init_impl(NvecdEventOptions_C* options) {
  init_versioned(options);
}

void nvecdclient_filter_options_init_impl(NvecdFilterOptions_C* options) {
  init_versioned(options);
}

void nvecdclient_simv_options_init_impl(NvecdSimvOptions_C* options) {
  init_versioned(options);
}

void nvecdclient_sim_options_init_impl(NvecdSimOptions_C* options) {
  init_versioned(options);
}

void nvecdclient_rec_options_init_impl(NvecdRecOptions_C* options) {
  init_versioned(options);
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
  const std::optional<EventType> cpp_type = to_cpp_event_type(type);
  if (!cpp_type.has_value()) {
    return fail_argument(
        client, "Invalid type value: " + std::to_string(static_cast<int>(type)) + " (must be ADD, SET or DEL)");
  }
  // A DEL carrying a score takes the scored overload, which refuses it with the server's arity text.
  if (*cpp_type == EventType::kDel && score == 0) {
    return finish_void(client, client->client->Event(ctx, *cpp_type, id, cpp_options));
  }
  return finish_void(client, client->client->Event(ctx, *cpp_type, id, score, cpp_options));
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
  return finish_with(client, client->client->Ctxget(ctx), [&](const std::vector<ContextState>& states) {
    return build_context_states(client, states, result);
  });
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
  return run_moded_search(client, id, mode, options, to_cpp_sim_options, result,
                          [&](const NvecdClient& cpp, SearchMode cpp_mode, const SimOptions& cpp_options) {
                            return cpp.Sim(id, top_k, cpp_mode, cpp_options);
                          });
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
  return run_moded_search(client, ctx, mode, options, to_cpp_rec_options, result,
                          [&](const NvecdClient& cpp, SearchMode cpp_mode, const RecOptions& cpp_options) {
                            return cpp.Rec(ctx, top_k, cpp_mode, cpp_options);
                          });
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
  return finish_with(client, client->client->Info(),
                     [&](const ServerInfo& value) { return build_server_info(client, value, info); });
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
  return finish_with(client, client->client->Save(filepath != nullptr ? filepath : ""), [&](const auto& saved) {
    if (copy_string_result(client, saved.filepath, saved_path) != 0) {
      return -1;
    }
    *completed = saved.completed ? 1 : 0;
    return 0;
  });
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
  return finish_with(client, client->client->GetDumpStatus(),
                     [&](const DumpStatus& value) { return build_dump_status(client, value, status); });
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
  return finish_with(client, client->client->GetCacheStatistics(),
                     [&](const CacheStatistics& value) { return build_cache_statistics(client, value, statistics); });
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
  free_server_info(info);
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
