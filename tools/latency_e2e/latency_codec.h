// latency_codec.h
//
// Shared binary timecode codec for end-to-end latency measurement.
//
// The source draws a 10x10 grid inside the 640x640 ROI:
//   - outer ring: sync markers (all black except top-left white)
//   - inner 8x8:  56-bit Unix-microsecond timestamp + 8-bit checksum
//
// Both source and analyzer include this header so the layout stays in sync.

#pragma once

#include <windows.h>

#include <cstdint>

namespace latency_codec {

constexpr int kGrid = 10;
constexpr int kCell = 64;   // 640 / 10
constexpr int kData = 8;
constexpr std::uint64_t kEpochFileTime = 116444736000000000ULL;  // 1970-01-01 in FILETIME
constexpr std::uint64_t kMicrosecondsMask = 0x00FFFFFFFFFFFFFFULL;  // 56 bits

inline std::uint64_t filetime_to_unix_us(const FILETIME& ft) {
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (u.QuadPart - kEpochFileTime) / 10ULL;
}

inline std::uint8_t checksum56(std::uint64_t v) {
    std::uint8_t sum = 0;
    for (int i = 0; i < 7; ++i) {
        sum ^= static_cast<std::uint8_t>((v >> (i * 8)) & 0xFF);
    }
    return sum;
}

inline void encode(std::uint64_t unix_us, bool bits[kData][kData]) {
    const std::uint64_t v = unix_us & kMicrosecondsMask;
    const std::uint8_t cs = checksum56(v);
    for (int r = 0; r < kData; ++r) {
        for (int c = 0; c < kData; ++c) {
            const int bit = r * kData + c;
            if (bit < 56) {
                bits[r][c] = ((v >> bit) & 1ULL) != 0;
            } else {
                bits[r][c] = ((cs >> (bit - 56)) & 1U) != 0;
            }
        }
    }
}

inline bool decode(const float* r_plane, int width, int height, std::uint64_t* out_unix_us) {
    if (!r_plane || width < kGrid * kCell || height < kGrid * kCell) return false;

    bool cells[kGrid][kGrid]{};
    for (int r = 0; r < kGrid; ++r) {
        for (int c = 0; c < kGrid; ++c) {
            float sum = 0.0f;
            int count = 0;
            for (int y = r * kCell; y < (r + 1) * kCell; ++y) {
                const float* row = r_plane + y * width;
                for (int x = c * kCell; x < (c + 1) * kCell; ++x) {
                    sum += row[x];
                    ++count;
                }
            }
            cells[r][c] = (sum / static_cast<float>(count)) > 0.5f;
        }
    }

    // Sync ring: outer cells black except top-left white.
    for (int r = 0; r < kGrid; ++r) {
        for (int c = 0; c < kGrid; ++c) {
            const bool is_outer = r == 0 || r == kGrid - 1 || c == 0 || c == kGrid - 1;
            if (!is_outer) continue;
            const bool expected = (r == 0 && c == 0);
            if (cells[r][c] != expected) return false;
        }
    }

    std::uint64_t v = 0;
    std::uint8_t cs = 0;
    for (int r = 0; r < kData; ++r) {
        for (int c = 0; c < kData; ++c) {
            const bool bit = cells[r + 1][c + 1];
            const int idx = r * kData + c;
            if (idx < 56) {
                if (bit) v |= (1ULL << idx);
            } else {
                if (bit) cs |= (1U << (idx - 56));
            }
        }
    }

    if (checksum56(v) != cs) return false;
    *out_unix_us = v;
    return true;
}

}  // namespace latency_codec
