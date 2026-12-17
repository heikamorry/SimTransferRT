#pragma once
#include "v2/WorkerPlacement.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rt::v2 {
struct FixedSampleLead;

namespace runner_detail {
struct State;
struct CpuLoad;
enum class Worker : unsigned {
    Ndi = 1,
    Ep = 2,
    Sender = 4
};

struct PlacementReport {
    const char *mode = "system";
    const char *reason = "default";
    const char *profile = "unused";
    std::string excluded, nextExcluded, pendingExcluded;
    const char *targetWorker = "";
    std::string candidateCpu;
    std::uint64_t candidateCount = 0, candidateBad = 0;
    const char *lastRollback = "";
    unsigned switches = 0, validationWindows = 0;
    bool reused = false;
    std::uint64_t requestedUs = 0, confirmedUs = 0;
    std::uint64_t switchSamples = 0, switchSampleBad = 0, switchGaps = 0, switchGapBad = 0;
    std::uint64_t trialSamples = 0, trialSampleBad = 0, trialGaps = 0, trialGapBad = 0;
    unsigned observedSeconds = 0, windows = 0, available = 0, previousWindows = 0;
    std::uint64_t baselineSamples = 0, baselineSampleBad = 0, baselineGaps = 0, baselineGapBad = 0;
    bool cpuLoadAvailable = false;
    bool rollback = false;
};

// 观察线程准备候选。每个专用线程只在自己的空隙领取一次请求，无须等待其他线程。
class AdaptivePlacement {
  public:
    AdaptivePlacement() noexcept;
    ~AdaptivePlacement();
    WorkerCpuRequest start(const State &, const FixedSampleLead &) noexcept;
    WorkerPlacement place(Worker) noexcept;
    void restoreIfNeeded(Worker, WorkerPlacement &, bool defer = false) noexcept;

    bool pending(Worker role) const noexcept {
        return (pending_.load(std::memory_order_relaxed) & unsigned(role)) != 0;
    }

    bool switchIfSafe(Worker, WorkerPlacement &, std::uint64_t deadlineUs) noexcept;
    void observe(const State &) noexcept;
    void finish(const State &) noexcept;
    std::shared_ptr<const PlacementReport> report() const noexcept;

    bool monitoring() const noexcept {
        return bool(impl_);
    }

  private:
    friend struct PlacementTest;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    WorkerCpuRequest manual_;
    std::atomic<const char *> rollback_{nullptr};
    std::atomic<unsigned> pending_{0}, active_{0};
    std::atomic<std::uint64_t> forceRestoreUs_{0};
    PlacementReport progress_;
    std::shared_ptr<const PlacementReport> published_;
    void publish() noexcept;
    void rollback(const char *reason) noexcept;
    void tick(const State &, const std::vector<CpuLoad> &);
    void coolDown(const State &, const char *);
};
} // namespace runner_detail
} // namespace rt::v2
