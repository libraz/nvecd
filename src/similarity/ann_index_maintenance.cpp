/**
 * @file ann_index_maintenance.cpp
 * @brief SimilarityEngine ANN index lifecycle: dimension binding, rebuilds, HNSW compaction, IVF training
 */

#include <algorithm>
#include <limits>
#include <random>

#include "similarity/similarity_engine.h"
#include "utils/random_sampling.h"
#include "utils/structured_log.h"
#include "vectors/ann_index_factory.h"
#include "vectors/ivf_ann_adapter.h"
#include "vectors/ivf_index.h"

namespace nvecd::similarity {

void SimilarityEngine::EnsureAnnDimension() {
  if (ann_dimension_bound_ || !ann_index_) {
    return;
  }
  auto real_dim = static_cast<uint32_t>(vector_store_->GetDimension());
  if (real_dim == 0) {
    return;  // No vector stored yet; nothing to bind to.
  }
  if (real_dim != ann_dimension_) {
    // Rebind the still-empty index to the real dimension: an empty replacement
    // resets the index and adopts the new dimension without inserting.
    ReplaceAnnContents(vectors::RowView{nullptr, nullptr, real_dim, 0}, nullptr);
    ann_dimension_ = real_dim;
  }
  ann_dimension_bound_ = true;
}

void SimilarityEngine::ReplaceAnnContents(const vectors::RowView& rows, const std::vector<bool>* deleted) {
  // The one place ANN contents are replaced wholesale. The adapters hold no
  // train-threshold or tombstone policy of their own: rows flagged in @p deleted
  // are left out, and an IVF index comes back untrained for the background
  // trainer to gate on ivf_train_threshold.
  ann_index_->Rebuild(rows, deleted);
}

void SimilarityEngine::RebuildAnnFromStore() {
  if (!ann_index_) {
    return;  // flat: nothing to rebuild
  }
  JoinTrainThread();
  if (index_type_ == vectors::AnnIndexType::kHnsw && RebuildHnswAside()) {
    return;
  }
  {
    std::unique_lock publication_lock(ann_publication_mutex_);
    // A rebuild drops the trained layout and both write tiers. Excluding a seal
    // in flight keeps it from committing assignments made against the layout this
    // call is about to replace.
    std::lock_guard seal_lock(ivf_seal_mutex_);
    // Hold one store snapshot for both the index build and the generation
    // publication. A search can therefore observe either the old pair or the
    // complete new pair, never old ANN labels mapped through a new ID layout.
    auto snap = vector_store_->GetCompactSnapshot();
    const auto dim = static_cast<uint32_t>(snap.dim);
    const auto count = static_cast<uint32_t>(snap.count);
    vectors::RowView rows = snap.Rows();
    if (dim == 0) {
      rows.dim = ann_dimension_;  // An empty store keeps the bound dimension.
    }
    ReplaceAnnContents(rows, snap.deleted);
    ann_rebuild_count_.fetch_add(1, std::memory_order_relaxed);
    ann_generation_.store(snap.generation, std::memory_order_release);
    if (dim == 0) {
      ann_dimension_bound_ = false;
      return;
    }
    ann_dimension_ = dim;
    ann_dimension_bound_ = true;

    utils::StructuredLog()
        .Event("ann_index_rebuilt_from_store")
        .Field("index_type", config_.index_type)
        .Field("count", static_cast<uint64_t>(count))
        .Field("dimension", static_cast<uint64_t>(dim))
        .Info();
  }

  // The rebuild leaves an IVF index untrained with its live rows buffered.
  // Training takes its own store snapshot, so it starts only once the locks
  // above are released.
  MaybeTrainIvfIndex();
}

bool SimilarityEngine::RebuildHnswAside() {
  constexpr int kAsideRebuildAttempts = 3;
  for (int attempt = 0; attempt < kAsideRebuildAttempts; ++attempt) {
    std::vector<float> matrix;
    std::vector<bool> deleted;
    uint64_t generation = 0;
    uint32_t count = 0;
    uint32_t dim = 0;
    {
      auto snap = vector_store_->GetCompactSnapshot();
      if (snap.Empty()) {
        return false;
      }
      generation = snap.generation;
      count = static_cast<uint32_t>(snap.count);
      dim = static_cast<uint32_t>(snap.dim);
      matrix.assign(snap.matrix, snap.matrix + static_cast<size_t>(count) * dim);
      if (snap.deleted != nullptr) {
        deleted = *snap.deleted;
      }
    }

    auto replacement = vectors::MakeAnnIndex(index_type_, ann_options_);
    // The graph keeps no pointer to the copy, only compact indices, so it reads
    // the store's rows once published: the generation check below makes them equal.
    replacement->Rebuild(vectors::RowView{matrix.data(), nullptr, dim, count}, &deleted);

    std::unique_lock publication_lock(ann_publication_mutex_);
    auto snap = vector_store_->GetCompactSnapshot();
    if (snap.generation != generation) {
      continue;  // the store moved during the build; the copy is stale
    }
    ann_index_ = std::move(replacement);
    ann_rebuild_count_.fetch_add(1, std::memory_order_relaxed);
    ann_generation_.store(generation, std::memory_order_release);
    ann_dimension_ = dim;
    ann_dimension_bound_ = true;

    utils::StructuredLog()
        .Event("ann_index_rebuilt_from_store")
        .Field("index_type", config_.index_type)
        .Field("count", static_cast<uint64_t>(count))
        .Field("dimension", static_cast<uint64_t>(dim))
        .Info();
    return true;
  }
  return false;
}

void SimilarityEngine::MaybeCompactHnsw() {
  if (index_type_ != vectors::AnnIndexType::kHnsw || !ann_index_) {
    return;
  }
  {
    std::shared_lock publication_lock(ann_publication_mutex_);
    if (!static_cast<const vectors::HnswIndex*>(ann_index_.get())->NeedsCompaction()) {
      return;
    }
  }
  RebuildAnnFromStore();
}

void SimilarityEngine::JoinTrainThread() {
  // Take the handle out under the lock so concurrent callers (rebuilds from
  // several writers, the destructor) never join the same thread twice.
  std::unique_ptr<std::thread> thread;
  {
    std::lock_guard lock(ivf_train_thread_mutex_);
    thread = std::move(ivf_train_thread_);
  }
  if (thread && thread->joinable()) {
    thread->join();
  }
}

// ============================================================================
// IVF Index Integration
// ============================================================================

void SimilarityEngine::NotifyVectorAdded(size_t compact_index, const float* vector) {
  if (!ann_index_) {
    return;
  }

  (void)vector;  // The row is read from the store snapshot taken below.
  std::unique_lock publication_lock(ann_publication_mutex_);
  auto snap = vector_store_->GetCompactSnapshot();
  if (snap.Empty() || compact_index >= snap.count || snap.IsDeleted(compact_index)) {
    return;
  }

  // Bind the index to the real data dimension before the first insert so Add()
  // never reads past the vector buffer.
  EnsureAnnDimension();

  const uint64_t published_generation = ann_generation_.load(std::memory_order_relaxed);
  if (published_generation == std::numeric_limits<uint64_t>::max() || published_generation + 1 != snap.generation) {
    // The index missed a mutation, so it is rebuilt from the store.
    snap.lock.unlock();
    publication_lock.unlock();
    RebuildAnnFromStore();
    return;
  }

  const vectors::RowView rows = snap.Rows();
  bool start_ivf_training = false;
  bool buffered_for_ivf = false;
  switch (index_type_) {
    case vectors::AnnIndexType::kFlat:
      break;
    case vectors::AnnIndexType::kHnsw:
      // HNSW: direct incremental insertion
      ann_index_->Add(static_cast<uint32_t>(compact_index), rows);
      break;
    case vectors::AnnIndexType::kIvf: {
      // IVF: append to write buffer (fast path)
      auto* adapter = static_cast<vectors::IvfAnnAdapter*>(ann_index_.get());
      adapter->Add(static_cast<uint32_t>(compact_index), rows);

      start_ivf_training = !adapter->IsTrained();
      buffered_for_ivf = true;
      break;
    }
    case vectors::AnnIndexType::kCount:
      break;
  }
  ann_generation_.store(snap.generation, std::memory_order_release);
  snap.lock.unlock();
  publication_lock.unlock();

  // Training takes its own VectorStore snapshot. Do not recursively acquire
  // the store/shared publication locks held by the incremental publish above.
  if (start_ivf_training) {
    MaybeTrainIvfIndex();
  }
  MaybeCompactHnsw();
  // The write path only reports that the buffer moved. Whether that leaves
  // anything to seal is decided by the maintenance thread, which also runs
  // after the last write and so can drain a buffer that a write-path test
  // would leave sitting there for the rest of the process's life.
  if (buffered_for_ivf) {
    RequestIvfSeal();
  }
}

void SimilarityEngine::NotifyVectorRemoved(size_t compact_index) {
  if (!ann_index_) {
    return;
  }
  std::unique_lock publication_lock(ann_publication_mutex_);
  auto snap = vector_store_->GetCompactSnapshot();
  const uint64_t published_generation = ann_generation_.load(std::memory_order_relaxed);
  if (published_generation == std::numeric_limits<uint64_t>::max() || published_generation + 1 != snap.generation) {
    // The index missed a mutation besides this removal, so it is rebuilt from
    // the store, whose tombstones the rebuild leaves out.
    snap.lock.unlock();
    publication_lock.unlock();
    RebuildAnnFromStore();
    return;
  }
  ann_index_->MarkDeleted(static_cast<uint32_t>(compact_index));
  ann_generation_.store(snap.generation, std::memory_order_release);
  snap.lock.unlock();
  publication_lock.unlock();
  MaybeCompactHnsw();
}

bool SimilarityEngine::IsIvfTrained() const {
  if (index_type_ == vectors::AnnIndexType::kIvf && ann_index_) {
    auto* adapter = static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get());
    return adapter->IsTrained();
  }
  return false;
}

size_t SimilarityEngine::GetIvfIndexedCount() const {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return 0;
  }
  return static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get())->GetIvfIndex()->GetIndexedCount();
}

size_t SimilarityEngine::GetIvfUnsealedCount() const {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return 0;
  }
  return static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get())->GetIvfIndex()->GetBufferSize();
}

uint64_t SimilarityEngine::GetIvfSealCount() const {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return 0;
  }
  return ivf_seal_count_.load(std::memory_order_relaxed);
}

size_t SimilarityEngine::AnnMemoryBytes() const {
  std::shared_lock publication_lock(ann_publication_mutex_);
  return ann_index_ ? ann_index_->MemoryUsage() : 0;
}

size_t SimilarityEngine::AnnStashBytes() const {
  std::shared_lock publication_lock(ann_publication_mutex_);
  if (index_type_ != vectors::AnnIndexType::kHnsw || !ann_index_) {
    return 0;
  }
  return static_cast<const vectors::HnswIndex*>(ann_index_.get())->StashBytes();
}

bool SimilarityEngine::IsAnnIndexReady() const {
  if (!ann_index_) {
    return false;
  }
  switch (index_type_) {
    case vectors::AnnIndexType::kFlat:
      return false;
    case vectors::AnnIndexType::kHnsw:
      return ann_index_->Size() > 0;
    case vectors::AnnIndexType::kIvf:
      return static_cast<const vectors::IvfAnnAdapter*>(ann_index_.get())->IsTrained();
    case vectors::AnnIndexType::kCount:
      break;
  }
  return false;
}

void SimilarityEngine::ForceIvfTrain() {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }
  // Training rebuilds the partition and drops the inverted lists with it, so
  // everything the store holds has to be assigned against the new centroids.
  // The rebuild buffers every live row and then trains, so the seal that
  // follows training publishes the whole corpus.
  RebuildAnnFromStore();
}

void SimilarityEngine::MaybeTrainIvfIndex() {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }

  auto* adapter = static_cast<vectors::IvfAnnAdapter*>(ann_index_.get());
  auto* ivf_index = adapter->GetIvfIndex();

  if (ivf_index->IsTrained()) {
    return;
  }

  // Prevent concurrent training launches
  bool expected = false;
  if (!ivf_training_.compare_exchange_strong(expected, true)) {
    return;  // Training already in progress
  }

  size_t vec_count = vector_store_->GetVectorCount();
  if (vec_count < config_.ivf_train_threshold) {
    ivf_training_.store(false);
    return;
  }

  // Take a snapshot and copy only a sample of vectors for k-means training.
  // The snapshot holds a read lock; we COPY the sampled rows into a private
  // heap buffer (sample_matrix) while the lock is held, then RELEASE the
  // snapshot before launching the CPU-bound k-means thread. This prevents a
  // heap-use-after-free if a concurrent SetVector/DeleteVector reallocates the
  // matrix, while avoiding holding the read lock during the long k-means
  // compute (which would starve writers).
  uint32_t dim = 0;
  std::shared_ptr<std::vector<float>> sample_matrix;
  std::vector<size_t> sample_indices;
  size_t valid_count = 0;
  {
    auto snap = vector_store_->GetCompactSnapshot();
    if (snap.Empty()) {
      ivf_training_.store(false);
      return;
    }

    dim = static_cast<uint32_t>(snap.dim);

    // Build valid indices array (non-deleted entries)
    std::vector<size_t> valid_indices;
    valid_indices.reserve(snap.count);
    for (size_t i = 0; i < snap.count; ++i) {
      if (!snap.IsDeleted(i)) {
        valid_indices.push_back(i);
      }
    }

    if (valid_indices.empty()) {
      ivf_training_.store(false);
      return;
    }
    valid_count = valid_indices.size();

    // Copy only what the index trains on; it caps its own sample at the same size.
    constexpr size_t kMaxCopyForTrain = vectors::IvfIndex::kMaxTrainingSamples;
    std::vector<size_t> train_indices;
    if (valid_indices.size() <= kMaxCopyForTrain) {
      train_indices = valid_indices;
    } else {
      // Sample positions from the live-row index list so tombstones stay excluded.
      std::mt19937 rng(42);
      const auto sample_positions = utils::SampleIndices(valid_indices.size(), kMaxCopyForTrain, rng);
      train_indices.reserve(kMaxCopyForTrain);
      for (size_t position : sample_positions) {
        train_indices.push_back(valid_indices[position]);
      }
    }

    // Copy sample vectors into a compact matrix (contiguous, re-indexed 0..N-1).
    // This read of snap.matrix happens entirely under the snapshot's read lock.
    sample_matrix = std::make_shared<std::vector<float>>(train_indices.size() * dim);
    sample_indices.resize(train_indices.size());
    for (size_t i = 0; i < train_indices.size(); ++i) {
      size_t src_idx = train_indices[i];
      std::copy(snap.matrix + src_idx * dim, snap.matrix + (src_idx + 1) * dim, sample_matrix->data() + i * dim);
      sample_indices[i] = i;  // Re-index to [0, N)
    }
    // snap (and its read lock) is released here, before k-means launch.
  }

  utils::StructuredLog()
      .Event("ivf_training_start_async")
      .Field("vector_count", static_cast<int64_t>(valid_count))
      .Field("sample_size", static_cast<int64_t>(sample_indices.size()))
      .Info();

  // Join any previous training thread before launching a new one
  JoinTrainThread();

  // Launch training in a background thread.
  // After training, seal the write buffer to move buffered entries into IVF.
  auto train_thread = std::make_unique<std::thread>(
      [this, adapter, ivf_index, sample_matrix, sample_indices = std::move(sample_indices), dim, valid_count]() {
        // Phase 1: Train centroids on the sample (no vector assignment
        // since all data is already in the write buffer). An auto nlist scales
        // with the whole corpus, not with the sample.
        adapter->Train(sample_matrix->data(), sample_indices.data(), sample_indices.size(), dim, valid_count);

        // Phase 2: Seal the write buffer to assign buffered entries to
        // the newly-trained IVF clusters. Routed through the engine's single
        // seal path so it cannot overlap a maintenance seal and be dropped.
        DrainIvfBuffer(/*only_when_over_threshold=*/false);

        utils::StructuredLog()
            .Event("ivf_training_complete_async")
            .Field("trained", ivf_index->IsTrained())
            .Field("indexed_count", static_cast<int64_t>(ivf_index->GetIndexedCount()))
            .Field("buffer_size", static_cast<int64_t>(ivf_index->GetBufferSize()))
            .Info();

        ivf_training_.store(false);
      });
  std::lock_guard thread_lock(ivf_train_thread_mutex_);
  ivf_train_thread_ = std::move(train_thread);
}

// ============================================================================
// IVF write-buffer maintenance
// ============================================================================

void SimilarityEngine::DrainIvfBuffer(bool only_when_over_threshold) {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }
  auto* ivf_index = static_cast<vectors::IvfAnnAdapter*>(ann_index_.get())->GetIvfIndex();

  // Decide whether there is work before taking the seal lock. A rebuild waits
  // on that lock while holding the publication lock exclusively, so an idle
  // tick must not acquire it and then block behind a training run.
  //
  // Sealing assigns to existing centroids, so there is nothing to publish into
  // until training has produced them. The buffered entries stay searchable
  // meanwhile and are picked up by the seal that follows training.
  if (!ivf_index->IsTrained()) {
    return;
  }
  if (only_when_over_threshold && !ivf_index->NeedsSeal()) {
    return;
  }
  if (ivf_index->GetBufferSize() == 0) {
    return;
  }

  std::lock_guard seal_lock(ivf_seal_mutex_);
  if (ivf_index->SealBuffer()) {
    ivf_seal_count_.fetch_add(1, std::memory_order_relaxed);
  } else {
    // The entries are back in the write buffer because the layout they were
    // assigned against was replaced. Leave them; the next maintenance pass
    // reassigns them against the current centroids. Nothing else re-evaluates
    // this, so dropping the retry would strand them for good.
    utils::StructuredLog()
        .Event("ivf_seal_deferred")
        .Field("buffered", static_cast<int64_t>(ivf_index->GetBufferSize()))
        .Debug();
  }
}

void SimilarityEngine::RequestIvfSeal() {
  if (index_type_ != vectors::AnnIndexType::kIvf || !ann_index_) {
    return;
  }
  ivf_write_pending_.store(true, std::memory_order_relaxed);

  // Below the threshold a pass would find nothing to do, so let the maintenance
  // thread reach it on its own tick instead of waking it once per write.
  if (!static_cast<vectors::IvfAnnAdapter*>(ann_index_.get())->NeedsSeal()) {
    return;
  }
  {
    std::lock_guard lock(ivf_maintenance_mutex_);
    ivf_seal_now_ = true;
  }
  ivf_maintenance_cv_.notify_one();
}

void SimilarityEngine::IvfMaintenanceLoop() {
  std::unique_lock lock(ivf_maintenance_mutex_);
  while (!ivf_maintenance_stop_) {
    ivf_maintenance_cv_.wait_for(lock, kIvfMaintenanceInterval,
                                 [this] { return ivf_maintenance_stop_ || ivf_seal_now_; });
    if (ivf_maintenance_stop_) {
      break;
    }
    ivf_seal_now_ = false;
    lock.unlock();

    // A write since the previous pass means ingestion is still running, so seal
    // only once the buffer reaches the configured bound: that way ingestion
    // pays for one assignment pass per ivf_seal_threshold vectors instead of
    // one per vector. A pass with no write behind it means the stream went
    // quiet, and from then on every query would rescan whatever is left, so it
    // all gets published.
    const bool stream_active = ivf_write_pending_.exchange(false, std::memory_order_relaxed);
    DrainIvfBuffer(stream_active);
    lock.lock();
  }
}

void SimilarityEngine::StopIvfMaintenance() {
  if (!ivf_maintenance_thread_) {
    return;
  }
  {
    std::lock_guard lock(ivf_maintenance_mutex_);
    ivf_maintenance_stop_ = true;
  }
  ivf_maintenance_cv_.notify_all();
  if (ivf_maintenance_thread_->joinable()) {
    ivf_maintenance_thread_->join();
  }
  ivf_maintenance_thread_.reset();
}

}  // namespace nvecd::similarity
