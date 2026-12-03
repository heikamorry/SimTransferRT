#pragma once
#include "protocol/ProtocolTypes.h"

namespace rt {
inline std::uint8_t simulatedEpByte(std::size_t index) {
    return static_cast<std::uint8_t>(index * 17 + 3);
}

// A single four-byte word can be a legitimate voltage. Recognise the generator
// only for a sequence of matching words, never from a prefix alone.
inline bool isSimulatedEpPattern(const Bytes &bytes) {
    if (bytes.size() < 8)
        return false;
    for (std::size_t i = 0; i < bytes.size(); ++i)
        if (bytes[i] != simulatedEpByte(i))
            return false;
    return true;
}
} // namespace rt
