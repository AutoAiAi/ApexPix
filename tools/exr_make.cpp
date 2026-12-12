// 生成测试用 EXR：NONE 与 ZIP 两种压缩，3 通道 HALF，带高动态范围高光
#include <windows.h>
#include <zlib.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static void Put32(std::vector<unsigned char>& v, unsigned x) {
    v.push_back((unsigned char)x);
    v.push_back((unsigned char)(x >> 8));
    v.push_back((unsigned char)(x >> 16));
    v.push_back((unsigned char)(x >> 24));
}
static void Put64(std::vector<unsigned char>& v, unsigned long long x) {
    Put32(v, (unsigned)(x & 0xFFFFFFFFull));
    Put32(v, (unsigned)(x >> 32));
}

static unsigned short FloatToHalf(float f) {
    unsigned x;
    memcpy(&x, &f, 4);
    unsigned sign = (x >> 16) & 0x8000;
    int exp = (int)((x >> 23) & 0xFF) - 127 + 15;
    unsigned mant = x & 0x7FFFFF;
    if (exp <= 0) return (unsigned short)sign;
    if (exp >= 31) return (unsigned short)(sign | 0x7C00);
    return (unsigned short)(sign | (exp << 10) | (mant >> 13));
}

static void AddAttr(std::vector<unsigned char>& h, const char* name, const char* type,
                    const std::vector<unsigned char>& val) {
    h.insert(h.end(), name, name + strlen(name) + 1);
    h.insert(h.end(), type, type + strlen(type) + 1);
    Put32(h, (unsigned)val.size());
    h.insert(h.end(), val.begin(), val.end());
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        wprintf(L"usage: exr_make <dir>\n");
        return 2;
    }
    std::wstring dir = argv[1];
    if (!dir.empty() && dir.back() != L'\\') dir += L'\\';

    const int W = 480, H = 320;

    // 生成三通道浮点图像：左侧暗、中间亮、右上角一个超亮光斑（HDR）
    std::vector<std::vector<float>> ch(3, std::vector<float>((size_t)W * H));
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            size_t o = (size_t)y * W + x;
            float u = (float)x / (W - 1), v = (float)y / (H - 1);
            float R = 0.05f + 0.5f * u;
            float G = 0.05f + 0.4f * v;
            float B = 0.25f + 0.2f * (1 - v);
            float dx = (x - W * 0.78f) / (W * 0.10f), dy = (y - H * 0.22f) / (H * 0.16f);
            float d = dx * dx + dy * dy;
            float glow = 12.0f * expf(-d * 1.6f);
            R += glow;
            G += glow * 0.82f;
            B += glow * 0.45f;
            ch[0][o] = R;
            ch[1][o] = G;
            ch[2][o] = B;
        }
    }

    auto write = [&](const wchar_t* file, int compression) {
        // 通道列表（按字母序：B G R）
        const char* names[3] = {"B", "G", "R"};
        int order[3] = {2, 1, 0};
        std::vector<unsigned char> chlist;
        for (int c = 0; c < 3; ++c) {
            chlist.insert(chlist.end(), names[c], names[c] + strlen(names[c]) + 1);
            Put32(chlist, 1);  // HALF
            chlist.push_back(0);
            chlist.push_back(0);
            chlist.push_back(0);
            chlist.push_back(0);
            Put32(chlist, 1);
            Put32(chlist, 1);
        }
        chlist.push_back(0);

        std::vector<unsigned char> hdr;
        hdr.push_back(0x76);
        hdr.push_back(0x2F);
        hdr.push_back(0x31);
        hdr.push_back(0x01);
        Put32(hdr, 2);
        AddAttr(hdr, "channels", "chlist", chlist);
        std::vector<unsigned char> comp;
        comp.push_back((unsigned char)compression);
        AddAttr(hdr, "compression", "compression", comp);
        std::vector<unsigned char> dw;
        Put32(dw, 0);
        Put32(dw, 0);
        Put32(dw, (unsigned)(W - 1));
        Put32(dw, (unsigned)(H - 1));
        AddAttr(hdr, "dataWindow", "box2i", dw);
        AddAttr(hdr, "displayWindow", "box2i", dw);
        std::vector<unsigned char> lo;
        lo.push_back(0);
        AddAttr(hdr, "lineOrder", "lineOrder", lo);
        float one = 1.0f, zero = 0.0f;
        std::vector<unsigned char> par;
        par.insert(par.end(), (unsigned char*)&one, (unsigned char*)&one + 4);
        AddAttr(hdr, "pixelAspectRatio", "float", par);
        std::vector<unsigned char> swc;
        swc.insert(swc.end(), (unsigned char*)&zero, (unsigned char*)&zero + 4);
        swc.insert(swc.end(), (unsigned char*)&zero, (unsigned char*)&zero + 4);
        AddAttr(hdr, "screenWindowCenter", "v2f", swc);
        std::vector<unsigned char> sww;
        sww.insert(sww.end(), (unsigned char*)&one, (unsigned char*)&one + 4);
        AddAttr(hdr, "screenWindowWidth", "float", sww);
        hdr.push_back(0);

        int lpb = (compression == 3) ? 16 : 1;
        int blocks = (H + lpb - 1) / lpb;

        std::vector<std::vector<unsigned char>> payload(blocks);
        for (int b = 0; b < blocks; ++b) {
            int y0 = b * lpb;
            int rows = (y0 + lpb <= H) ? lpb : (H - y0);
            std::vector<unsigned char> raw;
            raw.reserve((size_t)3 * rows * W * 2);
            for (int c = 0; c < 3; ++c) {
                for (int r = 0; r < rows; ++r) {
                    for (int x = 0; x < W; ++x) {
                        unsigned short hv = FloatToHalf(ch[order[c]][(size_t)(y0 + r) * W + x]);
                        raw.push_back((unsigned char)(hv & 0xFF));
                        raw.push_back((unsigned char)(hv >> 8));
                    }
                }
            }
            if (compression == 0) {
                payload[b] = raw;
            } else if (compression == 3) {
                // 重排（偶数字节 / 奇数字节）
                std::vector<unsigned char> t(raw.size());
                size_t half = (raw.size() + 1) / 2;
                size_t i1 = 0, i2 = half, k = 0;
                while (k < raw.size()) {
                    t[i1++] = raw[k++];
                    if (k < raw.size()) t[i2++] = raw[k++];
                }
                // 差分预测
                for (size_t i = t.size() - 1; i >= 1; --i) t[i] = (unsigned char)(t[i] - t[i - 1] + 128);
                uLongf bound = compressBound((uLong)t.size());
                std::vector<unsigned char> z(bound);
                compress2(z.data(), &bound, t.data(), (uLong)t.size(), 6);
                z.resize(bound);
                payload[b] = z;
            }
        }

        std::vector<unsigned char> f = hdr;
        size_t tableStart = f.size();
        for (int b = 0; b < blocks; ++b) Put64(f, 0);

        std::vector<unsigned long long> offs(blocks);
        for (int b = 0; b < blocks; ++b) {
            offs[b] = f.size();
            Put32(f, (unsigned)(b * lpb));
            Put32(f, (unsigned)payload[b].size());
            f.insert(f.end(), payload[b].begin(), payload[b].end());
        }
        for (int b = 0; b < blocks; ++b) {
            size_t at = tableStart + (size_t)b * 8;
            unsigned long long o = offs[b];
            for (int k = 0; k < 8; ++k) f[at + k] = (unsigned char)((o >> (8 * k)) & 0xFF);
        }

        FILE* fp = _wfopen(file, L"wb");
        if (fp) {
            fwrite(f.data(), 1, f.size(), fp);
            fclose(fp);
            wprintf(L"wrote %s (%d bytes)\n", file, (int)f.size());
        }
    };

    write((dir + L"sample_exr_none.exr").c_str(), 0);
    write((dir + L"sample_exr_zip.exr").c_str(), 3);
    return 0;
}
