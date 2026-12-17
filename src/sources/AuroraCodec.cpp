#include "sources/AuroraCodec.h"
#include "protocol/PacketCodec.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>

namespace rt::aurora {
namespace {
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "Aurora requires IEEE binary32");

// BX 和 ASCII 共用初值为零的 CRC16。将低字节的八次移位预先算好。
constexpr auto makeCrc16Table() {
    std::array<std::uint16_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        auto c = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            c = (c >> 1) ^ ((c & 1u) ? 0xa001u : 0u);
        table[i] = std::uint16_t(c);
    }
    return table;
}

constexpr auto crc16Table = makeCrc16Table();

float getFloat(const std::uint8_t *p) {
    auto bits = readLe32(p);
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

void putFloat(std::uint8_t *p, float f) {
    std::uint32_t bits;
    std::memcpy(&bits, &f, 4);
    writeLe32(p, bits);
}

std::size_t recordSize(HandleStatus s) {
    switch (s) {
    case HandleStatus::Valid:
        return 42;
    case HandleStatus::Missing:
        return 10;
    case HandleStatus::Disabled:
        return 2;
    }
    throw ProtocolError("Aurora unknown handle status");
}

unsigned hexDigit(char c) {
    if (c >= '0' && c <= '9')
        return unsigned(c - '0');
    if (c >= 'a' && c <= 'f')
        return unsigned(c - 'a' + 10);
    if (c >= 'A' && c <= 'F')
        return unsigned(c - 'A' + 10);
    throw ProtocolError("Aurora invalid ASCII CRC");
}

std::string hex4(std::uint16_t v) {
    std::ostringstream s;
    s << std::uppercase << std::hex << std::setfill('0') << std::setw(4) << v;
    return s.str();
}

void validNumbers(const Tool &t) {
    for (auto f : t.quaternion)
        if (!std::isfinite(f))
            throw ProtocolError("Aurora nonfinite quaternion");
    for (auto f : t.positionMm)
        if (!std::isfinite(f))
            throw ProtocolError("Aurora nonfinite position");
    if (!std::isfinite(t.quality) || t.quality < 0)
        throw ProtocolError("Aurora invalid quality indicator");
}
} // 匿名命名空间结束

bool Tool::transformUsable() const noexcept {
    // 忽略保留状态位。已知的越界和故障位会使变换无法用于业务，即便报文能通过解码。
    constexpr std::uint32_t faults =
        (1u << 6) | (1u << 7) | (1u << 8) | (1u << 10) | (1u << 11) | (1u << 12);
    return status == HandleStatus::Valid && (portStatus & faults) == 0;
}

std::uint16_t crc16(const std::uint8_t *p, std::size_t n) noexcept {
    std::uint16_t c = 0;
    for (std::size_t i = 0; i < n; ++i)
        c = std::uint16_t((c >> 8) ^ crc16Table[(c ^ p[i]) & 0xffu]);
    return c;
}

// 单条 BX 先核对头长、正文长度和两处 CRC16，再按工具状态读取相应长度的记录。
Reply decodeBx(const std::uint8_t *p, std::size_t n) {
    if (!p || n < 11 || n > MaxBxReplyBytes)
        throw ProtocolError("Aurora invalid BX reply size");
    if (readLe16(p) != 0xa5c4 || readLe16(p + 2) + 8u != n)
        throw ProtocolError("Aurora BX start/length mismatch");
    if (crc16(p, 4) != readLe16(p + 4))
        throw ProtocolError("Aurora BX header CRC16 mismatch");
    if (crc16(p + 6, n - 8) != readLe16(p + n - 2))
        throw ProtocolError("Aurora BX body CRC16 mismatch");
    Reply r;
    auto count = p[6];
    r.tools.reserve(count);
    std::size_t off = 7;
    std::array<bool, 256> handles{};
    for (unsigned i = 0; i < count; ++i) {
        if (off + 2 > n - 4)
            throw ProtocolError("Aurora truncated tool record");
        Tool t;
        t.handle = p[off];
        t.status = static_cast<HandleStatus>(p[off + 1]);
        auto size = recordSize(t.status);
        if (off + size > n - 4)
            throw ProtocolError("Aurora truncated tool body");
        if (handles[t.handle])
            throw ProtocolError("Aurora duplicate handle");
        handles[t.handle] = true;
        if (t.status == HandleStatus::Valid) {
            for (unsigned k = 0; k < 4; ++k)
                t.quaternion[k] = getFloat(p + off + 2 + 4 * k);
            for (unsigned k = 0; k < 3; ++k)
                t.positionMm[k] = getFloat(p + off + 18 + 4 * k);
            t.quality = getFloat(p + off + 30);
            t.portStatus = readLe32(p + off + 34);
            t.frameNumber = readLe32(p + off + 38);
            validNumbers(t);
        } else if (t.status == HandleStatus::Missing) {
            t.portStatus = readLe32(p + off + 2);
            t.frameNumber = readLe32(p + off + 6);
        }
        r.tools.push_back(t);
        off += size;
    }
    if (off != n - 4)
        throw ProtocolError("Aurora BX unexpected trailing data");
    r.systemStatus = readLe16(p + off);
    return r;
}

// 按每条 BX 自带的长度推进整个序列，没有额外分隔符。即使某帧没有有效位置也要核对结构和校验值，
// 并计入帧数。
void scanBxSequence(const std::uint8_t *p, std::size_t n,
                    const std::function<void(const BxPosition &)> &onValid, BxScanStats &stats,
                    Reply *lastReply, const std::function<void()> &checkpoint) {
    if (!p && n)
        throw ProtocolError("Aurora null BX buffer");
    std::size_t off = 0;
    std::size_t lastOffset = 0;
    std::size_t lastLength = 0;
    std::size_t scanned = 0;
    while (off < n) {
        if (checkpoint && (scanned++ & 1023) == 0)
            checkpoint();
        if (n - off < 6)
            throw ProtocolError("Aurora truncated BX header at offset " + std::to_string(off));
        if (readLe16(p + off) != 0xa5c4)
            throw ProtocolError("Aurora BX start mismatch at offset " + std::to_string(off));
        const auto bodyLength = std::size_t(readLe16(p + off + 2));
        const auto length = bodyLength + 8;
        if (length < 11 || length > MaxBxReplyBytes || off + length > n)
            throw ProtocolError("Aurora BX length mismatch at offset " + std::to_string(off));
        if (crc16(p + off, 4) != readLe16(p + off + 4))
            throw ProtocolError("Aurora BX header CRC16 mismatch at offset " + std::to_string(off));
        if (crc16(p + off + 6, bodyLength) != readLe16(p + off + length - 2))
            throw ProtocolError("Aurora BX body CRC16 mismatch at offset " + std::to_string(off));
        const auto *body = p + off;
        const auto count = body[6];
        std::size_t at = 7;
        std::array<bool, 256> handles{};
        const auto recordEnd =
            std::size_t(6) + bodyLength - 2; // 工具记录区截止于正文末尾的两字节系统状态之前。
        for (unsigned i = 0; i < count; ++i) {
            if (at + 2 > recordEnd)
                throw ProtocolError("Aurora truncated tool record at offset " +
                                    std::to_string(off + at));
            Tool t;
            t.handle = body[at];
            t.status = static_cast<HandleStatus>(body[at + 1]);
            const auto size = recordSize(t.status);
            if (at + size > recordEnd)
                throw ProtocolError("Aurora truncated tool body at offset " +
                                    std::to_string(off + at));
            if (handles[t.handle])
                throw ProtocolError("Aurora duplicate handle at offset " +
                                    std::to_string(off + at));
            handles[t.handle] = true;
            // Valid 记录按四元数、毫米位置、质量、端口状态和设备帧号的顺序读取。
            // 位置回调只在数值校验通过后触发。
            if (t.status == HandleStatus::Valid) {
                for (unsigned k = 0; k < 4; ++k)
                    t.quaternion[k] = getFloat(body + at + 2 + 4 * k);
                for (unsigned k = 0; k < 3; ++k)
                    t.positionMm[k] = getFloat(body + at + 18 + 4 * k);
                t.quality = getFloat(body + at + 30);
                t.portStatus = readLe32(body + at + 34);
                t.frameNumber = readLe32(body + at + 38);
                validNumbers(t);
                if (onValid)
                    onValid({t.handle, t.positionMm, t.portStatus, t.frameNumber});
                ++stats.valid;
            } else if (t.status == HandleStatus::Missing)
                ++stats.missing;
            else
                ++stats.disabled;
            at += size;
        }
        if (at != recordEnd)
            throw ProtocolError("Aurora BX unexpected trailing data at offset " +
                                std::to_string(off + at));
        ++stats.frames;
        lastOffset = off;
        lastLength = length;
        off += length;
    }
    if (lastReply) {
        if (!stats.frames)
            throw ProtocolError("Aurora BX sequence is empty");
        *lastReply = decodeBx(p + lastOffset, lastLength);
    }
}

std::array<std::uint8_t, SingleToolBxSize>
encodeSingleValidTool(std::uint8_t handle, const std::array<float, 3> &positionMm,
                      std::uint32_t frameNumber, std::uint32_t portStatus,
                      const std::array<float, 4> &quaternion, float indicator,
                      std::uint16_t systemStatus) {
    Tool tool;
    tool.handle = handle;
    tool.status = HandleStatus::Valid;
    tool.quaternion = quaternion;
    tool.positionMm = positionMm;
    tool.quality = indicator;
    tool.portStatus = portStatus;
    tool.frameNumber = frameNumber;
    validNumbers(tool);
    std::array<std::uint8_t, SingleToolBxSize> b{};
    auto *p = b.data();
    writeLe16(p, 0xa5c4);
    writeLe16(p + 2, 45);
    writeLe16(p + 4, crc16(p, 4));
    p[6] = 1;
    p[7] = handle;
    p[8] = 1;
    for (unsigned k = 0; k < 4; ++k)
        putFloat(p + 9 + 4 * k, quaternion[k]);
    for (unsigned k = 0; k < 3; ++k)
        putFloat(p + 25 + 4 * k, positionMm[k]);
    putFloat(p + 37, indicator);
    writeLe32(p + 41, portStatus);
    writeLe32(p + 45, frameNumber);
    writeLe16(p + 49, systemStatus);
    writeLe16(p + 51, crc16(p + 6, 45));
    return b;
}

// 根据每个工具的状态选择记录布局，先确定正文长度，再生成可由设备协议解码器校验的头、正文和 CRC。
Bytes encodeBx(const Reply &r) {
    if (r.tools.size() > 255)
        throw ProtocolError("Aurora handle count exceeds one byte");
    std::size_t n = 11;
    std::array<bool, 256> handles{};
    for (const auto &t : r.tools) {
        n += recordSize(t.status);
        if (handles[t.handle])
            throw ProtocolError("Aurora duplicate handle");
        handles[t.handle] = true;
        if (t.status == HandleStatus::Valid)
            validNumbers(t);
    }
    if (n > MaxBxReplyBytes)
        throw ProtocolError("Aurora BX buffer limit");
    Bytes b(n);
    auto *p = b.data();
    writeLe16(p, 0xa5c4);
    writeLe16(p + 2, std::uint16_t(n - 8));
    writeLe16(p + 4, crc16(p, 4));
    p[6] = std::uint8_t(r.tools.size());
    std::size_t off = 7;
    for (const auto &t : r.tools) {
        p[off] = t.handle;
        p[off + 1] = std::uint8_t(t.status);
        if (t.status == HandleStatus::Valid) {
            for (unsigned k = 0; k < 4; ++k)
                putFloat(p + off + 2 + 4 * k, t.quaternion[k]);
            for (unsigned k = 0; k < 3; ++k)
                putFloat(p + off + 18 + 4 * k, t.positionMm[k]);
            putFloat(p + off + 30, t.quality);
            writeLe32(p + off + 34, t.portStatus);
            writeLe32(p + off + 38, t.frameNumber);
        } else if (t.status == HandleStatus::Missing) {
            writeLe32(p + off + 2, t.portStatus);
            writeLe32(p + off + 6, t.frameNumber);
        }
        off += recordSize(t.status);
    }
    writeLe16(p + off, r.systemStatus);
    writeLe16(p + n - 2, crc16(p + 6, n - 8));
    return b;
}

std::optional<std::array<double, 4>>
quaternionFromPosition(const std::array<float, 3> &positionMm) noexcept {
    const double x = positionMm[0], y = positionMm[1], z = positionMm[2];
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
        return std::nullopt;
    const double transverse = std::hypot(x, y);
    const double length = std::hypot(transverse, z);
    constexpr double minRadiusMm = 1e-9;
    if (length < minRadiusMm)
        return std::nullopt;
    if (transverse == 0) {
        if (z > 0)
            return std::array<double, 4>{1, 0, 0, 0};
        return std::array<double, 4>{0, 1, 0, 0}; // 正对 -Z 时约定绕 +X 转 180°。
    }

    // 将 (1 + u_z, -u_y, u_x, 0) 同乘向量长度，得到 (length + z, -y, x, 0)。
    // 靠近 -Z 时用 (x² + y²) / (length - z) 计算同一标量，避免相消。
    const double w = z < 0 ? transverse * transverse / (length - z) : length + z;
    const double norm = std::hypot(w, transverse);
    return std::array<double, 4>{w / norm, -y / norm, x / norm, 0};
}

Reply generateSimulatedReply(std::size_t count, std::uint32_t sourceFrame) {
    if (count > 255)
        throw ProtocolError("Aurora simulated handle count exceeds 255");
    Reply r;
    r.tools.reserve(count);
    const float y = float(std::sin(double(sourceFrame % 3200) * 0.01));
    for (std::size_t i = 0; i < count; ++i) {
        auto &t = r.tools.emplace_back();
        t.handle = std::uint8_t(i + 1);
        t.positionMm = {float(i), y, 100.0f};
        if (const auto q = quaternionFromPosition(t.positionMm)) {
            t.status = HandleStatus::Valid;
            t.quality = 0.1f;
            for (std::size_t k = 0; k < q->size(); ++k)
                t.quaternion[k] = static_cast<float>((*q)[k]);
        } else {
            t.status = HandleStatus::Missing; // BX 仅发送端口状态和设备帧号，不发布无效变换。
            t.positionMm = {};
        }
        t.portStatus = 0x31;
        t.frameNumber = sourceFrame;
    }
    return r;
}

Bytes generateSample(std::size_t count, std::uint32_t sourceFrame) {
    return encodeBx(generateSimulatedReply(count, sourceFrame));
}

// 为设备文本命令拼接参数、十六进制 CRC16 和回车，以便与接收端的 ASCII 回复校验互相对应。
std::string asciiCommand(const std::string &command, const std::string &parameters) {
    if (command.empty() || command.find_first_of("\r\n :") != std::string::npos ||
        parameters.find_first_of("\r\n") != std::string::npos)
        throw ProtocolError("Aurora invalid command text");
    auto s = command + ":" + parameters;
    return s + hex4(crc16(reinterpret_cast<const std::uint8_t *>(s.data()), s.size())) + "\r";
}

std::string decodeAsciiReply(const Bytes &b) {
    if (b.size() < 5 || b.size() > MaxBxReplyBytes || b.back() != '\r')
        throw ProtocolError("Aurora invalid ASCII reply framing");
    auto n = b.size() - 5;
    std::uint16_t expected = 0;
    for (std::size_t i = n; i < n + 4; ++i)
        expected = std::uint16_t(expected * 16 + hexDigit(char(b[i])));
    if (crc16(b.data(), n) != expected)
        throw ProtocolError("Aurora ASCII CRC16 mismatch");
    return std::string(b.begin(), b.begin() + n);
}

void StreamDecoder::pushEvent(StreamEvent e) {
    if (events_.size() == 32) {
        events_.pop_front();
        ++discardedEvents_;
    }
    events_.push_back(std::move(e));
}

void StreamDecoder::reset() {
    buffer_.clear();
    events_.clear();
}

bool StreamDecoder::pop(StreamEvent &e) {
    if (events_.empty())
        return false;
    e = std::move(events_.front());
    events_.pop_front();
    return true;
}

void StreamDecoder::feed(const std::uint8_t *p, std::size_t n) {
    if (!p && n)
        throw ProtocolError("Aurora null stream input");
    while (n) {
        if (buffer_.size() == MaxBxReplyBytes) {
            bool keep = buffer_.back() == 0xc4;
            buffer_.clear();
            if (keep)
                buffer_.push_back(0xc4);
            ++rejected_;
        }
        auto take = std::min(n, MaxBxReplyBytes - buffer_.size());
        buffer_.insert(buffer_.end(), p, p + take);
        p += take;
        n -= take;
        parse();
    }
}

// 在累积缓冲区内区分 BX 和 ASCII 回复。数据不完整时等待下一次 feed，完整事件进入有界队列供 pop 取走。
void StreamDecoder::parse() {
    while (!buffer_.empty()) {
        if (buffer_[0] == 0xc4) {
            if (buffer_.size() < 2)
                return;
            if (buffer_[1] != 0xa5) {
                buffer_.erase(buffer_.begin());
                ++rejected_;
                continue;
            }
            if (buffer_.size() < 6)
                return;
            auto n = std::size_t(readLe16(buffer_.data() + 2)) + 8;
            if (n < 11 || n > MaxBxReplyBytes ||
                crc16(buffer_.data(), 4) != readLe16(buffer_.data() + 4)) {
                buffer_.erase(buffer_.begin());
                ++rejected_;
                continue;
            }
            if (buffer_.size() < n)
                return;
            StreamEvent e;
            e.bytes.assign(buffer_.begin(), buffer_.begin() + n);
            try {
                e.reply = decodeBx(e.bytes);
                pushEvent(std::move(e));
                buffer_.erase(buffer_.begin(), buffer_.begin() + n);
            } catch (const ProtocolError &) {
                buffer_.erase(buffer_.begin());
                ++rejected_;
            }
            continue;
        }
        auto cr = std::find(buffer_.begin(), buffer_.end(), '\r');
        auto binary = std::find(buffer_.begin(), buffer_.end(), std::uint8_t(0xc4));
        if (binary != buffer_.end() && (cr == buffer_.end() || binary < cr)) {
            buffer_.erase(buffer_.begin(), binary);
            ++rejected_;
            continue;
        }
        if (cr == buffer_.end())
            return;
        Bytes b(buffer_.begin(), cr + 1);
        buffer_.erase(buffer_.begin(), cr + 1);
        try {
            StreamEvent e;
            e.text = decodeAsciiReply(b);
            e.bytes = std::move(b);
            e.kind = e.text.rfind("ERROR", 0) == 0 ? EventKind::Error
                     : e.text == "RESET"           ? EventKind::Reset
                                                   : EventKind::Ascii;
            pushEvent(std::move(e));
        } catch (const ProtocolError &) {
            ++rejected_;
        }
    }
}
} // 命名空间 rt::aurora 结束
