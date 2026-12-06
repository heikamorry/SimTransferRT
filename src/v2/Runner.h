#pragma once
#include "v2/Config.h"
#include "network/IUdpTransport.h"
#include "sources/NdiSource.h"
#include <atomic>
#include <functional>
#include <memory>

namespace rt::v2 {
// 监控线程或调用线程从已发布快照生成 JSON，逐包发送路径无需承担文本序列化成本。
struct RunResult {
    std::string reportJson;
    std::string error;
    std::uint32_t nextNdiId = 1;
    std::uint32_t nextEpId = 1;
    std::uint32_t nextStatusSequence = 1;
    bool success = false;
};

class Session {
  public:
    using TransportFactory = std::function<std::unique_ptr<IUdpTransport>()>;
    using LinkObserver = std::function<LinkObservation(const Config &)>;
    explicit Session(TransportFactory, rt::aurora::NdiSourceFactory ndiSource = {},
                     LinkObserver linkObserver = observeLink);
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
    // 后端工厂由会话所有者线程设置，运行期间拒绝替换，以保证当前套接字和会话状态一致。
    void setTransportFactory(TransportFactory);
    void start(const Config &);
    // 停止继续采样，允许已接纳的工作发送完，并为接收方可能返回的补发请求保留处理时间。
    void finish() noexcept;
    void stop() noexcept;
    bool busy() const noexcept;
    // 从最新发布且启用交接跟踪的快照读取 EP 最大交接耗时，用于判定触发条件。
    bool epHandoffExceeded(std::uint64_t thresholdUs) const;
    // 至少一条仍被保留、已完成的 EP 首发分片跨度达到阈值时返回真。
    bool epFragmentSpanReached(std::uint64_t thresholdUs) const;
    // 停止期间仍可读取快照。只有采集和套接字工作线程都结束后，busy 才会变为假。
    RunResult snapshot() const;
    RunResult wait();
    // 发布完整配置；采集线程在每次读取 BX 之前获取一份不可变快照。
    // start 使用 Config::initialNdiStatus，之后的更改不会改写已采样或等待补发的帧。
    void setNdiStatus(const NdiFrameStatus &);
    bool postStatus(const Bytes &fullSnapshot, std::uint64_t confirmedAtUs = 0);

  private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

RunResult run(const Config &, const Session::TransportFactory &,
              const std::function<bool()> &cancelled = {},
              const std::string &handoffTriggerReport = {},
              const std::string &fragmentTriggerReport = {});
} // 命名空间 rt::v2 结束
