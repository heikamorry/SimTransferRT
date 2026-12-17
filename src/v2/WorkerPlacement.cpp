#include "v2/WorkerPlacement.h"
#include <charconv>
#include <cstdlib>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rt::v2::runner_detail {
unsigned processorIndex() noexcept {
#ifdef _WIN32
    PROCESSOR_NUMBER cpu{};
    GetCurrentProcessorNumberEx(&cpu);
    return unsigned(cpu.Group) * 64u + cpu.Number;
#else
    return 0;
#endif
}

void WorkerTiming::enable() noexcept {
#ifdef _WIN32
    try {
        counts.resize(64u * GetActiveProcessorGroupCount());
    } catch (...) {
        counts.clear(); // 无法预分配时保持系统调度。
    }
#endif
}

WorkerCpuRequest parseWorkerCpuRequest(std::string_view decimal) noexcept {
    if (decimal.empty())
        return {};
    std::uint64_t mask = 0;
    const auto end = decimal.data() + decimal.size();
    const auto parsed = std::from_chars(decimal.data(), end, mask, 10);
    // 三条高频线程不能一起挤到同一颗逻辑处理器。
    if (parsed.ec != std::errc{} || parsed.ptr != end || !mask || !(mask & (mask - 1)))
        return {0, true};
    return {mask, false};
}

WorkerCpuRequest workerCpuRequestFromEnvironment() noexcept {
#ifdef _WIN32
    char text[32]{};
    const auto n = GetEnvironmentVariableA("SIMTRANSFER_WORKER_CPU_MASK", text, sizeof(text));
    if (n >= sizeof(text))
        return {0, true};
    return parseWorkerCpuRequest({text, n});
#else
    const auto *text = std::getenv("SIMTRANSFER_WORKER_CPU_MASK");
    return text ? parseWorkerCpuRequest(text) : WorkerCpuRequest{};
#endif
}

std::uint64_t manualCpuAvailability() noexcept {
#ifdef _WIN32
    DWORD_PTR process = 0, system = 0;
    if (GetActiveProcessorGroupCount() == 1 &&
        GetProcessAffinityMask(GetCurrentProcess(), &process, &system))
        return process;
#endif
    return 0;
}

WorkerPlacement placeCurrentWorker(WorkerCpuRequest request) noexcept {
    if (request.invalid)
        return {"invalid_mask"};
    if (!request.mask)
        return {"default"};
    if (!(request.mask & (request.mask - 1)))
        return {"invalid_mask"};
#ifdef _WIN32
    // 掩码仅代表单个处理器组，不猜测其他组的含义。
    if (GetActiveProcessorGroupCount() != 1)
        return {"multiple_groups"};
    DWORD_PTR process = 0, system = 0;
    GROUP_AFFINITY current{};
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system) ||
        !GetThreadGroupAffinity(GetCurrentThread(), &current))
        return {"query_failed", 0, GetLastError()};
    const std::uint64_t available = process & current.Mask;
    if ((request.mask & available) != request.mask)
        return {"outside_allowed", current.Mask};
    if (request.mask == current.Mask)
        return {"unchanged", current.Mask};
    const auto old = SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(request.mask));
    if (!old)
        return {"set_failed", current.Mask, GetLastError()};
    return {"applied", old};
#else
    return {"unsupported_platform"};
#endif
}
} // namespace rt::v2::runner_detail
