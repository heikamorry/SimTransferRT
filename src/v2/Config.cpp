#include "v2/Config.h"      
#include "core/SamplingClock.h"
#include "sources/EpReplayChunk.h"
#include <algorithm>
#include <sstream>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#endif

namespace rt::v2 {
#ifdef __linux__
void observeLinuxLink(const Config &config, LinkObservation &out);
#endif
unsigned parseNetworkProfile(const std::string &text) {
    if (text == "100m" || text == "100" || text == "100Mbps")
        return 100;
    if (text == "1g" || text == "1000" || text == "1GbE")
        return 1000;
    if (text == "2g5" || text == "2.5g" || text == "2500" || text == "2.5GbE")
        return 2500;
    throw std::invalid_argument("V2 network profile must be 100m, 1g or 2g5");
}

std::string networkProfileName(unsigned mbps) {
    switch (mbps) {
    case 100:
        return "100Mbps";
    case 1000:
        return "1GbE";
    case 2500:
        return "2.5GbE";
    default:
        return "invalid";
    }
}

// 帧负载只算一次，每个分片另外计入 102 字节的协议与链路开销，以估算传输占用。
std::uint64_t wireBytes(std::size_t n) {
    return n + 102ULL * rt::fragmentCount(n);   //计算NDI和EP各帧的负载
}

unsigned effectiveMbps(const Config &c, unsigned liveLinkMbps) {
    auto r = c.linkMbps;
    if (c.observedLinkMbps)
        r = std::min(r, c.observedLinkMbps);
    if (c.pathLimitMbps)
        r = std::min(r, c.pathLimitMbps);
    if (liveLinkMbps)
        r = std::min(r, liveLinkMbps);
    return r;
}

void validateConfig(const Config &c) {
    const auto &options = c.scheduling;
    if (options.cpu == CpuMode::Manual &&
        !(options.allowedMask & (options.allowedMask - 1)))
        throw std::invalid_argument("Manual CPU selection needs at least two logical processors");
    if (options.lead == LeadMode::Fixed &&
        (options.fixedNdiUs < 80 || options.fixedNdiUs > 4000 || options.fixedEpUs < 80 ||
         options.fixedEpUs > 4000))
        throw std::invalid_argument("Fixed NDI and EP leads must both be 80..4000 us");
    if (options.lead != LeadMode::Environment &&
        (c.sampleLeadCapExplicit || c.sampleLeadCapUs != 2000))
        throw std::invalid_argument("Choose either a sampling lead mode or a legacy lead cap");
    if (c.sampleLeadCapUs < 80 || c.sampleLeadCapUs > 4000)
        throw std::invalid_argument("Sampling wake lead cap must be 80..4000 us"); //采样线程唤醒时间区间设定
    if (c.ndiHandoffGuardUs > 400)
        throw std::invalid_argument("NDI handoff guard must be 0..400 us");//NDI采样交接提前量区间设定
    if (c.linkMbps != 100 && c.linkMbps != 1000 && c.linkMbps != 2500)
        throw std::invalid_argument("V2 requires one of three network profiles");//传输链路网络速率设定
    if (!c.targetPort)
        throw std::invalid_argument("target port must be nonzero");//需明确设定目标端口
    if (!c.ndiEnabled && !c.epEnabled && !c.statusIntervalUs)
        throw std::invalid_argument("at least one data source or periodic status must be enabled");//至少需要一个待传输模块或状态快照间隔
    if (!c.ndiEnabled && !c.epEnabled && c.frameLimit && !c.durationUs)
        throw std::invalid_argument(
            "--frames counts data samples; use --duration to bound a status-only run");//仅发送状态消息时，要让会话自动结束，需要指定 --duration
    if (!c.ndiHz || c.ndiHz > 1000 || !c.epHz || c.epHz > 1000)
        throw std::invalid_argument("source rate must be 1..1000 Hz");  //两种数据的采样帧率必须设定在0~1000之间
    if (c.epReplaySampleRateHz > ep::MaxSampleRateHz || c.epSimulationSampleRateHz > ep::MaxSampleRateHz ||
        (c.epEnabled && c.epReplayFile.empty() && !c.epBytes && !c.epSimulationSampleRateHz))
        throw std::invalid_argument("Sampled EP requires a rate of 1..1000000 Hz");
    if (c.ndiTools > 255)
        throw std::invalid_argument(
            "BX tool record count must be 0..255; actual hardware capacity is separate");   //NDI工具必须少于255个
    if (c.epBytes > rt::MaxFrameBytes)
        throw std::invalid_argument("Explicit EP test payload exceeds 2097152 bytes");
    if (c.faultModule != 1 && c.faultModule != 2)
        throw std::invalid_argument("fault module must be 1 or 2");     //故障模拟必须挂载到NDI或EP上
}

// 采样模式按最大点数组预检，末帧仍按实际采集的点数构帧。
std::size_t epPayloadBytes(const Config &c, std::uint64_t fileBytes) {
    if (!c.epEnabled)
        return 0;
    const auto rate = c.epSampleRateHz();
    if (!rate) {
        if (c.epReplayFile.empty())
            return c.epBytes;
        if (fileBytes > MaxFrameBytes)
            throw std::invalid_argument("Raw EP replay exceeds the maximum frame size");
        return static_cast<std::size_t>(fileBytes);
    }
    if (!c.epHz || rate > ep::MaxSampleRateHz)
        throw std::invalid_argument("Invalid EP sample or transport rate");
    std::uint64_t perFrame = (rate + c.epHz - 1ULL) / c.epHz;
    if (!c.epReplayFile.empty()) {
        if (!fileBytes || fileBytes % 4)
            throw std::invalid_argument("Timed EP replay requires a nonempty file of complete float32 samples");
        perFrame = std::min(perFrame, fileBytes / 4);
    }
    const auto chunkBytes = ep::ReplayHeaderBytes + 4 * perFrame;
    if (chunkBytes > MaxFrameBytes)
        throw std::invalid_argument("Sampled EP chunk exceeds maximum frame size; increase EP frame rate");
    return static_cast<std::size_t>(chunkBytes);
}

// 若已知回放或设备的实际帧长，优先按实长估算。先算每帧上线耗时，再乘各源频率得平均带宽需求。
Preflight preflight(const Config &c, std::size_t ndi, std::size_t ep, unsigned liveLinkMbps) {
    validateConfig(c);  //
    Preflight p;
    p.selectedMbps = c.linkMbps;
    p.effectiveMbps = effectiveMbps(c, liveLinkMbps);
    if (c.ndiEnabled) {
        const auto simulatedBxSize = 11 + 42 * c.ndiTools;
        p.ndiBytes = ndi ? ndi : (c.ndiStatusEnabled
            ? ndiPayloadBytes(simulatedBxSize, c.initialNdiStatus) : simulatedBxSize);
    }
    if (c.epEnabled)
        p.epBytes = !ep && c.epReplayFile.empty() ? epPayloadBytes(c, 0) : ep;
    const auto nw = p.ndiBytes ? wireBytes(p.ndiBytes) : 0;
    const auto ew = p.epBytes ? wireBytes(p.epBytes) : 0;
    p.ndiWireUs = double(nw) * 8 / p.effectiveMbps;
    p.epWireUs = double(ew) * 8 / p.effectiveMbps;
    p.synchronousWireUs = p.ndiWireUs + p.epWireUs;
    // 仿真器每次周期状态发送 16 字节完整快照，其固定开销计入平均速率。
    // 外部触发的状态突发量只能在运行时观测。
    const auto epRate = c.epSampleRateHz();
    const auto epFramesPerSecond = epRate ? std::min(epRate, c.epHz) : c.epHz;
    auto epWirePerSecond = ew * epFramesPerSecond;
    const auto largerGroups = epRate % epFramesPerSecond;
    if (c.epEnabled && c.epReplayFile.empty() && largerGroups) {
        // A single extra float can require an extra UDP fragment. Charge it only for the
        // groups that actually carry it; use the largest group above for deadline screening.
        const auto shorterBytes = ep::ReplayHeaderBytes + 4 * (epRate / epFramesPerSecond);
        if (p.epBytes == shorterBytes + 4)
            epWirePerSecond = wireBytes(shorterBytes) * (epFramesPerSecond - largerGroups) + ew * largerGroups;
    }
    p.bitsPerSecond = double(nw) * 8 * c.ndiHz + double(epWirePerSecond) * 8 +
                      (c.statusIntervalUs ? 110.0 * 8 * 1000000 / c.statusIntervalUs : 0);
    p.utilization = p.bitsPerSecond / (p.effectiveMbps * 1000000.0);
    p.feasible = p.utilization <= 1.0 && p.ndiWireUs <= 15000 && p.epWireUs <= 18000 &&
                 p.synchronousWireUs <= 18000;//即链路占用率小于100%，ndi数据的预计链路传输时间小于15000微秒，ep数据的预计链路传输时间小于18000微秒
    p.reason =
        p.feasible
            ? "Capacity screening only; host stalls, state bursts, device timing and physical "
              "egress remain unverified"
            : "Declared load exceeds average capacity or 15/18 ms minimum serialization budget";//true:此结果仅用于链路容量预检。
                                                                                                //主机停顿、状态消息突发、设备时序以及数据包在物理链路上的实际发送情况仍待验证.false:
                                                                                                //配置的负载超过了链路的平均承载能力，或者帧的最短上线传输时间超过了 15/18 毫秒的预算。
    if (p.feasible && p.synchronousWireUs > 17000)
        p.reason += "; less than 1 ms simultaneous-frame wire margin";  //两路数据帧同时待发时，传输时间余量不足 1 毫秒
    return p;
}

// 用配置的源、目的地址查找本机出接口，记录可验证的本地链路速率以及无法取得速率的原因。
LinkObservation observeLink(const Config &c) {
    LinkObservation out;
    out.observedAtUs = rt::monotonicUs();
#ifndef __linux__
    if (c.targetIp.rfind("127.", 0) == 0) {
        out.loopback = true;
        out.reason = "Host loopback; no physical link or wire timing evidence";
        return out;
    }
#endif
#ifdef _WIN32
    WSADATA w{};
    if (WSAStartup(MAKEWORD(2, 2), &w)) {
        out.reason = "Winsock initialization failed during link observation";
        return out;
    }

    struct Cleanup {
        ~Cleanup() {
            WSACleanup();
        }
    } cleanup;

    sockaddr_in target{};
    target.sin_family = AF_INET;
    if (inet_pton(AF_INET, c.targetIp.c_str(), &target.sin_addr) != 1) {
        out.reason = "Invalid target IPv4";
        return out;
    }
    NET_IFINDEX index = 0;
    if (GetBestInterfaceEx(reinterpret_cast<sockaddr *>(&target), &index) != NO_ERROR) {
        out.reason = "Target route could not be observed";
        return out;
    }
    if (c.bindIp != "0.0.0.0" && c.bindIp != "") {
        ULONG bytes = 0;
        GetAdaptersAddresses(
            AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr, nullptr, &bytes);
        std::vector<std::uint8_t> buffer(bytes);
        auto *adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data());
        bool found = false;
        if (GetAdaptersAddresses(
                AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                nullptr, adapters, &bytes) == NO_ERROR)
            for (auto *a = adapters; a; a = a->Next)
                for (auto *u = a->FirstUnicastAddress; u; u = u->Next) {
                    char ip[INET_ADDRSTRLEN]{};
                    if (u->Address.lpSockaddr->sa_family == AF_INET &&
                        inet_ntop(AF_INET,
                                  &reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr)->sin_addr,
                                  ip, sizeof(ip)) &&
                        c.bindIp == ip) {
                        index = a->IfIndex;
                        found = true;
                    }
                }
        if (!found) {
            out.reason = "Bound IPv4 interface could not be matched";
            return out;
        }
    }
    MIB_IF_ROW2 row{};
    row.InterfaceIndex = index;
    if (GetIfEntry2(&row) != NO_ERROR) {
        out.reason = "Interface link rate unavailable";
        return out;
    }
    char name[768]{};
    WideCharToMultiByte(CP_UTF8, 0, row.Alias, -1, name, sizeof(name), nullptr, nullptr);
    out.interfaceName = name;
    if (row.OperStatus != IfOperStatusUp) {
        out.reason = "Selected interface is not up";
        return out;
    }
    out.physical =
        row.Type == IF_TYPE_ETHERNET_CSMACD && row.InterfaceAndOperStatusFlags.HardwareInterface;
    out.loopback = row.Type == IF_TYPE_SOFTWARE_LOOPBACK;
    if (!out.loopback && row.TransmitLinkSpeed)
        out.mbps =
            static_cast<unsigned>(std::min<ULONG64>(row.TransmitLinkSpeed / 1000000, UINT_MAX));
    out.reason = out.physical
                     ? "Observed local Ethernet hop only; remote path and egress time unverified"
                     : "Wireless/virtual interface; Ethernet serialization model is conditional";
#elif defined(__linux__)
    observeLinuxLink(c, out);
#else
    out.reason = "Route/link observation is unavailable on this platform";
#endif
    return out;
}
} // 命名空间 rt::v2 结束
