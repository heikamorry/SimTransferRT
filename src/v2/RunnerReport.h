#pragma once

// 这里定义发送会话与报告序列化共用的内部快照。对外的会话生命周期接口见 Runner.h。
#include "v2/Engine.h"
#include "v2/ProducerWait.h"
#include "v2/WorkerPlacement.h"
#include "v2/AdaptivePlacement.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rt::v2::runner_detail {
// 保存同一次运行的进程、线程和时钟锚点，供 ETW 工具对齐应用打点与系统调度事件。
struct TraceClock {
    std::uint64_t processId = 0;
    std::uint64_t senderTid = 0;
    std::uint64_t frequency = 0;
    std::uint64_t beforeTicks = 0;
    std::uint64_t afterTicks = 0;
    std::uint64_t utcFiletime = 0;
};

// 每个迟采点只计入首次跨过 1 ms 门槛的阶段。只统计已采样帧，排除取消和满邮箱重试。
struct SampleDelayStats {
    std::uint64_t onEntry = 0, onWake = 0, afterWake = 0;
    std::uint64_t worstSlotUs = 0, worstEntryUs = 0, worstFinalWaitUs = 0, worstSampleUs = 0;

    void record(std::uint64_t slot, std::uint64_t entry, std::uint64_t finalWait,
                std::uint64_t sample) noexcept {
        const auto late = [slot](std::uint64_t t) { return t >= slot && t - slot >= 1000; };
        if (!late(sample))
            return;
        if (late(entry))
            ++onEntry;
        else if (late(finalWait))
            ++onWake;
        else
            ++afterWake;
        if (sample - slot > worstSampleUs - worstSlotUs) {
            worstSlotUs = slot;
            worstEntryUs = entry;
            worstFinalWaitUs = finalWait;
            worstSampleUs = sample;
        }
    }
};

// 分别统计每个生产线程的采样、构帧、跳过时隙及邮箱丢弃，便于定位损失发生在哪个阶段。
struct SourceStats {
    ProducerWaitStats wait;
    WorkerTiming timing;
    WorkerPlacement placement;
    SampleDelayStats delays;
    std::uint64_t mailboxDeferrals = 0;
    std::uint64_t producerTid = 0;
    std::uint64_t sampled = 0;
    std::uint64_t built = 0;
    std::uint64_t skipped = 0;
    std::uint64_t queueDrops = 0;
    std::uint64_t errors = 0;
    std::uint64_t queueHighWater = 0;
    std::uint64_t firstSampleUs = 0;
    std::uint64_t lastSampleUs = 0;
    std::uint64_t duplicateSource = 0;
    std::uint64_t prepareMaxUs = 0;
    std::uint64_t capacityChecks = 0;
    std::uint64_t newSourceFrames = 0;
    std::uint64_t sourceCounterGaps = 0;
    std::uint64_t sourceCounterResets = 0;
    std::uint64_t mixedCounterFrames = 0;
    std::uint64_t semanticChanges = 0;
    std::uint64_t unmappedSourceFrames = 0;
    std::uint64_t clockErrorBoundUs = 0;
    std::uint64_t cancelledAttempts = 0;
    double actualDeviceHz = 0;
    double counterHz = 0;
    bool commonClockMapped = false;
    std::uint32_t nextId = 1;
    std::size_t payloadBytes = 0;
    Ledger ledger;
    Distribution intervals;
    Distribution deviation;
    Distribution lateness;
    std::string error;
    std::string kind = "simulation";
};

struct State {
    Config config;
    Preflight capacity;
    LinkObservation link;
    TraceClock traceClock;
    std::array<SourceStats, 2> sources;
    EngineSnapshot engine;
    std::uint64_t startedUs = 0;
    std::uint64_t endedUs = 0;
    std::uint64_t elapsedUs = 0;
    std::uint16_t localPort = 0;
    bool df = false;
    bool finished = false;
    std::string transport;
    std::string sendApi;
    OperationStorageStats operationStorage;
    std::string boostVersion;
    std::string error;
    std::string endedReason;
    int sendBuffer = 0;
    int receiveBuffer = 0;
    int resetError = 0;
    bool asynchronous = false;
    bool customNdiSource = false;
    bool senderPriorityRaised = false;
    unsigned senderPriorityError = 0;
    WorkerCpuRequest workerCpuRequest;
    std::shared_ptr<const PlacementReport> placementReport;
    WorkerPlacement senderPlacement;
    std::uint64_t epAdmissionChecks = 0;
    std::uint64_t epAdmissionBlocked = 0;
    std::uint64_t ndiGuardWindows = 0;
    std::uint64_t ndiGuardHits = 0;
    std::uint64_t ndiGuardWaitWallUs = 0;
    std::uint64_t ndiReadyToDequeueMaxUs = 0;
    std::uint64_t feedbackPollCalls = 0;
    std::uint64_t feedbackEmptyPolls = 0;
    std::uint64_t feedbackReadErrors = 0;
    std::string lastFeedbackReadError;
    std::uint64_t statusIngressAccepted = 0;
    std::uint64_t statusIngressRejected = 0;
    std::uint64_t statusIngressCancelled = 0;
    std::uint64_t statusIngressPending = 0;
};

// 只序列化已经发布的状态副本，生成报告时无需访问套接字或调用调度器。
std::string report(const State &state);
} // 命名空间 rt::v2::runner_detail 结束
