// 生成一张 QOI 测试图（256x256 RGB 渐变），用于验证查看器解码
#include <cstdio>
#include <cstdint>
#include <vector>

static void Put32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}

int main(int argc, char** argv) {
    const char* out = argc > 1 ? argv[1] : "sample.qoi";
    int w = 256, h = 256;
    std::vector<uint8_t> d;
    d.push_back('q');
    d.push_back('o');
    d.push_back('i');
    d.push_back('f');
    Put32(d, uint32_t(w));
    Put32(d, uint32_t(h));
    d.push_back(3);  // RGB
    d.push_back(0);  // sRGB, linear alpha

    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            d.push_back(0xFE);                      // QOI_OP_RGB
            d.push_back(uint8_t(x * 255 / (w - 1)));   // R
            d.push_back(uint8_t(y * 255 / (h - 1)));   // G
            d.push_back(uint8_t((x + y) * 255 / (w + h - 2)));  // B
        }
    for (int i = 0; i < 7; ++i) d.push_back(0);
    d.push_back(1);

    FILE* f = fopen(out, "wb");
    if (!f) return 1;
    fwrite(d.data(), 1, d.size(), f);
    fclose(f);
    printf("wrote %s (%zu bytes)\n", out, d.size());
    return 0;
}