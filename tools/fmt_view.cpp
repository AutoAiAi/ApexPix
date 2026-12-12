// 无界面验证：通用解码 → PNG（走 DecodeAnyFile 完整分发链路）
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <string>
#include "image_doc.h"
#include "pdf_renderer.h"

using namespace Gdiplus;

static int GetEncoderClsid(const WCHAR* format, CLSID* pClsid) {
    UINT num = 0, size = 0;
    GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;
    ImageCodecInfo* pInfo = (ImageCodecInfo*)malloc(size);
    if (!pInfo) return -1;
    GetImageEncoders(num, size, pInfo);
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(pInfo[i].MimeType, format) == 0) {
            *pClsid = pInfo[i].Clsid;
            free(pInfo);
            return (int)i;
        }
    }
    free(pInfo);
    return -1;
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        wprintf(L"usage: fmt_view <in> <out.png> [maxDim] [page] [thumb]\n");
        return 2;
    }
    GdiplusStartupInput si;
    ULONG_PTR token = 0;
    GdiplusStartup(&token, &si, nullptr);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int maxDim = argc > 3 ? _wtoi(argv[3]) : 0;
    int page = argc > 4 ? _wtoi(argv[4]) : 0;
    bool asThumb = argc > 5 && wcscmp(argv[5], L"thumb") == 0;
    if (argc > 5 && wcscmp(argv[5], L"info") == 0) {
        std::vector<PdfBookmark> bm;
        bool ok = LoadPdfOutlines(argv[1], bm);
        wprintf(L"outlines=%d ok=%d\n", (int)bm.size(), ok ? 1 : 0);
        for (size_t i = 0; i < bm.size() && i < 40; ++i)
            wprintf(L"  [%d] L%d p%d %ls\n", (int)i, bm[i].level, bm[i].page, bm[i].title.c_str());
        GdiplusShutdown(token);
        return 0;
    }
    int saved = 0;
    bool ok = false;
    {
        DIB32 d;
        Codec c = Codec::Unknown;
        int pc = 0;
        if (asThumb) {
            DIB32 probe;
            DecodeAnyFile(argv[1], probe, 48, &c, 0, &pc);
            ok = DecodePageThumb(argv[1], c, page, d, maxDim > 0 ? maxDim : 144);
        } else {
            ok = DecodeAnyFile(argv[1], d, maxDim, &c, page, &pc);
        }
        wprintf(L"codec=%d ok=%d %dx%d pages=%d page=%d\n", (int)c, ok ? 1 : 0, d.w, d.h, pc, page);
        if (ok) {
            // 平均亮度，确认不是全黑
            unsigned long long sum = 0;
            for (int y = 0; y < d.h; ++y) {
                const BYTE* p = d.bits.data() + (size_t)y * d.stride;
                for (int x = 0; x < d.w; ++x) sum += p[x * 4 + 2];
            }
            wprintf(L"meanR=%d\n", (int)(sum / ((unsigned long long)d.w * d.h)));

            Bitmap bmp(d.w, d.h, d.stride, PixelFormat32bppPARGB, d.bits.data());
            if (bmp.GetLastStatus() == Ok) {
                CLSID png;
                if (GetEncoderClsid(L"image/png", &png) >= 0)
                    saved = bmp.Save(argv[2], &png, nullptr) == Ok;
            }
        }
    }
    wprintf(L"saved=%d\n", saved);
    GdiplusShutdown(token);
    return (ok && saved) ? 0 : 1;
}
