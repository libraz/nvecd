/**
 * @file metadata_filter.cpp
 * @brief Metadata filter implementation
 */

#include "vectors/metadata_filter.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

namespace nvecd::vectors {

namespace {

/// Comparison result for two values with no ordering between them.
constexpr int kNotComparable = -2;

/// Three-way double comparison; NaN (which an older snapshot may still hold)
/// is unordered against everything, so it never compares equal.
int CompareDoubles(double lhs, double rhs) {
  if (std::isnan(lhs) || std::isnan(rhs))
    return kNotComparable;
  if (lhs < rhs)
    return -1;
  if (lhs > rhs)
    return 1;
  return 0;
}

/// Compare an int64 value to a double without first rounding the integer to
/// double or converting an out-of-range double to int64.
int CompareInt64ToDouble(int64_t lhs, double rhs) {
  if (std::isnan(rhs)) {
    return kNotComparable;
  }

  constexpr double kInt64Min = -0x1p63;
  constexpr double kInt64UpperBound = 0x1p63;
  if (rhs < kInt64Min) {
    return 1;
  }
  if (rhs >= kInt64UpperBound) {
    return -1;
  }

  // The guards above make this exact: -2^63 is included, +2^63 (INT64_MAX + 1) is not.
  const int64_t rhs_integer = static_cast<int64_t>(rhs);
  if (lhs < rhs_integer) {
    return -1;
  }
  if (lhs > rhs_integer) {
    return 1;
  }

  const double fraction = rhs - std::trunc(rhs);
  if (fraction > 0.0) {
    return -1;
  }
  if (fraction < 0.0) {
    return 1;
  }
  return 0;
}

int CompareDoubleToInt64(double lhs, int64_t rhs) {
  const int comparison = CompareInt64ToDouble(rhs, lhs);
  return comparison == kNotComparable ? kNotComparable : -comparison;
}

/// Compare two MetadataValue instances using < ordering.
/// Returns -1, 0, or 1 (like strcmp).
/// Only meaningful when both are the same type and numeric/string.
int CompareValues(const MetadataValue& lhs, const MetadataValue& rhs) {
  // Type mismatch: try numeric promotion (int64 vs double)
  if (lhs.index() != rhs.index()) {
    // int64 vs double
    if (std::holds_alternative<int64_t>(lhs) && std::holds_alternative<double>(rhs)) {
      return CompareInt64ToDouble(std::get<int64_t>(lhs), std::get<double>(rhs));
    }
    if (std::holds_alternative<double>(lhs) && std::holds_alternative<int64_t>(rhs)) {
      return CompareDoubleToInt64(std::get<double>(lhs), std::get<int64_t>(rhs));
    }
    // Other type mismatches: not comparable
    return kNotComparable;
  }

  return std::visit(
      [](const auto& l, const auto& r) -> int {
        using L = std::decay_t<decltype(l)>;
        using R = std::decay_t<decltype(r)>;
        if constexpr (std::is_same_v<L, double> && std::is_same_v<R, double>) {
          return CompareDoubles(l, r);
        } else if constexpr (std::is_same_v<L, R>) {
          if (l < r)
            return -1;
          if (r < l)
            return 1;
          return 0;
        }
        return kNotComparable;  // Different types (shouldn't reach here due to index check)
      },
      lhs, rhs);
}

/// The kNe rule: the two values are comparable and not equal.
bool IsComparableAndDifferent(const MetadataValue& lhs, const MetadataValue& rhs) {
  const int cmp = CompareValues(lhs, rhs);
  return cmp != 0 && cmp != kNotComparable;
}

}  // namespace

bool FilterCondition::Match(const MetadataValue& meta_value) const {
  switch (op) {
    case FilterOp::kEq: {
      int cmp = CompareValues(meta_value, value);
      return cmp == 0;
    }
    case FilterOp::kNe: {
      return IsComparableAndDifferent(meta_value, value);
    }
    case FilterOp::kGt: {
      int cmp = CompareValues(meta_value, value);
      return cmp == 1;
    }
    case FilterOp::kGe: {
      int cmp = CompareValues(meta_value, value);
      return cmp >= 0;
    }
    case FilterOp::kLt: {
      int cmp = CompareValues(meta_value, value);
      return cmp == -1;
    }
    case FilterOp::kLe: {
      int cmp = CompareValues(meta_value, value);
      return cmp == 0 || cmp == -1;
    }
    case FilterOp::kIn: {
      return std::any_of(values.begin(), values.end(),
                         [&meta_value](const MetadataValue& v) { return CompareValues(meta_value, v) == 0; });
    }
    case FilterOp::kNotIn: {
      // Logical AND of per-member kNe
      return std::all_of(values.begin(), values.end(),
                         [&meta_value](const MetadataValue& v) { return IsComparableAndDifferent(meta_value, v); });
    }
  }
  return false;
}

bool MetadataFilter::Match(const Metadata& meta) const {
  for (const auto& condition : conditions) {
    auto it = meta.find(condition.field);
    if (it == meta.end()) {
      // Field not present: condition fails (unless kNe / kNotIn)
      if (condition.op == FilterOp::kNe || condition.op == FilterOp::kNotIn) {
        continue;  // Missing field != value is true
      }
      return false;
    }
    if (!condition.Match(it->second)) {
      return false;
    }
  }
  return true;
}

}  // namespace nvecd::vectors
