#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include "image_doc.h"
#include "svg_renderer.h"

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("start\n");
    Gdiplus::GdiplusStartupInput si;
    ULONG_PTR token = 0;
    Gdiplus::GdiplusStartup(&token, &si, nullptr);
    printf("gdiplus ok\n");
    DIB32 d;
    bool ok = DecodeSvgFile(argv[1], d, 0);
    printf("decode=%d %dx%d\n", ok ? 1 : 0, d.w, d.h);
    if (ok) {
        Gdiplus::Bitmap bmp(d.w, d.h, d.stride, PixelFormat32bppPARGB, d.bits.data());
        printf("bitmap status=%d\n", (int)bmp.GetLastStatus());
    }
    Gdiplus::GdiplusShutdown(token);
    printf("done\n");
    return 0;
}
