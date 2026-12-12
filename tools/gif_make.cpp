// 生成一个小尺寸循环动画 GIF，用于验证动图播放
// 编译：g++ -std=c++17 -O2 gif_make.cpp -o gif_make.exe
#include <cstdio>
#include <cstdint>
#include <vector>
#include <string>

static std::vector<uint8_t> g_out;

static void put8(uint8_t v) { g_out.push_back(v); }
static void put16(uint16_t v) {
    g_out.push_back(v & 0xFF);
    g_out.push_back(v >> 8);
}
static void putStr(const char* s) {
    while (*s) g_out.push_back((uint8_t)*s++);
}

// LZW：每个像素前插一个 CLEAR，保证码宽恒定，实现简单且解码器兼容
struct BitWriter {
    std::vector<uint8_t> bytes;
    uint32_t acc = 0;
    int nbits = 0;
    void put(uint32_t code, int width) {
        acc |= (code & ((1u << width) - 1)) << nbits;
        nbits += width;
        while (nbits >= 8) {
            bytes.push_back((uint8_t)(acc & 0xFF));
            acc >>= 8;
            nbits -= 8;
        }
    }
    void flush() {
        if (nbits > 0) {
            bytes.push_back((uint8_t)(acc & 0xFF));
            acc = 0;
            nbits = 0;
        }
    }
};

static void writeImageBlock(int w, int h, int minCodeSize, const std::vector<uint8_t>& idx) {
    put8(0x2C);
    put16(0);
    put16(0);
    put16((uint16_t)w);
    put16((uint16_t)h);
    put8(0x00);  // 无局部色表，无交错

    put8((uint8_t)minCodeSize);
    BitWriter bw;
    int clear = 1 << minCodeSize;
    int eoi = clear + 1;
    int width = minCodeSize + 1;
    for (uint8_t p : idx) {
        bw.put(clear, width);
        bw.put(p, width);
    }
    bw.put(eoi, width);
    bw.flush();

    // 分包，每包最多 255 字节
    size_t i = 0;
    while (i < bw.bytes.size()) {
        size_t n = bw.bytes.size() - i;
        if (n > 255) n = 255;
        put8((uint8_t)n);
        for (size_t k = 0; k < n; ++k) put8(bw.bytes[i + k]);
        i += n;
    }
    put8(0x00);
}

int main(int argc, char** argv) {
    const char* out = argc > 1 ? argv[1] : "anim_sample.gif";
    int w = 240, h = 160;
    int frames = 12;

    putStr("GIF89a");
    put16((uint16_t)w);
    put16((uint16_t)h);
    put8(0xF1);  // 全局色表 4 色，彩色分辨率 2
    put8(0x00);  // 背景色索引
    put8(0x00);  // 像素宽高比
    // 4 色全局色表
    uint8_t pal[4][3] = {{12, 14, 20}, {79, 140, 255}, {240, 180, 60}, {232, 236, 244}};
    for (auto& c : pal) {
        put8(c[0]);
        put8(c[1]);
        put8(c[2]);
    }

    // 循环播放扩展
    put8(0x21);
    put8(0xFF);
    put8(0x0B);
    putStr("NETSCAPE2.0");
    put8(0x03);
    put8(0x01);
    put16(0);
    put8(0x00);

    for (int f = 0; f < frames; ++f) {
        // 图形控制扩展：无透明，延迟 6/100 秒
        put8(0x21);
        put8(0xF9);
        put8(0x04);
        put8(0x00);
        put16(6);
        put8(0x00);
        put8(0x00);

        std::vector<uint8_t> idx((size_t)w * h, 0);
        int bx = (int)((double)f / frames * (w - 44));
        int by = h / 2 - 22 + (int)(18 * (f % 4 == 0 || f % 4 == 2 ? 1 : -1) * 0.0);
        for (int y = by; y < by + 44; ++y)
            for (int x = bx; x < bx + 44; ++x)
                if (x >= 0 && x < w && y >= 0 && y < h) idx[(size_t)y * w + x] = 1;

        // 底部进度条
        int barY = h - 14;
        int barW = (int)((double)w * (f + 1) / frames);
        for (int y = barY; y < barY + 8; ++y)
            for (int x = 0; x < barW; ++x) idx[(size_t)y * w + x] = 2;

        // 边框
        for (int x = 0; x < w; ++x) {
            idx[x] = 3;
            idx[(size_t)(h - 1) * w + x] = 3;
        }
        for (int y = 0; y < h; ++y) {
            idx[(size_t)y * w] = 3;
            idx[(size_t)y * w + w - 1] = 3;
        }

        writeImageBlock(w, h, 2, idx);
    }
    put8(0x3B);

    FILE* fp = fopen(out, "wb");
    if (!fp) return 1;
    fwrite(g_out.data(), 1, g_out.size(), fp);
    fclose(fp);
    printf("%s  %d x %d  %zu bytes\n", out, w, h, g_out.size());
    return 0;
}