#pragma once
#include "core/Types.h"
#include "protocol/NdiFrameStatus.h"
#include <string>

namespace rt::v2 {
// 未显式配置时先兼容原有进程环境变量。两项可以独立选用自动或手动模式。
enum class CpuMode { Environment, Automatic, System, Manual };
enum class LeadMode { Environment, Automatic, Fixed };
struct SchedulingOptions {
    CpuMode cpu = CpuMode::Environment;
    std::uint64_t allowedMask = 0;
    LeadMode lead = LeadMode::Environment;
    unsigned fixedNdiUs = 2000;
    unsigned fixedEpUs = 2000;
};

// 一次发送会话的配置。NDI 和 EP 分别维护采样频率、初始帧号与相位，STATUS 另用独立的序号。
struct Config {
    std::string runId;  //run identifer,表示一次发送会话
    std::string targetIp = "127.0.0.1"; //目标ip
    std::string bindIp = "127.0.0.1";   //本地绑定ip
    std::string allowedNackIp = "127.0.0.1";    //允许发送请求回传的ip
    std::uint16_t targetPort = 5650;    //目标端口
    std::uint16_t commandPort = 5500;   //本地端口
    std::uint16_t allowedNackPort = 0;  //允许发送请求回传的端口
    // 速率单位为 Mbit/s。观测速率和路径上限为零时表示该项未知或未配置，实际预算取可用限制中的最小值。
    unsigned linkMbps = 1000;   //默认链接速度
    unsigned observedLinkMbps = 0;  //检测连接速度
    unsigned pathLimitMbps = 0;     //链接限速
    unsigned sampleLeadCapUs = 2000;    // 兼容原有显式上限。默认自适应从 2 ms 起步。
    unsigned ndiHandoffGuardUs = 0;     //NDI采样交接提前量
    bool allowOversubscribed = false;   //允许超载运行(1、负载超出链路的贷款预算。2、帧的预计发送耗时超过时限)
    bool mailboxFastPath = true;    //启用帧交接队列的快速路径
    bool handoffTrace = false;      //详细交接跟踪
    bool fragmentTrace = false;     //true会记录NDI 和 EP 帧从就绪、入队、出队到首次尝试发送 UDP 分片的时间，false会关闭逐帧打点
    bool asioPooledHandler = false;     //复用asio异步发送操作的内存，handler是"完成回调"，即Asio 在一次 UDP 发送操作完成时调用的函数，每个异步传输实例预留一块 1 KiB 内存，用来保存发送操作的内部状态和完成回调。内存归还后，下一次发送可以复用它。若这块内存正被占用或不满足大小、对齐要求，就用通用分配器
                                        //目的是减少高频发送时反复分配内存的开销
    std::uint64_t durationUs = 0;       //设定传输时间
    std::uint64_t frameLimit = 0;       //每个数据源的采样帧数上限，0 表示不限帧数
    std::uint32_t initialNdiId = 1;     //起始NDI编号
    std::uint32_t initialEpId = 1;      //起始电生理编号
    std::uint32_t initialStatusSequence = 1;    //起始状态序
    std::uint32_t epBytes = 0;          // 非零时使用指定字节数的压力测试数据。
    std::uint32_t ndiTools = 4;         //NDI工具数
    bool ndiEnabled = true;             //是否启用NDI
    bool ndiStatusEnabled = true;       // 关闭时保持旧接收端需要的裸 BX 线格式。
    NdiFrameStatus initialNdiStatus;    // 首帧使用的配置，运行时可通过 Session 替换。
    bool epEnabled = true;              //是否启用电生理
    unsigned ndiHz = 60;                //NDI传输帧率
    unsigned epHz = 50;                 //电生理传输帧率
    unsigned epSimulationSampleRateHz = 2000; // 内置单通道波形每秒采样点数。
    std::string ndiReplayFile;          //ndi回放文件路径   
    std::string epReplayFile;           //EP回放文件路径
    unsigned epReplaySampleRateHz = 0;  // 0 preserves the opaque, repeated-frame replay format.
    std::uint64_t statusIntervalUs = 0; //状态间隔时间
    std::uint64_t ndiPhaseUs = 0;   //NDI相位时间
    std::uint64_t epPhaseUs = 0;    //EP电生理相位时间
    // 故障注入默认关闭。显式开启后按 faultModule 选中一条流，注入动作计入报告，
    // 便于验收时区分人为丢包与发送错误。
    FaultConfig faults;     //故障配置
    std::uint8_t faultModule = 2;   //故障注入的目标模块，1选中NDI，2选中EP
    bool prioritizeRetries = false; // 仅按需改变补发之间的顺序，默认仍按请求到达顺序处理。
    bool sampleLeadCapExplicit = false; // 显式指定的命令行上限优先于进程的双路固定提前量。
    SchedulingOptions scheduling;

    unsigned epSampleRateHz() const {
        if (!epReplayFile.empty())
            return epReplaySampleRateHz;
        return epBytes == 0 ? epSimulationSampleRateHz : 0;
    }
};

//链接观测
struct LinkObservation {
    unsigned mbps = 0;  //系统报告的本地链路速率
    bool loopback = false;  //是否走本地环回
    bool physical = false;  //是否是物理链路
    std::string interfaceName;  //端口名称
    std::string reason;     //链路观测说明
    std::uint64_t observedAtUs = 0;     //观测时间
};

// 容量预检同时估算持续数据率和两路同相采样时的发送耗时，用于决定当前负载是否准许启动。
struct Preflight {
    unsigned selectedMbps = 1000;   //在面板上选中的立澜路速率
    unsigned effectiveMbps = 1000;  //生效速率(effectiveMbps(c, liveLinkMbps)取observedLinkMbps、pathLimitMbps和liveLinkMbps)
    std::size_t ndiBytes = 0;   //NDI帧长
    std::size_t epBytes = 0;    //EP电生理帧长
    double bitsPerSecond = 0;   //预计每秒占用链路的比特数
    double utilization = 0;     //预计带宽利用率
    double ndiWireUs = 0;       //一帧 NDI 数据预计占用链路的时间
    double epWireUs = 0;        //一帧EP数据预计占用链路的时间
    double synchronousWireUs = 0;   //NDI和EP同时待发时，两帧预计占用链路的时间
    bool feasible = true;       //预检是否通过
    std::string reason;         //预检说明
};

unsigned parseNetworkProfile(const std::string &text);      //解析网络速率档位
std::string networkProfileName(unsigned mbps);      //返回网络档位名称
std::uint64_t wireBytes(std::size_t payloadBytes);  //链路字节流
unsigned effectiveMbps(const Config &, unsigned liveLinkMbps = 0);  //获取有效速率
Preflight preflight(const Config &, std::size_t actualNdiBytes = 0, std::size_t actualEpBytes = 0,
                    unsigned liveLinkMbps = 0); //预检函数
void validateConfig(const Config &);    //检验配置是否合理
std::size_t epPayloadBytes(const Config &, std::uint64_t fileBytes); // 模拟或回放的最大单帧应用负载
LinkObservation observeLink(const Config &);  //观测链接函数
} // 命名空间 rt::v2 结束
