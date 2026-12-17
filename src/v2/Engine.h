#pragma once
#include "v2/Config.h"
#include "v2/WorkerPlacement.h"
#include "network/IUdpTransport.h"
#include "protocol/V2PacketCodec.h"
#include "core/Diagnostics.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace rt::v2 {
// 将采样得到的 Frame 编码为一组可发送的 V2 DATA 报文，编码结果可只读共享。
struct EncodedPayload {
    // 计算原始整帧的 CRC32，并按分片下标依次编码 DATA 报文。
    explicit EncodedPayload(const Frame &);
    std::size_t byteSize; // 原始帧负载的字节数，对应 Frame::bytes.size()。
    std::uint32_t crc; // 原始整帧负载的 CRC32，用于收发账本核对。
    std::vector<Datagram> packets; // 按分片下标排列的 DATA 报文，每个报文带独立的包尾 CRC。
};

// 采样线程交给发送线程的不可变帧。timestampUs 随包传输，以下主机打点则用于分解采样、准备和等待时间。
struct PreparedFrame {
    std::uint8_t moduleId = 0; // 帧所属模块，NDI 为 1，EP 为 2。
    std::uint32_t frameId = 0; // 所属模块内的 V2 帧号，同一帧的分片共用。
    std::uint64_t timestampUs = 0; // 写入 DATA 报文头的协议时间戳，单位为微秒。
    std::uint64_t plannedSampleUs = 0; // 本帧原定的主机采样时刻，单位为微秒。
    std::uint64_t sampleUs = 0; // 生产线程本轮实际采样的主机打点，单位为微秒。
    std::uint64_t readyUs = 0; // 本帧已准备好交给发送线程的主机时刻，单位为微秒。
    std::uint64_t sourceCounter = 0; // 来源观测到的计数，例如 NDI 工具展开后的帧计数，默认值为 0。
    bool hardwareTimestampVerified = false; // 硬件时间戳验证标志，当前预备帧构建路径保留默认值 false。
    std::shared_ptr<const EncodedPayload> payload; // 共享的只读编码负载及其分片报文。
    std::optional<DataStamp> stamp; // 复用分片模板时，本帧的帧号、时间戳和包尾 CRC 修正量。

    // 按下标复制报文，存在 stamp 时应用本帧信息。retry 为真时设置补发标志并重算包尾 CRC。
    Datagram packet(std::uint16_t index, bool retry) const;
};

// 采样侧和发送侧共享的只读预备帧指针。
using PreparedPtr = std::shared_ptr<const PreparedFrame>;
// 编码 Frame 并构造预备帧，协议时间戳沿用 frame.timestampUs。
// planned、sampled、ready 分别是原定采样、实际采样和准备就绪的主机微秒打点。
// ready 传 0 时在编码完成后补记，sourceCounter 用于保留来源计数。
PreparedPtr prepareFrame(Frame frame, std::uint64_t planned, std::uint64_t sampled,
                         std::uint64_t ready = 0, std::uint64_t sourceCounter = 0);

// 对重复发送的静态 EP 数据只分片一次，后续采样共享模板。
// 取包时为报文副本写入本次帧号和时间戳，并修正包尾 CRC。
class StaticEpPayload {
  public:
    // 用给定 EP 负载构建分片模板，模板帧号和时间戳均为 0。
    explicit StaticEpPayload(Bytes);
    // 复用模板生成一帧，id 为本次帧号，sampled 同时作为实际采样打点和协议时间戳。
    // planned 保存计划采样时刻，计算完 CRC 修正量后记录就绪时刻。
    PreparedPtr sample(std::uint32_t id, std::uint64_t planned, std::uint64_t sampled) const;

  private:
    std::shared_ptr<const EncodedPayload> payload_; // 多次静态 EP 采样复用的只读分片模板。
};

// 分别累加帧数、帧号、整帧 CRC 和时间戳，双端报告可用这些汇总值交叉核对传输结果。
struct Ledger {
    std::uint64_t count = 0; // 已记入账本的帧数。
    std::uint64_t idSum = 0; // 已入账帧的帧号之和。
    std::uint64_t crcSum = 0; // 已入账帧的整帧负载 CRC32 之和。
    std::uint64_t stampSum = 0; // 已入账帧的协议时间戳之和。
    // 把一帧的帧号、整帧 CRC32 和协议时间戳累加到对应字段，并把帧数加一。
    void add(const PreparedFrame &);
};

struct ModuleStats {
    std::uint64_t accepted = 0;//发送引擎接纳并放进缓存的帧数。帧一入缓存就计数。
    std::uint64_t ingressRejectedFrames = 0; // 四个槽均有首发分片待提交时，入槽前拒收的新帧数。
    std::uint64_t ingressRejectedFragments = 0; // 上述拒收帧包含的首发分片总数。
    std::uint64_t initialComplete = 0;//所有分片都在首轮发送中取得本地成功结果的帧数。即使首发超期，也可以计入。
    std::uint64_t initialIncomplete = 0;//已接纳帧中首发不完整的帧数，包括分片发送失败、注入丢弃和首发中途停止。后续补发成功也保留原来的首发结论。
    std::uint64_t deadlineMisses = 0;//首发流程走到结算时，从 sampleUs 到最后一次首发结果的耗时超过限值的帧数。NDI 限值 15 ms，EP 18 ms。首发完整和不完整的帧都可能超期。
    std::uint64_t datagrams = 0;//本地发送成功的 DATA 报文总数，包含首发、补发和故障注入产生的重复包。
    std::uint64_t bytes = 0;//上述报文的字节数之和，计入 V2 头、分片数据和包尾 CRC
    std::uint64_t retransmissions = 0;//本地发送成功的 NACK 补发报文数
    std::uint64_t sendErrors = 0;//传输层报告发送失败的 DATA 报文数
    std::uint64_t unsentAtStop = 0;//停止发送时，还未提交给传输层的首发分片数
    std::uint64_t unsentEvicted = 0;//帧被缓存淘汰时尚未提交的首发分片数，启用首发保护后应为零
    std::uint64_t retryCancelled = 0;//因帧被缓存淘汰或发送停止而撤销的补发任务数
    std::uint64_t nacks = 0;//成功解码并归属本模块的 NACK 报文数。随后查不到帧或校验下标失败，也已计入
    std::uint64_t invalidNacks = 0;//找到缓存帧后，请求中的分片下标超出该帧实际片数的 NACK 报文数。解码阶段失败的报文由全局 invalidFeedback 统计。
    std::uint64_t cacheMisses = 0;//请求的帧号在缓存中找不到的 NACK 报文数。
    std::uint64_t requestedFragments = 0;//命中缓存且通过下标校验的 NACK 所请求的分片总数。在队列去重和容量检查之前累加。
    std::uint64_t retryQueueDrops = 0;//在命中缓存且通过下标校验又经过队列去重的NACK所请求的分片数
    std::uint64_t duplicatePending = 0;//同一帧的同一分片已有待处理的补发任务，因此被合并的重复请求数。
    std::uint64_t retryQueuedBeforeInitial = 0; // 请求入队时，对应分片尚未尝试首发。
    std::uint64_t retryPromoted = 0; // 首发后再次被请求，从较低优先级提升的任务。
    std::uint64_t retryPriorityPasses = 0; // 两类补发均有积压时，优先调度的已尝试片数。
    std::uint64_t retryEarlyServed = 0; // 从待首发时收到的请求中实际调度的片数。
    std::uint64_t retryOlderFrameServed = 0; // 未见老帧再次确认缺片，为其保留的补发机会。
    std::uint64_t injectedDrops = 0;//故障注入逻辑主动丢弃的 DATA 报文数。这些报文在调用传输层之前被拦下。
    std::uint64_t samplingViolations = 0;//当前实现只将该字段初始化为 0。采样周期偏差由采样线程另行统计，报告字段是 sampling_deviation。
    std::uint64_t gapViolations = 0;//packetGapDeviation 达到或超过 1 ms 的次数
    std::uint64_t originalPlanViolations = 0;//originalPlanLateness 达到或超过 1 ms 的次数
    std::uint64_t cacheHighWater = 0;//本模块缓存曾同时存放的最大帧数，当前上限为 4 帧
    std::uint64_t retryHighWater = 0;//全局补发队列中，属于本模块的待补发任务数曾达到的峰值
    Distribution initialDuration;//首发完整帧从 sampleUs 到最后一片首发取得本地结果的耗时分布，包含采样读取、编码、等待调度和发送
    Distribution packetGaps;//同一模块相邻两次首发报文的实际调度开始间隔。故障注入主动丢弃的包跳过这项统计
    Distribution packetGapDeviation;//上述实际间隔与这对报文的原计划间隔之间的绝对差
    Distribution originalPlanLateness;//每个首发分片的实际调度开始时刻比其原计划晚了多少。提前或准时记 0。
    Distribution retryWait;//从引擎收到该次补发请求，到对应分片开始补发调度的等待时间分布
    Distribution readyToFirst;//从帧的 readyUs 到第一片首发开始调度的等待时间分布。开启 handoffTrace 时采集。
    Ledger submitted;//首发完整帧的核对账本，记录帧数、帧号之和、整帧CRC32之和、协议时间戳之和。
};

// 交接各阶段都使用主机单调时钟。生产者释放邮箱锁后才发通知并打点，因此发送者有可能先出队，
// 通知时刻稍后才可读。
struct FrameHandoff {
    std::uint64_t enqueuedUs = 0;//帧进入发送队列的时刻
    std::uint64_t waitBeginUs = 0;//发送线程自身的一次等待的起点
    std::uint64_t waitReturnUs = 0;//发送线程自身的一次等待的起点
    std::uint64_t senderObservedUs = 0;//发送线程第一次检查交接队列时，发现这帧已经入队的时刻
    std::uint64_t dequeuedUs = 0;//帧退出发送队列的时刻
    std::uint64_t submittedUs = 0;//帧被加入发送引擎的时刻
    const char *waitKind = nullptr;//发送线程等待的类型
    const char *waitResult = nullptr;//发送线程等待结果
    std::shared_ptr<const std::atomic<std::uint64_t>> notifyIssueUs;//生产线程即将发出唤醒通知的时刻
};

// 按报文累计发送调度次数
struct DispatchCounts {
    std::uint64_t ndi = 0;//NDI DATA 首发调度次数，含故障注入的重复包
    std::uint64_t ep = 0;//EP DATA 首发调度次数，含故障注入的重复包
    std::uint64_t status = 0;//STATUS 报文调度次数
    std::uint64_t retry = 0;// NDI 和 EP 的补发分片调度次数
};

//按报文发送调度标识
struct DispatchIdentity {
    std::uint8_t moduleId = 0; // 首次调度前为零，此后标识最近一次调度的模块。
    std::uint32_t frameId = 0; // 报文调度发送的帧序号  
    std::uint16_t index = 0;   // DATA 报文在所属帧内的分片下标
    std::uint64_t startUs = 0; // 发送调度开始时间
    std::uint64_t endUs = 0; // 发送调度结束时间
    bool retry = false;     // 是否是补发的报文
};

//  一路模块队首候选帧 
struct PendingHead {
    std::uint8_t moduleId = 0; // 该模块没有参与竞争的首发包时为零。
    std::uint32_t frameId = 0; // 该路队首候选帧的帧号
    std::uint64_t deadlineUs = 0;//该帧的首发截止时刻，从实际采样时刻算起，NDI 加 15 ms，EP 加 18 ms
    std::size_t nextFragment = 0;//首发分片的进度游标。正常顺序发送时，它就是下一片的下标。
    std::size_t fragmentsRemaining = 0; // 按原始提交顺序统计剩余首发片数，注入的重复包另计。
    bool duplicatePending = false;// 该帧是否还有故障注入产生的重复包待发
};

// 首发报文发送调度事件
struct FirstDispatchEvent {
    std::uint8_t moduleId = 0;//模块ID
    std::uint32_t frameId = 0;//帧号
    std::uint64_t sampleUs = 0;//采样时间
    std::uint64_t readyUs = 0;//预备完成时间
    std::uint64_t selectedUs = 0;//报文被选中时间
    std::uint64_t firstAttemptUs = 0;//通过速率节拍检查后，首个分片实际开始发送尝试的时刻
    std::uint64_t admissionPacingDueUs = 0;//这帧提交给发送引擎时，按当时的速率调度状态，下一次允许发包的时刻
    std::uint64_t pacingDueUs = 0;//速率调度允许发送的时间
    FrameHandoff handoff;//帧交接给发送队列的信息
    std::array<PendingHead, 2> headsAtSubmit{}; //各模块在进入发送缓存时的队首候选帧信息
    DispatchIdentity previousAtSubmit; // 提交时，最近一次已结算的报文调度
    DispatchIdentity previousAtFirst;  // 首片尝试发送前，最近一次已结算的报文调度
    DispatchCounts intervening;        // 提交到首片尝试之间，各类报文的调度计数增量

    //准备帧构造完成到首次尝试发送之间的时间
    std::uint64_t readyToFirstUs() const {
        return firstAttemptUs > readyUs ? firstAttemptUs - readyUs : 0;
    }
};

//  帧分片打包事件
struct PacketEvent {
    std::uint8_t moduleId = 0;// 模块ID
    std::uint32_t frameId = 0;//帧号
    std::uint16_t index = 0;//分片下标
    std::uint64_t plannedSampleUs = 0;//预计采样时间
    std::uint64_t sampleUs = 0;//实际采样时间
    std::uint64_t readyUs = 0;//帧准备完成时间
    std::uint64_t originalDueUs = 0;//原计划发送时间
    std::uint64_t adjustedDueUs = 0;//这一轮按实际发送节拍，最早什么时候可以发
    std::uint64_t sendStartUs = 0;//发送开始时间
    std::uint64_t sendEndUs = 0;//发送暂停时间
    std::uint64_t deadlineUs = 0;//帧采样到最后一个分片首发发送完成的时间，NDI小于15ms，EP小于18ms
    std::uint64_t scoreUs = 0;//scoreUs 是报文事件的延迟评分，单位是微秒。引擎用它挑出分数最高的 32 条事件，写入报告的 worst_packet_events
    bool retry = false;//是否为丢帧后的补发包
    bool success = false;//是否发包成功
};

// 记录一次首发超期的具体帧及各阶段时间，用于区分开始发送前的等待与分片发送本身的耗时。
struct InitialDeadlineEvent {
    std::uint8_t moduleId;//首发超期的模块ID
    std::uint32_t frameId;//首发超期的传输帧ID
    std::uint64_t plannedSampleUs;//预计采样时间
    std::uint64_t sampleUs;//实际采样时间
    std::uint64_t readyUs;//帧准备完成时间
    std::uint64_t firstAttemptUs;//首次尝试发送时间
    std::uint64_t endUs;//帧发送结束时间
    std::uint64_t deadlineUs;//帧采样到最后一个分片首发发送完成的时间，NDI小于15ms，EP小于18ms
    bool complete;//是否完整发送
    std::optional<FirstDispatchEvent> firstDispatch;//首发报文调度

    std::uint64_t overrunUs() const {
        return endUs - deadlineUs;
    }// 首发结束时刻超出整帧首发截止时刻的时长（微秒）
};

//分片发包调度计数
struct FragmentDispatchCounts {
    std::uint64_t ndi = 0;
    std::uint64_t ep = 0;
    std::uint64_t status = 0;
    std::uint64_t retry = 0;
    std::uint64_t duplicate = 0;
};

//首发分片从计划发送到本地结算的时序
struct FragmentInterval {
    std::uint16_t index = 0;//分片在所属帧内的下标
    std::uint64_t originalDueUs = 0;//分片按原计划应开始发送的时刻。
    std::uint64_t pacingDueUs = 0;//实际调度这一片时，限速节拍允许发包的时刻
    std::uint64_t attemptUs = 0;//调度器开始处理这次发送尝试的时刻。故障注入丢弃也会留下这个打点。
    std::uint64_t callStartUs = 0;//即将调用传输层的时刻
    std::uint64_t submitReturnUs = 0;//传输层提交调用返回的时刻
    std::uint64_t endUs = 0;//本次尝试结算的时刻。同步发送取调用返回时刻，异步发送取本地观测到完成结果的时刻。
    std::uint64_t pacingGapUs = 0;//两片之间归到限速节拍的等待时间
    bool called = false;//是否实际调用了传输层
    bool success = false;//本地传输层是否报告发送成功
    bool pendingCompletion = false;//提交时是否返回 Pending，随后通过异步完成事件结算
};

// 从首片尝试到末片结算描述整帧首发跨度，另保留编码就绪和邮箱打点，以便追溯更早的等待。
struct FragmentSpan {
    std::uint8_t moduleId = 0;//模块ID
    std::uint32_t frameId = 0;//传输帧ID
    std::uint64_t sampleUs = 0;//实际采样时间
    std::uint64_t readyUs = 0;//帧准备好的时刻
    std::uint64_t enqueuedUs = 0;//入队时刻
    std::uint64_t dequeuedUs = 0;//出队时刻
    std::uint64_t firstAttemptUs = 0;//首次尝试发送调度时间
    std::uint64_t endUs = 0;//末片首发结算时刻，涵盖发送成功、发送失败和注入丢弃
    // 四段互不重叠的耗时相加等于 spanUs()。若整帧都被故障注入丢弃，就没有传输调用，
    // 整个跨度归入 beforeFirstCallUs。
    std::uint64_t ownCallUs = 0;//自身通过传输层传输时间
    std::uint64_t beforeFirstCallUs = 0;//从首片首发尝试到首次实际调用传输层的耗时。整帧均被注入丢弃时，记为整帧首发跨度。
    std::uint64_t betweenCallsUs = 0;//本帧相邻两次实际传输调用之间，从前次结算到后次开始的累计耗时。
    std::uint64_t afterLastCallUs = 0;//从最后一次实际传输调用结算到末片首发结算的耗时
    std::uint64_t pacingGapUs = 0;//两片之间归到限速节拍的等待时间
    std::uint64_t callCount = 0;//传输层传输分片统计数
    FragmentDispatchCounts intervening;
    bool complete = false;//是否每片都完全成功传输
    std::vector<FragmentInterval> fragments;//完整一帧中各分片的首发时序记录

    std::uint64_t spanUs() const {
        return endUs > firstAttemptUs ? endUs - firstAttemptUs : 0;
    }//扫发时间=末片首发结算时刻-首次尝试发送调度时间

    std::uint64_t readyToFirstUs() const {
        return firstAttemptUs > readyUs ? firstAttemptUs - readyUs : 0;
    }//预备到首发的时间=首次尝试发送调度时间-帧准备好的时刻

    std::uint64_t readyToEndUs() const {
        return endUs > readyUs ? endUs - readyUs : 0;
    }//预备到完整发送的时间=末片首发结算时刻-帧准备好的时刻
};

// 记录单个报文的原计划时刻、实际调度起止和发送结果，
// 用于分析相邻报文的发包间隔及其偏差。
struct GapPacket {
    std::uint8_t moduleId = 0; // 报文所属模块，NDI 为 1，EP 为 2，STATUS 为 3。
    std::uint32_t id = 0; // DATA 使用帧号，STATUS 使用独立递增的状态序号。
    std::uint16_t index = 0; // DATA 在帧内的分片下标，STATUS 不使用此字段。
    const char *kind = nullptr; // 首发 data、补发 retry、注入重复包 duplicate 或状态包 status。
    std::uint64_t planUs = 0; // 原定调度时刻，用于计算计划发包间隔。
    std::uint64_t startUs = 0; // 实际开始调度的时刻，用于计算实际发包间隔。
    std::uint64_t endUs = 0; // 本次发送结算时刻，同步时在返回后打点，异步时优先采用完成事件的打点。
    bool success = false; // 本次发送在发送端是否结算为成功。
    std::uint64_t readyUs = 0; // 帧准备完成时刻，仅首发 DATA 有记录。
    std::uint64_t enqueuedUs = 0; // 采集侧把帧放入邮箱的时刻，仅有 NDI 交接打点时填写。
    std::uint64_t dequeuedUs = 0; // 发送线程从邮箱取出帧的时刻，仅有 NDI 交接打点时填写。
    std::uint64_t callStartUs = 0; // 开始调用传输层的时刻，仅首发 DATA 有记录。
    std::uint64_t submitReturnUs = 0; // 传输层提交调用返回的时刻，仅首发 DATA 有记录。
    std::uint64_t plannedSampleUs = 0, sampleUs = 0; // 数据帧的原计划和实际采样时刻。
};

// 记录同一统计口径内一对相邻报文的发包间隔及其偏差。
// 用于保存偏差最大的报文对和逐条记录全局间隔超限的报文对。
struct WorstGap {
    GapPacket previous; // 该统计口径内的前一报文。
    GapPacket current; // 与前一报文配对的当前报文。
    std::uint64_t actualUs = 0; // 实际发包间隔，等于 current.startUs 减 previous.startUs。
    std::uint64_t expectedUs = 0; // 计划发包间隔，等于 current.planUs 减 previous.planUs，最小为 0。
    std::uint64_t deviationUs = 0; // 实际间隔与计划间隔之差的绝对值。
    // 全局间隔超限且前一报文为 EP 首发 DATA 时，记录该帧在 gapPreviousEpFrames 中的下标。
    std::optional<std::size_t> previousEpFrameIndex{};
};

// 全局发包间隔超限且前一报文为 EP 首发分片时，记录该分片所属帧的首发状态和跨度。
struct GapEpFrame {
    std::uint32_t frameId = 0; // 前一分片所属的 EP 帧号。
    bool awaitingFinalize = false; // 是否仍在等待整帧首发结算，结算或取消后为 false。
    // 结算后的整帧首发时序记录，等待结算或结算前取消时为空。
    std::shared_ptr<const FragmentSpan> span;
};

// 启用分片跟踪时，按出现顺序保留的全局发包间隔超限明细上限，达到上限后仍累计超限总数。
inline constexpr std::size_t MaxGlobalGapViolationPairs = 64;

// 两套独立的全局超限计数。迟采与超限相伴并不意味着它是这个间隔的唯一原因。
struct GlobalGapBreakdown {
    std::uint64_t stretched = 0, compressed = 0;
    std::uint64_t withLateSample = 0, withoutLateSample = 0, otherPairs = 0;
    // 以下五项互斥，合计为 otherPairs。任一端是状态或注入重复包时优先归入最后一项。
    std::uint64_t retryToInitial = 0, initialToRetry = 0, retryToRetry = 0;
    std::uint64_t fragmentedInitials = 0, statusOrDuplicate = 0;
};

// 发送引擎在取快照时的累计统计、当前状态和诊断明细，供状态展示与报告使用。
struct EngineSnapshot {
    runner_detail::WorkerTiming senderTiming;
    // 分片跟踪保留各口径内间隔偏差最大的报文对。下标 0 对应全局，下标 1、2 对应 NDI、EP 首发 DATA。
    // 全局峰值始终保留。每路峰值和逐条分片跟踪仍由 fragmentTrace 控制。
    std::array<WorstGap, 3> worstPacketGaps{};
    std::vector<WorstGap> globalGapViolationPairs; // 分片跟踪按出现顺序保留的全局间隔超限明细。
    std::vector<GapEpFrame> gapPreviousEpFrames; // 超限明细中前一报文所属的 EP 首发帧记录，由 previousEpFrameIndex 引用。
    std::array<ModuleStats, 2> modules; // NDI、EP 的累计统计，下标分别为 0、1。
    std::uint64_t statusAccepted = 0; // 成功进入引擎待发队列的 STATUS 数。
    std::uint64_t statusSent = 0; // 在发送端结算为成功的 STATUS 数。
    std::uint64_t statusDropped = 0; // 因负载超限或待发队列已满而未被引擎接纳的 STATUS 数。
    std::uint64_t statusSendErrors = 0; // 发送结果结算为非成功的 STATUS 数。
    std::uint64_t statusCancelled = 0; // 停止引擎时，队列中尚未结算而被撤销的 STATUS 数。
    std::uint64_t statusQueueHighWater = 0; // 引擎待发 STATUS 队列历史最大长度。
    std::uint64_t statusMaximumLatencyUs = 0; // STATUS 从确认到发送结算的最大耗时，包含成功和失败。
    std::uint64_t invalidFeedback = 0; // 通过来源检查后，NACK 解码或报文校验失败的反馈数。
    std::uint64_t sourceRejected = 0; // 因来源 IP 或配置要求的端口不匹配而被拒绝的反馈数。
    std::uint64_t globalGapViolations = 0; // 全局发包间隔偏差达到 1 ms 的次数，包含超出明细上限的事件。
    GlobalGapBreakdown gapBreakdown;
    std::uint64_t rateChanges = 0; // 运行中有效发送速率实际变更的次数。
    std::uint32_t nextStatusSequence = 1; // 下一条被引擎接纳的 STATUS 将使用的序号。
    unsigned effectiveMbps = 1000; // 当前发送调度使用的速率预算，单位 Mbps。
    Distribution globalPacketGaps; // 全局相邻报文的实际调度开始间隔分布，排除注入丢弃。
    Distribution globalPacketGapDeviation; // 上述报文对的实际间隔与计划间隔之差的绝对值分布。
    std::vector<PacketEvent> worstEvents; // 按 scoreUs 保留的延迟评分最高的报文事件，最多 32 条。
    std::vector<InitialDeadlineEvent> initialDeadlineEvents; // 按超期时长保留的首发超期帧事件，最多 32 条。
    // 启用交接跟踪时，按就绪到首片尝试的耗时为 NDI、EP 各保留最多 32 条最慢记录。
    std::array<std::vector<FirstDispatchEvent>, 2> worstFirstDispatch;
    // 以下整帧记录来自分片跟踪。按模块排列的数组下标 0、1 分别对应 NDI、EP。
    std::array<std::shared_ptr<const FragmentSpan>, 2> worstFragmentSpan; // 各模块首片尝试到末片结算跨度最大的帧。
    std::array<Distribution, 2> fragmentSpanDistribution{}; // 各模块首发跨度分布，overLimit 统计达到 18 ms 的帧数。
    std::shared_ptr<const FragmentSpan> worstNdiWait; // 在已结算的 NDI 帧中，就绪到首片尝试耗时最长的一帧。
    // 从 EP 缓存选择已观测首发时段与 worstNdiWait 的等待时段重叠最长的帧，首发结算后填入。
    std::shared_ptr<const FragmentSpan> worstNdiWaitEp;
    std::shared_ptr<const FragmentSpan> worstNdiReadyToEnd; // NDI 从就绪到末片首发结算耗时最长的一帧。
};

// 引擎状态由发送线程独占。生产者只交付只读的 PreparedFrame，分片进度、重传队列和计数都由发送线程更新。
class Engine {
  public:
    // 校验配置，用配置和当前链路速率计算初始发送预算。
    explicit Engine(Config, unsigned liveLinkMbps = 0);
    // 检查指定模块能否接纳一帧，供允许等待的生产路径在取帧前查询。
    bool canSubmit(std::uint8_t moduleId) const;
    // 缓存已满时优先退役最早已提交全部首发分片的帧。四槽均有首发待提交时，计入拒收并返回 false。
    bool submit(PreparedPtr, FrameHandoff handoff = {});
    // 把已确认的状态编码为单个 STATUS 包并入队。接纳后分配序号并返回 true。
    bool submitStatus(Bytes, std::uint64_t confirmedAtUs);
    // 处理已通过来源检查的 NACK，核对缓存帧和分片下标后，按分片去重并排队补发。
    void feedback(const std::uint8_t *, std::size_t, std::uint64_t nowUs);

    // 记录调用方因来源 IP 或端口不匹配而拒绝的一条反馈。
    void rejectFeedbackSource() {
        ++sourceRejected_;
    }

    // 更新有效发送速率，换算两套节拍刻度以保留原有的绝对计划时刻。
    void setEffectiveMbps(unsigned, std::uint64_t nowUs);
    // 更新指定模块的下次计划采样时刻，供补发调度为即将到来的首发留出时间。
    void setNextSample(std::uint8_t module, std::uint64_t plannedUs);
    // 用同步发送回调处理至多一个调度，返回本轮是否推进了调度。
    bool step(std::uint64_t nowUs, const SendFunction &,
              const std::function<std::uint64_t()> &clock);
    // 使用与 step 相同的选包和记账规则。提交结果为 Pending 时由发送线程轮询完成结果后结算。
    // 返回值表示本轮是否推进了新的调度。
    bool stepTransport(std::uint64_t nowUs, IUdpTransport &,
                       const std::function<std::uint64_t()> &clock);
    // 返回下一次可检查发送的节拍时刻。0 表示应轮询在途结果，UINT64_MAX 表示没有待发工作。
    std::uint64_t nextDueUs() const;
    // 检查缓存中是否还有未结算的首发帧，或有待发送的注入重复包。
    bool pendingInitial() const;
    // 结算停止时中断的首发和已取消的任务，清空补发及 STATUS 队列。
    void stop();
    // 汇总当前的计数、直方图和诊断记录，供调用方发布。
    EngineSnapshot snapshot() const;
    void enableDispatchTiming() noexcept { senderTiming_.enable(); }

  private:
    // 每个缓存槽保存一帧的首发游标及待补发下标。即使帧退出缓存，在途发送也可继续持有该槽直到完成。
    struct Slot {
        PreparedPtr p; // 只读的帧信息和已编码分片。
        std::size_t next = 0; // 已结算的首发尝试数，也用来确定下一片的首发顺序。
        std::size_t successful = 0; // 首发时取得本地发送成功结果的分片数。
        bool duplicatePending = false; // 是否有一个故障注入产生的重复包待发。
        std::uint16_t duplicateIndex = 0; // 待发重复包对应的分片下标。
        std::set<std::uint16_t> pendingRetries; // 本帧已排队或在途的补发下标，用于合并重复请求。
        bool finalized = false; // 整帧首发是否已结算，包括停止时中断首发的情况。
        bool repeatedAfterInitial = false; // 首发尝试后又有反馈请求本帧已登记的补发片。
        bool yieldedToNdi = false; // 本 EP 帧在首发过程中是否已给单包 NDI 让行一次。
        std::uint64_t firstAttemptUs = 0; // 首片实际开始尝试发送的时刻。
        DispatchCounts countsAtSubmit; // 接纳本帧时的调度计数，用于计算首片尝试前穿插的调度次数。
        std::unique_ptr<FirstDispatchEvent> firstDispatch; // 开启交接跟踪时创建，记录帧进缓存到首片尝试的上下文。
        std::shared_ptr<FragmentSpan> fragmentTrace; // 首发期间逐片累积的可写时序记录。
        FragmentDispatchCounts fragmentCountsAtFirst; // 首片首发结算时、它自身计数更新前的调度计数。
        std::uint64_t lastCallEndUs = 0; // 上次实际调用传输层的首发分片的结算时刻。
        std::shared_ptr<const FragmentSpan> finishedSpan; // 整帧首发结算后的只读时序记录，可由多个诊断条目共享。
        std::optional<std::size_t> gapEpFrameIndex; // 本帧在 gapPreviousEpFrames_ 中的下标，有超限报文对引用时填写。
    };

    // 一个已排队的分片补发任务。
    struct Retry {
        std::shared_ptr<Slot> slot; // 持有原帧缓存槽，以读取对应分片。
        std::uint16_t index = 0; // 需要补发的原分片下标。
        std::uint64_t requestedUs = 0; // 引擎收到该次有效补发请求的时刻。
    };

    // 已编码并取得序号的待发状态包，保留到发送结算或停止。
    struct QueuedStatus {
        Datagram packet; // 完整的 STATUS 数据报。
        std::uint64_t confirmedUs = 0; // 状态确认时刻，也是其原计划时刻和发送延迟的起点。
        std::uint32_t sequence = 0; // 入队时分配的 STATUS 序号。
    };

    // 保存一次报文调度的身份和时序，供同步或异步路径按同一规则结算。
    struct Dispatch {
        std::shared_ptr<Slot> slot; // DATA 所属的帧槽，STATUS 时为空。
        std::uint16_t index; // DATA 的分片下标，STATUS 时为 0。
        bool retry, status, duplicate, dropped; // 依次标记补发、状态包、注入重复包和注入丢弃。
        std::size_t bytes; // 编码后报文的字节数，包含协议头和 CRC。
        // requestedUs 是补发请求时间。anchorUs 对 DATA 首发或重复包取计划采样时刻，
        // 对补发取请求时刻，对 STATUS 取确认时刻。planUs 为原计划时刻，adjustedUs 为实际限速节拍的到期时刻。
        // startUs 为实际尝试时刻。callStartUs、submitReturnUs 用于标记传输层调用开始和提交返回。
        std::uint64_t requestedUs, anchorUs, planUs, adjustedUs, startUs, callStartUs, submitReturnUs;
    };

    std::optional<Dispatch> inFlight_; // 传输层已接纳且尚未取得完成结果的唯一在途调度。
    // 轮询并核对当前在途令牌，取得完成结果后结算。
    bool pollSend(IUdpTransport &, const std::function<std::uint64_t()> &clock);
    // 根据一次发送尝试的结果推进相应队列或首发游标，并写入计数和时序统计。
    void finishDispatch(const Dispatch &, bool success, std::uint64_t end,
                        bool pendingCompletion = false);

    Config config_; // 构造时取得的引擎配置，包含跟踪和故障注入选项。
    unsigned rate_; // 当前调度使用的有效速率预算，单位 Mbps。
    // 每个模块按接纳顺序保留至多四帧，同时用于首发调度和查找补发数据。
    using ModuleCache = std::deque<std::shared_ptr<Slot>>;
    static constexpr std::size_t CacheCapacity = 4;
    std::array<ModuleCache, 2> caches_;
    std::size_t unsubmittedFragments(const Slot &) const;
    ModuleCache::const_iterator oldestRetirable(const ModuleCache &) const;
    std::array<ModuleStats, 2> stats_; // 各模块的累计计数和首发成功帧账本。
    std::array<TimingHistogram, 2> duration_; // 首发全部成功的帧从实际采样到末片结算的耗时直方图。
    std::array<TimingHistogram, 2> gaps_; // 同一模块相邻首发的实际开始间隔，排除注入丢弃。
    std::array<TimingHistogram, 2> gapDeviation_; // 上述首发报文对的实际与计划间隔的绝对偏差。
    std::array<TimingHistogram, 2> planLateness_; // 首发相对原计划时刻的迟延，包含注入丢弃的尝试。
    std::array<TimingHistogram, 2> retryWait_; // 从收到补发请求到开始补发调度的等待时间。
    std::array<TimingHistogram, 2> readyToFirst_; // 交接跟踪中的帧就绪到首片尝试的等待时间。
    std::array<std::vector<FirstDispatchEvent>, 2> worstFirstDispatch_; // 每模块首片等待最长的交接记录。
    DispatchCounts dispatchCounts_; // 交接跟踪的累计调度计数，重复包归入所属模块的 DATA。
    DispatchIdentity previousDispatch_; // 交接跟踪中最近一次已结算调度的身份和起止时刻。
    FragmentDispatchCounts fragmentCounts_; // 分片跟踪的累计调度计数，重复包单列。
    std::array<GapPacket, 3> previousGapPacket_{}; // 全局、NDI 首发、EP 首发各自上一条纳入间隔统计的报文。
    std::array<WorstGap, 3> worstPacketGaps_{}; // 按上述顺序保留各口径中间隔偏差最大的报文对。
    std::vector<WorstGap> globalGapViolationPairs_; // 按出现顺序保留的全局发包间隔超限明细。
    std::vector<GapEpFrame> gapPreviousEpFrames_; // 已保留的超限明细所引用的前一报文所属 EP 帧。
    std::shared_ptr<Slot> lastEpDataSlot_; // 超限明细未满时，持有最近一次纳入全局间隔统计的 EP 首发帧槽。
    std::vector<TimingHistogram> fragmentSpanHistograms_; // 开启分片跟踪后为各模块记录整帧首发跨度。
    std::array<std::shared_ptr<const FragmentSpan>, 2> worstFragmentSpan_; // 各模块首片尝试到末片结算跨度最大的一帧。
    std::shared_ptr<const FragmentSpan> worstNdiWait_; // 就绪到首片尝试等待最长的已结算 NDI 帧。
    std::shared_ptr<const FragmentSpan> worstNdiWaitEp_; // 与上述等待重叠最长的已选 EP 帧，首发结算后填入。
    std::shared_ptr<const FragmentSpan> worstNdiReadyToEnd_; // 就绪到末片结算总耗时最长的 NDI 帧。
    std::weak_ptr<Slot> pendingNdiWaitEp_; // 关联 EP 帧槽的弱引用，供该帧结算时回填首发跨度。
    std::array<std::uint64_t, 2> lastStart_{}; // 各模块上一条纳入间隔统计的首发实际开始时刻。
    std::array<std::uint64_t, 2> lastPlan_{}; // 各模块上一条纳入间隔统计的首发原计划时刻。
    std::array<std::uint64_t, 2> nextSample_{}; // 各模块下次计划采样时刻，用于判断是否暂缓补发。
    // 两类补发共用容量上限。请求时尚未尝试首发的片可能只是尾部还未发完。
    std::deque<Retry> retries_, earlyRetries_;
    static constexpr unsigned MaxPriorityRun = 8;
    unsigned retryPriorityRun_ = 0; // 两队均非空时，限制连续优先服务的次数。
    std::deque<QueuedStatus> statuses_; // 引擎接纳的 STATUS 队列，按入队顺序发送。
    // 两套节拍均采用微秒乘以有效速率的整数刻度，除以有效速率可换回微秒。
    std::uint64_t allowedTick_ = 0; // 实际限速门槛，由所有推进的报文调度更新。
    std::uint64_t originalTick_ = 0; // DATA 原计划的推进刻度，由首发和注入重复包更新。
    TimingHistogram globalGaps_; // 全局相邻报文的实际调度开始间隔。
    TimingHistogram globalDeviation_; // 全局实际与计划发包间隔的绝对偏差。
    std::uint64_t statusAccepted_ = 0; // 已接纳入队的 STATUS 数。
    std::uint64_t statusSent_ = 0; // 发送端结算成功的 STATUS 数。
    std::uint64_t statusDropped_ = 0; // 因负载超限或队列已满而未入队的 STATUS 数。
    std::uint64_t statusSendErrors_ = 0; // 已结算且发送结果为非成功的 STATUS 数。
    std::uint64_t statusCancelled_ = 0; // 停止时从队列撤销的未结算 STATUS 数。
    std::uint64_t statusHigh_ = 0; // STATUS 队列的历史最大长度。
    std::uint64_t statusLatency_ = 0; // STATUS 确认到发送结算的最大耗时，单位微秒。
    std::uint64_t invalidFeedback_ = 0; // NACK 解码或报文校验失败的反馈数。
    std::uint64_t sourceRejected_ = 0; // 来源校验未通过的反馈数。
    std::uint64_t globalViolations_ = 0; // 全局发包间隔偏差达到或超过 1 ms 的次数。
    GlobalGapBreakdown gapBreakdown_;
    runner_detail::WorkerTiming senderTiming_;
    enum class GapKind { Single, Fragment, Retry, Auxiliary };
    GapKind lastGapKind_ = GapKind::Auxiliary;
    bool lastSampleLate_ = false;
    std::uint64_t rateChanges_ = 0; // 运行中有效速率实际更新的次数。
    std::uint32_t nextStatus_; // 下一条接纳的 STATUS 使用的序号。
    std::uint64_t asyncToken_ = 0; // 每次向传输层提交时递增，用于核对异步完成结果。
    static constexpr std::size_t MaxPacketEvents = 32; // 延迟评分较高的报文事件明细上限。
    std::vector<PacketEvent> worst_; // 当前保留的高延迟评分报文事件。
    std::size_t lowestPacketEvent_ = 0; // 已保留事件中评分最低者的下标，供新事件比较及替换。
    std::vector<InitialDeadlineEvent> initialDeadlineEvents_; // 当前保留的超期时长最大的首发帧事件。

    // 所有首发尝试结算后，判定整帧首发结果、截止时间和跟踪记录。
    void finalize(Slot &, std::uint64_t ended);
    // 处理缓存退役或停止，撤销槽内待发重复包和待补发下标。
    void cancel(Slot &, bool stopping);
    // 按延迟评分维护容量固定的报文事件明细。
    void recordEvent(const PacketEvent &);
    // 首片尝试结算时记下等待时间，以及从接纳到首片尝试之间的调度情况。
    void recordFirstDispatch(Slot &, std::uint64_t pacingDueUs);
    // 检查节拍，选取至多一个报文并提交。允许推迟时，遇背压保留队列位置和节拍。
    bool stepInternal(std::uint64_t nowUs,
                      const std::function<SendDisposition(const std::uint8_t *, std::size_t)> &,
                      const std::function<std::uint64_t()> &clock, bool allowDefer);
    // 估算在 EP 分片边界插入一个单包 NDI 后，两帧剩余的截止时间预算是否允许让行。
    bool canServeNdiAtEpBoundary(const Slot &ndi, const Slot &ep, std::uint64_t now) const;
    // 累加一片首发的结算记录、相邻分片的节拍等待以及传输调用耗时。
    void recordFragment(Slot &, FragmentInterval);
    // 整帧首发结算时发布只读时序，更新首发跨度分布和最长等待样本。
    void finishFragmentSpan(Slot &);
};
} // 命名空间 rt::v2 结束
