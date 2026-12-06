#include "protocol/V2PacketCodec.h"
#include "protocol/NdiFrameStatus.h"
#include "protocol/PacketCodec.h"
#include "protocol/Checksum.h"
#include "sources/AuroraCodec.h"
#include <iostream>
#include <functional>
#include <limits>
#include <iomanip>
#include <sstream>

namespace {
void require(bool v, const char *m) {
    if (!v)
        throw std::runtime_error(m);
}

template <class F> void rejects(F f) {
    bool bad = false;
    try {
        f();
    } catch (const rt::ProtocolError &) {
        bad = true;
    }
    require(bad, "malformed packet accepted");
}

void crc(rt::Datagram &d) {
    rt::writeLe32(d.bytes.data() + d.size - 4, rt::crc32(d.bytes.data(), d.size - 4));
}

std::string hex(const std::uint8_t *p, std::size_t n) {
    std::ostringstream o;
    o << std::hex << std::setfill('0');
    for (std::size_t i = 0; i < n; ++i)
        o << std::setw(2) << unsigned(p[i]);
    return o.str();
}

void ndiStatusLayout() {
    using namespace rt::v2;
    NdiFrameStatus status;
    status.values = {1, 0, 1, 2, 1, 2, 3};
    const rt::Bytes seven{1, 0, 1, 2, 1, 2, 3};
    const auto bx = rt::aurora::generateSample(2, 16);
    require(encodeNdiStatusPrefix(status) == seven, "unbound appendix has exactly seven bytes");
    status.roles = {{std::uint8_t{0xf0}, NdiToolRole::Cs}, {std::uint8_t{7}, NdiToolRole::Pfa}};
    const rt::Bytes mapped{1, 0, 1, 2, 1, 2, 3, 'H', 'M', 2, 0, 7, 1, 0xf0, 2};
    require(encodeNdiStatusPrefix(status) == mapped, "incorrect handle-role wire layout");
    auto withBx = [&](rt::Bytes prefix) {
        prefix.insert(prefix.end(), bx.begin(), bx.end());
        return prefix;
    };
    auto plain = decodeNdiStatusPrefix(withBx(seven));
    auto bound = decodeNdiStatusPrefix(withBx(mapped));
    require(plain.bxOffset == 7 && plain.status && plain.status->roles.empty() &&
                bound.bxOffset == mapped.size() && bound.status &&
                bound.status->values == status.values && bound.status->roles == status.roles,
            "status snapshot or offset did not survive decoding");
    const auto legacy = decodeNdiStatusPrefix(bx);
    require(legacy.bxOffset == 0 && !legacy.status, "legacy BX manufactured a status snapshot");

    // 附件表中的数值逐项独立枚举，避免编解码器共享一张有误的值表后仍能互相通过。
    constexpr std::array<unsigned, 7> limits{1, 1, 1, 2, 2, 2, 3};
    for (std::size_t i = 0; i < limits.size(); ++i) {
        auto value = seven;
        for (unsigned v = 0; v <= limits[i]; ++v) {
            value[i] = static_cast<std::uint8_t>(v);
            require(decodeNdiStatusPrefix(withBx(value)).status->values[i] == v,
                    "documented status value rejected");
        }
        value[i] = static_cast<std::uint8_t>(limits[i] + 1);
        rejects([&] {
            decodeNdiStatusPrefix(withBx(value));
        });
    }
    for (auto patch :
         {std::pair<unsigned, unsigned>{8, 'X'}, {9, 0}, {10, 1}, {12, 0}, {13, 7}, {14, 3}}) {
        auto malformed = mapped;
        malformed[patch.first] = static_cast<std::uint8_t>(patch.second);
        rejects([&] {
            decodeNdiStatusPrefix(withBx(malformed));
        });
    }
    rejects([&] {
        decodeNdiStatusPrefix(mapped);
    });
    rejects([&] {
        decodeNdiStatusPrefix(seven);
    });
    for (unsigned h = 0; h < 256; ++h)
        status.roles[static_cast<std::uint8_t>(h)] = NdiToolRole::Pfa;
    auto all = encodeNdiStatusPrefix(status);
    require(all[9] == 0 && all[10] == 1 &&
                decodeNdiStatusPrefix(withBx(all)).status->roles == status.roles,
            "full 8-bit handle space must not wrap the map count");
    require(ndiPayloadBytes(rt::MaxFrameBytes - all.size(), status) == rt::MaxFrameBytes,
            "inclusive frame size limit with status header");
    rejects([&] {
        ndiPayloadBytes(rt::MaxFrameBytes - all.size() + 1, status);
    });
}

// 为独立实现提供按十六进制交换的固定报文。测试可跨语言比较实际字节，覆盖字节序、长度和 CRC。
void echoGolden() {
    std::string line;
    while (std::getline(std::cin, line)) {
        try {
            bool bx = line.rfind("bx:", 0) == 0;
            if (bx)
                line = line.substr(3);
            require(line.size() % 2 == 0 && line.size() <= 32768, "hex size");
            rt::Bytes b;
            for (std::size_t i = 0; i < line.size(); i += 2) {
                std::size_t used = 0;
                auto v = std::stoul(line.substr(i, 2), &used, 16);
                require(used == 2, "hex syntax");
                b.push_back(std::uint8_t(v));
            }
            if (bx) {
                auto reply = rt::aurora::decodeBx(b);
                auto encoded = rt::aurora::encodeBx(reply);
                std::cout << "bx:" << hex(encoded.data(), encoded.size()) << '\n';
                continue;
            }
            require(b.size() >= 8, "short");
            rt::Datagram d;
            if (b[6] == 1) {
                auto p = rt::v2::decodeData(b.data(), b.size());
                rt::v2::Frame f;
                f.moduleId = p.moduleId;
                f.frameId = p.frameId;
                f.timestampUs = p.timestampUs;
                f.bytes.resize(p.frameLength);
                std::copy(p.payload.begin(), p.payload.end(),
                          f.bytes.begin() + p.fragmentIndex * rt::PayloadStep);
                d = rt::v2::encodeData(f, p.fragmentIndex, p.retransmission);
            } else if (b[6] == 2)
                d = rt::v2::encodeNack(rt::v2::decodeNack(b.data(), b.size()));
            else if (b[6] == 3)
                d = rt::v2::encodeStatus(rt::v2::decodeStatus(b.data(), b.size()));
            else
                throw rt::ProtocolError("type");
            std::cout << hex(d.bytes.data(), d.size) << '\n';
        } catch (const std::exception &) {
            std::cout << "ERROR\n";
        }
    }
}
} // 匿名命名空间结束

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--echo-golden") {
            echoGolden();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--emit-golden") {
            rt::v2::Frame f;
            f.moduleId = 1;
            f.frameId = 0xffffffff;
            f.timestampUs = 0x0102030405060708ull;
            f.bytes = rt::aurora::generateSample(2, 8);
            std::cout << "bx:" << hex(f.bytes.data(), f.bytes.size()) << '\n';
            auto d = rt::v2::encodeData(f, 0);
            std::cout << hex(d.bytes.data(), d.size) << '\n';
            rt::v2::Nack n;
            n.moduleId = 2;
            n.frameId = 5;
            n.indices = {0, 7, 1460};
            d = rt::v2::encodeNack(n);
            std::cout << hex(d.bytes.data(), d.size) << '\n';
            rt::v2::Status s;
            s.sequence = 0xffffffff;
            s.timestampUs = 99;
            s.payload = {0, 1, 255};
            d = rt::v2::encodeStatus(s);
            std::cout << hex(d.bytes.data(), d.size) << '\n';
            return 0;
        }
        ndiStatusLayout();
        for (auto size :
             {std::size_t(1), std::size_t(1436), std::size_t(1437), std::size_t(2097152)})
            for (auto module : {1, 2}) {
                rt::v2::Frame f;
                f.moduleId = std::uint8_t(module);
                f.frameId = 0xfedcba98;
                f.timestampUs = 0x0102030405060708ull;
                f.bytes.resize(size);
                for (std::size_t i = 0; i < size; ++i)
                    f.bytes[i] = std::uint8_t(i * 17);
                rt::Bytes assembled;
                for (unsigned i = 0; i < f.fragmentCount(); ++i) {
                    auto d = rt::v2::encodeData(f, std::uint16_t(i));
                    auto p = rt::v2::decodeData(d.bytes.data(), d.size);
                    require(d.size <= 1472 && p.moduleId == module && p.frameId == f.frameId &&
                                p.timestampUs == f.timestampUs,
                            "boundary fields");
                    assembled.insert(assembled.end(), p.payload.begin(), p.payload.end());
                    auto retry = rt::v2::encodeData(f, std::uint16_t(i), true);
                    auto r = rt::v2::decodeData(retry.bytes.data(), retry.size);
                    require(r.retransmission && r.payload == p.payload, "retry changes payload");
                }
                require(assembled == f.bytes, "boundary reassembly");
            }
        rt::v2::Frame f;
        f.bytes = {0x11};
        f.frameId = 0x78563412;
        f.timestampUs = 0x0807060504030201ull;
        auto d = rt::v2::encodeData(f, 0);
        const rt::Bytes prefix = {0x5a, 0xa5, 0x55, 0xaa, 37,   0, 1, 0, 1, 0, 0,
                                  0,    0x12, 0x34, 0x56, 0x78, 1, 0, 0, 0, 0, 0,
                                  1,    0,    1,    2,    3,    4, 5, 6, 7, 8, 0x11};
        require(std::equal(prefix.begin(), prefix.end(), d.bytes.begin()),
                "V2 independent expected field offsets");
        for (auto off : {0, 4, 6, 7, 8, 9, 10, 11, 16, 20, 22}) {
            auto bad = d;
            bad.bytes[off] = 0xff;
            crc(bad);
            rejects([&] {
                rt::v2::decodeData(bad.bytes.data(), bad.size);
            });
        }
        auto bad = d;
        bad.bytes[32] ^= 1;
        rejects([&] {
            rt::v2::decodeData(bad.bytes.data(), bad.size);
        });
        rejects([&] {
            rt::v2::decodeData(nullptr, 0);
        });
        rejects([&] {
            rt::v2::encodeData(f, 1);
        });
        f.bytes.clear();
        rejects([&] {
            rt::v2::encodeData(f, 0);
        });
        f.bytes.resize(2097153);
        rejects([&] {
            rt::v2::encodeData(f, 0);
        });
        // 构造只有一个缺片下标的最短 NACK，并检查下标起始偏移与整包长度，再扩充到容量边界。
        rt::v2::Nack n;
        n.moduleId = 2;
        n.frameId = 0x12345678;
        n.indices = {7};
        auto nack = rt::v2::encodeNack(n);
        require(nack.size == 26 && rt::readLe16(nack.bytes.data() + 20) == 7,
                "NACK single index erratum");
        auto nn = rt::v2::decodeNack(nack.bytes.data(), nack.size);
        require(nn.moduleId == 2 && nn.frameId == n.frameId && nn.indices == n.indices,
                "NACK roundtrip");
        rt::v2::validateIndices(nn, 8);
        rejects([&] {
            rt::v2::validateIndices(nn, 7);
        });
        n.indices.resize(724);
        for (unsigned i = 0; i < 724; ++i)
            n.indices[i] = std::uint16_t(i);
        auto max = rt::v2::encodeNack(n);
        require(max.size == 1472 &&
                    rt::v2::decodeNack(max.bytes.data(), max.size).indices == n.indices,
                "max NACK");
        n.indices.push_back(724);
        rejects([&] {
            rt::v2::encodeNack(n);
        });
        n.indices.clear();
        rejects([&] {
            rt::v2::encodeNack(n);
        });
        // 改写字段后重算 CRC，确保解码器是因字段非法而拒绝报文，确实覆盖 CRC 之后的校验路径。
        for (auto off : {7, 8, 9, 16, 18}) {
            auto b = nack;
            b.bytes[off] = 0xff;
            crc(b);
            rejects([&] {
                rt::v2::decodeNack(b.bytes.data(), b.size);
            });
        }
        rt::v2::Status s;
        s.sequence = 0xffffffff;
        s.timestampUs = 99;
        for (auto len : {0, 1444}) {
            s.payload.assign(len, 0x0d);
            auto p = rt::v2::encodeStatus(s);
            auto r = rt::v2::decodeStatus(p.bytes.data(), p.size);
            require(p.size == 28u + len && r.payload == s.payload && r.sequence == s.sequence &&
                        r.timestampUs == 99,
                    "status boundaries");
            for (auto off : {7, 8, 9}) {
                auto b = p;
                b.bytes[off] = 0xff;
                crc(b);
                rejects([&] {
                    rt::v2::decodeStatus(b.bytes.data(), b.size);
                });
            }
        }
        s.payload.resize(1445);
        rejects([&] {
            rt::v2::encodeStatus(s);
        });
        require(rt::newerId(0, 0xffffffff) && !rt::newerId(0xffffffff, 0) &&
                    !rt::newerId(0x80000000, 0),
                "half range ordering");
        rt::Frame legacy;
        legacy.logicId = 1;
        legacy.moduleMask = 1;
        legacy.bytes = {5, 6};
        auto old = rt::encodeData(legacy, 0);
        rejects([&] {
            rt::v2::decodeData(old.bytes.data(), old.size);
        });
        std::cout << "V2 protocol boundary/erratum/malformed/wrap/legacy checks passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
