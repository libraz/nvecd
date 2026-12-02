/**
 * @file quoted_value.h
 * @brief Quoted values in the TCP list fields: METASET pairs, filter= and exclude=
 *
 * A '"' opens a quoted value when it is the first byte of a field or follows
 * one of `: = | , (`; any other '"' is an ordinary byte. Inside a quote only
 * `\"` and `\\` are escapes and the next unescaped '"' closes it. A quoted
 * value is always a string, and it must end its list element. The server's
 * field parsers, its EXPLAIN encoder and the client decoder share these
 * routines so the three cannot drift apart.
 */

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "utils/error.h"
#include "utils/expected.h"

namespace nvecd::utils {

/// How a field parser reads '"': kQuoted applies the quoting rules, kLiteral reads every byte as itself.
enum class QuoteRule { kQuoted, kLiteral };

inline constexpr char kQuoteByte = '"';
inline constexpr char kEscapeByte = '\\';

/// Whether a '"' right after @p previous opens a quoted value.
constexpr bool OpensQuoteAfter(char previous) {
  return previous == ':' || previous == '=' || previous == '|' || previous == ',' || previous == '(';
}

/**
 * @brief Whether text[pos] is a '"' that opens a quoted value
 *
 * @param opens_at_start Whether a '"' at text[0] opens one (true when text starts a field or list element)
 */
constexpr bool OpensQuoteAt(std::string_view text, size_t pos, bool opens_at_start = true) {
  return text[pos] == kQuoteByte && (pos == 0 ? opens_at_start : OpensQuoteAfter(text[pos - 1]));
}

/**
 * @brief Position of the first byte of @p delimiters outside a quoted value
 *
 * text[0] starts a field. A quote left open runs to the end of @p text.
 *
 * @return The position, or text.size() when there is none
 */
constexpr size_t FindUnquoted(std::string_view text, std::string_view delimiters) {
  bool in_quote = false;
  size_t pos = 0;
  while (pos < text.size()) {
    const char byte = text[pos];
    if (in_quote) {
      if (byte == kEscapeByte) {
        pos += 2;
        continue;
      }
      in_quote = byte != kQuoteByte;
    } else if (delimiters.find(byte) != std::string_view::npos) {
      return pos;
    } else {
      in_quote = OpensQuoteAt(text, pos);
    }
    ++pos;
  }
  return text.size();
}

/**
 * @brief Split a list field at every delimiter byte outside a quoted value
 *
 * Elements keep their quotes and escapes; N delimiters give N + 1 elements,
 * empty ones included, so "" is one empty element.
 *
 * @param delimiters ',' for conditions and pairs, '|' for exclude, seeds and in()/nin() members
 */
inline std::vector<std::string_view> SplitQuotedList(std::string_view text, std::string_view delimiters) {
  std::vector<std::string_view> elements;
  size_t start = 0;
  while (true) {
    const size_t end = start + FindUnquoted(text.substr(start), delimiters);
    elements.push_back(text.substr(start, end - start));
    if (end >= text.size()) {
      return elements;
    }
    start = end + 1;
  }
}

/// A quoting error; every one is a syntax error.
inline Error QuotedValueError(const char* text) {
  return MakeError(ErrorCode::kCommandSyntaxError, text);
}

/// A quote opened somewhere other than the start of a value.
inline Error QuotedValueNotAllowed() {
  return QuotedValueError("Quoted value is not allowed here");
}

/**
 * @brief The string a quoted value spells
 *
 * @param text One whole quoted value: text[0] is the opening '"' and the closing '"' is the last byte
 * @return The unescaped string, or kCommandSyntaxError for an unterminated value, an
 *         escape other than `\"` / `\\`, or bytes after the closing quote
 */
inline Expected<std::string, Error> Unquote(std::string_view text) {
  std::string value;
  value.reserve(text.size());
  size_t pos = 1;
  while (pos < text.size()) {
    const char byte = text[pos];
    if (byte == kEscapeByte) {
      if (pos + 1 >= text.size()) {
        break;
      }
      const char escaped = text[pos + 1];
      if (escaped != kQuoteByte && escaped != kEscapeByte) {
        return MakeUnexpected(QuotedValueError("Invalid escape in quoted value"));
      }
      value.push_back(escaped);
      pos += 2;
      continue;
    }
    if (byte == kQuoteByte) {
      if (pos + 1 != text.size()) {
        return MakeUnexpected(QuotedValueError("Unexpected text after quoted value"));
      }
      return value;
    }
    value.push_back(byte);
    ++pos;
  }
  return MakeUnexpected(QuotedValueError("Unterminated quoted value"));
}

/// A list element or value as read: its text, and whether it was quoted (a quoted value is always a string).
struct FieldText {
  std::string text;
  bool quoted = false;
};

/**
 * @brief Read one list element or value
 *
 * A quote opening at its first byte makes the whole element one quoted value;
 * otherwise the bytes are taken as written and no quote may open inside them.
 *
 * @param opens_at_start Whether a '"' at element[0] opens a quote (false after `<`, `>`)
 */
inline Expected<FieldText, Error> ReadElement(std::string_view element, bool opens_at_start = true) {
  if (!element.empty() && OpensQuoteAt(element, 0, opens_at_start)) {
    auto text = Unquote(element);
    if (!text) {
      return MakeUnexpected(text.error());
    }
    return FieldText{std::move(*text), true};
  }
  for (size_t pos = 1; pos < element.size(); ++pos) {
    if (OpensQuoteAt(element, pos)) {
      return MakeUnexpected(QuotedValueNotAllowed());
    }
  }
  return FieldText{std::string(element), false};
}

/// Whether an ID must be written quoted in a '|'-separated list: empty, or holding `|`, `"`, `\` or `,`.
constexpr bool NeedsQuoting(std::string_view id) {
  return id.empty() || id.find_first_of("|\"\\,") != std::string_view::npos;
}

/// @p value as a quoted value: wrapped in '"', with '"' and '\' escaped.
inline std::string QuoteValue(std::string_view value) {
  std::string quoted;
  quoted.reserve(value.size() + 2);
  quoted.push_back(kQuoteByte);
  for (const char byte : value) {
    if (byte == kQuoteByte || byte == kEscapeByte) {
      quoted.push_back(kEscapeByte);
    }
    quoted.push_back(byte);
  }
  quoted.push_back(kQuoteByte);
  return quoted;
}

/**
 * @brief The IDs of an EXPLAIN `seeds=` value: '|'-separated, each plain or quoted
 *
 * @return The IDs in order, or kCommandSyntaxError for a malformed quoted ID
 */
inline Expected<std::vector<std::string>, Error> DecodeSeedList(std::string_view text) {
  std::vector<std::string> ids;
  for (const std::string_view element : SplitQuotedList(text, "|")) {
    auto id = ReadElement(element);
    if (!id) {
      return MakeUnexpected(id.error());
    }
    ids.push_back(std::move(id->text));
  }
  return ids;
}

}  // namespace nvecd::utils
