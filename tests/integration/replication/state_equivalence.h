/**
 * @file state_equivalence.h
 * @brief Content comparison of two running nodes' stores
 *
 * Each node writes a snapshot with DUMP SAVE and the file is read back into
 * fresh stores in-process, because no wire read enumerates every context,
 * vector and edge. Events, vectors, metadata and deleted items must match
 * exactly; co-occurrence edges and popularity are compared as effective values
 * within a relative error, and a value near its threshold counts as absent.
 * Capture only after the scenario under test: DUMP SAVE checkpoints and truncates the WAL.
 */

#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "../test_tcp_client.h"
#include "config/config.h"
#include "events/co_occurrence_index.h"
#include "events/event_store.h"
#include "events/item_state.h"
#include "server/handlers/dump_handler.h"
#include "storage/snapshot_format_v1.h"
#include "utils/error.h"
#include "utils/expected.h"
#include "vectors/metadata.h"
#include "vectors/metadata_store.h"
#include "vectors/vector_store.h"

namespace nvecd::test {

/// Relative error allowed between two nodes' effective co-occurrence and popularity values.
inline constexpr double kEffectiveValueRelativeTolerance = 1e-9;
/// A value below threshold × (1 + this) on either node counts as absent on both.
inline constexpr double kThresholdSlack = 1e-6;
/// Differences listed in a failure message; the total is always reported.
inline constexpr size_t kDefaultMaxReportedDifferences = 20;
/// Upper bound on a fork-mode DUMP SAVE in a test.
inline constexpr std::chrono::seconds kDumpSaveDeadline{30};
inline constexpr std::chrono::milliseconds kDumpStatusPollInterval{20};

/// Everything a node's stores hold, keyed so that two captures compare entry by entry.
struct StoreContent {
  std::vector<std::string> contexts;                             ///< Write-recency order, oldest first
  std::map<std::string, std::vector<events::ItemState>> states;  ///< Per context, oldest first
  std::map<std::string, vectors::Vector> vectors;
  std::map<std::string, vectors::Metadata> metadata;  ///< Non-empty entries only; a snapshot drops empty ones
  std::set<std::string> deleted_items;
  std::map<std::pair<std::string, std::string>, double> edges;  ///< Directed, effective, at or above threshold
  std::map<std::string, double> popularity;                     ///< Effective, above threshold
  double edge_threshold = events::kMinEdgeMagnitude;            ///< The loaded index's EdgeThreshold()
};

/// Read a snapshot file into fresh stores built from @p node_config, as the server builds its own, and flatten them.
inline utils::Expected<StoreContent, utils::Error> LoadStoreContent(const std::string& snapshot_path,
                                                                    const config::Config& node_config) {
  config::Config loaded_config;
  events::EventStore event_store(node_config.events);
  events::CoOccurrenceIndex co_index(server::handlers::MakeCoOccurrenceConfig(node_config.events));
  vectors::VectorStore vector_store(node_config.vectors);
  vectors::MetadataStore metadata_store;
  auto loaded = storage::snapshot_v1::ReadSnapshotV1(snapshot_path, loaded_config, event_store, co_index, vector_store,
                                                     nullptr, nullptr, nullptr, &metadata_store);
  if (!loaded) {
    return utils::MakeUnexpected(loaded.error());
  }

  StoreContent content;
  content.edge_threshold = co_index.EdgeThreshold();
  content.contexts = event_store.GetContextsByWriteRecency();
  for (const auto& ctx : content.contexts) {
    content.states[ctx] = event_store.GetStates(ctx);
  }
  for (const auto& id : vector_store.GetAllIds()) {
    if (auto vec = vector_store.GetVector(id)) {
      content.vectors.emplace(id, std::move(*vec));
    }
  }
  {
    auto lock = metadata_store.AcquireReadLock();
    for (const auto& [id, meta] : metadata_store.GetAll()) {
      if (!meta.empty()) {
        content.metadata.emplace(id, meta);
      }
    }
  }
  for (auto& id : event_store.GetDeletedItems()) {
    content.deleted_items.insert(std::move(id));
  }

  for (const auto& item : co_index.GetRowItems()) {
    for (const auto& [neighbor, effective] : co_index.GetEffectiveEdges(item)) {
      content.edges[{item, neighbor}] = effective;
    }
  }
  for (const auto& [id, score] : co_index.GetAllItemScores()) {
    content.popularity[id] = score;
  }
  return content;
}

/// Outcome of a comparison: the total number of differences and the first few, described.
struct EquivalenceReport {
  size_t total = 0;
  std::vector<std::string> shown;
  size_t max_shown = kDefaultMaxReportedDifferences;

  bool Equal() const { return total == 0; }

  void Add(const std::string& difference) {
    if (shown.size() < max_shown) {
      shown.push_back(difference);
    }
    ++total;
  }

  std::string Describe(const std::string& name_a, const std::string& name_b) const {
    std::ostringstream out;
    out << total << " difference(s) between " << name_a << " (a) and " << name_b << " (b)";
    if (total > shown.size()) {
      out << ", first " << shown.size();
    }
    out << ":\n";
    for (const auto& line : shown) {
      out << "  " << line << "\n";
    }
    return out.str();
  }
};

namespace equivalence_detail {

inline std::string Quote(const std::string& text) {
  return "'" + text + "'";
}

inline std::string Format(const events::ItemState& state) {
  std::ostringstream out;
  out.precision(17);
  out << "{item=" << state.item_id << " score=" << state.score << " ts=" << state.timestamp
      << " decay_log=" << state.decay_log << "}";
  return out.str();
}

inline bool SameState(const events::ItemState& a, const events::ItemState& b) {
  return a.item_id == b.item_id && a.score == b.score && a.timestamp == b.timestamp && a.decay_log == b.decay_log;
}

inline std::string Format(const vectors::Vector& vec) {
  std::ostringstream out;
  out.precision(9);
  out << "dim=" << vec.data.size() << (vec.normalized ? " normalized" : "") << " [";
  constexpr size_t kShownComponents = 4;
  for (size_t i = 0; i < vec.data.size() && i < kShownComponents; ++i) {
    out << (i == 0 ? "" : " ") << vec.data[i];
  }
  out << (vec.data.size() > kShownComponents ? " ...]" : "]");
  return out.str();
}

inline std::string Format(const vectors::Metadata& meta) {
  const std::map<std::string, vectors::MetadataValue> sorted(meta.begin(), meta.end());
  std::ostringstream out;
  out.precision(17);
  out << "{";
  bool first = true;
  for (const auto& [field, value] : sorted) {
    out << (first ? "" : ", ") << field << "=";
    std::visit(
        [&out](const auto& v) {
          if constexpr (std::is_same_v<std::decay_t<decltype(v)>, std::string>) {
            out << '"' << v << '"';
          } else if constexpr (std::is_same_v<std::decay_t<decltype(v)>, bool>) {
            out << (v ? "true" : "false");
          } else {
            out << v;
          }
        },
        value);
    first = false;
  }
  out << "}";
  return out.str();
}

/// Exact comparison of two keyed maps; @p describe names a key, @p format a value, @p same compares two values.
template <typename Map, typename Describe, typename FormatValue, typename Same>
void CompareExact(const Map& a, const Map& b, EquivalenceReport& report, Describe describe, FormatValue format,
                  Same same) {
  for (const auto& [key, value] : a) {
    const auto it = b.find(key);
    if (it == b.end()) {
      report.Add(describe(key) + ": only in a " + format(value));
    } else if (!same(value, it->second)) {
      report.Add(describe(key) + ": a " + format(value) + " vs b " + format(it->second));
    }
  }
  for (const auto& [key, value] : b) {
    if (a.find(key) == a.end()) {
      report.Add(describe(key) + ": only in b " + format(value));
    }
  }
}

/// Effective-value comparison: absent below @p absent_below on either side, else relative error.
template <typename Key, typename Describe>
void CompareEffective(const std::map<Key, double>& a, const std::map<Key, double>& b, double absent_below,
                      EquivalenceReport& report, Describe describe) {
  std::set<Key> keys;
  for (const auto& entry : a) {
    keys.insert(entry.first);
  }
  for (const auto& entry : b) {
    keys.insert(entry.first);
  }
  for (const auto& key : keys) {
    const auto ia = a.find(key);
    const auto ib = b.find(key);
    const double va = ia == a.end() ? 0.0 : ia->second;
    const double vb = ib == b.end() ? 0.0 : ib->second;
    const bool present_a = !(std::abs(va) < absent_below);
    const bool present_b = !(std::abs(vb) < absent_below);
    if (present_a != present_b) {
      std::ostringstream out;
      out.precision(17);
      out << describe(key) << ": present only in " << (present_a ? "a" : "b") << " (a " << va << ", b " << vb << ")";
      report.Add(out.str());
      continue;
    }
    if (!present_a) {
      continue;
    }
    const double scale = std::max(std::abs(va), std::abs(vb));
    if (std::abs(va - vb) > kEffectiveValueRelativeTolerance * scale) {
      std::ostringstream out;
      out.precision(17);
      out << describe(key) << ": a " << va << " vs b " << vb << " (relative error " << std::abs(va - vb) / scale << ")";
      report.Add(out.str());
    }
  }
}

}  // namespace equivalence_detail

/// Compare two captures. Thresholds use the larger of the two nodes' edge thresholds.
inline EquivalenceReport CompareStoreContent(const StoreContent& a, const StoreContent& b,
                                             size_t max_shown = kDefaultMaxReportedDifferences) {
  namespace detail = equivalence_detail;
  EquivalenceReport report;
  report.max_shown = max_shown;

  if (a.contexts != b.contexts) {
    report.Add("contexts: write-recency order differs (a " + std::to_string(a.contexts.size()) + " contexts, b " +
               std::to_string(b.contexts.size()) + ")");
  }
  for (const auto& [ctx, states_a] : a.states) {
    const auto it = b.states.find(ctx);
    if (it == b.states.end()) {
      report.Add("events " + detail::Quote(ctx) + ": only in a (" + std::to_string(states_a.size()) + " states)");
      continue;
    }
    const auto& states_b = it->second;
    const size_t common = std::min(states_a.size(), states_b.size());
    for (size_t i = 0; i < common; ++i) {
      if (!detail::SameState(states_a[i], states_b[i])) {
        report.Add("events " + detail::Quote(ctx) + "[" + std::to_string(i) + "]: a " + detail::Format(states_a[i]) +
                   " vs b " + detail::Format(states_b[i]));
      }
    }
    if (states_a.size() != states_b.size()) {
      report.Add("events " + detail::Quote(ctx) + ": a holds " + std::to_string(states_a.size()) + " states, b " +
                 std::to_string(states_b.size()));
    }
  }
  for (const auto& [ctx, states_b] : b.states) {
    if (a.states.find(ctx) == a.states.end()) {
      report.Add("events " + detail::Quote(ctx) + ": only in b (" + std::to_string(states_b.size()) + " states)");
    }
  }

  const auto by_id = [](const std::string& prefix) {
    return [prefix](const std::string& id) { return prefix + " " + detail::Quote(id); };
  };
  detail::CompareExact(
      a.vectors, b.vectors, report, by_id("vector"), [](const vectors::Vector& v) { return detail::Format(v); },
      [](const vectors::Vector& x, const vectors::Vector& y) {
        return x.normalized == y.normalized && x.data == y.data;
      });
  detail::CompareExact(
      a.metadata, b.metadata, report, by_id("metadata"), [](const vectors::Metadata& m) { return detail::Format(m); },
      [](const vectors::Metadata& x, const vectors::Metadata& y) { return x == y; });
  for (const auto& id : a.deleted_items) {
    if (b.deleted_items.count(id) == 0) {
      report.Add("deleted item " + detail::Quote(id) + ": only in a");
    }
  }
  for (const auto& id : b.deleted_items) {
    if (a.deleted_items.count(id) == 0) {
      report.Add("deleted item " + detail::Quote(id) + ": only in b");
    }
  }

  const double edge_absent_below = std::max(a.edge_threshold, b.edge_threshold) * (1.0 + kThresholdSlack);
  detail::CompareEffective(a.edges, b.edges, edge_absent_below, report,
                           [](const std::pair<std::string, std::string>& edge) {
                             return "edge " + detail::Quote(edge.first) + " -> " + detail::Quote(edge.second);
                           });
  const double popularity_absent_below = events::kMinItemScore * (1.0 + kThresholdSlack);
  detail::CompareEffective(a.popularity, b.popularity, popularity_absent_below, report, by_id("popularity"));
  return report;
}

/// gtest-friendly form of CompareStoreContent.
inline ::testing::AssertionResult StoreContentEquivalent(const StoreContent& a, const StoreContent& b,
                                                         const std::string& name_a, const std::string& name_b,
                                                         size_t max_shown = kDefaultMaxReportedDifferences) {
  const auto report = CompareStoreContent(a, b, max_shown);
  if (report.Equal()) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure() << report.Describe(name_a, name_b);
}

/**
 * @brief DUMP SAVE @p file_name on a node over TCP and wait until the file is complete
 *
 * Handles both snapshot modes: lock mode answers once the file exists, fork
 * mode is polled through DUMP STATUS. The saved file becomes a recovery base
 * of that node, so it is left in place.
 */
inline ::testing::AssertionResult SaveSnapshotOverTcp(uint16_t tcp_port, const std::string& file_name) {
  TcpClient client("127.0.0.1", tcp_port);
  const std::string reply = client.SendCommand("DUMP SAVE " + file_name);
  if (reply.rfind("OK DUMP_SAVED", 0) == 0) {
    return ::testing::AssertionSuccess();
  }
  if (reply.rfind("OK DUMP_SAVE_STARTED", 0) != 0) {
    return ::testing::AssertionFailure() << "DUMP SAVE " << file_name << " failed: " << reply;
  }
  const auto deadline = std::chrono::steady_clock::now() + kDumpSaveDeadline;
  std::string status;
  while (std::chrono::steady_clock::now() < deadline) {
    status = client.SendCommand("DUMP STATUS");
    const std::string state = ParseResponseField(status, "status");
    if (state == "completed") {
      return ::testing::AssertionSuccess();
    }
    if (state == "failed") {
      return ::testing::AssertionFailure() << "DUMP SAVE " << file_name << " failed: " << status;
    }
    std::this_thread::sleep_for(kDumpStatusPollInterval);
  }
  return ::testing::AssertionFailure() << "DUMP SAVE " << file_name << " did not finish; last status: " << status;
}

/**
 * @brief Snapshot a running node and read the file back
 * @param tcp_port The node's TCP port
 * @param snapshot_dir The node's snapshot.dir, where DUMP SAVE resolves a bare name
 * @param file_name Bare file name ending in .nvec
 * @param node_config The node's configuration (store settings and edge threshold)
 */
inline utils::Expected<StoreContent, utils::Error> CaptureNodeContent(uint16_t tcp_port,
                                                                      const std::filesystem::path& snapshot_dir,
                                                                      const std::string& file_name,
                                                                      const config::Config& node_config) {
  const auto saved = SaveSnapshotOverTcp(tcp_port, file_name);
  if (!saved) {
    return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kInternalError, saved.message()));
  }
  return LoadStoreContent((snapshot_dir / file_name).string(), node_config);
}

}  // namespace nvecd::test
