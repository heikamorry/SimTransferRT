#include "sources/NdiSource.h"
#include <exception>

namespace rt::aurora {
namespace {
void ready(bool started, const HostClock &clock, const std::atomic<bool> &cancel) {
    if (!started)
        throw ProtocolError("NDI source has not started");
    if (cancel.load())
        throw ProtocolError("NDI source cancelled");
    if (!clock)
        throw ProtocolError("NDI host clock is required");
}

// 仿真源每次读出一条新的 BX 样本，计数每次加八，另外记录本机生成完毕的时间。
class Simulation final : public INdiSource {
  public:
    Simulation(std::size_t tools, unsigned hz) : tools_(tools), hz_(hz) {}

    void start(const std::atomic<bool> &cancel) override {
        if (cancel.load())
            throw ProtocolError("NDI source cancelled");
        tracker_.reset();
        counter_ = 0;
        first_ = true;
        started_ = true;
    }

    SourceSample read(const HostClock &clock, const std::atomic<bool> &cancel) override {
        ready(started_, clock, cancel);
        SourceSample sample;
        sample.reply = generateSimulatedReply(tools_, counter_);
        sample.bytes = encodeBx(sample.reply);
        // 模拟源的工具列表固定，全部工具共享同一帧号和确定的轨迹。
        // 只展开一次计数，无需再解码或复制上一帧。空工具回复只有第一次发生语义变化。
        sample.toolTimes.reserve(tools_);
        const auto observation = tracker_.observe(counter_);
        for (const auto &tool : sample.reply.tools)
            sample.toolTimes.push_back({tool.handle, observation, std::nullopt});
        sample.newSourceFrame = tools_ != 0 && !observation.duplicate;
        sample.semanticChange = first_ || sample.newSourceFrame;
        first_ = false;
        counter_ += 8;
        sample.hostReadyUs = clock();
        return sample;
    }

    void shutdown() override {
        started_ = false;
        tracker_.reset();
    }

    std::string kind() const override {
        return "simulation";
    }

    double actualHz() const override {
        return hz_;
    }

    double counterHz() const override {
        return double(hz_) * 8;
    }

  private:
    std::size_t tools_;
    unsigned hz_;
    std::uint32_t counter_ = 0;
    bool first_ = true;
    bool started_ = false;
    CounterTracker tracker_;
};

// 回放源重复已经提供的完整回复，保留其中的设备计数，便于观察查询频率与新样本频率的区别。
class RepeatedReply final : public INdiSource {
  public:
    explicit RepeatedReply(Bytes bytes) : bytes_(std::move(bytes)) {}

    void start(const std::atomic<bool> &cancel) override {
        if (cancel.load())
            throw ProtocolError("NDI source cancelled");
        decodeBx(bytes_);
        tracker_.reset();
        started_ = true;
    }

    SourceSample read(const HostClock &clock, const std::atomic<bool> &cancel) override {
        ready(started_, clock, cancel);
        auto sample = tracker_.observe(bytes_, 0);
        sample.hostReadyUs = clock();
        return sample;
    }

    void shutdown() override {
        started_ = false;
        tracker_.reset();
    }

    std::string kind() const override {
        return "replay";
    }

    double actualHz() const override {
        return 0;
    }

    double counterHz() const override {
        return 0;
    }

  private:
    Bytes bytes_;
    SampleTracker tracker_;
    bool started_ = false;
};

class Device final : public INdiSource {
  public:
    Device(Exchange exchange, DeviceSetup setup)
        : source_(std::move(exchange)), setup_(std::move(setup)) {}

    ~Device() override {
        try {
            shutdown();
        } catch (...) {
        }
    }

    void start(const std::atomic<bool> &cancel) override {
        if (started_)
            throw ProtocolError("NDI device is already started");
        if (cancel.load())
            throw ProtocolError("NDI source cancelled");
        try {
            source_.connect(cancel);
            if (setup_)
                setup_(source_);
            started_ = true;
        } catch (...) {
            auto failure = std::current_exception();
            try {
                shutdown();
            } catch (...) {
            }
            std::rethrow_exception(failure);
        }
    }

    SourceSample read(const HostClock &clock, const std::atomic<bool> &cancel) override {
        ready(started_, clock, cancel);
        return source_.acquire(clock, cancel);
    }

    void shutdown() override {
        started_ = false;
        if (source_.state() == SourceState::Disconnected)
            return;
        // 正常读取须立即响应取消。清理阶段给 TSTOP 单独的取消标志，确保有机会发出停跟踪命令。
        // 交换函数仍须遵守 1000 毫秒超时。
        std::atomic<bool> cleanupCancel{false};
        try {
            source_.stop(cleanupCancel);
            source_.disconnect();
        } catch (...) {
            source_.disconnect();
            throw;
        }
    }

    std::string kind() const override {
        return "device";
    }

    double actualHz() const override {
        return source_.trackingFrequencyHz();
    }

    double counterHz() const override {
        return source_.counterFrequencyHz();
    }

  private:
    DeviceSource source_;
    DeviceSetup setup_;
    bool started_ = false;
};
} // 匿名命名空间结束

NdiSourceFactory simulationSourceFactory(std::size_t tools, unsigned hz) {
    if (tools > 255 || !hz || hz > 1000)
        throw ProtocolError("Invalid simulated NDI source configuration");
    return [tools, hz] {
        return std::make_unique<Simulation>(tools, hz);
    };
}

NdiSourceFactory replaySourceFactory(Bytes bytes, unsigned queryHz) {
    if (bytes.empty() || bytes.size() > MaxBxReplyBytes || !queryHz || queryHz > 1000)
        throw ProtocolError("Invalid NDI replay configuration");
    return [bytes = std::move(bytes)] {
        return std::make_unique<RepeatedReply>(bytes);
    };
}

NdiSourceFactory deviceSourceFactory(Exchange exchange, DeviceSetup setup) {
    if (!exchange)
        throw ProtocolError("NDI device exchange is required");
    return [exchange = std::move(exchange), setup = std::move(setup)] {
        return std::make_unique<Device>(exchange, setup);
    };
}
} // 命名空间 rt::aurora 结束
