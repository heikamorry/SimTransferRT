#pragma once
#include "protocol/ProtocolTypes.h"
#include <algorithm>
#include <map>
#include <optional>
#include <utility>

namespace rt::v2 {
// 附件 1 的序号 1..7。每组选项以下标作为协议枚举值，空项不允许上线。
struct NdiStatusField {
    const char *name;
    std::array<const char *, 4> choices;
};
inline constexpr std::array<NdiStatusField, 7> NdiStatusFields{{
    {"PFA识别", {"未连接", "连接", nullptr, nullptr}},
    {"PFA导管识别", {"未连接", "连接", nullptr, nullptr}},
    {"CS导管识别", {"未连接", "连接", nullptr, nullptr}},
    {"CS导管鞘管状态", {"初始状态", "入鞘", "出鞘", nullptr}},
    {"PFA导管鞘管状态", {"初始状态", "入鞘", "出鞘", nullptr}},
    {"消融球贴靠状态", {"未贴靠", "贴靠中", "贴靠完成", nullptr}},
    {"消融状态", {"消融准备", "开始消融", "消融中", "消融完成"}},
}};

enum class NdiToolRole : std::uint8_t { Pfa = 1, Cs = 2 };

struct NdiFrameStatus {
    std::array<std::uint8_t, NdiStatusFields.size()> values{};
    // 用户配置的 BX port handle → 导管角色。多个传感器可属于同一导管。
    std::map<std::uint8_t, NdiToolRole> roles;
};

inline bool validNdiRole(NdiToolRole role) noexcept {
    return role == NdiToolRole::Pfa || role == NdiToolRole::Cs;
}

inline void validateNdiValues(const NdiFrameStatus &status) {
    for (std::size_t i = 0; i < status.values.size(); ++i) {
        const auto v = status.values[i];
        const auto &choices = NdiStatusFields[i].choices;
        if (v >= choices.size() || !choices[v])
            throw ProtocolError("Unknown NDI application status value at field " +
                                std::to_string(i + 1));
    }
}

// 7 个有定义的字节，若有角色绑定则追加 HM、uint16 小端项数和 (handle, role) 对。
// 整个前缀只出现在原始 BX（或连续 BX）之前一次；分片仍使用原 V2 DATA 规则。
inline std::size_t ndiPayloadBytes(std::size_t bxBytes, const NdiFrameStatus &s) {
    const auto prefix = s.values.size() + (s.roles.empty() ? 0 : 4 + 2 * s.roles.size());
    if (bxBytes > MaxFrameBytes - prefix)
        throw ProtocolError("NDI status and BX exceed the V2 frame limit");
    return prefix + bxBytes;
}

inline Bytes encodeNdiStatusPrefix(const NdiFrameStatus &s) {
    validateNdiValues(s);
    Bytes bytes;
    bytes.reserve(ndiPayloadBytes(0, s));
    bytes.insert(bytes.end(), s.values.begin(), s.values.end());
    if (!s.roles.empty()) {
        const auto count = s.roles.size(); // uint8_t 唯一句柄最多 256 个。
        bytes.insert(bytes.end(), {'H', 'M', static_cast<std::uint8_t>(count),
                                   static_cast<std::uint8_t>(count >> 8)});
        for (const auto &[handle, role] : s.roles) {
            if (!validNdiRole(role))
                throw ProtocolError("Unknown NDI tool role");
            bytes.push_back(handle);
            bytes.push_back(static_cast<std::uint8_t>(role));
        }
    }
    return bytes;
}

struct NdiStatusPrefix {
    std::optional<NdiFrameStatus> status;
    std::size_t bxOffset = 0;
};

inline NdiStatusPrefix decodeNdiStatusPrefix(const Bytes &payload) {
    const auto hasBxStart = [&](std::size_t off) {
        return off + 2 <= payload.size() && payload[off] == 0xc4 && payload[off + 1] == 0xa5;
    };
    if (hasBxStart(0))
        return {}; // 兼容旧裸 BX；状态缺失不能解释成七个 0。
    NdiFrameStatus s;
    std::size_t off = s.values.size();
    if (payload.size() < off + 2)
        throw ProtocolError("Truncated NDI application status or BX");
    std::copy_n(payload.begin(), off, s.values.begin());
    validateNdiValues(s);
    if (payload[off] == 'H' && payload[off + 1] == 'M') {
        if (payload.size() < off + 4)
            throw ProtocolError("Truncated NDI handle map");
        const auto count = unsigned(payload[off + 2]) | (unsigned(payload[off + 3]) << 8);
        off += 4;
        if (!count || count > 256 || payload.size() - off < count * 2)
            throw ProtocolError("Invalid NDI handle map length");
        for (unsigned i = 0; i < count; ++i, off += 2) {
            const auto role = static_cast<NdiToolRole>(payload[off + 1]);
            if (!validNdiRole(role) || !s.roles.emplace(payload[off], role).second)
                throw ProtocolError("Invalid NDI handle map role or repeated handle");
        }
    }
    if (!hasBxStart(off))
        throw ProtocolError("Missing BX after NDI application status");
    return {std::move(s), off};
}
} // namespace rt::v2
