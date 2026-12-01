#pragma once
#include "protocol/ProtocolTypes.h"

namespace rt {
// 计算指定字节区间的 IEEE CRC32。下方重载供拥有整段字节的容器调用，两种入口使用同一算法。
std::uint32_t crc32(const std::uint8_t *p, std::size_t n) noexcept;

inline std::uint32_t crc32(const Bytes &b) noexcept {
    return crc32(b.data(), b.size());
}
} // 命名空间 rt 结束
