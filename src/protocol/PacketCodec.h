#pragma once
#include "protocol/ProtocolTypes.h"

namespace rt {
// V1 的 DATA 每次编码一个分片，NACK 用起点和连续数量描述缺片范围。
// 解码遇到损坏或非法字段会抛出 ProtocolError。
Datagram encodeData(const Frame &frame, std::uint16_t index, bool retry = false);
Datagram encodeNack(const Nack &nack);
DataPacket decodeData(const std::uint8_t *p, std::size_t n);
Nack decodeNack(const std::uint8_t *p, std::size_t n);
void validateRanges(const Nack &nack, std::uint16_t fragmentCount);
std::vector<Range> mergeIds(std::vector<std::uint16_t> ids);
// 逐字节按小端序读写字段，使跨平台程序和独立测试得到相同的字节布局，也避免依赖结构体填充和内存对齐。
void writeLe16(std::uint8_t *p, std::uint16_t v) noexcept;
void writeLe32(std::uint8_t *p, std::uint32_t v) noexcept;
std::uint16_t readLe16(const std::uint8_t *p) noexcept;
std::uint32_t readLe32(const std::uint8_t *p) noexcept;
} // 命名空间 rt 结束
