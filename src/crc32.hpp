// CRC32 (поліном 0xEDB88320) — той самий, що в zip, PNG, GPT і в команді crc32 у Linux.
#pragma once
#include <stdint.h>
#include <stddef.h>

inline uint32_t crc32_update(uint32_t crc, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return crc;
}

inline uint32_t crc32(const void* data, size_t len) { return ~crc32_update(0xFFFFFFFF, data, len); }
