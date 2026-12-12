// EXR 头部探针：打印属性、压缩方式、块信息，用于排查解析问题
#include <windows.h>
#include <cstdio>
#include <string>
#include <vector>

static unsigned LE32(const unsigned char* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24);
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return 2;
    FILE* f = _wfopen(argv[1], L"rb");
    if (!f) { printf("open fail\n"); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<unsigned char> b((size_t)n);
    fread(b.data(), 1, b.size(), f);
    fclose(f);
    printf("size=%ld magic=%02x%02x%02x%02x\n", n, b[0], b[1], b[2], b[3]);
    printf("version=%u\n", LE32(b.data() + 4));

    size_t i = 8;
    while (i < b.size()) {
        std::string name;
        while (i < b.size() && b[i]) name.push_back((char)b[i++]);
        if (i >= b.size()) { printf("truncated name\n"); break; }
        ++i;
        if (name.empty()) { printf("-- header end at %zu\n", i); break; }
        std::string type;
        while (i < b.size() && b[i]) type.push_back((char)b[i++]);
        ++i;
        unsigned sz = LE32(b.data() + i);
        i += 4;
        printf("attr %-20s type=%-12s size=%u at %zu\n", name.c_str(), type.c_str(), sz, i);
        if (name == "compression") printf("   compression=%u\n", b[i]);
        if (name == "dataWindow")
            printf("   window=%d,%d - %d,%d\n", (int)LE32(b.data() + i), (int)LE32(b.data() + i + 4),
                   (int)LE32(b.data() + i + 8), (int)LE32(b.data() + i + 12));
        if (name == "channels") {
            size_t k = i, end = i + sz;
            while (k < end && b[k]) {
                std::string cn;
                while (k < end && b[k]) cn.push_back((char)b[k++]);
                ++k;
                if (k + 16 > end) break;
                printf("   channel %-6s type=%u\n", cn.c_str(), LE32(b.data() + k));
                k += 16;
            }
        }
        i += sz;
    }
    printf("first block offset=%llu\n",
           (unsigned long long)(b[i] | ((unsigned long long)b[i + 1] << 8) |
                                ((unsigned long long)b[i + 2] << 16) |
                                ((unsigned long long)b[i + 3] << 24)));
    return 0;
}
