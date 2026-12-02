/**
 * @file ivf_ann_adapter.h
 * @brief Adapter that wraps IvfIndex behind the AnnIndex interface
 *
 * IvfIndex has a different API shape (it takes the matrix and norms as
 * separate arguments), so this adapter unpacks the RowView each call is handed.
 *
 * This allows SimilarityEngine to use IvfIndex through the same
 * AnnIndex interface as HnswIndex.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "vectors/ann_index.h"
#include "vectors/distance_simd.h"
#include "vectors/ivf_index.h"

namespace nvecd::vectors {

/**
 * @brief AnnIndex adapter for IvfIndex
 *
 * Wraps IvfIndex to conform to the AnnIndex interface.
 */
class IvfAnnAdapter : public AnnIndex {
 public:
  /**
   * @brief Construct adapter
   * @param ivf The underlying IvfIndex (takes ownership)
   * @param dimension Vector dimension
   */
  IvfAnnAdapter(std::unique_ptr<IvfIndex> ivf, uint32_t dimension) : ivf_(std::move(ivf)) { ivf_->Reset(dimension); }

  void Add(uint32_t compact_index, const RowView& rows) override {
    // An overwrite keeps its compact index, so the previous embedding is
    // retired from every tier before the new one is buffered.
    ivf_->RemoveVector(static_cast<size_t>(compact_index));
    ivf_->AppendToBuffer(static_cast<size_t>(compact_index), rows.base + static_cast<size_t>(compact_index) * rows.dim);
  }

  void MarkDeleted(uint32_t compact_index) override { ivf_->RemoveVector(static_cast<size_t>(compact_index)); }

  std::vector<std::pair<uint32_t, float>> Search(const float* query, uint32_t top_k,
                                                 const RowView& rows) const override {
    if (top_k == 0 || query == nullptr) {
      return {};
    }
    if (rows.count == 0 || rows.base == nullptr) {
      return {};
    }

    // Read the query at the dimension the index is bound to, never at the
    // rows' width: the caller validated the query against the bound dimension.
    // When the two disagree the index is not bound to these rows, so there is no
    // correct result and neither buffer may be strided.
    const uint32_t dimension = ivf_->GetDimension();
    if (dimension == 0 || static_cast<size_t>(dimension) != rows.dim) {
      return {};
    }
    float query_norm = simd::GetOptimalImpl().l2_norm(query, dimension);

    auto ivf_results =
        ivf_->Search(query, query_norm, rows.base, rows.norms, rows.count, dimension, static_cast<size_t>(top_k));

    std::vector<std::pair<uint32_t, float>> results;
    results.reserve(ivf_results.size());
    for (const auto& [score, idx] : ivf_results) {
      results.push_back({static_cast<uint32_t>(idx), score});
    }
    return results;
  }

  void Rebuild(const RowView& rows, const std::vector<bool>* deleted) override {
    const auto dimension = static_cast<uint32_t>(rows.dim);
    // Adopt the caller's dimension so Search (query_norm / stride) matches the
    // real data dimension even when the index was provisionally constructed for
    // a different configured index_presize_dimension. This has to happen before the
    // empty-input return: that path is exactly how a still-empty index is
    // rebound ahead of the first insert, and leaving the constructed dimension
    // in place there makes AppendToBuffer read past the caller's vector.
    ivf_->Reset(dimension);
    if (rows.count == 0 || rows.base == nullptr) {
      return;  // Dimension-only rebind: nothing to buffer yet.
    }
    // Live rows go to the write buffer, where they are searchable at once.
    // Training is left to the engine's trainer, which applies the train
    // threshold off the request path.
    for (size_t i = 0; i < rows.count; ++i) {
      if (deleted != nullptr && i < deleted->size() && (*deleted)[i]) {
        continue;
      }
      ivf_->AppendToBuffer(i, rows.base + i * rows.dim);
    }
  }

  /**
   * @brief Train the centroids on a sample of the live rows
   *
   * Rows already in the write buffer are not assigned; SealBuffer publishes
   * them against the new centroids.
   *
   * @param matrix Contiguous [n x dimension] sample matrix
   * @param indices Row indices of @p matrix to train on
   * @param count Number of indices
   * @param dimension Vector dimension
   * @param corpus_size Live vector count the auto-scaled nlist derives from
   */
  void Train(const float* matrix, const size_t* indices, size_t count, uint32_t dimension, size_t corpus_size) {
    ivf_->Train(matrix, indices, count, dimension, /*assign_vectors=*/false, corpus_size);
  }

  uint32_t Size() const override { return static_cast<uint32_t>(ivf_->GetIndexedCount() + ivf_->GetBufferSize()); }

  uint32_t Dimension() const override { return ivf_->GetDimension(); }

  size_t MemoryUsage() const override { return sizeof(*this) + ivf_->MemoryUsage(); }

  /// @brief Access the underlying IvfIndex directly
  IvfIndex* GetIvfIndex() { return ivf_.get(); }
  const IvfIndex* GetIvfIndex() const { return ivf_.get(); }

  /// @brief Check if the underlying IVF is trained
  bool IsTrained() const { return ivf_->IsTrained(); }

  /// @brief Check if buffer needs sealing
  bool NeedsSeal() const { return ivf_->NeedsSeal(); }

  /// @brief Seal the write buffer
  /// @return True when nothing is left unsealed; see IvfIndex::SealBuffer
  bool SealBuffer() { return ivf_->SealBuffer(); }

 private:
  std::unique_ptr<IvfIndex> ivf_;
};

}  // namespace nvecd::vectors
