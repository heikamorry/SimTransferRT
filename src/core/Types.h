#pragma once
#include "protocol/ProtocolTypes.h"
#include <cstdint>
#include <functional>
#include <set>
#include <string>

namespace rt {
// V2 配置和测试共享的故障注入规则。集合按分片下标匹配，First 系列只干预首发，dropAlways 也会干预补发。
struct FaultConfig {
    std::set<std::uint16_t> dropFirst;
    std::set<std::uint16_t> dropAlways;
    std::set<std::uint16_t> corruptFirst;
    std::set<std::uint16_t> duplicateFirst;
    bool reverseInitial = false;

    bool any() const {
        return reverseInitial || !dropFirst.empty() || !dropAlways.empty() ||
               !corruptFirst.empty() || !duplicateFirst.empty();
    }
};

// 各传输后端共用的 IPv4 端点配置。发送目标和本地绑定分别设置，反馈来源另有地址、端口筛选条件。
struct StreamConfig {
    std::string runId;
    std::string targetIp = "127.0.0.1";
    std::string bindIp = "127.0.0.1";
    std::string allowedNackIp = "127.0.0.1";
    std::uint16_t targetPort = 5650;
    std::uint16_t commandPort = 5500;
    std::uint16_t allowedNackPort = 0;
};

using SendFunction = std::function<bool(const std::uint8_t *, std::size_t)>;
std::set<std::uint16_t> parseFragmentIds(const std::string &text);
} // 命名空间 rt 结束
