#include "psd_decoder.h"
#include "cmyk_profile.h"

#include <lcms2.h>
#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

struct Reader {
    const uint8_t* p = nullptr;
    size_t n = 0, i = 0;
    bool ok = true;

    bool Has(size_t k) const { return i + k <= n; }
    uint8_t U8() {
        if (!Has(1)) { ok = false; return 0; }
        return p[i++];
    }
    uint16_t U16() {
        if (!Has(2)) { ok = false; return 0; }
        uint16_t v = (uint16_t)((p[i] << 8) | p[i + 1]);
        i += 2;
        return v;
    }
    uint32_t U32() {
        if (!Has(4)) { ok = false; return 0; }
        uint32_t v = ((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) | ((uint32_t)p[i + 2] << 8) |
                     (uint32_t)p[i + 3];
        i += 4;
        return v;
    }
    uint64_t U64() {
        if (!Has(8)) { ok = false; return 0; }
        uint64_t hi = U32();
        uint64_t lo = U32();
        return (hi << 32) | lo;
    }
    void Skip(size_t k) {
        if (i + k > n) {
            i = n;
            ok = false;
            return;
        }
        i += k;
    }
};

// PackBits 单行解压
bool UnpackBits(const uint8_t* src, size_t slen, uint8_t* dst, size_t dlen) {
    size_t si = 0, di = 0;
    while (si < slen && di < dlen) {
        int8_t ctrl = (int8_t)src[si++];
        if (ctrl >= 0) {
            size_t cnt = (size_t)ctrl + 1;
            if (si + cnt > slen) cnt = slen - si;
            if (di + cnt > dlen) cnt = dlen - di;
            memcpy(dst + di, src + si, cnt);
            si += cnt;
            di += cnt;
        } else if (ctrl != -128) {
            size_t cnt = (size_t)(-ctrl) + 1;
            if (si >= slen) break;
            uint8_t v = src[si++];
            if (di + cnt > dlen) cnt = dlen - di;
            memset(dst + di, v, cnt);
            di += cnt;
        }
    }
    return di == dlen;
}

bool Inflate(const uint8_t* src, size_t slen, uint8_t* dst, size_t dlen) {
    uLongf outLen = (uLongf)dlen;
    int rc = uncompress(dst, &outLen, src, (uLong)slen);
    return rc == Z_OK && outLen == dlen;
}

inline uint8_t Clamp8(double v) {
    if (v <= 0) return 0;
    if (v >= 255) return 255;
    return (uint8_t)(v + 0.5);
}

// 简易面积平均缩小，仅在 maxDim 限制触发时使用
void Downscale(DIB32& d, int maxDim) {
    if (maxDim <= 0) return;
    int m = std::max(d.w, d.h);
    if (m <= maxDim) return;
    double s = (double)maxDim / m;
    int dw = std::max(1, (int)floor(d.w * s + 0.5));
    int dh = std::max(1, (int)floor(d.h * s + 0.5));
    DIB32 o;
    o.w = dw;
    o.h = dh;
    o.stride = dw * 4;
    o.bits.assign((size_t)o.stride * dh, 0);
    for (int y = 0; y < dh; ++y) {
        int sy0 = (int)((double)y * d.h / dh), sy1 = (int)((double)(y + 1) * d.h / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < dw; ++x) {
            int sx0 = (int)((double)x * d.w / dw), sx1 = (int)((double)(x + 1) * d.w / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned acc[4] = {0, 0, 0, 0};
            unsigned cnt = 0;
            for (int sy = sy0; sy < sy1 && sy < d.h; ++sy) {
                const uint8_t* p = d.bits.data() + (size_t)sy * d.stride;
                for (int sx = sx0; sx < sx1 && sx < d.w; ++sx) {
                    acc[0] += p[sx * 4 + 0];
                    acc[1] += p[sx * 4 + 1];
                    acc[2] += p[sx * 4 + 2];
                    acc[3] += p[sx * 4 + 3];
                    ++cnt;
                }
            }
            if (!cnt) cnt = 1;
            uint8_t* q = o.bits.data() + (size_t)y * o.stride + x * 4;
            q[0] = (uint8_t)(acc[0] / cnt);
            q[1] = (uint8_t)(acc[1] / cnt);
            q[2] = (uint8_t)(acc[2] / cnt);
            q[3] = (uint8_t)(acc[3] / cnt);
        }
    }
    d = std::move(o);
}

}  // namespace

bool DecodePsdFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();

    std::vector<BYTE> buf;
    if (!ReadWholeFile(path, buf)) return false;
    if (buf.size() < 64) return false;
    if (memcmp(buf.data(), "8BPS", 4) != 0) return false;

    Reader r;
    r.p = buf.data();
    r.n = buf.size();
    r.i = 4;

    uint16_t version = r.U16();
    r.Skip(6);  // reserved
    if (!r.ok) return false;
    if (version != 1 && version != 2) return false;

    int channels = (int)r.U16();
    uint32_t h = r.U32();
    uint32_t w = r.U32();
    uint16_t depth = r.U16();
    uint16_t mode = r.U16();
    if (channels <= 0 || channels > 64) return false;
    if (w == 0 || h == 0 || w > 30000 || h > 30000) return false;
    if (depth != 1 && depth != 8 && depth != 16 && depth != 32) return false;

    // 颜色模式数据（索引色的调色板在这里）
    uint32_t cmLen = r.U32();
    if (!r.ok) return false;
    size_t cmOff = r.i;
    std::vector<uint8_t> palette;
    if (mode == 2 && cmLen >= 768) palette.assign(buf.begin() + cmOff, buf.begin() + cmOff + 768);
    r.Skip(cmLen);

    // 图像资源：顺带取出内嵌 ICC 配置文件（0x040F），CMYK 图靠它才能还原成 Photoshop 那种颜色
    uint32_t resLen = r.U32();
    if (!r.ok) return false;
    size_t resOff = r.i;
    if ((size_t)resLen > r.n - r.i) resLen = (uint32_t)(r.n - r.i);
    std::vector<uint8_t> icc;
    {
        size_t i = resOff, end = resOff + (size_t)resLen;
        while (i + 12 <= end) {
            const uint8_t* s = r.p + i;
            if (memcmp(s, "8BIM", 4) != 0 && memcmp(s, "MeSa", 4) != 0 && memcmp(s, "AgHg", 4) != 0)
                break;
            uint16_t id = (uint16_t)((s[4] << 8) | s[5]);
            size_t nameLen = (size_t)s[6] + 1;
            if (nameLen & 1) ++nameLen;
            size_t p = i + 6 + nameLen;
            if (p + 4 > end) break;
            uint32_t sz = ((uint32_t)r.p[p] << 24) | ((uint32_t)r.p[p + 1] << 16) |
                          ((uint32_t)r.p[p + 2] << 8) | (uint32_t)r.p[p + 3];
            size_t dataOff = p + 4;
            if (dataOff + sz > end) sz = (uint32_t)(end - dataOff);
            if (id == 1039 && sz > 128 && icc.empty())
                icc.assign(r.p + dataOff, r.p + dataOff + sz);
            i = dataOff + sz;
            if (sz & 1) ++i;
        }
    }
    r.Skip(resLen);

    // 图层与蒙版
    if (version == 1) {
        uint32_t lmLen = r.U32();
        if (!r.ok) return false;
        r.Skip(lmLen);
    } else {
        uint64_t lmLen = r.U64();
        if (!r.ok) return false;
        r.Skip((size_t)lmLen);
    }
    if (!r.ok) return false;

    uint16_t comp = r.U16();
    if (!r.ok) return false;
    if (comp > 3) return false;

    const int bps = depth / 8;  // 1 / 2 / 4；depth==1 时按位处理
    const size_t rowBytes = (depth == 1) ? (((size_t)w + 7) / 8) : ((size_t)w * bps);
    const size_t planeBytes = rowBytes * h;
    const size_t totalBytes = planeBytes * (size_t)channels;
    if (totalBytes > 1024u * 1024u * 512u) return false;

    std::vector<uint8_t> raw(totalBytes, 0);

    if (comp == 0) {
        size_t avail = r.n - r.i;
        if (avail < totalBytes) return false;
        memcpy(raw.data(), r.p + r.i, totalBytes);
    } else if (comp == 1) {
        std::vector<uint32_t> counts((size_t)channels * h, 0);
        for (size_t k = 0; k < counts.size(); ++k) {
            counts[k] = (version == 2) ? r.U32() : (uint32_t)r.U16();
            if (!r.ok) return false;
        }
        size_t pos = r.i;
        for (int c = 0; c < channels; ++c) {
            for (uint32_t y = 0; y < h; ++y) {
                uint32_t cnt = counts[(size_t)c * h + y];
                if (pos + cnt > r.n) return false;
                uint8_t* dst = raw.data() + (size_t)c * planeBytes + (size_t)y * rowBytes;
                if (cnt == rowBytes && depth >= 8) {
                    // 部分写出器直接存原始行
                    memcpy(dst, r.p + pos, rowBytes);
                } else {
                    UnpackBits(r.p + pos, cnt, dst, rowBytes);
                }
                pos += cnt;
            }
        }
    } else {
        // ZIP（2）与带预测的 ZIP（3）
        size_t payload = r.n - r.i;
        bool done = false;
        if (Inflate(r.p + r.i, payload, raw.data(), totalBytes)) {
            done = true;
        } else if (version == 2) {
            // PSB：每个通道单独一段压缩流
            size_t pos = r.i;
            done = true;
            for (int c = 0; c < channels && done; ++c) {
                // PSB 的 ZIP 每通道前有长度表，这里尝试逐个通道顺序解压
                size_t remain = r.n - pos;
                if (!Inflate(r.p + pos, remain, raw.data() + (size_t)c * planeBytes, planeBytes))
                    done = false;
                pos = r.n;
            }
        }
        if (!done) return false;

        if (comp == 3) {
            // 预测编码：逐行做字节级累加还原
            for (int c = 0; c < channels; ++c) {
                for (uint32_t y = 0; y < h; ++y) {
                    uint8_t* row = raw.data() + (size_t)c * planeBytes + (size_t)y * rowBytes;
                    if (depth == 16) {
                        // 16 位预测：高低字节分别累加
                        for (size_t x = 2; x < rowBytes; x += 2) {
                            row[x] = (uint8_t)(row[x] + row[x - 2]);
                            if (x + 1 < rowBytes) row[x + 1] = (uint8_t)(row[x + 1] + row[x - 1]);
                        }
                    } else if (depth == 32) {
                        for (size_t x = 4; x < rowBytes; ++x) row[x] = (uint8_t)(row[x] + row[x - 4]);
                    } else {
                        for (size_t x = 1; x < rowBytes; ++x) row[x] = (uint8_t)(row[x] + row[x - 1]);
                    }
                }
            }
        }
    }

    // 取某个通道某个像素的 8 位采样值
    auto sample8 = [&](int c, uint32_t x, uint32_t y) -> int {
        const uint8_t* base = raw.data() + (size_t)c * planeBytes;
        if (depth == 1) {
            const uint8_t* row = base + (size_t)y * rowBytes;
            int bit = (int)((row[x >> 3] >> (7 - (x & 7))) & 1);
            return bit ? 255 : 0;
        }
        if (depth == 8) return base[(size_t)y * rowBytes + x];
        if (depth == 16) {
            const uint8_t* q = base + (size_t)y * rowBytes + (size_t)x * 2;
            return q[0];  // 高字节即可满足 8 位预览
        }
        // 32 位浮点
        const uint8_t* q = base + (size_t)y * rowBytes + (size_t)x * 4;
        uint32_t bits = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) |
                        (uint32_t)q[3];
        float f;
        memcpy(&f, &bits, 4);
        if (!(f > 0)) return 0;
        if (f > 1) f = 1;
        return (int)(f * 255.0f + 0.5f);
    };

    DIB32 d;
    d.w = (int)w;
    d.h = (int)h;
    d.stride = (int)w * 4;
    d.bits.assign((size_t)d.stride * h, 0);

    // CMYK：有内嵌 ICC 就交给 lcms2（和 Photoshop / Acrobat 同一套换算），
    // 没有 ICC 时用内嵌的 USWebCoatedSWOP 查找表兜底。
    cmsHTRANSFORM cmykTr = nullptr;
    bool noIcc = (_wgetenv(L"PSD_NO_ICC") != nullptr);  // 调试开关：强制走内嵌查找表
    if (mode == 4 && !icc.empty() && !noIcc) {
        cmsHPROFILE src = cmsOpenProfileFromMem(icc.data(), (cmsUInt32Number)icc.size());
        cmsHPROFILE dst = cmsCreate_sRGBProfile();
        if (src && dst && cmsGetColorSpace(src) == cmsSigCmykData) {
            cmykTr = cmsCreateTransform(src, TYPE_CMYK_8, dst, TYPE_RGB_8, INTENT_PERCEPTUAL,
                                        cmsFLAGS_BLACKPOINTCOMPENSATION);
        }
        if (src) cmsCloseProfile(src);
        if (dst) cmsCloseProfile(dst);
    }
    std::vector<uint8_t> cmykRgb;
    if (cmykTr) {
        cmykRgb.resize((size_t)w * h * 3);
        std::vector<uint8_t> in((size_t)w * 4), ob((size_t)w * 3);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                // PSD 的 CMYK 通道按反相存：存储 255 = 无油墨，取反才是油墨量
                in[x * 4 + 0] = (uint8_t)(255 - sample8(0, x, y));
                in[x * 4 + 1] = (uint8_t)(255 - sample8(channels > 1 ? 1 : 0, x, y));
                in[x * 4 + 2] = (uint8_t)(255 - sample8(channels > 2 ? 2 : 0, x, y));
                in[x * 4 + 3] = (uint8_t)(255 - sample8(channels > 3 ? 3 : 0, x, y));
            }
            cmsDoTransform(cmykTr, in.data(), ob.data(), w);
            memcpy(cmykRgb.data() + (size_t)y * w * 3, ob.data(), (size_t)w * 3);
        }
    }

    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = d.bits.data() + (size_t)y * d.stride;
        for (uint32_t x = 0; x < w; ++x) {
            int R = 0, G = 0, B = 0, A = 255;
            switch (mode) {
                case 3: {  // RGB
                    R = sample8(0, x, y);
                    G = sample8(channels > 1 ? 1 : 0, x, y);
                    B = sample8(channels > 2 ? 2 : 0, x, y);
                    if (channels >= 4) A = sample8(3, x, y);
                    break;
                }
                case 1: {  // 灰度
                    R = G = B = sample8(0, x, y);
                    if (channels >= 2) A = sample8(1, x, y);
                    break;
                }
                case 2: {  // 索引色
                    int idx = sample8(0, x, y);
                    if (palette.size() >= 768) {
                        R = palette[idx * 3 + 0];
                        G = palette[idx * 3 + 1];
                        B = palette[idx * 3 + 2];
                    } else {
                        R = G = B = idx;
                    }
                    break;
                }
                case 4: {  // CMYK
                    if (!cmykRgb.empty()) {
                        const uint8_t* p3 = cmykRgb.data() + ((size_t)y * w + x) * 3;
                        R = p3[0];
                        G = p3[1];
                        B = p3[2];
                    } else {
                        // 无 ICC：走内嵌 SWOP 表的插值换算（比单纯相乘更接近印刷色）
                        unsigned char rgb[3] = {0, 0, 0};
                        CmykProfileToRgb8((255 - sample8(0, x, y)) / 255.0,
                                          (255 - sample8(channels > 1 ? 1 : 0, x, y)) / 255.0,
                                          (255 - sample8(channels > 2 ? 2 : 0, x, y)) / 255.0,
                                          (255 - sample8(channels > 3 ? 3 : 0, x, y)) / 255.0, rgb);
                        R = rgb[0];
                        G = rgb[1];
                        B = rgb[2];
                    }
                    if (channels >= 5) A = sample8(4, x, y);
                    break;
                }
                case 9: {  // Lab（粗略转换，够预览）
                    double L = sample8(0, x, y) * 100.0 / 255.0;
                    double a = (double)sample8(1, x, y) - 128.0;
                    double bb = (double)sample8(2, x, y) - 128.0;
                    double fy = (L + 16) / 116.0;
                    double fx = fy + a / 500.0;
                    double fz = fy - bb / 200.0;
                    auto finv = [](double t) {
                        return (t > 6.0 / 29.0) ? t * t * t : 3 * (6.0 / 29.0) * (6.0 / 29.0) * (t - 4.0 / 29.0);
                    };
                    double X = 0.95047 * finv(fx), Y2 = 1.0 * finv(fy), Z = 1.08883 * finv(fz);
                    double rr = 3.2406 * X - 1.5372 * Y2 - 0.4986 * Z;
                    double gg = -0.9689 * X + 1.8758 * Y2 + 0.0415 * Z;
                    double b2 = 0.0557 * X - 0.2040 * Y2 + 1.0570 * Z;
                    auto srgb = [](double v) {
                        v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
                        return v * 255.0;
                    };
                    R = Clamp8(srgb(rr));
                    G = Clamp8(srgb(gg));
                    B = Clamp8(srgb(b2));
                    if (channels >= 4) A = sample8(3, x, y);
                    break;
                }
                default: {  // 位图与多通道：按灰度处理
                    R = G = B = sample8(0, x, y);
                    break;
                }
            }
            if (A < 0) A = 0;
            if (A > 255) A = 255;
            uint8_t* q = row + x * 4;
            q[0] = (uint8_t)((B * A + 127) / 255);  // 预乘 BGRA
            q[1] = (uint8_t)((G * A + 127) / 255);
            q[2] = (uint8_t)((R * A + 127) / 255);
            q[3] = (uint8_t)A;
        }
    }

    if (cmykTr) cmsDeleteTransform(cmykTr);
    Downscale(d, maxDim);
    out = std::move(d);
    return true;
}
