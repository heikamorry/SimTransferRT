#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string_view>

namespace rt::v2 {
struct Config;
// 一次性读取两路，避免在不同的会话中误用半组配置。
struct FixedSampleLead {
    unsigned ndiUs = 0;
    unsigned epUs = 0;
    bool invalid = false;
};
FixedSampleLead parseFixedSampleLead(std::string_view text) noexcept;
FixedSampleLead fixedSampleLeadFromEnvironment() noexcept;
FixedSampleLead resolveFixedSampleLead(const Config &) noexcept;

// 两个生产线程共用一个持续有效的停止信号。必须等两者都退出并 join 后再重置，防止其中一个错过停止请求。
class ProducerStop {
  public:
    ProducerStop();
    ~ProducerStop();

    const std::atomic<bool> &flag() const {
        return stopped_;
    }

    void request() noexcept;
    void reset();

  private:
    friend class ProducerWait;
    bool waitUntil(std::uint64_t targetUs);
    std::atomic<bool> stopped_{false};
    std::mutex mutex_;
    std::condition_variable changed_;
#ifdef _WIN32
    void *event_ = nullptr;
#endif
};

struct ProducerWaitStats {
    const char *backend = "inactive";
    const char *leadMode = "inactive";
    unsigned requestedFixedUs = 0;
    // 每格 50 us，最后一格包含所有 >= 3200 us 的晚唤醒。只数定时等待的成功返回。
    static constexpr unsigned WakeBinUs = 50;
    std::array<std::uint64_t, 65> wakeOvershootBins{};
    std::uint64_t timedWaitSlots = 0;
    std::uint64_t fallbacks = 0;
    std::uint64_t earlyReturns = 0;
    std::uint64_t returnsPastSlot = 0;
    std::uint64_t spinOnly = 0;
    std::uint64_t alreadyDue = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t spinWallUs = 0;
    std::uint64_t overshootMaxUs = 0;
    std::uint64_t overshootGe1ms = 0;
    std::uint64_t worstSlotUs = 0;
    std::uint64_t worstTargetUs = 0;
    std::uint64_t worstReturnUs = 0;
    std::uint64_t leadUs = 80;
    std::uint64_t leadFloorUs = 0;
    std::uint64_t leadCapUs = 0;
    std::uint64_t leadInitialUs = 0;
    std::uint64_t leadPeakUs = 0;
    std::uint64_t leadIncreases = 0;
    std::uint64_t leadDecreases = 0;
    std::uint64_t leadPressure = 0;
    bool priorityRaised = false;
    unsigned priorityError = 0;
};

// 每个采样线程独享。只接受定时等待成功返回相对目标的超时量。
class AdaptiveLead {
  public:
    static constexpr unsigned BaseUs = 2000, MaxUs = 2500, StepUs = 50, Window = 256;
    void observe(ProducerWaitStats &, std::uint64_t overshootUs) noexcept;

  private:
    unsigned samples_ = 0, pressure_ = 0, quiet_ = 0;
};

class ProducerWait {
  public:
    enum class Timer {
        Automatic,
        ConditionVariable
    };
    ProducerWait(ProducerStop &, ProducerWaitStats &, unsigned hz, Timer = Timer::Automatic,
                 unsigned leadCapUs = 2000, unsigned fixedLeadUs = 0, bool adaptive = false);
    ~ProducerWait();
    ProducerWait(const ProducerWait &) = delete;
    ProducerWait &operator=(const ProducerWait &) = delete;
    // 返回成功时 sampledUs 写入实际观测到的主机时刻，等于或稍晚于最初设定的采样时隙。
    bool until(std::uint64_t slotUs, std::uint64_t &sampledUs);
    // 只在 until 成功后读取。未做定时等待时，末段起点就是进入等待的时刻。
    std::uint64_t enteredUs() const noexcept { return enteredUs_; }
    std::uint64_t finalWaitUs() const noexcept { return finalWaitUs_; }
    // 本帧设定定时目标使用的余量。统计中的 leadUs 可能已经为下一帧调整过。
    std::uint64_t usedLeadUs() const noexcept { return usedLeadUs_; }
    bool timedWait() const noexcept { return timedWait_; }

  private:
    bool sleepUntil(std::uint64_t targetUs);
    void recordWake(std::uint64_t slotUs, std::uint64_t targetUs, std::uint64_t returnedUs) noexcept;
    ProducerStop &stop_;
    ProducerWaitStats &stats_;
    const bool adaptive_;
    AdaptiveLead controller_;
    std::uint64_t enteredUs_ = 0;
    std::uint64_t finalWaitUs_ = 0;
    std::uint64_t usedLeadUs_ = 0;
    bool timedWait_ = false;
#ifdef _WIN32
    void *timer_ = nullptr;
    int previousPriority_ = 0;
#endif
};
} // 命名空间 rt::v2 结束
