#pragma once
#include "protocol/V2PacketCodec.h"
#include "protocol/NdiFrameStatus.h"
#include "sources/AuroraCodec.h"
#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace rt::v2 {
struct ReceiveLedger {
    std::uint64_t count = 0;
    std::uint64_t idSum = 0;
    std::uint64_t crcSum = 0;
    std::uint64_t stampSum = 0;
};

// 每个成功解码的 DATA 包先记一项分片结果，再决定整帧能否交付。补发包也可能是某个下标的第一份有效副本。
struct FragmentOutcomes {
    std::uint64_t accepted = 0;
    std::uint64_t duplicate = 0;
    std::uint64_t afterComplete = 0;
    std::uint64_t afterExpiry = 0;
    std::uint64_t afterConflict = 0;
    std::uint64_t outsideWindow = 0;
    std::uint64_t conflict = 0;
};

enum class ExpiryReason { RetryExhausted, WindowEviction };

struct ExpiredFrameSample {
    std::uint32_t frameId = 0;
    std::size_t received = 0;
    std::size_t total = 0;
    unsigned rounds = 0;
    ExpiryReason reason = ExpiryReason::RetryExhausted;
};

struct ReceiveModuleStats {
    std::uint64_t datagrams = 0;
    std::uint64_t bytes = 0;
    std::uint64_t completed = 0;
    std::uint64_t consumed = 0;
    std::uint64_t duplicates = 0;
    std::uint64_t late = 0;
    std::uint64_t conflicts = 0;
    std::uint64_t expired = 0;
    std::uint64_t wholeMissing = 0;
    std::uint64_t businessErrors = 0;
    std::uint64_t retries = 0;
    std::uint64_t nackRounds = 0;
    std::uint64_t nackPackets = 0;
    std::uint64_t requestedFragments = 0;
    std::uint64_t tailTriggers = 0;
    std::uint64_t gapTriggers = 0;
    std::uint64_t maxCompletionUs = 0;
    std::uint64_t maxNackLatenessUs = 0;
    std::uint64_t maxRetryIntervalUs = 0;
    std::uint64_t retryIntervalCount = 0;
    std::uint64_t minRetryIntervalUs = 0;
    std::size_t activeFrames = 0;
    std::size_t highWaterFrames = 0;
    std::array<FragmentOutcomes, 2> fragmentOutcomes{}; // 下标 0 为首发，1 为补发。
    std::uint64_t firstTailIdle = 0;
    std::uint64_t firstTailNewFrame = 0;
    std::array<ExpiredFrameSample, 8> expirySamples{};
    std::size_t expirySampleCount = 0;
    ReceiveLedger ledger;
};

struct ReceiveView {
    std::shared_ptr<const Frame> frame;
    std::uint64_t hostCompletedUs = 0;
    bool stale = true;
};

struct ReceiverSnapshot {
    std::array<ReceiveModuleStats, 2> modules{};
    std::array<ReceiveView, 2> latest{};
    rt::aurora::Reply ndi;
    std::optional<NdiFrameStatus> ndiStatus; // 逐工具值按 BX 句柄关联。旧版整帧值单独保存在 legacy。
    std::size_t ndiBxOffset = 0; // 原始 BX 区间为 latest[0].frame->bytes 从该位置至帧末尾。
    Status status;
    bool hasStatus = false;
    std::uint64_t statusApplied = 0;
    std::uint64_t statusOld = 0;
    std::uint64_t invalidPackets = 0;
    std::uint64_t unexpectedNacks = 0;
    std::uint64_t statusAppliedUs = 0;
    std::uint64_t nearestTimestampDeltaUs = 0;
    std::uint32_t associatedNdiId = 0;
    std::uint32_t associatedEpId = 0;
    bool associationAvailable = false;
    // 跨模块时间戳接近仅表示数值上可关联。硬件共同时钟的校验需要独立证据。
    bool hardwareClockVerified = false;
};

class Receiver {
  public:
    using Clock = std::function<std::uint64_t()>;
    using FrameConsumer = std::function<void(const Frame &, std::uint64_t)>;
    using StatusConsumer = std::function<void(const Status &, std::uint64_t)>;
    explicit Receiver(bool decodeAurora = true, Clock clock = {});
    void receive(const std::uint8_t *, std::size_t, std::uint64_t nowUs);
    // 批量读包期间，只有本次看到的缺口或新帧才立即触发反馈。
    // 基于已过时间的重试和过期判断留给批末的 poll。
    std::vector<rt::Datagram> receiveAndPollObserved(const std::uint8_t *, std::size_t,
                                                     std::uint64_t nowUs);
    std::vector<rt::Datagram> poll(std::uint64_t nowUs);
    std::uint64_t nextDeadlineUs() const;

    const rt::aurora::Reply &latestNdi() const {
        return report_.ndi;
    }
    const std::optional<NdiFrameStatus> &latestNdiStatus() const {
        return report_.ndiStatus;
    }
    std::size_t latestNdiBxOffset() const {
        return report_.ndiBxOffset;
    }
    std::shared_ptr<const Frame> latestEpFrame() const {
        return report_.latest[1].frame;
    }
    ReceiverSnapshot snapshot(std::uint64_t nowUs) const;

    void setFrameConsumer(FrameConsumer f) {
        frameConsumer_ = std::move(f);
    }

    using LateEpConsumer = std::function<void(std::shared_ptr<const Frame>, std::uint64_t)>;
    void setLateEpConsumer(LateEpConsumer consumer) {
        lateEpConsumer_ = std::move(consumer);
    }

    void setStatusConsumer(StatusConsumer f) {
        statusConsumer_ = std::move(f);
    }

    // 会话标识没有写入协议。调用者在重置状态前须隔离旧端点流量或排空套接字，以免迟到包与复用帧号冲突。
    void reset();

  private:
    // seen 按分片下标标记已收数据。contiguous 指向连续前缀之后的第一片，
    // 乱序到达的后续片仍可保留在帧缓冲区。
    struct Assembly {
        Frame frame;
        std::vector<bool> seen;
        std::size_t received = 0;
        std::uint64_t firstUs = 0;
        std::uint64_t lastUs = 0;
        std::uint64_t nextRequestUs = 0;
        std::uint64_t lastRequestUs = 0;
        unsigned rounds = 0;
        bool discovered = false;
        bool tail = false;
        std::uint16_t highest = 0;
        std::uint16_t contiguous = 0;
    };

    enum class Retirement { Completed, Expired, Conflict };

    struct RetiredFrame {
        std::uint32_t id;
        Retirement reason;
    };

    struct Module {
        std::deque<Assembly> active;
        std::deque<RetiredFrame> retired;
        std::optional<std::uint32_t> highest;
        std::deque<std::pair<std::uint32_t, std::uint64_t>> consumedTimes;
    };

    bool decodeAurora_;
    Clock clock_;
    std::array<Module, 2> state_;
    ReceiverSnapshot report_;
    FrameConsumer frameConsumer_;
    LateEpConsumer lateEpConsumer_;
    StatusConsumer statusConsumer_;
    std::optional<std::uint8_t> ingest(const std::uint8_t *, std::size_t, std::uint64_t);
    std::vector<rt::Datagram> pollRequests(std::uint64_t,
                                           std::optional<std::uint8_t> observedModule);
    void retire(std::size_t, std::uint32_t, Retirement);
    void expire(std::size_t, const Assembly &, ExpiryReason);
    void complete(std::size_t, Assembly &, std::uint64_t);
};

std::string receiverJson(const ReceiverSnapshot &);
} // 命名空间 rt::v2 结束
