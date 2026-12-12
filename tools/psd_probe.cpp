// 无界面验证：解码 PSD 并存 PNG，用于和 PIL 参考图逐像素对比。
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <string>
#include "image_doc.h"
#include "psd_decoder.h"

#pragma comment(lib, "gdiplus.lib")

// 最小实现，避免链接整个 image_doc.cpp 解码链
bool ReadWholeFile(const std::wstring& path, std::vector<BYTE>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz)) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0, total = 0;
    while (total < out.size()) {
        if (!ReadFile(h, out.data() + total, (DWORD)(out.size() - total), &rd, nullptr) || rd == 0)
            break;
        total += rd;
    }
    CloseHandle(h);
    return total == out.size();
}

static int GetEncoderClsid(const WCHAR* format, CLSID* pClsid) {
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;
    auto* info = (Gdiplus::ImageCodecInfo*)malloc(size);
    if (!info) return -1;
    Gdiplus::GetImageEncoders(num, size, info);
    int found = -1;
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(info[i].MimeType, format) == 0) {
            *pClsid = info[i].Clsid;
            found = (int)i;
            break;
        }
    }
    free(info);
    return found;
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        wprintf(L"usage: psd_probe <in.psd> <out.png> [maxDim]\n");
        return 2;
    }
    int maxDim = (argc >= 4) ? _wtoi(argv[3]) : 0;

    Gdiplus::GdiplusStartupInput si;
    ULONG_PTR token = 0;
    Gdiplus::GdiplusStartup(&token, &si, nullptr);

    DIB32 d;
    bool ok = DecodePsdFile(argv[1], d, maxDim);
    wprintf(L"decode ok=%d %dx%d\n", ok ? 1 : 0, d.w, d.h);
    if (!ok) {
        Gdiplus::GdiplusShutdown(token);
        return 1;
    }

    // DIB32 是预乘 BGRA。用 GDI+ 32bppPARGB 直接构造位图（需非 const 指针）。
    Gdiplus::Bitmap bmp(d.w, d.h, d.stride, PixelFormat32bppPARGB, d.bits.data());
    CLSID pngClsid;
    GetEncoderClsid(L"image/png", &pngClsid);
    Gdiplus::Status st = bmp.Save(argv[2], &pngClsid, nullptr);
    wprintf(L"save status=%d\n", (int)st);

    Gdiplus::GdiplusShutdown(token);
    return st == Gdiplus::Ok ? 0 : 1;
}
