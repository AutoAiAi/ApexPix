// 无界面验证：走完整分发链路 DecodeAnyFile，打印识别到的 Codec 与尺寸
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include "image_doc.h"

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return 2;
    Gdiplus::GdiplusStartupInput si;
    ULONG_PTR token = 0;
    Gdiplus::GdiplusStartup(&token, &si, nullptr);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    for (int i = 1; i < argc; ++i) {
        DIB32 d;
        Codec c = Codec::Unknown;
        bool ok = DecodeAnyFile(argv[i], d, 0, &c);
        const wchar_t* name = L"?";
        switch (c) {
            case Codec::Qoi: name = L"QOI"; break;
            case Codec::Emf: name = L"EMF"; break;
            case Codec::Wmf: name = L"WMF"; break;
            case Codec::Svg: name = L"SVG"; break;
            case Codec::Wic: name = L"WIC"; break;
            default: name = L"UNKNOWN"; break;
        }
        wprintf(L"%s -> codec=%s ok=%d %dx%d\n", argv[i], name, ok ? 1 : 0, d.w, d.h);
    }

    Gdiplus::GdiplusShutdown(token);
    return 0;
}
