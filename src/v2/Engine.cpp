#include "v2/Engine.h"
#include "protocol/Checksum.h"
#include "protocol/PacketCodec.h"
#include "core/SamplingClock.h"
#include <algorithm>
#include <bitset>
#include <limits>
#include <string_view>

namespace rt::v2 {
namespace {
std::uint64_t absDiff(std::uint64_t a, std::uint64_t b) {
    return a > b ? a - b : b - a;
}
} // 匿名命名空间结束

// 先对原始业务负载计算整帧 CRC，再按分片下标把帧编码为可发送的 DATA 报文。
EncodedPayload::EncodedPayload(const Frame &f) : byteSize(f.bytes.size()), crc(rt::crc32(f.bytes)) {
    const auto count = f.fragmentCount();
    // reserve 只预留 count 个元素的容量。每次 push_back 才增加一个元素。
    // 循环结束后 packets.size() 等于实际分片数。
    packets.reserve(count);
    // 例如 1 MiB 负载包含 730 个满片和一个 296 字节尾片，因此这里只编码 731 个报文。
    for (std::uint16_t i = 0; i < count; ++i)
        packets.push_back(encodeData(f, i));
}

// 复制指定分片的模板，在副本上更新帧身份或重传标志。队列中其他发送动作仍可安全复用原模板。
Datagram PreparedFrame::packet(std::uint16_t index, bool retry) const {
    auto d = payload->packets.at(index);
    if (stamp)
        stamp->apply(d);
    // 将第 8 个字节（下标 7）的最低位置 1，表示重传。标志属于 CRC 的覆盖范围，
    // 改写后必须重新计算本包的校验值。
    if (retry) {
        d.bytes[7] |= 1;
        rt::writeLe32(d.bytes.data() + d.size - 4, rt::crc32(d.bytes.data(), d.size - 4));
    }
    return d;
}

// planned 和 sampled 记录计划与实际采样打点，均以主机微秒表示。协议时间戳取自 frame，设备计数另存，
// 便于区分它们的来源。
PreparedPtr prepareFrame(Frame frame, std::uint64_t planned, std::uint64_t sampled,
                         std::uint64_t ready, std::uint64_t sourceCounter) {
    auto p = std::make_shared<PreparedFrame>();
    p->moduleId = frame.moduleId;
    p->frameId = frame.frameId;
    p->timestampUs = frame.timestampUs;
    p->plannedSampleUs = planned;
    p->sampleUs = sampled;
    p->readyUs = ready;
    p->sourceCounter = sourceCounter;
    p->payload = std::make_shared<const EncodedPayload>(frame);
    // ready 为零表示调用方尚未打就绪时间戳。此处在 EncodedPayload 编码完成后读钟，
    // 耗时包含分片和 CRC 计算。
    if (!p->readyUs)
        p->readyUs = rt::monotonicUs();
    return p;
}

StaticEpPayload::StaticEpPayload(Bytes data) {
    // 将 data 移入 EP 模板帧。帧号和时间戳先用 0 占位，取包时在报文副本中填入本次采样的值。
    Frame base{EpModule, 0, 0, std::move(data)};
    // 计算整帧 CRC 并将各分片编码为 DATA 报文，保存只读结果供后续采样共享。
    payload_ = std::make_shared<const EncodedPayload>(base);
}

// 静态 EP 负载沿用同一组分片，每次采样只生成本帧的身份信息及 CRC 修正量。
PreparedPtr StaticEpPayload::sample(std::uint32_t id, std::uint64_t planned,
                                    std::uint64_t sampled) const {
    // 为本次采样创建预备帧，并记录模块号和帧号。
    auto p = std::make_shared<PreparedFrame>();
    p->moduleId = EpModule;
    p->frameId = id;
    p->timestampUs = sampled; // 将实际采样时刻用作随 DATA 报文发送的协议时间戳。
    p->plannedSampleUs = planned; // 主机原定的采样时刻，供发送调度使用。
    p->sampleUs = sampled; // 主机实际采样打点，用于计算首发截止时间和耗时。

    p->payload = payload_; // 共享构造阶段已编码好的只读分片模板。
    // 计算改写帧号和时间戳后的包尾 CRC 异或修正量，供取包时应用到报文副本。
    p->stamp = makeDataStamp(payload_->packets, id, sampled);

    // 帧信息和 CRC 修正量准备好后，用主机单调时钟记录就绪时刻。
    p->readyUs = rt::monotonicUs();
    return p; // 返回只读预备帧，供发送侧使用。
}

// 将一帧记入账本，供收发两端比较各项汇总值。
void Ledger::add(const PreparedFrame &p) {
    ++count; // 已入账帧数加一。
    idSum += p.frameId; // 累加本帧的帧号。
    crcSum += p.payload->crc; // 累加整帧原始负载的 CRC32。
    stampSum += p.timestampUs; // 累加随 DATA 报文发送的协议时间戳。
}

// config_ 从按值传入的 c 移动构造，随后用于初始化 rate_ 和 nextStatus_。
// rate_ 从配置档位及非零的观测速率、路径限速和实时链路速率中取最小值，单位为 Mbps。
// nextStatus_ 是第一条入队 STATUS 的序号，之后每接纳一条 STATUS 就递增一次。
Engine::Engine(Config c, unsigned liveLinkMbps)
    : config_(std::move(c)), rate_(effectiveMbps(config_, liveLinkMbps)),
      nextStatus_(config_.initialStatusSequence) {
    validateConfig(config_); // 检查链路档位、端口和采样频率等配置，无效时抛出异常并中止构造。

    // reserve 提前分配诊断记录的空间，实际记录在引擎运行时插入。
    // worst记录的是单个报文的延迟，intialDeadlineEvents_记录的是整帧首发超期
    worst_.reserve(MaxPacketEvents); // 延迟评分较高的报文事件。
    initialDeadlineEvents_.reserve(32); // 首发超期时长最大的帧事件。

    // 启用交接跟踪时，为 NDI 和 EP 各预留 32 条从帧就绪到首片尝试发送的记录。
    if (config_.handoffTrace)
        for (auto &events : worstFirstDispatch_)
            events.reserve(32);
    if (config_.fragmentTrace) {
        // resize 为 NDI 和 EP 各创建一个直方图，统计首片尝试发送到末片结算的耗时。
        fragmentSpanHistograms_.resize(caches_.size());
        // 为全局发包间隔偏差超限的相邻报文对预留明细空间。
        globalGapViolationPairs_.reserve(MaxGlobalGapViolationPairs);
        // 若报文对的前一包是 EP 首发分片，明细可引用该分片所属的帧。
        // 每对最多关联一帧，沿用报文对的容量上限。
        gapPreviousEpFrames_.reserve(MaxGlobalGapViolationPairs);
    }
}

std::size_t Engine::unsubmittedFragments(const Slot &slot) const {
    // next 在本地结算时推进，传输层已经接纳的在途首发片要单独扣除。
    const bool originalInFlight = inFlight_ && inFlight_->slot.get() == &slot &&
                                  !inFlight_->retry && !inFlight_->duplicate;
    return slot.p->payload->packets.size() - slot.next - (originalInFlight ? 1 : 0);
}

Engine::ModuleCache::const_iterator Engine::oldestRetirable(const ModuleCache &cache) const {
    return std::find_if(cache.begin(), cache.end(), [this](const auto &slot) {
        return slot->finalized || unsubmittedFragments(*slot) == 0;
    });
}

bool Engine::canSubmit(std::uint8_t moduleId) const {
    const auto &cache = caches_.at(moduleId - 1);
    return cache.size() < CacheCapacity || oldestRetirable(cache) != cache.end();
}

// 处理缓存淘汰或发送停止时的结算。stopping 为真表示发送停止，否则表示缓存淘汰。
void Engine::cancel(Slot &s, bool stopping) {
    s.duplicatePending = false; // 取消尚未提交的注入重复包。
    auto &m = stats_[s.p->moduleId - 1]; // 取本帧所属模块的统计。

    // 同一帧的在途补发在缓存退役后仍可完成。
    const bool pending = inFlight_ && inFlight_->slot.get() == &s;
    const auto left = unsubmittedFragments(s);

    // 停止时将尚未结算的帧记为首发不完整。缓存淘汰时，若只剩最后一片首发在途，则等它完成后再结算。
    if (!s.finalized && (stopping || left)) {
        ++m.initialIncomplete;
        if (stopping)
            m.unsentAtStop += left;
        else
            m.unsentEvicted += left;
        s.finalized = true;
        // 结束关联的 EP 帧明细对整帧首发结算的等待。
        if (s.gapEpFrameIndex)
            gapPreviousEpFrames_[*s.gapEpFrameIndex].awaitingFinalize = false;
    }

    // 淘汰时，集合中已提交的在途补发仍可完成，因此从取消数中扣除它。
    // 停止时，集合中尚未结算的补发全部计入取消。
    m.retryCancelled +=
        s.pendingRetries.size() -
        (!stopping && pending && inFlight_->retry && s.pendingRetries.count(inFlight_->index) ? 1
                                                                                              : 0);
    s.pendingRetries.clear(); // 清理本帧的补发去重下标，由调用方清理全局补发队列。
}

bool Engine::submit(PreparedPtr p, FrameHandoff handoff) {
    // 校验帧指针、编码负载和模块号，并核对分片数是否与原始负载长度相符。
    if (!p || !p->payload || (p->moduleId != 1 && p->moduleId != 2) ||
        p->payload->packets.size() != rt::fragmentCount(p->payload->byteSize))
        throw std::invalid_argument("invalid prepared V2 frame");

    // NDI 和 EP 的模块号为 1 和 2，分别对应缓存下标 0 和 1。
    const auto id = p->moduleId - 1;
    auto &cache = caches_[id];
    // 四个槽都有首发片待提交时，拒收整帧，让之前接纳的帧继续完成首发。
    if (cache.size() == CacheCapacity) {
        const auto retired = oldestRetirable(cache);
        if (retired == cache.end()) {
            ++stats_[id].ingressRejectedFrames;
            stats_[id].ingressRejectedFragments += p->payload->packets.size();
            return false;
        }
        const auto &old = *retired;
        cancel(*old, false);
        for (auto *queue : {&retries_, &earlyRetries_}) {
            queue->erase(std::remove_if(queue->begin(), queue->end(),
                                        [&](const Retry &r) { return r.slot == old; }),
                         queue->end());
        }
        if (earlyRetries_.empty())
            retryPriorityRun_ = 0;
        cache.erase(retired);
    }

    // 为新帧创建独立的发送状态，并将预备帧的共享指针移入帧槽。
    auto slot = std::make_shared<Slot>();
    slot->p = std::move(p);

    // 分片跟踪先保存采样、就绪和交接的时间，之后逐片记录首发时序。
    if (config_.fragmentTrace) {
        slot->fragmentTrace = std::make_shared<FragmentSpan>();
        auto &span = *slot->fragmentTrace;
        span.moduleId = slot->p->moduleId;
        span.frameId = slot->p->frameId;
        span.sampleUs = slot->p->sampleUs;
        span.readyUs = slot->p->readyUs;
        span.enqueuedUs = handoff.enqueuedUs;
        span.dequeuedUs = handoff.dequeuedUs;
        // 按分片数预留记录空间，首发尝试结算时再逐条写入。
        span.fragments.reserve(slot->p->payload->packets.size());
    }

    // 交接跟踪保存接纳时的调度情况，用于分析从帧就绪到首片尝试发送的等待。
    if (config_.handoffTrace) {
        slot->firstDispatch = std::make_unique<FirstDispatchEvent>();
        auto &event = *slot->firstDispatch;
        event.moduleId = slot->p->moduleId;
        event.frameId = slot->p->frameId;
        event.sampleUs = slot->p->sampleUs;
        event.readyUs = slot->p->readyUs;
        event.handoff = std::move(handoff);
        // 将限速节拍刻度向上取整为微秒，得到当时允许下次发包的时刻。
        event.admissionPacingDueUs = (allowedTick_ + rate_ - 1) / rate_;
        // 保存最近一次已结算的调度和累计计数，后续可计算首片尝试前穿插的调度次数。
        event.previousAtSubmit = previousDispatch_;
        slot->countsAtSubmit = dispatchCounts_;

        // 新帧入缓存前，每个模块取最早的首发未结算帧或仍有注入重复包待发的帧。
        // 保存当时的队首候选，供后续分析新帧等待期间的调度竞争。
        for (std::size_t i = 0; i < caches_.size(); ++i) {
            for (const auto &candidate : caches_[i]) {
                if (candidate->finalized && !candidate->duplicatePending)
                    continue;
                const auto &frame = *candidate->p;
                // 截止时刻从实际采样起算，剩余片数按尚未结算的首发分片统计。
                event.headsAtSubmit[i] = {frame.moduleId,
                                          frame.frameId,
                                          frame.sampleUs +
                                              (frame.moduleId == NdiModule ? 15000u : 18000u),
                                          candidate->next,
                                          frame.payload->packets.size() - candidate->next,
                                          candidate->duplicatePending};
                break;
            }
        }
    }

    // 新槽排到本模块缓存尾部，累计接纳帧数并更新历史缓存峰值。
    cache.push_back(slot);
    ++stats_[id].accepted;
    stats_[id].cacheHighWater = std::max<std::uint64_t>(stats_[id].cacheHighWater, cache.size());
    return true;
}

// 将状态快照编码为单个 STATUS 数据报。返回值表示快照是否成功进入待发队列。
bool Engine::submitStatus(Bytes payload, std::uint64_t when) {
    // 1472 字节的数据报扣除 24 字节报头和 4 字节 CRC，最多携带 1444 字节负载。
    // 待发队列最多保留 64 条 STATUS。拒收时计入丢弃，并在分配序号前返回。
    if (payload.size() > 1444 || statuses_.size() >= 64) {
        ++statusDropped_;
        return false;
    }

    // 使用当前 STATUS 序号后递增计数器。when 是状态确认时刻，单位为微秒。
    Status s;
    s.sequence = nextStatus_++;
    s.timestampUs = when;
    s.payload = std::move(payload);

    // 将编码后的数据报、确认时刻和序号一起追加到队尾，供后续调度和延迟统计使用。
    statuses_.push_back({encodeStatus(s), when, s.sequence});

    // 累计接纳数加一，并用入队后的实际长度更新队列的历史峰值。
    ++statusAccepted_;
    statusHigh_ = std::max<std::uint64_t>(statusHigh_, statuses_.size());
    return true;
}

// 处理接收端发来的缺片请求，从发送缓存查找原帧并逐片安排补发。
// p 指向 NACK 报文的首字节，n 是报文字节数，now 是发送端处理这次反馈的微秒时刻。
void Engine::feedback(const std::uint8_t *p, std::size_t n, std::uint64_t now) {
    try {
        // 解码时校验报文格式、CRC、模块号和协议允许的片号范围。
        const auto nack = decodeNack(p, n);

        // 模块号 1 和 2 分别对应下标 0 和 1。解码成功便计入该模块收到的 NACK 数。
        auto &m = stats_[nack.moduleId - 1];
        ++m.nacks;

        // 在所属模块的发送缓存中按帧号查找原帧。找不到时记录一次缓存未命中。
        auto &cache = caches_[nack.moduleId - 1];
        auto it = std::find_if(cache.begin(), cache.end(), [&](const auto &s) {
            return s->p->frameId == nack.frameId;
        });
        if (it == cache.end()) {
            ++m.cacheMisses;
            return;
        }

        // 按原帧的负载字节数算出总片数。只要有一个请求下标达到或超过总片数，就拒绝整条 NACK。
        try {
            validateIndices(nack, rt::fragmentCount((*it)->p->payload->byteSize));
        } catch (const ProtocolError &) {
            ++m.invalidNacks;
            return;
        }

        // 累计通过下标校验的请求片数，其中也包含稍后因重复或队满而跳过的请求。
        m.requestedFragments += nack.indices.size();
        auto &slot = **it;
        const auto total = slot.p->payload->packets.size();
        const auto attempted = total - unsubmittedFragments(slot);
        const bool reverse = config_.faults.reverseInitial && nack.moduleId == config_.faultModule;
        const auto beforeInitial = [&](std::uint16_t index) {
            return (reverse ? total - 1 - index : index) >= attempted;
        };
        // 入队前就检查已有任务。同一 NACK 内的重复下标不代表收到了第二次反馈。
        if (config_.prioritizeRetries && !slot.repeatedAfterInitial && !slot.pendingRetries.empty()) {
            slot.repeatedAfterInitial =
                std::any_of(nack.indices.begin(), nack.indices.end(), [&](auto index) {
                    return !beforeInitial(index) && slot.pendingRetries.count(index);
                });
        }
        // 大帧暂时停顿也可能触发接收端尾部 NACK。这些请求仍会补发，但不能长期挡住
        // 已经尝试首发的缺片。若首发后再次请求同一片，保留首次请求的时间并提升任务。
        std::bitset<(rt::MaxFrameBytes + rt::PayloadStep - 1) / rt::PayloadStep> promote;
        for (auto index : nack.indices) {
            const bool early = beforeInitial(index);

            // 集合包含本帧已排队或在途的补发片号。片号已登记时，将本次请求计为重复。
            if (slot.pendingRetries.count(index)) {
                ++m.duplicatePending;
                if (!early && !earlyRetries_.empty())
                    promote.set(index);
                continue;
            }

            // 两个模块共用一个最多容纳 4096 条任务的补发队列。队满时拒收当前分片请求。
            if (retries_.size() + earlyRetries_.size() >= 4096) {
                ++m.retryQueueDrops;
                continue;
            }

            // 登记单个待补发片号供后续去重，再将帧槽共享指针、分片下标和请求时刻一并入队。
            slot.pendingRetries.insert(index);
            auto &queue = config_.prioritizeRetries && early ? earlyRetries_ : retries_;
            queue.push_back({*it, index, now});
            if (early)
                ++m.retryQueuedBeforeInitial;
        }

        // 每个 NACK 最多遍历一次低优先级队列处理提升。已在途的任务不在队列中。
        if (!earlyRetries_.empty() && promote.any()) {
            const auto upgrade = [&](const Retry &r) {
                if (r.slot != *it || !promote.test(r.index))
                    return false;
                retries_.push_back(r);
                ++m.retryPromoted;
                return true;
            };
            const auto tail = std::remove_if(earlyRetries_.begin(), earlyRetries_.end(), upgrade);
            earlyRetries_.erase(tail, earlyRetries_.end());
            if (earlyRetries_.empty())
                retryPriorityRun_ = 0;
        }

        // 只统计队列中属于本模块的待发补发任务，再更新该模块的历史峰值。
        // 补发提交给传输层后即出队，片号在发送结算时才从 pendingRetries 中移除。
        const auto sameModule = [&](const Retry &r) { return r.slot->p->moduleId == nack.moduleId; };
        const auto modulePending = std::count_if(retries_.begin(), retries_.end(), sameModule) +
                                   std::count_if(earlyRetries_.begin(), earlyRetries_.end(), sameModule);
        m.retryHighWater = std::max<std::uint64_t>(m.retryHighWater, modulePending);
    } catch (const ProtocolError &) {
        // 报文解码失败记入全局无效反馈数，命中缓存后的下标校验错误由内层按模块统计。
        ++invalidFeedback_;
    }
}

// 更新有效发送速率。rate 的单位是 Mbps，now 是当前时刻，单位为微秒。
void Engine::setEffectiveMbps(unsigned rate, std::uint64_t now) {
    // 零速率无法用于节拍换算，新旧速率相同时直接返回。
    if (!rate || rate == rate_)
        return;

    // allowedTick_ 记录实际最早何时允许发下一个包，originalTick_ 记录 DATA 的原计划发送节拍。
    // 节拍按微秒乘以速率保存。先除以旧速率并向上取整到微秒，再乘新速率写回节拍。
    // 保留 DATA 原计划对应的时刻，后续可据此统计实际发送迟延。
    allowedTick_ = ((allowedTick_ + rate_ - 1) / rate_) * rate;
    originalTick_ = ((originalTick_ + rate_ - 1) / rate_) * rate;
    rate_ = rate;

    // 用新速率把 now 换成节拍。实际门槛取当前时刻与换算后的门槛中较晚的一个。
    allowedTick_ = std::max(allowedTick_, now * rate_);

    // 累计实际生效的速率切换次数。
    ++rateChanges_;
}

// 记录指定模块下次计划采样的时刻 time，单位为微秒。
// 若补发包预计会占线到未来的采样点，调度器会暂缓补发，为新帧首发留出机会。
void Engine::setNextSample(std::uint8_t id, std::uint64_t time) {
    // NDI 和 EP 的模块号分别为 1 和 2，对应数组下标 0 和 1。
    if (id == 1 || id == 2)
        nextSample_[id - 1] = time;
}

// 扫描 NDI 和 EP 的缓存，供 nextDueUs() 判断是否还有首发相关的调度任务。
bool Engine::pendingInitial() const {
    for (const auto &c : caches_)
        for (const auto &s : c)
            // 首发尚未结算时立即返回。首发已结算的帧也可能还有注入重复包待发。
            if (!s->finalized || s->duplicatePending)
                return true;
    return false;
}

// 返回发送线程下次可检查发包的时刻，单位为微秒。特殊返回值表示在途或空闲。
std::uint64_t Engine::nextDueUs() const {
    if (inFlight_)
        return 0; // 已有在途报文时，下一次调度优先轮询完成事件。

    // STATUS、首发相关任务和补发都排空时，用 UINT64_MAX 表示暂无发包时刻。
    // 发送线程仍会等待新工作，或按反馈轮询等其他期限唤醒。
    if (statuses_.empty() && !pendingInitial() && retries_.empty() && earlyRetries_.empty())
        return UINT64_MAX;

    // 将实际限速门槛换成微秒，向上取整到第一个达到门槛的整微秒时刻。
    return (allowedTick_ + rate_ - 1) / rate_;
}

// 整帧的首发尝试都得到结果后统一结算。end 是最后一次首发尝试的结算时刻，单位为微秒。
void Engine::finalize(Slot &s, std::uint64_t end) {
    // 帧槽只结算一次，避免重复计数或入账。
    if (s.finalized)
        return;
    s.finalized = true;
    auto &m = stats_[s.p->moduleId - 1];

    // 首发耗时从实际采样算到末片结算。结束打点早于采样时按 0 计，避免无符号减法下溢。
    const auto elapsed = end >= s.p->sampleUs ? end - s.p->sampleUs : 0;
    // NDI 的首发时限为 15 毫秒，EP 为 18 毫秒，换算成微秒与 elapsed 比较。
    const auto limit = s.p->moduleId == 1 ? 15000ULL : 18000ULL;

    // 所有分片的首发都取得本地发送成功结果时，才记为完整首发，并写入账本和耗时统计。
    if (s.successful == s.p->payload->packets.size()) {
        ++m.initialComplete;
        m.submitted.add(*s.p);
        duration_[s.p->moduleId - 1].add(elapsed, limit);
    } else
        ++m.initialIncomplete;

    // 开启分片跟踪时，汇总从首片尝试到末片结算的逐片时序记录。
    if (s.fragmentTrace)
        finishFragmentSpan(s);

    // 无论首发是否完整，耗时严格超过该模块的时限都计为超期。
    if (elapsed > limit) {
        ++m.deadlineMisses;
        const auto &p = *s.p;
        // 记录帧号、采样和首发打点、绝对截止时刻以及首发完整性，供后续定位迟延。
        InitialDeadlineEvent event{
            p.moduleId, p.frameId,          p.plannedSampleUs,
            p.sampleUs, p.readyUs,          s.firstAttemptUs,
            end,        p.sampleUs + limit, s.successful == p.payload->packets.size(),
            {}};
        // 开启交接跟踪时，也附上首片调度记录以分析帧就绪后的等待。
        if (s.firstDispatch)
            event.firstDispatch = *s.firstDispatch;

        // 最多保留 32 条超期明细。列表满后，只有超期更久的新记录才替换超期最短的旧记录。
        if (initialDeadlineEvents_.size() < 32) {
            initialDeadlineEvents_.push_back(event);
        } else {
            auto smallest =
                std::min_element(initialDeadlineEvents_.begin(), initialDeadlineEvents_.end(),
                                 [](const auto &left, const auto &right) {
                                     return left.overrunUs() < right.overrunUs();
                                 });
            if (event.overrunUs() > smallest->overrunUs())
                *smallest = event;
        }
    }
}

// 开启分片跟踪后，在每片首发尝试结算时记录本片时序，并更新整帧耗时统计。
void Engine::recordFragment(Slot &slot, FragmentInterval row) {
    auto &span = *slot.fragmentTrace;
    if (span.fragments.empty()) {
        // 首片尝试时刻是整帧首发跨度的起点。
        span.firstAttemptUs = row.attemptUs;
        // 保存首片计入前的全局调度计数，供整帧结算时统计穿插的调度次数。
        slot.fragmentCountsAtFirst = fragmentCounts_;
    } else {
        // 从同一帧上一片的首发结算时刻起，计算到本片尝试前有多少时间归入限速等待。
        const auto previousEnd = span.fragments.back().endUs;
        // 若上一片结算时已允许发包，等待为 0。否则计到允许发包的时刻，最迟计到本片尝试时刻。
        row.pacingGapUs = std::clamp(row.pacingDueUs, previousEnd, row.attemptUs) - previousEnd;
        // 整帧的限速等待等于各相邻首发分片之间这部分时间之和。
        span.pacingGapUs += row.pacingGapUs;
    }
    if (row.called) {
        // 首次调用前的等待从首片尝试算起，后续调用间隔从上一次调用对应的结算时刻算起。
        if (span.callCount == 0)
            span.beforeFirstCallUs = row.callStartUs - span.firstAttemptUs;
        else
            span.betweenCallsUs += row.callStartUs - slot.lastCallEndUs;
        // 累计从调用开始到本地结算的耗时，包含异步发送等待完成结果的时间。
        span.ownCallUs += row.endUs - row.callStartUs;
        slot.lastCallEndUs = row.endUs;
        ++span.callCount;
    }
    // 故障注入丢弃的分片也有一条首发尝试记录。
    span.fragments.push_back(row);
}

// 末片首发结算后，汇总逐片时序，并保留耗时最长的帧供诊断。
void Engine::finishFragmentSpan(Slot &slot) {
    auto &span = *slot.fragmentTrace;
    span.endUs = span.fragments.back().endUs;
    // 所有分片的首发都在本地结算为成功，才算首发完整。
    span.complete = slot.successful == slot.p->payload->packets.size();
    // 直方图只把严格超过阈值的样本计入超限，这里需把恰好 18 毫秒的样本也计入。
    fragmentSpanHistograms_[span.moduleId - 1].add(span.spanUs(), 17999);
    // 从最后一个实际调用传输层的分片在本地结算起，计到本帧末片首发结算。若末片也调用了传输层，两者相差 0。
    if (span.callCount)
        span.afterLastCallUs = span.endUs - slot.lastCallEndUs;
    else
        // 整帧都未调用传输层时，整个首发跨度归入首次调用前的时间。
        span.beforeFirstCallUs = span.spanUs();
    // 首片的快照取在它自身计数前，因此差值也包含本帧此前的首发调度。
    const auto &atFirst = slot.fragmentCountsAtFirst;
    span.intervening = {fragmentCounts_.ndi - atFirst.ndi, fragmentCounts_.ep - atFirst.ep,
                        fragmentCounts_.status - atFirst.status,
                        fragmentCounts_.retry - atFirst.retry,
                        fragmentCounts_.duplicate - atFirst.duplicate};
    // 末片尚未计数，扣去本帧前 N−1 片后，剩下的就是首发期间穿插的其他调度。
    auto &sameModule = span.moduleId == NdiModule ? span.intervening.ndi : span.intervening.ep;
    sameModule -= span.fragments.size() - 1;

    // 结算后的记录由诊断条目共享，每个模块各自保留首片尝试到末片结算跨度最长的一帧。
    slot.finishedSpan = std::move(slot.fragmentTrace);
    auto &worst = worstFragmentSpan_[span.moduleId - 1];
    if (!worst || span.spanUs() > worst->spanUs())
        worst = slot.finishedSpan;
    if (span.moduleId == EpModule) {
        // 若发包间隔超限记录中的前一个报文来自本帧，为该记录补上整帧时序。
        if (slot.gapEpFrameIndex) {
            auto &frame = gapPreviousEpFrames_[*slot.gapEpFrameIndex];
            frame.span = slot.finishedSpan;
            frame.awaitingFinalize = false;
        }
        // 若最长 NDI 等待已关联到本帧，此时可以回填完整的 EP 首发时序。
        if (pendingNdiWaitEp_.lock().get() == &slot) {
            worstNdiWaitEp_ = slot.finishedSpan;
            pendingNdiWaitEp_.reset();
        }
        return;
    }
    // NDI 分别比较就绪到末片结算的总耗时、就绪到首片尝试的等待。只有后者刷新时才重新匹配 EP 帧。
    if (!worstNdiReadyToEnd_ || span.readyToEndUs() > worstNdiReadyToEnd_->readyToEndUs())
        worstNdiReadyToEnd_ = slot.finishedSpan;
    if (worstNdiWait_ && span.readyToFirstUs() <= worstNdiWait_->readyToFirstUs())
        return;
    worstNdiWait_ = slot.finishedSpan;
    worstNdiWaitEp_.reset();
    pendingNdiWaitEp_.reset();
    // 在缓存中选出与 NDI 首片等待区间重叠最久的 EP 帧。尚未结算的帧只算到最近一片的结算时刻。
    std::uint64_t longestOverlap = 0;
    for (const auto &ep : caches_[EpModule - 1]) {
        const auto *observed = ep->finishedSpan ? ep->finishedSpan.get() : ep->fragmentTrace.get();
        if (!observed || observed->fragments.empty())
            continue;
        const auto begin = std::max(span.readyUs, observed->firstAttemptUs);
        const auto end = std::min(span.firstAttemptUs, observed->fragments.back().endUs);
        if (end <= begin || end - begin <= longestOverlap)
            continue;
        longestOverlap = end - begin;
        worstNdiWaitEp_ = ep->finishedSpan;
        pendingNdiWaitEp_ = ep;
    }
}

void Engine::recordFirstDispatch(Slot &s, std::uint64_t pacingDueUs) {
    auto &event = *s.firstDispatch;
    event.firstAttemptUs = s.firstAttemptUs;
    event.pacingDueUs = pacingDueUs;
    event.previousAtFirst = previousDispatch_;
    const auto &atSubmit = s.countsAtSubmit;
    event.intervening = {dispatchCounts_.ndi - atSubmit.ndi, dispatchCounts_.ep - atSubmit.ep,
                         dispatchCounts_.status - atSubmit.status,
                         dispatchCounts_.retry - atSubmit.retry};
    const auto i = event.moduleId - 1;
    const auto delay = event.readyToFirstUs();
    readyToFirst_[i].add(delay);
    auto &events = worstFirstDispatch_[i];
    if (events.size() < 32) {
        events.push_back(event);
        return;
    }
    auto smallest =
        std::min_element(events.begin(), events.end(), [](const auto &left, const auto &right) {
            return left.readyToFirstUs() < right.readyToFirstUs();
        });
    if (delay > smallest->readyToFirstUs())
        *smallest = event;
}

void Engine::recordEvent(const PacketEvent &event) {
    if (worst_.size() < MaxPacketEvents) {
        if (!worst_.empty() && event.scoreUs < worst_[lowestPacketEvent_].scoreUs)
            lowestPacketEvent_ = worst_.size();
        worst_.push_back(event);
        return;
    }
    if (event.scoreUs <= worst_[lowestPacketEvent_].scoreUs)
        return;
    worst_[lowestPacketEvent_] = event;
    // 原位替换当前最小样本，多个值相等时保留第一个最小项的位置，供下一次替换使用。
    const auto lowest =
        std::min_element(worst_.begin(), worst_.end(), [](const auto &a, const auto &b) {
            return a.scoreUs < b.scoreUs;
        });
    lowestPacketEvent_ = static_cast<std::size_t>(lowest - worst_.begin());
}

// 判断能否在当前 EP 分片边界先发一个 NDI 包。返回 true 时，调用方改选 NDI，并标记本 EP 帧已让行。
bool Engine::canServeNdiAtEpBoundary(const Slot &ndi, const Slot &ep, std::uint64_t now) const {
    // 每帧 EP 最多让行一次，且须已首发至少两片、此前各片全部成功。NDI 须为尚未首发的单包帧，故障注入须关闭。
    if (ep.yieldedToNdi || ep.next < 2 || ep.successful != ep.next || ndi.next ||
        ndi.p->payload->packets.size() != 1 || config_.faults.any())
        return false;
    // NDI 的 15 ms 时限从实际采样算起。EP 首片尝试后须已过去一段时间，才能据此估算每片耗时。
    const auto ndiDeadline = ndi.p->sampleUs + 15000;
    if (now >= ndiDeadline || now <= ep.firstAttemptUs)
        return false;
    // DATA 的原计划发送节拍走到 NDI 的计划采样时刻后，才允许在这个分片边界让行。
    if (originalTick_ / rate_ < ndi.p->plannedSampleUs)
        return false;

    // 从 EP 首片尝试到现在的总时间除以已首发片数，向上取整，得到平均每片耗时。
    const auto averageUs = (now - ep.firstAttemptUs + ep.next - 1) / ep.next;
    // 从最近一次 EP 首发开始算到现在，可反映最近的发送和调度等待。取两种估计中较长的一项。
    const auto recentUs = now - lastStart_[EpModule - 1];
    const auto serviceUs = std::max<std::uint64_t>(averageUs, recentUs);
    // rate_ 的单位是 Mbit/s，即每微秒传输的比特数。将线路字节数换算为微秒并向上取整。
    const auto wireUs = [this](std::uint64_t bytes) {
        return (bytes * 8 + rate_ - 1) / rate_;
    };
    // NDI 报文长度已含协议开销，再加 66 字节线路开销。其线路耗时和实测每片耗时都须能放进 NDI 的剩余时间。
    const auto ndiCost = std::max(serviceUs, wireUs(ndi.p->payload->packets.front().size + 66));
    if (ndiCost > ndiDeadline - now)
        return false;
    const auto epDeadline = ep.p->sampleUs + 18000;
    if (now >= epDeadline)
        return true; // EP 从采样算起的 18 ms 预算已用尽，优先发仍有机会按时完成的 NDI。

    const auto &payload = *ep.p->payload;
    if (ep.next >= payload.packets.size())
        return false; // 已无待首发的 EP 分片，也就无需计算余下每片的时间预算。
    // 已发的非尾片每片携带 PayloadStep 字节。对余下的有效载荷，逐片加回协议和线路开销。
    const auto remaining = payload.packets.size() - ep.next;
    const auto remainingBytes = payload.byteSize - ep.next * rt::PayloadStep;
    const auto epWireUs = wireUs(remainingBytes + remaining * (rt::Overhead + 66));
    // 从 EP 的剩余时间中预留 1 ms，再扣除插入 NDI 的耗时，余下的时间交给 EP 剩余分片。
    constexpr std::uint64_t marginUs = 1000;
    const auto available = epDeadline - now;
    if (available <= marginUs || ndiCost > available - marginUs)
        return false;
    const auto leftover = available - marginUs - ndiCost;
    // 剩余 EP 分片的总线路耗时须在余量内，实测每片耗时也不能超过平均每片可用的时间。
    return epWireUs <= leftover && serviceUs <= leftover / remaining;
}

bool Engine::step(std::uint64_t now, const SendFunction &send,
                  const std::function<std::uint64_t()> &clock) {
    return stepInternal(
        now,
        [&](const std::uint8_t *p, std::size_t n) {
            return send(p, n) ? SendDisposition::Complete : SendDisposition::Failed;
        },
        clock, false);
}

// 引擎同时只追踪一个在途调度。旧提交尚无结果时保留原状态，本轮先等待完成，避免同一下标再次提交。
bool Engine::stepTransport(std::uint64_t now, IUdpTransport &transport,
                           const std::function<std::uint64_t()> &clock) {
    if (inFlight_ && !pollSend(transport, clock))
        return false;
    const bool sent = stepInternal(
        now,
        [&](const std::uint8_t *p, std::size_t n) {
            return transport.submitDatagram(p, n, ++asyncToken_);
        },
        clock, true);
    if (inFlight_)
        pollSend(transport, clock);
    return sent;
}

bool Engine::pollSend(IUdpTransport &transport, const std::function<std::uint64_t()> &clock) {
    SendCompletion done;
    if (!transport.pollCompletion(done))
        return false;
    if (done.token != asyncToken_)
        throw std::runtime_error("Unexpected UDP completion token");
    const auto dispatch = std::move(*inFlight_);
    inFlight_.reset();
    finishDispatch(dispatch, done.disposition == SendDisposition::Complete,
                   done.observedUs ? done.observedUs : clock(), true);
    return true;
}

bool Engine::stepInternal(
    std::uint64_t now,
    const std::function<SendDisposition(const std::uint8_t *, std::size_t)> &send,
    const std::function<std::uint64_t()> &clock, bool allowDefer) {
    // 先检查链路节拍是否到期。后面的选包过程同时判断是否有待发工作，避免重复扫描队列。
    const auto adjusted = (allowedTick_ + rate_ - 1) / rate_;
    if (now < adjusted)
        return false;
    std::shared_ptr<Slot> selected;
    std::uint16_t index = 0;
    bool retry = false;
    bool earlyRetry = false;
    bool preserveOlderFrame = false;
    bool status = false;
    bool duplicate = false;
    std::uint64_t requested = 0;
    std::uint64_t anchor = now;
    // 先检查待发状态，其次比较两模块最老的未完成首发帧的截止时刻。两路都没有首发工作时，
    // 再取排队的补发请求。
    if (!statuses_.empty()) {
        status = true;
        anchor = statuses_.front().confirmedUs;
    } else {
        std::uint64_t earliest = UINT64_MAX;
        // 各模块的队首候选在本轮选择期间都由缓存持有，且只有当前发送线程会修改它们。
        const std::shared_ptr<Slot> *ndiHead = nullptr;
        for (auto &cache : caches_)
            for (auto &s : cache)
                if (!s->finalized || s->duplicatePending) {
                    if (s->p->moduleId == NdiModule)
                        ndiHead = &s;
                    const auto deadline = s->p->sampleUs + (s->p->moduleId == 1 ? 15000 : 18000);
                    if (deadline < earliest) {
                        earliest = deadline;
                        selected = s;
                    }
                    break;
                }
        if (selected) {
            if (ndiHead && selected->p->moduleId == EpModule &&
                canServeNdiAtEpBoundary(**ndiHead, *selected, now)) {
                selected->yieldedToNdi = true;
                selected = *ndiHead;
            }
            duplicate = selected->duplicatePending;
            if (duplicate)
                index = selected->duplicateIndex;
            else
                index = static_cast<std::uint16_t>(
                    config_.faults.reverseInitial && selected->p->moduleId == config_.faultModule
                        ? selected->p->payload->packets.size() - 1 - selected->next
                        : selected->next);
            anchor = selected->p->plannedSampleUs;
        } else if (!retries_.empty() || !earlyRetries_.empty()) {
            // 只改变补发内部次序。两类同时积压时，连续优先服务的次数有上限。
            earlyRetry = !earlyRetries_.empty() &&
                         (retries_.empty() || retryPriorityRun_ >= MaxPriorityRun);
            if (!earlyRetry && !earlyRetries_.empty()) {
                const auto &tail = *earlyRetries_.front().slot;
                const auto &gap = *retries_.front().slot;
                // 未收到老帧的后续确认时，提前请求可能是唯一一次有效反馈。
                // 同路新帧先收齐会推进接收端的最新帧，导致稍后收齐的老帧无法消费。
                preserveOlderFrame = !tail.repeatedAfterInitial && tail.p->moduleId == gap.p->moduleId &&
                                     rt::newerId(gap.p->frameId, tail.p->frameId);
                earlyRetry = preserveOlderFrame;
            }
            const auto &r = (earlyRetry ? earlyRetries_ : retries_).front();
            selected = r.slot;
            index = r.index;
            retry = true;
            requested = r.requestedUs;
            anchor = requested;
            const auto cost = (selected->p->payload->packets[index].size + 66) * 8ULL;
            // 已知下一次采样时刻时，应保留它的首发机会，避免被补发占用。
            for (const auto due : nextSample_) {
                // 保护即将到来的采样边界。到点后采集线程可能仍阻塞在设备读取中，
                // 下轮优先处理已经就绪的帧。
                if (due > now && now + (cost + rate_ - 1) / rate_ >= due)
                    return false;
            }
        } else
            return false;
    }
    if (selected && selected->firstDispatch && !selected->next && !retry && !duplicate)
        selected->firstDispatch->selectedUs = clock();
    Datagram packet = status ? statuses_.front().packet : selected->p->packet(index, retry);
    // 状态包或补发可能推迟 DATA，但首发的原计划时刻须保留，以便度量真实迟延。
    const auto original =
        (status || retry) ? anchor * rate_ : std::max(originalTick_, anchor * rate_);
    const auto plan = (original + rate_ - 1) / rate_;
    const auto start = clock();
    bool dropped = false;
    const auto module = status ? 3 : selected->p->moduleId;
    const bool inject = !status && module == config_.faultModule;
    const bool traceOriginal = config_.fragmentTrace && !status && !retry && !duplicate;
    if (inject && (config_.faults.dropAlways.count(index) ||
                   (!retry && config_.faults.dropFirst.count(index))))
        dropped = true;
    if (inject && !retry && config_.faults.corruptFirst.count(index))
        packet.bytes[packet.size - 1] ^= 0x80;
    std::uint64_t callStart = 0;
    SendDisposition disposition = SendDisposition::Failed;
    if (!dropped) {
        if (traceOriginal)
            callStart = clock();
        disposition = send(packet.bytes.data(), packet.size);
        // 背压表示本次没有接纳报文。在支持延后提交的路径上直接返回，保留队列位置与节拍，让下轮再试。
        if (disposition == SendDisposition::Backpressure && allowDefer)
            return false;
    }
    const auto end = disposition == SendDisposition::Pending ? 0 : clock();
    // 同步成功或失败已经有返回时刻。仅在开启跟踪且首发仍在途时额外读钟，区分提交耗时和等待完成的耗时。
    const auto submitReturn =
        traceOriginal && disposition == SendDisposition::Pending ? clock() : end;
    // 只观察正常单包首发。扣除计划等待及采集、构帧造成的晚就绪。
    if (!senderTiming_.counts.empty() && !status && !retry && !duplicate && !dropped &&
        selected->p->payload->packets.size() == 1) {
        const auto &p = *selected->p;
        const auto earliest = std::max(plan, p.readyUs);
        const auto cpu = runner_detail::processorIndex();
        if (p.sampleUs < p.plannedSampleUs + 1000)
            senderTiming_.record(cpu, p.plannedSampleUs, start > earliest ? start - earliest : 0, cpu);
    }
    // 报文字节数已包含应用头和 CRC，再加 66 字节的线路开销并换算为位。以速率为分母推进节拍，
    // 可保留亚微秒余量。
    const auto cost = (packet.size + 66) * 8ULL;
    if (!status && !retry)
        originalTick_ = original + cost;
    // 调度迟到最多积攒一个报文的发送额度，避免长时间停顿后把整帧压成一阵突发。
    const auto actual = start * rate_;
    const std::uint64_t floor = actual > cost ? actual - cost : 0;
    allowedTick_ = std::max(allowedTick_, floor) + cost;
    if (retry) {
        // 传输层拒绝本次提交时在上方直接返回，队列、去重下标和公平性计数均不推进。
        auto &stats = stats_[module - 1];
        if (earlyRetry) {
            ++stats.retryEarlyServed;
            if (preserveOlderFrame)
                ++stats.retryOlderFrameServed;
            retryPriorityRun_ = 0;
            earlyRetries_.pop_front();
        } else {
            if (!earlyRetries_.empty()) {
                ++stats.retryPriorityPasses;
                ++retryPriorityRun_;
            }
            retries_.pop_front();
        }
    }
    Dispatch dispatch{selected,  index,  retry, status,   duplicate, dropped,  packet.size,
                      requested, anchor, plan,  adjusted, start,     callStart, submitReturn};
    if (disposition == SendDisposition::Pending)
        inFlight_ = std::move(dispatch);
    else
        finishDispatch(dispatch, disposition == SendDisposition::Complete, end);
    return true;
}

void Engine::finishDispatch(const Dispatch &dispatch, bool success, std::uint64_t end,
                            bool pendingCompletion) {
    const auto &[selected, index, retry, status, duplicate, dropped, bytes, requested, anchor, plan,
                 adjusted, start, callStart, submitReturn] = dispatch;
    const auto module = status ? 3 : selected->p->moduleId;
    if (config_.fragmentTrace && !status && !retry && !duplicate)
        recordFragment(*selected, {index, plan, adjusted, start, callStart, dropped ? 0 : submitReturn,
                                   end, 0, !dropped, success, pendingCompletion});
    // 全局峰值只需上一包和当前包。复用已有时刻，不额外读钟，不保留载荷。
    GapPacket current;
    if (!dropped) {
        current = {static_cast<std::uint8_t>(module),
                   status ? statuses_.front().sequence : selected->p->frameId,
                   index,
                   status      ? "status"
                   : retry     ? "retry"
                   : duplicate ? "duplicate"
                               : "data",
                   plan,
                   start,
                   end,
                   success};
        if (!status) {
            current.plannedSampleUs = selected->p->plannedSampleUs;
            current.sampleUs = selected->p->sampleUs;
        }
        if (config_.fragmentTrace && module == NdiModule) {
            // 补发可能引用首发跟踪早已结束的帧，因此不能覆盖原有首发记录。
            const auto *span = selected->fragmentTrace ? selected->fragmentTrace.get()
                                                       : selected->finishedSpan.get();
            if (span) {
                current.enqueuedUs = span->enqueuedUs;
                current.dequeuedUs = span->dequeuedUs;
            }
        }
        if (!status && !retry && !duplicate) {
            current.readyUs = selected->p->readyUs;
            current.callStartUs = callStart;
            current.submitReturnUs = config_.fragmentTrace ? submitReturn : 0;
        }
    }
    // 最差间隔使用刚送入直方图的同一段时间。并列时保留先出现的一对，即使首个有效间隔为零。
    auto retainGap = [&](unsigned scope, std::uint64_t gap, std::uint64_t expected,
                         std::uint64_t deviation) {
        auto &worst = worstPacketGaps_[scope];
        if (!worst.current.kind || deviation > worst.deviationUs)
            worst = {previousGapPacket_[scope], current, gap, expected, deviation};
    };
    // 只把相邻两个单包 DATA 首发和采样时刻直接关联。状态、重试、重复以及分片另计。
    GapKind kind = GapKind::Auxiliary;
    if (retry)
        kind = GapKind::Retry;
    else if (!status && !duplicate)
        kind = selected->p->payload->packets.size() == 1 ? GapKind::Single : GapKind::Fragment;
    const bool sampleLate = kind == GapKind::Single &&
                            selected->p->sampleUs >= selected->p->plannedSampleUs &&
                            selected->p->sampleUs - selected->p->plannedSampleUs >= 1000;
    const auto &previous = previousGapPacket_[0];
    if (previous.startUs && !dropped) {
        const auto gap = start - previous.startUs;
        const auto expected = plan >= previous.planUs ? plan - previous.planUs : 0;
        const auto dev = absDiff(gap, expected);
        globalGaps_.add(gap);
        globalDeviation_.add(dev, 999);
        if (dev >= 1000) {
            ++globalViolations_;
            if (gap > expected)
                ++gapBreakdown_.stretched;
            else
                ++gapBreakdown_.compressed;
            if (kind != GapKind::Single || lastGapKind_ != GapKind::Single) {
                ++gapBreakdown_.otherPairs;
                if (kind == GapKind::Auxiliary || lastGapKind_ == GapKind::Auxiliary)
                    ++gapBreakdown_.statusOrDuplicate;
                else if (kind == GapKind::Retry && lastGapKind_ == GapKind::Retry)
                    ++gapBreakdown_.retryToRetry;
                else if (lastGapKind_ == GapKind::Retry)
                    ++gapBreakdown_.retryToInitial;
                else if (kind == GapKind::Retry)
                    ++gapBreakdown_.initialToRetry;
                else
                    ++gapBreakdown_.fragmentedInitials;
            } else if (sampleLate || lastSampleLate_)
                ++gapBreakdown_.withLateSample;
            else
                ++gapBreakdown_.withoutLateSample;
            if (config_.fragmentTrace && globalGapViolationPairs_.size() < MaxGlobalGapViolationPairs) {
                globalGapViolationPairs_.push_back({previous, current, gap, expected, dev});
                if (previous.moduleId == EpModule && std::string_view(previous.kind) == "data") {
                    auto &slot = *lastEpDataSlot_;
                    if (!slot.gapEpFrameIndex) {
                        slot.gapEpFrameIndex = gapPreviousEpFrames_.size();
                        gapPreviousEpFrames_.push_back(
                            {slot.p->frameId, !slot.finalized, slot.finishedSpan});
                    }
                    globalGapViolationPairs_.back().previousEpFrameIndex = slot.gapEpFrameIndex;
                }
            }
        }
        retainGap(0, gap, expected, dev);
    }
    if (!dropped) {
        previousGapPacket_[0] = current;
        lastGapKind_ = kind;
        lastSampleLate_ = sampleLate;
        if (config_.fragmentTrace) {
            // 暂时保留上一 EP 帧，直到观察到它和后继包的实际间隔。
            // 当前帧的连续分片无需重复取得共享引用。
            if (module == EpModule && !retry && !duplicate && selected.get() != lastEpDataSlot_.get() &&
                globalGapViolationPairs_.size() < MaxGlobalGapViolationPairs)
                lastEpDataSlot_ = selected;
        }
    }
    PacketEvent event;
    event.moduleId = static_cast<std::uint8_t>(module);
    event.originalDueUs = plan;
    event.adjustedDueUs = adjusted;
    event.sendStartUs = start;
    event.sendEndUs = end;
    event.retry = retry;
    event.success = success;
    if (status) {
        if (success)
            ++statusSent_;
        else
            ++statusSendErrors_;
        statusLatency_ = std::max(statusLatency_, end >= anchor ? end - anchor : 0);
        statuses_.pop_front();
        event.scoreUs = end >= anchor ? end - anchor : 0;
    } else {
        auto &m = stats_[module - 1];
        const auto late = start > plan ? start - plan : 0;
        if (dropped)
            ++m.injectedDrops;
        else if (success) {
            ++m.datagrams;
            m.bytes += bytes;
            if (retry)
                ++m.retransmissions;
        } else
            ++m.sendErrors;
        if (retry) {
            retryWait_[module - 1].add(start >= requested ? start - requested : 0);
            selected->pendingRetries.erase(index);
        } else if (duplicate) {
            selected->duplicatePending = false;
        } else {
            if (!selected->next) {
                selected->firstAttemptUs = start;
                if (selected->firstDispatch)
                    recordFirstDispatch(*selected, adjusted);
            }
            if (lastStart_[module - 1] && !dropped) {
                const auto gap = start - lastStart_[module - 1];
                const auto expected =
                    plan >= lastPlan_[module - 1] ? plan - lastPlan_[module - 1] : 0;
                const auto dev = absDiff(gap, expected);
                gaps_[module - 1].add(gap);
                gapDeviation_[module - 1].add(dev, 999);
                if (dev >= 1000)
                    ++m.gapViolations;
                if (config_.fragmentTrace)
                    retainGap(module, gap, expected, dev);
            }
            if (!dropped) {
                lastStart_[module - 1] = start;
                lastPlan_[module - 1] = plan;
                if (config_.fragmentTrace)
                    previousGapPacket_[module] = current;
            }
            planLateness_[module - 1].add(late, 999);
            if (late >= 1000)
                ++m.originalPlanViolations;
            ++selected->next;
            if (success)
                ++selected->successful;
            if (module == config_.faultModule && config_.faults.duplicateFirst.count(index)) {
                selected->duplicatePending = true;
                selected->duplicateIndex = index;
            }
            if (selected->next == selected->p->payload->packets.size())
                finalize(*selected, end);
        }
        event.frameId = selected->p->frameId;
        event.index = index;
        event.plannedSampleUs = selected->p->plannedSampleUs;
        event.sampleUs = selected->p->sampleUs;
        event.readyUs = selected->p->readyUs;
        event.deadlineUs = selected->p->sampleUs + (module == 1 ? 15000 : 18000);
        event.scoreUs = std::max(late, end > event.deadlineUs ? end - event.deadlineUs : 0);
    }
    if (config_.fragmentTrace) {
        if (status)
            ++fragmentCounts_.status;
        else if (retry)
            ++fragmentCounts_.retry;
        else if (duplicate)
            ++fragmentCounts_.duplicate;
        else if (module == NdiModule)
            ++fragmentCounts_.ndi;
        else
            ++fragmentCounts_.ep;
    }
    if (config_.handoffTrace) {
        // 计数口径是尝试调度的次数，包含注入丢弃。注入的重复包归入对应模块 DATA，补发使用单独计数器。
        if (status)
            ++dispatchCounts_.status;
        else if (retry)
            ++dispatchCounts_.retry;
        else if (module == NdiModule)
            ++dispatchCounts_.ndi;
        else
            ++dispatchCounts_.ep;
        previousDispatch_ = {event.moduleId, event.frameId, event.index, start, end, retry};
    }
    recordEvent(event);
}

void Engine::stop() {
    if (inFlight_ && inFlight_->slot)
        cancel(*inFlight_->slot, true);
    inFlight_.reset();
    for (auto &c : caches_)
        for (auto &s : c)
            cancel(*s, true);
    retries_.clear();
    earlyRetries_.clear();
    retryPriorityRun_ = 0;
    statusCancelled_ += statuses_.size();
    statuses_.clear();
}

EngineSnapshot Engine::snapshot() const {
    EngineSnapshot s;
    s.senderTiming = senderTiming_;
    s.modules = stats_;
    s.effectiveMbps = rate_;
    s.nextStatusSequence = nextStatus_;
    for (std::size_t i = 0; i < 2; ++i) {
        s.modules[i].initialDuration = duration_[i].summary();
        s.modules[i].packetGaps = gaps_[i].summary();
        s.modules[i].packetGapDeviation = gapDeviation_[i].summary();
        s.modules[i].originalPlanLateness = planLateness_[i].summary();
        s.modules[i].retryWait = retryWait_[i].summary();
    }
    s.statusAccepted = statusAccepted_;
    s.statusSent = statusSent_;
    s.statusDropped = statusDropped_;
    s.statusSendErrors = statusSendErrors_;
    s.statusCancelled = statusCancelled_;
    s.statusQueueHighWater = statusHigh_;
    s.statusMaximumLatencyUs = statusLatency_;
    s.invalidFeedback = invalidFeedback_;
    s.sourceRejected = sourceRejected_;
    s.globalGapViolations = globalViolations_;
    s.gapBreakdown = gapBreakdown_;
    s.rateChanges = rateChanges_;
    s.globalPacketGaps = globalGaps_.summary();
    s.globalPacketGapDeviation = globalDeviation_.summary();
    s.worstEvents = worst_;
    if (config_.handoffTrace) {
        for (std::size_t i = 0; i < readyToFirst_.size(); ++i)
            s.modules[i].readyToFirst = readyToFirst_[i].summary();
        s.worstFirstDispatch = worstFirstDispatch_;
    }
    s.worstFragmentSpan = worstFragmentSpan_;
    if (config_.fragmentTrace) {
        s.worstPacketGaps = worstPacketGaps_;
        s.globalGapViolationPairs = globalGapViolationPairs_;
        s.gapPreviousEpFrames = gapPreviousEpFrames_;
    } else {
        s.worstPacketGaps[0] = worstPacketGaps_[0];
    }
    for (std::size_t i = 0; i < fragmentSpanHistograms_.size(); ++i)
        s.fragmentSpanDistribution[i] = fragmentSpanHistograms_[i].summary();
    s.worstNdiWait = worstNdiWait_;
    s.worstNdiWaitEp = worstNdiWaitEp_;
    s.worstNdiReadyToEnd = worstNdiReadyToEnd_;
    s.initialDeadlineEvents = initialDeadlineEvents_;
    return s;
}
} // 命名空间 rt::v2 结束
