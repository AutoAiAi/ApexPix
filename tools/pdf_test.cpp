// pdf_test.cpp —— 无界面自测：DecodePdfFile -> PNG，并统计非白像素/取样点颜色
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <string>
#include <vector>
#include "pdf_renderer.h"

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
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(info[i].MimeType, L"image/png") == 0) { clsid = info[i].Clsid; found = true; break; }
    }
    if (!found) return 0;
    return bmp->Save(path, &clsid, NULL) == Ok ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(65001);
    if (argc < 2) { wprintf(L"usage: pdf_test <pdf> [out.png] [page]\n"); return 2; }
    std::wstring in = argv[1];
    std::wstring outPng = argc >= 3 ? argv[2] : L"";
    int page = argc >= 4 ? _wtoi(argv[3]) : 0;

    GdiplusStartupInput gsi;
    ULONG_PTR tok = 0;
    GdiplusStartup(&tok, &gsi, NULL);

    int rc = 1;
    {
        DIB32 d;
        ULONGLONG t0 = GetTickCount64();
        int pages = 0;
        bool ok = DecodePdfFile(in, d, 1800, page, &pages);
        ULONGLONG ms = GetTickCount64() - t0;
        wprintf(L"ok=%d w=%d h=%d ms=%llu pages=%d page=%d\n", ok ? 1 : 0, d.w, d.h,
                (unsigned long long)ms, pages, page);
        if (ok && d.w > 0 && d.h > 0) {
            long long nonWhite = 0, ink = 0;
            long long sumR = 0, sumG = 0, sumB = 0;
            for (int y = 0; y < d.h; ++y) {
                const BYTE* p = d.bits.data() + (size_t)y * d.stride;
                for (int x = 0; x < d.w; ++x) {
                    const BYTE* q = p + (size_t)x * 4;
                    int B = q[0], G = q[1], R = q[2];
                    sumR += R; sumG += G; sumB += B;
                    if (!(R > 250 && G > 250 && B > 250)) ++nonWhite;
                    if (R < 200 || G < 200 || B < 200) ++ink;
                }
            }
            long long n = (long long)d.w * d.h;
            wprintf(L"nonWhite=%lld (%.2f%%) ink=%lld meanR=%d meanG=%d meanB=%d\n",
                    nonWhite, 100.0 * nonWhite / n, ink, (int)(sumR / n), (int)(sumG / n), (int)(sumB / n));
            // 取样：标题带应该在顶部偏左为深蓝
            struct { int x, y; const wchar_t* tag; } probes[] = {
                { 400, 40,  L"top-band" },
                { 400, 900, L"bottom-white" },
                { 100, 460, L"yellow-box" },
                { 370, 470, L"green-circle" },
            };
            for (auto& pr : probes) {
                if (pr.x < d.w && pr.y < d.h) {
                    const BYTE* q = d.bits.data() + (size_t)pr.y * d.stride + (size_t)pr.x * 4;
                    wprintf(L"  (%s) @%d,%d = R%d G%d B%d\n", pr.tag, pr.x, pr.y, q[2], q[1], q[0]);
                }
            }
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
