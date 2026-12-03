/**
 * @file response_words.h
 * @brief The words of TCP success replies, which of them make a reply multi-line, and the line that ends one
 *
 * A reply is framed by its first line alone. "OK <WORD> ..." with WORD in
 * kMultiLineReplyWords, or the bare kMultiLineOkLine, runs up to the first line
 * that is exactly kEndLine. Every other reply, errors included, is one line.
 * The server, the clients and the docs contract test all read this table.
 */

#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

namespace nvecd::utils {

/// Line that ends every multi-line reply.
inline constexpr std::string_view kEndLine = "END";

/// kEndLine with its terminator, as the server writes it.
inline constexpr std::string_view kEndLineCrlf = "END\r\n";

/// Prefix of a success reply's first line, followed by its word.
inline constexpr std::string_view kOkPrefix = "OK ";

/// First line of a multi-line reply that carries no word (CONFIG HELP, SHOW and VERIFY).
inline constexpr std::string_view kMultiLineOkLine = "+OK";

inline constexpr std::string_view kReplyResults = "RESULTS";
inline constexpr std::string_view kReplyVariables = "VARIABLES";
inline constexpr std::string_view kReplyCtxget = "CTXGET";
inline constexpr std::string_view kReplyCacheStats = "CACHE_STATS";
inline constexpr std::string_view kReplyInfo = "INFO";
inline constexpr std::string_view kReplyDumpInfo = "DUMP_INFO";
inline constexpr std::string_view kReplyDumpStatus = "DUMP_STATUS";
inline constexpr std::string_view kReplyReplicationStatus = "REPLICATION_STATUS";

/// One-line DUMP SAVE replies: the file is complete, or a background writer was started.
inline constexpr std::string_view kReplyDumpSaved = "DUMP_SAVED";
inline constexpr std::string_view kReplyDumpSaveStarted = "DUMP_SAVE_STARTED";

/// One-line DUMP LOAD and DUMP VERIFY replies, each followed by the resolved path.
inline constexpr std::string_view kReplyDumpLoaded = "DUMP_LOADED";
inline constexpr std::string_view kReplyDumpVerified = "DUMP_VERIFIED";

/// One-line DEBUG ON / DEBUG OFF replies.
inline constexpr std::string_view kReplyDebugOn = "DEBUG_ON";
inline constexpr std::string_view kReplyDebugOff = "DEBUG_OFF";

/// One-line CACHE CLEAR, CACHE ENABLE and CACHE DISABLE replies.
inline constexpr std::string_view kReplyCacheCleared = "CACHE_CLEARED";
inline constexpr std::string_view kReplyCacheEnabled = "CACHE_ENABLED";
inline constexpr std::string_view kReplyCacheDisabled = "CACHE_DISABLED";

/// One-line REPLICATION FOLLOW, PROMOTE and HANDOVER replies, each followed by its fields.
inline constexpr std::string_view kReplyReplicationFollowing = "REPLICATION_FOLLOWING";
inline constexpr std::string_view kReplyReplicationPromoted = "REPLICATION_PROMOTED";
inline constexpr std::string_view kReplyReplicationHandedOver = "REPLICATION_HANDED_OVER";

/// One-line SET and AUTH replies.
inline constexpr std::string_view kReplySet = "SET";
inline constexpr std::string_view kReplyAuth = "AUTH";

/// One-line replies to the writes, named after their command.
inline constexpr std::string_view kReplyEvent = "EVENT";
inline constexpr std::string_view kReplyVecset = "VECSET";
inline constexpr std::string_view kReplyVecdel = "VECDEL";
inline constexpr std::string_view kReplyMetaset = "METASET";
inline constexpr std::string_view kReplyItemdel = "ITEMDEL";
inline constexpr std::string_view kReplyCtxdel = "CTXDEL";

/// What a human-facing client shows for an "OK <WORD>" reply.
struct ReplyWordText {
  std::string_view word;
  std::string_view text;
};

/// The client-side wording of reply words; a word without a row is shown as itself.
inline constexpr std::array<ReplyWordText, 2> kReplyWordTexts = {{
    {kReplyDebugOn, "Debug mode enabled"},
    {kReplyDebugOff, "Debug mode disabled"},
}};

/// Words whose "OK <WORD>" first line opens a reply that ends at kEndLine.
inline constexpr std::array<std::string_view, 8> kMultiLineReplyWords = {
    kReplyResults, kReplyVariables, kReplyCtxget,     kReplyCacheStats,
    kReplyInfo,    kReplyDumpInfo,  kReplyDumpStatus, kReplyReplicationStatus,
};

/// The word of a success reply's first line ("OK <WORD> ..."), or empty for any other line.
inline std::string_view ReplyWord(std::string_view first_line) {
  if (first_line.substr(0, kOkPrefix.size()) != kOkPrefix) {
    return {};
  }
  first_line.remove_prefix(kOkPrefix.size());
  return first_line.substr(0, first_line.find(' '));
}

/// Whether a reply whose first line (without its terminator) is @p first_line runs up to kEndLine.
inline bool IsMultiLineReplyHeader(std::string_view first_line) {
  if (first_line == kMultiLineOkLine) {
    return true;
  }
  const std::string_view word = ReplyWord(first_line);
  return !word.empty() &&
         std::find(kMultiLineReplyWords.begin(), kMultiLineReplyWords.end(), word) != kMultiLineReplyWords.end();
}

/// One-line success reply "OK <WORD>[ <REST>]" with its terminator.
inline std::string OkLine(std::string_view word, std::string_view rest = {}) {
  std::string line(kOkPrefix);
  line.append(word);
  if (!rest.empty()) {
    line.append(" ").append(rest);
  }
  line.append("\r\n");
  return line;
}

}  // namespace nvecd::utils
