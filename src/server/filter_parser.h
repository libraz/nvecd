/**
 * @file filter_parser.h
 * @brief Parse simple filter expressions into MetadataFilter
 *
 * Supports equality (`key:value` / `key=value`), comparison (`key>=value`),
 * and membership (`key=in(value1|value2)`) metadata filtering:
 *   "status:active"                   → Eq("status", "active")
 *   "status:active,category:news"     → Eq("status","active") AND Eq("category","news")
 *
 * Numeric values are auto-detected:
 *   "price:42"     → Eq("price", int64_t(42))
 *   "score:0.95"   → Eq("score", double(0.95))
 *   "active:true"  → Eq("active", bool(true))
 *   "x:nan"        → Eq("x", "nan") (only finite decimal literals become numbers)
 */

#pragma once

#include <string>
#include <string_view>

#include "utils/error.h"
#include "utils/expected.h"
#include "utils/quoted_value.h"
#include "vectors/metadata_filter.h"

namespace nvecd::server {

struct Command;

/**
 * @brief Parse a simple filter expression string into a MetadataFilter
 *
 * Format: "key1:value1,key2:value2,..."
 * - Keys and values are separated by ':'
 * - Multiple conditions are separated by ',' (AND logic)
 * - Values are auto-typed: bool > int64 > double > string; a quoted value is always a string
 *
 * Under utils::QuoteRule::kQuoted a value or in()/nin() member may be quoted
 * (utils/quoted_value.h) and an empty condition or member is a syntax error.
 * kLiteral reads '"' as an ordinary byte and skips empty conditions.
 *
 * @param expr Filter expression string; empty means no filter
 * @param rule How '"' is read
 * @return MetadataFilter or error if parsing fails
 */
utils::Expected<vectors::MetadataFilter, utils::Error> ParseSimpleFilter(
    const std::string& expr, utils::QuoteRule rule = utils::QuoteRule::kQuoted);

/**
 * @brief Store a filter expression and its parsed form on a command
 *
 * Sets Command::filter_expr to @p expr, then Command::filter to its
 * ParseSimpleFilter() result. On a parse error filter_expr is already set
 * and filter is untouched.
 *
 * @return Success or the parse error
 */
utils::Expected<void, utils::Error> ApplyFilterExpression(std::string_view expr, Command& cmd);

/**
 * @brief Parse a METASET pair list into metadata
 *
 * Uses the filter grammar with values typed the same way, but accepts only
 * equality pairs (`key:value` / `key=value`): a comparison or an in(...) / nin(...) list
 * is rejected so nothing but the written values is ever stored.
 *
 * kQuoted (TCP METASET): an empty text is the empty set, an empty pair and a
 * repeated key are syntax errors. kLiteral (a legacy WAL record): '"' is an
 * ordinary byte, empty pairs are skipped, a repeated key keeps its last value
 * and a list with no pair at all is rejected.
 *
 * @param expr Pair list, e.g. "category:books,price:12"
 * @param rule How '"' is read
 * @return Metadata or kCommandInvalidArgument / kCommandSyntaxError
 */
utils::Expected<vectors::Metadata, utils::Error> ParseMetadataPairs(const std::string& expr,
                                                                    utils::QuoteRule rule = utils::QuoteRule::kQuoted);

/**
 * @brief Check metadata about to be stored, whichever surface typed it
 *
 * Every key must be one the filter grammar can address: non-empty, with no
 * whitespace or control character, ',' or operator character. An empty set
 * is valid and clears the item's metadata.
 *
 * @param metadata Typed pairs
 * @return Success or kCommandInvalidArgument
 */
utils::Expected<void, utils::Error> ValidateMetadata(const vectors::Metadata& metadata);

}  // namespace nvecd::server
