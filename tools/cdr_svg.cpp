// cdr_svg.cpp —— 用 librevenge 自带的 SVG 生成器把 CDR 解析结果输出为 SVG 文本。
// 只做一件事：CDR -> SVG（多页则多段），供后续交给自研 SVG 渲染器。
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include <librevenge/librevenge.h>
#include <librevenge-stream/librevenge-stream.h>
#include <libcdr/libcdr.h>

using namespace librevenge;

static bool ReadFileBytes(const wchar_t *path, std::vector<unsigned char> &out)
{
    FILE *f = _wfopen(path, L"rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return false; }
    out.resize((size_t)n);
    size_t rd = fread(out.data(), 1, out.size(), f);
    fclose(f);
    return rd == out.size();
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) { printf("usage: cdr_svg <file.cdr> <outprefix>\n"); return 2; }
    std::vector<unsigned char> bytes;
    if (!ReadFileBytes(argv[1], bytes)) { printf("read fail\n"); return 1; }
    printf("size=%zu\n", bytes.size());
    RVNGStringStream stream(bytes.data(), (unsigned)bytes.size());
    printf("isSupported=%d\n", (int)libcdr::CDRDocument::isSupported(&stream));
    stream.seek(0, RVNG_SEEK_SET);

    RVNGStringVector svgs;
    RVNGSVGDrawingGenerator painter(svgs, "");
    bool ok = libcdr::CDRDocument::parse(&stream, &painter);
    printf("parse=%d pages=%u\n", (int)ok, svgs.size());
    for (unsigned i = 0; i < svgs.size(); ++i) {
        wchar_t path[512];
        _snwprintf(path, 512, L"%s_%u.svg", argv[2], i);
        FILE *f = _wfopen(path, L"wb");
        if (!f) { printf("open fail %u\n", i); continue; }
        fwrite(svgs[i].cstr(), 1, svgs[i].size(), f);
        fclose(f);
        printf("page %u svg bytes=%u\n", i, (unsigned)svgs[i].size());
    }
    return ok ? 0 : 1;
}
