#include "v2/ProducerWait.h"
#include "v2/Config.h"
#include "core/SamplingClock.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(_M_X64) || defined(_M_IX86)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace rt::v2 {
FixedSampleLead parseFixedSampleLead(std::string_view text) noexcept {
    if (text.empty())
        return {};
    const auto comma = text.find(',');
    auto parse = [](std::string_view s, unsigned &us) {
        if (s.empty())
            return false;
        const auto end = s.data() + s.size();
        const auto result = std::from_chars(s.data(), end, us, 10);
        return result.ec == std::errc{} && result.ptr == end && us >= 80 && us <= 4000;
    };
    FixedSampleLead lead;
    if (comma == std::string_view::npos || !parse(text.substr(0, comma), lead.ndiUs) ||
        !parse(text.substr(comma + 1), lead.epUs))
        return {0, 0, true};
    return lead;
}

FixedSampleLead fixedSampleLeadFromEnvironment() noexcept {
    constexpr const char key[] = "SIMTRANSFER_FIXED_LEAD_US";
#ifdef _WIN32
    char value[32]{};
    const auto count = GetEnvironmentVariableA(key, value, sizeof(value));
    if (count >= sizeof(value))
        return {0, 0, true};
    return parseFixedSampleLead({value, count});
#else
    const auto *value = std::getenv(key);
    return value ? parseFixedSampleLead(value) : FixedSampleLead{};
#endif
}

FixedSampleLead resolveFixedSampleLead(const Config &config) noexcept {
    const auto &s = config.scheduling;
    if (s.lead == LeadMode::Fixed)
        return {s.fixedNdiUs, s.fixedEpUs, false};
    return s.lead == LeadMode::Automatic ? FixedSampleLead{} : fixedSampleLeadFromEnvironment();
}

void AdaptiveLead::observe(ProducerWaitStats &stats, std::uint64_t overshoot) noexcept {
    // 余量只剩 100 µs 或更少才记录压力。即使提前到上限仍会迟到 1 ms 的长停顿
    // 无法靠增大忙等窗口挽回，不让这类孤立尖峰长期抬高 CPU 占用。
    if (overshoot < stats.leadCapUs + 1000 && overshoot + 100 >= stats.leadUs) {
        ++stats.leadPressure;
        ++pressure_;
    }
    if (++samples_ < Window)
        return;
    if (pressure_ >= 2 && stats.leadUs < stats.leadCapUs) {
        stats.leadUs = std::min(stats.leadCapUs, stats.leadUs + StepUs);
        stats.leadPeakUs = std::max(stats.leadPeakUs, stats.leadUs);
        ++stats.leadIncreases;
    }
    quiet_ = pressure_ || stats.leadUs == stats.leadFloorUs ? 0 : quiet_ + 1;
    if (quiet_ == 4) {
        stats.leadUs -= std::min<std::uint64_t>(StepUs, stats.leadUs - stats.leadFloorUs);
        ++stats.leadDecreases;
        quiet_ = 0;
    }
    pressure_ = samples_ = 0;
}

ProducerStop::ProducerStop() {
#ifdef _WIN32
    event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
#endif
}

ProducerStop::~ProducerStop() {
#ifdef _WIN32
    if (event_)
        CloseHandle(event_);
#endif
}

void ProducerStop::request() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_.store(true, std::memory_order_release);
#ifdef _WIN32
        if (event_)
            SetEvent(event_);
#endif
    }
    changed_.notify_all();
}

void ProducerStop::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
#ifdef _WIN32
    if (event_ && !ResetEvent(event_)) {
        CloseHandle(event_);
        event_ = nullptr; // 即使系统停止事件失效，后续会话仍可用能响应停止信号的条件变量等待。
    }
#endif
    stopped_.store(false, std::memory_order_release);
}

bool ProducerStop::waitUntil(std::uint64_t targetUs) {
    std::unique_lock<std::mutex> lock(mutex_);
    // 先求剩余时长，再换算成 steady_clock 的截止点。
    // Windows 上采样所用的 QPC 与 steady_clock 可能采用不同时间原点。
    const auto base = std::chrono::steady_clock::now();
    const auto now = rt::monotonicUs();
    if (now >= targetUs)
        return !stopped_.load(std::memory_order_acquire);
    return !changed_.wait_until(lock, base + std::chrono::microseconds(targetUs - now), [this] {
        return stopped_.load(std::memory_order_acquire);
    });
}

ProducerWait::ProducerWait(ProducerStop &stop, ProducerWaitStats &stats, unsigned hz,
                           [[maybe_unused]] Timer timer, unsigned leadCapUs, unsigned fixedLeadUs,
                           bool adaptive)
    : stop_(stop), stats_(stats), adaptive_(adaptive && !fixedLeadUs) {
    if (hz < 1 || hz > 1000)
        throw std::invalid_argument("V2 source rate must be 1..1000 Hz");
    if (leadCapUs < 80 || leadCapUs > 4000)
        throw std::invalid_argument("Sampling wake lead cap must be 80..4000 us");
    if (fixedLeadUs && (fixedLeadUs < 80 || fixedLeadUs > 4000))
        throw std::invalid_argument("Fixed sampling lead must be 80..4000 us");
    stats_.requestedFixedUs = fixedLeadUs;
    const auto ceiling = fixedLeadUs ? fixedLeadUs : (adaptive_ ? AdaptiveLead::MaxUs : leadCapUs);
    stats_.leadCapUs = std::min<std::uint64_t>(ceiling, 1000000u / hz / 8);
    stats_.leadMode = adaptive_ ? "adaptive" : "bounded";
    if (fixedLeadUs)
        stats_.leadMode = stats_.leadCapUs < fixedLeadUs ? "period_limited" : "fixed";
    // 即使此前多次准时唤醒，系统仍可能偶发毫秒级延迟。每个时隙都预留提前量，
    // 上限同时受配置和采样周期八分之一限制。
    stats_.leadFloorUs =
        fixedLeadUs ? stats_.leadCapUs : std::min<std::uint64_t>(AdaptiveLead::BaseUs, stats_.leadCapUs);
    stats_.leadInitialUs = stats_.leadPeakUs = stats_.leadUs = stats_.leadFloorUs;
    stats_.backend = "condition_variable";
#ifdef _WIN32
    stats_.priorityRaised = false;
    stats_.priorityError = 0;
    previousPriority_ = GetThreadPriority(GetCurrentThread());
    if (previousPriority_ != THREAD_PRIORITY_ERROR_RETURN &&
        previousPriority_ < THREAD_PRIORITY_ABOVE_NORMAL) {
        stats_.priorityRaised =
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) != FALSE;
        if (!stats_.priorityRaised)
            stats_.priorityError = GetLastError();
    }
    if (timer == Timer::Automatic && !stop_.event_)
        ++stats_.fallbacks;
    if (stop_.event_ && timer == Timer::Automatic) {
        timer_ =
            CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (timer_)
            stats_.backend = "windows_high_resolution";
        else {
            timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_MODIFY_STATE | SYNCHRONIZE);
            if (timer_)
                stats_.backend = "windows_waitable";
            ++stats_.fallbacks;
        }
    }
#endif
}

ProducerWait::~ProducerWait() {
#ifdef _WIN32
    if (timer_)
        CloseHandle(timer_);
    if (stats_.priorityRaised)
        SetThreadPriority(GetCurrentThread(), previousPriority_);
#endif
}

bool ProducerWait::sleepUntil(std::uint64_t targetUs) {
#ifdef _WIN32
    if (timer_) {
        const auto now = rt::monotonicUs();
        if (now >= targetUs)
            return !stop_.flag().load(std::memory_order_acquire);
        LARGE_INTEGER relative{};
        relative.QuadPart = -static_cast<LONGLONG>((targetUs - now) * 10);
        if (SetWaitableTimer(timer_, &relative, 0, nullptr, nullptr, FALSE)) {
            HANDLE handles[]{stop_.event_, timer_};
            const auto result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (result == WAIT_OBJECT_0)
                return false;
            if (result == WAIT_OBJECT_0 + 1)
                return true;
        }
        CloseHandle(timer_);
        timer_ = nullptr;
        ++stats_.fallbacks;
        stats_.backend = "condition_variable";
    }
#endif
    return stop_.waitUntil(targetUs);
}

bool ProducerWait::until(std::uint64_t slotUs, std::uint64_t &sampledUs) {
    if (stop_.flag().load(std::memory_order_acquire)) {
        ++stats_.cancelled;
        return false;
    }
    auto now = rt::monotonicUs();
    enteredUs_ = now;
    const auto lead = stats_.leadUs;
    const auto target = slotUs > lead ? slotUs - lead : 0;
    const bool timed = now < target;
    if (timed) {
        ++stats_.timedWaitSlots;
        if (!sleepUntil(target)) {
            ++stats_.cancelled;
            return false;
        }
        now = rt::monotonicUs();
        // 若系统提早返回，先继续可中断等待，避免将整个剩余采样周期都耗在自旋上。
        while (now < target) {
            ++stats_.earlyReturns;
            if (!stop_.waitUntil(target)) {
                ++stats_.cancelled;
                return false;
            }
            now = rt::monotonicUs();
        }
    }
    // 最后一小段等待只检查时钟和取消信号，到达时隙并确认未取消后立即记录采样时刻。
    const auto spinBegin = now;
    while (now < slotUs && !stop_.flag().load(std::memory_order_acquire)) {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#else
        std::this_thread::yield();
#endif
        now = rt::monotonicUs();
    }
    const bool cancelled = stop_.flag().load(std::memory_order_acquire);
    if (!cancelled)
        sampledUs = rt::monotonicUs();

    // 用定时返回时刻计算唤醒超时，避免把末段自旋算进去。
    // 即使在自旋中取消，已成功返回的定时等待仍参与统计和余量控制。
    stats_.spinWallUs += now - spinBegin;
    if (timed)
        recordWake(slotUs, target, spinBegin);
    else if (spinBegin < slotUs)
        ++stats_.spinOnly;
    else
        ++stats_.alreadyDue;
    if (cancelled) {
        ++stats_.cancelled;
        return false;
    }
    finalWaitUs_ = spinBegin;
    usedLeadUs_ = lead;
    timedWait_ = timed;
    return true;
}

void ProducerWait::recordWake(std::uint64_t slotUs, std::uint64_t targetUs,
                              std::uint64_t returnedUs) noexcept {
    const auto overshoot = returnedUs - targetUs;
    const auto bin = std::min<std::uint64_t>(overshoot / ProducerWaitStats::WakeBinUs,
                                             stats_.wakeOvershootBins.size() - 1);
    ++stats_.wakeOvershootBins[bin];
    if (overshoot > stats_.overshootMaxUs || !stats_.worstTargetUs) {
        stats_.overshootMaxUs = overshoot;
        stats_.worstSlotUs = slotUs;
        stats_.worstTargetUs = targetUs;
        stats_.worstReturnUs = returnedUs;
    }
    if (overshoot >= 1000)
        ++stats_.overshootGe1ms;
    if (returnedUs > slotUs)
        ++stats_.returnsPastSlot;
    if (adaptive_) {
        controller_.observe(stats_, overshoot);
    } else if (stats_.leadFloorUs != stats_.leadCapUs) {
        // 保留显式上限对应的原有有界模式。
        const auto desired =
            std::clamp<std::uint64_t>(overshoot + 16, stats_.leadFloorUs, stats_.leadCapUs);
        if (desired >= stats_.leadUs)
            stats_.leadUs = desired;
        else
            stats_.leadUs -= (stats_.leadUs - desired + 127) / 128;
        stats_.leadPeakUs = std::max(stats_.leadPeakUs, stats_.leadUs);
    }
}
} // 命名空间 rt::v2 结束
