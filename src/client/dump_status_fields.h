/**
 * @file dump_status_fields.h
 * @brief DUMP STATUS key of every DumpStatus member, shared by the parser and its tests (not installed)
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "client/nvecdclient.h"

namespace nvecd::client::detail {

/// One DumpStatus member and the DUMP STATUS key it holds.
struct DumpStatusField {
  using Member =
      std::variant<DumpState DumpStatus::*, uint64_t DumpStatus::*, std::optional<std::string> DumpStatus::*>;
  std::string_view key;
  Member member;
};

// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
/// In member order.
inline constexpr DumpStatusField kDumpStatusFields[] = {
    {"status", &DumpStatus::status},         {"filepath", &DumpStatus::filepath}, {"pid", &DumpStatus::pid},
    {"start_time", &DumpStatus::start_time}, {"end_time", &DumpStatus::end_time}, {"file_size", &DumpStatus::file_size},
    {"error", &DumpStatus::error},
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)

}  // namespace nvecd::client::detail
