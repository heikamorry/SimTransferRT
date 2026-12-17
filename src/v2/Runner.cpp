#include "v2/Runner.h"
#include "v2/RunnerReport.h"
#include "v2/Engine.h"
#include "v2/ProducerWait.h"
#include "sources/AuroraCodec.h"
#include "sources/AuroraSource.h"
#include "sources/EpTestPattern.h"
#include "sources/EpReplayChunk.h"
#include "sources/EpWaveformData.h"
#include "core/SamplingClock.h"
#include "protocol/PacketCodec.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace rt::v2 {
namespace {
using runner_detail::SourceStats;
using runner_detail::State;
using runner_detail::TraceClock;
using runner_detail::AdaptivePlacement;
using runner_detail::Worker;

// 只接受精确的单字符 1。未设置和无效值都不会改变默认补发顺序。
bool prioritizeRetriesFromEnvironment() noexcept {
#ifdef _WIN32
    char value[2]{};
    return GetEnvironmentVariableA("SIMTRANSFER_PRIORITIZE_RETRIES", value, sizeof(value)) == 1 &&
           value[0] == '1';
#else
    const auto *value = std::getenv("SIMTRANSFER_PRIORITIZE_RETRIES");
    return value && value[0] == '1' && !value[1];
#endif
}

struct SenderWait {
    const char *kind = nullptr;
    const char *result = nullptr;
    std::uint64_t beginUs = 0;
    std::uint64_t returnUs = 0;
};

std::uint64_t nativeThreadId() {
#ifdef _WIN32
    return GetCurrentThreadId();
#elif defined(__linux__)
    return static_cast<std::uint64_t>(syscall(SYS_gettid));
#else
    return 0;
#endif
}

TraceClock captureTraceClock() {
    TraceClock c;
    c.senderTid = nativeThreadId();
#ifdef _WIN32
    c.processId = GetCurrentProcessId();
    LARGE_INTEGER freq{};
    LARGE_INTEGER before{};
    LARGE_INTEGER after{};
    FILETIME utc{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&before);
    GetSystemTimePreciseAsFileTime(&utc);
    QueryPerformanceCounter(&after);
    c.frequency = freq.QuadPart;
    c.beforeTicks = before.QuadPart;
    c.afterTicks = after.QuadPart;
    c.utcFiletime = (static_cast<std::uint64_t>(utc.dwHighDateTime) << 32) | utc.dwLowDateTime;
#elif defined(__linux__)
    c.processId = static_cast<std::uint64_t>(getpid());
#endif
    return c;
}

// 生产者交帧、提交状态或请求停止时都能唤醒发送线程。即使通知恰好先于等待也要保留，
// 只有发送线程消费该信号。
class SenderWake {
  public:
    void notify(std::atomic<std::uint64_t> *issue = nullptr) {
#ifdef _WIN32
        if (issue)
            issue->store(rt::monotonicUs(), std::memory_order_relaxed);
        SetEvent(work_.get());
#else
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_ = true;
        }
        if (issue)
            issue->store(rt::monotonicUs(), std::memory_order_relaxed);
        changed_.notify_one();
#endif
    }

    void until(std::uint64_t deadline, SenderWait *trace) {
        const auto now = rt::monotonicUs();
        if (now >= deadline)
            return;
        const auto us = deadline - now;
#ifdef _WIN32
        LARGE_INTEGER interval{};
        interval.QuadPart = -static_cast<LONGLONG>(us * 10);
        if (timer_ && SetWaitableTimer(timer_.get(), &interval, 0, nullptr, nullptr, FALSE)) {
            HANDLE handles[] = {work_.get(), timer_.get()};
            if (trace) {
                trace->kind = "work_event_or_timer";
                trace->beginUs = rt::monotonicUs();
            }
            const auto result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (trace) {
                trace->returnUs = rt::monotonicUs();
                trace->result = result == WAIT_OBJECT_0       ? "work_event"
                                : result == WAIT_OBJECT_0 + 1 ? "timer"
                                                              : "wait_failed";
            }
        } else {
            if (trace) {
                trace->kind = "work_event_or_timeout";
                trace->beginUs = rt::monotonicUs();
            }
            const auto result =
                WaitForSingleObject(work_.get(), static_cast<DWORD>((us + 999) / 1000));
            if (trace) {
                trace->returnUs = rt::monotonicUs();
                trace->result = result == WAIT_OBJECT_0  ? "work_event"
                                : result == WAIT_TIMEOUT ? "timeout"
                                                         : "wait_failed";
            }
        }
#else
        std::unique_lock<std::mutex> lock(mutex_);
        if (trace) {
            trace->kind = "condition_variable";
            trace->beginUs = rt::monotonicUs();
        }
        const bool work = changed_.wait_for(lock, std::chrono::microseconds(us), [this] {
            return pending_;
        });
        if (trace) {
            trace->returnUs = rt::monotonicUs();
            trace->result = work ? "work_signal" : "timeout";
        }
        pending_ = false;
#endif
    }
#ifdef _WIN32
    SenderWake() {
        if (!work_)
            throw std::runtime_error("Cannot create sender wake event");
    }

  private:
    using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
    Handle work_{CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle};
    Handle timer_{CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS),
                  CloseHandle};
#else
  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool pending_ = false;
#endif
};

// 发送者可能在生产者调用 SetEvent 前取走帧。共享的跟踪对象让通知时刻可以稍后写入，
// 无需为打点延长邮箱锁的持有时间。
struct TraceTicket {
    FrameHandoff handoff;
    std::atomic<std::uint64_t> notifyIssueUs{0};
};

struct QueuedFrame {
    PreparedPtr frame;
    std::shared_ptr<TraceTicket> ticket;
};

struct SourceMailbox {
    std::mutex mutex;
    std::deque<QueuedFrame> queue;
    SourceStats stats;
    // 关闭详细交接跟踪时使用固定环形邮箱。先写入只读帧再发布写游标，消费者释放槽后才推进读游标。
    // 最多容纳四帧，满时丢弃新帧，与双端队列路径保持同一策略。
    std::array<PreparedPtr, 4> ring{};
    std::array<std::uint64_t, 4> enqueuedUs{};
    alignas(64) std::atomic<unsigned> write{0};
    alignas(64) std::atomic<unsigned> read{0};

    // 单生产者先写帧和可选时间戳，再用 release 发布写游标。
    // 消费者对写游标执行 acquire 后即可看到完整内容。
    unsigned push(PreparedPtr frame, bool stampEnqueue) {
        const auto w = write.load(std::memory_order_relaxed);
        const auto used = w - read.load(std::memory_order_acquire);
        if (used == ring.size())
            return 0;
        ring[w % ring.size()] = std::move(frame);
        if (stampEnqueue)
            enqueuedUs[w % ring.size()] = rt::monotonicUs();
        write.store(w + 1, std::memory_order_release);
        return used + 1;
    }

    // 消费者先移动帧，再用 release 归还槽位。生产者对读游标执行 acquire 后才可覆盖已经腾出的空间。
    template <class Allow>
    PreparedPtr popIf(Allow &&allow, std::uint64_t *publishedUs = nullptr) {
        const auto r = read.load(std::memory_order_relaxed);
        if (r == write.load(std::memory_order_acquire))
            return {};
        // No cache lookup for an empty mailbox. Never release the slot on backpressure.
        if (!allow())
            return {};
        auto frame = std::move(ring[r % ring.size()]);
        if (publishedUs)
            *publishedUs = enqueuedUs[r % ring.size()];
        read.store(r + 1, std::memory_order_release);
        return frame;
    }

    bool empty(bool ringPath) {
        if (ringPath)
            return read.load(std::memory_order_relaxed) == write.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(mutex);
        return queue.empty();
    }

    std::atomic<std::uint64_t> nextSample{0};
    std::atomic<bool> done{false};
};

Bytes readFile(const std::string &path, std::size_t max) {
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!f)
        throw std::runtime_error("Cannot open replay file: " + path);
    const auto n = f.tellg();
    if (n <= 0 || static_cast<std::uint64_t>(n) > max)
        throw std::runtime_error("Replay payload size outside allowed range");
    Bytes b(static_cast<std::size_t>(n));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char *>(b.data()), static_cast<std::streamsize>(b.size())))
        throw std::runtime_error("Cannot read complete replay payload");
    return b;
}

// Floor(ticks * rate / frequency) without overflowing on very long requested runs.
std::uint64_t scheduledSamples(std::uint64_t ticks, unsigned frequency, unsigned rate) {
    const auto whole = ticks / frequency;
    const auto tail = (ticks % frequency) * rate / frequency;
    if (whole > (ep::OpenEndedSamples - tail) / rate)
        return ep::OpenEndedSamples;
    return whole * rate + tail;
}

// File replay and simulation share the same sample clock, chunk format and monotonic sample index.
class TimedEpSource {
  public:
    TimedEpSource(const Config &c, std::uint64_t startUs)
        : rate_(c.epSampleRateHz()), frameRate_(std::min(rate_, c.epHz)),
          timeRemainder_(rate_ - 1), dueUs_(startUs) {
        if (!c.epReplayFile.empty()) {
            input_.open(std::filesystem::u8path(c.epReplayFile), std::ios::binary | std::ios::ate);
            if (!input_)
                throw std::runtime_error("Cannot open timed EP replay file: " + c.epReplayFile);
            const auto length = input_.tellg();
            if (length <= 0)
                throw std::runtime_error("Timed EP replay file is empty or unreadable");
            maxPayloadBytes = epPayloadBytes(c, static_cast<std::uint64_t>(length));
            total_ = static_cast<std::uint64_t>(length) / 4;
            input_.seekg(0);
        } else {
            maxPayloadBytes = epPayloadBytes(c, 0);
            total_ = ep::OpenEndedSamples;
        }
        limit_ = total_;
        if (c.durationUs) {
            const auto availableUs = c.durationUs > c.epPhaseUs ? c.durationUs - c.epPhaseUs : 0;
            limit_ = std::min(limit_, scheduledSamples(availableUs, 1000000, rate_));
        }
        if (c.frameLimit)
            limit_ = std::min(limit_, scheduledSamples(c.frameLimit, frameRate_, rate_));
        if (!input_.is_open()) {
            // A bounded simulation describes exactly the samples it will generate. A file
            // keeps its original length even if the user requests only its first few frames.
            total_ = limit_;
        }
        static std::atomic<std::uint64_t> ids{[] {
            std::random_device rng;
            return (std::uint64_t(rng()) << 32) ^ rng() ^ rt::monotonicUs();
        }()};
        do {
            stream_ = ++ids;
        } while (!stream_);
        if (!finished())
            planGroup();
    }

    bool finished() const { return first_ == limit_; }
    std::uint64_t dueUs() const { return dueUs_; }
    void retryWhenSpaceAvailable(std::uint64_t now) { dueUs_ = now + nominalUs(); }

    Bytes readDue(std::uint64_t now) {
        auto bytes = ep::makeReplayChunk(stream_, rate_, total_, first_, count_);
        auto *samples = bytes.data() + ep::ReplayHeaderBytes;
        if (input_.is_open()) {
            if (!input_.read(reinterpret_cast<char *>(samples), static_cast<std::streamsize>(count_ * 4)))
                throw std::runtime_error("Incomplete float32 EP replay data");
        } else {
            static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
            auto phase = static_cast<std::size_t>(first_ % ep::EcgTemplate.size());
            for (std::size_t i = 0; i < count_; ++i) {
                std::uint32_t bits;
                std::memcpy(&bits, &ep::EcgTemplate[phase], sizeof(bits));
                writeLe32(samples + i * 4, bits);
                if (++phase == ep::EcgTemplate.size())
                    phase = 0;
            }
        }
        first_ += count_;
        if (!finished()) {
            // Normal wake jitter keeps the original clock. After a stall resume from the last
            // unread sample, without an immediate burst of overdue packets.
            if (now > dueUs_ + nominalUs() / 2)
                dueUs_ = now;
            planGroup();
        }
        return bytes;
    }
    std::size_t maxPayloadBytes = 0;

  private:
    std::uint64_t nominalUs() const { return 1000000ULL / frameRate_; }
    void planGroup() {
        const auto quota = rate_ + sampleRemainder_;
        count_ = static_cast<std::size_t>(std::min<std::uint64_t>(limit_ - first_, quota / frameRate_));
        sampleRemainder_ = quota % frameRate_;
        const auto time = count_ * 1000000ULL + timeRemainder_;
        dueUs_ += time / rate_;
        timeRemainder_ = time % rate_;
    }
    std::ifstream input_;
    const unsigned rate_, frameRate_;
    unsigned sampleRemainder_ = 0;
    std::uint64_t timeRemainder_, dueUs_, stream_ = 0, total_ = 0, limit_ = 0, first_ = 0;
    std::size_t count_ = 0;
};
} // 匿名命名空间结束

struct Session::Impl {
    TransportFactory factory;
    rt::aurora::NdiSourceFactory ndiFactory;
    LinkObserver observe;
    SenderWake wake;
    std::thread worker;
    ProducerStop producerStop;
    const std::atomic<bool> &stopRequested = producerStop.flag();
    std::atomic<bool> abortRequested{false};
    std::atomic<bool> active{false};
    std::shared_ptr<const Bytes> ndiStatusPrefix; // 仅用 C++17 shared_ptr 的原子 load/store 访问。
    mutable std::mutex mutex;
    std::shared_ptr<const State> state = std::make_shared<const State>();
    std::mutex statusMutex;
    std::deque<std::pair<Bytes, std::uint64_t>> statuses;
    std::atomic<bool> hasStatus{false}; // 仅提示有状态待处理，负载仍由 statusMutex 保护。
    std::uint64_t acceptedStatuses = 0;
    std::uint64_t rejectedStatuses = 0;
    std::uint64_t cancelledStatuses = 0;

    Impl(TransportFactory f, rt::aurora::NdiSourceFactory n, LinkObserver linkObserver)
        : factory(std::move(f)), ndiFactory(std::move(n)), observe(std::move(linkObserver)) {}

    void publishState(std::shared_ptr<const State> next) {
        std::lock_guard<std::mutex> lock(mutex);
        state.swap(next); // 先离开临界区，再让旧快照释放其持有的资源。
    }

    void execute(Config c);
    void source(Config c, unsigned id, std::uint64_t origin, SourceMailbox &mail,
                std::size_t ndiBytes, std::size_t epBytes,
                const std::atomic<unsigned> &observedRate, AdaptivePlacement &placement,
                FixedSampleLead fixedLead);
};

// 每个启用的源在自己的线程中按计划采样、准备完整帧并交给邮箱。
// 唯一的发送线程负责跨模块选包及套接字操作。
void Session::Impl::source(Config c, unsigned id, std::uint64_t origin, SourceMailbox &mail,
                           std::size_t ndiBytes, std::size_t epBytes,
                           const std::atomic<unsigned> &observedRate, AdaptivePlacement &placement,
                           FixedSampleLead fixedLead) {
    SourceStats stats;
    stats.nextId = id == 1 ? c.initialNdiId : c.initialEpId;
    TimingHistogram interval;
    TimingHistogram deviation;
    TimingHistogram late;
    stats.producerTid = nativeThreadId();
    std::unique_ptr<rt::aurora::INdiSource> ndi;
    const auto role = id == NdiModule ? Worker::Ndi : Worker::Ep;
    auto publish = [&] {
        placement.restoreIfNeeded(role, stats.placement, !stopRequested);
        stats.intervals = interval.summary();
        stats.deviation = deviation.summary();
        stats.lateness = late.summary();
        std::lock_guard<std::mutex> lock(mail.mutex);
        mail.stats = stats;
    };
    try {
        const bool enabled = id == 1 ? c.ndiEnabled : c.epEnabled;
        if (!enabled) {
            publish();
            mail.done = true;
            wake.notify();
            return;
        }
        const auto file = id == 1 ? c.ndiReplayFile : c.epReplayFile;
        Bytes replay;
        Bytes ep;
        std::optional<TimedEpSource> timed;
        if (id == EpModule && c.epSampleRateHz()) {
            stats.kind = file.empty() ? "simulated_waveform" : "timed_replay";
            timed.emplace(c, origin + c.epPhaseUs);
        } else if (!file.empty()) {
            stats.kind = "replay";
            replay = readFile(file, id == 1 ? 16384 : rt::MaxFrameBytes);
            if (id == 1)
                rt::aurora::decodeBx(replay);
        }
        if (id == 1) {
            auto sourceFactory =
                ndiFactory
                    ? ndiFactory
                    : (!replay.empty() ? rt::aurora::replaySourceFactory(replay, c.ndiHz)
                                       : rt::aurora::simulationSourceFactory(c.ndiTools, c.ndiHz));
            ndi = sourceFactory();
            if (!ndi)
                throw std::runtime_error("NDI factory returned no data source");
            stats.kind = ndi->kind();
            ndi->start(stopRequested);
            stats.actualDeviceHz = stats.kind == "device" ? ndi->actualHz() : 0;
            stats.counterHz = ndi->counterHz();
        }
        if (id == EpModule && file.empty() && !timed) {
            ep.resize(c.epBytes);
            for (std::size_t j = 0; j < ep.size(); ++j)
                ep[j] = simulatedEpByte(j);
        }
        std::size_t payload = timed ? timed->maxPayloadBytes :
            (file.empty() ? (id == 1 ? 11 + 42 * c.ndiTools : ep.size()) : replay.size());
        if (id == NdiModule && c.ndiStatusEnabled)
            payload = ndiPayloadBytes(payload, c.initialNdiStatus);
        stats.payloadBytes = payload;
        // c、epBytes 在本生产线程内不变。缓存键必须来自实际预检的同一次读数。
        auto checkedRate = observedRate.load();
        auto checkedBytes = payload;
        const auto check = preflight(c, id == 1 ? payload : ndiBytes, id == 2 ? payload : epBytes,
                                     checkedRate);
        stats.capacityChecks = 1;
        if (!check.feasible && !c.allowOversubscribed)
            throw std::runtime_error(check.reason);
        std::optional<StaticEpPayload> epTemplate;
        if (id == EpModule && !timed)
            epTemplate.emplace(replay.empty() ? std::move(ep) : std::move(replay));
        const auto hz = id == 1 ? c.ndiHz : (timed ? std::min(c.epHz, c.epSampleRateHz()) : c.epHz);
        const auto phase = id == 1 ? c.ndiPhaseUs : c.epPhaseUs;
        if (placement.monitoring())
            stats.timing.enable();
        const auto nominal = static_cast<std::uint64_t>(std::llround(1000000.0 / hz));
        stats.placement = placement.place(role);
        const auto requested = id == NdiModule ? fixedLead.ndiUs : fixedLead.epUs;
        const bool useConfig = c.sampleLeadCapExplicit || c.sampleLeadCapUs != 2000;
        ProducerWait sampleWait(producerStop, stats.wait, hz, ProducerWait::Timer::Automatic,
                                c.sampleLeadCapUs, useConfig ? 0u : requested,
                                !useConfig && !requested && !fixedLead.invalid);
        if (fixedLead.invalid)
            stats.wait.leadMode = "invalid_request";
        else if (useConfig && requested) {
            stats.wait.requestedFixedUs = requested;
            stats.wait.leadMode = "explicit_cap";
        }
        const bool ringPath = c.mailboxFastPath && !c.handoffTrace;
        std::uint64_t slot = 0;
        std::uint64_t previous = 0;
        std::uint64_t nextStatsUs = 0;
        // 从共同起点、相位和频率推导下一时隙。若构帧已经跨过数个时隙，将错过的次数计入 skipped，
        // 避免生产线程突发追赶。
        auto advance = [&](std::uint64_t now, PreparedPtr p = {}) {
            auto next = slot + 1;
            const auto latest = (now - origin - phase) * hz / 1000000ULL + 1;
            if (!timed && latest > next) {
                stats.skipped += latest - next;
                next = latest;
            }
            slot = next;
            const auto nextDue = timed ? (timed->finished() ? 0 : timed->dueUs()) :
                                        origin + phase + (slot * 1000000ULL) / hz;
            if (ringPath) {
                if (p) {
                    const auto depth = mail.push(std::move(p), c.fragmentTrace && id == 1);
                    if (!depth)
                        ++stats.queueDrops;
                    stats.queueHighWater = std::max<std::uint64_t>(stats.queueHighWater, depth);
                }
                // 读到下一采样点时，本帧必须已可见，避免发送端把正在入队的帧误判为空闲。
                mail.nextSample.store(nextDue, std::memory_order_release);
                wake.notify();
            } else {
                auto ticket = c.handoffTrace && p ? std::make_shared<TraceTicket>() : nullptr;
                {
                    std::lock_guard<std::mutex> lock(mail.mutex);
                    if (p) {
                        if (mail.queue.size() == 4) {
                            ++stats.queueDrops;
                            ticket.reset();
                        } else {
                            mail.queue.push_back({std::move(p), ticket});
                            if (ticket)
                                ticket->handoff.enqueuedUs = rt::monotonicUs();
                        }
                    }
                    stats.queueHighWater =
                        std::max<std::uint64_t>(stats.queueHighWater, mail.queue.size());
                    mail.nextSample = nextDue;
                }
                wake.notify(ticket ? &ticket->notifyIssueUs : nullptr);
            }
            // 先让发送线程可见新帧，再发布采样分布。每个时隙都计入测量，退出时总会发布最后一份源统计。
            if (now >= nextStatsUs) {
                publish();
                nextStatsUs = now + 100000;
            }
            // 先交付本帧并唤醒发送端。不能侵占下一帧的提前唤醒区间或在收尾时切换。
            if (placement.pending(role) && !stopRequested && !stats.skipped && !stats.queueDrops &&
                nextDue > stats.wait.leadUs && (!c.durationUs || nextDue < origin + c.durationUs) &&
                (!c.frameLimit || stats.sampled < c.frameLimit))
                placement.switchIfSafe(role, stats.placement, nextDue - stats.wait.leadUs);
        };
        while (!stopRequested.load(std::memory_order_acquire)) {
            if (timed && timed->finished())
                break;
            const auto planned = timed ? timed->dueUs() : origin + phase + (slot * 1000000ULL) / hz;
            mail.nextSample = planned;
            if (!timed && c.durationUs && planned >= origin + c.durationUs)
                break;
            if (c.frameLimit && stats.sampled >= c.frameLimit)
                break;
            std::uint64_t now = 0;
            const auto entryCpu = stats.timing.counts.empty() ? 0 : runner_detail::processorIndex();
            if (!sampleWait.until(planned, now))
                break;
            if (!timed && c.durationUs && now >= origin + c.durationUs) {
                const auto total =
                    (c.durationUs > phase ? ((c.durationUs - phase) * hz + 999999) / 1000000 : 0);
                if (total > slot)
                    stats.skipped += total - slot;
                break;
            }
            if (timed) {
                // Only this producer adds to its mailbox. Once space is available it remains
                // available for this chunk, so a full mailbox never consumes recording samples.
                bool full;
                if (ringPath)
                    full = mail.write.load() - mail.read.load() == mail.ring.size();
                else {
                    std::lock_guard<std::mutex> lock(mail.mutex);
                    full = mail.queue.size() == 4;
                }
                if (full) {
                    ++stats.mailboxDeferrals;
                    timed->retryWhenSpaceAvailable(now);
                    continue;
                }
            }
            // 这里的 sampled 取自等待器的实际返回时刻，接下来才调用 ndi->read。
            // 它衡量主机生产线程何时开始本轮采样。
            const auto sampled = now;
            if (!stats.timing.counts.empty())
                stats.timing.record(runner_detail::processorIndex(), planned,
                                    sampled > planned ? sampled - planned : 0, entryCpu,
                                    sampleWait.finalWaitUs(), sampleWait.usedLeadUs());
            ++stats.sampled;
            if (!stats.firstSampleUs)
                stats.firstSampleUs = sampled;
            stats.lastSampleUs = sampled;
            late.add(sampled > planned ? sampled - planned : 0, 999);
            stats.delays.record(planned, sampleWait.enteredUs(), sampleWait.finalWaitUs(), sampled);
            if (previous) {
                const auto gap = sampled - previous;
                interval.add(gap);
                deviation.add(gap > nominal ? gap - nominal : nominal - gap, 999);
            }
            previous = sampled;
            Frame frame;
            frame.moduleId = static_cast<std::uint8_t>(id);
            frame.timestampUs = sampled;
            if (timed)
                frame.bytes = timed->readDue(sampled);
            std::uint64_t observedCounter = 0;
            if (id == 1) {
                const auto prefix = c.ndiStatusEnabled
                    ? std::atomic_load_explicit(&ndiStatusPrefix, std::memory_order_acquire)
                    : nullptr;
                auto observation = ndi->read(rt::monotonicUs, stopRequested);
                frame.bytes = std::move(observation.bytes);
                if (observation.newSourceFrame)
                    ++stats.newSourceFrames;
                else
                    ++stats.duplicateSource;
                if (observation.semanticChange)
                    ++stats.semanticChanges;
                // 遍历工具填写 observedCounter 时先取第一项展开后的计数，再检查其余工具是否一致。
                // 没有观测时保留零值。
                bool firstCounter = true;
                bool mixed = false;
                for (const auto &tool : observation.toolTimes) {
                    stats.sourceCounterGaps += tool.counter.missingSamples;
                    stats.sourceCounterResets += tool.counter.reset ? 1 : 0;
                    if (firstCounter) {
                        observedCounter = tool.counter.unwrapped;
                        firstCounter = false;
                    } else
                        mixed = mixed || observedCounter != tool.counter.unwrapped;
                }
                if (mixed)
                    ++stats.mixedCounterFrames;
                stats.commonClockMapped = observation.sourceTime.has_value();
                if (observation.sourceTime)
                    stats.clockErrorBoundUs =
                        std::max(stats.clockErrorBoundUs, observation.sourceTime->errorBoundUs);
                // 真实设备帧须有经校验的时钟映射才可带源时间上线。即使计数没变，
                // 只要工具状态发生语义变化也应继续处理。
                if (stats.kind == "device") {
                    if (!observation.sourceTime) {
                        ++stats.unmappedSourceFrames;
                        advance(rt::monotonicUs());
                        continue;
                    }
                    frame.timestampUs = observation.sourceTime->timestampUs;
                    if (!observation.newSourceFrame && !observation.semanticChange) {
                        advance(rt::monotonicUs());
                        continue;
                    }
                }
                // 在采集线程用本次 BX 实长核对容量预算，
                // 使超出预算的设备回复在交给共享发送器之前就被发现，避免干扰 EP 和状态流。
                if (prefix)
                    frame.bytes.insert(frame.bytes.begin(), prefix->begin(), prefix->end());
                stats.payloadBytes = frame.bytes.size();
                const auto rate = observedRate.load();
                if (stats.payloadBytes != checkedBytes || rate != checkedRate) {
                    const auto budget = preflight(c, stats.payloadBytes, epBytes, rate);
                    ++stats.capacityChecks;
                    if (!budget.feasible && !c.allowOversubscribed)
                        throw std::runtime_error("NDI observed length fails capacity screening: " +
                                                 budget.reason);
                    checkedRate = rate;
                    checkedBytes = stats.payloadBytes;
                }
            }
            frame.frameId = stats.nextId++;
            // 这里 ready 传零，要求 prepareFrame 在分片完成后记录就绪时刻。
            // observedCounter 则保留来源计数用于诊断。
            auto p = epTemplate
                         ? epTemplate->sample(frame.frameId, planned, sampled)
                         : prepareFrame(std::move(frame), planned, sampled, 0, observedCounter);
            now = rt::monotonicUs();
            stats.prepareMaxUs = std::max(stats.prepareMaxUs, now - sampled);
            ++stats.built;
            stats.ledger.add(*p);
            advance(now, std::move(p));
        }
    } catch (const std::exception &e) {
        if (stopRequested)
            ++stats.cancelledAttempts;
        else {
            ++stats.errors;
            stats.error = e.what();
        }
    }
    if (ndi) {
        try {
            ndi->shutdown();
        } catch (const std::exception &e) {
            ++stats.errors;
            if (stats.error.empty())
                stats.error = e.what();
        }
    }
    try {
        publish();
    } catch (...) {
    }
    mail.nextSample = 0;
    mail.done.store(true, std::memory_order_release);
    wake.notify();
}

void Session::Impl::execute(Config c) {
    State local;
    c.prioritizeRetries = c.prioritizeRetries || prioritizeRetriesFromEnvironment();
    const auto fixedLead = resolveFixedSampleLead(c);
    AdaptivePlacement placement;
#ifdef _WIN32
    // 会话退出时，这个专用发送线程也会终止。
    local.senderPriorityRaised =
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) != FALSE;
    if (!local.senderPriorityRaised)
        local.senderPriorityError = GetLastError();
#endif
    local.config = c;
    local.customNdiSource = c.ndiEnabled && bool(ndiFactory);
    std::array<SourceMailbox, 2> sources;
    std::array<std::thread, 2> producers;
    if (c.handoffTrace || c.fragmentTrace)
        local.traceClock = captureTraceClock();
    else
        local.traceClock.senderTid = nativeThreadId();
    sources[0].stats.nextId = c.initialNdiId;
    sources[1].stats.nextId = c.initialEpId;
    local.engine.nextStatusSequence = c.initialStatusSequence;
    std::unique_ptr<Engine> engineOwner;
    std::unique_ptr<IUdpTransport>
        udp; // 该对象须一直存活到取消请求以及最终的完成通知都处理完毕。
    std::thread observer;
    std::atomic<bool> observerStop{false};
    std::atomic<unsigned> observedRate{0};
    std::mutex observationMutex;
    LinkObservation latestObservation;
    auto publish = [&](const Engine *engine) -> std::shared_ptr<const State> {
        placement.restoreIfNeeded(Worker::Sender, local.senderPlacement, !local.finished);
        {
            std::lock_guard<std::mutex> lock(observationMutex);
            if (latestObservation.observedAtUs)
                local.link = latestObservation;
        }
        // local 保存本次会话元信息，体量较大的事件向量由各次发布的快照各自持有。
        auto next = std::make_shared<State>(local);
        if (engine)
            next->engine = engine->snapshot();
        if (udp)
            next->operationStorage = udp->operationStorageStats();
        for (unsigned i = 0; i < 2; ++i) {
            std::lock_guard<std::mutex> lock(sources[i].mutex);
            next->sources[i] = sources[i].stats;
        }
        {
            std::lock_guard<std::mutex> lock(statusMutex);
            next->statusIngressAccepted = acceptedStatuses;
            next->statusIngressRejected = rejectedStatuses;
            next->statusIngressCancelled = cancelledStatuses;
            next->statusIngressPending = statuses.size();
        }
        const auto now = rt::monotonicUs();
        next->elapsedUs = local.startedUs && now > local.startedUs ? now - local.startedUs : 0;
        if (local.finished)
            placement.finish(*next);
        next->placementReport = placement.report();
        publishState(next);
        return next;
    };
    try {
        local.link = observe(c);
        latestObservation = local.link;
        observedRate = local.link.mbps;
        local.engine.effectiveMbps = effectiveMbps(c, local.link.mbps);
        auto fileBytes = [](const std::string &path) {
            std::error_code error;
            if (path.empty())
                return std::size_t(0);
            const auto size = std::filesystem::file_size(std::filesystem::u8path(path), error);
            return error ? std::size_t(0) : static_cast<std::size_t>(size);
        };
        std::size_t knownNdiBytes = fileBytes(c.ndiReplayFile);
        if (c.ndiEnabled && c.ndiStatusEnabled && knownNdiBytes)
            knownNdiBytes = ndiPayloadBytes(knownNdiBytes, c.initialNdiStatus);
        std::size_t knownEpBytes = epPayloadBytes(c, fileBytes(c.epReplayFile));
        local.capacity = preflight(c, knownNdiBytes, knownEpBytes, local.link.mbps);
        if (!local.capacity.feasible && !c.allowOversubscribed)
            throw std::runtime_error(local.capacity.reason);
        udp = factory();
        if (!udp)
            throw std::runtime_error("Transport factory returned no socket");
        StreamConfig transportConfig;
        transportConfig.targetIp = c.targetIp;
        transportConfig.bindIp = c.bindIp;
        transportConfig.targetPort = c.targetPort;
        transportConfig.commandPort = c.commandPort;
        if (c.asioPooledHandler)
            udp->setOperationStorageReuse(true);
        udp->open(transportConfig);
        local.localPort = udp->localPort();
        local.df = udp->dfEnabled();
        local.transport = udp->name();
        local.sendApi = udp->sendApi();
        local.boostVersion = udp->libraryVersion();
        local.sendBuffer = udp->sendBufferBytes();
        local.receiveBuffer = udp->receiveBufferBytes();
        local.resetError = udp->connResetError();
        local.asynchronous = local.sendApi.find("async_send_to") != std::string::npos;
        engineOwner = std::make_unique<Engine>(c, local.link.mbps);
        auto &engine = *engineOwner;
        // 此时后端、实际链路和负载已知。在确定首个采样时刻以前完成所有配置文件访问。
        local.workerCpuRequest = placement.start(local, fixedLead);
        if (placement.monitoring())
            engine.enableDispatchTiming();
        local.senderPlacement = placement.place(Worker::Sender);
        local.startedUs = rt::monotonicUs() + 50000;
        for (unsigned i = 0; i < 2; ++i)
            producers[i] = std::thread([&, i, initialNdi = knownNdiBytes,
                                        initialEp = knownEpBytes] {
                source(c, i + 1, local.startedUs, sources[i], initialNdi, initialEp, observedRate,
                       placement, fixedLead);
            });
        observer = std::thread([&] {
#ifdef _WIN32
            if (placement.monitoring())
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
            using Clock = std::chrono::steady_clock;
            auto nextObservation = Clock::now();
            while (!observerStop) {
                // 使用绝对截止点，避免把查询耗时和每次唤醒误差累加到下一秒。
                nextObservation += std::chrono::seconds(1);
                if (nextObservation <= Clock::now())
                    nextObservation = Clock::now() + std::chrono::seconds(1);
                while (!observerStop && Clock::now() < nextObservation)
                    std::this_thread::sleep_until(std::min(nextObservation, Clock::now() +
                                                           std::chrono::milliseconds(100)));
                if (observerStop)
                    break;
                // 复用低频链路观察线程，仅在短临界区内取得已发布的快照引用。
                if (placement.monitoring()) {
                    std::shared_ptr<const State> current;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        current = state;
                    }
                    placement.observe(*current);
                }
                try {
                    auto observation = observe(c);
                    if (observation.mbps)
                        observedRate = observation.mbps;
                    std::lock_guard<std::mutex> lock(observationMutex);
                    latestObservation = std::move(observation);
                } catch (const std::exception &e) {
                    std::lock_guard<std::mutex> lock(observationMutex);
                    latestObservation.reason =
                        std::string("Link observer failed; retaining last known rate: ") + e.what();
                } catch (...) {
                    std::lock_guard<std::mutex> lock(observationMutex);
                    latestObservation.reason = "Link observer failed; retaining last known rate";
                }
            }
        });
        std::uint64_t nextPublish = 0;
        std::uint64_t nextStatus = c.statusIntervalUs ? local.startedUs : UINT64_MAX;
        std::uint64_t drainStart = 0;
        constexpr std::uint64_t drainLimitUs = 2000000;
        const bool timedEp = c.epEnabled && c.epSampleRateHz();
        const bool finiteTimedEp =
            timedEp && (c.frameLimit || c.durationUs || !c.epReplayFile.empty());
        std::uint64_t epBlockedSince = 0;
        std::uint64_t lastEpAttempts = 0;
        auto stopAt = c.durationUs && !timedEp ? local.startedUs + c.durationUs + drainLimitUs : UINT64_MAX;
        bool finishing = false;
        constexpr unsigned maxDispatchesPerPoll = 8;
        std::uint64_t lastServiceUs = 0;
        unsigned dispatchesSinceService = 0;
        auto nextService = [&](std::uint64_t packetDue) {
            return lastServiceUs + (packetDue == UINT64_MAX ? 500u : 100u);
        };
        const bool ringPath = c.mailboxFastPath && !c.handoffTrace;
        // 发送器空闲时可在公布的 NDI 采样点附近短查邮箱。最高采样频率下，
        // 采样前后的检查窗口分别限制为周期的 1/32 和 1/64。
        const auto ndiLeadUs = std::min(c.ndiHandoffGuardUs, 1000000u / c.ndiHz / 32);
        const auto ndiTailUs = ndiLeadUs / 2;
        std::uint64_t lastGuardSlot = 0;
        SenderWait lastWait;
        while (!abortRequested.load(std::memory_order_acquire)) {
            auto now = rt::monotonicUs();
            if (!finishing && stopRequested.load(std::memory_order_acquire)) {
                finishing = true;
                nextStatus = UINT64_MAX;
                stopAt = std::min(stopAt, now + drainLimitUs);
            }
            bool sizeChanged = false;
            for (unsigned i = 0; i < 2; ++i) {
                PreparedPtr p;
                std::shared_ptr<TraceTicket> ticket;
                std::uint64_t publishedUs = 0;
                std::uint64_t ndiDequeuedUs = 0;
                std::uint64_t nextSample = 0;
                // 定时 EP 已为这些采样点分配连续下标。引擎满时让帧留在邮箱，
                // 邮箱满后生产者会推迟读取下一组采样点。
                const auto allowed = [&] {
                    if (i + 1 != EpModule || !timedEp)
                        return true;
                    ++local.epAdmissionChecks;
                    const bool ok = engine.canSubmit(EpModule);
                    if (!ok)
                        ++local.epAdmissionBlocked;
                    return ok;
                };
                if (ringPath) {
                    p = sources[i].popIf(allowed, c.fragmentTrace && i == 0 ? &publishedUs : nullptr);
                    nextSample = sources[i].nextSample.load(std::memory_order_acquire);
                } else {
                    const bool canDequeue = allowed();
                    auto &sourceBox = sources[i];
                    std::lock_guard<std::mutex> lock(sourceBox.mutex);
                    if (!sourceBox.queue.empty()) {
                        if (c.handoffTrace) {
                            // 标记当前已经可见的所有帧，包括排在队首之后、要等后续轮次才会出队的帧。
                            const auto poll = rt::monotonicUs();
                            for (auto &queued : sourceBox.queue) {
                                auto &h = queued.ticket->handoff;
                                if (h.senderObservedUs)
                                    continue;
                                h.senderObservedUs = now >= h.enqueuedUs ? now : poll;
                                if (lastWait.returnUs && h.enqueuedUs <= lastWait.returnUs) {
                                    h.waitKind = lastWait.kind;
                                    h.waitResult = lastWait.result;
                                    h.waitBeginUs = lastWait.beginUs;
                                    h.waitReturnUs = lastWait.returnUs;
                                }
                            }
                        }
                        if (canDequeue) {
                            p = std::move(sourceBox.queue.front().frame);
                            ticket = std::move(sourceBox.queue.front().ticket);
                            sourceBox.queue.pop_front();
                            if (ticket)
                                ticket->handoff.dequeuedUs = rt::monotonicUs();
                        }
                    }
                    nextSample = sourceBox.nextSample;
                }
                if (p) {
                    if (i == 0) {
                        const auto dequeued = rt::monotonicUs();
                        ndiDequeuedUs = dequeued;
                        local.ndiReadyToDequeueMaxUs =
                            std::max(local.ndiReadyToDequeueMaxUs, dequeued - p->readyUs);
                        if (lastGuardSlot && p->plannedSampleUs == lastGuardSlot &&
                            dequeued <= lastGuardSlot + ndiTailUs)
                            ++local.ndiGuardHits;
                    }
                    auto &known = i == 0 ? knownNdiBytes : knownEpBytes;
                    if (known != p->payload->byteSize &&
                        !(i == 1 && timedEp && p->payload->byteSize < known)) {
                        known = p->payload->byteSize;
                        sizeChanged = true;
                    }
                    if (ticket) {
                        auto h = std::move(ticket->handoff);
                        h.notifyIssueUs = std::shared_ptr<const std::atomic<std::uint64_t>>(
                            ticket, &ticket->notifyIssueUs);
                        h.submittedUs = rt::monotonicUs();
                        engine.submit(std::move(p), std::move(h));
                    } else if (publishedUs) {
                        FrameHandoff handoff;
                        handoff.enqueuedUs = publishedUs;
                        handoff.dequeuedUs = ndiDequeuedUs;
                        engine.submit(std::move(p), std::move(handoff));
                    } else
                        engine.submit(std::move(p));
                }
                engine.setNextSample(static_cast<std::uint8_t>(i + 1), nextSample);
            }
            if (c.handoffTrace)
                lastWait = {};
            if (!c.mailboxFastPath || hasStatus.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(statusMutex);
                if (!statuses.empty()) {
                    auto item = std::move(statuses.front());
                    statuses.pop_front();
                    engine.submitStatus(std::move(item.first), item.second);
                }
                hasStatus.store(!statuses.empty(), std::memory_order_release);
            }
            if (c.durationUs && now >= local.startedUs + c.durationUs)
                nextStatus = UINT64_MAX;
            if (now >= nextStatus) {
                Bytes b(16);
                rt::writeLe32(b.data(), 1);
                rt::writeLe32(b.data() + 4, c.ndiEnabled ? 1 : 0);
                rt::writeLe32(b.data() + 8, c.epEnabled ? 1 : 0);
                rt::writeLe32(b.data() + 12, c.linkMbps);
                engine.submitStatus(std::move(b), now);
                nextStatus += c.statusIntervalUs;
                if (nextStatus <= now)
                    nextStatus = now + c.statusIntervalUs;
            }
            const auto currentObserved = observedRate.load();
            const auto budget = effectiveMbps(c, currentObserved);
            if (sizeChanged || budget != local.capacity.effectiveMbps) {
                local.capacity = preflight(c, knownNdiBytes, knownEpBytes, currentObserved);
                if (!local.capacity.feasible && !c.allowOversubscribed)
                    throw std::runtime_error(
                        "Current payload sizes exceed the effective link budget");
            }
            engine.setEffectiveMbps(budget, now);
            // 每轮最多发一个包。每个包边界都重新检查停止请求和生产邮箱，长 EP 帧发送期间也能接纳 NDI。
            const auto stepUs = now;
            const bool sent = engine.stepTransport(stepUs, *udp, rt::monotonicUs);
            if (sent) {
                drainStart = 0;
                ++dispatchesSinceService;
            }
            now = rt::monotonicUs();
            auto packetDue = engine.nextDueUs();
            const auto ndiSlot = ndiLeadUs && !finishing && packetDue == UINT64_MAX
                                     ? sources[0].nextSample.load(std::memory_order_acquire)
                                     : 0;
            const auto guardBegin = ndiSlot > ndiLeadUs ? ndiSlot - ndiLeadUs : 0;
            const auto guardEnd = ndiSlot + ndiTailUs;
            const bool nearNdi = ndiSlot && now >= guardBegin && now < guardEnd;
            // 优先在突发发送之间发布快照。遇到持续繁忙的流，则在正常发布期限之后最多再延后 100 毫秒。
            const bool publishDue = now >= nextPublish &&
                                    ((packetDue == UINT64_MAX && !nearNdi) ||
                                     now - nextPublish >= 100000);
            // 短暂的包间节拍等待仍属于同一突发。用调度次数和经过时间共同限制反馈延迟，
            // 并在空闲时轮询套接字。
            if (dispatchesSinceService >= maxDispatchesPerPoll || now >= nextService(packetDue) ||
                publishDue || now >= stopAt ||
                (packetDue == UINT64_MAX && dispatchesSinceService)) {
                lastServiceUs = rt::monotonicUs();
                dispatchesSinceService = 0;
                IncomingDatagram incoming;
                bool feedbackEmpty = false;
                // 每轮反馈服务有包数和耗时上限。读取错误、队列为空和来源不符分别记账，
                // 只有匹配的反馈才送入补发调度。
                for (unsigned n = 0;
                     n < 4 && !abortRequested && (!n || rt::monotonicUs() - lastServiceUs < 40);
                     ++n) {
                    ++local.feedbackPollCalls;
                    const auto outcome = udp->receiveFeedback(incoming);
                    if (outcome == ReceiveOutcome::Error) {
                        ++local.feedbackReadErrors;
                        local.lastFeedbackReadError = udp->lastError();
                        break;
                    }
                    if (outcome == ReceiveOutcome::Empty) {
                        feedbackEmpty = true;
                        ++local.feedbackEmptyPolls;
                        break;
                    }
                    if (incoming.sourceIp != c.allowedNackIp ||
                        (c.allowedNackPort && incoming.sourcePort != c.allowedNackPort))
                        engine.rejectFeedbackSource();
                    else
                        engine.feedback(incoming.bytes.data(), incoming.bytes.size(),
                                        rt::monotonicUs());
                    if (engine.nextDueUs() <= rt::monotonicUs())
                        break;
                }
                now = rt::monotonicUs();
                if (publishDue) {
                    const auto snapshot = publish(&engine);
                    nextPublish = now + 100000;
                    // 有限波形源可能因满邮箱而无法到达 EOF。按 EP 首发分片的结算进度
                    // 检查停滞，让仍在慢速发送大帧的回放继续推进。
                    const auto attempts =
                        snapshot->engine.modules[EpModule - 1].originalPlanLateness.count;
                    const bool epProgressed = attempts != lastEpAttempts;
                    // 自然结束后，只要 EP 首发仍在推进，就给已构建的最后几帧留出排空时间。
                    if (finiteTimedEp && !finishing && stopAt != UINT64_MAX && epProgressed)
                        stopAt = now + drainLimitUs;
                    if (finiteTimedEp && !finishing && !engine.canSubmit(EpModule) &&
                        !sources[EpModule - 1].empty(ringPath)) {
                        if (!epBlockedSince || epProgressed)
                            epBlockedSince = now;
                        else if (now - epBlockedSince >= drainLimitUs) {
                            local.endedReason = "ep_backpressure_timeout";
                            local.error =
                                "Timed EP input blocked with no initial fragment progress for 2 seconds";
                            break;
                        }
                    } else
                        epBlockedSince = 0;
                    lastEpAttempts = attempts;
                }
                const bool done = sources[0].done && sources[1].done &&
                                  (finishing || c.ndiEnabled || c.epEnabled ||
                                   (c.durationUs && now >= local.startedUs + c.durationUs));
                if (done) {
                    nextStatus = UINT64_MAX;
                    if (timedEp && stopAt == UINT64_MAX)
                        stopAt = now + drainLimitUs;
                }
                if (done && engine.nextDueUs() == UINT64_MAX && !udp->inFlight() &&
                    !hasStatus.load(std::memory_order_acquire)) {
                    bool empty = true;
                    for (auto &box : sources)
                        empty = empty && box.empty(ringPath);
                    // 源线程结束且已接纳工作排空后，再保留 100 毫秒反馈宽限期，
                    // 以便接收端发回最后的缺片请求。
                    if (empty) {
                        if (!drainStart)
                            drainStart = now;
                        if (now - drainStart >= 100000) {
                            local.endedReason = finishing
                                                    ? "user_finish_drained"
                                                    : "sources_finished_and_retry_grace_elapsed";
                            break;
                        }
                    }
                }
                if (now >= stopAt) {
                    local.endedReason = "drain_timeout";
                    local.error = "Timed out draining accepted work and receiver feedback";
                    break;
                }
                packetDue = engine.nextDueUs(); // 处理刚收到的反馈后，补发队列里可能已经出现新工作。
                // 只在轮询完反馈且所有发送工作已排空时处理请求，不在分片间隙换核。
                if (placement.pending(Worker::Sender) && feedbackEmpty && !sent && !finishing &&
                    !done && !stopRequested && !abortRequested && !hasStatus && !udp->inFlight() &&
                    packetDue == UINT64_MAX) {
                    const auto ndiNext = sources[0].nextSample.load(std::memory_order_acquire);
                    const auto epNext = sources[1].nextSample.load(std::memory_order_acquire);
                    const auto deadline =
                        std::min({nextStatus, stopAt,
                                  c.ndiEnabled ? (ndiNext > ndiLeadUs ? ndiNext - ndiLeadUs : 0)
                                               : UINT64_MAX,
                                  c.epEnabled ? epNext : UINT64_MAX});
                    if (sources[0].empty(ringPath) && sources[1].empty(ringPath) &&
                        ndiNext == sources[0].nextSample.load(std::memory_order_acquire) &&
                        epNext == sources[1].nextSample.load(std::memory_order_acquire) &&
                        nextService(packetDue) > rt::monotonicUs() + 200 &&
                        placement.switchIfSafe(Worker::Sender, local.senderPlacement, deadline))
                        continue; // 重新读取队列和所有时限，不沿用切换前的时钟。
                }
            }
            // step 读钟之后节拍可能刚好到期。只有在已到期仍未取得发送机会时，才采用保护性的重试间隔。
            if (packetDue <= now && (sent || packetDue > stepUs))
                continue;
            // 在下个包发送机会重新检查生产队列。短的线上间隔继续按节拍等待。
            // 没有待发包时则等待唤醒信号或下次空闲反馈轮询。
            auto due = packetDue <= now ? now + 20 : packetDue;
            const auto publishWake = now < nextPublish ? nextPublish : nextPublish + 100000;
            due = std::min({due, nextStatus, publishWake, nextService(packetDue), stopAt});
            if (packetDue == UINT64_MAX && ndiSlot && now < guardBegin)
                due = std::min(due, guardBegin);
            if (packetDue == UINT64_MAX && ndiSlot && now >= guardBegin && now < guardEnd) {
                // 每次只做短检查，即使 NDI 采集卡住，也给 EP、状态、反馈以及停止请求保留运行机会。
                if (lastGuardSlot != ndiSlot) {
                    lastGuardSlot = ndiSlot;
                    ++local.ndiGuardWindows;
                }
                const auto begin = rt::monotonicUs();
                rt::waitBrieflyUntil(std::min({due, now + 25, guardEnd}));
                const auto end = rt::monotonicUs();
                local.ndiGuardWaitWallUs += end - begin;
                if (c.handoffTrace)
                    lastWait = {"ndi_handoff_guard", "guard_return", begin, end};
            } else if (packetDue != UINT64_MAX && due <= now + 180) {
                if (c.handoffTrace) {
                    lastWait.kind = "brief_pacing";
                    lastWait.beginUs = rt::monotonicUs();
                }
                rt::waitBrieflyUntil(due);
                if (c.handoffTrace) {
                    lastWait.returnUs = rt::monotonicUs();
                    lastWait.result = "pacing_return";
                }
            } else
                wake.until(due, c.handoffTrace ? &lastWait : nullptr);
        }
        if (local.endedReason.empty())
            local.endedReason = "user_stop";
    } catch (const std::exception &e) {
        local.error = e.what();
        local.endedReason = "local_failure";
    } catch (...) {
        local.error = "Unknown worker error";
        local.endedReason = "local_failure";
    }
    // 先停止并回收生产者，再停止链路观察、清理邮箱和取消在途发送，最后发布结束原因和各类未完成计数。
    producerStop.request();
    for (auto &t : producers)
        if (t.joinable())
            t.join();
    observerStop = true;
    if (observer.joinable())
        observer.join();
    for (auto &sourceBox : sources) {
        std::lock_guard<std::mutex> lock(sourceBox.mutex);
        sourceBox.stats.queueDrops += sourceBox.queue.size();
        sourceBox.queue.clear();
        // 工作线程已退出，清空剩余槽位不再受引擎接纳条件限制。
        while (sourceBox.popIf([] { return true; }))
            ++sourceBox.stats.queueDrops;
    }
    {
        std::lock_guard<std::mutex> lock(statusMutex);
        cancelledStatuses += statuses.size();
        statuses.clear();
    }
    if (udp)
        udp->cancelOutstanding();
    if (engineOwner)
        engineOwner->stop();
    if (local.feedbackReadErrors && local.error.empty())
        local.error = "UDP feedback read error: " + local.lastFeedbackReadError;
    local.finished = true;
    local.endedUs = rt::monotonicUs();
    // 工作线程边界必须吸收异常并完成活动标志的更新，否则异常逃逸会终止进程，
    // 调用者却仍可能看到 busy 为真。
    try {
        publish(engineOwner.get());
    } catch (const std::exception &e) {
        if (local.error.empty())
            local.error = std::string("publish failed: ") + e.what();
    } catch (...) {
        if (local.error.empty())
            local.error = "publish failed";
    }
    active.store(false, std::memory_order_release);
}

Session::Session(TransportFactory f, rt::aurora::NdiSourceFactory n, LinkObserver observer)
    : p_(std::make_unique<Impl>(std::move(f), std::move(n), std::move(observer))) {}

Session::~Session() {
    stop();
    if (p_->worker.joinable())
        p_->worker.join();
}

void Session::setTransportFactory(TransportFactory factory) {
    if (busy())
        throw std::logic_error("Cannot switch transport during a V2 session");
    if (!factory)
        throw std::invalid_argument("Missing V2 transport factory");
    if (p_->worker.joinable())
        p_->worker.join();
    p_->factory = std::move(factory);
}

// 开始新会话前先回收旧线程，发布初始快照并清空上次状态队列。若创建线程失败，
// 恢复活动标志后把错误返回调用者。
void Session::start(const Config &config) {
    if (busy())
        throw std::runtime_error("V2 session is already active or stopping");
    if (p_->worker.joinable())
        p_->worker.join();
    validateConfig(config);
    if (config.ndiEnabled && config.ndiStatusEnabled)
        setNdiStatus(config.initialNdiStatus);
    auto c = config;
    if (c.runId.empty())
        c.runId = "v2-" + std::to_string(rt::monotonicUs());
    auto initial = std::make_shared<State>();
    initial->config = c;
    initial->capacity = preflight(c);
    initial->sources[0].nextId = c.initialNdiId;
    initial->sources[1].nextId = c.initialEpId;
    initial->engine.nextStatusSequence = c.initialStatusSequence;
    initial->engine.effectiveMbps = effectiveMbps(c);
    p_->publishState(std::move(initial));
    {
        std::lock_guard<std::mutex> lock(p_->statusMutex);
        p_->statuses.clear();
        p_->hasStatus = false;
        p_->acceptedStatuses = 0;
        p_->rejectedStatuses = 0;
        p_->cancelledStatuses = 0;
    }
    p_->abortRequested = false;
    p_->producerStop.reset();
    p_->active = true;
    try {
        p_->worker = std::thread([this, c] {
            p_->execute(c);
        });
    } catch (...) {
        p_->active = false;
        throw;
    }
}

void Session::setNdiStatus(const NdiFrameStatus &status) {
    auto prefix = std::make_shared<const Bytes>(encodeNdiStatusPrefix(status));
    std::atomic_store_explicit(&p_->ndiStatusPrefix, std::move(prefix), std::memory_order_release);
}

void Session::finish() noexcept {
    p_->producerStop.request();
    p_->wake.notify();
}

void Session::stop() noexcept {
    p_->abortRequested.store(true, std::memory_order_release);
    finish();
}

bool Session::busy() const noexcept {
    return p_->active.load(std::memory_order_acquire);
}

bool Session::epHandoffExceeded(std::uint64_t thresholdUs) const {
    std::lock_guard<std::mutex> lock(p_->mutex);
    const auto &state = *p_->state;
    const auto &ep = state.engine.modules[EpModule - 1].readyToFirst;
    return state.config.handoffTrace && ep.count && ep.maxUs > thresholdUs;
}

bool Session::epFragmentSpanReached(std::uint64_t thresholdUs) const {
    std::lock_guard<std::mutex> lock(p_->mutex);
    const auto &state = *p_->state;
    const auto &ep = state.engine.worstFragmentSpan[EpModule - 1];
    return state.config.fragmentTrace && ep && ep->spanUs() >= thresholdUs;
}

// 在互斥保护下取得已发布状态的共享引用，离开临界区后才做 JSON 序列化，让发送线程可以继续发布后续快照。
RunResult Session::snapshot() const {
    std::shared_ptr<const State> latest;
    {
        std::lock_guard<std::mutex> lock(p_->mutex);
        latest = p_->state;
    }
    const State &s = *latest;
    RunResult r;
    r.reportJson = runner_detail::report(s);
    r.error = s.error;
    r.nextNdiId = s.sources[0].nextId;
    r.nextEpId = s.sources[1].nextId;
    r.nextStatusSequence = s.engine.nextStatusSequence;
    r.success = s.finished && s.error.empty() && s.engine.statusSendErrors == 0;
    for (unsigned i = 0; i < 2; ++i)
        r.success = r.success && !s.sources[i].errors && !s.engine.modules[i].sendErrors;
    return r;
}

RunResult Session::wait() {
    if (p_->worker.joinable())
        p_->worker.join();
    return snapshot();
}

bool Session::postStatus(const Bytes &b, std::uint64_t when) {
    if (!busy() || p_->stopRequested || b.size() > 1444)
        return false;
    if (!when)
        when = rt::monotonicUs();
    {
        std::lock_guard<std::mutex> lock(p_->statusMutex);
        if (p_->stopRequested || p_->statuses.size() >= 64) {
            ++p_->rejectedStatuses;
            return false;
        }
        p_->statuses.emplace_back(b, when);
        ++p_->acceptedStatuses;
        p_->hasStatus.store(true, std::memory_order_release);
    }
    p_->wake.notify();
    return true;
}

namespace {
void publishTrigger(const std::filesystem::path &destination, const std::string &json) {
    // 监视器以目标文件出现为报告完成的信号。先在同卷、目标专用的临时目录写完整文档，再发布到最终路径。
    auto staging = destination;
    staging += ".writing";
    if (!std::filesystem::create_directory(staging))
        throw std::runtime_error("trigger report staging directory already exists: " +
                                 staging.u8string());
    const auto temp = staging / "report.json";
    std::error_code ec;
    try {
        std::ofstream out(temp, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out << json << '\n';
        out.close();
        if (std::filesystem::exists(destination))
            throw std::runtime_error("trigger report already exists: " + destination.u8string());
        std::filesystem::rename(temp, destination);
    } catch (...) {
        std::filesystem::remove(temp, ec);
        std::filesystem::remove(staging, ec);
        throw;
    }
    std::filesystem::remove(staging, ec);
}
} // 匿名命名空间结束

RunResult run(const Config &c, const Session::TransportFactory &factory,
              const std::function<bool()> &cancelled, const std::string &handoffTriggerReport,
              const std::string &fragmentTriggerReport) {
    const auto handoffPath = std::filesystem::u8path(handoffTriggerReport);
    const auto fragmentPath = std::filesystem::u8path(fragmentTriggerReport);
    bool handoffArmed = !handoffPath.empty();
    bool fragmentArmed = !fragmentPath.empty();
    if (handoffArmed && (!c.handoffTrace || std::filesystem::exists(handoffPath)))
        throw std::invalid_argument("handoff trigger requires tracing and a new report path");
    if (fragmentArmed && (!c.fragmentTrace || std::filesystem::exists(fragmentPath)))
        throw std::invalid_argument("fragment trigger requires tracing and a new report path");
    if (handoffArmed && fragmentArmed) {
        const auto first =
            std::filesystem::weakly_canonical(std::filesystem::absolute(handoffPath));
        const auto second =
            std::filesystem::weakly_canonical(std::filesystem::absolute(fragmentPath));
#ifdef _WIN32
        const bool same =
            CompareStringOrdinal(first.c_str(), -1, second.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
        const bool same = first == second;
#endif
        if (same)
            throw std::invalid_argument(
                "handoff and fragment triggers require distinct report paths");
    }
    Session session(factory);
    session.start(c);
    unsigned polls = 0;
    auto captureIfDue = [&] {
        const bool handoff = handoffArmed && session.epHandoffExceeded(6999);
        const bool fragments = fragmentArmed && session.epFragmentSpanReached(18000);
        if (!handoff && !fragments)
            return;
        const auto json = session.snapshot().reportJson;
        if (handoff) {
            publishTrigger(handoffPath, json);
            handoffArmed = false;
        }
        if (fragments) {
            publishTrigger(fragmentPath, json);
            fragmentArmed = false;
        }
    };
    while (session.busy()) {
        if (cancelled && cancelled())
            session.stop();
        if ((handoffArmed || fragmentArmed) && ++polls == 10) {
            polls = 0;
            captureIfDue();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    captureIfDue();
    return session.wait();
}
} // 命名空间 rt::v2 结束
