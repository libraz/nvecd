/**
 * @file merge_scheduler.cpp
 * @brief Background merge/rebuild scheduler implementation
 */

#include "vectors/merge_scheduler.h"

#include "utils/structured_log.h"
#include "vectors/tiered_vector_store.h"

namespace nvecd::vectors {

MergeScheduler::MergeScheduler() = default;

MergeScheduler::MergeScheduler(const Config& config) : config_(config) {}

MergeScheduler::~MergeScheduler() {
  Stop();
}

void MergeScheduler::Start(TieredVectorStore* store) {
  if (running_.load(std::memory_order_acquire)) {
    return;
  }

  store_ = store;
  running_.store(true, std::memory_order_release);
  worker_.Start(config_.check_interval, [this]() { CheckAndMaintain(); });
  utils::StructuredLog().Event(utils::kLogComponentStarted).Component(utils::kLogComponentMergeScheduler).Info();
}

void MergeScheduler::Stop() {
  if (!running_.load(std::memory_order_acquire)) {
    return;
  }

  running_.store(false, std::memory_order_release);
  worker_.Stop();
  utils::StructuredLog().Event(utils::kLogComponentStopped).Component(utils::kLogComponentMergeScheduler).Info();
}

void MergeScheduler::CheckAndMaintain() {
  // Check and perform merge if needed
  if (store_->NeedsMerge()) {
    utils::StructuredLog()
        .Event(utils::kLogMergeTriggered)
        .Component(utils::kLogComponentMergeScheduler)
        .Field(utils::kLogFieldDeltaVectors, static_cast<uint64_t>(store_->DeltaSize()))
        .Info();
    auto result = store_->MergeDeltaToMain();
    if (!result) {
      utils::StructuredLog()
          .Event(utils::kLogMergeFailed)
          .Component(utils::kLogComponentMergeScheduler)
          .Field(utils::kLogFieldError, result.error().message())
          .Error();
    }
  }

  // Check and perform rebuild if needed
  if (store_->NeedsRebuild()) {
    utils::StructuredLog()
        .Event(utils::kLogRebuildTriggered)
        .Component(utils::kLogComponentMergeScheduler)
        .Field(utils::kLogFieldDeleted, static_cast<uint64_t>(store_->DeletedCount()))
        .Info();
    auto result = store_->RebuildMain();
    if (!result) {
      utils::StructuredLog()
          .Event(utils::kLogRebuildFailed)
          .Component(utils::kLogComponentMergeScheduler)
          .Field(utils::kLogFieldError, result.error().message())
          .Error();
    }
  }
}

}  // namespace nvecd::vectors
