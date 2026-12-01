#pragma once

#include <cstdint>

namespace rt::v2 {

struct ReceiveLoopStats {
    std::uint64_t extraBatches = 0;
    std::uint64_t extraDatagrams = 0;
    std::uint64_t forcedTimerPolls = 0;
    std::uint64_t nackBatchesReadable = 0;
    std::uint64_t nackBatchesNotReadable = 0;
    std::uint64_t nackBatchesReadabilityUnknown = 0;
};

// readOne 非阻塞，每个实际取出的数据报都消耗批次额度，校验失败的包也算。已观察到的片号缺口立即反馈。
// 按时间推断的丢包先给队列一次有限的排空机会，连续背景流量也不会无限推迟重试与过期检查。
template <class Clock, class Stop, class ReadOne, class PollTimers>
void serviceReceiveBatch(ReceiveLoopStats &stats, Clock now, Stop stopped, ReadOne readOne,
                         PollTimers pollTimers) {
    // 每批最多出队 64 个报文或处理 500 微秒。持续有数据时最多给两批读取机会，之后强制检查定时器。
    constexpr unsigned maxPackets = 64;
    constexpr std::uint64_t budgetUs = 500;
    for (unsigned batch = 0; batch < 2; ++batch) {
        const auto start = now();
        for (unsigned count = 0; count < maxPackets; ++count) {
            if (stopped())
                return;
            if (!readOne()) {
                if (!stopped())
                    pollTimers();
                return;
            }
            if (batch) {
                if (!count)
                    ++stats.extraBatches;
                ++stats.extraDatagrams;
            }
            if (now() - start >= budgetUs)
                break;
        }
        // 下一轮直接尝试读取，同样可以发现队列已空，无需提前再查询一次可读状态。
    }
    if (!stopped()) {
        ++stats.forcedTimerPolls;
        pollTimers();
    }
}

} // 命名空间 rt::v2 结束
