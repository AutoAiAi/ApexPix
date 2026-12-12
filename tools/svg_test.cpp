// 无界面验证：SVG 解码 → 保存 PNG（不启动 GUI）
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <string>
#include "image_doc.h"
#include "svg_renderer.h"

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
        wprintf(L"usage: svg_test <in.svg> <out.png> [maxDim]\n");
        return 2;
    }
    GdiplusStartupInput si;
    ULONG_PTR token = 0;
    GdiplusStartup(&token, &si, nullptr);

    int maxDim = argc > 3 ? _wtoi(argv[3]) : 0;
    int saved = 0;
    bool ok = false;
    {
        DIB32 d;
        ok = DecodeSvgFile(argv[1], d, maxDim);
        wprintf(L"decoded=%d size=%dx%d\n", ok ? 1 : 0, d.w, d.h);
        if (ok) {
            Bitmap bmp(d.w, d.h, d.stride, PixelFormat32bppPARGB, d.bits.data());
            if (bmp.GetLastStatus() != Ok) {
                wprintf(L"bitmap failed\n");
            } else {
                // 统计不透明像素数量与包围盒，确认真的画了东西
                int nonEmpty = 0, minX = d.w, minY = d.h, maxX = -1, maxY = -1;
                for (int y = 0; y < d.h; ++y) {
                    const BYTE* p = d.bits.data() + (size_t)y * d.stride;
                    for (int x = 0; x < d.w; ++x) {
                        if (p[x * 4 + 3] > 8) {
                            ++nonEmpty;
                            if (x < minX) minX = x;
                            if (x > maxX) maxX = x;
                            if (y < minY) minY = y;
                            if (y > maxY) maxY = y;
                        }
                    }
                }
                wprintf(L"nonEmpty=%d bbox=(%d,%d)-(%d,%d)\n", nonEmpty, minX, minY, maxX, maxY);

                CLSID png;
                if (GetEncoderClsid(L"image/png", &png) >= 0)
                    saved = bmp.Save(argv[2], &png, nullptr) == Ok;
                wprintf(L"saved=%d\n", saved);
            }
        }
    }

    GdiplusShutdown(token);
    return (ok && saved) ? 0 : 1;
}
