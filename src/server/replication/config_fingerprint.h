/**
 * @file config_fingerprint.h
 * @brief Fingerprint of the event settings that change what applying a WAL record does
 *
 * Nodes exchange it in the handshake and warn when theirs differ. The nine
 * settings, then the rules the build applies to events (the eviction order, in
 * which a score-0 event never makes room, and the SET/DEL overwrite order, in
 * which one older than the state changes nothing), are joined in this order
 * as `events.<key>=<value>\n` and hashed with 64-bit FNV-1a. Booleans render
 * as `true`/`false`, integers in decimal and doubles with `%.17g`. The order
 * and rendering are part of the stream format.
 */

#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

#include "config/config.h"

namespace nvecd::server::replication {

/// The text the fingerprint hashes.
inline std::string EventsFingerprintText(const config::EventsConfig& events) {
  auto line = [](std::string& out, const char* key, const std::string& value) {
    out += "events.";
    out += key;
    out += '=';
    out += value;
    out += '\n';
  };
  auto boolean = [](bool value) { return std::string(value ? "true" : "false"); };
  auto real = [](double value) {
    std::array<char, 32> buf{};
    const int len = std::snprintf(buf.data(), buf.size(), "%.17g", value);  // NOLINT(cppcoreguidelines-pro-type-vararg)
    return std::string(buf.data(), static_cast<size_t>(len));
  };
  // The hashed key text is part of the stream format and does not follow the config key names.
  std::string text;
  line(text, "ctx_buffer_size", std::to_string(events.context_buffer_size));
  line(text, "max_contexts", std::to_string(events.max_contexts));
  line(text, "retract_on_evict", boolean(events.retract_on_evict));
  line(text, "max_neighbors_per_item", std::to_string(events.max_neighbors_per_item));
  line(text, "min_support", real(events.min_support));
  line(text, "temporal_cooccurrence", boolean(events.temporal_cooccurrence));
  line(text, "temporal_half_life_sec", real(events.temporal_half_life_sec));
  line(text, "negative_signals", boolean(events.negative_signals));
  line(text, "negative_weight", real(events.negative_weight));
  line(text, "evict_order", "zero_first");
  line(text, "overwrite_order", "timestamp");
  return text;
}

/// FNV-1a 64 of EventsFingerprintText().
inline uint64_t EventsFingerprint(const config::EventsConfig& events) {
  constexpr uint64_t kOffsetBasis = 14695981039346656037ULL;
  constexpr uint64_t kPrime = 1099511628211ULL;
  uint64_t hash = kOffsetBasis;
  for (const unsigned char byte : EventsFingerprintText(events)) {
    hash ^= byte;
    hash *= kPrime;
  }
  return hash;
}

}  // namespace nvecd::server::replication
