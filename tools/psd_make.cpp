// 生成测试用 PSD：raw / RLE / ZIP / ZIP+预测 / 16 位灰度
#include <windows.h>
#include <zlib.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static void Put16(std::vector<unsigned char>& v, unsigned x) {
    v.push_back((unsigned char)(x >> 8));
    v.push_back((unsigned char)(x & 0xFF));
}
static void Put32(std::vector<unsigned char>& v, unsigned x) {
    v.push_back((unsigned char)(x >> 24));
    v.push_back((unsigned char)(x >> 16));
    v.push_back((unsigned char)(x >> 8));
    v.push_back((unsigned char)x);
}

// 画一个便于肉眼校验的图案：渐变底 + 棋盘 + 圆形
static void MakeImage(int w, int h, int channels, std::vector<std::vector<unsigned char>>& planes) {
    planes.assign(channels, std::vector<unsigned char>((size_t)w * h, 0));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            double dx = x - w * 0.32, dy = y - h * 0.4;
            bool inCircle = dx * dx + dy * dy < (w * 0.16) * (w * 0.16);
            bool checker = (((x / 16) + (y / 16)) & 1) != 0;
            int R = (int)(255.0 * x / (w - 1));
            int G = (int)(255.0 * y / (h - 1));
            int B = checker ? 60 : 200;
            if (inCircle) {
                R = 250;
                G = 200;
                B = 40;
            }
            size_t o = (size_t)y * w + x;
            if (channels >= 3) {
                planes[0][o] = (unsigned char)R;
                planes[1][o] = (unsigned char)G;
                planes[2][o] = (unsigned char)B;
            } else {
                planes[0][o] = (unsigned char)((R + G + B) / 3);
            }
            if (channels == 4) {
                // 右侧 40% 半透明，用来验证 alpha
                planes[3][o] = (unsigned char)(x > w * 0.6 ? 96 : 255);
            }
        }
    }
}

static void PackRowBits(const std::vector<unsigned char>& row, std::vector<unsigned char>& out) {
    // 简化实现：全部按字面量输出（每段最多 128 字节）
    size_t i = 0;
    while (i < row.size()) {
        size_t n = row.size() - i;
        if (n > 128) n = 128;
        out.push_back((unsigned char)(n - 1));
        out.insert(out.end(), row.begin() + i, row.begin() + i + n);
        i += n;
    }
}

static bool WritePsd(const wchar_t* path, int w, int h, int channels, int depth, int mode, int comp) {
    std::vector<std::vector<unsigned char>> planes;
    MakeImage(w, h, channels, planes);

    std::vector<unsigned char> planar;
    planar.reserve((size_t)w * h * channels * (depth / 8));
    for (int c = 0; c < channels; ++c) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                unsigned v = planes[c][(size_t)y * w + x];
                if (depth == 16) {
                    Put16(planar, v * 257);
                } else {
                    planar.push_back((unsigned char)v);
                }
            }
        }
    }

    std::vector<unsigned char> body;
    Put16(body, (unsigned)comp);
    const size_t rowBytes = (size_t)w * (depth / 8);

    if (comp == 0) {
        body.insert(body.end(), planar.begin(), planar.end());
    } else if (comp == 1) {
        std::vector<std::vector<unsigned char>> rows;
        for (int c = 0; c < channels; ++c)
            for (int y = 0; y < h; ++y) {
                std::vector<unsigned char> r(planar.begin() + (size_t)c * h * rowBytes + (size_t)y * rowBytes,
                                            planar.begin() + (size_t)c * h * rowBytes + (size_t)(y + 1) * rowBytes);
                std::vector<unsigned char> packed;
                PackRowBits(r, packed);
                rows.push_back(packed);
            }
        for (auto& r : rows) Put16(body, (unsigned)r.size());
        for (auto& r : rows) body.insert(body.end(), r.begin(), r.end());
    } else {
        std::vector<unsigned char> src = planar;
        if (comp == 3) {
            for (int c = 0; c < channels; ++c)
                for (int y = 0; y < h; ++y) {
                    unsigned char* row = src.data() + (size_t)c * h * rowBytes + (size_t)y * rowBytes;
                    for (size_t x = rowBytes - 1; x > 0; --x) row[x] = (unsigned char)(row[x] - row[x - 1]);
                }
        }
        uLongf bound = compressBound((uLong)src.size());
        std::vector<unsigned char> z(bound);
        if (compress2(z.data(), &bound, src.data(), (uLong)src.size(), 6) != Z_OK) return false;
        z.resize(bound);
        body.insert(body.end(), z.begin(), z.end());
    }

    std::vector<unsigned char> f;
    f.push_back('8');
    f.push_back('B');
    f.push_back('P');
    f.push_back('S');
    Put16(f, 1);
    for (int i = 0; i < 6; ++i) f.push_back(0);
    Put16(f, (unsigned)channels);
    Put32(f, (unsigned)h);
    Put32(f, (unsigned)w);
    Put16(f, (unsigned)depth);
    Put16(f, (unsigned)mode);
    Put32(f, 0);  // 颜色模式数据
    Put32(f, 0);  // 图像资源
    Put32(f, 0);  // 图层与蒙版
    f.insert(f.end(), body.begin(), body.end());

    FILE* fp = _wfopen(path, L"wb");
    if (!fp) return false;
    fwrite(f.data(), 1, f.size(), fp);
    fclose(fp);
    wprintf(L"wrote %s (%d bytes)\n", path, (int)f.size());
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        wprintf(L"usage: psd_make <dir>\n");
        return 2;
    }
    std::wstring dir = argv[1];
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    WritePsd((dir + L"psd_raw.psd").c_str(), 320, 200, 3, 8, 3, 0);
    WritePsd((dir + L"psd_rgba_rle.psd").c_str(), 320, 200, 4, 8, 3, 1);
    WritePsd((dir + L"psd_zip.psd").c_str(), 320, 200, 3, 8, 3, 2);
    WritePsd((dir + L"psd_zip_pred.psd").c_str(), 320, 200, 3, 8, 3, 3);
    WritePsd((dir + L"psd_gray16.psd").c_str(), 256, 160, 1, 16, 1, 0);
    return 0;
}
