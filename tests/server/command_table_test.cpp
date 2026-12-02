/**
 * @file command_table_test.cpp
 * @brief The command table agrees with what the parser accepts
 */

#include "server/command_table.h"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "server/argument_validation.h"
#include "server/command_parser.h"
#include "server/server_types.h"

using namespace nvecd::server;
using namespace nvecd::server::command_table;

namespace {

/// A parseable line for one command form; options go between head and tail.
struct Sample {
  std::string_view verb;
  std::string_view subcommand;
  std::string_view head;
  std::string_view tail;
};

constexpr Sample kSamples[] = {
    {"EVENT", "", "EVENT ctx1 ADD item1 10", ""},
    {"VECSET", "", "VECSET item1 0.1 0.2", ""},
    {"VECDEL", "", "VECDEL item1", ""},
    {"METASET", "", "METASET item1 genre:rock", ""},
    {"ITEMDEL", "", "ITEMDEL item1", ""},
    {"CTXDEL", "", "CTXDEL ctx1", ""},
    {"CTXGET", "", "CTXGET ctx1", ""},
    {"SIM", "", "SIM item1 5", ""},
    {"SIMV", "", "SIMV 5", "0.1 0.2"},
    {"REC", "", "REC ctx1 5", ""},
    {"TOP", "", "TOP 5", ""},
    {"INFO", "", "INFO", ""},
    {"CONFIG", "SHOW", "CONFIG SHOW", ""},
    {"CONFIG", "HELP", "CONFIG HELP", ""},
    {"CONFIG", "VERIFY", "CONFIG VERIFY nvecd.yaml", ""},
    {"DUMP", "STATUS", "DUMP STATUS", ""},
    {"DUMP", "SAVE", "DUMP SAVE", ""},
    {"DUMP", "LOAD", "DUMP LOAD snapshot.nvec", ""},
    {"DUMP", "VERIFY", "DUMP VERIFY snapshot.nvec", ""},
    {"DUMP", "INFO", "DUMP INFO snapshot.nvec", ""},
    {"CACHE", "STATS", "CACHE STATS", ""},
    {"CACHE", "CLEAR", "CACHE CLEAR", ""},
    {"CACHE", "ENABLE", "CACHE ENABLE", ""},
    {"CACHE", "DISABLE", "CACHE DISABLE", ""},
    {"DEBUG", "ON", "DEBUG ON", ""},
    {"DEBUG", "OFF", "DEBUG OFF", ""},
    {"REPLICATION", "STATUS", "REPLICATION STATUS", ""},
    {"REPLICATION", "FOLLOW", "REPLICATION FOLLOW host1 7000", ""},
    {"REPLICATION", "PROMOTE", "REPLICATION PROMOTE", ""},
    {"REPLICATION", "HANDOVER", "REPLICATION HANDOVER host1 7000 5000", ""},
    {"SET", "", "SET cache.enabled true", ""},
    {"GET", "", "GET cache.enabled", ""},
    {"SHOW", "VARIABLES", "SHOW VARIABLES", ""},
    {"AUTH", "", "AUTH secret", ""},
};

/// A value each option accepts on its own under the default mode.
constexpr std::pair<std::string_view, std::string_view> kOptionValues[] = {
    {"mode", "fusion"},
    {"adaptive", "on"},
    {"filter", "category=books"},
    {"min_score", "0.5"},
    {"max_seeds", "3"},
    {"exclude_seen", "off"},
    {"exclude", "a|b"},
    {"diversify", "brand:2"},
    {"explain", "on"},
    {"events_norm", "popularity"},
    {"fusion_method", "rrf"},
    {"explore", "0.25:3"},
    {"timestamp", "1700000000"},
};

std::string RowName(const CommandSpec& row) {
  std::string name(row.verb);
  if (!row.subcommand.empty()) {
    name += " ";
    name += row.subcommand;
  }
  return name;
}

const Sample* FindSample(const CommandSpec& row) {
  for (const auto& sample : kSamples) {
    if (sample.verb == row.verb && sample.subcommand == row.subcommand) {
      return &sample;
    }
  }
  return nullptr;
}

std::string_view ValueFor(std::string_view option) {
  for (const auto& [name, value] : kOptionValues) {
    if (name == option) {
      return value;
    }
  }
  return {};
}

/// The sample line with @p option_token placed where the command takes options.
std::string Render(const Sample& sample, std::string_view option_token = {}) {
  std::string line(sample.head);
  if (!option_token.empty()) {
    line += " ";
    line += option_token;
  }
  if (!sample.tail.empty()) {
    line += " ";
    line += sample.tail;
  }
  return line;
}

std::string OptionToken(std::string_view name, std::string_view value) {
  return std::string(name) + "=" + std::string(value);
}

}  // namespace

TEST(CommandTableTest, NoTwoRowsShareVerbAndSubcommand) {
  std::set<std::pair<std::string_view, std::string_view>> seen;
  for (const auto& row : kCommands) {
    EXPECT_TRUE(seen.emplace(row.verb, row.subcommand).second) << "duplicate row " << RowName(row);
  }
}

TEST(CommandTableTest, EveryRowParsesToItsType) {
  for (const auto& row : kCommands) {
    SCOPED_TRACE(RowName(row));
    const Sample* sample = FindSample(row);
    ASSERT_NE(sample, nullptr) << "no sample line for " << RowName(row);
    auto parsed = ParseCommand(Render(*sample));
    ASSERT_TRUE(parsed.has_value()) << Render(*sample) << ": " << parsed.error().message();
    EXPECT_EQ(parsed->type, row.type);
  }
}

TEST(CommandTableTest, EveryAllowedSearchOptionIsAcceptedAndOthersAreRefused) {
  for (const auto& row : kCommands) {
    if (row.search_options == 0) {
      continue;
    }
    const Sample* sample = FindSample(row);
    ASSERT_NE(sample, nullptr) << "no sample line for " << RowName(row);
    for (const auto& option : kSearchOptions) {
      SCOPED_TRACE(RowName(row) + " " + std::string(option.name));
      const std::string_view value = ValueFor(option.name);
      ASSERT_FALSE(value.empty()) << "no sample value for option " << option.name;
      const std::string token = OptionToken(option.name, value);
      auto parsed = ParseCommand(Render(*sample, token));
      if ((row.search_options & option.bit) != 0) {
        EXPECT_TRUE(parsed.has_value()) << Render(*sample, token) << ": " << parsed.error().message();
      } else {
        ASSERT_FALSE(parsed.has_value()) << Render(*sample, token);
        EXPECT_EQ(parsed.error().message(), UnsupportedSearchOption(row.verb, option.name, token).message());
      }
    }
  }
}

TEST(CommandTableTest, EveryExtraOptionIsAccepted) {
  for (const auto& row : kCommands) {
    const Sample* sample = FindSample(row);
    ASSERT_NE(sample, nullptr) << "no sample line for " << RowName(row);
    std::string_view rest = row.extra_options;
    while (!rest.empty()) {
      const size_t space = rest.find(' ');
      const std::string_view name = rest.substr(0, space);
      rest = space == std::string_view::npos ? std::string_view() : rest.substr(space + 1);
      SCOPED_TRACE(RowName(row) + " " + std::string(name));
      const std::string_view value = ValueFor(name);
      ASSERT_FALSE(value.empty()) << "no sample value for option " << name;
      const std::string token = OptionToken(name, value);
      auto parsed = ParseCommand(Render(*sample, token));
      EXPECT_TRUE(parsed.has_value()) << Render(*sample, token) << ": " << parsed.error().message();
    }
  }
}

TEST(CommandTableTest, EveryValueHintAlternativeIsAccepted) {
  for (const auto& option : kSearchOptions) {
    ASSERT_FALSE(option.value_hint.empty()) << option.name;
    if (option.value_hint.front() == '<') {
      continue;
    }
    const CommandSpec* host = nullptr;
    for (const auto& row : kCommands) {
      if ((row.search_options & option.bit) != 0) {
        host = &row;
        break;
      }
    }
    ASSERT_NE(host, nullptr) << "no command accepts " << option.name;
    const Sample* sample = FindSample(*host);
    ASSERT_NE(sample, nullptr) << "no sample line for " << RowName(*host);
    std::string_view rest = option.value_hint;
    while (!rest.empty()) {
      const size_t bar = rest.find('|');
      const std::string token = OptionToken(option.name, rest.substr(0, bar));
      rest = bar == std::string_view::npos ? std::string_view() : rest.substr(bar + 1);
      auto parsed = ParseCommand(Render(*sample, token));
      EXPECT_TRUE(parsed.has_value()) << Render(*sample, token) << ": " << parsed.error().message();
    }
  }
}

TEST(CommandTableTest, OptionBitsAreDistinctAndCoverEveryAllowSet) {
  unsigned declared = 0;
  for (const auto& option : kSearchOptions) {
    EXPECT_EQ(declared & option.bit, 0U) << "bit reused by " << option.name;
    declared |= option.bit;
  }
  for (const auto& row : kCommands) {
    EXPECT_EQ(row.search_options & ~declared, 0U) << RowName(row) << " allows an undeclared option bit";
  }
}

TEST(CommandTableTest, EveryClassifiedVerbHasARowAndClassifiesToItsGroup) {
  for (const auto& entry : kVerbs) {
    SCOPED_TRACE(std::string(entry.verb));
    bool has_row = false;
    for (const auto& row : kCommands) {
      has_row = has_row || row.verb == entry.verb;
    }
    EXPECT_TRUE(has_row);
    EXPECT_EQ(ClassifyRequest(std::string(entry.verb)), entry.type);
  }
  for (const auto& row : kCommands) {
    SCOPED_TRACE(RowName(row));
    const Sample* sample = FindSample(row);
    ASSERT_NE(sample, nullptr) << "no sample line for " << RowName(row);
    EXPECT_EQ(CommandGroupOf(ClassifyRequest(Render(*sample))), CommandGroupOf(row.type));
  }
}

TEST(CommandTableTest, AVerbOutsideTheTableIsUnknownToBoth) {
  EXPECT_EQ(ClassifyRequest("NOPE 1"), CommandType::kUnknown);
  auto parsed = ParseCommand("NOPE 1");
  ASSERT_FALSE(parsed.has_value());
  EXPECT_EQ(parsed.error().code(), nvecd::utils::ErrorCode::kCommandUnknown);
}
