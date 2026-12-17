#include "v2/Engine.h"
#include "protocol/V2PacketCodec.h"
#include "protocol/Checksum.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
#ifdef __linux__
#include <arpa/inet.h>
#include <ifaddrs.h>
#endif
using namespace rt::v2;

namespace {
void require(bool b, const char *text) {
    if (!b)
        throw std::runtime_error(text);
}

PreparedPtr make(unsigned module, unsigned id, std::size_t n = 1437, std::uint64_t sampled = 1000) {
    Frame f;
    f.moduleId = static_cast<std::uint8_t>(module);
    f.frameId = id;
    f.timestampUs = sampled;
    f.bytes.resize(n, 37);
    return prepareFrame(std::move(f), sampled, sampled, sampled);
}

// 用同一静态 EP 负载跨帧取包，与逐帧编码结果比较，检查复用模板时帧号、时间戳及包尾 CRC 的一致性。
void testStaticEpPayload() {
    for (const std::size_t n :
         {std::size_t(1), 2 * rt::PayloadStep, rt::PayloadStep + 1, std::size_t(1) << 20}) {
        Frame frame;
        frame.moduleId = EpModule;
        frame.bytes.resize(n);
        for (std::size_t i = 0; i < n; ++i)
            frame.bytes[i] = static_cast<std::uint8_t>((i * 17 + i / rt::PayloadStep + 3) & 255);
        StaticEpPayload source(frame.bytes);
        const auto beforeWrap = source.sample(UINT32_MAX, 10, 0x1122334455667788ULL);
        const auto afterWrap = source.sample(0, 20, 0x8877665544332211ULL);
        require(beforeWrap->payload == afterWrap->payload,
                "EP frames must share immutable packet storage");
        require(beforeWrap->payload->crc == rt::crc32(frame.bytes),
                "EP template payload ledger CRC");
        // 在产生更新的样本后再次访问旧帧，模拟发送器根据缓存为先前帧补发。
        for (const auto &prepared : {afterWrap, beforeWrap}) {
            frame.frameId = prepared->frameId;
            frame.timestampUs = prepared->timestampUs;
            for (std::uint16_t i = 0; i < frame.fragmentCount(); ++i) {
                for (const bool retry : {false, true}) {
                    const auto actual = prepared->packet(i, retry);
                    const auto expected = encodeData(frame, i, retry);
                    require(actual.size == expected.size &&
                                std::equal(actual.bytes.begin(), actual.bytes.begin() + actual.size,
                                           expected.bytes.begin()),
                            "EP template stamp must equal canonical DATA encoding through wrap, "
                            "tail and NACK");
                }
            }
        }
    }
}

void testPriority() {
    Config c;
    Engine e(c);
    e.submit(make(1, 1));
    e.submit(make(2, 1));
    e.submitStatus({1, 2}, 1000);
    std::vector<rt::Bytes> out;
    std::uint64_t clock = 1000;
    auto send = [&](const auto *p, std::size_t n) {
        out.emplace_back(p, p + n);
        return true;
    };
    auto time = [&] {
        return clock;
    };
    for (unsigned i = 0; i < 5; ++i) {
        require(e.step(clock, send, time), "packet expected");
        clock = std::max(clock + 1, e.nextDueUs());
    }
    require(out[0][6] == 3, "status must go first");
    require(decodeData(out[1].data(), out[1].size()).moduleId == 1, "earlier NDI deadline");
    require(e.snapshot().modules[0].initialComplete == 1 &&
                e.snapshot().modules[1].initialComplete == 1,
            "independent completion");
    Nack n;
    n.moduleId = 2;
    n.frameId = 1;
    n.indices = {0};
    auto nack = encodeNack(n);
    e.feedback(nack.bytes.data(), nack.size, clock);
    e.submit(make(1, 2, 1, clock));
    require(e.step(clock, send, time), "initial pending");
    require(decodeData(out.back().data(), out.back().size()).moduleId == 1,
            "initial ahead of retry");
    clock = std::max(clock + 1, e.nextDueUs());
    e.step(clock, send, time);
    auto p = decodeData(out.back().data(), out.back().size());
    require(p.moduleId == 2 && p.retransmission, "retry correct module");
}

// 用延迟返回的传输完成事件区分提交与完成，检查等待期间的状态、最终计数及停止行为。
void testDelayedCompletion() {
    struct Delayed : rt::IUdpTransport {
        std::uint64_t token = 0;
        bool ready = false;
        bool defer = false;
        std::uint64_t observed = 20300;
        rt::SendDisposition outcome = rt::SendDisposition::Complete;

        void open(const rt::StreamConfig &) override {}

        bool send(const std::uint8_t *, std::size_t) override {
            return false;
        }

        rt::SendDisposition submitDatagram(const std::uint8_t *, std::size_t,
                                           std::uint64_t id) override {
            if (defer)
                return rt::SendDisposition::Backpressure;
            token = id;
            return rt::SendDisposition::Pending;
        }

        bool pollCompletion(rt::SendCompletion &out) override {
            if (!ready || !token)
                return false;
            out = {token, outcome, observed};
            token = 0;
            return true;
        }

        std::size_t inFlight() const noexcept override {
            return token ? 1 : 0;
        }

        bool receive(rt::IncomingDatagram &) override {
            return false;
        }

        std::uint16_t localPort() const override {
            return 0;
        }

        bool dfEnabled() const override {
            return false;
        }

        std::string lastError() const override {
            return {};
        }
    } transport;

    {
        Config config;
        config.prioritizeRetries = true;
        Engine trial(config);
        trial.submit(make(EpModule, 90));
        std::uint64_t now = 1000;
        auto time = [&] { return now; };
        require(trial.stepTransport(now, transport, time), "original in flight");
        const auto packet = encodeNack({EpModule, 90, {1, 0}});
        trial.feedback(packet.bytes.data(), packet.size, now);
        require(trial.snapshot().modules[1].retryQueuedBeforeInitial == 1,
                "an accepted in-flight original is already attempted");
        now = transport.observed = 2000;
        transport.ready = true;
        require(trial.stepTransport(now, transport, time), "finish originals before both repairs");
        transport.defer = true;
        now = 3000;
        require(!trial.stepTransport(now, transport, time) &&
                    !trial.snapshot().modules[1].retryPriorityPasses,
                "backend backpressure must not remove or charge a repair");
        transport.defer = false;
        transport.ready = false;
        require(trial.stepTransport(now, transport, time), "issue first urgent repair");
        const auto repeat = encodeNack({EpModule, 90, {0}});
        trial.feedback(repeat.bytes.data(), repeat.size, now + 1);
        trial.stop();
        const auto stats = trial.snapshot().modules[1];
        require(stats.duplicatePending == 1 && stats.retryPriorityPasses == 1 &&
                    stats.retryCancelled == 2 && !stats.retransmissions,
                "stopping accounts for one pending and one queued repair exactly once");
        transport = Delayed{};
    }

    Engine engine(Config{});
    engine.submit(make(EpModule, 1, 1, 1000));
    auto clock = [] {
        return std::uint64_t{1000};
    };
    require(engine.stepTransport(1000, transport, clock), "submitted first fragment");
    require(!engine.stepTransport(1001, transport, clock), "scheduler revisits pending completion");
    require(!engine.snapshot().modules[1].initialComplete, "pending callback is not completion");
    transport.ready = true;
    engine.stepTransport(20400, transport, clock);
    const auto m = engine.snapshot().modules[1];
    require(m.initialComplete == 1 && m.initialDuration.maxUs == 19300 && m.deadlineMisses == 1,
            "only the real handler timestamp completes or misses the deadline");

    Config c;
    c.fragmentTrace = true;
    for (const bool earlyFailure : {false, true}) {
        Engine traced(c);
        traced.submit(make(EpModule, 1, 1, 1000));
        transport.ready = true;
        transport.observed = earlyFailure ? 1015 : 20300;
        transport.outcome = earlyFailure ? rt::SendDisposition::Failed : rt::SendDisposition::Complete;
        std::uint64_t tick = 1000;
        auto observedClock = [&] {
            const auto now = tick;
            tick += 10;
            return now;
        };
        require(traced.stepTransport(1000, transport, observedClock), "traced asynchronous submit");
        const auto span = traced.snapshot().worstFragmentSpan[1];
        require(span && span->fragments.size() == 1, "one asynchronous original retained");
        const auto &p = span->fragments.front();
        require(p.pendingCompletion && p.success == !earlyFailure && p.callStartUs == 1010 &&
                    p.submitReturnUs == 1020 && p.endUs == transport.observed &&
                    span->ownCallUs == transport.observed - p.callStartUs,
                "submission return cannot replace a late or already-observed completion endpoint");
    }

    for (const bool lastFragment : {false, true}) {
        Engine full(Config{});
        require(full.submit(make(EpModule, 1, lastFragment ? 1 : rt::PayloadStep + 1)),
                "admit original frame");
        for (unsigned id = 2; id <= 4; ++id)
            require(full.submit(make(EpModule, id, 1)), "fill the remaining EP slots");
        std::uint64_t now = 1000;
        auto time = [&] { return now; };
        transport.ready = false;
        transport.outcome = rt::SendDisposition::Complete;
        require(full.stepTransport(now, transport, time) && transport.inFlight() == 1,
                "first original is pending in the transport");
        require(full.canSubmit(EpModule) == lastFragment &&
                    full.submit(make(EpModule, 5, 1)) == lastFragment,
                "retire a pending frame only when its last original is in flight");
        transport.ready = true;
        for (unsigned tick = 0; tick < 8 && (full.pendingInitial() || transport.inFlight()); ++tick) {
            now += 1000;
            transport.observed = now;
            full.stepTransport(now, transport, time);
        }
        const auto stats = full.snapshot().modules[1];
        require(!transport.inFlight() && !full.pendingInitial() && stats.initialComplete == stats.accepted &&
                    stats.accepted == (lastFragment ? 5u : 4u) && !stats.initialIncomplete &&
                    !stats.unsentEvicted && stats.ingressRejectedFrames == (lastFragment ? 0u : 1u),
                "asynchronous completion accounts every admitted frame exactly once");
    }
}

void testBudget() {
    for (unsigned rate : {100u, 1000u, 2500u}) {
        Config c;
        c.linkMbps = rate;
        Engine e(c);
        e.submit(make(2, 1, 204800));
        std::uint64_t clock = 1000;
        unsigned packets = 0;
        auto send = [&](const auto *, std::size_t) {
            ++packets;
            return true;
        };
        while (e.pendingInitial()) {
            if (!e.step(clock, send, [&] {
                    return clock;
                }))
                throw std::runtime_error("scheduler stalled");
            clock = std::max(clock, e.nextDueUs());
        }
        require(packets == 143, "143 EP fragments");
        const auto d = e.snapshot().modules[1].initialDuration;
        require(d.maxUs <= 18000, "capacity timing");
        require(d.maxUs >= (rate == 100    ? 17000
                            : rate == 1000 ? 1700
                                           : 680),
                "selected profile actually paces");
    }
}

// 四个未发送完的帧占满缓存。拒收的第五帧、停止时未发送的分片及取消的补发分别计数。
void testCacheStopAndLate() {
    Config c;
    Engine e(c);
    for (unsigned i = 0; i < 4; ++i)
        require(e.submit(make(1, i)), "admit four original frames");
    require(!e.canSubmit(NdiModule) && !e.submit(make(1, 4)) && e.canSubmit(EpModule),
            "full NDI cache rejects a new NDI frame independently of EP");
    Nack n;
    n.moduleId = 1;
    n.frameId = 0;
    n.indices = {0};
    auto d = encodeNack(n);
    e.feedback(d.bytes.data(), d.size, 1000);
    require(e.snapshot().modules[0].requestedFragments == 1, "oldest admitted NDI is repairable");
    std::uint64_t now = 100000;
    e.step(
        now,
        [](auto *, auto) {
            return true;
        },
        [&] {
            return now;
        });
    require(e.snapshot().worstEvents.front().originalDueUs == 1000,
            "original plan not moved after stall");
    e.stop();
    auto m = e.snapshot().modules[0];
    require(m.accepted == 4 && m.cacheHighWater == 4 && m.initialIncomplete == 4 &&
                m.ingressRejectedFrames == 1 && m.ingressRejectedFragments == 2,
            "rejection is separate from admitted originals");
    require(m.unsentEvicted == 0 && m.unsentAtStop == 7 && m.retryCancelled == 1,
            "stop accounts admitted unsent fragments and queued repair");
}

void testEpProgressUnderOverload() {
    Engine engine(Config{});
    std::uint64_t now = 1000;
    auto sendOne = [&](unsigned frameId, unsigned fragmentIndex) {
        auto send = [&](const std::uint8_t *bytes, std::size_t size) {
            const auto p = decodeData(bytes, size);
            require(p.frameId == frameId && p.fragmentIndex == fragmentIndex && !p.retransmission,
                    "all original fragments stay in order during overload and recovery");
            return true;
        };
        require(engine.step(now, send, [&] { return now; }), "original must progress");
        now += 1000;
    };

    constexpr unsigned slowFrameBytes = 204800;
    const auto fragments = rt::fragmentCount(slowFrameBytes);
    require(engine.submit(make(EpModule, 1, slowFrameBytes)), "admit long EP frame");
    for (unsigned id = 2; id <= 4; ++id)
        require(engine.submit(make(EpModule, id, 1)), "fill EP cache");
    unsigned rejected = 0;
    for (unsigned index = 0; index < fragments; ++index) {
        // 每毫秒发送一片。每 20 ms 又有一帧到达，首帧会跨越多次新帧入槽尝试。
        if (index && index % 20 == 0) {
            require(!engine.canSubmit(EpModule) && !engine.submit(make(EpModule, 5 + rejected)),
                    "protect long partial original from newer EP frames");
            ++rejected;
        }
        sendOne(1, index);
    }
    const auto nextId = 5 + rejected;
    require(engine.canSubmit(EpModule) && engine.submit(make(EpModule, nextId, 1)),
            "admission resumes as soon as the long original finishes");
    for (unsigned id = 2; id <= 4; ++id)
        sendOne(id, 0);
    sendOne(nextId, 0);
    const auto stats = engine.snapshot().modules[1];
    require(rejected > 1 && stats.cacheHighWater == 4 && stats.ingressRejectedFrames == rejected &&
                stats.ingressRejectedFragments == 2 * rejected && stats.accepted == 5 &&
                stats.initialComplete == 5 && !stats.unsentEvicted && !engine.pendingInitial(),
            "sustained overload has bounded storage, exact counters and complete originals");
}

void testCompletedCacheRetention() {
    Engine engine(Config{});
    std::uint64_t now = 1000;
    auto clock = [&] { return now; };
    auto request = [&](unsigned frameId) {
        const auto nack = encodeNack({EpModule, frameId, {0}});
        engine.feedback(nack.bytes.data(), nack.size, now);
    };
    for (unsigned id = 0; id < 4; ++id) {
        require(engine.submit(make(EpModule, id, 1)) &&
                    engine.step(now, [](auto *, auto) { return true; }, clock),
                "complete each original while retaining four repair slots");
        now += 1000;
    }
    request(0);
    require(engine.submit(make(EpModule, 4, 1)), "fifth admission retires oldest completed frame");
    request(0);
    request(1);
    require(engine.step(now, [](auto *, auto) { return true; }, clock), "send latest original");
    now += 1000;
    auto sendRetry = [](const std::uint8_t *bytes, std::size_t size) {
        const auto p = decodeData(bytes, size);
        require(p.frameId == 1 && p.fragmentIndex == 0 && p.retransmission,
                "second-oldest original remains available for repair");
        return true;
    };
    require(engine.step(now, sendRetry, clock), "emit surviving repair");
    const auto stats = engine.snapshot().modules[1];
    require(stats.nacks == 3 && stats.cacheMisses == 1 && stats.retryCancelled == 1 &&
                stats.retransmissions == 1 && stats.cacheHighWater == 4 && !stats.ingressRejectedFrames,
            "only the retired completed frame causes a miss and cancels its queued repair");
}

void testPreflight() {
    Config c;
    require(preflight(c).epBytes == 200, "default simulation: 40 float32 samples and 40-byte header");
    c.epSimulationSampleRateHz = 2013;
    require(preflight(c).epBytes == 204, "simulation budget must cover the longer fractional frame");
    c.epSimulationSampleRateHz = 25;
    c.ndiEnabled = false;
    require(preflight(c).epBytes == 44 && preflight(c).bitsPerSecond == 25 * 8 * wireBytes(44),
            "rates below the frame cadence send one sample at its acquisition rate");
    c.epSimulationSampleRateHz = 17451;
    require(preflight(c).epBytes == 1440 &&
                preflight(c).bitsPerSecond == 8 * (49 * wireBytes(1436) + wireBytes(1440)),
            "one longer group per second crosses the fragment boundary");
    c.ndiEnabled = true;
    c.epBytes = 204800;
    c.linkMbps = 100;
    c.ndiTools = 40;
    auto p = preflight(c);
    // 40 个有效工具，NDI 两片、EP 143 片，每片的协议和线路开销合计 102 字节。
    auto budgetMatches = [](const Preflight &budget, unsigned ndiSize) {
        const double expectedUs = (ndiSize + 204800 + (2 + 143) * 102) * 8.0 / 100;
        return budget.feasible && budget.ndiBytes == ndiSize &&
               std::abs(budget.synchronousWireUs - expectedUs) < 0.000001;
    };
    require(budgetMatches(p, 1691 + 5), "100M empty tool status budget");
    c.initialNdiStatus.tools.try_emplace(4, NdiToolRole::Cs);
    require(budgetMatches(preflight(c), 1691 + 5 + 4), "100M CS status budget");
    c.initialNdiStatus.tools.try_emplace(2, NdiToolRole::Pfa);
    require(budgetMatches(preflight(c), 1691 + 5 + 4 + 7), "100M mixed tool status budget");
    c.ndiStatusEnabled = false;
    require(budgetMatches(preflight(c), 1691), "100M legacy BX budget");
    c.ndiStatusEnabled = true;
    c.ndiTools = 255;
    require(!preflight(c).feasible, "synchronous overload rejected");
    c.linkMbps = 2500;
    c.observedLinkMbps = 100;
    require(effectiveMbps(c) == 100, "local lower link wins");
    c.pathLimitMbps = 50;
    require(effectiveMbps(c) == 50, "path lower cap wins");
}

#ifdef __linux__
void testLinuxLink() {
    Config config;
    config.targetIp = "127.0.0.2";
    config.bindIp = "0.0.0.0";
    const auto loop = observeLink(config);
    require(loop.loopback && !loop.physical && !loop.mbps, "127/8 must not claim wire speed");
    config.targetIp = "127.invalid";
    const auto invalid = observeLink(config);
    require(!invalid.loopback && !invalid.physical && !invalid.mbps, "invalid IPv4 observation");
    ifaddrs *addresses = nullptr;
    require(getifaddrs(&addresses) == 0, "could not enumerate local interfaces");
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> list(addresses, freeifaddrs);
    for (auto *a = addresses; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET)
            continue;
        const auto ip = reinterpret_cast<const sockaddr_in *>(a->ifa_addr)->sin_addr;
        if ((ntohl(ip.s_addr) >> 24) == 127)
            continue;
        char text[INET_ADDRSTRLEN]{};
        require(inet_ntop(AF_INET, &ip, text, sizeof(text)), "IPv4 address conversion");
        config.targetIp = text;
        const auto local = observeLink(config);
        require(local.loopback && !local.physical && !local.mbps, "host-local route is not Ethernet");
        break;
    }
}
#endif

void testLateStatusAndFaults() {
    Config c;
    c.faults.reverseInitial = true;
    c.faults.duplicateFirst.insert(1);
    Engine e(c);
    e.submit(make(2, 3));
    e.submitStatus({7}, 10000);
    std::uint64_t now = 10000;
    std::vector<rt::Bytes> packets;
    auto send = [&](const auto *p, std::size_t n) {
        packets.emplace_back(p, p + n);
        return true;
    };
    e.step(now, send, [&] {
        return now;
    });
    for (unsigned k = 0; k < 3; ++k) {
        now = std::max(now + 1, e.nextDueUs());
        require(e.step(now, send,
                       [&] {
                           return now;
                       }),
                "fault packet");
    }
    require(packets.size() == 4, "duplicate emitted");
    require(decodeData(packets[1].data(), packets[1].size()).fragmentIndex == 1, "reverse first");
    require(decodeData(packets[2].data(), packets[2].size()).fragmentIndex == 1,
            "duplicate fragment");
    require(e.snapshot().modules[1].originalPlanLateness.maxUs >= 9000,
            "late status cannot hide original data lateness");
}

void testRetryDuringDelayedAcquisition() {
    Engine engine(Config{});
    engine.submit(make(2, 8, 1));
    std::vector<rt::Bytes> output;
    auto send = [&](const auto *bytes, std::size_t size) {
        output.emplace_back(bytes, bytes + size);
        return true;
    };
    std::uint64_t now = 1000;
    auto clock = [&] {
        return now;
    };
    require(engine.step(now, send, clock), "EP first copy");
    auto request = encodeNack(Nack{2, 8, {0}});
    engine.feedback(request.bytes.data(), request.size, now);
    engine.setNextSample(1, 2000);
    now = 1999;
    require(!engine.step(now, send, clock), "reserve upcoming NDI sample boundary");
    now = 2001;
    require(engine.step(now, send, clock),
            "blocked NDI acquisition must not reserve a full deadline window");
    require(decodeData(output.back().data(), output.back().size()).retransmission,
            "EP retry served");
}

void testInitialDeadlineEvidence() {
    Config c;
    c.handoffTrace = true;
    Engine engine(c);
    std::uint64_t now = 2000;
    auto clock = [&] {
        return now;
    };
    auto send = [](auto *, auto) {
        return true;
    };
    engine.submit(make(2, 77));
    require(engine.step(now, send, clock), "first fragment");
    now = 20001;
    require(engine.step(now, send, clock), "late last fragment");
    auto request = encodeNack(Nack{2, 77, {0}});
    for (unsigned i = 0; i < 40; ++i) {
        engine.feedback(request.bytes.data(), request.size, now);
        now += 1000;
        require(engine.step(now, send, clock), "retry burst");
    }
    auto snapshot = engine.snapshot();
    require(snapshot.initialDeadlineEvents.size() == 1, "independent deadline evidence");
    const auto &event = snapshot.initialDeadlineEvents.front();
    require(event.moduleId == 2 && event.frameId == 77 && event.complete, "late frame identity");
    require(event.plannedSampleUs == 1000 && event.sampleUs == 1000 && event.readyUs == 1000 &&
                event.firstAttemptUs == 2000 && event.endUs == 20001 && event.deadlineUs == 19000 &&
                event.overrunUs() == 1001,
            "deadline event measures preparation and both sends");
    require(event.firstDispatch && event.firstDispatch->readyToFirstUs() == 1000,
            "deadline row retains its own first-dispatch evidence");
    require(snapshot.modules[1].readyToFirst.count == 1,
            "retries must not add first-attempt samples");
}

// 构造 NDI 自身也需分片的场景，验证它与较早到期的 EP 同时就绪时的选包顺序。
void testMultipartNdiBehindEarlierEpDeadline() {
    Config c;
    c.handoffTrace = true;
    c.linkMbps = 1000;
    Engine engine(c);
    constexpr std::uint64_t epSample = 1000;
    constexpr std::uint64_t ndiSample = 4334;
    engine.submit(make(EpModule, 8, 1u << 20, epSample));
    std::uint64_t now = epSample;
    auto clock = [&] {
        return now;
    };
    auto send = [](const auto *, std::size_t) {
        return true;
    };
    auto sendNext = [&] {
        require(engine.step(now, send, clock), "an initial fragment is due");
        if (engine.pendingInitial())
            now = std::max(now + 1, engine.nextDueUs());
    };
    while (now < ndiSample)
        sendNext();
    FrameHandoff handoff;
    handoff.submittedUs = now;
    engine.submit(make(NdiModule, 9, rt::PayloadStep + 1, ndiSample), handoff);
    while (engine.pendingInitial())
        sendNext();

    auto snapshot = engine.snapshot();
    const auto &ndi = snapshot.worstFirstDispatch[0].at(0);
    const auto &ep = ndi.headsAtSubmit[1];
    require(ep.moduleId == EpModule && ep.frameId == 8 && ep.deadlineUs == 19000 &&
                ep.nextFragment > 0,
            "record the already running EP with an earlier deadline than NDI");
    require(ndi.intervening.ep == ep.fragmentsRemaining && ndi.intervening.ep > 400 &&
                ndi.intervening.ndi == 0 && ndi.intervening.retry == 0 &&
                ndi.intervening.status == 0,
            "count the EP remainder submitted between NDI admission and selection");
    require(ndi.previousAtSubmit.index + 1 == ep.nextFragment &&
                ndi.previousAtFirst.moduleId == EpModule && ndi.previousAtFirst.frameId == 8 &&
                ndi.previousAtFirst.index == 730,
            "retain the preceding fragments at admission and first dispatch");
    require(ndi.selectedUs >= handoff.submittedUs && ndi.firstAttemptUs == ndi.selectedUs &&
                ndi.readyToFirstUs() > 5000 && ndi.readyToFirstUs() < 6500,
            "multi-fragment NDI retains packet-boundary EDF");
    require(snapshot.modules[0].readyToFirst.maxUs == ndi.readyToFirstUs() &&
                snapshot.modules[0].deadlineMisses == 0 && snapshot.modules[1].deadlineMisses == 0,
            "multi-millisecond arbitration delay is visible even within both deadline limits");
}

// 将 EP 截止设为 19000 微秒、NDI 设为 19051 微秒，复现观测到的 51 微秒差距。
struct EpNdiBoundary {
    Engine engine;
    std::uint8_t module = 0;
    std::uint32_t frame = 0;
    std::uint16_t index = 0;
    bool retry = false;

    explicit EpNdiBoundary(Config c = {}) : engine(c) {
        engine.submit(make(EpModule, 217, 1u << 20, 1000));
    }

    void ndi(unsigned id, std::uint64_t planned, std::uint64_t sampled = 4051) {
        Frame f{NdiModule, id, sampled, rt::Bytes(179, 37)};
        engine.submit(prepareFrame(std::move(f), planned, sampled, sampled));
    }

    void sendAt(std::uint64_t now) {
        auto send = [&](const std::uint8_t *bytes, std::size_t size) {
            if (bytes[6] == StatusType) {
                module = StatusModule;
                return true;
            }
            const auto p = decodeData(bytes, size);
            module = p.moduleId;
            frame = p.frameId;
            index = p.fragmentIndex;
            retry = p.retransmission;
            return true;
        };
        require(engine.step(now, send,
                            [&] {
                                return now;
                            }),
                "expected one eligible packet");
    }

    void prefix(unsigned count, std::uint64_t first, std::uint64_t last) {
        for (unsigned i = 0; i < count; ++i) {
            sendAt(first + (last - first) * i / (count - 1));
            require(module == EpModule && frame == 217 && index == i && !retry,
                    "original EP prefix in order");
        }
    }
};

void testSingleNdiWithEpSlack() {
    EpNdiBoundary f;
    f.prefix(197, 1000, 4136);
    f.ndi(7, 3300);
    f.ndi(8, 3300);
    require(f.engine.submitStatus({1}, 4140), "status queued");
    f.sendAt(4140);
    require(f.module == StatusModule, "immediate status keeps first priority");
    auto nack = encodeNack(Nack{EpModule, 217, {0}});
    f.engine.feedback(nack.bytes.data(), nack.size, 4141);
    f.sendAt(4152);
    require(f.module == NdiModule && f.frame == 7 && f.index == 0,
            "oldest single-fragment NDI takes one EP boundary");
    for (unsigned i = 197; i < 731; ++i) {
        f.sendAt(4168 + (i - 197) * 16);
        require(f.module == EpModule && f.index == i && !f.retry,
                "remaining 534 originals stay ordered; one yield per EP");
    }
    f.sendAt(13000);
    require(f.module == NdiModule && f.frame == 8, "same-module NDI FIFO preserved");
    f.sendAt(13020);
    require(f.module == EpModule && f.retry && f.index == 0, "retry stays behind initial frames");
    const auto stats = f.engine.snapshot().modules;
    require(stats[0].deadlineMisses == 0 && stats[1].deadlineMisses == 0,
            "both deadlines met in the slack fixture");
}

void testSingleNdiProtection() {
    for (auto planned : {3997u, 3300u}) {
        EpNdiBoundary slow;
        slow.prefix(197, 1013, 7502);
        // 第一个计划锚点对应实测值。第二个取更早时刻，用于单独观察服务速率的影响，
        // 排除计划边界保护的干扰。
        slow.ndi(7, planned);
        slow.sendAt(7934);
        require(slow.module == EpModule && slow.index == 197,
                "197 fragments in 6921 us cannot budget the remaining 534");
    }

    EpNdiBoundary anchored;
    anchored.prefix(197, 1000, 4136);
    anchored.ndi(7, 4051);
    anchored.sendAt(4152);
    require(anchored.module == EpModule, "no artificial forward jump of the original EP schedule");

    EpNdiBoundary slowerLink;
    slowerLink.prefix(197, 1000, 4136);
    slowerLink.ndi(7, 3300);
    slowerLink.engine.setEffectiveMbps(100, 4152);
    slowerLink.sendAt(4152);
    require(slowerLink.module == EpModule,
            "current wire budget overrides previously fast observed service");

    Config faults;
    faults.faults.duplicateFirst = {197};
    EpNdiBoundary duplicate(faults);
    duplicate.prefix(197, 1000, 4136);
    duplicate.ndi(7, 3300);
    duplicate.sendAt(4152);
    require(duplicate.module == EpModule && duplicate.index == 197, "fault injection keeps EDF");
    duplicate.sendAt(4168);
    require(duplicate.module == EpModule && duplicate.index == 197,
            "injected duplicate is preserved");
}

void testSingleNdiDeadlineBoundary() {
    EpNdiBoundary f;
    f.prefix(530, 1000, 18986);
    f.ndi(7, 4051);
    f.sendAt(18999);
    require(f.module == EpModule && f.index == 530,
            "one microsecond of EP slack still protects its deadline");
    f.sendAt(19000);
    require(f.module == NdiModule && f.frame == 7,
            "EP deadline reached; observed single NDI cost fits its remaining 51 us");

    EpNdiBoundary late;
    late.prefix(530, 1000, 18986);
    late.ndi(7, 4051);
    late.sendAt(19025);
    require(late.module == EpModule && late.index == 530,
            "a future NDI deadline alone is insufficient for rescue");
    late.sendAt(19051);
    require(late.module == EpModule && late.index == 531,
            "EDF stays active when neither frame can still finish in time");
}

void testFirstDispatchBehindPreviousEp() {
    Config c;
    c.handoffTrace = true;
    c.linkMbps = 1000;
    Engine engine(c);
    constexpr std::uint64_t oldSample = 1000;
    constexpr std::uint64_t newSample = 21000;
    constexpr std::size_t frameBytes = 1u << 20;
    engine.submit(make(EpModule, 217, frameBytes, oldSample));
    // 第 217 帧被延迟服务，使下一次 50 Hz 采样到来时上一帧仍有待发分片。
    std::uint64_t now = 18000;
    std::uint64_t newFirstUs = 0;
    unsigned sent = 0;
    auto clock = [&] {
        return now;
    };
    auto send = [&](const auto *bytes, std::size_t size) {
        const auto packet = decodeData(bytes, size);
        require(packet.moduleId == EpModule && !packet.retransmission, "original EP DATA expected");
        if (sent < 731) {
            require(packet.frameId == 217 && packet.fragmentIndex == sent,
                    "finish old EP fragments in order");
        } else {
            require(sent == 731 && packet.frameId == 218 && packet.fragmentIndex == 0,
                    "new EP starts after old tail");
            newFirstUs = now;
        }
        ++sent;
        return true;
    };
    auto sendDue = [&] {
        require(engine.step(now, send, clock), "one EP fragment due");
        now = engine.nextDueUs();
    };
    for (unsigned i = 0; i < 201; ++i)
        sendDue();
    require(now < newSample, "201 fragments already submitted before the new EP arrives");
    now = newSample;
    FrameHandoff handoff;
    handoff.submittedUs = now;
    engine.submit(make(EpModule, 218, frameBytes, newSample), handoff);
    for (unsigned i = 0; i < 530; ++i)
        sendDue();
    require(sent == 731 && engine.snapshot().modules[1].readyToFirst.count == 1,
            "no first-attempt sample for #218 while draining its predecessor");
    const auto gate = now;
    require(!engine.step(gate - 1, send, clock),
            "respect the final pacing gate after the old EP tail");
    sendDue();

    const auto snapshot = engine.snapshot();
    const auto &events = snapshot.worstFirstDispatch[1];
    const auto found = std::find_if(events.begin(), events.end(), [](const auto &row) {
        return row.frameId == 218;
    });
    require(found != events.end(), "retain the new EP first-attempt row");
    const auto &event = *found;
    const auto &head = event.headsAtSubmit[1];
    require(head.moduleId == EpModule && head.frameId == 217 && head.nextFragment == 201 &&
                head.fragmentsRemaining == 530,
            "identify the same-module backlog at admission");
    require(event.frameId == 218 && event.previousAtSubmit.frameId == 217 &&
                event.previousAtSubmit.index == 200 && event.previousAtFirst.frameId == 217 &&
                event.previousAtFirst.index == 730 && event.intervening.ep == 530,
            "link the new first dispatch to the actual predecessor fragments");
    require(event.selectedUs == gate && event.pacingDueUs == gate &&
                event.firstAttemptUs == newFirstUs &&
                event.readyToFirstUs() == newFirstUs - newSample,
            "first-attempt timestamp agrees with the real first-fragment callback");
    // 在 1 Gbit/s 下，529 个满片加一个短尾片的理论线上耗时为 6512 微秒。
    // 调度器最多允许追赶一个完整报文的时间。
    require(event.readyToFirstUs() >= 6499 && event.readyToFirstUs() <= 6512,
            "remaining EP serialization time");
}

void testFirstDispatchPacingAndRetention() {
    Config c;
    c.handoffTrace = true;
    c.linkMbps = 100;
    Engine engine(c);
    auto send = [](const auto *, std::size_t) {
        return true;
    };
    std::uint64_t now = 1000;
    auto clock = [&] {
        return now;
    };
    engine.submit(make(EpModule, 7, 3 * rt::PayloadStep, now));
    require(engine.step(now, send, clock) && engine.step(now, send, clock),
            "initial allowed catch-up");
    FrameHandoff handoff;
    handoff.submittedUs = now;
    engine.submit(make(NdiModule, 11, 1, now), handoff);
    require(!engine.step(now, send, clock), "pacing blocks immediate selection");
    now = engine.nextDueUs();
    require(engine.step(now, send, clock), "NDI selected when pacing gate opens");
    const auto snapshot = engine.snapshot();
    const auto &ndi = snapshot.worstFirstDispatch[0].at(0);
    require(ndi.pacingDueUs == now && ndi.admissionPacingDueUs > handoff.submittedUs &&
                ndi.selectedUs == now && ndi.intervening.ep == 0,
            "a pacing gate is distinct from extra EP fragment dispatches");

    Engine many(c);
    for (unsigned id = 0; id < 40; ++id) {
        now = (id + 1) * 100000ULL;
        const auto ready = now - (id + 1) * 100;
        for (auto module : {NdiModule, EpModule})
            many.submit(make(module, id, 1, ready));
        require(many.step(now, send, clock), "NDI first dispatch");
        ++now;
        require(many.step(now, send, clock), "EP first dispatch");
    }
    auto ranked = many.snapshot();
    for (unsigned i = 0; i < 2; ++i) {
        require(ranked.modules[i].readyToFirst.count == 40 &&
                    ranked.worstFirstDispatch[i].size() == 32,
                "each module keeps all samples in its histogram and at most 32 event rows");
        for (const auto &event : ranked.worstFirstDispatch[i])
            require(event.frameId >= 8,
                    "retain only the worst ready-to-first values in this module");
    }
    Engine off(Config{});
    off.submit(make(NdiModule, 1, 1, now));
    require(off.step(now, send, clock), "untraced first dispatch");
    auto untraced = off.snapshot();
    require(untraced.modules[0].readyToFirst.count == 0 && untraced.worstFirstDispatch[0].empty(),
            "handoff diagnostics are opt-in");
}

void testFragmentSpanPartition() {
    Config c;
    c.fragmentTrace = true;
    c.faults.duplicateFirst = {0};
    c.faults.dropFirst = {1, 3};
    Engine engine(c);
    engine.submit(make(EpModule, 8, 4 * rt::PayloadStep, 1000));
    std::uint64_t tick = 0;
    auto clock = [&] {
        return tick++;
    };
    auto send = [&](const std::uint8_t *data, std::size_t size) {
        tick += 10;
        if (data[6] == StatusType)
            return true;
        auto p = decodeData(data, size);
        // 传输后端确实被调用并返回失败，和注入丢弃分别计数。
        return p.moduleId != EpModule || p.fragmentIndex != 2;
    };
    auto dispatch = [&](std::uint64_t when) {
        tick = when;
        require(engine.step(when, send, clock), "trace fixture dispatch");
    };
    dispatch(1000); // 首发 EP 第 0 片。
    dispatch(1100); // 注入 EP 第 0 片的重复包。
    engine.submitStatus({1}, 1200);
    dispatch(1200); // 状态包插入数据流。
    dispatch(1300); // 注入丢弃 EP 第 1 片。
    engine.submit(make(NdiModule, 9, 1, 1100));
    dispatch(1500); // NDI 的截止时刻早于 EP。
    const auto pending = engine.snapshot();
    require(pending.worstNdiWait && pending.worstNdiWait->frameId == 9 && !pending.worstNdiWaitEp &&
                !pending.worstFragmentSpan[1],
            "never publish a mutable partial EP span");
    dispatch(1700); // EP 第 2 片实际调用传输层并失败。
    dispatch(1900); // EP 第 3 片由注入规则丢弃。
    const auto final = engine.snapshot();
    require(final.worstFragmentSpan[1] != nullptr, "retain a finalized EP span");
    const auto &ep = *final.worstFragmentSpan[1];
    require(final.worstNdiWaitEp == final.worstFragmentSpan[1] &&
                final.worstNdiReadyToEnd == final.worstNdiWait && !pending.worstNdiWaitEp,
            "publish matching EP after completion without mutating an older snapshot");
    require(!ep.complete && ep.fragments.size() == 4 && ep.callCount == 2 && ep.spanUs() == 901,
            "all original attempts, including dropped and failed, contribute to the observed span");
    require(final.fragmentSpanDistribution[1].count == 1 &&
                final.fragmentSpanDistribution[1].maxUs == 901,
            "a finished series of original attempts contributes even when a transport call fails");
    require(ep.beforeFirstCallUs == 1 && ep.ownCallUs == 22 && ep.betweenCallsUs == 689 &&
                ep.afterLastCallUs == 189,
            "exact partition into pre-call, actual transport calls, between-call gaps and trailing "
            "drop");
    require(ep.fragments[0].callStartUs == 1001 && ep.fragments[0].endUs == 1012 &&
                ep.fragments[0].success && !ep.fragments[1].called && ep.fragments[2].called &&
                !ep.fragments[2].success && !ep.fragments[3].called,
            "actual transport timestamps exclude injected drops and include failed real calls");
    for (const auto &fragment : ep.fragments)
        require(!fragment.pendingCompletion &&
                    fragment.submitReturnUs == (fragment.called ? fragment.endUs : 0),
                "immediate success and failure reuse return time; injected drops have no return");
    require(ep.intervening.ndi == 1 && ep.intervening.ep == 0 && ep.intervening.status == 1 &&
                ep.intervening.retry == 0 && ep.intervening.duplicate == 1,
            "disjoint foreign dispatch counts");
    std::uint64_t pacing = 0;
    for (std::size_t i = 1; i < ep.fragments.size(); ++i) {
        const auto &row = ep.fragments[i];
        const auto previous = ep.fragments[i - 1].endUs;
        const auto expected = std::clamp(row.pacingDueUs, previous, row.attemptUs) - previous;
        require(row.index == i && row.pacingGapUs == expected,
                "pacing bound clipped to this attempt gap");
        pacing += expected;
    }
    require(ep.pacingGapUs == pacing, "per-fragment bounds sum to the frame bound");
    require(engine.snapshot().worstFragmentSpan[1] == final.worstFragmentSpan[1],
            "periodic snapshots share the finalized interval list");
}

void testFragmentTraceLimits() {
    Config c;
    c.fragmentTrace = true;
    c.faults.dropAlways = {0, 1};
    Engine drops(c);
    drops.submit(make(EpModule, 1, 2 * rt::PayloadStep, 1000));
    auto noSend = [](const auto *, std::size_t) -> bool {
        throw std::runtime_error("unexpected real send");
    };
    for (std::uint64_t t : {1000ULL, 1050ULL})
        require(drops.step(t, noSend,
                           [&] {
                               return t;
                           }),
                "injected drop");
    auto failed = drops.snapshot().worstFragmentSpan[1];
    require(failed && !failed->complete && failed->callCount == 0 && failed->ownCallUs == 0 &&
                failed->betweenCallsUs == 0 && failed->beforeFirstCallUs == 50 &&
                failed->afterLastCallUs == 0,
            "all-dropped span needs no call timestamp");

    c.faults = {};
    Engine large(c);
    large.submit(make(EpModule, 2, rt::MaxFrameBytes, 2000));
    std::uint64_t now = 2000;
    while (large.pendingInitial()) {
        require(large.step(
                    now,
                    [](auto *, auto) {
                        return true;
                    },
                    [&] {
                        return now;
                    }),
                "maximum frame dispatch");
        now = large.nextDueUs();
    }
    auto full = large.snapshot().worstFragmentSpan[1];
    require(full && full->complete &&
                full->fragments.size() == rt::fragmentCount(rt::MaxFrameBytes) &&
                std::size_t(full->fragments.back().index) + 1 == full->fragments.size(),
            "no truncation at the 2 MiB frame limit");
    Engine off(Config{});
    off.submit(make(NdiModule, 1, 1, 1000));
    unsigned reads = 0;
    require(off.step(
                1000,
                [](auto *, auto) {
                    return true;
                },
                [&] {
                    ++reads;
                    return 1000;
                }),
            "untraced send");
    const auto untraced = off.snapshot();
    require(reads == 2 && !untraced.worstFragmentSpan[0] &&
                untraced.fragmentSpanDistribution[0].count == 0 &&
                !untraced.worstPacketGaps[0].current.kind,
            "opt-out preserves the two clock reads and records no span samples");
}

void testFragmentSpanDistribution() {
    Config c;
    c.fragmentTrace = true;
    Engine engine(c);
    std::uint64_t now = 30000;
    auto singleFrame = [&](std::uint8_t module, unsigned id, std::uint64_t duration) {
        engine.submit(make(module, id, 1, now));
        const auto start = now;
        auto send = [&](auto *, auto) {
            now += duration;
            return true;
        };
        require(engine.step(start, send,
                            [&] {
                                return now;
                            }),
                "submit timed one-fragment frame");
        now += 30000;
    };
    for (unsigned i = 0; i < 998; ++i)
        singleFrame(NdiModule, i, 50);
    singleFrame(NdiModule, 998, 17999);
    singleFrame(NdiModule, 999, 18001);
    singleFrame(EpModule, 1, 17999);
    singleFrame(EpModule, 2, 18000);
    singleFrame(EpModule, 3, 18001);
    engine.submit(make(EpModule, 4, rt::PayloadStep + 1, now));
    require(engine.step(
                now,
                [](auto *, auto) {
                    return true;
                },
                [&] {
                    return now;
                }),
            "partially submit a fourth EP frame");
    engine.stop();
    const auto distributions = engine.snapshot().fragmentSpanDistribution;
    const auto &ndi = distributions[0];
    require(ndi.count == 1000 && ndi.p999Us == 18000 && ndi.maxUs == 18001 && ndi.overLimit == 1,
            "NDI P99.9 uses all observations and the 100 us histogram bucket");
    const auto &ep = distributions[1];
    require(ep.count == 3 && ep.p999Us == 18001 && ep.maxUs == 18001 && ep.overLimit == 2,
            "include exact 18 ms in EP threshold, excluding the partially attempted frame");
}

void testRepairScheduling() {
    // 首发剩两片时先收到尾部请求。随后又有九片已尝试的首发需要补发。
    for (bool reverse : {false, true}) {
        Config c;
        c.prioritizeRetries = true;
        c.faultModule = EpModule;
        c.faults.reverseInitial = reverse;
        Engine engine(c);
        require(engine.submit(make(EpModule, 17, 11 * rt::PayloadStep)), "eleven originals");
        std::uint64_t now = 1000;
        auto index = [&](unsigned i) { return static_cast<std::uint16_t>(reverse ? 10 - i : i); };
        auto send = [&](unsigned i, bool retry) {
            require(engine.step(now, [&](const auto *p, std::size_t n) {
                        auto d = decodeData(p, n);
                        require(d.fragmentIndex == index(i) && d.retransmission == retry,
                                "repair class, order or fairness");
                        return true;
                    }, [&] { return now; }), "packet available");
            now += 100;
        };
        for (unsigned i = 0; i < 9; ++i)
            send(i, false);
        auto request = encodeNack({EpModule, 17, {index(9), index(10)}});
        engine.feedback(request.bytes.data(), request.size, now);
        send(9, false);
        send(10, false);
        request = encodeNack({EpModule, 17,
                              {index(0), index(1), index(2), index(3), index(4), index(5),
                               index(6), index(7), index(8)}});
        engine.feedback(request.bytes.data(), request.size, now);
        for (unsigned i : {0, 1, 2, 3, 4, 5, 6, 7, 9, 8, 10})
            send(i, true);
        const auto m = engine.snapshot().modules[1];
        require(m.retryQueuedBeforeInitial == 2 && m.retryEarlyServed == 2 &&
                    m.retryPriorityPasses == 9 && m.retryHighWater == 11 &&
                    m.retransmissions == 11 && !m.retryCancelled && engine.nextDueUs() == UINT64_MAX,
                "both repair classes drain and count once");
    }
    Config config;
    config.prioritizeRetries = true;
    Engine engine(config);
    engine.submit(make(EpModule, 4, 3 * rt::PayloadStep));
    unsigned lastIndex = 0;
    auto send = [&](std::uint64_t t) {
        require(engine.step(t, [&](const auto *p, std::size_t n) {
                    lastIndex = decodeData(p, n).fragmentIndex;
                    return true;
                }, [&] { return t; }), "dispatch calibration packet");
    };
    send(1000);
    auto request = encodeNack({EpModule, 4, {1, 2}});
    engine.feedback(request.bytes.data(), request.size, 1100);
    send(3000);
    send(3100);
    request = encodeNack({EpModule, 4, {2, 2}});
    engine.feedback(request.bytes.data(), request.size, 4000);
    send(5000);
    auto m = engine.snapshot().modules[1];
    require(lastIndex == 2 && m.retryPromoted == 1 && m.duplicatePending == 2 &&
                m.retryWait.maxUs == 3900 && m.retransmissions == 1,
            "repeated request promotes once without rewriting the original request time");
    send(8000);
    require(lastIndex == 1 && engine.nextDueUs() == UINT64_MAX, "remaining early request");
    engine.submit(make(NdiModule, 1, 1, 12000));
    send(12000);
    const auto snap = engine.snapshot();
    const auto &g = snap.gapBreakdown;
    require(g.fragmentedInitials == 1 && g.initialToRetry == 1 && g.retryToRetry == 1 &&
                g.retryToInitial == 1 && !g.statusOrDuplicate && g.otherPairs == 4 &&
                snap.globalGapViolations == 4,
            "every mixed interval belongs to one class even without tracing");
    const auto &peak = snap.worstPacketGaps[0];
    require(peak.previous.kind && std::string(peak.previous.kind) == "retry" &&
                peak.previous.id == 4 && peak.previous.index == 1 &&
                peak.previous.sampleUs == 1000 && peak.previous.planUs == 1100 &&
                peak.previous.startUs == 8000 && peak.current.id == 1 &&
                peak.current.moduleId == NdiModule && peak.current.startUs == 12000 &&
                peak.actualUs == 4000 && peak.expectedUs == 10900 && peak.deviationUs == 6900,
            "a compressed retry-to-initial interval preserves both original anchors");
}

void testOlderFrameRepair() {
    // 老帧跨 32 位回绕，同一个 NACK 的重复片号不能冒充后续反馈。
    for (bool enable : {false, true})
        for (bool renewed : {false, true})
            for (bool sameModule : {false, true}) {
                Config config;
                config.prioritizeRetries = enable;
                Engine engine(config);
                constexpr std::uint32_t old = UINT32_MAX;
                const auto next = sameModule ? EpModule : NdiModule;
                std::uint64_t now = 1000;
                auto send = [&](unsigned stream, unsigned id, unsigned index, bool retry) {
                    require(engine.step(now, [&](const auto *bytes, std::size_t size) {
                                const auto packet = decodeData(bytes, size);
                                require(packet.moduleId == stream && packet.frameId == id &&
                                            packet.fragmentIndex == index &&
                                            packet.retransmission == retry,
                                        "older frame or default FIFO order");
                                return true;
                            }, [&] { return now; }), "expected repair or original");
                    now += 100;
                };
                auto request = [&](const Nack &nack) {
                    const auto packet = encodeNack(nack);
                    engine.feedback(packet.bytes.data(), packet.size, now);
                };
                require(engine.submit(make(EpModule, old)), "old two-fragment frame");
                send(EpModule, old, 0, false);
                request({EpModule, old, {0, 0, 1}});
                send(EpModule, old, 1, false);
                if (renewed)
                    request({EpModule, old, {0}});
                require(engine.submit(make(next, 0, 1)), "following frame");
                send(next, 0, 0, false);
                request({next, 0, {0}});
                send(EpModule, old, 0, true);
                const bool pass = enable && (renewed || !sameModule);
                if (pass)
                    send(next, 0, 0, true);
                send(EpModule, old, 1, true);
                if (!pass)
                    send(next, 0, 0, true);
                const auto s = engine.snapshot();
                const auto &ep = s.modules[EpModule - 1];
                require(ep.retryQueuedBeforeInitial == 1 && ep.duplicatePending == 1u + renewed &&
                            ep.retryEarlyServed == enable &&
                            ep.retryOlderFrameServed == (enable && sameModule && !renewed) &&
                            s.modules[0].retransmissions + ep.retransmissions == 3 &&
                            engine.nextDueUs() == UINT64_MAX,
                        "preserve the older frame only without renewed evidence on that stream");
            }
}

void testRepairCapacityAndRetirement() {
    Config config;
    config.prioritizeRetries = true;
    {
        Engine bounded(config);
        constexpr unsigned fragments = 1100;
        for (unsigned id = 1; id <= 4; ++id) {
            bounded.submit(make(EpModule, id, fragments * rt::PayloadStep));
            if (id == 1)
                require(bounded.step(1000, [](auto *, auto) { return true; }, [] { return 1000; }),
                        "one attempted original");
            for (unsigned start = 0; start < fragments; start += 550) {
                Nack n{EpModule, id, {}};
                for (unsigned i = start; i < start + 550; ++i)
                    n.indices.push_back(static_cast<std::uint16_t>(i));
                const auto req = encodeNack(n);
                bounded.feedback(req.bytes.data(), req.size, 2000);
            }
        }
        bounded.stop();
        const auto m = bounded.snapshot().modules[1];
        require(m.requestedFragments == 4400 && m.retryQueueDrops == 304 &&
                    m.retryHighWater == 4096 && m.retryQueuedBeforeInitial == 4095 &&
                    m.retryCancelled == 4096 && bounded.nextDueUs() == UINT64_MAX,
                "the two repair classes share a single 4096-entry limit");
    }
    Engine e(config);
    e.submit(make(EpModule, 1));
    auto step = [&](std::uint64_t t) {
        require(e.step(t, [](auto *, auto) { return true; }, [=] { return t; }), "original");
    };
    step(1000);
    const auto req = encodeNack({EpModule, 1, {0, 1}});
    e.feedback(req.bytes.data(), req.size, 1100);
    step(1200);
    for (unsigned id = 2; id <= 5; ++id)
        require(e.submit(make(EpModule, id, 1)), "retire completed frame");
    for (unsigned id = 2; id <= 5; ++id)
        step(2000 + id * 100);
    require(e.snapshot().modules[1].retryCancelled == 2 && e.nextDueUs() == UINT64_MAX,
            "retiring one frame removes both repair classes");
}

void testGlobalGapBreakdown() {
    for (bool trace : {false, true}) {
        Config config;
        config.fragmentTrace = trace;
        Engine engine(config);
        auto issue = [&](unsigned id, std::uint64_t planned, std::uint64_t sampled,
                         std::uint64_t sent) {
            Frame f;
            f.moduleId = id % 2 ? EpModule : NdiModule;
            f.frameId = id;
            f.timestampUs = sampled;
            f.bytes.resize(20);
            require(engine.submit(prepareFrame(std::move(f), planned, sampled, sampled)),
                    "accept timing test frame");
            require(engine.step(sent, [](auto *, auto) { return true; }, [sent] { return sent; }),
                    "send timing test frame");
        };
        issue(1, 1000, 1000, 1000);
        issue(2, 11000, 12000, 12000); // 迟采 1 ms，前一个间隔拉长。
        issue(3, 21000, 21000, 21000); // 恢复计划后，下一个间隔缩短。
        issue(4, 31000, 31000, 32000); // 按时采样，迟发 1 ms。
        issue(5, 41000, 41999, 41999); // 与上一包的偏差只差 1 us。
        const auto snapshot = engine.snapshot();
        const auto &g = snapshot.gapBreakdown;
        require(snapshot.globalPacketGapDeviation.count == 4 &&
                    snapshot.globalPacketGapDeviation.overLimit == 3 &&
                    snapshot.globalGapViolations == 3 && g.stretched == 2 && g.compressed == 1 &&
                    g.withLateSample == 2 && g.withoutLateSample == 1 && !g.otherPairs,
                "single-frame data pairs must preserve actual frame timing across streams");
        const auto &p = snapshot.worstPacketGaps[0];
        require(p.previous.id == 1 && p.current.id == 2 &&
                    p.previous.moduleId == EpModule && p.current.moduleId == NdiModule &&
                    p.current.plannedSampleUs == 11000 && p.current.sampleUs == 12000 &&
                    p.actualUs == 11000 && p.expectedUs == 10000 &&
                    p.deviationUs == snapshot.globalPacketGapDeviation.maxUs &&
                    (trace || (snapshot.globalGapViolationPairs.empty() &&
                               !snapshot.worstPacketGaps[EpModule].current.kind &&
                               !p.current.callStartUs && !p.current.submitReturnUs)),
                "retain the first worst pair without enabling full fragment tracing");
    }
}

void testWorstGapPairs() {
    Config c;
    c.fragmentTrace = true;
    c.initialStatusSequence = 91;
    c.faults.duplicateFirst = {0};
    c.faults.dropFirst = {1};
    Engine engine(c);
    engine.submit(make(EpModule, 7, 3 * rt::PayloadStep));
    auto step = [&](std::uint64_t t, bool success = true) {
        auto clock = t;
        require(engine.step(
                    t,
                    [&](auto *, auto) {
                        ++clock;
                        return success;
                    },
                    [&] {
                        return clock;
                    }),
                "gap fixture dispatch");
    };
    step(1000);
    step(1100); // 注入第 0 片的重复包。
    step(1200); // 注入丢弃第 1 片。
    const auto early = engine.snapshot();
    const auto &duplicate = early.worstPacketGaps[0];
    require(early.globalPacketGapDeviation.count == 1 &&
                !early.worstPacketGaps[EpModule].current.kind && duplicate.current.kind &&
                std::string(duplicate.current.kind) == "duplicate" &&
                duplicate.previous.index == 0 && duplicate.actualUs == 100 &&
                duplicate.deviationUs == early.globalPacketGapDeviation.maxUs,
            "global includes duplicate, both scopes exclude injected drop");
    step(1600, false); // 确实调用过的失败发送，在全局流与模块流中都应计数。
    const auto originals = engine.snapshot();
    const auto &ep = originals.worstPacketGaps[EpModule];
    require(originals.modules[1].packetGapDeviation.count == 1 && ep.previous.startUs == 1000 &&
                ep.current.startUs == 1600 && ep.current.endUs == 1601 && ep.previous.id == 7 &&
                ep.previous.index == 0 && ep.current.index == 2 && !ep.current.success &&
                ep.actualUs == 600 && ep.expectedUs == ep.current.planUs - ep.previous.planUs &&
                ep.deviationUs == originals.modules[1].packetGapDeviation.maxUs,
            "module maximum spans non-adjacent originals and records failed attempts");
    const auto nack = encodeNack({EpModule, 7, {1}});
    engine.feedback(nack.bytes.data(), nack.size, 900); // 刻意使用较早的请求时刻作为锚点。
    step(5000);
    require(engine.submitStatus({1}, 900), "queue status with the same original anchor");
    step(15000);
    const auto mixed = engine.snapshot();
    const auto &global = mixed.worstPacketGaps[0];
    const auto &pairs = mixed.globalGapViolationPairs;
    require(mixed.gapBreakdown.otherPairs == 2 && mixed.gapBreakdown.initialToRetry == 1 &&
                mixed.gapBreakdown.statusOrDuplicate == 1 &&
                mixed.gapBreakdown.stretched + mixed.gapBreakdown.compressed == 2,
            "fragment, duplicate, retry and status pairs must not be attributed to sampling");
    require(pairs.size() == 2 && mixed.globalGapViolations == 2 &&
                pairs[0].previous.moduleId == EpModule && pairs[0].previous.id == 7 &&
                pairs[0].previous.index == 2 && !pairs[0].previous.success &&
                pairs[0].previous.callStartUs == 1600 && pairs[0].previous.submitReturnUs == 1601 &&
                pairs[0].current.index == 1 && std::string(pairs[0].current.kind) == "retry" &&
                pairs[1].previous.startUs == pairs[0].current.startUs &&
                pairs[1].current.moduleId == StatusModule && !pairs[1].current.callStartUs,
            "violations preserve adjacent packets, failed sends and original call timing");
    require(mixed.globalPacketGapDeviation.count == 4 && global.previous.moduleId == EpModule &&
                global.previous.index == 1 && global.previous.kind &&
                std::string(global.previous.kind) == "retry" &&
                global.current.moduleId == StatusModule && global.current.id == 91 &&
                std::string(global.current.kind) == "status" && global.expectedUs == 0 &&
                global.actualUs == 10000 &&
                global.deviationUs == mixed.globalPacketGapDeviation.maxUs &&
                mixed.modules[1].packetGapDeviation.count == 1 &&
                !mixed.worstPacketGaps[NdiModule].current.kind,
            "global retry/status boundary preserves original anchors and independent module "
            "population");
    Engine exact(c);
    for (std::uint64_t t : {1000ULL, 2000ULL, 3000ULL}) {
        require(exact.submitStatus({1}, t) && exact.step(
                                                  t,
                                                  [](auto *, auto) {
                                                      return true;
                                                  },
                                                  [&] {
                                                      return t;
                                                  }),
                "exactly paced status fixture");
    }
    const auto tied = exact.snapshot();
    require(tied.globalPacketGapDeviation.count == 2 && tied.globalPacketGapDeviation.maxUs == 0 &&
                tied.worstPacketGaps[0].previous.id == 91 &&
                tied.worstPacketGaps[0].current.id == 92,
            "retain the first valid pair when all deviations are zero");
}

void testGlobalGapViolationRetention() {
    auto run = [](bool trace) {
        Config config;
        config.fragmentTrace = trace;
        Engine engine(config);
        std::uint64_t now = 2000;
        auto dispatch = [&] {
            require(engine.submitStatus({1}, 100), "queue status with fixed anchor");
            require(engine.step(now, [](auto *, auto) { return true; }, [&] { return now; }),
                    "send status for bounded violation trace");
        };
        dispatch();
        now += 999;
        dispatch();
        now += 1000;
        dispatch();
        for (std::size_t i = 0; i < MaxGlobalGapViolationPairs + 4; ++i) {
            now += 1001 + i;
            dispatch();
        }
        return engine.snapshot();
    };
    const auto traced = run(true);
    const auto untraced = run(false);
    const auto &pairs = traced.globalGapViolationPairs;
    require(traced.globalGapViolations == MaxGlobalGapViolationPairs + 5 &&
                pairs.size() == MaxGlobalGapViolationPairs && pairs.front().deviationUs == 1000 &&
                pairs.back().deviationUs == 1000 + MaxGlobalGapViolationPairs - 1 &&
                traced.worstPacketGaps[0].deviationUs == 1000 + MaxGlobalGapViolationPairs + 4,
            "retain first threshold-inclusive violations; worst pair includes overflow");
    const auto &peak = untraced.worstPacketGaps[0];
    require(peak.current.kind && peak.previous.kind &&
                peak.current.moduleId == StatusModule && peak.previous.moduleId == StatusModule &&
                !peak.current.sampleUs && !peak.previous.plannedSampleUs &&
                peak.deviationUs == traced.worstPacketGaps[0].deviationUs &&
                peak.current.id == traced.worstPacketGaps[0].current.id,
            "single peak survives trace overflow with no status sample");
    require(untraced.globalGapViolationPairs.empty() &&
                untraced.globalGapViolations == traced.globalGapViolations &&
                untraced.globalPacketGapDeviation.count == traced.globalPacketGapDeviation.count &&
                untraced.globalPacketGapDeviation.maxUs == traced.globalPacketGapDeviation.maxUs,
            "diagnostics preserve gap population and count when tracing is disabled");
}

void testNdiHandoffInViolationPairs() {
    Config config;
    config.fragmentTrace = true;
    Engine engine(config);
    FrameHandoff handoff;
    handoff.enqueuedUs = 1200;
    handoff.dequeuedUs = 1300;
    engine.submit(make(NdiModule, 5, 1, 1000), handoff);
    auto sendAt = [&](std::uint64_t now) {
        require(engine.step(now, [](auto *, auto) { return true; }, [&] { return now; }),
                "dispatch frame for violation handoff evidence");
    };
    sendAt(2000);
    require(engine.submitStatus({1}, 1000), "queue status after NDI");
    sendAt(5000);
    const auto nack = encodeNack({NdiModule, 5, {0}});
    engine.feedback(nack.bytes.data(), nack.size, 5000);
    sendAt(15000);
    const auto snapshot = engine.snapshot();
    const auto &pairs = snapshot.globalGapViolationPairs;
    require(pairs.size() == 2 && pairs[0].previous.id == 5 &&
                pairs[0].previous.enqueuedUs == 1200 && pairs[0].previous.dequeuedUs == 1300 &&
                !pairs[0].current.enqueuedUs && !pairs[0].current.dequeuedUs &&
                std::string(pairs[1].current.kind) == "retry" &&
                pairs[1].current.enqueuedUs == 1200 && pairs[1].current.dequeuedUs == 1300,
            "both NDI DATA and later retry retain handoff stamps without handoff tracing");
}

void testPreviousEpFramesInViolationPairs() {
    Config config;
    config.fragmentTrace = true;
    Engine engine(config);
    auto sendAt = [&](std::uint64_t now) {
        require(engine.step(now, [](auto *, auto) { return true; }, [&] { return now; }),
                "dispatch packet for previous EP frame trace");
    };
    engine.submit(make(EpModule, 71, 4 * rt::PayloadStep));
    sendAt(1000);
    sendAt(4000);
    const auto active = engine.snapshot();
    require(active.gapPreviousEpFrames.size() == 1 && active.gapPreviousEpFrames[0].awaitingFinalize &&
                !active.gapPreviousEpFrames[0].span,
            "active EP frame does not expose a mutable span");
    sendAt(7000);
    sendAt(10000);
    engine.submit(make(EpModule, 72, 1));
    sendAt(13000);
    require(engine.submitStatus({1}, 1000), "queue status after EP");
    sendAt(16000);
    const auto done = engine.snapshot();
    const auto &pairs = done.globalGapViolationPairs;
    const auto &frames = done.gapPreviousEpFrames;
    require(pairs.size() == 5 && frames.size() == 2 && frames[0].frameId == 71 &&
                frames[0].span && frames[0].span->fragments.size() == 4 &&
                !frames[0].awaitingFinalize && frames[1].frameId == 72 && frames[1].span &&
                frames[1].span->fragments.size() == 1 && !active.gapPreviousEpFrames[0].span,
            "snapshots retain each frozen EP span independently of the worst frame");
    for (const auto &pair : pairs) {
        require(pair.previousEpFrameIndex &&
                    frames.at(*pair.previousEpFrameIndex).frameId == pair.previous.id,
                "each EP pair references the correct distinct frame");
    }
    engine.submit(make(EpModule, 73, 3 * rt::PayloadStep));
    sendAt(19000);
    require(engine.submitStatus({1}, 1000), "queue status while EP is unfinished");
    sendAt(22000);
    engine.stop();
    const auto stopped = engine.snapshot();
    require(!stopped.globalGapViolationPairs.at(5).previousEpFrameIndex &&
                stopped.gapPreviousEpFrames.size() == 3 && stopped.gapPreviousEpFrames[2].frameId == 73 &&
                !stopped.gapPreviousEpFrames[2].awaitingFinalize && !stopped.gapPreviousEpFrames[2].span,
            "non-EP predecessors have no link and a cancelled EP span is explicitly unavailable");
}

void testWorstPacketEventOrder() {
    Engine engine(Config{});
    // 重复评分同时覆盖等分拒绝和并列最小值的替换规则。每次发布后都与截至此处的参考结果核对。
    std::vector<std::pair<std::uint64_t, std::uint64_t>> expected;
    for (unsigned i = 0; i < 128; ++i) {
        const std::uint64_t now = (i + 1) * 1000;
        const std::uint64_t score = ((i * 7 + 9) % 11) * 10;
        require(engine.submitStatus({1}, now - score), "status timing fixture");
        require(engine.step(
                    now,
                    [](auto *, auto) {
                        return true;
                    },
                    [&] {
                        return now;
                    }),
                "status dispatched");
        if (expected.size() < 32) {
            expected.emplace_back(score, now);
        } else {
            auto smallest = std::min_element(expected.begin(), expected.end(),
                                             [](const auto &a, const auto &b) {
                                                 return a.first < b.first;
                                             });
            if (score > smallest->first)
                *smallest = {score, now};
        }
        const auto actual = engine.snapshot().worstEvents;
        require(actual.size() == expected.size(), "bounded packet event size");
        for (std::size_t j = 0; j < expected.size(); ++j) {
            require(actual[j].scoreUs == expected[j].first &&
                        actual[j].sendStartUs == expected[j].second,
                    "preserve packet event ordering and original tie behavior");
        }
    }
    require(engine.nextDueUs() == UINT64_MAX, "idle engine has no next due time");
    const auto unexpectedClock = []() -> std::uint64_t {
        throw std::runtime_error("idle engine read send clock");
    };
    require(!engine.step(
                200000,
                [](auto *, auto) {
                    return true;
                },
                unexpectedClock),
            "idle step stays idle");
}
} // 匿名命名空间结束

int main() {
    try {
        testStaticEpPayload();
        testPriority();
        testDelayedCompletion();
        testBudget();
        testCacheStopAndLate();
        testEpProgressUnderOverload();
        testCompletedCacheRetention();
        testPreflight();
#ifdef __linux__
        testLinuxLink();
#endif
        testLateStatusAndFaults();
        testRetryDuringDelayedAcquisition();
        testInitialDeadlineEvidence();
        testMultipartNdiBehindEarlierEpDeadline();
        testSingleNdiWithEpSlack();
        testSingleNdiProtection();
        testSingleNdiDeadlineBoundary();
        testFirstDispatchBehindPreviousEp();
        testFirstDispatchPacingAndRetention();
        testFragmentSpanPartition();
        testFragmentTraceLimits();
        testFragmentSpanDistribution();
        testRepairScheduling();
        testOlderFrameRepair();
        testRepairCapacityAndRetirement();
        testGlobalGapBreakdown();
        testWorstGapPairs();
        testGlobalGapViolationRetention();
        testNdiHandoffInViolationPairs();
        testPreviousEpFramesInViolationPairs();
        testWorstPacketEventOrder();
        std::cout << "V2 engine tests passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
