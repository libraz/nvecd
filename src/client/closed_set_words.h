/**
 * @file closed_set_words.h
 * @brief Word of every closed-set enumerator a reply carries, shared by the parser and its tests (not installed)
 */

#pragma once

#include <string_view>

#include "client/nvecdclient.h"

namespace nvecd::client::detail {

/// A word of a closed set and the enumerator it reads as.
template <typename Enum>
struct WordValue {
  std::string_view word;
  Enum value;
};

// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
inline constexpr WordValue<DumpState> kDumpStates[] = {
    {"idle", DumpState::kIdle},
    {"in_progress", DumpState::kInProgress},
    {"completed", DumpState::kCompleted},
    {"failed", DumpState::kFailed},
};
inline constexpr WordValue<ReplicationRole> kReplicationRoles[] = {
    {"primary", ReplicationRole::kPrimary},
    {"replica", ReplicationRole::kReplica},
};
inline constexpr WordValue<HandoverState> kHandoverStates[] = {
    {"none", HandoverState::kNone},
    {"in_progress", HandoverState::kInProgress},
    {"unresolved", HandoverState::kUnresolved},
};
inline constexpr WordValue<MemoryHealth> kMemoryHealths[] = {
    {"healthy", MemoryHealth::kHealthy},
    {"warning", MemoryHealth::kWarning},
    {"critical", MemoryHealth::kCritical},
    {"unknown", MemoryHealth::kUnknown},
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)

}  // namespace nvecd::client::detail
