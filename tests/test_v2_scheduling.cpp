#include "v2/AdaptivePlacement.h"
#include "v2/CpuAdvisor.h"
#include "v2/ProducerWait.h"
#include "v2/RunnerReport.h"
#include "v2/WindowsCpuMonitor.h"
#include "core/SamplingClock.h"
#include "support/V2CliOptions.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>

namespace rt::v2::runner_detail {
struct PlacementTest {
    // 替代每秒一次的系统计数器读取。控制器、累计业务计数及 CPU Sets 均走正常处理逻辑。
    static void tick(AdaptivePlacement &controller, const State &state,
                     const std::vector<CpuLoad> &loads) {
        controller.tick(state, loads);
        controller.publish();
    }
};
} // namespace rt::v2::runner_detail
#endif

namespace {
using namespace rt::v2;
using namespace rt::v2::runner_detail;

void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

Config parse(std::initializer_list<const char *> args) {
    std::vector<std::string> values{"SimTransferCli"};
    for (const auto *s : args)
        values.emplace_back(s);
    std::vector<char *> argv;
    for (auto &s : values)
        argv.push_back(s.data());
    return parseV2Options(static_cast<int>(values.size()), argv.data()).config;
}

void rejects(std::initializer_list<const char *> args) {
    try {
        (void)parse(args);
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("accepted malformed or conflicting scheduling options");
}

void options() {
    const auto a = parse({"--sample-lead", "auto", "--worker-cpu", "auto"});
    require(a.scheduling.cpu == CpuMode::Automatic && a.scheduling.lead == LeadMode::Automatic &&
                !resolveFixedSampleLead(a).ndiUs,
            "explicit auto must bypass inherited fixed values");
    const auto m = parse({"--worker-cpu", "18446744073709551615", "--sample-lead", "80,4000"});
    const auto lead = resolveFixedSampleLead(m);
    require(m.scheduling.cpu == CpuMode::Manual && m.scheduling.allowedMask == UINT64_MAX &&
                lead.ndiUs == 80 && lead.epUs == 4000,
            "manual settings lost precision");
    const auto legacy = parse({"--worker-cpu", "system", "--sample-lead-cap-us", "2000"});
    require(legacy.scheduling.cpu == CpuMode::System && legacy.sampleLeadCapExplicit,
            "explicit system mode and cap");
    rejects({"--worker-cpu", "0"});
    rejects({"--worker-cpu", "0xff"});
    rejects({"--worker-cpu", "4"});
    rejects({"--worker-cpu", "auto", "--worker-cpu", "system"});
    rejects({"--sample-lead", "auto", "--sample-lead-cap-us", "2000"});
    rejects({"--sample-lead", "2000,4001"});
    rejects({"--sample-lead", "auto", "--sample-lead", "2000,2000"});
    AdaptivePlacement system;
    State state;
    state.config = legacy;
    system.start(state, {});
    require(!system.monitoring() && std::string(system.report()->mode) == "system" &&
                std::string(system.place(Worker::Sender).status) == "default",
            "system mode changed worker");
    AdaptivePlacement special;
    Config trace = a;
    trace.fragmentTrace = true;
    state.config = trace;
    special.start(state, {});
    require(!special.monitoring(), "trace workload trained a normal profile");
}

void wakes() {
    ProducerStop stop;
    ProducerWaitStats ndi, ep, fixed, fast;
    ProducerWait n(stop, ndi, 60, ProducerWait::Timer::ConditionVariable, 2000, 0, true);
    ProducerWait e(stop, ep, 50, ProducerWait::Timer::ConditionVariable, 2000, 0, true);
    ProducerWait f(stop, fixed, 50, ProducerWait::Timer::ConditionVariable, 2000, 1650, true);
    ProducerWait h(stop, fast, 1000, ProducerWait::Timer::ConditionVariable, 2000, 0, true);
    require(ndi.leadUs == 2000 && ndi.leadCapUs == 2083 && ep.leadUs == 2000 &&
                ep.leadCapUs == 2500 && fast.leadUs == 125 && fast.leadCapUs == 125,
            "default start and period caps");
    require(fixed.leadUs == 1650 && fixed.leadCapUs == 1650 &&
                std::string(fixed.leadMode) == "fixed",
            "fixed override must disable adaptation");
    AdaptiveLead controller;
    auto window = [&](ProducerWaitStats &w, unsigned hits, unsigned lag) {
        for (unsigned i = 0; i < AdaptiveLead::Window; ++i)
            controller.observe(w, i < hits ? lag : 1);
    };
    window(ndi, 1, 2001);
    window(ndi, 12, 11092);
    window(ndi, 30, 1899);
    require(ndi.leadUs == 2000 && ndi.leadIncreases == 0,
            "isolated/unrecoverable spikes raised lead");
    window(ndi, 2, 1900);
    require(ndi.leadUs == 2050 && ep.leadUs == 2000, "per-stream 50 us adjustment");
    window(ndi, 2, 2100);
    window(ndi, 10, 2100);
    require(ndi.leadUs == 2083 && ndi.leadIncreases == 2, "capped final partial step");
    for (unsigned j = 0; j < 3; ++j)
        window(ndi, 0, 0);
    require(ndi.leadUs == 2083, "decreased before four quiet windows");
    for (unsigned j = 0; j < 5; ++j)
        window(ndi, 0, 0);
    require(ndi.leadUs == 2000 && ndi.leadDecreases == 2 && ndi.leadPeakUs == 2083,
            "failed to relax to default");
    for (unsigned j = 0; j < 16; ++j)
        window(ep, 2, 2500);
    require(ep.leadUs == 2500 && ep.leadIncreases == 10, "EP lead cap");
    window(fast, 10, 200);
    require(fast.leadUs == 125, "fast stream broke period ceiling");
}

std::vector<CpuLane> layout(unsigned count = 12) {
    std::vector<CpuLane> cpus;
    for (unsigned i = 0; i < count; ++i)
        cpus.push_back({103 + i * 3, 0, i, i / 2, i < 8 ? 1u : 0u, 0});
    return cpus;
}

void window(CpuAdvisor &advisor, std::vector<unsigned> noisy, std::vector<unsigned> loaded = {}) {
    std::vector<CpuLoad> sample(advisor.lanes().size(), {40000, -1});
    for (auto idx : noisy)
        sample.at(idx).interruptCycles = 9000000;
    for (auto idx : loaded)
        sample.at(idx).busyPercent = 96;
    for (unsigned sec = 0; sec < CpuAdvisor::WindowSeconds; ++sec)
        require(advisor.sample(sample) == (sec + 1 == CpuAdvisor::WindowSeconds),
                "window boundary");
}

void decision() {
    CpuAdvisor a(layout());
    a.history().baseline = {6000, 4, 6050, 6, false};
    require(!a.sample({}), "empty observation counted");
    window(a, {1, 7}, {9});
    require(!a.eligible(1), "selected from a single minute");
    window(a, {1, 4}, {9});
    require(a.eligible(1) && !a.eligible(4) && !a.eligible(9) && a.history().votes[9] == 3,
            "unstable hotspot or insufficient same-class headroom");
    window(a, {4, 7});
    require(a.eligible(4) && a.eligible(7) && !a.eligible(1), "did not follow sustained migration");
    window(a, {});
    require(!a.eligible(4) && !a.eligible(7), "stale hotspots retained");
    window(a, {0, 1, 2, 3}, {8, 9, 10, 11});
    window(a, {0, 1, 2, 3}, {8, 9, 10, 11});
    require(!a.eligible(8), "SMT siblings counted as independent same-class headroom");
    a.history().baseline = {6000, 0, 6000, 0, false};
    WorkerTiming empty;
    require(!a.choose({&empty, &empty, &empty}, {}, 100).role, "altered a clean baseline");
    CpuAdvisor small(layout(6));
    require(!small.enoughCores(), "SMT siblings counted as independent cores");
    auto cpus = layout(8);
    cpus.back().parked = cpus[6].parked = true;
    require(!CpuAdvisor(cpus).enoughCores(), "parked cores counted as free headroom");
    cpus = layout(12);
    cpus[0].parked = cpus[2].parked = true;
    CpuAdvisor parked(cpus);
    parked.history().baseline = {6500, 4, 6500, 4, false};
    window(parked, {0, 2});
    window(parked, {0, 2});
    require(parked.eligible(0) && parked.eligible(2),
            "idle startup parking erased repeat interrupt hotspots");
    cpus = layout(8);
    for (unsigned i = 1; i < cpus.size(); i += 2)
        cpus[i].parked = true;
    CpuAdvisor siblings(cpus);
    siblings.history().baseline = {6500, 4, 6500, 4, false};
    window(siblings, {0, 2});
    window(siblings, {0, 2});
    require(siblings.eligible(0) && siblings.eligible(2),
            "each independent single-CPU candidate must retain three active cores");
    cpus = layout(8);
    for (unsigned i = 4; i < 8; ++i) {
        cpus[i].group = 1;
        cpus[i].core -= 2;
        cpus[i].logical -= 4;
    }
    cpus[2].node = 1;
    CpuAdvisor grouped(cpus);
    grouped.history().baseline = {6000, 1, 6001, 0, false};
    require(grouped.enoughCores(), "group-relative core IDs collided");
    window(grouped, {2, 6});
    window(grouped, {2, 6});
    require(!grouped.eligible(2) && !grouped.eligible(6), "NUMA or group capacity lost");
    const TimingQuality baseline{6000, 5, 8000, 4, false};
    grouped.history().baseline = baseline;
    require(!grouped.regression({12000, 10, 16000, 8, false}), "raw counts used instead of rates");
    const TimingQuality badSample{6000, 13, 8000, 4, false};
    const TimingQuality badGap{6000, 5, 8000, 10, false};
    require(!grouped.regression(badSample) && !grouped.regression(baseline) &&
                !grouped.regression(badGap) && grouped.regression(badGap),
            "regression hysteresis");
    require(!grouped.regression(baseline) && grouped.regression({0, 0, 0, 0, true}),
            "delivery regression must roll back immediately");
}

void roleSelection() {
    CpuAdvisor a(layout());
    auto &h = a.history();
    h.baseline = {6000, 4, 6000, 4, false};
    window(a, {1, 4});
    window(a, {1, 4});
    std::array<WorkerTiming, 3> traces;
    const TimingInputs inputs{&traces[0], &traces[1], &traces[2]};
    for (unsigned i = 0; i < 3; ++i) {
        traces = {};
        for (auto &r : h.baseline.roles)
            r = {3000, 0};
        auto &w = traces[i];
        w.counts.resize(12);
        w.counts[1] = 500;
        w.counts[4] = 100;
        w.record(1, 100, 1200, 1);
        w.record(1, 200, 1200, 1);
        w.record(4, 300, 1200, 4);
        w.record(4, 400, 1200, 4);
        h.baseline.roles[i].bad = 4;
        const auto pick = a.choose(inputs, {}, 10000);
        require(pick.role == (1u << i) && pick.lane == 5 && pick.incidents == 2 &&
                    pick.observations == 102, "ranking ignored worker, CPU exposure or lane ID");
        TimingOrigin origin;
        origin.capture(inputs);
        require(!a.choose(inputs, origin, 10000).role, "old incidents leaked into new window");
        if (i < 2) {
            auto &peer = traces[1 - i];
            peer.counts.resize(12);
            peer.record(3, 100, 1500, 3);
            peer.record(3, 400, 1500, 3);
        } else {
            w.recent[0].slotUs = 200;
            w.recent[2].slotUs = 400;
        }
        require(!a.choose(inputs, {}, 10000).role, "one shared stall counted twice");
    }
    h.reject(1, 2, 9900);
    h.reject(2, 5, 9999);
    std::stringstream encoded;
    const CpuProfileKey key{123, 1234, 10000};
    writeCpuHistory(encoded, key, h);
    CpuAdvisor restored(layout());
    require(readCpuHistory(encoded, key, restored.history()) &&
                restored.history().blocked(1, 2, 10000) && restored.history().blocked(2, 5, 10000) &&
                !restored.history().blocked(4, 5, 10000) &&
                !restored.history().blocked(1, 2, 11700), "role-specific rejection TTL lost");
    auto baseline = h.baseline;
    baseline.roles[1] = {3000, 0};
    auto regressed = baseline;
    regressed.roles[1].bad = 2;
    require(regressed.worseThan(baseline), "per-worker regression hidden by aggregate");
    regressed.roles[1].count = 3000000;
    require(!regressed.worseThan(baseline), "two rare events penalized a long clean session");
}

void history() {
    CpuAdvisor src(layout());
    src.history().baseline = {4000, 4, 9000, 2, false};
    window(src, {4, 7});
    window(src, {4, 7});
    CpuProfileKey key{123, 10000, 20000};
    std::ostringstream out;
    writeCpuHistory(out, key, src.history());
    auto read = [&](CpuProfileKey k, const std::string &bytes, unsigned count = 12,
                    bool verified = false) {
        CpuAdvisor next(layout(count));
        std::istringstream in(bytes);
        const bool ok = readCpuHistory(in, k, next.history());
        require(!ok ? next.history().windows == 0
                    : next.history().votes == src.history().votes &&
                          next.history().strength == src.history().strength &&
                          next.history().verified == verified,
                "history failed transactional validation or round trip");
        return ok;
    };
    const auto bytes = out.str();
    require(read(key, bytes) && read({123, 10004, 20500}, bytes), "valid profile rejected");
    require(!read({123, 10006, 20500}, bytes) && !read({123, 10000, 41601}, bytes) &&
                !read({123, 10000, 19900}, bytes) && !read({124, 10000, 20000}, bytes) &&
                !read(key, bytes, 14) && !read(key, bytes + "corrupt") &&
                !read(key, bytes.substr(0, bytes.size() / 2)) && !read(key, "reset\n"),
            "stale, incompatible or truncated profile accepted");
    const auto firstRow = bytes.find('\n');
    const auto legacy =
        std::string("1 123 10000 20000 12 2 4000 4 9000 2") + bytes.substr(firstRow);
    require(read(key, legacy), "legacy history was not imported as unverified evidence");
    src.history().verified = true;
    src.history().role = 1;
    src.history().lane = 5;
    src.history().baseline.roles[0] = {4000, 2};
    std::ostringstream verified;
    writeCpuHistory(verified, key, src.history());
    require(read(key, verified.str(), 12, true), "verified flag lost in profile round trip");
    const auto corrupt =
        std::string("2 123 10000 20000 12 2 4000 4 9000 2 2") + bytes.substr(firstRow);
    require(!read(key, corrupt), "malformed verified flag trusted");
}

#ifdef _WIN32
// 将合成的统计数据限制在单独测试进程的临时目录，不读取或覆盖用户的学习记录。
class IsolatedProfile {
  public:
    std::filesystem::path root, file;

    IsolatedProfile() {
        wchar_t local[32768]{};
        const auto n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
        require(n < 32768, "invalid profile directory");
        old_ = local;
        root = std::filesystem::temp_directory_path() /
               (L"SimTransfer-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(GetTickCount64()));
        file = root / L"SimTransferRT" / L"cpu-advisor-v3.txt";
        require(std::filesystem::create_directory(root) &&
                    std::filesystem::create_directory(file.parent_path()) &&
                    SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str()),
                "temporary profile setup");
    }

    ~IsolatedProfile() {
        SetEnvironmentVariableW(L"LOCALAPPDATA", old_.empty() ? nullptr : old_.c_str());
        std::error_code ec;
        std::filesystem::remove(file, ec);
        std::filesystem::remove(file.parent_path(), ec);
        std::filesystem::remove(root, ec);
    }

  private:
    std::wstring old_;
};

// 同一工作线程完成设置、系统读回和回退。观察者不继承测试选核，断言失败时
// packaged_task 会转发异常，析构仍可唤醒并回收所有线程，不依赖跨线程栅栏。
class NativeWorker {
    using Task = std::packaged_task<void(WorkerPlacement &)>;
    std::mutex mutex_;
    std::condition_variable ready_;
    Task next_;
    bool stop_ = false;
    std::thread thread_{[this] {
        WorkerPlacement worker;
        for (;;) {
            Task action;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [&] {
                    return stop_ || next_.valid();
                });
                if (stop_)
                    return;
                action = std::move(next_);
            }
            action(worker);
        }
    }};

  public:
    template <class F> void run(F action) {
        Task task(std::move(action));
        auto completed = task.get_future();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            next_ = std::move(task);
        }
        ready_.notify_one();
        completed.get();
    }

    ~NativeWorker() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        ready_.notify_one();
        thread_.join();
    }
};

constexpr std::array<Worker, 3> roles{Worker::Ndi, Worker::Ep, Worker::Sender};

void checkRestored(AdaptivePlacement &controller, Worker role, WorkerPlacement &placed) {
    controller.restoreIfNeeded(role, placed);
    ULONG count = 0;
    require(std::string_view(placed.status) == "restored" &&
                GetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0, &count) && !count,
            "rollback failed to clear one of the worker CPU Sets");
}

void groupRollback(const std::vector<CpuLane> &lanes) {
    IsolatedProfile temp;
    State state;
    state.config.scheduling.cpu = CpuMode::Automatic;
    state.transport = "unit loopback";
    CpuAdvisor advisor(lanes);
    auto &h = advisor.history();
    h.baseline = {6500, 4, 6501, 4, false};
    h.windows = 2;
    h.verified = true;
    h.role = 1;
    h.lane = 1;
    h.baseline.roles[0] = {3600, 2};
    h.votes.front() = 3;
    h.strength.front() = 12;
    if (!advisor.eligible(0))
        return;
    {
        std::ofstream output(temp.file);
        writeCpuHistory(output, cpuProfileKey(state, {}, lanes), h);
    }
    AdaptivePlacement other;
    state.sendApi = "other backend";
    other.start(state, {});
    require(other.report()->excluded.empty(), "different workload reused profile");
    state.sendApi.clear();
    AdaptivePlacement manual;
    state.config.scheduling.cpu = CpuMode::Manual;
    state.config.scheduling.allowedMask = 3;
    require(manual.start(state, {}).mask == 3 && !manual.monitoring() && !manual.report()->reused,
            "verified history overrode explicit manual choice");
    state.config.scheduling = {};
    state.config.scheduling.cpu = CpuMode::Automatic;
    AdaptivePlacement controller;
    controller.start(state, {});
    require(!controller.report()->excluded.empty(), "controlled test profile did not load");
    std::array<NativeWorker, 3> workers;
    for (unsigned i = 0; i < workers.size(); ++i)
        workers[i].run([&, i](WorkerPlacement &placed) {
            placed = controller.place(roles[i]);
            require(std::string_view(placed.status) == (i ? "default" : "soft_applied"),
                    "verified plan leaked to a healthy worker");
        });
    state.sources[0].skipped = 1;
    controller.observe(state);
    workers[0].run([&](WorkerPlacement &placed) {
        checkRestored(controller, Worker::Ndi, placed);
    });
    controller.finish(state);
    const auto report = controller.report();
    require(report->rollback && std::string_view(report->reason) == "delivery_regression" &&
                std::string_view(report->profile) == "reset",
            "regression did not invalidate profile");
    AdaptivePlacement next;
    next.start(state, {});
    require(next.report()->excluded.empty(), "next session retried a rejected candidate");
    std::cout << "Selected worker reverted on a synthetic delivery failure\n";

    // 两次 64 秒环回记录的分母相同，超限从 2 次增至 6 次。
    // 验证全程复核与正在传输时的两轮回退彼此独立。
    state.sources[0].skipped = 0;
    h.baseline = {7038, 2, 7039, 2, false};
    h.baseline.roles[0] = {3800, 2};
    {
        std::ofstream output(temp.file);
        writeCpuHistory(output, cpuProfileKey(state, {}, lanes), h);
    }
    state.sources[0].deviation.count = 7038;
    state.sources[0].deviation.overLimit = 6;
    state.engine.globalPacketGapDeviation.count = 7039;
    state.engine.globalGapViolations = 6;
    state.elapsedUs = 59000000;
    AdaptivePlacement tooShort;
    tooShort.start(state, {});
    tooShort.finish(state);
    require(!tooShort.report()->rollback, "short startup noise rejected a candidate");
    state.elapsedUs = 64000000;
    AdaptivePlacement trial;
    trial.start(state, {});
    trial.finish(state);
    const auto result = trial.report();
    require(result->rollback && std::string_view(result->lastRollback) == "timing_regression_at_end" &&
                std::string_view(result->profile) == "saved",
            "full-session regression not rejected between one-minute sessions");
    AdaptivePlacement after;
    after.start(state, {});
    require(after.report()->excluded.empty(), "regressed trial survived the next start");
    std::cout << "A 64 s timing regression was rejected for the next session\n";
}

enum class Trial {
    Verify,
    Short,
    Timeout,
    Regression,
    NoBenefit,
    TransitionCost,
    Drift,
    NdiOnlyWithFeedback
};

void onlineTrial(const std::vector<CpuLane> &lanes, Trial test) {
    IsolatedProfile temp;
    State state;
    state.config.scheduling.cpu = CpuMode::Automatic;
    state.config.epEnabled = test != Trial::NdiOnlyWithFeedback;
    state.transport = "unit loopback";
    AdaptivePlacement controller;
    controller.start(state, {});
    require(controller.monitoring() && !controller.report()->reused, "not a cold start");
    std::array<NativeWorker, 3> workers;
    const auto enabled = [&](Worker role) {
        return role != Worker::Ep || state.config.epEnabled;
    };
    for (unsigned i = 0; i < workers.size(); ++i) {
        if (enabled(roles[i]))
            workers[i].run([&, i](WorkerPlacement &placed) {
                placed = controller.place(roles[i]);
                require(std::string_view(placed.status) == "default", "cold start moved worker");
            });
    }

    // 两路每秒分别增加 60、50 个间隔。首核为唯一热点。模拟时钟仅影响低频观察者。
    std::vector<CpuLoad> loads(lanes.size(), {40000, 5});
    loads.front().interruptCycles = 9000000;
    const auto hot = lanes.front().group * 64 + lanes.front().logical;
    auto &ndi = state.sources[0];
    ndi.timing.counts.resize(hot + 1);
    const auto advance = [&](unsigned seconds, unsigned bad = 0) {
        for (unsigned i = 0; i < seconds; ++i) {
            state.elapsedUs += 1000000;
            state.sources[0].deviation.count += 60;
            ndi.lateness.count += 60;
            ndi.timing.counts[hot] += 60;
            state.sources[1].deviation.count += state.config.epEnabled ? 50 : 0;
            state.engine.globalPacketGapDeviation.count += state.config.epEnabled ? 110 : 60;
            if (i == 0) {
                state.sources[0].deviation.overLimit += bad;
                ndi.lateness.overLimit += bad;
                ndi.timing.counts[hot] -= bad;
                for (unsigned j = 0; j < bad; ++j)
                    ndi.timing.record(hot, state.elapsedUs + j * 16667, 1100, hot);
                state.engine.globalGapViolations += bad;
            }
            PlacementTest::tick(controller, state, loads);
        }
    };
    advance(60, 2);
    advance(59, 2);
    require(!controller.pending(Worker::Ndi), "requested CPU selection before two windows");
    advance(1);
    const auto candidate = controller.report()->pendingExcluded;
    require(!candidate.empty() && controller.report()->excluded.empty(),
            "cold session failed to propose a candidate or claimed it too early");
    for (unsigned i = 0; i < workers.size(); ++i) {
        const auto role = roles[i];
        require(controller.pending(role) == (role == Worker::Ndi), "moved an unaffected worker");
        if (role != Worker::Ndi || test == Trial::Timeout)
            continue;
        workers[i].run([&](WorkerPlacement &placed) {
            require(!controller.switchIfSafe(role, placed, 0) &&
                        !controller.switchIfSafe(role, placed, rt::monotonicUs() + 500) &&
                        controller.pending(role) && std::string_view(placed.status) == "default",
                    "unsafe deadline consumed a worker request");
            const auto deadline = rt::monotonicUs() + 1000000;
            require(controller.switchIfSafe(role, placed, deadline) &&
                        std::string_view(placed.status) == "soft_applied" &&
                        !controller.pending(role) && placed.slackUs > 1000 &&
                        !controller.switchIfSafe(role, placed, deadline),
                    "worker failed to switch exactly once in its safe interval");
            ULONG count = 0;
            std::vector<ULONG> ids(lanes.size());
            require(GetThreadSelectedCpuSets(GetCurrentThread(), ids.data(),
                                             static_cast<ULONG>(ids.size()), &count) &&
                        count + 1 == lanes.size() &&
                        std::find(ids.begin(), ids.begin() + count, lanes.front().id) ==
                            ids.begin() + count,
                    "OS readback differs from requested in-session exclusion");
        });
    }
    if (test == Trial::Timeout) {
        advance(4);
        require(controller.pending(Worker::Ndi) && !controller.report()->rollback,
                "partial switch timed out early");
        advance(1);
        require(controller.report()->rollback &&
                    std::string_view(controller.report()->lastRollback) == "switch_timeout",
                "missing worker acknowledgement did not roll back after five seconds");
        workers[0].run([&](WorkerPlacement &p) {
            require(!controller.switchIfSafe(Worker::Ndi, p, rt::monotonicUs() + 1000000),
                    "timed out request remained applicable");
        });
        controller.finish(state);
        return;
    }

    const auto transitionBad = test == Trial::TransitionCost ? 4u : 0u;
    advance(1, transitionBad);
    require(controller.report()->switchSampleBad == transitionBad &&
                controller.report()->switchGapBad == transitionBad &&
                controller.report()->excluded == candidate && controller.report()->switches == 1 &&
                controller.report()->requestedUs == 120000000 &&
                controller.report()->confirmedUs == 121000000,
            "all enabled workers acknowledged but trial did not start");
    if (test == Trial::NdiOnlyWithFeedback) {
        ++state.engine.modules[0].nacks;
        advance(60, 20);
        require(controller.report()->validationWindows == 0,
                "feedback-contaminated window counted as trial evidence");
    }
    if (test == Trial::Drift)
        loads.front().interruptCycles = 0;
    const auto bad = test == Trial::Regression ? 12u : test == Trial::NoBenefit ? 2u : 0u;
    advance(60, bad);
    require(!controller.report()->rollback && controller.report()->validationWindows < 2,
            "trial resolved after only one window");
    advance(59, bad);
    require(!controller.report()->rollback && controller.report()->validationWindows < 2,
            "trial resolved before the last measurement");
    if (test != Trial::Short)
        advance(1);
    const auto result = controller.report();
    const bool rejected = test == Trial::Regression || test == Trial::NoBenefit ||
                          test == Trial::Drift || test == Trial::TransitionCost;
    if (rejected) {
        const auto reason = test == Trial::Drift        ? "hotspots_changed"
                            : test == Trial::Regression ? "timing_regression"
                                                        : "no_benefit";
        require(result->rollback && std::string_view(result->lastRollback) == reason,
                "two windows did not reject an ineffective trial");
        for (unsigned i = 0; i < workers.size(); ++i)
            workers[i].run([&, i](WorkerPlacement &p) {
                const auto role = roles[i];
                if (role != Worker::Ndi) {
                    require(!controller.pending(role), "unaffected worker requested rollback");
                    return;
                }
                require(!controller.switchIfSafe(role, p, 0) && controller.pending(role) &&
                            controller.switchIfSafe(role, p, rt::monotonicUs() + 1000000) &&
                            !controller.pending(role),
                        "rollback ignored worker slack or left stale pending bits");
                checkRestored(controller, role, p);
            });
        advance(299, 2);
        require(std::string_view(controller.report()->reason) == "cooldown" &&
                    !controller.pending(Worker::Ndi),
                "restarted learning during the five-minute cooldown");
        advance(1);
        require(std::string_view(controller.report()->reason) == "learning",
                "controller did not resume learning after rollback");
        if (test == Trial::Regression) {
            advance(60, 2);
            advance(60, 2);
            require(!controller.pending(Worker::Ndi), "retried the rejected range");
        }
    } else if (test != Trial::Short) {
        const auto intervals = state.config.epEnabled ? 13200u : 7200u;
        require(result->validationWindows == 2 && std::string_view(result->reason) == "verified" &&
                    !result->trialSampleBad && !result->trialGapBad &&
                    result->trialSamples == intervals && result->trialGaps == intervals,
                "two clean windows failed to verify or were mixed with baseline/feedback");
    }
    controller.finish(state);
    AdaptivePlacement next;
    next.start(state, {});
    const bool verified = test != Trial::Short && !rejected;
    require(next.report()->reused == verified &&
                next.report()->excluded == (verified ? candidate : std::string{}),
            "next session did not distinguish a verified plan from an incomplete trial");
    if (test == Trial::Verify) {
        std::array<NativeWorker, 3> fresh;
        for (unsigned i = 0; i < fresh.size(); ++i)
            fresh[i].run([&, i](WorkerPlacement &p) {
                p = next.place(roles[i]);
                require(std::string_view(p.status) == (i ? "default" : "soft_applied") &&
                            !p.switchedAtUs,
                        "fresh worker did not immediately reuse the validated plan");
            });
        const auto old = std::filesystem::last_write_time(temp.file) - std::chrono::seconds(10);
        std::filesystem::last_write_time(temp.file, old);
        state = {};
        state.engine.statusAccepted = 1;
        for (unsigned i = 0; i < 60; ++i) {
            state.elapsedUs += 1000000;
            state.sources[0].deviation.count += 60;
            state.engine.globalPacketGapDeviation.count += 60;
            PlacementTest::tick(next, state, loads);
        }
        next.finish(state);
        require(std::filesystem::last_write_time(temp.file) == old,
                "unusable status-traffic window extended the cached plan lifetime");
    }
}

void nativeWorker() {
    std::vector<CpuLane> lanes;
    if (auto reason = WindowsCpuMonitor::topology(lanes)) {
        std::cout << "Native CPU Set operation skipped: " << reason << '\n';
        return;
    }
    if (!CpuAdvisor(lanes).enoughCores()) {
        std::cout << "Too few active physical cores, checked safe fallback\n";
        return;
    }
    SoftPlan plan;
    plan.prepare(lanes, {1});
    require(plan.ids.size() + 1 == lanes.size() &&
                std::find(plan.ids.begin(), plan.ids.end(), lanes[1].id) == plan.ids.end(),
            "group index used as CPU Set ID");
    auto task = std::async(std::launch::async, [&] {
        auto placement = plan.apply();
        require(std::string(placement.status) == "soft_applied", "soft affinity not applied");
        std::vector<ULONG> ids(plan.ids.size());
        ULONG count = 0;
        require(GetThreadSelectedCpuSets(GetCurrentThread(), ids.data(),
                                         static_cast<ULONG>(ids.size()), &count) &&
                    count == ids.size(),
                "CPU Set assignment could not be read back");
        std::sort(ids.begin(), ids.end());
        require(ids == plan.ids, "readback differs from plan");
        require(std::string(plan.apply().status) == "external_cpu_sets",
                "pre-existing assignment overwritten");
        plan.clear(placement);
        require(std::string(placement.status) == "restored" &&
                    GetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0, &count) && count == 0,
                "rollback did not restore process defaults");
    });
    task.get();
    groupRollback(lanes);
    CpuAdvisor fixture(lanes);
    fixture.history().baseline = {6500, 4, 6501, 4, false};
    window(fixture, {0});
    window(fixture, {0});
    if (fixture.eligible(0)) {
        for (auto test :
             {Trial::Verify, Trial::Short, Trial::Timeout, Trial::Regression, Trial::NoBenefit,
              Trial::TransitionCost, Trial::Drift, Trial::NdiOnlyWithFeedback})
            onlineTrial(lanes, test);
        std::cout << "In-session selection, verification, reuse, timeout and cooldown passed\n";
    } else
        std::cout << "First CPU protected by topology, skipping native online selection\n";
    std::cout << "Native worker selected, verified and released CPU Sets on " << lanes.size()
              << " logical processors\n";
}
#endif
} // namespace

int main() {
    try {
        options();
        wakes();
        decision();
        roleSelection();
        history();
#ifdef _WIN32
        nativeWorker();
#endif
        std::cout
            << "Scheduling options, wake controller, topology, profiles and fallback passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
