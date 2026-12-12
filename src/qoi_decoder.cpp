#include "qoi_decoder.h"

#include <cstring>

namespace {

constexpr uint8_t QOI_OP_RGB = 0xFE;
constexpr uint8_t QOI_OP_RGBA = 0xFF;
constexpr uint8_t QOI_OP_INDEX = 0x00;
constexpr uint8_t QOI_OP_DIFF = 0x40;
constexpr uint8_t QOI_OP_LUMA = 0x80;
constexpr uint8_t QOI_OP_RUN = 0xC0;

inline uint32_t BE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

}  // namespace

bool DecodeQoi(const uint8_t* data, size_t len, DIB32& out) {
    out = DIB32();
    if (!data || len < 14 + 8) return false;
    if (data[0] != 'q' || data[1] != 'o' || data[2] != 'i' || data[3] != 'f') return false;

    uint32_t w = BE32(data + 4);
    uint32_t h = BE32(data + 8);
    uint8_t channels = data[12];
    if (w == 0 || h == 0) return false;
    if (channels != 3 && channels != 4) return false;
    if (w > 32768 || h > 32768) return false;

    uint64_t total = uint64_t(w) * uint64_t(h);
    if (total > 200000000ull) return false;  // 2 亿像素硬上限

    out.w = int(w);
    out.h = int(h);
    out.stride = int(w) * 4;
    out.bits.resize(size_t(w) * h * 4);

    uint8_t seen[64][4] = {};
    uint8_t px[4] = {0, 0, 0, 255};

    size_t p = 14;
    uint64_t written = 0;
    bool ok = true;

    auto emit = [&]() -> bool {
        size_t off = size_t(written) * 4;
        if (off + 3 >= out.bits.size()) return false;
        // RGBA（直通 alpha）→ 预乘 BGRA
        out.bits[off + 0] = uint8_t(uint32_t(px[2]) * px[3] / 255u);
        out.bits[off + 1] = uint8_t(uint32_t(px[1]) * px[3] / 255u);
        out.bits[off + 2] = uint8_t(uint32_t(px[0]) * px[3] / 255u);
        out.bits[off + 3] = px[3];
        uint8_t idx = uint8_t((uint32_t(px[0]) * 3 + px[1] * 5 + px[2] * 7 + px[3] * 11) % 64);
        std::memcpy(seen[idx], px, 4);
        written++;
        return true;
    };

    while (written < total && ok) {
        if (p >= len) {
            ok = false;
            break;
        }
        uint8_t b1 = data[p++];

        if (b1 == QOI_OP_RGB) {
            if (p + 3 > len) {
                ok = false;
                break;
            }
            px[0] = data[p];
            px[1] = data[p + 1];
            px[2] = data[p + 2];
            p += 3;
            ok = emit();
        } else if (b1 == QOI_OP_RGBA) {
            if (p + 4 > len) {
                ok = false;
                break;
            }
            px[0] = data[p];
            px[1] = data[p + 1];
            px[2] = data[p + 2];
            px[3] = data[p + 3];
            p += 4;
            ok = emit();
        } else if ((b1 & 0xC0) == QOI_OP_INDEX) {
            std::memcpy(px, seen[b1 & 0x3F], 4);
            ok = emit();
        } else if ((b1 & 0xC0) == QOI_OP_DIFF) {
            px[0] = uint8_t(int(px[0]) + (((b1 >> 4) & 0x03) - 2));
            px[1] = uint8_t(int(px[1]) + (((b1 >> 2) & 0x03) - 2));
            px[2] = uint8_t(int(px[2]) + ((b1 & 0x03) - 2));
            ok = emit();
        } else if ((b1 & 0xC0) == QOI_OP_LUMA) {
            if (p + 1 > len) {
                ok = false;
                break;
            }
            uint8_t b2 = data[p++];
            int vg = (b1 & 0x3F) - 32;
            int vrdg = ((b2 >> 4) & 0x0F) - 8;
            int vbdg = (b2 & 0x0F) - 8;
            px[0] = uint8_t(int(px[0]) + vg + vrdg);
            px[1] = uint8_t(int(px[1]) + vg);
            px[2] = uint8_t(int(px[2]) + vg + vbdg);
            ok = emit();
        } else {  // QOI_OP_RUN
            int run = (b1 & 0x3F) + 1;
            for (int i = 0; i < run && written < total; ++i) ok = emit();
        }
    }

    if (!ok || written != total) {
        out = DIB32();
        return false;
    }
    return true;
}