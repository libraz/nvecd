/**
 * @file structured_log.h
 * @brief Structured logging utilities for JSON-formatted logs
 *
 * A JSON line is one JSON object: time (RFC 3339 local time with milliseconds),
 * level (the logging.level word), event, message, then the fields in call
 * order. A text line is spdlog's "[time] [level] " prefix followed by
 * key=value pairs. ApplyLogFormat switches both halves together.
 */

#pragma once

#include <spdlog/pattern_formatter.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "utils/log_level.h"
#include "utils/log_words.h"
#include "utils/network_utils.h"
#include "utils/number_format.h"

namespace nvecd::utils {

/**
 * @brief Log output format
 */
enum class LogFormat : std::uint8_t {
  JSON,  // {"time":"...","level":"info","event":"name","field":"value"}
  TEXT   // [time] [info] event=name field=value
};

/**
 * @brief Structured log builder for JSON or text-formatted logs
 *
 * Example usage:
 * @code
 * StructuredLog()
 *   .Event(kLogServerWarning)
 *   .Type(kLogTimeoutReached)
 *   .Operation(kLogOpThreadPoolShutdown)
 *   .Warn();
 * @endcode
 *
 * The format is switched for the whole process by ApplyLogFormat().
 */
class StructuredLog {
 public:
  StructuredLog() = default;

  /**
   * @brief Set the payload format only; ApplyLogFormat() also switches the spdlog prefix to match
   * Thread-safe: Uses atomic store with relaxed memory order
   */
  static void SetFormat(LogFormat format) { format_.store(format, std::memory_order_relaxed); }

  /**
   * @brief Get current log format
   * Thread-safe: Uses atomic load with relaxed memory order
   */
  static LogFormat GetFormat() { return format_.load(std::memory_order_relaxed); }

  /**
   * @brief Parse format string to LogFormat enum
   * @param format_str Format string ("json" or "text")
   * @return LogFormat enum value (defaults to JSON for unknown values)
   */
  static LogFormat ParseFormat(const std::string& format_str) {
    if (format_str == "text") {
      return LogFormat::TEXT;
    }
    return LogFormat::JSON;  // Default to JSON
  }

  /// Set the event word; words are defined in utils/log_words.h.
  StructuredLog& Event(LogEvent event) {
    event_ = std::string(event.text);
    return *this;
  }

  /// Add the type field, the detail under server_error and server_warning, where it is written.
  StructuredLog& Type(LogType type) { return Field(kLogFieldType, type.text); }

  /// Add the client_ip field, the one name for a peer address; an empty address is written as kUnknownPeer.
  StructuredLog& ClientIp(std::string_view address) {
    return Field(kLogFieldClientIp, address.empty() ? kUnknownPeer : address);
  }

  /// Add the operation field, the step that failed; words are the Operation block of utils/log_words.h.
  StructuredLog& Operation(LogOperation operation) { return Field(kLogFieldOperation, operation.text); }

  /// Add the component field; values are the Component block of utils/log_words.h.
  StructuredLog& Component(LogComponent component) { return Field(kLogFieldComponent, component.text); }

  /// Add the listener field; values are the Listener block of utils/log_words.h.
  StructuredLog& Listener(LogListener listener) { return Field(kLogFieldListener, listener.text); }

  /// Add the reason field; values are the Reason block of utils/log_words.h.
  StructuredLog& Reason(LogReason reason) { return Field(kLogFieldReason, reason.text); }

  /// Add the status field; values are the Status block of utils/log_words.h.
  StructuredLog& Status(LogStatus status) { return Field(kLogFieldStatus, status.text); }

  /// Add a string field; keys are the Field block of utils/log_words.h.
  StructuredLog& Field(LogField key, const char* value) { return AddString(key.text, value); }
  StructuredLog& Field(LogField key, const std::string& value) { return AddString(key.text, value); }
  StructuredLog& Field(LogField key, std::string_view value) { return AddString(key.text, value); }

  /// Add a number or boolean field, written unquoted in JSON.
  StructuredLog& Field(LogField key, int64_t value) { return AddInteger(key.text, value); }
  StructuredLog& Field(LogField key, uint64_t value) { return AddInteger(key.text, value); }
  StructuredLog& Field(LogField key, double value) { return AddDouble(key.text, value); }
  StructuredLog& Field(LogField key, bool value) { return AddBool(key.text, value); }

  /**
   * @brief Add message field (optional, for human-readable context)
   */
  StructuredLog& Message(const std::string& message) {
    message_ = message;
    return *this;
  }

  /// Log at error level.
  void Error() { Emit(spdlog::level::err); }

  /// Log at warning level.
  void Warn() { Emit(spdlog::level::warn); }

  /// Log at info level.
  void Info() { Emit(spdlog::level::info); }

  /// Log at debug level.
  void Debug() { Emit(spdlog::level::debug); }

 private:
  std::string event_;
  std::string message_;
  std::vector<std::string> fields_;                               // JSON format fields
  std::vector<std::string> fields_text_;                          // Text format fields
  static inline std::atomic<LogFormat> format_{LogFormat::JSON};  // Default to JSON (thread-safe)

  /// The one exit: a line below the logger's level builds no string.
  void Emit(spdlog::level::level_enum level) {
    if (!spdlog::should_log(level)) {
      return;
    }
    if (format_.load(std::memory_order_relaxed) == LogFormat::TEXT) {
      spdlog::log(level, "{}", BuildText());
    } else {
      spdlog::log(level, "{}", BuildJSON(level));
    }
  }

  StructuredLog& AddString(std::string_view key, std::string_view value) {
    const std::string text(value);
    fields_.push_back(MakeJSONField(key, Escape(text)));
    fields_text_.push_back(MakeTextField(key, text));
    return *this;
  }

  template <typename Integer>
  StructuredLog& AddInteger(std::string_view key, Integer value) {
    return AddUnquoted(key, std::to_string(value), std::to_string(value));
  }

  StructuredLog& AddDouble(std::string_view key, double value) {
    const std::string val_str = FormatShortestDouble(value);
    // JSON has no spelling for NaN or infinity.
    return AddUnquoted(key, std::isfinite(value) ? val_str : "null", val_str);
  }

  StructuredLog& AddBool(std::string_view key, bool value) {
    const std::string val_str = value ? "true" : "false";
    return AddUnquoted(key, val_str, val_str);
  }

  StructuredLog& AddUnquoted(std::string_view key, const std::string& json_value, const std::string& text_value) {
    fields_.push_back(MakeJSONField(key, json_value, false));
    fields_text_.push_back(std::string(key) + "=" + text_value);
    return *this;
  }

  /// Local wall-clock time as RFC 3339 with milliseconds and a colon in the offset.
  static std::string FormatLocalTime(std::chrono::system_clock::time_point now) {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm local{};
    localtime_r(&seconds, &local);
    const long offset_minutes = local.tm_gmtoff / 60;
    const long offset_abs = std::labs(offset_minutes);
    // Real offsets stay under 100 hours; the bound lets the compiler size the offset fields.
    const int offset_hours = static_cast<int>(offset_abs / 60 % 100);
    const int offset_rest = static_cast<int>(offset_abs % 60);
    // Room for every int field at its widest, so no tm value can truncate the line.
    char buffer[96];  // NOLINT(modernize-avoid-c-arrays)
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03d%c%02d:%02d", local.tm_year + 1900,
                  local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec, static_cast<int>(millis),
                  offset_minutes < 0 ? '-' : '+', offset_hours, offset_rest);
    return buffer;
  }

  /// Append `"key":"value"` with @p value escaped.
  static void AppendJSONString(std::string& json, LogField key, std::string_view value) {
    json += '"';
    json += key.text;
    json += "\":\"";
    json += Escape(std::string(value));
    json += '"';
  }

  /**
   * @brief Build JSON string: time, level, event, message, then the fields
   */
  std::string BuildJSON(spdlog::level::level_enum level) const {
    std::string json;
    json += '{';
    AppendJSONString(json, kLogFieldTime, FormatLocalTime(std::chrono::system_clock::now()));
    json += ',';
    AppendJSONString(json, kLogFieldLevel, LogLevelName(level));
    if (!event_.empty()) {
      json += ',';
      AppendJSONString(json, kLogFieldEvent, event_);
    }
    if (!message_.empty()) {
      json += ',';
      AppendJSONString(json, kLogFieldMessage, message_);
    }
    for (const auto& field : fields_) {
      json += ',';
      json += field;
    }
    json += '}';
    return json;
  }

  /**
   * @brief Build text string (key=value format)
   */
  std::string BuildText() const {
    std::string text;

    bool first = true;

    // Add event type
    if (!event_.empty()) {
      text += kLogFieldEvent.text;
      text += '=';
      text += EscapeText(event_);
      first = false;
    }

    // Add message if present
    if (!message_.empty()) {
      if (!first) {
        text += ' ';
      }
      text += kLogFieldMessage.text;
      text += "=\"";
      text += EscapeText(message_);
      text += '"';
      first = false;
    }

    // Add custom fields
    for (const auto& field : fields_text_) {
      if (!first) {
        text += ' ';
      }
      text += field;
      first = false;
    }

    return text;
  }

  /**
   * @brief Create a JSON field
   */
  static std::string MakeJSONField(std::string_view key, const std::string& value, bool quoted = true) {
    std::string result;
    result.reserve(key.size() + value.size() + 5);  // "key":"value"
    result += '"';
    result += key;
    result += quoted ? "\":\"" : "\":";
    result += value;
    if (quoted) {
      result += '"';
    }
    return result;
  }

  /**
   * @brief Create a text field (key=value or key="value")
   */
  static std::string MakeTextField(std::string_view key, const std::string& value) {
    const bool needs_quoting = std::any_of(value.begin(), value.end(), [](unsigned char character) {
      return character <= 0x20 || character == 0x7f || character == '"' || character == '\\';
    });
    if (needs_quoting) {
      return std::string(key) + "=\"" + EscapeText(value) + "\"";
    }
    return std::string(key) + "=" + value;
  }

  /**
   * @brief Escape text for text format (escape quotes and backslashes)
   */
  static std::string EscapeText(const std::string& str) {
    std::string escaped;
    escaped.reserve(str.size());
    for (char chr : str) {
      if (chr == '"' || chr == '\\') {
        escaped += '\\';
        escaped += chr;
      } else if (chr == '\n') {
        escaped += "\\n";
      } else if (chr == '\r') {
        escaped += "\\r";
      } else if (chr == '\t') {
        escaped += "\\t";
      } else {
        escaped += chr;
      }
    }
    return escaped;
  }

  /**
   * @brief Escape JSON string
   */
  static std::string Escape(const std::string& str) {
    // Control character threshold for JSON escaping (0x20 = space)
    constexpr unsigned char kControlCharThreshold = 0x20;

    std::string escaped;
    escaped.reserve(str.size());
    for (char chr : str) {
      switch (chr) {
        case '"':
          escaped += R"(\")";
          break;
        case '\\':
          escaped += R"(\\)";
          break;
        case '\b':
          escaped += R"(\b)";
          break;
        case '\f':
          escaped += R"(\f)";
          break;
        case '\n':
          escaped += R"(\n)";
          break;
        case '\r':
          escaped += R"(\r)";
          break;
        case '\t':
          escaped += R"(\t)";
          break;
        default:
          if (static_cast<unsigned char>(chr) < kControlCharThreshold) {
            // Control characters: \u00XX format
            char buf[7];  // NOLINT(modernize-avoid-c-arrays)
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(chr));
            escaped += buf;
          } else {
            escaped += chr;
          }
      }
    }
    return escaped;
  }
};

/// The text-format prefix: the JSON time spelling, then %*, the logging.level word, so a warning reads [warn].
inline constexpr const char* kLogPattern = "[%Y-%m-%dT%H:%M:%S.%e%z] [%*] %v";

/// spdlog flag that writes the logging.level word of a line's level.
class LogLevelWordFlag : public spdlog::custom_flag_formatter {
 public:
  void format(const spdlog::details::log_msg& msg, const std::tm& /*time*/, spdlog::memory_buf_t& dest) override {
    const std::string_view word = LogLevelName(msg.level);
    dest.append(word.data(), word.data() + word.size());
  }
  std::unique_ptr<custom_flag_formatter> clone() const override { return std::make_unique<LogLevelWordFlag>(); }
};

/**
 * @brief Switch every logger to @p format: the payload StructuredLog builds and the prefix spdlog adds.
 *
 * A JSON line carries its own time and level, so spdlog writes the payload alone; a text line gets kLogPattern.
 * Call it after the default logger is replaced, since the formatter goes to the loggers registered at the time.
 */
inline void ApplyLogFormat(LogFormat format) {
  StructuredLog::SetFormat(format);
  auto formatter = std::make_unique<spdlog::pattern_formatter>();
  if (format == LogFormat::TEXT) {
    formatter->add_flag<LogLevelWordFlag>('*').set_pattern(kLogPattern);
  } else {
    formatter->set_pattern("%v");
  }
  spdlog::set_formatter(std::move(formatter));
}

/**
 * @brief Log event store error in structured format
 */
inline void LogEventStoreError(LogOperation operation, const std::string& context_id, const std::string& error_msg) {
  StructuredLog()
      .Event(kLogEventStoreError)
      .Operation(operation)
      .Field(kLogFieldContextId, context_id)
      .Field(kLogFieldError, error_msg)
      .Error();
}

/**
 * @brief Log vector store error in structured format; an error not about one item passes no @p item_id
 */
inline void LogVectorStoreError(LogOperation operation, std::optional<std::string_view> item_id, int dimension,
                                const std::string& error_msg) {
  StructuredLog line;
  line.Event(kLogVectorStoreError).Operation(operation);
  if (item_id) {
    line.Field(kLogFieldItemId, *item_id);
  }
  line.Field(kLogFieldDimension, static_cast<int64_t>(dimension)).Field(kLogFieldError, error_msg).Error();
}

/**
 * @brief Log storage error in structured format
 */
inline void LogStorageError(LogOperation operation, const std::string& filepath, const std::string& error_msg) {
  StructuredLog()
      .Event(kLogStorageError)
      .Operation(operation)
      .Field(kLogFieldFilepath, filepath)
      .Field(kLogFieldError, error_msg)
      .Error();
}

/**
 * @brief Log storage info in structured format
 */
inline void LogStorageInfo(LogOperation operation, const std::string& message) {
  StructuredLog().Event(kLogStorageInfo).Operation(operation).Message(message).Info();
}

/**
 * @brief Log storage warning in structured format
 */
inline void LogStorageWarning(LogOperation operation, const std::string& message) {
  StructuredLog().Event(kLogStorageWarning).Operation(operation).Message(message).Warn();
}

/**
 * @brief Log command parsing error in structured format
 */
inline void LogCommandParseError(const std::string& command, const std::string& error_msg, size_t error_position = 0) {
  constexpr size_t kMaxVerbLength = 32;
  std::string verb;
  size_t cursor = 0;
  while (cursor < command.size() && std::isspace(static_cast<unsigned char>(command[cursor])) != 0) {
    ++cursor;
  }
  while (cursor < command.size() && std::isspace(static_cast<unsigned char>(command[cursor])) == 0 &&
         verb.size() < kMaxVerbLength) {
    const unsigned char character = static_cast<unsigned char>(command[cursor++]);
    if (character < 0x21 || character > 0x7e) {
      verb = "<invalid>";
      break;
    }
    verb.push_back(static_cast<char>(std::toupper(character)));
  }
  if (verb.empty()) {
    verb = "<empty>";
  }

  StructuredLog()
      .Event(kLogCommandParseError)
      .Field(kLogFieldCommand, verb)
      .Field(kLogFieldError, error_msg)
      .Field(kLogFieldPosition, static_cast<int64_t>(error_position))
      .Error();
}

}  // namespace nvecd::utils
