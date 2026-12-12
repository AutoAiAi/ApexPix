// pagedoc_test.cpp —— 自测 ImageDoc 的多页流程（Load -> pageCount / LoadPage 翻页 -> 像素确实变化）
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <string>
#include "image_doc.h"

using namespace Gdiplus;

static long long InkSum(Bitmap* b) {
    if (!b) return -1;
    Rect r(0, 0, b->GetWidth(), b->GetHeight());
    BitmapData bd;
    if (b->LockBits(&r, ImageLockModeRead, PixelFormat32bppPARGB, &bd) != Ok) return -1;
    long long s = 0;
    for (int y = 0; y < (int)b->GetHeight(); y += 3) {
        const BYTE* p = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
        for (int x = 0; x < (int)b->GetWidth(); x += 3) {
            const BYTE* q = p + (size_t)x * 4;
            s += (255 - q[2]) + (255 - q[1]) + (255 - q[0]);
        }
    }
    b->UnlockBits(&bd);
    return s;
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(65001);
    if (argc < 2) { wprintf(L"usage: pagedoc_test <pdf>\n"); return 2; }
    GdiplusStartupInput gsi;
    ULONG_PTR tok = 0;
    GdiplusStartup(&tok, &gsi, NULL);
    int rc = 1;
    {
        ImageDoc doc;
        bool ok = doc.Load(argv[1]);
        wprintf(L"load=%d codec=%d w=%d h=%d pages=%d page=%d ink=%lld\n", ok ? 1 : 0,
                (int)doc.codec, doc.w, doc.h, doc.pageCount, doc.pageIndex, InkSum(doc.bmp));
        if (ok && doc.pageCount > 1) {
            for (int i = 0; i < doc.pageCount; ++i) {
                bool sw = doc.LoadPage(i);
                wprintf(L"  -> page %d: switched=%d w=%d h=%d idx=%d ink=%lld\n", i, sw ? 1 : 0,
                        doc.w, doc.h, doc.pageIndex, InkSum(doc.bmp));
            }
            bool bad = doc.LoadPage(99);
            wprintf(L"  clamp: switched=%d idx=%d (expect 1 / %d)\n", bad ? 1 : 0, doc.pageIndex,
                    doc.pageCount - 1);
        }
        rc = 0;
    }
    GdiplusShutdown(tok);
    return rc;
}
