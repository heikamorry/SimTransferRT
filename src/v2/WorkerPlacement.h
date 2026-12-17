#pragma once
#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace rt::v2::runner_detail {
// 组号和组内编号的组合，不是 CPU Set ID。只证明打点时的执行位置。
unsigned processorIndex() noexcept;

struct TimingIncident {
    std::uint64_t slotUs = 0, lateUs = 0, returnedUs = 0, leadUs = 0;
    unsigned cpu = 0, entryCpu = 0;
};

// 单一工作线程写，随原有统计快照发布。正常帧只累计分母。
struct WorkerTiming {
    std::vector<std::uint64_t> counts;
    std::array<TimingIncident, 64> recent{};
    std::uint64_t total = 0, incidents = 0;

    void enable() noexcept;
    void record(unsigned cpu, std::uint64_t slot, std::uint64_t late, unsigned entryCpu,
                std::uint64_t returned = 0, std::uint64_t lead = 0) noexcept {
        if (cpu >= counts.size())
            return;
        ++counts[cpu];
        ++total;
        if (late >= 1000) {
            recent[incidents % recent.size()] = {slot, late, returned, lead, cpu, entryCpu};
            ++incidents;
        }
    }
};

// 手动请求只在会话开始时解析。自动 CPU Sets 由 AdaptivePlacement 独立管理。
struct WorkerCpuRequest {
    std::uint64_t mask = 0;
    bool invalid = false;
};

struct WorkerPlacement {
    const char *status = "inactive";
    std::uint64_t previousMask = 0;
    unsigned error = 0;
    std::uint64_t switchedAtUs = 0, switchCostUs = 0, slackUs = 0;
};

WorkerCpuRequest parseWorkerCpuRequest(std::string_view decimal) noexcept;
WorkerCpuRequest workerCpuRequestFromEnvironment() noexcept;
// 单组十进制掩码可选范围，仅用于编辑期预检。应用时在目标线程上重新校验。
std::uint64_t manualCpuAvailability() noexcept;
// 只能由当前会话的专用工作线程在启动时调用。若线程有更窄的限制，不能扩大它。
WorkerPlacement placeCurrentWorker(WorkerCpuRequest request) noexcept;
} // namespace rt::v2::runner_detail
