/**
 * @file cache_key_generator.cpp
 * @brief Cache key generation implementation
 */

#include "cache/cache_key_generator.h"

#include <cstdint>
#include <cstring>
#include <iomanip>
#include <sstream>

#include "cache/md5.h"

namespace nvecd::cache {

namespace {

std::string AdaptiveCachePart(std::optional<bool> adaptive) {
  if (!adaptive.has_value()) {
    return "default";
  }
  return *adaptive ? "on" : "off";
}

/// Append a free-form field as "<length>:<bytes>" so no id or filter text can
/// run into the fields that follow it.
void AppendField(std::ostringstream& oss, const std::string& text) {
  oss << text.size() << ':' << text;
}

/// Append the diversify cap as ":x<len>:<field>:<limit>".
void AppendDiversify(std::ostringstream& oss, const std::optional<vectors::FieldCap>& diversify) {
  if (!diversify.has_value()) {
    return;
  }
  oss << ":x";
  AppendField(oss, diversify->field);
  oss << ':' << diversify->limit;
}

/// Append the ":m<metadata>:d<dataset>" generations shared by SIM and SIMV keys.
void AppendGenerations(std::ostringstream& oss, uint64_t metadata_generation, uint64_t dataset_generation) {
  oss << ":m" << metadata_generation << ":d" << dataset_generation;
}

/// Append the filter and diversify suffix shared by SIM and SIMV keys.
void AppendFilterAndDiversify(std::ostringstream& oss, const std::string& filter_expr,
                              const std::optional<vectors::FieldCap>& diversify) {
  if (!filter_expr.empty()) {
    oss << ":f";
    AppendField(oss, filter_expr);
  }
  AppendDiversify(oss, diversify);
}

}  // namespace

CacheKey GenerateSimCacheKey(const SimCacheKeyParams& params) {
  std::ostringstream oss;
  oss << "SIM:";
  AppendField(oss, params.id);
  oss << ":" << params.top_k << ":";
  AppendField(oss, params.mode);
  oss << ":a" << AdaptiveCachePart(params.adaptive) << ":g" << params.cooccurrence_generation << ":v"
      << params.vector_generation;
  AppendGenerations(oss, params.metadata_generation, params.dataset_generation);
  oss << ":n";
  AppendField(oss, params.events_norm);
  oss << ":u";
  AppendField(oss, params.fusion);
  oss << ":p" << params.popularity_generation;
  AppendFilterAndDiversify(oss, params.filter_expr, params.diversify);
  return CacheKeyGenerator::Generate(oss.str());
}

CacheKey GenerateSimvCacheKey(const SimvCacheKeyParams& params) {
  std::ostringstream oss;
  oss << "SIMV:" << HashVector(params.vector) << ":" << params.top_k << ":v" << params.vector_generation;
  AppendGenerations(oss, params.metadata_generation, params.dataset_generation);
  AppendFilterAndDiversify(oss, params.filter_expr, params.diversify);
  return CacheKeyGenerator::Generate(oss.str());
}

std::string HashVector(const std::vector<float>& vector) {
  if (vector.empty()) {
    return std::string(MD5::kHexDigestSize, '0');  // Return zero hash for empty vector
  }

  // Hash raw bytes of vector using MD5
  const uint8_t* data =
      reinterpret_cast<const uint8_t*>(vector.data());  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
  size_t size_bytes = vector.size() * sizeof(float);

  uint8_t digest[MD5::kDigestSize];
  MD5 md5;
  md5.Update(data, size_bytes);
  md5.Finalize(digest);

  // Convert digest to hex string
  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (size_t i = 0; i < MD5::kDigestSize; ++i) {
    oss << std::setw(2) << static_cast<unsigned int>(digest[i]);
  }
  return oss.str();
}

}  // namespace nvecd::cache
