/**
 * @file debug_info_fields.h
 * @brief DEBUG block key of every DebugInfo member, shared by the parser and its tests (not installed)
 */

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

#include "client/nvecdclient.h"

namespace nvecd::client::detail {

/// One DebugInfo member and the DEBUG block key it holds.
struct DebugInfoField {
  using Member = std::variant<std::string DebugInfo::*, uint64_t DebugInfo::*>;
  std::string_view key;
  Member member;
};

// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
/// In member order.
inline constexpr DebugInfoField kDebugInfoFields[] = {
    {"mode", &DebugInfo::mode},
    {"query_time_us", &DebugInfo::query_time_us},
    {"candidates", &DebugInfo::candidates},
    {"results", &DebugInfo::results},
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)

}  // namespace nvecd::client::detail
