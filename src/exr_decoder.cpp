#include "exr_decoder.h"

#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {

inline uint32_t LE32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t LE64(const uint8_t* p) {
    return (uint64_t)LE32(p) | ((uint64_t)LE32(p + 4) << 32);
}

float HalfToFloat(uint16_t h) {
    uint32_t sign = (h >> 15) & 1;
    uint32_t exp = (h >> 10) & 0x1F;
    uint32_t mant = h & 0x3FF;
    float v;
    if (exp == 0) {
        v = mant == 0 ? 0.0f : ldexpf((float)mant, -24);
    } else if (exp == 31) {
        v = mant == 0 ? INFINITY : NAN;
    } else {
        v = ldexpf((float)(mant | 0x400), (int)exp - 25);
    }
    return sign ? -v : v;
}

struct Channel {
    std::string name;
    int type = 1;  // 0=UINT 1=HALF 2=FLOAT
    int bytes = 2;
};

// EXR 的 RLE / ZIP 共用同一套预处理：先分两半重排，再做差分预测
void ReversePredictor(uint8_t* data, size_t n) {
    if (n < 2) return;
    uint8_t* t = data + 1;
    uint8_t* stop = data + n;
    int p = t[-1];
    while (t < stop) {
        int d = int(t[0]) + p - (128 + 256);
        p = d;
        t[0] = (uint8_t)d;
        ++t;
    }
}

void ReverseReorder(uint8_t* data, size_t n) {
    if (n < 2) return;
    std::vector<uint8_t> tmp(n);
    const uint8_t* t1 = data;
    const uint8_t* t2 = data + (n + 1) / 2;
    size_t i = 0;
    while (i < n) {
        tmp[i++] = *t1++;
        if (i < n) tmp[i++] = *t2++;
    }
    memcpy(data, tmp.data(), n);
}

bool RleDecode(const uint8_t* src, size_t sn, std::vector<uint8_t>& dst, size_t dn) {
    dst.assign(dn, 0);
    size_t si = 0, di = 0;
    while (si < sn && di < dn) {
        int8_t c = (int8_t)src[si++];
        if (c < 0) {
            size_t cnt = (size_t)(-c);
            if (si >= sn) return false;
            uint8_t v = src[si++];
            for (size_t k = 0; k < cnt && di < dn; ++k) dst[di++] = v;
        } else {
            size_t cnt = (size_t)c + 1;
            for (size_t k = 0; k < cnt && di < dn && si < sn; ++k) dst[di++] = src[si++];
        }
    }
    return di == dn;
}

inline uint8_t ToSRGB8(float v) {
    if (!(v > 0)) return 0;
    if (v > 1e6f) v = 1e6f;
    v = v / (1.0f + v);                       // Reinhard
    v = powf(v, 1.0f / 2.2f);
    if (v >= 1.0f) return 255;
    return (uint8_t)(v * 255.0f + 0.5f);
}

}  // namespace

bool DecodeExrFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();

    std::vector<BYTE> buf;
    if (!ReadWholeFile(path, buf)) return false;
    if (buf.size() < 64) return false;
    const uint8_t* p = buf.data();
    const size_t n = buf.size();
    if (!(p[0] == 0x76 && p[1] == 0x2F && p[2] == 0x31 && p[3] == 0x01)) return false;

    size_t i = 8;  // magic + version/flags

    std::vector<Channel> channels;
    int compression = -1;
    int xMin = 0, yMin = 0, xMax = 0, yMax = 0;
    bool haveWindow = false;

    // 遍历属性
    while (i < n) {
        size_t nameStart = i;
        while (i < n && p[i] != 0) ++i;
        if (i >= n) return false;
        std::string name((const char*)p + nameStart, i - nameStart);
        ++i;
        if (name.empty()) break;  // 头结束

        size_t typeStart = i;
        while (i < n && p[i] != 0) ++i;
        if (i >= n) return false;
        std::string type((const char*)p + typeStart, i - typeStart);
        ++i;
        if (i + 4 > n) return false;
        uint32_t size = LE32(p + i);
        i += 4;
        if (i + size > n) return false;
        const uint8_t* val = p + i;

        if (name == "channels") {
            size_t k = 0;
            while (k < size) {
                size_t ns = k;
                while (k < size && val[k] != 0) ++k;
                if (k >= size) break;
                std::string cn((const char*)val + ns, k - ns);
                ++k;
                if (cn.empty()) break;
                if (k + 16 > size) break;
                Channel ch;
                ch.name = cn;
                ch.type = (int)LE32(val + k);
                ch.bytes = ch.type == 1 ? 2 : 4;
                k += 16;  // type(4) + pLinear(1) + reserved(3) + xSampling(4) + ySampling(4)
                channels.push_back(ch);
            }
        } else if (name == "compression") {
            compression = size >= 1 ? val[0] : -1;
        } else if (name == "dataWindow") {
            if (size >= 16) {
                xMin = (int)LE32(val);
                yMin = (int)LE32(val + 4);
                xMax = (int)LE32(val + 8);
                yMax = (int)LE32(val + 12);
                haveWindow = true;
            }
        }
        i += size;
    }

    if (!haveWindow || channels.empty() || compression < 0) return false;
    if (compression > 3) return false;  // 只支持 NONE / RLE / ZIPS / ZIP

    const int w = xMax - xMin + 1;
    const int h = yMax - yMin + 1;
    if (w <= 0 || h <= 0 || w > 30000 || h > 30000) return false;
    if ((long long)w * h > 400000000LL) return false;

    const int linesPerBlock =
        (compression == 3) ? 16 : 1;  // ZIP 16 行一块，其余 1 行一块

    size_t blockCount = (size_t)((h + linesPerBlock - 1) / linesPerBlock);
    if (i + blockCount * 8 > n) return false;
    std::vector<uint64_t> offsets(blockCount);
    for (size_t k = 0; k < blockCount; ++k) offsets[k] = LE64(p + i + k * 8);
    i += blockCount * 8;

    int ciR = -1, ciG = -1, ciB = -1, ciA = -1, ciY = -1;
    for (size_t c = 0; c < channels.size(); ++c) {
        const std::string& nm = channels[c].name;
        if (nm == "R") ciR = (int)c;
        else if (nm == "G") ciG = (int)c;
        else if (nm == "B") ciB = (int)c;
        else if (nm == "A") ciA = (int)c;
        else if (nm == "Y") ciY = (int)c;
    }
    if (ciR < 0 && ciY >= 0) ciR = ciG = ciB = ciY;
    if (ciR < 0) ciR = 0;  // 兜底：单通道当成灰度
    if (ciG < 0) ciG = ciR;
    if (ciB < 0) ciB = ciR;

    DIB32 d;
    d.w = w;
    d.h = h;
    d.stride = w * 4;
    d.bits.assign((size_t)d.stride * h, 0);

    auto fetch = [&](const uint8_t* base, const Channel& ch, int x) -> float {
        if (ch.type == 1) {
            uint16_t hv = (uint16_t)(base[x * 2] | (base[x * 2 + 1] << 8));
            return HalfToFloat(hv);
        }
        if (ch.type == 0) {
            return (float)LE32(base + x * 4);
        }
        uint32_t bits = LE32(base + x * 4);
        float f;
        memcpy(&f, &bits, 4);
        return f;
    };

    std::vector<uint8_t> block;

    for (size_t bi = 0; bi < blockCount; ++bi) {
        size_t off = (size_t)offsets[bi];
        if (off + 8 > n) continue;
        int blockY = (int)LE32(p + off);
        uint32_t dataSize = LE32(p + off + 4);
        if (off + 8 + dataSize > n) continue;

        int rows = std::min(linesPerBlock, h - (blockY - yMin));
        if (rows <= 0) continue;

        // 该块解压后应有的字节数
        size_t rawSize = 0;
        for (auto& ch : channels) rawSize += (size_t)ch.bytes * w * rows;

        const uint8_t* src = p + off + 8;
        if (compression == 0) {
            if (dataSize < rawSize) continue;
            block.assign(src, src + rawSize);
        } else if (compression == 1) {
            if (!RleDecode(src, dataSize, block, rawSize)) continue;
            ReversePredictor(block.data(), rawSize);
            ReverseReorder(block.data(), rawSize);
        } else {
            block.assign(rawSize, 0);
            uLongf outLen = (uLongf)rawSize;
            if (uncompress(block.data(), &outLen, src, (uLong)dataSize) != Z_OK || outLen != rawSize)
                continue;
            ReversePredictor(block.data(), rawSize);
            ReverseReorder(block.data(), rawSize);
        }

        // 逐行输出
        const size_t rowBytesPerChannel = (size_t)w;
        size_t cursor = 0;
        std::vector<const uint8_t*> rowPtr(channels.size(), nullptr);
        for (int r = 0; r < rows; ++r) {
            for (size_t c = 0; c < channels.size(); ++c) {
                rowPtr[c] = block.data() + cursor;
                cursor += (size_t)channels[c].bytes * rowBytesPerChannel;
            }
            int y = blockY - yMin + r;
            if (y < 0 || y >= h) continue;
            uint8_t* dst = d.bits.data() + (size_t)y * d.stride;
            const uint8_t* pr = rowPtr[(size_t)ciR];
            const uint8_t* pg = rowPtr[(size_t)ciG];
            const uint8_t* pb = rowPtr[(size_t)ciB];
            const uint8_t* pa = ciA >= 0 ? rowPtr[(size_t)ciA] : nullptr;
            const Channel& chR = channels[(size_t)ciR];
            const Channel& chG = channels[(size_t)ciG];
            const Channel& chB = channels[(size_t)ciB];
            const Channel& chA = ciA >= 0 ? channels[(size_t)ciA] : chR;
            for (int x = 0; x < w; ++x) {
                uint8_t R = ToSRGB8(fetch(pr, chR, x));
                uint8_t G = ToSRGB8(fetch(pg, chG, x));
                uint8_t B = ToSRGB8(fetch(pb, chB, x));
                int A = 255;
                if (pa) {
                    float a = fetch(pa, chA, x);
                    if (a < 0) a = 0;
                    if (a > 1) a = 1;
                    A = (int)(a * 255.0f + 0.5f);
                }
                uint8_t* q = dst + (size_t)x * 4;
                q[0] = (uint8_t)((B * A + 127) / 255);
                q[1] = (uint8_t)((G * A + 127) / 255);
                q[2] = (uint8_t)((R * A + 127) / 255);
                q[3] = (uint8_t)A;
            }
        }
    }

    // 尺寸限制
    if (maxDim > 0 && std::max(w, h) > maxDim) {
        double s = (double)maxDim / std::max(w, h);
        int dw = std::max(1, (int)floor(w * s + 0.5));
        int dh = std::max(1, (int)floor(h * s + 0.5));
        DIB32 o;
        o.w = dw;
        o.h = dh;
        o.stride = dw * 4;
        o.bits.assign((size_t)o.stride * dh, 0);
        for (int y = 0; y < dh; ++y) {
            const uint8_t* sr = d.bits.data() + (size_t)((size_t)y * h / dh) * d.stride;
            uint8_t* dr = o.bits.data() + (size_t)y * o.stride;
            for (int x = 0; x < dw; ++x) {
                const uint8_t* sp = sr + (size_t)((size_t)x * w / dw) * 4;
                memcpy(dr + (size_t)x * 4, sp, 4);
            }
        }
        d = std::move(o);
    }

    out = std::move(d);
    return true;
}
