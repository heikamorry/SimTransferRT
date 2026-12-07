#include "v2/Receiver.h"
#include "protocol/Checksum.h"
#include "sources/EpReplayChunk.h"
#include <iostream>
#include <stdexcept>
using namespace rt::v2;

namespace {
void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

Frame make(std::uint8_t module, std::uint32_t id, std::size_t bytes, std::uint64_t ts = 10) {
    Frame f;
    f.moduleId = module;
    f.frameId = id;
    f.timestampUs = ts;
    f.bytes.resize(bytes, 42);
    return f;
}

void deliver(Receiver &r, const Frame &f, std::uint16_t i, std::uint64_t now, bool retry = false) {
    auto p = encodeData(f, i, retry);
    r.receive(p.bytes.data(), p.size, now);
}

// 旧模型对象可以串接多条裸 BX。即使尾片先到，也只在完整重组后发布最后一条回复。
void legacyBxObjectReassembled() {
    Receiver receiver(true, [] { return std::uint64_t{110}; });
    auto frame = make(NdiModule, 17, 0);
    frame.bytes = rt::aurora::generateSample(40, 8);
    const auto last = rt::aurora::generateSample(2, 16);
    frame.bytes.insert(frame.bytes.end(), last.begin(), last.end());
    deliver(receiver, frame, 1, 100);
    check(!receiver.snapshot(100).latest[0].frame, "partial legacy BX object was published");
    deliver(receiver, frame, 0, 101, true);
    const auto snapshot = receiver.snapshot(110);
    check(snapshot.modules[0].consumed == 1 && snapshot.latest[0].frame &&
              snapshot.latest[0].frame->bytes == frame.bytes && snapshot.ndi.tools.size() == 2 &&
              snapshot.ndi.tools[1].frameNumber == 16,
          "reassembled legacy BX object or tracking table changed");
}

void reassembledNdiStatusFollowsAcceptedSample() {
    Receiver r(true, [] {
        return std::uint64_t{150};
    });
    const rt::Bytes rawHeader{1, 0, 1, 2, 1, 2, 3, 'H', 'M', 2, 0, 0xa1, 2, 2, 1};
    auto bx = rt::aurora::decodeBx(rt::aurora::generateSample(40, 80));
    bx.tools.front().handle = 0xa1; // 句柄与工具在回复中的顺序刻意不同。
    auto makePayload = [&](std::uint32_t id, const rt::Bytes &header) {
        Frame f{NdiModule, id, 100 + id, header};
        const auto body = rt::aurora::encodeBx(bx);
        f.bytes.insert(f.bytes.end(), body.begin(), body.end());
        return f;
    };
    const auto f = makePayload(8, rawHeader);
    check(f.fragmentCount() == 2, "fixture must require two DATA datagrams");
    deliver(r, f, 1, 100);
    const auto feedback = r.poll(100);
    check(feedback.size() == 1 && decodeNack(feedback[0].bytes.data(), feedback[0].size).indices ==
                                      std::vector<std::uint16_t>{0},
          "receiver must request the lost status-bearing fragment");
    check(!r.latestNdiStatus() && !r.snapshot(100).latest[0].frame, "partial NDI status published");
    auto badData = encodeData(f, 0, true);
    badData.bytes[32] ^= 1; // 保留旧 CRC32，检验外层校验覆盖状态字节。
    r.receive(badData.bytes.data(), badData.size, 101);
    check(r.snapshot(101).invalidPackets == 1 && !r.latestNdiStatus(),
          "corrupt DATA fragment supplied a status");
    deliver(r, f, 0, 102, true);
    const auto s = r.snapshot(102);
    const std::array<std::uint8_t, 7> values{1, 0, 1, 2, 1, 2, 3};
    check(s.modules[0].consumed == 1 && s.ndiStatus && s.ndiStatus->tools.empty() &&
              s.ndiStatus->legacy && s.ndiStatus->legacy->values == values &&
              s.ndiBxOffset == rawHeader.size() && s.latest[0].frame->bytes == f.bytes &&
              s.ndi.tools.size() == 40 && s.ndi.tools[0].handle == 0xa1 &&
              s.ndiStatus->legacy->roles.at(s.ndi.tools[0].handle) == NdiToolRole::Cs &&
              s.ndiStatus->legacy->roles.at(s.ndi.tools[1].handle) == NdiToolRole::Pfa &&
              !s.ndiStatus->legacy->roles.count(s.ndi.tools[2].handle),
          "reassembled status or handle association differs from the accepted pose");

    auto old = makePayload(7, rt::Bytes(7, 0));
    deliver(r, old, 1, 103);
    deliver(r, old, 0, 104, true);
    auto statusPacket = encodeStatus({11, 412, {9, 8, 7}});
    r.receive(statusPacket.bytes.data(), statusPacket.size, 105);
    auto corruptBx = makePayload(9, rt::Bytes(7, 0));
    corruptBx.bytes.back() ^= 1; // 下一步重新编码 DATA 的 CRC32，只让内层 BX CRC16 失败。
    deliver(r, corruptBx, 0, 106);
    deliver(r, corruptBx, 1, 107);
    auto stale = r.snapshot(107);
    check(stale.latest[0].frame->frameId == 8 && stale.ndiStatus &&
              stale.ndiStatus->legacy && stale.ndiStatus->legacy->values == values &&
              stale.modules[0].consumed == 1 &&
              stale.modules[0].businessErrors == 1 && stale.statusApplied == 1 &&
              stale.status.payload == rt::Bytes{9, 8, 7},
          "late, damaged or independent STATUS packet replaced the NDI sample");
    auto legacy = makePayload(10, {});
    deliver(r, legacy, 0, 108);
    deliver(r, legacy, 1, 109);
    check(r.snapshot(109).latest[0].frame->frameId == 10 && !r.latestNdiStatus() &&
              r.latestNdiBxOffset() == 0 && r.latestNdi().tools.size() == 40,
          "legacy sample inherited stale application status");

    NdiFrameStatus byHandle;
    byHandle.tools.try_emplace(0xa1, NdiToolRole::Pfa).first->second.values[6] = 3;
    byHandle.tools.try_emplace(2, NdiToolRole::Pfa).first->second.values[6] = 1;
    byHandle.tools.try_emplace(3, NdiToolRole::Cs).first->second.values[3] = 2;
    std::swap(bx.tools[0], bx.tools[2]); // BX 顺序与前缀的句柄顺序不同。
    const auto perTool = makePayload(11, encodeNdiStatusPrefix(byHandle));
    deliver(r, perTool, 1, 110);
    check(!r.latestNdiStatus(), "a partial sample published tool configuration");
    deliver(r, perTool, 0, 111, true);
    const auto &status = r.latestNdiStatus();
    check(status && !status->legacy && status->tools.size() == 3, "tool-scoped snapshot missing");
    const auto &accepted = r.latestNdi().tools;
    const auto &cs = status->tools.at(accepted[0].handle);
    check(cs.role == NdiToolRole::Cs && cs.values[3] == 2 && !cs.values[6] &&
              status->tools.at(accepted[1].handle).values[6] == 1 &&
              status->tools.at(accepted[2].handle).values[6] == 3 &&
              !status->tools.count(accepted[3].handle),
          "accepted tool values must stay independent of BX order and catheter type");
}

void recoveredReplayChunkKeepsCurrentFrame() {
    Receiver r(false);
    unsigned repairs = 0;
    r.setLateEpConsumer([&](std::shared_ptr<const Frame> frame, std::uint64_t) {
        check(frame->frameId == 12, "late callback admitted an unrelated replay");
        ++repairs;
    });
    auto send = [&](unsigned id, unsigned stream, unsigned first) {
        Frame f{EpModule, id, id, rt::ep::makeReplayChunk(stream, 2000, 120, first, 40)};
        deliver(r, f, 0, id);
    };
    send(13, 2, 80);
    send(12, 2, 40);
    send(11, 1, 0);
    check(repairs == 1 && r.latestEpFrame()->frameId == 13 &&
              r.snapshot(100).modules[1].consumed == 1,
          "history repair must keep the newest live frame and its accounting");
}

Nack unpack(const rt::Datagram &p) {
    return decodeNack(p.bytes.data(), p.size);
}

// 打乱新旧帧抵达顺序，并用环形帧号核对窗口淘汰。靠近整数回绕处也应遵守同一规则。
void testOutOfOrderWindow(std::uint32_t newest) {
    Receiver r(false, [] {
        return 100u;
    });
    for (unsigned distance : {1u, 2u, 3u, 4u, 0u})
        deliver(r, make(2, newest - distance, 1437), 0, 100);
    for (unsigned distance : {3u, 2u, 1u, 0u})
        deliver(r, make(2, newest - distance, 1437), 1, 101);
    const auto stats = r.snapshot(102).modules[1];
    check(stats.completed == 4 && stats.consumed == 4 && stats.expired == 1 &&
              stats.activeFrames == 0,
          "with four slots, evict by frame number including wrap, not arrival order");
}

void testObservedGapDuringBatch() {
    std::uint64_t now = 100;
    Receiver r(false, [&] {
        return now;
    });
    auto read = [&](const Frame &frame, std::uint16_t fragment) {
        const auto packet = encodeData(frame, fragment);
        return r.receiveAndPollObserved(packet.bytes.data(), packet.size, now);
    };
    const auto ep = make(2, 7, 1437);
    check(read(ep, 0).empty(), "ordinary data requests no immediate poll");
    now = 2200;
    // 同一批中 EP 的尾片仍在队列里，且排在一个真实的 NDI 缺口之后。
    const auto ndi = make(1, 1, 3000);
    auto feedback = read(ndi, 1);
    check(feedback.size() == 1 && unpack(feedback[0]).moduleId == 1 &&
              unpack(feedback[0]).indices == std::vector<std::uint16_t>{0},
          "service only the observed NDI gap");
    check(read(ep, 1).empty() && r.poll(now).empty(),
          "queued EP tail wins over overdue tail timer");
    const auto stats = r.snapshot(now).modules[1];
    check(stats.completed == 1 && stats.nackRounds == 0, "no feedback for already queued EP tail");
    now = 12200;
    // 新发现的 NDI 缺口只能触发对应的即时反馈，不能提前推进旧帧的重试定时器。
    feedback = read(make(1, 2, 3000), 1);
    check(feedback.size() == 1 && unpack(feedback[0]).frameId == 2,
          "only new first requests within batch");
    feedback = r.poll(now);
    check(feedback.size() == 1 && unpack(feedback[0]).frameId == 1,
          "older retry runs at batch end");
    r.reset();
    check(read(ep, 0).empty(), "first fragment");
    ++now;
    feedback = read(make(2, 8, 1), 0);
    check(feedback.size() == 1 && unpack(feedback[0]).frameId == 7,
          "new frame reveals older tail immediately");
}

void testQueuedOriginalTailAtThirdRoundExpiry() {
    std::uint64_t now = 100;
    Receiver receiver(false, [&] {
        return now;
    });
    const auto frame = make(2, 7, 1437);
    deliver(receiver, frame, 0, now);
    for (auto due : {2100u, 12100u, 22100u}) {
        now = due;
        const auto requests = receiver.poll(now);
        check(requests.size() == 1, "three scheduled requests for missing EP tail");
        const auto request = unpack(requests.front());
        check(request.moduleId == 2 && request.frameId == 7 &&
                  request.indices == std::vector<std::uint16_t>{1},
              "each round requests the missing EP tail");
    }
    now = 32100;
    // 过期边界两个包都已可读，第一个包暴露真实 NDI 缺片，用来检验后续包是否仍有机会完成重组。
    const auto ndi = encodeData(make(1, 1, 3000), 1);
    const auto gap = receiver.receiveAndPollObserved(ndi.bytes.data(), ndi.size, now);
    check(gap.size() == 1 && unpack(gap.front()).moduleId == 1,
          "handle NDI gap while EP expiry is pending");
    const auto tail = encodeData(frame, 1, false);
    check(receiver.receiveAndPollObserved(tail.bytes.data(), tail.size, now).empty(),
          "read original tail before full timer poll");
    check(receiver.poll(now).empty(), "no further request at batch end");
    const auto stats = receiver.snapshot(now).modules[1];
    check(stats.completed == 1 && stats.consumed == 1 && stats.expired == 0 &&
              stats.activeFrames == 0,
          "a queued original tail completes at the third-round expiry boundary");
    check(stats.nackRounds == 3 && stats.nackPackets == 3 && stats.retries == 0,
          "exactly three NACKs and no retransmitted copy");
}

void testRetryAcceptance() {
    const auto verdict = [](const std::string &json, const std::string &id,
                            const std::string &expected) {
        auto row = json.find("\"id\":\"" + id + "\",\"module_id\":2");
        auto value =
            row == std::string::npos ? row : json.find("\"status\":\"" + expected + "\"", row);
        return value != std::string::npos && value < json.find('}', row);
    };
    Receiver r(false, [] {
        return 0u;
    });
    const auto f = make(2, 1, 1437);
    check(r.nextDeadlineUs() == UINT64_MAX, "empty receiver has no timer deadline");
    deliver(r, f, 0, 100);
    check(r.nextDeadlineUs() == 2100, "2 ms tail deadline");
    r.poll(2101);
    auto json = receiverJson(r.snapshot(2101));
    check(verdict(json, "receiver_retry_timing", "fail") &&
              verdict(json, "receiver_request_lateness", "fail") &&
              verdict(json, "receiver_retry_interval", "not_tested"),
          "first late request must fail even without a second round");
    r.reset();
    deliver(r, f, 0, 100);
    r.poll(2100);
    check(r.nextDeadlineUs() == 12100, "next request is 10 ms after actual first generation");
    json = receiverJson(r.snapshot(2100));
    check(verdict(json, "receiver_retry_timing", "not_tested") &&
              verdict(json, "receiver_request_lateness", "pass"),
          "first request alone cannot establish inter-round spacing");
    r.poll(12100);
    check(r.nextDeadlineUs() == 22100, "third-round deadline");
    json = receiverJson(r.snapshot(12100));
    check(verdict(json, "receiver_retry_timing", "pass") &&
              verdict(json, "receiver_retry_interval", "pass"),
          "observe zero lateness and exact retry interval");
}

void testFragmentOutcomes() {
    Receiver receiver(false, [] {
        return 0u;
    });
    const auto frame = make(2, 7, 3000);
    deliver(receiver, frame, 0, 100);
    deliver(receiver, frame, 0, 110, true); // 补发重复了活动帧中已经收到的分片。
    check(receiver.poll(2100).size() == 1, "idle frame requests the missing tail");
    deliver(receiver, frame, 1, 2200, true); // 补发在首发到达前先填上这个分片位置。
    deliver(receiver, frame, 1, 2201);
    deliver(receiver, frame, 2, 2202);
    deliver(receiver, frame, 1, 2203);
    deliver(receiver, frame, 2, 2204, true);
    const auto stats = receiver.snapshot(2204).modules[1];
    const auto &original = stats.fragmentOutcomes[0];
    const auto &retry = stats.fragmentOutcomes[1];
    check(original.accepted == 2 && original.duplicate == 1 && original.afterComplete == 1 &&
              retry.accepted == 1 && retry.duplicate == 1 && retry.afterComplete == 1,
          "classify first arrivals, active duplicates and packets after completion by copy type");
    check(stats.datagrams == 7 && stats.retries == 3 && stats.duplicates == 2 && stats.late == 2 &&
              stats.consumed == 1 && stats.firstTailIdle == 1 && stats.firstTailNewFrame == 0,
          "fragment outcomes reconcile with original receiver counters");

    // 同模块的新帧先于空闲定时器暴露旧帧尾部的缺失。
    const auto partial = make(2, 8, 1437);
    deliver(receiver, partial, 0, 3000);
    deliver(receiver, make(2, 9, 1), 0, 3001);
    for (auto now : {3001u, 13001u, 23001u, 33001u})
        receiver.poll(now);
    deliver(receiver, partial, 1, 33002);
    deliver(receiver, partial, 1, 33003, true);
    const auto expired = receiver.snapshot(33003).modules[1];
    check(expired.fragmentOutcomes[0].afterExpiry == 1 &&
              expired.fragmentOutcomes[1].afterExpiry == 1 && expired.firstTailNewFrame == 1 &&
              expired.firstTailIdle == 1 && expired.expirySampleCount == 1,
          "expired and completed frames have separate late outcomes");
    const auto &detail = expired.expirySamples[0];
    check(detail.frameId == 8 && detail.received == 1 && detail.total == 2 && detail.rounds == 3 &&
              detail.reason == ExpiryReason::RetryExhausted,
          "expired frame detail retains missing fragment count, rounds and cause");
}

void testTailCauseAfterInteriorGap(bool newerFrameFirst) {
    std::uint64_t now = 100;
    Receiver receiver(false, [&] {
        return now;
    });
    auto read = [&](const Frame &frame, std::uint16_t index) {
        const auto packet = encodeData(frame, index);
        return receiver.receiveAndPollObserved(packet.bytes.data(), packet.size, now);
    };
    const auto frame = make(EpModule, 1, 3 * rt::PayloadStep + 1);
    check(read(frame, 0).empty(), "first fragment starts the assembly");
    now = 101;
    const auto gap = read(frame, 2);
    check(gap.size() == 1 && unpack(gap.front()).indices == std::vector<std::uint16_t>{1},
          "interior gap immediately requests only the known missing fragment");
    if (newerFrameFirst) {
        now = 102;
        check(read(make(EpModule, 2, 1), 0).empty(), "newer frame preserves the pending retry");
    }
    now = 2100;
    check(receiver.poll(now).empty() && receiver.snapshot(now).modules[1].firstTailIdle == 0,
          "idle tail determination waits two milliseconds after the last original");
    now = 2101;
    check(receiver.poll(now).empty(), "idle tail determination preserves the pending retry");
    now = 2102;
    check(read(make(EpModule, 3, 1), 0).empty(), "another frame cannot restart the retry timer");
    const auto stats = receiver.snapshot(now).modules[1];
    check(stats.firstTailIdle == (newerFrameFirst ? 0u : 1u) &&
              stats.firstTailNewFrame == (newerFrameFirst ? 1u : 0u),
          "exactly one tail cause is recorded even after an earlier interior gap");
    now = 10100;
    check(receiver.poll(now).empty(), "no retry before the ten-millisecond deadline");
    now = 10101;
    const auto retry = receiver.poll(now);
    check(retry.size() == 1 && unpack(retry.front()).indices == std::vector<std::uint16_t>{1, 3},
          "scheduled retry includes the interior gap and missing tail");
}

void testBoundedExpiryHistory() {
    Receiver receiver(false, [] {
        return 0u;
    });
    for (unsigned id = 1; id <= 17; ++id)
        deliver(receiver, make(2, id, 1437), 0, id);
    auto stats = receiver.snapshot(20).modules[1];
    check(stats.expired == 13 && stats.expirySampleCount == 8 &&
              stats.expirySamples[0].frameId == 1 && stats.expirySamples[7].frameId == 8 &&
              stats.expirySamples[0].reason == ExpiryReason::WindowEviction,
          "bounded expiry examples retain first eight while aggregate continues");
    receiver.reset();
    stats = receiver.snapshot(20).modules[1];
    check(stats.expired == 0 && stats.expirySampleCount == 0 &&
              stats.fragmentOutcomes[0].accepted == 0 && stats.firstTailNewFrame == 0,
          "new session has fresh bounded diagnostic history");
}
} // 匿名命名空间结束

int main() {
    try {
        legacyBxObjectReassembled();
        reassembledNdiStatusFollowsAcceptedSample();
        recoveredReplayChunkKeepsCurrentFrame();
        testOutOfOrderWindow(6);
        testOutOfOrderWindow(1);
        testObservedGapDuringBatch();
        testQueuedOriginalTailAtThirdRoundExpiry();
        testRetryAcceptance();
        testFragmentOutcomes();
        testTailCauseAfterInteriorGap(false);
        testTailCauseAfterInteriorGap(true);
        testBoundedExpiryHistory();
        std::uint64_t now = 0;
        Receiver r(false, [&] {
            return now;
        });
        r.receive(nullptr, 0, 0);
        r.receive(nullptr, 1472, 0);
        check(r.snapshot(0).invalidPackets == 2,
              "public receive rejects null input without dereference");
        r.reset();
        auto ndi = make(1, 1, 1437);
        auto ep = make(2, 1, 1);
        deliver(r, ndi, 0, 100);
        deliver(r, ep, 0, 101);
        check(r.snapshot(101).modules[1].consumed == 1, "EP independent consumption");
        check(r.poll(2099).empty(), "tail timer early");
        auto packets = r.poll(2100);
        check(packets.size() == 1, "tail NACK missing");
        auto nack = unpack(packets[0]);
        check(nack.moduleId == 1 && nack.frameId == 1 &&
                  nack.indices == std::vector<std::uint16_t>{1},
              "module keyed tail");
        deliver(r, ndi, 1, 2200, true);
        check(r.snapshot(2200).modules[0].completed == 1, "recovery");
        check(r.poll(12100).empty(), "complete cancels retry");

        r.reset();
        ndi = make(1, 7, 3000);
        deliver(r, ndi, 1, 100);
        packets = r.poll(100);
        check(packets.size() == 1 && unpack(packets[0]).indices == std::vector<std::uint16_t>{0},
              "gap immediate");
        check(r.poll(10099).empty(), "second round early");
        check(r.poll(10100).size() == 1, "second round");
        check(r.poll(20099).empty(), "third round early");
        check(r.poll(20100).size() == 1, "third round");
        r.poll(30099);
        check(r.snapshot(30099).modules[0].activeFrames == 1, "premature expiry");
        r.poll(30100);
        check(r.snapshot(30100).modules[0].expired == 1, "third round expiry");
        check(r.snapshot(30100).modules[0].maxRetryIntervalUs == 10000, "retry interval");

        r.reset();
        ndi = make(1, 1, 1437);
        deliver(r, ndi, 0, 100);
        deliver(r, make(2, 2, 1), 0, 101);
        check(r.poll(101).empty(), "foreign module must not trigger tail");
        deliver(r, make(1, 2, 1, 20), 0, 102);
        check(r.poll(102).size() == 1, "same module next frame tail");
        deliver(r, ndi, 1, 103, true);
        check(r.snapshot(103).latest[0].frame->frameId == 2,
              "old recovered frame must not roll display back");
        check(r.snapshot(103).modules[0].completed == 2 && r.snapshot(103).modules[0].consumed == 1,
              "delivery versus consumption");
        auto ledger = r.snapshot(103).modules[0].ledger;
        check(ledger.count == 2 && ledger.idSum == 3 && ledger.stampSum == 30 &&
                  ledger.crcSum ==
                      std::uint64_t(rt::crc32(ndi.bytes)) + rt::crc32(make(1, 2, 1, 20).bytes),
              "completion ledger includes late recovered frame");

        r.reset();
        auto f = make(2, 1, 1437);
        deliver(r, f, 0, 0);
        deliver(r, f, 0, 1);
        check(r.snapshot(1).modules[1].duplicates == 1, "duplicate");
        f.timestampUs++;
        deliver(r, f, 1, 2);
        check(r.snapshot(2).modules[1].conflicts == 1 && r.snapshot(2).modules[1].activeFrames == 0,
              "metadata conflict");

        r.reset();
        for (auto id : {0xfffffffeu, 0xffffffffu, 0u, 1u})
            deliver(r, make(2, id, 1), 0, 0);
        check(r.snapshot(0).modules[1].completed == 4 && r.snapshot(0).modules[1].wholeMissing == 0,
              "frame wrap");
        for (auto id : {0xffffffffu, 0u, 0xffffffffu, 0u}) {
            Status s;
            s.sequence = id;
            auto p = encodeStatus(s);
            r.receive(p.bytes.data(), p.size, 0);
        }
        check(r.snapshot(0).statusApplied == 2 && r.snapshot(0).statusOld == 2,
              "status wrap latest only");
        for (unsigned i = 2; i < 20; ++i)
            deliver(r, make(2, i, 1437), 0, 0);
        check(r.snapshot(0).modules[1].activeFrames == 4 &&
                  r.snapshot(0).modules[1].highWaterFrames <= 4,
              "bounded assembly");

        r.reset();
        auto large = make(2, 1, 2097152);
        deliver(r, large, 1460, 0);
        packets = r.poll(0);
        std::size_t ids = 0;
        for (const auto &p : packets)
            ids += unpack(p).indices.size();
        check(packets.size() == 3 && ids == 1460 && r.snapshot(0).modules[1].nackRounds == 1,
              "split NACK counts one round");

        Receiver bx(true, [&] {
            return now;
        });
        Frame b = make(1, 1, 1);
        b.bytes = rt::aurora::generateSample(3, 8);
        now = 150;
        deliver(bx, b, 0, 100);
        check(bx.snapshot(150).ndi.tools.size() == 3 &&
                  bx.snapshot(150).latest[0].hostCompletedUs == 150,
              "BX consumer completion clock");
        b.frameId = 2;
        b.bytes.back() ^= 1;
        now = 250;
        deliver(bx, b, 0, 200);
        check(bx.snapshot(250).modules[0].completed == 2 &&
                  bx.snapshot(250).modules[0].businessErrors == 1,
              "CRC16 distinct from UDP CRC32");
        check(bx.snapshot(250).modules[0].ledger.count == 2,
              "UDP completion and business consumption ledgers remain distinct");
        check(bx.snapshot(20151).latest[0].stale, "stale data indicated");
        r.reset();
        deliver(r, make(2, 1, 1, 80000), 0, 100);
        deliver(r, make(1, 1, 1, 90000), 0, 101);
        deliver(r, make(2, 2, 1, 105000), 0, 102);
        check(r.snapshot(102).associatedEpId == 1 &&
                  r.snapshot(102).nearestTimestampDeltaUs == 10000,
              "nearest neighbor uses history, not only latest");
        std::cout << "V2 receiver: isolation, reassembly, retry timers, wrap, bounded state, BX "
                     "consumption passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
