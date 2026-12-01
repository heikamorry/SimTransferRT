#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace rt {
using Bytes = std::vector<std::uint8_t>;
// 单个 UDP 报文最多 1472 字节。DATA 扣除 32 字节头和 4 字节 CRC 后，每个满载分片携带 1436 字节帧内容。
constexpr std::uint32_t Magic = 0xAA55A55Au;
constexpr std::size_t MaxDatagram = 1472;
constexpr std::size_t HeaderSize = 32;
constexpr std::size_t Overhead = 36;
constexpr std::size_t PayloadStep = 1436;
constexpr std::size_t MaxFrameBytes = 2097152;
constexpr std::size_t ModuleHeaderSize = 5;
constexpr std::size_t NackFixedSize = 20;
constexpr std::size_t MaxRanges = 363;
constexpr std::uint64_t SamplingPeriodUs = 20000;
constexpr std::uint64_t InitialWindowUs = 15000;
constexpr std::uint8_t DataType = 1;
constexpr std::uint8_t NackType = 2;

// V1 以逻辑帧号和模块掩码描述整帧，分片沿用同一帧号和时间戳。
struct Frame {
    std::uint32_t logicId = 0;
    std::uint64_t timestampUs = 0;
    std::uint32_t moduleMask = 0;
    Bytes bytes;
    std::uint16_t fragmentCount() const;
};

struct DataPacket {
    std::uint32_t logicId = 0;
    std::uint32_t frameLength = 0;
    std::uint32_t moduleMask = 0;
    std::uint64_t timestampUs = 0;
    std::uint16_t fragmentIndex = 0;
    std::uint16_t fragmentCount = 0;
    bool retransmission = false;
    Bytes payload;
};

struct Range {
    std::uint16_t start = 0;
    std::uint16_t count = 0;
};

struct Nack {
    std::uint32_t logicId = 0;
    std::vector<Range> ranges;
};

// bytes 是固定容量，size 才是本次要送入套接字或解码器的实际字节数。
struct Datagram {
    std::array<std::uint8_t, MaxDatagram> bytes{};
    std::size_t size = 0;
};

class ProtocolError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

// 将有效帧长向上取整到分片数。最后一片可以不足 PayloadStep，空帧和超过 2 MiB 的帧被拒绝。
inline std::uint16_t fragmentCount(std::size_t n) {
    if (!n || n > MaxFrameBytes)
        throw ProtocolError("frame_len must be 1..2097152");
    return static_cast<std::uint16_t>((n + PayloadStep - 1) / PayloadStep);
}

inline std::uint16_t Frame::fragmentCount() const {
    return rt::fragmentCount(bytes.size());
}

// 帧号按 32 位无符号环形空间比较。向前距离在 1 至 2³¹−1 时判为更新，
// 因此最大帧号之后的零仍可被识别为下一帧。
inline bool newerId(std::uint32_t a, std::uint32_t b) {
    const auto delta = static_cast<std::uint32_t>(a - b);
    return delta != 0 && delta < 0x80000000u;
}
} // 命名空间 rt 结束
