#include "v2/AdaptivePlacement.h"
#include "v2/CpuAdvisor.h"
#include "v2/RunnerReport.h"
#include "v2/WindowsCpuMonitor.h"
#include "core/SamplingClock.h"
#include <algorithm>
#include <string_view>
#ifdef _WIN32
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <locale>
#endif

namespace rt::v2::runner_detail {
#ifdef _WIN32
namespace {
const char *roleName(unsigned bit) {
    return bit == 1 ? "ndi" : bit == 2 ? "ep" : bit == 4 ? "sender" : "";
}

TimingInputs inputs(const State &s) {
    return {&s.sources[0].timing, &s.sources[1].timing, &s.engine.senderTiming};
}

TimingQuality quality(const State &s) {
    TimingQuality q;
    q.gapCount = s.engine.globalPacketGapDeviation.count;
    q.gapBad = s.engine.globalGapViolations;
    for (unsigned i = 0; i < 2; ++i) {
        const auto &source = s.sources[i];
        const auto &module = s.engine.modules[i];
        q.sampleCount += source.deviation.count;
        q.sampleBad += source.deviation.overLimit;
        q.roles[i] = {source.lateness.count, source.lateness.overLimit};
        q.lost = q.lost || source.skipped || source.queueDrops || source.errors ||
                 module.ingressRejectedFrames || module.deadlineMisses ||
                 module.initialIncomplete || module.sendErrors;
    }
    q.roles[2] = {s.engine.senderTiming.total, s.engine.senderTiming.incidents};
    return q;
}

TimingQuality difference(TimingQuality end, const TimingQuality &begin) {
    if (end.sampleCount < begin.sampleCount || end.sampleBad < begin.sampleBad ||
        end.gapCount < begin.gapCount || end.gapBad < begin.gapBad)
        return {};
    for (unsigned i = 0; i < end.roles.size(); ++i) {
        if (end.roles[i].count < begin.roles[i].count || end.roles[i].bad < begin.roles[i].bad)
            return {};
        end.roles[i].count -= begin.roles[i].count;
        end.roles[i].bad -= begin.roles[i].bad;
    }
    end.sampleCount -= begin.sampleCount;
    end.sampleBad -= begin.sampleBad;
    end.gapCount -= begin.gapCount;
    end.gapBad -= begin.gapBad;
    return end;
}

std::uint64_t feedback(const State &s) {
    return s.engine.modules[0].nacks + s.engine.modules[1].nacks + s.engine.statusAccepted;
}

TimingQuality combined(TimingQuality a, TimingQuality b) {
    TimingQuality result{a.sampleCount + b.sampleCount, a.sampleBad + b.sampleBad,
                         a.gapCount + b.gapCount, a.gapBad + b.gapBad, a.lost || b.lost};
    for (unsigned i = 0; i < result.roles.size(); ++i)
        result.roles[i] = {a.roles[i].count + b.roles[i].count, a.roles[i].bad + b.roles[i].bad};
    return result;
}

// 按实际间隔数折算，四舍五入到事件数，防止把两次发布边界的细小分母差当作收益。
bool beneficial(const TimingQuality &trial, const TimingQuality &baseline, unsigned role) {
    if (!trial.usable() || !baseline.usable())
        return false;
    const auto expected = [](auto bad, auto count, auto observed) {
        return static_cast<std::uint64_t>(double(bad) / double(count) * double(observed) + 0.5);
    };
    const auto samples = expected(baseline.sampleBad, baseline.sampleCount, trial.sampleCount);
    const auto gaps = expected(baseline.gapBad, baseline.gapCount, trial.gapCount);
    for (unsigned i = 0; i < trial.roles.size(); ++i) {
        const auto &a = baseline.roles[i];
        const auto &b = trial.roles[i];
        if (!a.count)
            continue;
        const auto ref = expected(a.bad, a.count, b.count);
        if (!b.count || b.bad > ref || (role == (1u << i) && b.bad >= ref))
            return false;
    }
    return trial.sampleBad <= samples && trial.gapBad <= gaps &&
           (trial.sampleBad + 2 <= samples || trial.gapBad + 2 <= gaps);
}

void showBaseline(PlacementReport &out, const TimingQuality &q) {
    out.baselineSamples = q.sampleCount;
    out.baselineSampleBad = q.sampleBad;
    out.baselineGaps = q.gapCount;
    out.baselineGapBad = q.gapBad;
}

std::uint64_t clockSeconds() {
    FILETIME time{};
    GetSystemTimeAsFileTime(&time);
    return (std::uint64_t{time.dwHighDateTime} << 32 | time.dwLowDateTime) / 10000000;
}

} // namespace

CpuProfileKey cpuProfileKey(const State &s, const FixedSampleLead &lead,
                            const std::vector<CpuLane> &lanes) {
    const auto &c = s.config;
    // 文件无用户名、地址、帧内容和路径。指纹仅用于避免不同机器、负载之间误用。
    std::uint64_t hash = 14695981039346656037ULL;
    auto mix = [&](std::uint64_t v) {
        hash = (hash ^ v) * 1099511628211ULL;
    };
    for (const auto *value : {&s.transport, &s.sendApi, &s.link.interfaceName}) {
        mix(value->size());
        for (const auto ch : *value)
            mix(static_cast<unsigned char>(ch));
    }
    mix(s.link.loopback);
    mix(s.capacity.effectiveMbps);
    mix(s.capacity.ndiBytes);
    mix(s.capacity.epBytes);
    for (const auto &cpu : lanes) {
        mix(cpu.group);
        mix(cpu.logical);
        mix(cpu.id);
        mix(cpu.core);
        mix(cpu.node);
        mix(cpu.efficiency);
    }
    mix(c.ndiEnabled);
    mix(c.epEnabled);
    mix(c.ndiHz);
    mix(c.epHz);
    mix(c.epSampleRateHz());
    mix(c.epBytes);
    mix(c.ndiTools);
    mix(c.ndiStatusEnabled);
    mix(!c.ndiReplayFile.empty());
    mix(!c.epReplayFile.empty());
    mix(c.ndiPhaseUs);
    mix(c.epPhaseUs);
    mix(c.targetIp == "127.0.0.1");
    mix(c.linkMbps);
    mix(c.pathLimitMbps);
    mix(c.observedLinkMbps);
    mix(c.ndiHandoffGuardUs);
    mix(c.mailboxFastPath);
    mix(c.asioPooledHandler);
    mix(c.sampleLeadCapUs);
    mix(c.sampleLeadCapExplicit);
    mix(lead.ndiUs);
    mix(lead.epUs);
    mix(lead.invalid);
    if (s.customNdiSource || c.prioritizeRetries) {
        mix(s.customNdiSource);
        mix(c.prioritizeRetries);
    }
    const auto now = clockSeconds();
    return {hash, now - GetTickCount64() / 1000, now};
}

namespace {
std::filesystem::path profilePath() {
    wchar_t local[32768]{};
    const auto n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
    if (!n || n >= 32768 || !std::filesystem::path(local).is_absolute())
        return {};
    return std::filesystem::path(local) / L"SimTransferRT" / L"cpu-advisor-v3.txt";
}

bool store(const std::filesystem::path &path, CpuProfileKey key, const CpuHistory *history) {
    if (path.empty())
        return false;
    std::filesystem::create_directories(path.parent_path());
    auto tmp = path;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
           std::to_wstring(GetCurrentThreadId()) + L".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out.imbue(std::locale::classic());
        key.nowSeconds = clockSeconds();
        if (history)
            writeCpuHistory(out, key, *history);
        else
            out << "reset\n";
        out.close();
        if (!out) {
            DeleteFileW(tmp.c_str());
            return false;
        }
    }
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        return true;
    DeleteFileW(tmp.c_str());
    return false;
}

std::string describe(const std::vector<CpuLane> &lanes, const std::vector<unsigned> &excluded) {
    std::string text;
    for (auto i : excluded) {
        const auto &lane = lanes[i];
        if (!text.empty())
            text += ',';
        text += std::to_string(lane.group) + ':' + std::to_string(lane.logical);
    }
    return text;
}
} // namespace

struct AdaptivePlacement::Impl {
    enum class Phase {
        Learning,
        Pending,
        Validating,
        Active,
        Cooling
    };
    Phase phase = Phase::Learning;
    CpuAdvisor advisor;
    WindowsCpuMonitor monitor;
    SoftPlan plan;
    CpuProfileKey key;
    std::filesystem::path file;
    std::vector<CpuLoad> loads;
    // 拟应用时冻结系统调度的证据，后续观测只用于验证，不能悄悄替换已验证的集合。
    CpuHistory evidence, cleanHistory;
    TimingQuality previous, priorWindow, trialStart, trial;
    unsigned missed = 0, shifted = 0, required = 0, cleanWindows = 0;
    std::uint64_t previousTrafficChanges = 0, trialTraffic = 0, retryAfter = 0;
    unsigned warmRole = 0;
    bool refreshable = false;
    TimingOrigin origin, previousOrigin;

    explicit Impl(std::vector<CpuLane> lanes) : advisor(std::move(lanes)) {}

    void load(const State &s, const FixedSampleLead &lead, PlacementReport &out) {
        const auto &lanes = advisor.lanes();
        const auto enabled = unsigned(Worker::Sender) |
                             (s.config.ndiEnabled ? unsigned(Worker::Ndi) : 0u) |
                             (s.config.epEnabled ? unsigned(Worker::Ep) : 0u);
        file = profilePath();
        key = cpuProfileKey(s, lead, lanes);
        out.profile = file.empty() ? "unavailable" : "cold";
        std::error_code error;
        auto source = file;
        const bool legacy = !file.empty() && !std::filesystem::exists(file, error) && !error;
        if (legacy) {
            source.replace_filename(L"cpu-advisor-v2.txt");
            if (!std::filesystem::exists(source, error) && !error)
                source.replace_filename(L"cpu-advisor-v1.txt");
        }
        if (!source.empty() && std::filesystem::file_size(source, error) < 1024 * 1024 && !error) {
            std::ifstream in(source);
            in.imbue(std::locale::classic());
            out.profile =
                readCpuHistory(in, key, advisor.history()) ? "loaded" : "stale_or_invalid";
            if (legacy)
                advisor.history().verified = false;
        }
        out.previousWindows = advisor.history().windows;
        cleanHistory = advisor.history();
        showBaseline(out, cleanHistory.baseline);
        out.reason = "learning";
        if (cleanHistory.verified) {
            const auto role = cleanHistory.role;
            const auto &ref = cleanHistory.baseline.roles[role == 1 ? 0 : role == 2 ? 1 : 2];
            if ((enabled & role) && ref.bad >= 2 && ref.count >= 100 &&
                advisor.eligible(cleanHistory.lane - 1) &&
                !cleanHistory.blocked(role, cleanHistory.lane, key.nowSeconds)) {
                const std::vector<unsigned> excluded{cleanHistory.lane - 1};
                required = role;
                plan.prepare(lanes, excluded);
                out.excluded = describe(lanes, excluded);
                out.candidateCpu = out.excluded;
                out.targetWorker = roleName(role);
                warmRole = role;
                out.reused = true;
                phase = Phase::Active;
                evidence = cleanHistory;
                out.reason = "soft_selection";
            }
            cleanHistory.verified = advisor.history().verified = false;
        }
    }

    void save(PlacementReport &out, const CpuHistory *history) noexcept {
        try {
            if (store(file, key, history)) {
                out.profile = history ? "saved" : "reset";
                return;
            }
        } catch (...) {
        }
        out.profile = "write_failed";
    }
};
#else
struct AdaptivePlacement::Impl {};
#endif

AdaptivePlacement::AdaptivePlacement() noexcept = default;
AdaptivePlacement::~AdaptivePlacement() = default;

void AdaptivePlacement::rollback(const char *reason) noexcept {
    const char *expected = nullptr;
    if (rollback_.compare_exchange_strong(expected, reason)) {
        // 走相同的空隙路径撤销。持续饱和时在 1 秒后的统计发布点强制恢复。
        forceRestoreUs_.store(rt::monotonicUs() + 1000000);
        pending_.store(active_.load());
    }
}

void AdaptivePlacement::publish() noexcept {
    if (const auto why = rollback_.load()) {
        progress_.lastRollback = why;
        progress_.reason = why;
#ifdef _WIN32
        if (impl_ && impl_->phase == Impl::Phase::Cooling && !active_.load())
            progress_.reason = "cooldown";
#endif
        progress_.rollback = true;
        progress_.pendingExcluded.clear();
        progress_.excluded.clear();
        progress_.nextExcluded.clear();
    }
    try {
        std::shared_ptr<const PlacementReport> snapshot =
            std::make_shared<PlacementReport>(progress_);
        std::atomic_store(&published_, std::move(snapshot));
    } catch (...) {
        // 监测资源不足不得中断传输。
    }
}

std::shared_ptr<const PlacementReport> AdaptivePlacement::report() const noexcept {
    auto snapshot = std::atomic_load(&published_);
    // 手动模式没有观察线程，部分失败也应立即出现在进行中的会话报告。
    if (const auto why = rollback_.load(); why && snapshot && !snapshot->rollback) {
        try {
            auto updated = std::make_shared<PlacementReport>(*snapshot);
            updated->reason = why;
            updated->lastRollback = why;
            updated->rollback = true;
            updated->pendingExcluded.clear();
            updated->excluded.clear();
            updated->nextExcluded.clear();
            return updated;
        } catch (...) {
        }
    }
    return snapshot;
}

WorkerCpuRequest AdaptivePlacement::start(const State &s, const FixedSampleLead &lead) noexcept {
    const auto &c = s.config;
    const auto &settings = c.scheduling;
    if (settings.cpu == CpuMode::Environment)
        manual_ = workerCpuRequestFromEnvironment();
    else if (settings.cpu == CpuMode::Manual)
        manual_ = {settings.allowedMask, !(settings.allowedMask & (settings.allowedMask - 1))};
    if (manual_.invalid || manual_.mask) {
        progress_.mode = "manual";
        progress_.reason = manual_.invalid ? "invalid_mask" : "manual_mask";
    } else if (settings.cpu != CpuMode::System) {
        progress_.mode = "auto";
#ifdef _WIN32
        try {
            std::vector<CpuLane> lanes;
            if ((!c.ndiEnabled && !c.epEnabled) || c.faults.any() || c.allowOversubscribed ||
                c.handoffTrace || c.fragmentTrace || c.statusIntervalUs)
                progress_.reason = "special_workload";
            else if (auto reason = WindowsCpuMonitor::topology(lanes))
                progress_.reason = reason;
            else {
                progress_.available = static_cast<unsigned>(lanes.size());
                auto candidate = std::make_unique<Impl>(std::move(lanes));
                if (!candidate->advisor.enoughCores())
                    progress_.reason = "too_few_cores";
                else {
                    candidate->load(s, lead, progress_);
                    impl_ = std::move(candidate);
                }
            }
        } catch (...) {
            progress_.reason = "monitor_unavailable";
        }
#else
        (void)lead;
        progress_.reason = "unsupported_platform";
#endif
    }
    publish();
    return manual_;
}

WorkerPlacement AdaptivePlacement::place(Worker role) noexcept {
    if (rollback_.load())
        return {"default"};
#ifdef _WIN32
    if (impl_ && impl_->warmRole == unsigned(role)) {
        const auto result = impl_->plan.apply();
        if (std::string_view(result.status) != "soft_applied")
            rollback("placement_failed");
        else
            active_.fetch_or(unsigned(role));
        return result;
    }
#else
    (void)role;
#endif
    const auto result = placeCurrentWorker(manual_);
    if (manual_.mask && std::string_view(result.status) != "applied" &&
        std::string_view(result.status) != "unchanged")
        rollback(result.status);
    return result;
}

bool AdaptivePlacement::switchIfSafe(Worker role, WorkerPlacement &worker,
                                     std::uint64_t deadlineUs) noexcept {
#ifdef _WIN32
    const unsigned bit = unsigned(role);
    if (!(pending_.load(std::memory_order_acquire) & bit))
        return false;
    const auto now = rt::monotonicUs();
    if (deadlineUs <= now + 1000)
        return false;
    if (rollback_.load()) {
        pending_.fetch_and(~bit);
        restoreIfNeeded(role, worker);
        return true;
    }
    // 观察线程发布后不再改写 plan，直到所有线程确认撤销。切换不加锁、不访问磁盘。
    worker = impl_->plan.apply();
    worker.switchedAtUs = now;
    worker.switchCostUs = rt::monotonicUs() - now;
    worker.slackUs = deadlineUs - now;
    if (std::string_view(worker.status) == "soft_applied")
        active_.fetch_or(bit);
    else
        rollback("placement_failed");
    pending_.fetch_and(~bit, std::memory_order_release);
    restoreIfNeeded(role, worker);
    return true;
#else
    (void)role;
    (void)worker;
    (void)deadlineUs;
    return false;
#endif
}

void AdaptivePlacement::restoreIfNeeded(Worker role, WorkerPlacement &worker, bool defer) noexcept {
#ifdef _WIN32
    if (!rollback_.load())
        return;
    const auto status = std::string_view(worker.status);
    if (impl_ && status == "soft_applied") {
        if (defer && rt::monotonicUs() < forceRestoreUs_.load())
            return;
        impl_->plan.clear(worker);
        pending_.fetch_and(~unsigned(role));
        if (std::string_view(worker.status) == "restored")
            active_.fetch_and(~unsigned(role));
    } else if (status == "applied") {
        GROUP_AFFINITY current{};
        if (!GetThreadGroupAffinity(GetCurrentThread(), &current))
            worker = {"restore_failed", worker.previousMask, GetLastError()};
        else if (current.Mask != manual_.mask)
            worker.status = "externally_changed";
        else if (!SetThreadAffinityMask(GetCurrentThread(),
                                        static_cast<DWORD_PTR>(worker.previousMask)))
            worker = {"restore_failed", worker.previousMask, GetLastError()};
        else
            worker.status = "restored";
    }
#else
    (void)defer;
    (void)role;
    (void)worker;
#endif
}

#ifdef _WIN32
void AdaptivePlacement::coolDown(const State &s, const char *why) {
    auto &p = *impl_;
    rollback(why);
    p.phase = Impl::Phase::Cooling;
    p.retryAfter = s.elapsedUs + 300000000ULL;
    // 失败只否决相同角色和 CPU 的组合，保留其他核的观察证据。
    auto &h = p.cleanHistory;
    h.reject(p.evidence.role, p.evidence.lane, clockSeconds());
    p.save(progress_, &h);
}

void AdaptivePlacement::tick(const State &s, const std::vector<CpuLoad> &loads) {
    auto &p = *impl_;
    using Phase = Impl::Phase;
    const auto now = quality(s);
    if (p.phase == Phase::Cooling) {
        // 仅在全部工作线程已撤销且冷却结束后，才允许覆盖旧 plan。
        if (s.elapsedUs < p.retryAfter || active_.load() || pending_.load() || now.lost)
            return;
        p.advisor = CpuAdvisor(p.advisor.lanes());
        p.advisor.history() = p.cleanHistory;
        p.phase = Phase::Learning;
        p.previous = now;
        p.previousTrafficChanges = feedback(s);
        p.priorWindow = {};
        p.origin.capture(inputs(s));
        p.previousOrigin = p.origin;
        p.refreshable = false;
        p.shifted = p.cleanWindows = 0;
        progress_.reason = "learning";
        progress_.rollback = false;
        progress_.validationWindows = 0;
        progress_.targetWorker = "";
        progress_.candidateCpu.clear();
        progress_.candidateCount = progress_.candidateBad = 0;
        progress_.reused = false;
        rollback_.store(nullptr);
        return;
    }
    if (rollback_.load())
        return;
    if (s.engine.rateChanges || !s.error.empty() || now.lost) {
        rollback(now.lost ? "delivery_regression" : "workload_changed");
        return;
    }
    ++progress_.observedSeconds;
    if (p.phase == Phase::Pending) {
        if (pending_.load(std::memory_order_acquire)) {
            if (s.elapsedUs >= progress_.requestedUs + 5000000ULL) {
                rollback("switch_timeout");
            }
            return;
        }
        if (active_.load() != p.required) {
            rollback("placement_failed");
            return;
        }
        // 全部确认后再另起两轮；转换期间的计数仍包含在整场及结束复核中。
        ++progress_.switches;
        progress_.confirmedUs = s.elapsedUs;
        const auto transition = difference(now, p.trialStart);
        progress_.switchSamples = transition.sampleCount;
        progress_.switchSampleBad = transition.sampleBad;
        progress_.switchGaps = transition.gapCount;
        progress_.switchGapBad = transition.gapBad;
        progress_.excluded = std::move(progress_.pendingExcluded);
        progress_.pendingExcluded.clear();
        progress_.reason = "validating";
        p.phase = Phase::Validating;
        p.previous = now;
        p.previousTrafficChanges = feedback(s);
        return;
    }
    if (p.phase == Phase::Active && active_.load() != p.required) {
        if (s.elapsedUs >= 5000000ULL)
            rollback("switch_timeout");
        return;
    }
    if (!p.advisor.sample(loads))
        return;
    ++progress_.windows;
    if (!WindowsCpuMonitor::refreshParking(p.advisor)) {
        rollback("topology_changed");
        return;
    }
    const auto window = difference(now, p.previous);
    const bool clean = feedback(s) == p.previousTrafficChanges && window.usable();
    p.refreshable = false;
    p.previous = now;
    p.previousTrafficChanges = feedback(s);
    if (!clean) {
        // 只放弃本轮的数据，单个 NACK 不影响之后数小时的学习。
        p.advisor.history() = p.cleanHistory;
        p.advisor.regression({});
        p.priorWindow = {};
        p.origin.capture(inputs(s));
        p.previousOrigin = p.origin;
        p.shifted = 0;
        return;
    }
    if (p.phase == Phase::Learning) {
        ++p.cleanWindows;
        auto &history = p.advisor.history();
        history.baseline = combined(p.priorWindow, window);
        p.priorWindow = window;
        p.cleanHistory = history;
        showBaseline(progress_, history.baseline);
        const auto choice = p.advisor.choose(inputs(s), p.origin, clockSeconds());
        p.origin = std::move(p.previousOrigin);
        p.previousOrigin.capture(inputs(s));
        if (!choice.role)
            return;
        // 每次只尝试一个有独立异常的线程和一个逻辑处理器，其他线程保持原调度。
        const std::vector<unsigned> excluded{choice.lane - 1};
        p.required = choice.role;
        p.plan.prepare(p.advisor.lanes(), excluded);
        p.evidence = history;
        p.evidence.role = choice.role;
        p.evidence.lane = choice.lane;
        progress_.targetWorker = roleName(choice.role);
        progress_.candidateCount = choice.observations;
        progress_.candidateBad = choice.incidents;
        progress_.pendingExcluded = describe(p.advisor.lanes(), excluded);
        progress_.candidateCpu = progress_.pendingExcluded;
        progress_.requestedUs = s.elapsedUs;
        progress_.confirmedUs = 0;
        progress_.switchSamples = progress_.switchSampleBad = 0;
        progress_.switchGaps = progress_.switchGapBad = 0;
        progress_.reason = "switch_pending";
        progress_.trialSamples = progress_.trialSampleBad = 0;
        progress_.trialGaps = progress_.trialGapBad = 0;
        p.trialStart = now;
        p.trialTraffic = feedback(s);
        p.trial = {};
        p.phase = Phase::Pending;
        pending_.store(p.required, std::memory_order_release);
        return;
    }

    p.cleanHistory = p.advisor.history();
    if (p.phase == Phase::Validating) {
        p.trial = combined(p.trial, window);
        ++progress_.validationWindows;
        progress_.trialSamples = p.trial.sampleCount;
        progress_.trialSampleBad = p.trial.sampleBad;
        progress_.trialGaps = p.trial.gapCount;
        progress_.trialGapBad = p.trial.gapBad;
    }
    if (p.advisor.regression(window)) {
        coolDown(s, "timing_regression");
        return;
    }
    const bool overlap = p.advisor.eligible(p.evidence.lane - 1);
    p.shifted = overlap ? 0 : p.shifted + 1;
    if (p.shifted >= 2) {
        coolDown(s, "hotspots_changed");
        return;
    }
    p.refreshable = overlap && !window.worseThan(p.evidence.baseline);
    if (p.phase == Phase::Validating) {
        if (!overlap) {
            // 验证期的热点消失后要重新取得两轮证据，不能将旧方案直接写为已验证。
            p.trial = {};
            progress_.validationWindows = 0;
            progress_.trialSamples = progress_.trialSampleBad = 0;
            progress_.trialGaps = progress_.trialGapBad = 0;
            return;
        }
        if (progress_.validationWindows < 2)
            return;
        // 验证只看切换后的两个干净窗口，同时检查切换本身是否造成明显退步。
        const auto &baseline = p.evidence.baseline;
        const auto total = feedback(s) == p.trialTraffic ? difference(now, p.trialStart) : p.trial;
        if (p.trial.worseThan(baseline) || total.worseThan(baseline)) {
            coolDown(s, "timing_regression");
            return;
        }
        if (!beneficial(p.trial, baseline, p.required) || !beneficial(total, baseline, p.required)) {
            coolDown(s, "no_benefit");
            return;
        }
        p.phase = Phase::Active;
        p.evidence.verified = true;
        progress_.reason = "verified";
        progress_.nextExcluded = progress_.excluded;
        p.save(progress_, &p.evidence);
    }
}
#endif

void AdaptivePlacement::observe(const State &s) noexcept {
#ifdef _WIN32
    if (!impl_)
        return;
    auto &p = *impl_;
    try {
        if (p.phase == Impl::Phase::Cooling) {
            tick(s, {});
        } else if (!rollback_.load()) {
            if (quality(s).lost)
                rollback("delivery_regression");
            else if (!p.monitor.read(p.advisor.lanes(), p.loads)) {
                if (++p.missed >= 3)
                    rollback("counters_unavailable");
            } else if (!p.loads.empty()) {
                p.missed = 0;
                progress_.cpuLoadAvailable = p.monitor.haveLoad;
                tick(s, p.loads);
            }
        }
    } catch (...) {
        rollback("monitor_unavailable");
    }
    if (rollback_.load() && !progress_.rollback && p.phase != Impl::Phase::Cooling &&
        (progress_.previousWindows || std::string_view(progress_.profile) == "saved"))
        p.save(progress_, nullptr);
    publish();
#else
    (void)s;
#endif
}

void AdaptivePlacement::finish(const State &s) noexcept {
#ifdef _WIN32
    if (impl_) {
        auto &p = *impl_;
        using Phase = Impl::Phase;
        const auto end = quality(s);
        const bool applied = p.phase == Phase::Active || p.phase == Phase::Validating;
        const bool valid = s.error.empty() && !s.engine.rateChanges && s.endedReason != "user_stop";
        if (applied && end.lost && valid)
            rollback("delivery_regression");
        const auto began = progress_.requestedUs;
        try {
            if (applied && valid && !rollback_.load() && feedback(s) == p.trialTraffic &&
                s.elapsedUs >= began + CpuAdvisor::WindowSeconds * 1000000ULL &&
                difference(end, p.trialStart).worseThan(p.evidence.baseline))
                coolDown(s, "timing_regression_at_end");
            if (p.phase == Phase::Cooling) {
                // 已经保存带失效时间的否决记录，避免结束时又覆盖为 reset。
            } else if (rollback_.load()) {
                if (progress_.previousWindows || std::string_view(progress_.profile) == "saved")
                    p.save(progress_, nullptr);
            } else if (!valid || !end.usable()) {
                progress_.nextExcluded.clear();
                progress_.reason = "incomparable_run";
            } else if (p.phase == Phase::Active) {
                // 保持原证据。短会话不延长旧数据的有效期。
                progress_.nextExcluded = progress_.excluded;
                if (p.refreshable && feedback(s) == p.previousTrafficChanges)
                    p.save(progress_, &p.evidence);
            } else if (p.phase == Phase::Pending || p.phase == Phase::Validating) {
                progress_.reason = "incomplete_trial";
                progress_.pendingExcluded.clear();
                progress_.nextExcluded.clear();
                p.save(progress_, &p.evidence);
            } else if (p.cleanWindows) {
                progress_.nextExcluded.clear();
                p.save(progress_, &p.cleanHistory);
                progress_.reason = "no_stable_hotspot";
            }
        } catch (...) {
            progress_.profile = "write_failed";
            progress_.nextExcluded.clear();
        }
    }
#else
    (void)s;
#endif
    publish();
}
} // namespace rt::v2::runner_detail
