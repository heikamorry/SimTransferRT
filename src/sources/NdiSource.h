#pragma once
#include "sources/AuroraSource.h"
#include <memory>

namespace rt::aurora {
using HostClock = std::function<std::uint64_t()>;

// 每个实例由一个采集线程独占，生命周期包括启动、读取和关闭。套接字发送线程只接收准备好的帧。
class INdiSource {
  public:
    virtual ~INdiSource() = default;
    virtual void start(const std::atomic<bool> &cancel) = 0;
    virtual SourceSample read(const HostClock &, const std::atomic<bool> &cancel) = 0;
    virtual void shutdown() = 0;
    virtual std::string kind() const = 0;
    // 表示数据源的实际频率。查询或发包可以有不同频率。回放若无法获知原始采样频率则返回零。
    virtual double actualHz() const = 0;
    virtual double counterHz() const = 0;
};

using NdiSourceFactory = std::function<std::unique_ptr<INdiSource>()>;
using DeviceSetup = std::function<void(DeviceSource &)>;
NdiSourceFactory simulationSourceFactory(std::size_t tools, unsigned hz);
NdiSourceFactory replaySourceFactory(Bytes completeBxReply, unsigned queryHz = 60);
// setup 在源线程完成初始化和频率查询后运行，可安装外部验证过的公共时钟锚点。
// 公共时间的原点取决于校时方案，不能假定为 QPC。
// 未安装锚点时 read 返回空的 sourceTime。运行器仍可记录设备诊断，
// 但只有获得可信源时间的设备帧才可进入协议发送路径。
NdiSourceFactory deviceSourceFactory(Exchange, DeviceSetup setup = {});
} // 命名空间 rt::aurora 结束
