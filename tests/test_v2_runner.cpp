#include "v2/Runner.h"
#include "v2/RunnerReport.h"
#include "v2/ProducerWait.h"
#include "v2/WorkerPlacement.h"
#include "core/SamplingClock.h"
#include "protocol/V2PacketCodec.h"
#include "sources/AuroraCodec.h"
#include "sources/EpReplayChunk.h"
#include "sources/EpWaveformData.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {
void require(bool x, const char *text) {
    if (!x)
        throw std::runtime_error(text);
}

void fixedSampleLeadProfile() {
    using namespace rt::v2;
    const auto unset = parseFixedSampleLead("");
    require(!unset.invalid && !unset.ndiUs && !unset.epUs, "no override by default");
    const auto pair = parseFixedSampleLead("1750,2000");
    const auto limits = parseFixedSampleLead("80,4000");
    require(pair.ndiUs == 1750 && pair.epUs == 2000 && !pair.invalid &&
                limits.ndiUs == 80 && limits.epUs == 4000,
            "fixed leads preserve stream order and include both limits");
    for (const char *s : {",", "1700", "2000,", ",2000", "1700,0", "79,1250", "2000,4001",
                          "-1,2000", " 1750,2000", "1750,+2000", "1750,2000,80",
                          "1750,2000x", "18446744073709551616,1900"}) {
        const auto bad = parseFixedSampleLead(s);
        require(bad.invalid && !bad.ndiUs && !bad.epUs, "invalid pair rejected atomically");
    }
    ProducerStop stop;
    auto verify = [&](unsigned hz, unsigned fixed, unsigned effective, const char *mode) {
        ProducerWaitStats w;
        ProducerWait wait(stop, w, hz, ProducerWait::Timer::ConditionVariable, 2000, fixed);
        const auto slot = rt::monotonicUs() + 8000;
        std::uint64_t sampled = 0;
        require(wait.until(slot, sampled) && sampled >= slot, "fixed lead keeps original slot");
        require(std::string(w.leadMode) == mode && w.requestedFixedUs == fixed &&
                    w.leadCapUs == effective && w.leadFloorUs == effective && w.leadUs == effective,
                "fixed lead stays fixed, bounded by one eighth of the period");
        std::uint64_t n = 0;
        for (const auto value : w.wakeOvershootBins)
            n += value;
        const auto worstBin = std::min<std::uint64_t>(w.overshootMaxUs / w.WakeBinUs,
                                                     w.wakeOvershootBins.size() - 1);
        require(n == w.timedWaitSlots && (!n || w.wakeOvershootBins[worstBin] == 1),
                "one overshoot observation per completed timed wait");
    };
    verify(60, 1750, 1750, "fixed");
    verify(50, 2250, 2250, "fixed");
    verify(60, 2500, 2083, "period_limited");
    verify(50, 4000, 2500, "period_limited");
    verify(1000, 4000, 125, "period_limited");
    verify(50, 0, 2000, "bounded");
}

void workerPlacementAndSamplingDelays() {
    using namespace rt::v2::runner_detail;
    const auto normal = parseWorkerCpuRequest("");
    require(!normal.mask && !normal.invalid &&
                std::string(placeCurrentWorker(normal).status) == "default",
            "unset CPU request must preserve Windows scheduler defaults");
    for (const auto *text : {"0", "1", "8", "0xFF", "-2", " 15", "15x", "18446744073709551616"}) {
        const auto request = parseWorkerCpuRequest(text);
        require(request.invalid && !request.mask &&
                    std::string(placeCurrentWorker(request).status) == "invalid_mask",
                "reject invalid, overflowing or single-CPU masks without changing affinity");
    }
    require(parseWorkerCpuRequest("3").mask == 3 &&
                parseWorkerCpuRequest("18446744073709551615").mask == UINT64_MAX,
            "allow exact unsigned decimal masks");
    State state;
    auto &d = state.sources[0].delays;
    d.record(5000, 1000, 4100, 5999);
    d.record(5000, 6000, 6020, 6050);
    d.record(15000, 14000, 16000, 16010);
    d.record(25000, 22000, 25999, 27000);
    require(d.onEntry == 1 && d.onWake == 1 && d.afterWake == 1 && d.worstSlotUs == 25000 &&
                d.worstSampleUs == 27000 && d.worstFinalWaitUs == 25999,
            "count each late sample once, including the 1 ms boundary");
    const auto json = report(state);
    require(json.find("\"late_after_final_wait_start\":1") != std::string::npos &&
                json.find("\"prioritize_retries\":false") != std::string::npos &&
                json.find("\"retry_older_frame_served\":0") != std::string::npos &&
                json.find("\"sample_us\":\"27000\"") != std::string::npos &&
                json.find("\"global_packet_gap_worst\":{\"count\":0,\"max_us\":0,\"pair\":null}") !=
                    std::string::npos &&
                json.find("\"global_packet_gap_breakdown\"") != std::string::npos &&
                json.find("\"worker_placement\"") != std::string::npos,
            "publish timing and CPU mask data even without fragment tracing");
}

void initialSubmissionVerdict() {
    rt::v2::runner_detail::State state;
    state.sources[0].kind = "simulation";
    state.sources[0].sampled = 10;
    state.sources[0].built = 10;
    auto &module = state.engine.modules[0];
    auto status = [&] {
        const auto json = rt::v2::runner_detail::report(state);
        const auto begin = json.find("\"id\":\"initial_submission\"");
        require(begin != std::string::npos, "initial submission acceptance row missing");
        const auto row = json.substr(begin, json.find('}', begin) - begin);
        const auto key = row.find("\"status\":\"");
        require(key != std::string::npos, "initial submission status missing");
        const auto start = key + std::string("\"status\":\"").size();
        return row.substr(start, row.find('"', start) - start);
    };
    for (auto completed : {9u, 10u, 11u}) {
        module.initialComplete = completed;
        require(status() == "running", "live in-flight or snapshot skew caused a final verdict");
    }
    module.deadlineMisses = 1;
    require(status() == "fail", "a recorded live deadline miss must fail immediately");
    module.deadlineMisses = 0;
    module.initialIncomplete = 1;
    require(status() == "fail", "a recorded incomplete initial frame must fail");
    module.initialIncomplete = 0;
    state.finished = true;
    require(status() == "fail", "final counter mismatch must remain failed");
    module.initialComplete = 10;
    require(status() == "pass", "fully drained initial submissions must pass");

    state.sources[0].sampled = state.sources[0].built = 5;
    module.accepted = module.initialComplete = 4;
    module.ingressRejectedFrames = 1;
    module.ingressRejectedFragments = 3;
    for (const bool finished : {false, true}) {
        state.finished = finished;
        require(status() == "fail", "admission rejection fails live and final initial submission");
    }
    const auto json = rt::v2::runner_detail::report(state);
    require(json.find("\"ingress_rejected_frames\":1") != std::string::npos &&
                json.find("\"ingress_rejected_fragments\":3") != std::string::npos &&
                json.find("4/5 complete/built") != std::string::npos,
            "rejected frames remain in the built denominator and report their fragment cost");
}

struct Capture {
    std::mutex mutex;
    std::vector<rt::v2::DataPacket> packets;
    std::atomic<unsigned> statuses{0};
    std::atomic<unsigned> receives{0};
    std::atomic<bool> backpressured{false};
    bool failOpen = false;
    bool failSend = false;
    bool failFirstRead = false;
    bool requestFirstFragment = false;
    std::size_t requestAfterPackets = 1;
    std::size_t nackAtPacket = 0;
    bool delayFirstEpFragment = false;
    std::function<void()> onFragment65;
};

// 可控传输替身把报文与错误收集到共享记录中，使会话测试能够观察发包、反馈、异常以及关停顺序。
class Transport : public rt::IUdpTransport {
    std::shared_ptr<Capture> capture_;

  public:
    explicit Transport(std::shared_ptr<Capture> c) : capture_(std::move(c)) {}

    void open(const rt::StreamConfig &) override {
        if (capture_->failOpen)
            throw std::runtime_error("intentional open failure");
    }

    bool send(const std::uint8_t *p, std::size_t n) override {
        if (p[6] == 3) {
            ++capture_->statuses;
            return true;
        }
        auto packet = rt::v2::decodeData(p, n);
        std::lock_guard<std::mutex> lock(capture_->mutex);
        if (capture_->failSend && capture_->packets.size() == 4)
            throw std::runtime_error("intentional send exception");
        if (capture_->delayFirstEpFragment && packet.moduleId == rt::v2::EpModule &&
            packet.fragmentIndex == 0 && !packet.retransmission)
            std::this_thread::sleep_for(std::chrono::milliseconds(21));
        capture_->packets.push_back(std::move(packet));
        if (capture_->packets.size() == 65 && capture_->onFragment65)
            capture_->onFragment65();
        return true;
    }

    bool receive(rt::IncomingDatagram &incoming) override {
        ++capture_->receives;
        if (!capture_->requestFirstFragment || capture_->nackAtPacket ||
            capture_->packets.size() < capture_->requestAfterPackets)
            return false;
        const auto &first = capture_->packets.front();
        const auto nack = rt::v2::encodeNack({first.moduleId, first.frameId, {0}});
        capture_->nackAtPacket = capture_->packets.size();
        incoming.sourceIp = "127.0.0.1";
        incoming.bytes.assign(nack.bytes.begin(), nack.bytes.begin() + nack.size);
        return true;
    }

    rt::SendDisposition submitDatagram(const std::uint8_t *bytes, std::size_t size,
                                       std::uint64_t token) override {
        if (capture_->backpressured.load())
            return rt::SendDisposition::Backpressure;
        return rt::IUdpTransport::submitDatagram(bytes, size, token);
    }

    rt::ReceiveOutcome receiveFeedback(rt::IncomingDatagram &packet) override {
        if (capture_->failFirstRead && !capture_->receives) {
            ++capture_->receives;
            return rt::ReceiveOutcome::Error;
        }
        return rt::IUdpTransport::receiveFeedback(packet);
    }

    std::uint16_t localPort() const override {
        return 54321;
    }

    bool dfEnabled() const override {
        return true;
    }

    std::string lastError() const override {
        return capture_->failFirstRead ? "feedback error example" : "";
    }
};

rt::v2::Session::TransportFactory factory(std::shared_ptr<Capture> c) {
    return [c] {
        return std::make_unique<Transport>(c);
    };
}

class DeviceModel : public rt::aurora::INdiSource {
    unsigned number_ = 0;
    bool delay_;

  public:
    explicit DeviceModel(bool delay) : delay_(delay) {}

    void start(const std::atomic<bool> &) override {}

    rt::aurora::SourceSample read(const rt::aurora::HostClock &clock,
                                  const std::atomic<bool> &stop) override {
        if (delay_)
            for (unsigned i = 0; i < 100 && !stop; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (stop)
            throw std::runtime_error("cancelled source");
        rt::aurora::SourceSample s;
        s.bytes = rt::aurora::generateSample(1, number_ * 8);
        s.reply = rt::aurora::decodeBx(s.bytes);
        s.newSourceFrame = true;
        s.semanticChange = true;
        s.hostReadyUs = clock();
        if (number_++ % 2)
            s.sourceTime = rt::aurora::MappedTime{1000000 + number_ * 25000, 4};
        return s;
    }

    void shutdown() override {}

    std::string kind() const override {
        return "device";
    }

    double actualHz() const override {
        return 40;
    }

    double counterHz() const override {
        return 320;
    }
};

void liveNdiSamplingStatus() {
    using namespace rt::v2;

    // 在第二次设备读取时更新 GUI 配置。此处用同步点，不靠猜测线程运行时间区分新旧帧。
    struct Gate {
        std::promise<void> entered;
        std::shared_future<void> resume;
    };

    class Device final : public DeviceModel {
        std::shared_ptr<Gate> gate_;
        unsigned samples_ = 0;

      public:
        explicit Device(std::shared_ptr<Gate> g) : DeviceModel(false), gate_(std::move(g)) {}

        rt::aurora::SourceSample read(const rt::aurora::HostClock &clock,
                                      const std::atomic<bool> &stop) override {
            if (++samples_ == 2) {
                gate_->entered.set_value();
                if (gate_->resume.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
                    throw std::runtime_error("test timed out updating NDI status");
            }
            auto s = DeviceModel::read(clock, stop);
            s.sourceTime = rt::aurora::MappedTime{1000000 + samples_ * 25000ULL, 4};
            return s;
        }
    };

    auto gate = std::make_shared<Gate>();
    std::promise<void> resume;
    gate->resume = resume.get_future().share();
    auto entered = gate->entered.get_future();
    auto capture = std::make_shared<Capture>();
    capture->requestFirstFragment = true;
    capture->requestAfterPackets = 3;
    Session session(factory(capture), [gate] {
        return std::make_unique<Device>(gate);
    });
    Config c;
    c.epEnabled = false;
    c.frameLimit = 3;
    auto &initialTool = c.initialNdiStatus.tools.try_emplace(1, NdiToolRole::Cs).first->second;
    initialTool.values[2] = 1;
    initialTool.values[3] = 2;
    NdiFrameStatus changed;
    auto &changedTool = changed.tools.try_emplace(1, NdiToolRole::Pfa).first->second;
    changedTool.values[1] = 1;
    changedTool.values[6] = 3;
    session.start(c);
    const bool reached = entered.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    session.setNdiStatus(changed);
    resume.set_value();
    const auto result = session.wait();
    require(reached && result.success && capture->packets.size() == 4,
            "three NDI samples and a delayed NACK must reach the transport");
    // 预检四工具，首帧实为单工具，第二帧长度不变，第三帧从 CS 变为 PFA，前缀长度改变。
    require(ndiPayloadBytes(0, c.initialNdiStatus) != ndiPayloadBytes(0, changed) &&
                result.reportJson.find("\"capacity_checks\":3,") != std::string::npos,
            "NDI must recheck device size or prefix change, and reuse an unchanged budget");
    const auto &packets = capture->packets;
    for (unsigned i = 0; i < 3; ++i) {
        const auto prefix = decodeNdiStatusPrefix(packets[i].payload);
        const auto original = rt::aurora::generateSample(1, i * 8);
        require(!packets[i].retransmission && packets[i].frameId == 1 + i && prefix.status &&
                    packets[i].payload.size() == prefix.bxOffset + original.size() &&
                    std::equal(original.begin(), original.end(),
                               packets[i].payload.begin() + prefix.bxOffset),
                "sampling must preserve the device's original BX including its CRC");
        // 开始读第二帧时已锁定快照；在读取中途提交的整组配置应从下一帧生效。
        const auto &expected = i < 2 ? c.initialNdiStatus : changed;
        const auto &received = prefix.status->tools.at(1);
        require(prefix.status->tools.size() == 1 && received.role == expected.tools.at(1).role &&
                    received.values == expected.tools.at(1).values,
                "each NDI frame must retain the role and values from the start of its sample");
    }
    require(packets[3].retransmission && packets[3].frameId == packets[0].frameId &&
                packets[3].timestampUs == packets[0].timestampUs &&
                packets[3].payload == packets[0].payload,
            "a repaired frame must retain its sampled status even after a live edit");

    auto legacy = std::make_shared<Capture>();
    c.frameLimit = 1;
    c.ndiStatusEnabled = false;
    const auto oldRun = run(c, factory(legacy));
    require(oldRun.success && legacy->packets.size() == 1 &&
                rt::aurora::decodeBx(legacy->packets[0].payload).tools.size() == c.ndiTools,
            "legacy transmission must still send directly decodable bare BX");
}

void statusOnly() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Config c;
    c.ndiEnabled = false;
    c.epEnabled = false;
    c.statusIntervalUs = 10000;
    c.durationUs = 120000;
    auto r = rt::v2::run(c, factory(capture));
    require(r.success, "status-only succeeds");
    require(capture->statuses >= 8, "periodic status must stay active through its duration");
}

// 让生产者阻塞在等待路径时请求停止，核对唤醒和退出，避免测试只覆盖正常到期。
void producerWaitCancellation() {
    using rt::v2::ProducerWait;
    rt::v2::ProducerStop stop;
    std::array<rt::v2::ProducerWaitStats, 2> stats{};
    std::array<std::promise<void>, 2> entered;
    std::array<std::future<bool>, 2> results;
    for (unsigned i = 0; i < 2; ++i) {
        results[i] = std::async(std::launch::async, [&, i] {
            const auto backend =
                i ? ProducerWait::Timer::ConditionVariable : ProducerWait::Timer::Automatic;
            ProducerWait wait(stop, stats[i], 50, backend);
            std::uint64_t sample = 0;
            entered[i].set_value();
            return wait.until(rt::monotonicUs() + 3000000, sample);
        });
    }
    for (auto &ready : entered)
        ready.get_future().wait();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    stop.request();
    for (auto &result : results) {
        require(result.wait_for(std::chrono::seconds(1)) == std::future_status::ready &&
                    !result.get(),
                "stop broadcasts to both the native and fallback timed waits");
    }
    require(stats[0].cancelled == 1 && stats[1].cancelled == 1, "both cancellations counted");

    rt::v2::ProducerWaitStats restarted;
    ProducerWait wait(stop, restarted, 1000);
    std::uint64_t sample = 0;
    require(!wait.until(rt::monotonicUs() + 3000000, sample) && restarted.timedWaitSlots == 0,
            "a stop already issued is observed before arming");
    stop.reset();
    const auto slot = rt::monotonicUs() + 5000;
    require(wait.until(slot, sample) && sample >= slot,
            "after reset keep the absolute slot and never sample early");
    require(restarted.leadFloorUs == 125 && restarted.leadUs == 125 && restarted.leadCapUs == 125,
            "wake margin remains limited to one eighth of the maximum-rate period");
    require(stats[0].leadFloorUs == 2000 && stats[1].leadFloorUs == 2000,
            "50 Hz steady-state wake margin survives prompt timer returns");
    require(wait.usedLeadUs() == 125 && wait.finalWaitUs() <= sample &&
                (!wait.timedWait() || wait.finalWaitUs() == restarted.worstReturnUs),
            "timing metadata must describe this slot, before lead adaptation");
    require(restarted.worstReturnUs >= restarted.worstTargetUs &&
                restarted.overshootMaxUs == restarted.worstReturnUs - restarted.worstTargetUs,
            "wake overshoot timestamps agree");
}

void producerSessionRestart() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Session session(factory(capture));
    rt::v2::Config c;
    c.frameLimit = 1;
    c.epBytes = 1;
    c.epPhaseUs = 1000000;
    c.ndiPhaseUs = c.epPhaseUs;
    session.start(c);
    const auto cutoff = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!capture->receives && session.busy() && std::chrono::steady_clock::now() < cutoff)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    session.stop();
    const auto stopped = session.wait();
    require(stopped.error.empty() && capture->packets.empty(),
            "stop before phased slots produces no frame");
    c.epPhaseUs = 0;
    c.ndiPhaseUs = c.epPhaseUs;
    session.start(c);
    const auto finished = session.wait();
    require(finished.success && capture->packets.size() == 2 &&
                capture->packets[0].moduleId != capture->packets[1].moduleId,
            "restarted session wakes and delivers one original frame from each producer");
    const auto first = finished.reportJson.find("\"producer_wait\":{");
    require(first != std::string::npos &&
                finished.reportJson.find("\"producer_wait\":{", first + 1) != std::string::npos &&
                finished.reportJson.find("\"max_wake_overshoot_us\":") != std::string::npos,
            "both source reports include wait telemetry");
}

void frameHandoffReport() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Session session(factory(capture));
    require(!session.epHandoffExceeded(0), "no handoff maximum before a run");
    rt::v2::Config c;
    c.ndiEnabled = false;
    c.epBytes = 1;
    c.frameLimit = 1;
    c.handoffTrace = true;
    session.start(c);
    const auto result = session.wait();
    require(result.success, "traced one-frame transfer");
    const auto first = result.reportJson.find("\"worst_first_dispatch\":{\"1\":[],\"2\":[{");
    require(first != std::string::npos, "bounded candidates attributed to EP");
    auto stamp = [&](const std::string &key) {
        const auto prefix = "\"" + key + "\":\"";
        const auto at = result.reportJson.find(prefix, first);
        require(at != std::string::npos, "traced event has an observed monotonic timestamp");
        return std::stoull(result.reportJson.substr(at + prefix.size()));
    };
    const auto ready = stamp("ready_us");
    const auto queued = stamp("enqueued_us");
    const auto notify = stamp("notify_issue_us");
    const auto observed = stamp("sender_observed_us");
    const auto dequeued = stamp("dequeued_us");
    const auto submitted = stamp("submitted_us");
    const auto selected = stamp("selected_us");
    const auto attempt = stamp("first_attempt_us");
    require(ready <= queued && queued <= notify, "producer stamps are ordered");
    require(queued <= observed && observed <= dequeued && dequeued <= submitted &&
                submitted <= selected && selected <= attempt,
            "sender observations follow the frame through dispatch");
    const auto max = attempt - ready;
    require(!session.epHandoffExceeded(max) && (!max || session.epHandoffExceeded(max - 1)),
            "exact EP threshold is strict");
    c.handoffTrace = false;
    session.start(c);
    const auto untraced = session.wait();
    require(untraced.success &&
                untraced.reportJson.find("\"handoff_trace\":{\"enabled\":false}") !=
                    std::string::npos &&
                untraced.reportJson.find("\"worst_first_dispatch\"") == std::string::npos &&
                !session.epHandoffExceeded(0),
            "disabled restart clears the traced maximum");
}

// 传输层暂时拒绝接包，直到四个引擎槽和四个邮箱槽都被占用，再检查恢复后的采样下标。
void checkTimedEpBackpressure(rt::v2::Config config) {
    config.frameLimit = 8;
    config.durationUs = 0;
    config.statusIntervalUs = 0;
    for (const bool fast : {false, true}) {
        config.mailboxFastPath = fast;
        config.handoffTrace = !fast;
        auto capture = std::make_shared<Capture>();
        capture->backpressured = true;
        rt::v2::Session session(factory(capture));
        session.start(config);
        bool filled = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (session.busy() && std::chrono::steady_clock::now() < deadline) {
            if (session.snapshot().nextEpId == config.initialEpId + config.frameLimit) {
                filled = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        capture->backpressured = false;
        if (!filled)
            session.stop();
        const auto result = session.wait();
        require(filled && result.success && capture->packets.size() == config.frameLimit &&
                    result.reportJson.find("\"queue_high_water\":4") != std::string::npos &&
                    result.reportJson.find("\"cache_high_water\":4") != std::string::npos,
                "timed EP retains eight groups across the bounded mailbox and engine");
        for (unsigned i = 0; i < config.frameLimit; ++i) {
            const auto &packet = capture->packets[i];
            rt::ep::ReplayChunk chunk;
            require(packet.frameId == config.initialEpId + i && !packet.retransmission &&
                        rt::ep::decodeReplayChunk(packet.payload, chunk) == rt::ep::ChunkKind::Timed &&
                        chunk.firstSample == i * 40 && chunk.sampleCount == 40,
                    "timed EP sends every sampled group once and in order after backpressure");
        }
    }
}

void timedEpStalledTransport() {
    rt::v2::Config config;
    config.ndiEnabled = false;
    config.statusIntervalUs = 0;
    config.frameLimit = 16; // 四个引擎槽和四个邮箱槽填满后，还有后续采样点待读取。
    auto capture = std::make_shared<Capture>();
    capture->backpressured = true;
    rt::v2::Session session(factory(capture));
    session.start(config);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (session.busy() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const bool timedOutOnItsOwn = !session.busy();
    if (!timedOutOnItsOwn) {
        capture->backpressured = false;
        session.stop();
    }
    const auto result = session.wait();
    require(timedOutOnItsOwn && !result.success && !result.error.empty() &&
                result.reportJson.find("\"ended_reason\":\"ep_backpressure_timeout\"") != std::string::npos &&
                capture->packets.empty() && result.nextEpId == config.initialEpId + 8,
            "a bounded timed source reports a stalled transport while its unread samples remain");
    for (const std::string key : {"\"blocked_checks\":", "\"full_mailbox_deferrals\":"}) {
        const auto pos = result.reportJson.find(key);
        require(pos != std::string::npos &&
                    std::stoull(result.reportJson.substr(pos + key.size())) > 0,
                "report cache backpressure separately from deferred sample groups");
    }
}

void timedEpReplay() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("simrt-ep-replay-" + std::to_string(rt::monotonicUs()) + ".bin");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{path};
    rt::Bytes original(392 * 4);
    for (unsigned i = 0; i < 392; ++i)
        rt::writeLe32(original.data() + i * 4, 0x3b000003u + i);
    {
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(original.data()), original.size());
        require(bool(f), "cannot create replay fixture");
    }
    rt::v2::Config c;
    c.ndiEnabled = false;
    c.epReplayFile = path.u8string();
    c.epReplaySampleRateHz = 2000;
    checkTimedEpBackpressure(c);
    c.durationUs = 196000; // EOF falls exactly on this boundary.
    require(rt::v2::epPayloadBytes(c, original.size()) == rt::ep::ReplayHeaderBytes + 160 &&
                rt::v2::epPayloadBytes(c, 4) == rt::ep::ReplayHeaderBytes + 4,
            "preflight measures the largest real chunk, including its header");
    auto capture = std::make_shared<Capture>();
    const auto playback = rt::v2::run(c, factory(capture));
    require(playback.success && capture->packets.size() == 10, "392 samples need ten paced packets");
    rt::Bytes received;
    std::uint64_t stream = 0;
    for (const auto &packet : capture->packets) {
        rt::ep::ReplayChunk chunk;
        require(rt::ep::decodeReplayChunk(packet.payload, chunk) == rt::ep::ChunkKind::Timed,
                "invalid replay header in timed stream");
        if (!stream)
            stream = chunk.streamId;
        require(stream && chunk.streamId == stream && chunk.sampleRateHz == 2000 &&
                    chunk.totalSamples == 392 && chunk.firstSample == received.size() / 4 &&
                    chunk.sampleCount == (chunk.firstSample == 360 ? 32 : 40) &&
                    chunk.isLast() == (chunk.firstSample == 360), "wrong sample sequence or EOF");
        received.insert(received.end(), chunk.payload, chunk.payload + chunk.sampleCount * 4);
    }
    require(received == original && capture->packets.back().timestampUs -
                    capture->packets.front().timestampUs >= 150000,
            "replay bytes changed or emitted well before the sample clock");
    c.epReplaySampleRateHz = 25;
    c.durationUs = 80000;
    capture = std::make_shared<Capture>();
    require(rt::v2::run(c, factory(capture)).success && capture->packets.size() == 2,
            "source rate below packet rate must not send empty or future chunks");
    rt::ep::ReplayChunk last;
    require(rt::ep::decodeReplayChunk(capture->packets.back().payload, last) == rt::ep::ChunkKind::Timed &&
                last.sampleCount == 1 && last.firstSample == 1 && !last.isLast() && last.streamId != stream,
            "shortened playback needs a distinct stream and the actual sample range");
    c.epReplaySampleRateHz = 2000;
    c.durationUs = 12500;
    capture = std::make_shared<Capture>();
    require(rt::v2::run(c, factory(capture)).success && capture->packets.size() == 1 &&
                rt::ep::decodeReplayChunk(capture->packets[0].payload, last) == rt::ep::ChunkKind::Timed &&
                last.sampleCount == 25 && !last.isLast(),
            "duration inside a packet sends only the due prefix");
    c.durationUs = 0;
    c.epReplaySampleRateHz = 0;
    c.frameLimit = 1;
    capture = std::make_shared<Capture>();
    require(rt::v2::run(c, factory(capture)).success && capture->packets.size() == 2,
            "legacy raw replay must send all bytes as one transport frame");
    received = capture->packets.front().payload;
    const auto &tail = capture->packets.back().payload;
    received.insert(received.end(), tail.begin(), tail.end());
    require(received == original &&
                rt::ep::decodeReplayChunk(received, last) == rt::ep::ChunkKind::Raw,
            "legacy raw replay changed the payload");
    auto badHeader = rt::ep::makeReplayChunk(1, 2000, 1, 0, 1);
    badHeader[8]++;
    require(rt::ep::decodeReplayChunk(badHeader, last) == rt::ep::ChunkKind::Invalid,
            "wrong tagged version must not be interpreted as raw float samples");
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char *>(original.data()), 4);
    }
    c.frameLimit = 0;
    c.epReplaySampleRateHz = 2000;
    capture = std::make_shared<Capture>();
    require(rt::v2::run(c, factory(capture)).success && capture->packets.size() == 1 &&
                rt::ep::decodeReplayChunk(capture->packets[0].payload, last) == rt::ep::ChunkKind::Timed &&
                last.isLast() && last.totalSamples == 1,
            "one sample must terminate an otherwise unbounded EP-only run");
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.put('x');
    }
    capture = std::make_shared<Capture>();
    require(!rt::v2::run(c, factory(capture)).success && capture->packets.empty(),
            "incomplete f32 record should never reach the wire");
}

void sampledEpSimulation() {
    rt::v2::Config c;
    c.ndiEnabled = false;
    c.mailboxFastPath = true;
    checkTimedEpBackpressure(c);
    // A 20-ms group has 400 or 401 points, crosses the template boundary and needs two UDP fragments.
    c.epSimulationSampleRateHz = 20025;
    c.durationUs = 55000;
    auto capture = std::make_shared<Capture>();
    const auto result = rt::v2::run(c, factory(capture));
    require(result.success && result.reportJson.find("\"source_kind\":\"simulated_waveform\"") != std::string::npos,
            "default sampled EP source was not used");
    require(result.reportJson.find("\"timed_ep_admission\":{\"checks\":3,\"blocked_checks\":0,"
                                   "\"full_mailbox_deferrals\":0}") != std::string::npos,
            "empty polls must not query the engine on the fast path");
    const std::array<unsigned, 3> counts{400, 401, 300};
    std::size_t offset = 0, packetIndex = 0;
    std::uint64_t stream = 0;
    for (unsigned frame = 0; frame < counts.size(); ++frame) {
        const auto length = rt::ep::ReplayHeaderBytes + counts[frame] * 4;
        rt::Bytes bytes;
        for (unsigned i = 0; i < rt::fragmentCount(length); ++i) {
            require(packetIndex < capture->packets.size(), "missing simulated EP fragment");
            const auto &packet = capture->packets[packetIndex++];
            require(packet.frameId == frame + 1 && packet.frameLength == length &&
                    packet.fragmentIndex == i && packet.fragmentCount == rt::fragmentCount(length),
                    "invalid sampled EP frame boundaries");
            bytes.insert(bytes.end(), packet.payload.begin(), packet.payload.end());
        }
        rt::ep::ReplayChunk chunk;
        require(rt::ep::decodeReplayChunk(bytes, chunk) == rt::ep::ChunkKind::Timed &&
                    chunk.sampleRateHz == c.epSimulationSampleRateHz && chunk.totalSamples == 1101 &&
                    chunk.firstSample == offset && chunk.sampleCount == counts[frame] &&
                    chunk.isLast() == (frame + 1 == counts.size()),
                "sampled EP clock or duration metadata");
        if (!stream)
            stream = chunk.streamId;
        require(chunk.streamId == stream, "simulation reset its stream between frames");
        for (std::size_t i = 0; i < chunk.sampleCount; ++i, ++offset) {
            std::uint32_t expected;
            std::memcpy(&expected, &rt::ep::EcgTemplate[offset % rt::ep::EcgTemplate.size()], sizeof(expected));
            require(rt::readLe32(chunk.payload + 4 * i) == expected,
                    "simulated sample order or float32 encoding changed");
        }
    }
    require(offset == 1101 && packetIndex == capture->packets.size(), "wrong number of samples or packets");

    c.durationUs = 0;
    c.epSimulationSampleRateHz = 25;
    capture = std::make_shared<Capture>();
    rt::v2::Session live(factory(capture));
    live.start(c);
    for (unsigned i = 0; i < 100; ++i) {
        {
            std::lock_guard<std::mutex> lock(capture->mutex);
            if (!capture->packets.empty())
                break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    live.finish();
    rt::ep::ReplayChunk first;
    require(live.wait().success && !capture->packets.empty() &&
                rt::ep::decodeReplayChunk(capture->packets.front().payload, first) == rt::ep::ChunkKind::Timed &&
                first.streamId != stream && first.sampleRateHz == 25 && first.sampleCount == 1 &&
                first.firstSample == 0 && first.totalSamples == rt::ep::OpenEndedSamples && !first.isLast(),
            "unbounded low-rate simulation must start a new live stream with one sample per frame");
}

void fragmentTriggerReport() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() /
                      ("simrt-fragment-trigger-" + std::to_string(stamp) + ".json");

    struct Cleanup {
        std::filesystem::path path;

        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{path};

    auto capture = std::make_shared<Capture>();
    rt::v2::Config c;
    c.frameLimit = 1;
    c.ndiEnabled = false;
    c.epBytes = 3 * 1436;
    bool rejected = false;
    try {
        rt::v2::run(c, factory(capture), {}, {}, path.u8string());
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected && !std::filesystem::exists(path),
            "disabled fragment trigger rejected before launch");
    capture->delayFirstEpFragment = true;
    c.fragmentTrace = true;
    const auto r = rt::v2::run(c, factory(capture), {}, {}, path.u8string());
    require(r.success && std::filesystem::exists(path),
            "standalone EP fragment-span trigger fires");
    std::ifstream trigger(path, std::ios::binary);
    const std::string marker{std::istreambuf_iterator<char>(trigger),
                             std::istreambuf_iterator<char>()};
    for (const auto *json : {&marker, &r.reportJson}) {
        require(json->find("\"handoff_trace\":{\"enabled\":false}") != std::string::npos,
                "handoff stays independently disabled");
        const auto start = json->find("\"fragment_trace\":{\"enabled\":true,");
        require(start != std::string::npos, "fragment trace enabled in marker and final report");
        require(json->find("\"worst_gap_pairs\":{\"global\":{\"count\":2,", start) !=
                        std::string::npos &&
                    json->find("\"1\":{\"count\":0,\"max_us\":0,\"pair\":null}", start) !=
                        std::string::npos &&
                    json->find("\"kind\":\"data\",\"fragment_index\":", start) != std::string::npos,
                "maximum-gap packet identities and empty module stream are published");
#ifdef _WIN32
        require(json->find("\"qpc_frequency_hz\":\"", start) != std::string::npos,
                "fragment-only capture has a calibrated kernel clock");
#endif
        const auto span = json->find("\"span_us\":", start);
        require(span != std::string::npos && std::stoull(json->substr(span + 10)) >= 18000,
                "trigger measures the finalized initial span");
        const auto expectedSpan = std::to_string(std::stoull(json->substr(span + 10)));
        const std::string expectedDistribution =
            "\"span_distribution_by_module\":{\"1\":{\"count\":0,\"p999_us\":0,\"max_us\":0,\"ge_"
            "18000_us\":0},"
            "\"2\":{\"count\":1,\"p999_us\":" +
            expectedSpan + ",\"max_us\":" + expectedSpan + ",\"ge_18000_us\":1}}";
        require(json->find(expectedDistribution, start) != std::string::npos,
                "trigger and final report agree on the per-module span distribution");
        require(json->find("\"call_count\":3,", start) != std::string::npos &&
                    json->find("\"fragment_count\":3,\"fragments\":[", start) !=
                        std::string::npos &&
                    json->find("\"fragment_index\":2,", start) != std::string::npos,
                "all three EP call rows retained");
        require(json->find("\"worst_ndi_ready_to_end\":null", start) != std::string::npos,
                "disabled NDI has no candidate");
    }
}

// 在套接字打开阶段制造失败，检查尚未发送的模块帧号和状态序号仍可用于下一会话。
void preserveIdsOnOpenFailure() {
    auto capture = std::make_shared<Capture>();
    capture->failOpen = true;
    rt::v2::Session session(factory(capture));
    const auto idle = session.snapshot();
    require(!idle.success && idle.nextNdiId == 1 && idle.nextEpId == 1,
            "idle session has an initial snapshot");
    rt::v2::Config c;
    c.initialNdiId = 234;
    c.initialEpId = 345;
    c.initialStatusSequence = 456;
    session.start(c);
    auto r = session.wait();
    require(!r.success, "open failure reported");
    require(r.nextNdiId == 234 && r.nextEpId == 345 && r.nextStatusSequence == 456,
            "failed open cannot reset continuation IDs");
    c.runId = "snapshot-restart";
    c.initialEpId = 789;
    session.start(c);
    const auto restarted = session.snapshot();
    const auto finished = session.wait();
    require(restarted.nextEpId == 789 && finished.nextEpId == 789,
            "restart replaces the previous final snapshot");
    require(restarted.reportJson.find(c.runId) != std::string::npos,
            "restart exposes its own report");
    require(session.snapshot().reportJson == finished.reportJson,
            "final snapshot remains readable after wait");
}

void failedReports() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Config c;
    c.linkMbps = 100;
    c.epBytes = 2097152;
    auto rejected = rt::v2::run(c, factory(capture));
    require(!rejected.success, "impossible capacity rejected");
    require(rejected.reportJson.find("\"effective_link_mbps\":100,") != std::string::npos,
            "rejected preflight must retain actual budget");

    class BadSource : public DeviceModel {
      public:
        BadSource() : DeviceModel(false) {}

        void start(const std::atomic<bool> &) override {
            throw std::runtime_error("intentional source setup error");
        }
    };

    c.linkMbps = 1000;
    c.epBytes = 1;
    c.durationUs = 80000;
    rt::v2::Session session(factory(capture), [] {
        return std::make_unique<BadSource>();
    });
    session.start(c);
    auto result = session.wait();
    const auto begin = result.reportJson.find("\"id\":\"sampling_integrity\"");
    const auto end = result.reportJson.find('}', begin);
    const auto row = result.reportJson.substr(begin, end - begin);
    require(row.find("\"status\":\"fail\"") != std::string::npos,
            "source setup failure must fail acceptance even with zero samples");
    require(!capture->packets.empty() && capture->packets[0].moduleId == 2,
            "source setup failure isolated from EP");
}

// 模拟设备源出错或缺少公共时钟映射，分别核对 NDI 的报告以及其他流的运行情况。
void isolatedDeviceAndUnmapped() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Config c;
    c.epBytes = 1;
    c.durationUs = 180000;
    rt::v2::Session s(factory(capture), [] {
        return std::make_unique<DeviceModel>(false);
    });
    s.start(c);
    auto r = s.wait();
    std::array<unsigned, 2> count{};
    for (const auto &p : capture->packets) {
        ++count[p.moduleId - 1];
        if (p.moduleId == 1)
            require(p.timestampUs < 2000000,
                    "device common timestamp must not be replaced with QPC");
    }
    require(count[0] >= 3 && count[1] >= 7,
            "temporary unmapped NDI must recover while EP continues");
    require(r.reportJson.find("\"unmapped_source_frames\":0") == std::string::npos ||
                count[0] < count[1],
            "unmapped frames accounted");
    require(r.reportJson.find("\"actual_device_hz\":40") != std::string::npos,
            "actual device frequency retained");
}

void fastStopAndException() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Config c;
    c.epBytes = 1;
    rt::v2::Session s(factory(capture), [] {
        return std::make_unique<DeviceModel>(true);
    });
    s.start(c);
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    for (unsigned i = 0; i < 200; ++i)
        s.postStatus({1, 2, 3});
    auto begin = std::chrono::steady_clock::now();
    s.stop();
    auto r = s.wait();
    require(std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(500),
            "Stop cancels independent source and sender promptly");
    require(!s.busy() && r.error.empty(), "normal cancellation is not a source failure");
    require(r.reportJson.find("\"status_ingress\"") != std::string::npos,
            "accepted/rejected/cancelled ingress retained");
    auto failed = std::make_shared<Capture>();
    failed->failSend = true;
    c.ndiEnabled = false;
    c.epBytes = 204800;
    c.frameLimit = 1;
    auto error = rt::v2::run(c, factory(failed));
    require(!error.success && error.error.find("intentional") != std::string::npos,
            "send exception reported");
    require(error.reportJson.find("\"datagrams\":4") != std::string::npos,
            "send exception retains current counts");
    require(error.reportJson.find("\"initial_incomplete\":1") != std::string::npos,
            "send exception accounts unfinished frame");
}

void feedbackReadFailure() {
    auto capture = std::make_shared<Capture>();
    capture->failFirstRead = true;
    rt::v2::Config c;
    c.frameLimit = 1;
    c.ndiEnabled = false;
    c.epBytes = 1;
    auto result = rt::v2::run(c, factory(capture));
    require(!result.success && result.error.find("feedback error example") != std::string::npos,
            "feedback channel error fails a finished run");
    require(result.reportJson.find("\"feedback_read_errors\":1,") != std::string::npos,
            "ordinary empty reads excluded");
    require(result.reportJson.find(
                "\"feedback_empty_polls\":" + std::to_string(capture->receives.load() - 1) + ",") !=
                std::string::npos,
            "failed feedback read excluded from empty poll count");
    require(capture->packets.size() == 1,
            "temporary feedback error does not discard independent initial data");
}

void feedbackDuringPacedFrame() {
    auto capture = std::make_shared<Capture>();
    capture->requestFirstFragment = true;
    rt::v2::Config c;
    c.frameLimit = 1;
    c.ndiEnabled = false;
    c.epBytes = 24 * 1436;
    const auto result = rt::v2::run(c, factory(capture));
    require(result.success && capture->nackAtPacket > 0 && capture->nackAtPacket <= 8,
            "check pending feedback within eight DATA dispatches");
    require(capture->packets.size() == 25 && capture->packets.back().retransmission &&
                capture->packets.back().fragmentIndex == 0,
            "service queued retry after the initial burst");
    require(result.reportJson.find(
                "\"feedback_poll_calls\":" + std::to_string(capture->receives.load()) + ",") !=
                std::string::npos,
            "report counts actual nonblocking receive calls");
}

// 在一帧发送到一半时请求平滑结束，验证已接纳的分片仍有机会排空。
void finishDuringFrame() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Config c;
    c.ndiEnabled = false;
    c.epBytes = 204800;
    rt::v2::Session session(factory(capture));
    capture->onFragment65 = [&] {
        session.finish();
    };
    session.start(c);
    const auto r = session.wait();
    require(r.success && r.reportJson.find("user_finish_drained") != std::string::npos,
            "graceful finish observed during fragment 65");
    require(capture->packets.size() >= 143 && capture->packets.size() % 143 == 0,
            "all admitted frames drained after stop");
    require(capture->packets[142].fragmentIndex == 142 &&
                r.reportJson.find("\"initial_incomplete\":1") == std::string::npos &&
                r.reportJson.find("\"unsent_at_stop\":78") == std::string::npos,
            "tail of the 143-fragment EP frame was transmitted");
}

void statusOnlyFrameBound() {
    rt::v2::Config c;
    c.ndiEnabled = false;
    c.epEnabled = false;
    c.statusIntervalUs = 10000;
    c.frameLimit = 3;
    bool rejected = false;
    try {
        rt::v2::validateConfig(c);
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected, "frames alone cannot terminate a status-only run");
    c.durationUs = 50000;
    rt::v2::validateConfig(c);
    c.durationUs = 0;
    c.frameLimit = 0;
    rt::v2::validateConfig(c);
}

void linkRecovery() {
    auto capture = std::make_shared<Capture>();
    rt::v2::Config c;
    c.ndiEnabled = false;
    c.epEnabled = false;
    c.statusIntervalUs = 20000;
    c.durationUs = 1400000;
    std::atomic<unsigned> observations{0};
    rt::v2::Session session(factory(capture), {}, [&](const rt::v2::Config &) {
        rt::v2::LinkObservation link;
        link.observedAtUs = observations.fetch_add(1) + 1;
        link.mbps = link.observedAtUs == 1 ? 100 : 1000;
        return link;
    });
    session.start(c);
    auto r = session.wait();
    require(r.success && observations >= 2, "live link observed twice");
    require(r.reportJson.find("\"effective_link_mbps\":1000,") != std::string::npos &&
                r.reportJson.find("\"rate_changes\":1,") != std::string::npos,
            "initial observation must not pin a session at 100 Mbps");
    c.pathLimitMbps = 500;
    c.observedLinkMbps = 250;
    require(rt::v2::effectiveMbps(c, 1000) == 250 && rt::v2::effectiveMbps(c, 100) == 100,
            "keep manual caps across renegotiation");
}

void oversizedDeviceReplyOnObservedLink() {
    class GrowingDevice final : public DeviceModel {
        unsigned reads_ = 0;

      public:
        GrowingDevice() : DeviceModel(false) {}

        rt::aurora::SourceSample read(const rt::aurora::HostClock &clock,
                                      const std::atomic<bool> &) override {
            ++reads_;
            rt::aurora::SourceSample sample;
            sample.bytes = rt::aurora::generateSample(reads_ == 1 ? 40 : 255, reads_ * 8);
            sample.hostReadyUs = clock();
            sample.newSourceFrame = true;
            sample.sourceTime = rt::aurora::MappedTime{1000000ULL + reads_ * 25000ULL, 4};
            return sample;
        }
    };

    rt::v2::Config c;
    c.linkMbps = 1000;
    c.ndiTools = 40;
    c.epBytes = 204800;
    c.frameLimit = 4;
    c.statusIntervalUs = 20000;
    auto capture = std::make_shared<Capture>();
    auto link = [](const rt::v2::Config &) {
        rt::v2::LinkObservation value;
        value.observedAtUs = 1;
        value.mbps = 100;
        return value;
    };
    rt::v2::Session session(
        factory(capture),
        [] {
            return std::make_unique<GrowingDevice>();
        },
        link);
    session.start(c);
    const auto result = session.wait();
    require(!result.success && result.error.empty() &&
                result.reportJson.find("NDI observed length fails capacity screening") !=
                    std::string::npos,
            "oversized live BX must fail its source, keep the shared transport running");
    unsigned ndiPackets = 0;
    unsigned finalEpPackets = 0;
    for (const auto &p : capture->packets) {
        if (p.moduleId == 1) {
            ++ndiPackets;
            require(p.frameId == 1, "only the admissible NDI frame is transmitted");
        }
        if (p.moduleId == 2 && p.frameId == 4)
            ++finalEpPackets;
    }
    require(ndiPackets == 2 && finalEpPackets == 143 && capture->statuses > 1,
            "good NDI reply, final complete EP frame and periodic statuses survive the isolated "
            "source error");
}
} // 匿名命名空间结束

int main() {
    try {
        fixedSampleLeadProfile();
        workerPlacementAndSamplingDelays();
        initialSubmissionVerdict();
        liveNdiSamplingStatus();
        statusOnly();
        producerWaitCancellation();
        producerSessionRestart();
        frameHandoffReport();
        timedEpReplay();
        sampledEpSimulation();
        timedEpStalledTransport();
        fragmentTriggerReport();
        preserveIdsOnOpenFailure();
        failedReports();
        isolatedDeviceAndUnmapped();
        fastStopAndException();
        feedbackReadFailure();
        feedbackDuringPacedFrame();
        finishDuringFrame();
        statusOnlyFrameBound();
        linkRecovery();
        oversizedDeviceReplyOnObservedLink();
        std::cout << "V2 runner lifecycle tests passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
