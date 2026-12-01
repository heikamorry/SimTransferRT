#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#endif
#include "network/IUdpTransport.h"
#include <array>

namespace rt {
// 两个发送后端都从非阻塞 IPv4 套接字直接读取反馈。遇到暂时无数据或调用被中断时返回 Empty，
// 其他读取错误须保留。
#ifdef _WIN32
using FeedbackSocket = SOCKET;
#else
using FeedbackSocket = int;
#endif
inline ReceiveOutcome readUdpFeedback(FeedbackSocket socket, IncomingDatagram &out,
                                      std::string &error) {
    std::array<char, MaxDatagram + 1> buffer;
    sockaddr_in source{};
#ifdef _WIN32
    int addressSize = sizeof(source);
#else
    socklen_t addressSize = sizeof(source);
#endif
    auto size = recvfrom(socket, buffer.data(), static_cast<int>(buffer.size()), 0,
                         reinterpret_cast<sockaddr *>(&source), &addressSize);
    if (size < 0) {
#ifdef _WIN32
        const int code = WSAGetLastError();
        if (code == WSAEWOULDBLOCK || code == WSAEINTR)
            return ReceiveOutcome::Empty;
        if (code != WSAEMSGSIZE) {
            error = "Winsock feedback receive error " + std::to_string(code);
            return ReceiveOutcome::Error;
        }
        // Winsock 已复制能容纳的前缀并丢弃超长报文的余部。保留额外一个字节的长度，
        // 使协议层能识别越界报文。
        size = static_cast<int>(buffer.size());
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return ReceiveOutcome::Empty;
        error = std::strerror(errno);
        return ReceiveOutcome::Error;
#endif
    }
    char ip[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &source.sin_addr, ip, sizeof(ip))) {
        error = "Cannot format feedback source IPv4 address";
        return ReceiveOutcome::Error;
    }
    out.bytes.assign(buffer.data(), buffer.data() + size);
    out.sourceIp = ip;
    out.sourcePort = ntohs(source.sin_port);
    return ReceiveOutcome::Received;
}
} // 命名空间 rt 结束
