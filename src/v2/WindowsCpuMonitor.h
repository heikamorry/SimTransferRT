#pragma once
#ifdef _WIN32
#include "v2/CpuAdvisor.h"
#include "v2/WorkerPlacement.h"
#include <memory>
#include <vector>

namespace rt::v2 {
struct FixedSampleLead;

namespace runner_detail {
struct State;
CpuProfileKey cpuProfileKey(const State &, const FixedSampleLead &, const std::vector<CpuLane> &);

// 仅使用普通进程可请求的计数器，性能计数器不可用时仍可查询 ISR/DPC 周期。
class WindowsCpuMonitor {
  public:
    WindowsCpuMonitor();
    ~WindowsCpuMonitor();
    static const char *topology(std::vector<CpuLane> &);
    static bool refreshParking(CpuAdvisor &);
    bool read(const std::vector<CpuLane> &, std::vector<CpuLoad> &);
    bool haveLoad = false;

  private:
    struct Counters;
    std::unique_ptr<Counters> counters_;
};

// 只给新建的专用线程设置软亲和性。原有进程或线程已有 CPU Sets 时让已有策略生效。
struct SoftPlan {
    std::vector<unsigned long> ids;
    std::vector<std::uint64_t> groupMasks;
    void prepare(const std::vector<CpuLane> &, const std::vector<unsigned> &excluded);
    WorkerPlacement apply() const noexcept;
    void clear(WorkerPlacement &) const noexcept;
};
} // namespace runner_detail
} // namespace rt::v2
#endif
