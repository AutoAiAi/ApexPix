// ps_test.cpp —— 无界面自测：DecodePsFile -> PNG
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <string>
#include <vector>
#include "ps_renderer.h"

using namespace Gdiplus;

static int SavePng(Bitmap* bmp, const wchar_t* path) {
    CLSID clsid;
    UINT num = 0, size = 0;
    GetImageEncodersSize(&num, &size);
    if (!size) return 0;
    std::vector<BYTE> buf(size);
    ImageCodecInfo* info = (ImageCodecInfo*)buf.data();
    GetImageEncoders(num, size, info);
    bool found = false;
    for (UINT i = 0; i < num; ++i)
        if (wcscmp(info[i].MimeType, L"image/png") == 0) { clsid = info[i].Clsid; found = true; break; }
    if (!found) return 0;
    return bmp->Save(path, &clsid, NULL) == Ok ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(65001);
    if (argc < 2) { wprintf(L"usage: ps_test <eps> [out.png]\n"); return 2; }
    std::wstring in = argv[1], outPng = argc >= 3 ? argv[2] : L"";

    GdiplusStartupInput gsi;
    ULONG_PTR tok = 0;
    GdiplusStartup(&tok, &gsi, NULL);
    int rc = 1;
    {
        DIB32 d;
        bool ok = DecodePsFile(in, d, 1600);
        wprintf(L"ok=%d w=%d h=%d\n", ok ? 1 : 0, d.w, d.h);
        if (ok && d.w > 0) {
            long long nonWhite = 0, ink = 0;
            for (int y = 0; y < d.h; ++y) {
                const BYTE* p = d.bits.data() + (size_t)y * d.stride;
                for (int x = 0; x < d.w; ++x) {
                    const BYTE* q = p + (size_t)x * 4;
                    if (!(q[0] > 250 && q[1] > 250 && q[2] > 250)) ++nonWhite;
                    if (q[0] < 200 || q[1] < 200 || q[2] < 200) ++ink;
                }
            }
            wprintf(L"nonWhite=%lld ink=%lld\n", nonWhite, ink);
            if (!outPng.empty()) {
                Bitmap bmp(d.w, d.h, PixelFormat32bppPARGB);
                Rect lr(0, 0, d.w, d.h);
                BitmapData bd;
                if (bmp.LockBits(&lr, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) == Ok) {
                    for (int y = 0; y < d.h; ++y)
                        memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride,
                               d.bits.data() + (size_t)y * d.stride, (size_t)d.w * 4);
                    bmp.UnlockBits(&bd);
                    wprintf(L"saved=%d\n", SavePng(&bmp, outPng.c_str()));
                }
            }
            rc = 0;
        }
    }
    GdiplusShutdown(tok);
    return rc;
}
