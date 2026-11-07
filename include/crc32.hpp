// Small table-based CRC32 (IEEE 802.3 polynomial), used to catch corrupted
// session frames before they ever reach sequence-number logic. Not
// cryptographic; it does not need to be, since the threat model here is a
// dropped or flipped bit on the wire, not an adversary.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace lfmatch {

class Crc32 {
public:
    static uint32_t compute(const uint8_t* data, size_t len) {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < len; ++i) {
            crc = table()[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        }
        return crc ^ 0xFFFFFFFFu;
    }

private:
    static const std::array<uint32_t, 256>& table() {
        static const std::array<uint32_t, 256> t = [] {
            std::array<uint32_t, 256> out{};
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k) {
                    c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                }
                out[i] = c;
            }
            return out;
        }();
        return t;
    }
};

}  // namespace lfmatch
