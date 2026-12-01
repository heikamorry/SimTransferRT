#pragma once
#include "network/IUdpTransport.h"

namespace rt {
// 原生 IPv4 UDP 后端封装 Winsock 或 POSIX 套接字。CLI 和测试可通过同一传输接口运行 V2 调度引擎。
class NativeUdpTransport final : public IUdpTransport {
  public:
    NativeUdpTransport();
    ~NativeUdpTransport() override;
    void open(const StreamConfig &) override;
    bool send(const std::uint8_t *, std::size_t) override;
    SendDisposition submitDatagram(const std::uint8_t *, std::size_t, std::uint64_t) override;
    int sendBufferBytes() const override;
    int receiveBufferBytes() const override;
    int connResetError() const override;
    bool receive(IncomingDatagram &) override;
    ReceiveOutcome receiveFeedback(IncomingDatagram &) override;
    std::uint16_t localPort() const override;
    bool dfEnabled() const override;
    std::string lastError() const override;

    std::string name() const override {
        return "Native IPv4 UDP";
    }

    std::string sendApi() const override {
#ifdef _WIN32
        return "Winsock sendto";
#else
        return "sendto";
#endif
    }

  private:
    struct Impl;
    // 通过独占实现对象封装各平台的套接字句柄，使包含此头文件的调用者无需引入 Winsock 或 POSIX 定义。
    std::unique_ptr<Impl> p_;
};
} // 命名空间 rt 结束
