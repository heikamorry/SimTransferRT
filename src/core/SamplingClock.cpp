#include "core/SamplingClock.h"
#include <chrono>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#else
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#endif
namespace rt {
std::uint64_t monotonicUs() noexcept {
#ifdef _WIN32
    static const std::uint64_t frequency = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<std::uint64_t>(f.QuadPart);
    }();
    LARGE_INTEGER n{};
    QueryPerformanceCounter(&n);
    const auto ticks = static_cast<std::uint64_t>(n.QuadPart);
    // 先将整秒和余数分开换算，避免把运行以来的全部计数直接乘一百万。
    return (ticks / frequency) * 1000000u + (ticks % frequency) * 1000000u / frequency;
#else
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
#endif
}

void waitBrieflyUntil(std::uint64_t deadline) {
    const auto now = monotonicUs();
    if (deadline <= now)
        return;
    const auto wait = deadline - now;
    // 剩余时间超过 180 微秒时先让出 CPU，预留约 80 微秒给末段校时。专用线程随后反复读钟直到截止。
    // 操作系统仍可能延迟唤醒，所以最终误差要用实际采样时刻衡量。
    if (wait > 180) {
#ifdef _WIN32
        struct TimerHandle {
            HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);

            ~TimerHandle() {
                if (handle)
                    CloseHandle(handle);
            }
        };

        thread_local TimerHandle timer;
        LARGE_INTEGER interval{};
        interval.QuadPart = -static_cast<LONGLONG>((wait - 80) * 10u);
        if (timer.handle && SetWaitableTimer(timer.handle, &interval, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(timer.handle, INFINITE);
        else
            std::this_thread::sleep_for(std::chrono::microseconds(wait - 80));
#else
        std::this_thread::sleep_for(std::chrono::microseconds(wait - 80));
#endif
    }
    while (monotonicUs() < deadline) {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#else
        std::this_thread::yield();
#endif
    }
}
} // 命名空间 rt 结束
