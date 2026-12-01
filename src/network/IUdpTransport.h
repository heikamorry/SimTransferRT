#pragma once
#include "core/Types.h"
#include <memory>
#include <stdexcept>

namespace rt {
struct IncomingDatagram {
    Bytes bytes;
    std::string sourceIp;
    std::uint16_t sourcePort = 0;
};
// 反馈读取有三种结果。当前队列为空允许继续轮询，系统调用失败则要单独记录错误。
enum class ReceiveOutcome {
    Received,
    Empty,
    Error
};
// Pending 表示已发起、仍须收取完成结果。Backpressure 表示暂时无法接纳报文，
// 调用方可以在后续调度轮次再尝试。
enum class SendDisposition {
    Complete,
    Failed,
    Backpressure,
    Pending,
    Cancelled
};

// token 将完成事件关联到原提交。observedUs 记录本机观察到完成的时刻。
struct SendCompletion {
    std::uint64_t token = 0;
    SendDisposition disposition = SendDisposition::Failed;
    std::uint64_t observedUs = 0;
};

struct OperationStorageStats {
    bool enabled = false;
    std::uint64_t hits = 0;
    std::uint64_t fallbacks = 0;
};

class IUdpTransport {
  public:
    virtual ~IUdpTransport() = default;
    virtual void setOperationStorageReuse(bool enabled) {
        if (enabled)
            throw std::invalid_argument("operation storage reuse requires asynchronous Boost.Asio");
    }

    virtual OperationStorageStats operationStorageStats() const noexcept {
        return {};
    }

    virtual void open(const StreamConfig &config) = 0;
    virtual bool send(const std::uint8_t *data, std::size_t size) = 0;

    // 同步调用者可直接用 send 获取结果。V2 在同一个发送线程上提交报文、收取异步完成并关闭套接字。
    // 默认实现把同步返回值转换为完成状态。
    virtual SendDisposition submitDatagram(const std::uint8_t *p, std::size_t n, std::uint64_t) {
        return send(p, n) ? SendDisposition::Complete : SendDisposition::Failed;
    }

    virtual bool pollCompletion(SendCompletion &) {
        return false;
    }

    virtual std::size_t inFlight() const noexcept {
        return 0;
    }

    virtual void cancelOutstanding() noexcept {}

    virtual std::string libraryVersion() const {
        return {};
    }

    virtual bool receive(IncomingDatagram &datagram) = 0;
    virtual std::uint16_t localPort() const = 0;
    virtual bool dfEnabled() const = 0;
    virtual std::string lastError() const = 0;

    virtual int sendBufferBytes() const {
        return 0;
    }

    virtual int receiveBufferBytes() const {
        return 0;
    }

    virtual int connResetError() const {
        return 0;
    }

    virtual std::string name() const {
        return "test-adapter";
    }

    virtual std::string sendApi() const {
        return {};
    }

    virtual ReceiveOutcome receiveFeedback(IncomingDatagram &datagram) {
        return receive(datagram) ? ReceiveOutcome::Received : ReceiveOutcome::Empty;
    }
};
} // 命名空间 rt 结束
