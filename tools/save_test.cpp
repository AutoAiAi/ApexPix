// 无界面验证：旋转渲染 + 裁剪 + 编码保存
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include "image_ops.h"

using namespace Gdiplus;

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        wprintf(L"usage: save_test <in> <out>\n");
        return 2;
    }
    GdiplusStartupInput si;
    ULONG_PTR token = 0;
    GdiplusStartup(&token, &si, nullptr);

    Bitmap src(argv[1]);
    if (src.GetLastStatus() != Ok) {
        wprintf(L"load failed\n");
        return 1;
    }
    Bitmap* rot = RenderRotated(&src, 90);
    if (!rot) return 1;
    int rw = (int)rot->GetWidth(), rh = (int)rot->GetHeight();
    int cw = rw / 2, ch = rh / 2;
    Bitmap* crop = rot->Clone((rw - cw) / 2, (rh - ch) / 2, cw, ch, PixelFormat32bppPARGB);
    bool ok = crop && SaveImageAs(crop, argv[2]);
    wprintf(L"src=%dx%d rotated=%dx%d crop=%dx%d saved=%d\n", (int)src.GetWidth(),
            (int)src.GetHeight(), rw, rh, cw, ch, ok ? 1 : 0);
    delete crop;
    delete rot;
    GdiplusShutdown(token);
    return ok ? 0 : 1;
}