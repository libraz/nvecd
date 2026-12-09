/**
 * @file structured_log.h
 * @brief Structured logging utilities for JSON-formatted logs
 *
 *
 * Provides helper functions for logging events in structured JSON format,
 * making it easier to parse logs programmatically for monitoring and analysis.
 */

#pragma once

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "utils/log_words.h"
#include "utils/network_utils.h"
#include "utils/number_format.h"

namespace nvecd::utils {

/**
 * @brief Log output format
 */
enum class LogFormat : std::uint8_t {
  JSON,  // {"event":"name","field":"value"}
  TEXT   // event=name field=value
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
 * Format can be changed globally via SetFormat():
 * @code
 * StructuredLog::SetFormat(LogFormat::TEXT);  // Switch to text format
 * @endcode
 */
class StructuredLog {
 public:
  StructuredLog() = default;

  /**
   * @brief Set global log format (JSON or TEXT)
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
  StructuredLog& Type(LogType type) { return Field("type", type.text); }

  /// Add the client_ip field, the one name for a peer address; an empty address is written as kUnknownPeer.
  StructuredLog& ClientIp(std::string_view address) {
    return Field("client_ip", address.empty() ? kUnknownPeer : address);
  }

  /// Add the operation field, the step that failed; words are the Operation block of utils/log_words.h.
  StructuredLog& Operation(LogOperation operation) { return Field("operation", operation.text); }

  /// Add the component field; values are the Component block of utils/log_words.h.
  StructuredLog& Component(LogComponent component) { return Field("component", component.text); }

  /// Add the listener field; values are the Listener block of utils/log_words.h.
  StructuredLog& Listener(LogListener listener) { return Field("listener", listener.text); }

  /**
   * @brief Add string field (const char*)
   */
  StructuredLog& Field(const std::string& key, const char* value) {
    fields_.push_back(MakeJSONField(key, Escape(std::string(value))));
    fields_text_.push_back(MakeTextField(key, std::string(value)));
    return *this;
  }

  /**
   * @brief Add string field (std::string)
   */
  StructuredLog& Field(const std::string& key, const std::string& value) {
    fields_.push_back(MakeJSONField(key, Escape(value)));
    fields_text_.push_back(MakeTextField(key, value));
    return *this;
  }

  /**
   * @brief Add string field (std::string_view)
   */
  StructuredLog& Field(const std::string& key, std::string_view value) {
    fields_.push_back(MakeJSONField(key, Escape(std::string(value))));
    fields_text_.push_back(MakeTextField(key, std::string(value)));
    return *this;
  }

  /**
   * @brief Add integer field
   */
  StructuredLog& Field(const std::string& key, int64_t value) {
    std::string val_str = std::to_string(value);
    fields_.push_back(MakeJSONField(key, val_str, false));  // No quotes for numbers in JSON
    fields_text_.push_back(key + "=" + val_str);
    return *this;
  }

  /**
   * @brief Add unsigned integer field
   */
  StructuredLog& Field(const std::string& key, uint64_t value) {
    std::string val_str = std::to_string(value);
    fields_.push_back(MakeJSONField(key, val_str, false));  // No quotes for numbers in JSON
    fields_text_.push_back(key + "=" + val_str);
    return *this;
  }

  /**
   * @brief Add double field
   */
  StructuredLog& Field(const std::string& key, double value) {
    const std::string val_str = FormatShortestDouble(value);
    // JSON has no spelling for NaN or infinity.
    fields_.push_back(MakeJSONField(key, std::isfinite(value) ? val_str : "null", false));
    fields_text_.push_back(key + "=" + val_str);
    return *this;
  }

  /**
   * @brief Add boolean field
   */
  StructuredLog& Field(const std::string& key, bool value) {
    std::string val_str = value ? "true" : "false";
    fields_.push_back(MakeJSONField(key, val_str, false));  // No quotes for booleans in JSON
    fields_text_.push_back(key + "=" + val_str);
    return *this;
  }

  /**
   * @brief Add message field (optional, for human-readable context)
   */
  StructuredLog& Message(const std::string& message) {
    message_ = message;
    return *this;
  }

  /**
   * @brief Log as error level
   */
  void Error() {
    if (spdlog::should_log(spdlog::level::err)) {
      spdlog::error("{}", Build());
    }
  }

  /**
   * @brief Log as warning level
   */
  void Warn() {
    if (spdlog::should_log(spdlog::level::warn)) {
      spdlog::warn("{}", Build());
    }
  }

  /**
   * @brief Log as info level
   */
  void Info() {
    if (spdlog::should_log(spdlog::level::info)) {
      spdlog::info("{}", Build());
    }
  }

  /**
   * @brief Log as debug level
   */
  void Debug() {
    if (spdlog::should_log(spdlog::level::debug)) {
      spdlog::debug("{}", Build());
    }
  }

  /**
   * @brief Log as critical level
   */
  void Critical() {
    if (spdlog::should_log(spdlog::level::critical)) {
      spdlog::critical("{}", Build());
    }
  }

 private:
  std::string event_;
  std::string message_;
  std::vector<std::string> fields_;                               // JSON format fields
  std::vector<std::string> fields_text_;                          // Text format fields
  static inline std::atomic<LogFormat> format_{LogFormat::JSON};  // Default to JSON (thread-safe)

  /**
   * @brief Build log string in selected format
   * Thread-safe: Reads format atomically
   */
  std::string Build() const {
    if (format_.load(std::memory_order_relaxed) == LogFormat::TEXT) {
      return BuildText();
    }
    return BuildJSON();
  }

  /**
   * @brief Build JSON string
   */
  std::string BuildJSON() const {
    std::string json;
    json += '{';

    bool first = true;

    // Add event type
    if (!event_.empty()) {
      json += R"("event":")";
      json += Escape(event_);
      json += '"';
      first = false;
    }

    // Add message if present
    if (!message_.empty()) {
      if (!first) {
        json += ',';
      }
      json += R"("message":")";
      json += Escape(message_);
      json += '"';
      first = false;
    }

    // Add custom fields
    for (const auto& field : fields_) {
      if (!first) {
        json += ',';
      }
      json += field;
      first = false;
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
      text += "event=";
      text += EscapeText(event_);
      first = false;
    }

    // Add message if present
    if (!message_.empty()) {
      if (!first) {
        text += ' ';
      }
      text += "message=\"";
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
  static std::string MakeJSONField(const std::string& key, const std::string& value, bool quoted = true) {
    std::string result;
    if (quoted) {
      result.reserve(key.size() + value.size() + 5);  // "key":"value"
      result += '"';
      result += key;
      result += "\":\"";
      result += value;
      result += '"';
    } else {
      result.reserve(key.size() + value.size() + 3);  // "key":value
      result += '"';
      result += key;
      result += "\":";
      result += value;
    }
    return result;
  }

  /**
   * @brief Create a text field (key=value or key="value")
   */
  static std::string MakeTextField(const std::string& key, const std::string& value) {
    const bool needs_quoting = std::any_of(value.begin(), value.end(), [](unsigned char character) {
      return character <= 0x20 || character == 0x7f || character == '"' || character == '\\';
    });
    if (needs_quoting) {
      return key + "=\"" + EscapeText(value) + "\"";
    }
    return key + "=" + value;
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

/**
 * @brief Log event store error in structured format
 */
inline void LogEventStoreError(LogOperation operation, const std::string& ctx, const std::string& error_msg) {
  StructuredLog().Event(kLogEventStoreError).Operation(operation).Field("ctx", ctx).Field("error", error_msg).Error();
}

/**
 * @brief Log vector store error in structured format
 */
inline void LogVectorStoreError(LogOperation operation, const std::string& vector_id, int dimension,
                                const std::string& error_msg) {
  StructuredLog()
      .Event(kLogVectorStoreError)
      .Operation(operation)
      .Field("vector_id", vector_id)
      .Field("dimension", static_cast<int64_t>(dimension))
      .Field("error", error_msg)
      .Error();
}

/**
 * @brief Log storage error in structured format
 */
inline void LogStorageError(LogOperation operation, const std::string& filepath, const std::string& error_msg) {
  StructuredLog()
      .Event(kLogStorageError)
      .Operation(operation)
      .Field("filepath", filepath)
      .Field("error", error_msg)
      .Error();
}

/**
 * @brief Log storage info in structured format
 */
inline void LogStorageInfo(LogOperation operation, const std::string& message) {
  StructuredLog().Event(kLogStorageInfo).Operation(operation).Field("message", message).Info();
}

/**
 * @brief Log storage warning in structured format
 */
inline void LogStorageWarning(LogOperation operation, const std::string& message) {
  StructuredLog().Event(kLogStorageWarning).Operation(operation).Field("message", message).Warn();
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
      .Field("command", verb)
      .Field("error", error_msg)
      .Field("position", static_cast<int64_t>(error_position))
      .Error();
}

}  // namespace nvecd::utils
