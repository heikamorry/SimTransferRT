#pragma once
#include "protocol/PacketCodec.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace rt::ep {
// Transport wrapper for one slice of a single-channel little-endian binary32 recording.
// Offsets 8/10/12 contain version, header size, sample rate. The last three fields are u64.
inline constexpr std::array<std::uint8_t, 8> ReplayMagic{'S', 'R', 'T', 'E', 'P', 'F', '3', '2'};
inline constexpr std::size_t ReplayHeaderBytes = 40;
inline constexpr std::uint32_t MaxSampleRateHz = 1000000;
// A continuous sampled stream has no declared end. firstSample still counts from zero.
inline constexpr std::uint64_t OpenEndedSamples = std::numeric_limits<std::uint64_t>::max();

enum class ChunkKind { Raw, Invalid, Timed };
struct ReplayChunk {
    std::uint64_t streamId = 0, totalSamples = 0, firstSample = 0;
    std::uint32_t sampleRateHz = 0;
    std::size_t sampleCount = 0;
    const std::uint8_t *payload = nullptr;
    bool isLast() const { return totalSamples != OpenEndedSamples && sampleCount == totalSamples - firstSample; }
};

inline std::uint64_t readReplayU64(const std::uint8_t *p) {
    return readLe32(p) | (std::uint64_t(readLe32(p + 4)) << 32);
}
inline void writeReplayU64(std::uint8_t *p, std::uint64_t value) {
    writeLe32(p, static_cast<std::uint32_t>(value));
    writeLe32(p + 4, static_cast<std::uint32_t>(value >> 32));
}

inline ChunkKind decodeReplayChunk(const Bytes &bytes, ReplayChunk &out) {
    out = {};
    if (bytes.size() < ReplayMagic.size() ||
        !std::equal(ReplayMagic.begin(), ReplayMagic.end(), bytes.begin()))
        return ChunkKind::Raw;
    if (bytes.size() <= ReplayHeaderBytes || bytes.size() > MaxFrameBytes ||
        (bytes.size() - ReplayHeaderBytes) % 4 || readLe16(bytes.data() + 8) != 1 ||
        readLe16(bytes.data() + 10) != ReplayHeaderBytes)
        return ChunkKind::Invalid;
    ReplayChunk chunk;
    chunk.sampleRateHz = readLe32(bytes.data() + 12);
    chunk.streamId = readReplayU64(bytes.data() + 16);
    chunk.totalSamples = readReplayU64(bytes.data() + 24);
    chunk.firstSample = readReplayU64(bytes.data() + 32);
    chunk.sampleCount = (bytes.size() - ReplayHeaderBytes) / 4;
    if (!chunk.sampleRateHz || chunk.sampleRateHz > MaxSampleRateHz || !chunk.streamId ||
        chunk.firstSample >= chunk.totalSamples || chunk.sampleCount > chunk.totalSamples - chunk.firstSample)
        return ChunkKind::Invalid;
    chunk.payload = bytes.data() + ReplayHeaderBytes;
    out = chunk;
    return ChunkKind::Timed;
}

inline Bytes makeReplayChunk(std::uint64_t streamId, std::uint32_t rate, std::uint64_t total,
                             std::uint64_t first, std::size_t count) {
    if (!streamId || !rate || rate > MaxSampleRateHz || !count ||
        count > (MaxFrameBytes - ReplayHeaderBytes) / 4 || first >= total || count > total - first)
        throw ProtocolError("Invalid timed EP replay chunk");
    Bytes bytes(ReplayHeaderBytes + count * 4);
    std::copy(ReplayMagic.begin(), ReplayMagic.end(), bytes.begin());
    writeLe16(bytes.data() + 8, 1);
    writeLe16(bytes.data() + 10, static_cast<std::uint16_t>(ReplayHeaderBytes));
    writeLe32(bytes.data() + 12, rate);
    writeReplayU64(bytes.data() + 16, streamId);
    writeReplayU64(bytes.data() + 24, total);
    writeReplayU64(bytes.data() + 32, first);
    return bytes;
}
} // namespace rt::ep
