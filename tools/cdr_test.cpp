// cdr_test.cpp —— CDR 渲染器的无界面自测：解码 → 保存 PNG → 读回统计
// 用法：cdr_test <file.cdr> <out.png> [maxDim] [pageIndex]
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <string>
#include <vector>

#include "cdr_renderer.h"

using namespace Gdiplus;

static int EncoderClsid(const WCHAR* mime, CLSID* out)
{
    UINT n = 0, sz = 0;
    GetImageEncodersSize(&n, &sz);
    if (!sz) return 0;
    std::vector<BYTE> buf(sz);
    ImageCodecInfo* info = (ImageCodecInfo*)buf.data();
    GetImageEncoders(n, sz, info);
    for (UINT i = 0; i < n; ++i)
        if (wcscmp(info[i].MimeType, mime) == 0) { *out = info[i].Clsid; return 1; }
    return 0;
}

static bool SavePng(const DIB32& d, const std::wstring& path)
{
    Bitmap bmp(d.w, d.h, PixelFormat32bppPARGB);
    Rect r(0, 0, d.w, d.h);
    BitmapData bd;
    if (bmp.LockBits(&r, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Ok) return false;
    for (int y = 0; y < d.h; ++y)
        memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride, d.bits.data() + (size_t)y * d.stride,
               (size_t)d.w * 4);
    bmp.UnlockBits(&bd);
    CLSID clsid;
    if (!EncoderClsid(L"image/png", &clsid)) return false;
    return bmp.Save(path.c_str(), &clsid, nullptr) == Ok;
}

int wmain(int argc, wchar_t** argv)
{
    // 崩溃时打印相对模块基址的偏移，便于 addr2line 定位
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* ep) -> LONG {
        HMODULE mod = GetModuleHandleW(nullptr);
        SIZE_T off = (SIZE_T)ep->ExceptionRecord->ExceptionAddress - (SIZE_T)mod;
        fprintf(stderr, "CRASH code=0x%08lX addr=%p baseOff=0x%llx\n",
                (unsigned long)ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress,
                (unsigned long long)off);
        fflush(stderr);
        return EXCEPTION_EXECUTE_HANDLER;
    });
    if (argc < 3) {
        wprintf(L"usage: cdr_test <file.cdr> <out.png> [maxDim] [page]\n");
        return 2;
    }
    int maxDim = argc > 3 ? _wtoi(argv[3]) : 1400;
    int page = argc > 4 ? _wtoi(argv[4]) : 0;

    GdiplusStartupInput si;
    ULONG_PTR token = 0;
    GdiplusStartup(&token, &si, nullptr);

    // page=-1：模拟应用真实流程 —— 同一进程内先渲染主视图页，再补每页缩略图
    //（解析缓存应让后续请求几乎免费）。
    if (page < 0) {
        DIB32 d0;
        int pages = 0;
        ULONGLONG t0 = GetTickCount64();
        bool ok = DecodeCdrFile(argv[1], d0, maxDim, 0, &pages);
        ULONGLONG ms = GetTickCount64() - t0;
        wprintf(L"MAIN pages=%d ok=%d %llums\n", pages, ok ? 1 : 0, ms);
        if (ok) SavePng(d0, argv[2]);
        for (int i = 0; i < pages; ++i) {
            DIB32 d;
            ULONGLONG ts = GetTickCount64();
            bool okt = DecodeCdrFile(argv[1], d, 240, i, &pages);
            wprintf(L"THUMB p%d ok=%d %dx%d %llums\n", i, okt ? 1 : 0, d.w, d.h,
                    GetTickCount64() - ts);
        }
        GdiplusShutdown(token);
        return ok ? 0 : 1;
    }

    DIB32 d;
    int pages = 0;
    ULONGLONG t0 = GetTickCount64();
    bool ok = DecodeCdrFile(argv[1], d, maxDim, page, &pages);
    ULONGLONG ms = GetTickCount64() - t0;

    if (!ok) {
        wprintf(L"FAIL pages=%d %llums\n", pages, ms);
        GdiplusShutdown(token);
        return 1;
    }
    // 统计非白像素与包围盒
    long long nonWhite = 0;
    int minX = d.w, minY = d.h, maxX = -1, maxY = -1;
    unsigned long long sumR = 0, sumG = 0, sumB = 0;
    for (int y = 0; y < d.h; ++y) {
        const BYTE* p = d.bits.data() + (size_t)y * d.stride;
        for (int x = 0; x < d.w; ++x) {
            const BYTE* q = p + (size_t)x * 4;
            if (q[0] < 250 || q[1] < 250 || q[2] < 250) {
                ++nonWhite;
                if (x < minX) minX = x;
                if (y < minY) minY = y;
                if (x > maxX) maxX = x;
                if (y > maxY) maxY = y;
            }
            sumB += q[0]; sumG += q[1]; sumR += q[2];
        }
    }
    long long total = (long long)d.w * d.h;
    bool saved = SavePng(d, argv[2]);
    wprintf(L"OK %dx%d pages=%d nonWhite=%lld (%.2f%%) bbox=(%d,%d)-(%d,%d) avgRGB=(%d,%d,%d) save=%d %llums\n",
            d.w, d.h, pages, nonWhite, 100.0 * nonWhite / (double)total, minX, minY, maxX, maxY,
            (int)(sumR / total), (int)(sumG / total), (int)(sumB / total), saved ? 1 : 0, ms);

    GdiplusShutdown(token);
    return 0;
}
