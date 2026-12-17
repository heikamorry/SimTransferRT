#pragma once
#include "v2/WorkerPlacement.h"
#include <array>
#include <cstdint>
#include <iosfwd>
#include <vector>

namespace rt::v2::runner_detail {
// CPU Set ID 不是处理器号。处理器号、物理核号和 NUMA 节点号都在处理器组内解释。
struct CpuLane {
    unsigned id, group, logical, core, efficiency, node;
    bool parked = false;
};

struct CpuLoad {
    std::uint64_t interruptCycles = 0; // 约一秒的 ISR + DPC 周期增量，非单次时长。
    int busyPercent = -1;              // 性能计数器不可用时仍可使用系统周期数。
};

struct RoleQuality {
    std::uint64_t count = 0, bad = 0;
};

struct TimingQuality {
    std::uint64_t sampleCount = 0, sampleBad = 0, gapCount = 0, gapBad = 0;
    bool lost = false;
    std::array<RoleQuality, 3> roles{}; // NDI / EP 迟采帧，UDP 就绪及计划之后的等待超限。
    bool usable() const noexcept;
    bool worseThan(const TimingQuality &baseline) const noexcept;
};

struct RejectedChoice {
    unsigned role = 0, lane = 0;
    std::uint64_t until = 0;
};

struct CpuHistory {
    TimingQuality baseline;
    // 每个逻辑处理器最近三轮的证据，低位是最新一轮。
    std::vector<unsigned> votes;
    std::vector<unsigned> strength;
    unsigned windows = 0;
    // 只有实际应用且完成对照验证的证据才能在下次启动时直接使用。
    bool verified = false;
    // 候选与所有处理器的投票分开保存。lane 使用拓扑下标加一，0 表示无候选。
    unsigned role = 0, lane = 0;
    std::vector<RejectedChoice> rejected;
    bool blocked(unsigned worker, unsigned index, std::uint64_t now) const noexcept;
    void reject(unsigned worker, unsigned index, std::uint64_t now);
};

struct TrialChoice {
    unsigned role = 0, lane = 0;
    std::uint64_t observations = 0, incidents = 0;
};

using TimingInputs = std::array<const WorkerTiming *, 3>;

struct TimingOrigin {
    std::array<std::vector<std::uint64_t>, 3> counts;
    std::array<std::uint64_t, 3> incidents{};
    void capture(const TimingInputs &);
};

struct CpuProfileKey {
    std::uint64_t fingerprint, bootSeconds, nowSeconds;
};

// 只读取与当前开机、拓扑和负载相符的有限统计。文件内不保存可直接应用的掩码。
bool readCpuHistory(std::istream &, CpuProfileKey, CpuHistory &);
void writeCpuHistory(std::ostream &, CpuProfileKey, const CpuHistory &);

class CpuAdvisor {
  public:
    static constexpr unsigned WindowSeconds = 60;
    explicit CpuAdvisor(std::vector<CpuLane> topology);

    const std::vector<CpuLane> &lanes() const {
        return lanes_;
    }

    CpuHistory &history() {
        return history_;
    }

    bool sample(const std::vector<CpuLoad> &); // true 表示恰好完成一轮
    TrialChoice choose(const TimingInputs &, const TimingOrigin &, std::uint64_t now) const;
    bool eligible(unsigned index) const;
    bool enoughCores() const;
    bool regression(const TimingQuality &current) noexcept;

  private:
    friend class WindowsCpuMonitor;
    std::vector<CpuLane> lanes_;
    CpuHistory history_;
    std::vector<unsigned> interrupts_, busy_;
    unsigned seconds_ = 0, badWindows_ = 0;
};

} // namespace rt::v2::runner_detail
