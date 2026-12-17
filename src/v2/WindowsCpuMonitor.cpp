#include "v2/WindowsCpuMonitor.h"
#ifdef _WIN32
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <tuple>

namespace rt::v2::runner_detail {
namespace {
bool unassigned() {
    ULONG count = 0;
    return GetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0, &count) && !count &&
           GetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0, &count) && !count;
}

std::uint64_t fullMask(unsigned group) {
    const auto count = GetActiveProcessorCount(static_cast<WORD>(group));
    return count >= 64 ? UINT64_MAX : (std::uint64_t{1} << count) - 1;
}

auto identity(const CpuLane &lane) {
    return std::tie(lane.group, lane.logical, lane.id, lane.core, lane.efficiency, lane.node);
}
} // namespace

const char *WindowsCpuMonitor::topology(std::vector<CpuLane> &out) {
    const auto groups = GetActiveProcessorGroupCount();
    GROUP_AFFINITY current{};
    if (!groups || !GetThreadGroupAffinity(GetCurrentThread(), &current))
        return "query_failed";
    if (!unassigned())
        return "external_cpu_sets";
    DWORD_PTR process = 0, system = 0;
    if (groups == 1) {
        if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || !process)
            return "query_failed";
        process &= current.Mask;
    } else if (current.Mask != fullMask(current.Group)) {
        return "restricted_groups";
    }
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    if (!bytes || bytes > 1024 * 1024)
        return "topology_unavailable";
    std::vector<unsigned char> buffer(bytes);
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()),
                                    bytes, &bytes, GetCurrentProcess(), 0) ||
        bytes > buffer.size())
        return "topology_unavailable";
    out.clear();
    for (ULONG offset = 0; offset < bytes;) {
        SYSTEM_CPU_SET_INFORMATION item{};
        const auto remaining = bytes - offset;
        std::memcpy(&item, buffer.data() + offset, std::min<std::size_t>(remaining, sizeof(item)));
        if (item.Size < sizeof(ULONG) * 2 || item.Size > remaining)
            return "topology_unavailable";
        offset += item.Size;
        if (item.Type != CpuSetInformation)
            continue;
        const auto &cpu = item.CpuSet;
        if (item.Size < sizeof(item) || cpu.Group >= groups || cpu.LogicalProcessorIndex >= 64)
            return "topology_unavailable";
        if ((cpu.Allocated && !cpu.AllocatedToTargetProcess) ||
            (groups == 1 && !(process & (std::uint64_t{1} << cpu.LogicalProcessorIndex))))
            continue;
        out.push_back({cpu.Id, cpu.Group, cpu.LogicalProcessorIndex, cpu.CoreIndex,
                       cpu.EfficiencyClass, cpu.NumaNodeIndex, cpu.Parked != 0});
    }
    std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
        return identity(a) < identity(b);
    });
    return out.empty() ? "no_processors" : nullptr;
}

bool WindowsCpuMonitor::refreshParking(CpuAdvisor &advisor) {
    std::vector<CpuLane> now;
    const auto &lanes = advisor.lanes();
    if (topology(now) || lanes.size() != now.size() ||
        !std::equal(lanes.begin(), lanes.end(), now.begin(), [](const auto &a, const auto &b) {
            return identity(a) == identity(b);
        }))
        return false;
    // 处理器身份未变。停放状态只影响本轮可用性，沿用已统计的中断开销。
    advisor.lanes_.swap(now);
    return true;
}

struct WindowsCpuMonitor::Counters {
    PDH_HQUERY query = nullptr;
    std::vector<PDH_HCOUNTER> busy;
    std::vector<std::uint64_t> previous;
    ULONGLONG lastMs = 0;
    bool initialized = false;

    ~Counters() {
        if (query)
            PdhCloseQuery(query);
    }

    void start(const std::vector<CpuLane> &lanes) {
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
            return;
        for (const auto &lane : lanes) {
            const auto path = L"\\Processor Information(" + std::to_wstring(lane.group) + L"," +
                              std::to_wstring(lane.logical) + L")\\% Processor Time";
            PDH_HCOUNTER counter = nullptr;
            if (PdhAddEnglishCounterW(query, path.c_str(), 0, &counter) != ERROR_SUCCESS) {
                PdhCloseQuery(query);
                query = nullptr;
                return;
            }
            busy.push_back(counter);
        }
    }
};

WindowsCpuMonitor::WindowsCpuMonitor() : counters_(std::make_unique<Counters>()) {}

WindowsCpuMonitor::~WindowsCpuMonitor() = default;

bool WindowsCpuMonitor::read(const std::vector<CpuLane> &lanes, std::vector<CpuLoad> &out) {
    auto &c = *counters_;
    if (!c.initialized) {
        c.initialized = true;
        c.start(lanes);
    }
    const auto pdh = c.query && PdhCollectQueryData(c.query) == ERROR_SUCCESS;
    std::vector<std::uint64_t> next;
    next.reserve(lanes.size());
    unsigned group = UINT_MAX;
    SYSTEM_PROCESSOR_CYCLE_TIME_INFORMATION times[64]{};
    DWORD bytes = 0;
    for (const auto &lane : lanes) {
        if (group != lane.group) {
            group = lane.group;
            bytes = sizeof(times);
            if (!GetProcessorSystemCycleTime(static_cast<USHORT>(group), times, &bytes))
                return false;
        }
        if (lane.logical >= bytes / sizeof(times[0]))
            return false;
        next.push_back(times[lane.logical].CycleTime);
    }
    const auto now = GetTickCount64();
    const auto elapsed = now - c.lastMs;
    const bool valid =
        c.lastMs && elapsed >= 500 && elapsed <= 2500 && c.previous.size() == next.size();
    c.lastMs = now;
    c.previous.swap(next);
    out.clear();
    if (next.empty())
        return true; // 首次只建立基线。
    if (!valid)
        return false;
    haveLoad = pdh;
    for (std::size_t i = 0; i < lanes.size(); ++i) {
        if (c.previous[i] < next[i])
            return false;
        const auto delta = c.previous[i] - next[i];
        if (delta > UINT64_MAX / 1000)
            return false;
        CpuLoad load;
        load.interruptCycles = delta * 1000 / elapsed;
        PDH_FMT_COUNTERVALUE value{};
        if (pdh &&
            PdhGetFormattedCounterValue(c.busy[i], PDH_FMT_DOUBLE, nullptr, &value) ==
                ERROR_SUCCESS &&
            (value.CStatus == PDH_CSTATUS_VALID_DATA || value.CStatus == PDH_CSTATUS_NEW_DATA) &&
            std::isfinite(value.doubleValue))
            load.busyPercent = static_cast<int>(std::clamp(value.doubleValue, 0.0, 100.0));
        else
            haveLoad = false;
        out.push_back(load);
    }
    return true;
}

void SoftPlan::prepare(const std::vector<CpuLane> &lanes, const std::vector<unsigned> &excluded) {
    ids.clear();
    groupMasks.clear();
    if (excluded.empty())
        return;
    for (unsigned i = 0; i < lanes.size(); ++i) {
        if (std::find(excluded.begin(), excluded.end(), i) != excluded.end())
            continue;
        const auto &lane = lanes[i];
        if (lane.group >= groupMasks.size())
            groupMasks.resize(lane.group + 1);
        groupMasks[lane.group] |= std::uint64_t{1} << lane.logical;
        ids.push_back(lane.id);
    }
    std::sort(ids.begin(), ids.end());
}

WorkerPlacement SoftPlan::apply() const noexcept {
    GROUP_AFFINITY current{};
    if (!GetThreadGroupAffinity(GetCurrentThread(), &current))
        return {"query_failed", 0, GetLastError()};
    if (!unassigned())
        return {"external_cpu_sets", current.Mask};
    if (current.Group >= groupMasks.size() || !groupMasks[current.Group] ||
        (groupMasks[current.Group] & current.Mask) != groupMasks[current.Group] ||
        (GetActiveProcessorGroupCount() > 1 && current.Mask != fullMask(current.Group)))
        return {"outside_allowed", current.Mask};
    if (ids.size() < 3 ||
        !SetThreadSelectedCpuSets(GetCurrentThread(), ids.data(), static_cast<ULONG>(ids.size())))
        return {"soft_failed", current.Mask, GetLastError()};
    return {"soft_applied", current.Mask};
}

void SoftPlan::clear(WorkerPlacement &placement) const noexcept {
    // 已存在的分配从不覆盖。只有仍属于本控制器的选择才可撤销。
    try {
        ULONG count = 0;
        std::vector<ULONG> selected(ids.size());
        if (!GetThreadSelectedCpuSets(GetCurrentThread(), selected.data(),
                                      static_cast<ULONG>(selected.size()), &count)) {
            placement = {"restore_failed", placement.previousMask, GetLastError()};
            return;
        }
        std::sort(selected.begin(), selected.end());
        if (count != ids.size() || selected != ids) {
            placement.status = "externally_changed";
            return;
        }
        if (!SetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0)) {
            placement = {"restore_failed", placement.previousMask, GetLastError()};
            return;
        }
        placement.status = "restored";
    } catch (...) {
        placement = {"restore_failed", placement.previousMask, ERROR_OUTOFMEMORY};
    }
}
} // namespace rt::v2::runner_detail
#endif
