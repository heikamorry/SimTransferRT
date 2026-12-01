#pragma once
#include <cstdint>

namespace rt {
// 主机单调时钟以微秒计时，供仿真采样和调度计算时间差。
// 真实采集的物理采样时刻需要由设备计数和校时锚点给出。
std::uint64_t monotonicUs() noexcept;
void waitBrieflyUntil(std::uint64_t deadlineUs);
} // 命名空间 rt 结束
