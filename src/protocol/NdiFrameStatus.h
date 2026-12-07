#pragma once
#include "protocol/PacketCodec.h"
#include <algorithm>
#include <map>
#include <optional>
#include <utility>

namespace rt::v2 {
enum class NdiToolRole : std::uint8_t { Pfa = 1, Cs = 2 };

// 附件 1 的序号 1..7。每组选项以下标作为协议枚举值，空项不允许上线。
struct NdiStatusField {
    const char *name;
    std::array<const char *, 4> choices;
    NdiToolRole role;
};
inline constexpr std::array<NdiStatusField, 7> NdiStatusFields{{
    {"PFA识别", {"未连接", "连接", nullptr, nullptr}, NdiToolRole::Pfa},
    {"PFA导管识别", {"未连接", "连接", nullptr, nullptr}, NdiToolRole::Pfa},
    {"CS导管识别", {"未连接", "连接", nullptr, nullptr}, NdiToolRole::Cs},
    {"CS导管鞘管状态", {"初始状态", "入鞘", "出鞘", nullptr}, NdiToolRole::Cs},
    {"PFA导管鞘管状态", {"初始状态", "入鞘", "出鞘", nullptr}, NdiToolRole::Pfa},
    {"消融球贴靠状态", {"未贴靠", "贴靠中", "贴靠完成", nullptr}, NdiToolRole::Pfa},
    {"消融状态", {"消融准备", "开始消融", "消融中", "消融完成"}, NdiToolRole::Pfa},
}};

struct NdiToolStatus {
    explicit NdiToolStatus(NdiToolRole toolRole) : role(toolRole) {
        for (std::size_t i = 0; i < values.size(); ++i)
            if (NdiStatusFields[i].role == role)
                values[i] = std::uint8_t{0};
    }

    NdiToolRole role;
    // 适用字段保存枚举值（含 0），不适用字段为空。
    std::array<std::optional<std::uint8_t>, NdiStatusFields.size()> values{};

    bool operator==(const NdiToolStatus &other) const noexcept {
        return role == other.role && values == other.values;
    }
};

struct NdiLegacyFrameStatus {
    std::array<std::uint8_t, NdiStatusFields.size()> values{};
    std::map<std::uint8_t, NdiToolRole> roles;
};

struct NdiFrameStatus {
    std::map<std::uint8_t, NdiToolStatus> tools;
    // 旧版七字节前缀解码到此处，保留整帧共享的原始语义。
    std::optional<NdiLegacyFrameStatus> legacy;
};

inline bool validNdiRole(NdiToolRole role) noexcept {
    return role == NdiToolRole::Pfa || role == NdiToolRole::Cs;
}

inline void validateNdiValue(std::size_t index, std::uint8_t value) {
    const auto &choices = NdiStatusFields[index].choices;
    if (value >= choices.size() || !choices[value])
        throw ProtocolError("Unknown NDI application status value at field " +
                            std::to_string(index + 1));
}

// TS、版本 1、uint16 小端条目数。每项含句柄、角色及按附件顺序排列的适用字段。
// 整个前缀只出现在原始 BX（或串接 BX）之前一次。
inline constexpr std::size_t NdiToolStatusHeaderBytes = 5;

inline std::size_t ndiPayloadBytes(std::size_t bxBytes, const NdiFrameStatus &s) {
    if (s.legacy)
        throw ProtocolError("Legacy frame-wide NDI status is decode-only");
    auto prefix = NdiToolStatusHeaderBytes;
    for (const auto &entry : s.tools) {
        const auto &tool = entry.second;
        if (!validNdiRole(tool.role))
            throw ProtocolError("Unknown NDI tool role");
        prefix += 2;
        for (std::size_t i = 0; i < tool.values.size(); ++i) {
            const auto &value = tool.values[i];
            if (value.has_value() != (NdiStatusFields[i].role == tool.role))
                throw ProtocolError("NDI status fields do not match the tool role");
            if (value) {
                validateNdiValue(i, *value);
                ++prefix;
            }
        }
    }
    if (bxBytes > MaxFrameBytes - prefix)
        throw ProtocolError("NDI status and BX exceed the V2 frame limit");
    return prefix + bxBytes;
}

inline Bytes encodeNdiStatusPrefix(const NdiFrameStatus &s) {
    Bytes bytes{'T', 'S', 1, 0, 0};
    bytes.reserve(ndiPayloadBytes(0, s));
    writeLe16(bytes.data() + 3, static_cast<std::uint16_t>(s.tools.size()));
    for (const auto &[handle, tool] : s.tools) {
        bytes.push_back(handle);
        bytes.push_back(static_cast<std::uint8_t>(tool.role));
        for (const auto &value : tool.values)
            if (value)
                bytes.push_back(*value);
    }
    return bytes;
}

struct NdiStatusPrefix {
    std::optional<NdiFrameStatus> status;
    std::size_t bxOffset = 0;
};

inline std::size_t decodeLegacyNdiStatus(const Bytes &payload, NdiLegacyFrameStatus &s) {
    std::size_t off = s.values.size();
    if (payload.size() < off + 2)
        throw ProtocolError("Truncated NDI application status or BX");
    std::copy_n(payload.begin(), off, s.values.begin());
    for (std::size_t i = 0; i < s.values.size(); ++i)
        validateNdiValue(i, s.values[i]);
    if (payload[off] == 'H' && payload[off + 1] == 'M') {
        if (payload.size() < off + 4)
            throw ProtocolError("Truncated NDI handle map");
        const auto count = readLe16(payload.data() + off + 2);
        off += 4;
        if (!count || count > 256 || payload.size() - off < count * 2u)
            throw ProtocolError("Invalid NDI handle map length");
        for (unsigned i = 0; i < count; ++i, off += 2) {
            const auto role = static_cast<NdiToolRole>(payload[off + 1]);
            if (!validNdiRole(role) || !s.roles.emplace(payload[off], role).second)
                throw ProtocolError("Invalid NDI handle map role or repeated handle");
        }
    }
    return off;
}

inline NdiStatusPrefix decodeNdiStatusPrefix(const Bytes &payload) {
    if (payload.size() < 2)
        throw ProtocolError("Truncated NDI payload");
    if (payload[0] == 0xc4 && payload[1] == 0xa5)
        return {}; // 裸 BX 无附加状态。

    NdiFrameStatus s;
    std::size_t off;
    if (payload[0] == 'T' && payload[1] == 'S') {
        if (payload.size() < NdiToolStatusHeaderBytes || payload[2] != 1)
            throw ProtocolError("Invalid NDI tool status header or version");
        const auto count = readLe16(payload.data() + 3);
        if (count > 256)
            throw ProtocolError("Invalid NDI tool status count");
        off = NdiToolStatusHeaderBytes;
        for (unsigned n = 0; n < count; ++n) {
            if (payload.size() - off < 2)
                throw ProtocolError("Truncated NDI tool status entry");
            const auto handle = payload[off++];
            const auto role = static_cast<NdiToolRole>(payload[off++]);
            if (!validNdiRole(role))
                throw ProtocolError("Unknown NDI tool role");
            auto [it, inserted] = s.tools.try_emplace(handle, role);
            if (!inserted)
                throw ProtocolError("Repeated NDI tool handle");
            for (std::size_t i = 0; i < NdiStatusFields.size(); ++i) {
                if (NdiStatusFields[i].role != role)
                    continue;
                if (off == payload.size())
                    throw ProtocolError("Truncated NDI tool status fields");
                const auto value = payload[off++];
                validateNdiValue(i, value);
                it->second.values[i] = value;
            }
        }
    } else {
        off = decodeLegacyNdiStatus(payload, s.legacy.emplace());
    }
    if (payload.size() - off < 2 || payload[off] != 0xc4 || payload[off + 1] != 0xa5)
        throw ProtocolError("Missing BX after NDI application status");
    return {std::move(s), off};
}
} // namespace rt::v2
