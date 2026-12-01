#pragma once
#include "core/Types.h"
#include <string>

namespace rt::v2 {
// 一次发送会话的配置。NDI 和 EP 分别维护采样频率、初始帧号与相位，STATUS 另用独立的序号。
struct Config {
    std::string runId;
    std::string targetIp = "127.0.0.1";
    std::string bindIp = "127.0.0.1";
    std::string allowedNackIp = "127.0.0.1";
    std::uint16_t targetPort = 5650;
    std::uint16_t commandPort = 5500;
    std::uint16_t allowedNackPort = 0;
    // 速率单位为 Mbit/s。观测速率和路径上限为零时表示该项未知或未配置，实际预算取可用限制中的最小值。
    unsigned linkMbps = 1000;
    unsigned observedLinkMbps = 0;
    unsigned pathLimitMbps = 0;
    unsigned sampleLeadCapUs = 2000;
    unsigned ndiHandoffGuardUs = 0;
    bool allowOversubscribed = false;
    bool mailboxFastPath = true;
    bool handoffTrace = false;
    bool fragmentTrace = false;
    bool asioPooledHandler = false;
    std::uint64_t durationUs = 0;
    std::uint64_t frameLimit = 0;
    std::uint32_t initialNdiId = 1;
    std::uint32_t initialEpId = 1;
    std::uint32_t initialStatusSequence = 1;
    std::uint32_t epBytes = 204800;
    std::uint32_t ndiTools = 4;
    bool ndiEnabled = true;
    bool epEnabled = true;
    unsigned ndiHz = 60;
    unsigned epHz = 50;
    std::string ndiReplayFile;
    std::string epReplayFile;
    std::uint64_t statusIntervalUs = 0;
    std::uint64_t ndiPhaseUs = 0;
    std::uint64_t epPhaseUs = 0;
    // 故障注入默认关闭。显式开启后按 faultModule 选中一条流，注入动作计入报告，
    // 便于验收时区分人为丢包与发送错误。
    FaultConfig faults;
    std::uint8_t faultModule = 2;
};

struct LinkObservation {
    unsigned mbps = 0;
    bool loopback = false;
    bool physical = false;
    std::string interfaceName;
    std::string reason;
    std::uint64_t observedAtUs = 0;
};

// 容量预检同时估算持续数据率和两路同相采样时的发送耗时，用于决定当前负载是否准许启动。
struct Preflight {
    unsigned selectedMbps = 1000;
    unsigned effectiveMbps = 1000;
    std::size_t ndiBytes = 0;
    std::size_t epBytes = 0;
    double bitsPerSecond = 0;
    double utilization = 0;
    double ndiWireUs = 0;
    double epWireUs = 0;
    double synchronousWireUs = 0;
    bool feasible = true;
    std::string reason;
};

unsigned parseNetworkProfile(const std::string &text);
std::string networkProfileName(unsigned mbps);
std::uint64_t wireBytes(std::size_t payloadBytes);
unsigned effectiveMbps(const Config &, unsigned liveLinkMbps = 0);
Preflight preflight(const Config &, std::size_t actualNdiBytes = 0, std::size_t actualEpBytes = 0,
                    unsigned liveLinkMbps = 0);
void validateConfig(const Config &);
LinkObservation observeLink(const Config &);
} // 命名空间 rt::v2 结束
