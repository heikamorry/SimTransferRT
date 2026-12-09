#include "v2/Engine.h"
#include "protocol/Checksum.h"
#include "protocol/PacketCodec.h"
#include "core/SamplingClock.h"
#include <algorithm>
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

// 处理缓存淘汰或发送停止时的结算。stopping 为真表示发送停止，否则表示缓存淘汰。
void Engine::cancel(Slot &s, bool stopping) {
    s.duplicatePending = false; // 取消尚未提交的注入重复包。
    auto &m = stats_[s.p->moduleId - 1]; // 取本帧所属模块的统计。

    // pending 表示在途调度属于本帧，original 则进一步限定为首发分片。
    const bool pending = inFlight_ && inFlight_->slot.get() == &s;
    const bool original = pending && !inFlight_->retry && !inFlight_->duplicate;
    // 从总片数扣除已结算的首发尝试和当前在途首发，得到尚未提交的首发分片数。
    const auto left = s.p->payload->packets.size() - s.next - (original ? 1 : 0);

    // 停止时将尚未结算的帧记为首发不完整。缓存淘汰时，若只剩最后一片首发在途，则等它完成后再结算。
    if (!s.finalized && (stopping || !original || left)) {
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

void Engine::submit(PreparedPtr p, FrameHandoff handoff) {
    // 校验帧指针、编码负载和模块号，并核对分片数是否与原始负载长度相符。
    if (!p || !p->payload || (p->moduleId != 1 && p->moduleId != 2) ||
        p->payload->packets.size() != rt::fragmentCount(p->payload->byteSize))
        throw std::invalid_argument("invalid prepared V2 frame");

    // NDI 和 EP 的模块号为 1 和 2，分别对应缓存下标 0 和 1。
    const auto id = p->moduleId - 1;
    auto &cache = caches_[id];
    // 每个模块最多缓存四帧。缓存已满时，先按淘汰规则收尾队首旧帧。
    if (cache.size() == 4) {
        auto old = cache.front();
        cancel(*old, false);
        // 按帧槽匹配旧帧的补发任务。remove_if 将保留项前移，erase 删除余下的尾部区间。
        retries_.erase(std::remove_if(retries_.begin(), retries_.end(),
                                      [&](const Retry &r) {
                                          return r.slot == old;
                                      }),
                       retries_.end());
        cache.pop_front();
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
        for (auto index : nack.indices) {
            // it 是缓存迭代器。*it 引用缓存中的共享指针，**it 引用该指针管理的帧槽。
            auto &slot = **it;

            // 集合包含本帧已排队或在途的补发片号。片号已登记时，将本次请求计为重复。
            if (slot.pendingRetries.count(index)) {
                ++m.duplicatePending;
                continue;
            }

            // 两个模块共用一个最多容纳 4096 条任务的补发队列。队满时拒收当前分片请求。
            if (retries_.size() >= 4096) {
                ++m.retryQueueDrops;
                continue;
            }

            // 登记单个待补发片号供后续去重，再将帧槽共享指针、分片下标和请求时刻一并入队。
            slot.pendingRetries.insert(index);
            retries_.push_back({*it, index, now});
        }

        // 只统计队列中属于本模块的待发补发任务，再更新该模块的历史峰值。
        // 补发提交给传输层后即出队，片号在发送结算时才从 pendingRetries 中移除。
        const auto modulePending =
            std::count_if(retries_.begin(), retries_.end(), [&](const Retry &r) {
                return r.slot->p->moduleId == nack.moduleId;
            });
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
    if (statuses_.empty() && !pendingInitial() && retries_.empty())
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

void Engine::recordFragment(Slot &slot, FragmentInterval row) {
    auto &span = *slot.fragmentTrace;
    if (span.fragments.empty()) {
        span.firstAttemptUs = row.attemptUs;
        slot.fragmentCountsAtFirst = fragmentCounts_;
    } else {
        const auto previousEnd = span.fragments.back().endUs;
        row.pacingGapUs = std::clamp(row.pacingDueUs, previousEnd, row.attemptUs) - previousEnd;
        span.pacingGapUs += row.pacingGapUs;
    }
    if (row.called) {
        if (span.callCount == 0)
            span.beforeFirstCallUs = row.callStartUs - span.firstAttemptUs;
        else
            span.betweenCallsUs += row.callStartUs - slot.lastCallEndUs;
        span.ownCallUs += row.endUs - row.callStartUs;
        slot.lastCallEndUs = row.endUs;
        ++span.callCount;
    }
    span.fragments.push_back(row);
}

void Engine::finishFragmentSpan(Slot &slot) {
    auto &span = *slot.fragmentTrace;
    span.endUs = span.fragments.back().endUs;
    span.complete = slot.successful == slot.p->payload->packets.size();
    // 直方图只把严格超过阈值的样本计入超限，这里需把恰好 18 毫秒的样本也计入。
    fragmentSpanHistograms_[span.moduleId - 1].add(span.spanUs(), 17999);
    if (span.callCount)
        span.afterLastCallUs = span.endUs - slot.lastCallEndUs;
    else
        span.beforeFirstCallUs = span.spanUs();
    const auto &atFirst = slot.fragmentCountsAtFirst;
    span.intervening = {fragmentCounts_.ndi - atFirst.ndi, fragmentCounts_.ep - atFirst.ep,
                        fragmentCounts_.status - atFirst.status,
                        fragmentCounts_.retry - atFirst.retry,
                        fragmentCounts_.duplicate - atFirst.duplicate};
    // 调度计数在发送后更新。扣掉本帧此前的首发次数时，应排除当前正在结算的最后一次。
    auto &sameModule = span.moduleId == NdiModule ? span.intervening.ndi : span.intervening.ep;
    sameModule -= span.fragments.size() - 1;

    slot.finishedSpan = std::move(slot.fragmentTrace);
    auto &worst = worstFragmentSpan_[span.moduleId - 1];
    if (!worst || span.spanUs() > worst->spanUs())
        worst = slot.finishedSpan;
    if (span.moduleId == EpModule) {
        if (slot.gapEpFrameIndex) {
            auto &frame = gapPreviousEpFrames_[*slot.gapEpFrameIndex];
            frame.span = slot.finishedSpan;
            frame.awaitingFinalize = false;
        }
        if (pendingNdiWaitEp_.lock().get() == &slot) {
            worstNdiWaitEp_ = slot.finishedSpan;
            pendingNdiWaitEp_.reset();
        }
        return;
    }
    if (!worstNdiReadyToEnd_ || span.readyToEndUs() > worstNdiReadyToEnd_->readyToEndUs())
        worstNdiReadyToEnd_ = slot.finishedSpan;
    if (worstNdiWait_ && span.readyToFirstUs() <= worstNdiWait_->readyToFirstUs())
        return;
    worstNdiWait_ = slot.finishedSpan;
    worstNdiWaitEp_.reset();
    pendingNdiWaitEp_.reset();
    // EP 帧可能早于或晚于本次 NDI 调度完成。只有两侧已经观测到的时间区间才能用来判断它们是否重叠。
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

// 这条例外规则只检查尚未首发的单包 NDI。EP 已有至少两片成功首发且本帧还未让行时，
// 才估算插入该包后两者的剩余时间。
bool Engine::canServeNdiAtEpBoundary(const Slot &ndi, const Slot &ep, std::uint64_t now) const {
    if (ep.yieldedToNdi || ep.next < 2 || ep.successful != ep.next || ndi.next ||
        ndi.p->payload->packets.size() != 1 || config_.faults.any())
        return false;
    const auto ndiDeadline = ndi.p->sampleUs + 15000;
    if (now >= ndiDeadline || now <= ep.firstAttemptUs)
        return false;
    // 较新的采样计划不能提前仍在发送的 EP 首发时间线，应等到这条时间线上允许切换的包边界再调度。
    if (originalTick_ / rate_ < ndi.p->plannedSampleUs)
        return false;

    // 一个估计使用已发送前缀的整体耗时，另一个取最近一次服务间隔，后者也包含上次传输调用的耗时。
    const auto averageUs = (now - ep.firstAttemptUs + ep.next - 1) / ep.next;
    const auto recentUs = now - lastStart_[EpModule - 1];
    const auto serviceUs = std::max<std::uint64_t>(averageUs, recentUs);
    const auto wireUs = [this](std::uint64_t bytes) {
        return (bytes * 8 + rate_ - 1) / rate_;
    };
    const auto ndiCost = std::max(serviceUs, wireUs(ndi.p->payload->packets.front().size + 66));
    if (ndiCost > ndiDeadline - now)
        return false;
    const auto epDeadline = ep.p->sampleUs + 18000;
    if (now >= epDeadline)
        return true; // 按剩余预算判断，此时只有 NDI 仍有机会赶上自己的截止时间。

    const auto &payload = *ep.p->payload;
    if (ep.next >= payload.packets.size())
        return false; // 此时只剩注入的重复尾片，无需再为 EP 首发保留时间。
    const auto remaining = payload.packets.size() - ep.next;
    const auto remainingBytes = payload.byteSize - ep.next * rt::PayloadStep;
    const auto epWireUs = wireUs(remainingBytes + remaining * (rt::Overhead + 66));
    // 除一个 NDI 包的服务预算外，再为 EP 预留一毫秒。服务耗时取实测值和当前链路预算中较慢的一项。
    constexpr std::uint64_t marginUs = 1000;
    const auto available = epDeadline - now;
    if (available <= marginUs || ndiCost > available - marginUs)
        return false;
    const auto leftover = available - marginUs - ndiCost;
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
        } else if (!retries_.empty()) {
            const auto &r = retries_.front();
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
    // 报文字节数已包含应用头和 CRC，再加 66 字节的线路开销并换算为位。以速率为分母推进节拍，
    // 可保留亚微秒余量。
    const auto cost = (packet.size + 66) * 8ULL;
    if (!status && !retry)
        originalTick_ = original + cost;
    // 调度迟到最多积攒一个报文的发送额度，避免长时间停顿后把整帧压成一阵突发。
    const auto actual = start * rate_;
    const std::uint64_t floor = actual > cost ? actual - cost : 0;
    allowedTick_ = std::max(allowedTick_, floor) + cost;
    if (retry)
        retries_.pop_front();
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
    GapPacket current;
    if (config_.fragmentTrace && !dropped) {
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
        if (module == NdiModule) {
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
            current.submitReturnUs = submitReturn;
        }
    }
    // 最差间隔使用刚送入直方图的同一段时间。并列时保留先出现的一对，即使首个有效间隔为零。
    auto retainGap = [&](unsigned scope, std::uint64_t gap, std::uint64_t expected,
                         std::uint64_t deviation) {
        auto &worst = worstPacketGaps_[scope];
        if (!worst.current.kind || deviation > worst.deviationUs)
            worst = {previousGapPacket_[scope], current, gap, expected, deviation};
    };
    if (lastGlobalStart_ && !dropped) {
        const auto gap = start - lastGlobalStart_;
        const auto expected = plan >= lastGlobalPlan_ ? plan - lastGlobalPlan_ : 0;
        const auto dev = absDiff(gap, expected);
        globalGaps_.add(gap);
        globalDeviation_.add(dev, 999);
        if (dev >= 1000) {
            ++globalViolations_;
            if (config_.fragmentTrace && globalGapViolationPairs_.size() < MaxGlobalGapViolationPairs) {
                const auto &previous = previousGapPacket_[0];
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
        if (config_.fragmentTrace)
            retainGap(0, gap, expected, dev);
    }
    if (!dropped) {
        lastGlobalStart_ = start;
        lastGlobalPlan_ = plan;
        if (config_.fragmentTrace) {
            // 暂时保留上一 EP 帧，直到观察到它和后继包的实际间隔。
            // 当前帧的连续分片无需重复取得共享引用。
            if (module == EpModule && !retry && !duplicate && selected.get() != lastEpDataSlot_.get() &&
                globalGapViolationPairs_.size() < MaxGlobalGapViolationPairs)
                lastEpDataSlot_ = selected;
            previousGapPacket_[0] = current;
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
    statusCancelled_ += statuses_.size();
    statuses_.clear();
}

EngineSnapshot Engine::snapshot() const {
    EngineSnapshot s;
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
