#include "image_ops.h"

#include <shlobj.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <cwctype>
#include <vector>

using namespace Gdiplus;

namespace {

int GetEncoderClsid(const WCHAR* mime, CLSID* clsid) {
    UINT num = 0, size = 0;
    GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;
    std::vector<BYTE> buf(size);
    auto* codecs = (ImageCodecInfo*)buf.data();
    GetImageEncoders(num, size, codecs);
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(codecs[i].MimeType, mime) == 0) {
            *clsid = codecs[i].Clsid;
            return (int)i;
        }
    }
    return -1;
}

std::wstring LowerExtOf(const std::wstring& p) {
    size_t dot = p.find_last_of(L'.');
    std::wstring e = dot == std::wstring::npos ? L"" : p.substr(dot + 1);
    for (auto& c : e) c = (wchar_t)towlower(c);
    return e;
}

}  // namespace

bool SaveImageAs(Bitmap* bmp, const std::wstring& path) {
    if (!bmp) return false;
    std::wstring ext = LowerExtOf(path);
    const WCHAR* mime = L"image/png";
    if (ext == L"jpg" || ext == L"jpeg" || ext == L"jpe") mime = L"image/jpeg";
    else if (ext == L"bmp") mime = L"image/bmp";
    else if (ext == L"gif") mime = L"image/gif";
    else if (ext == L"tif" || ext == L"tiff") mime = L"image/tiff";

    CLSID clsid;
    if (GetEncoderClsid(mime, &clsid) < 0) return false;

    EncoderParameters params;
    params.Count = 1;
    ULONG quality = 92;
    params.Parameter[0].Guid = EncoderQuality;
    params.Parameter[0].Type = EncoderParameterValueTypeLong;
    params.Parameter[0].NumberOfValues = 1;
    params.Parameter[0].Value = &quality;
    bool useParams = (mime == std::wstring(L"image/jpeg"));

    return bmp->Save(path.c_str(), &clsid, useParams ? &params : nullptr) == Ok;
}

Bitmap* RenderRotated(Bitmap* src, int rotation) {
    if (!src) return nullptr;
    rotation = ((rotation % 360) + 360) % 360;
    int w = (int)src->GetWidth();
    int h = (int)src->GetHeight();
    if (rotation == 0) {
        Bitmap* copy = new Bitmap(w, h, PixelFormat32bppPARGB);
        Graphics g(copy);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.DrawImage(src, 0, 0, w, h);
        return copy;
    }
    bool swap = (rotation == 90 || rotation == 270);
    int nw = swap ? h : w;
    int nh = swap ? w : h;
    Bitmap* dst = new Bitmap(nw, nh, PixelFormat32bppPARGB);
    {
        Graphics g(dst);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.TranslateTransform(nw / 2.0f, nh / 2.0f);
        g.RotateTransform((REAL)rotation);
        g.DrawImage(src, -w / 2.0f, -h / 2.0f, (REAL)w, (REAL)h);
    }
    return dst;
}

bool DeleteToRecycleBin(HWND owner, const std::wstring& path) {
    std::wstring p = path;
    p.push_back(L'\0');
    p.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = p.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&op) == 0;
}

void CopyTextToClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (h) {
        void* dst = GlobalLock(h);
        if (dst) {
            memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(h);
            if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
        }
    }
    CloseClipboard();
}

bool SetWallpaper(const std::wstring& path) {
    return SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, (void*)path.c_str(),
                                 SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

void RevealInExplorer(const std::wstring& path) {
    std::wstring args = L"/select,\"" + path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}
