#include "exif_reader.h"
#include "i18n.h"

#include <windows.h>
#include <wincodec.h>
#include <propvarutil.h>
#include <cwchar>
#include <cstdio>
#include <cmath>

namespace {

IWICImagingFactory* WicFactory() {
    static IWICImagingFactory* factory = nullptr;
    if (!factory) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory))))
            factory = nullptr;
    }
    return factory;
}

bool PropToWString(const PROPVARIANT& v, std::wstring& out) {
    out.clear();
    switch (v.vt) {
        case VT_LPWSTR:
            if (v.pwszVal) out = v.pwszVal;
            return !out.empty();
        case VT_BSTR:
            if (v.bstrVal) out = v.bstrVal;
            return !out.empty();
        case VT_LPSTR: {
            if (!v.pszVal) return false;
            int n = MultiByteToWideChar(CP_ACP, 0, v.pszVal, -1, nullptr, 0);
            if (n <= 1) return false;
            std::wstring w((size_t)n, L'\0');
            MultiByteToWideChar(CP_ACP, 0, v.pszVal, -1, &w[0], n);
            while (!w.empty() && w.back() == L'\0') w.pop_back();
            out = w;
            return !out.empty();
        }
        default:
            return false;
    }
}

bool PropToDouble(const PROPVARIANT& v, double& d) {
    switch (v.vt) {
        case VT_R8: d = v.dblVal; return true;
        case VT_R4: d = v.fltVal; return true;
        case VT_I1: d = v.cVal; return true;
        case VT_UI1: d = v.bVal; return true;
        case VT_I2: d = v.iVal; return true;
        case VT_UI2: d = v.uiVal; return true;
        case VT_I4: d = v.lVal; return true;
        case VT_UI4: d = v.ulVal; return true;
        case VT_I8: {
            // 有符号有理数（如曝光补偿）同样按 低32位分子 / 高32位分母 打包
            int lo = (int)(long)v.hVal.LowPart;
            int hi = (int)(long)v.hVal.HighPart;
            if (hi != 0) d = (double)lo / (double)hi;
            else d = (double)lo;
            return true;
        }
        case VT_UI8: {
            // WIC 把 EXIF 有理数打包成 UI8：低 32 位是分子，高 32 位是分母
            unsigned long lo = v.uhVal.LowPart;
            unsigned long hi = v.uhVal.HighPart;
            if (hi != 0) d = (double)lo / (double)hi;
            else d = (double)lo;
            return true;
        }
        case VT_INT: d = v.intVal; return true;
        case VT_UINT: d = v.uintVal; return true;
        case (VT_VECTOR | VT_UI4): {
            // 部分字段以「分子, 分母」数组返回
            if (v.caui.cElems >= 2 && v.caui.pElems[1] != 0)
                d = (double)v.caui.pElems[0] / (double)v.caui.pElems[1];
            else if (v.caui.cElems >= 1)
                d = (double)v.caui.pElems[0];
            else
                return false;
            return true;
        }
        default: return false;
    }
}

std::wstring Num(double d, int decimals) {
    wchar_t buf[64];
    if (decimals <= 0)
        swprintf(buf, 64, L"%.0f", d);
    else
        swprintf(buf, 64, L"%.*f", decimals, d);
    return buf;
}

std::wstring GetStr(IWICMetadataQueryReader* r, const wchar_t* name) {
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring s;
    if (SUCCEEDED(r->GetMetadataByName(name, &v))) {
        if (!PropToWString(v, s)) {
            double d = 0;
            if (PropToDouble(v, d)) s = Num(d, 0);
        }
    }
    PropVariantClear(&v);
    // 去掉首尾空白
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\0')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && s[i] == L' ') ++i;
    return s.substr(i);
}

bool GetNum(IWICMetadataQueryReader* r, const wchar_t* name, double& out) {
    PROPVARIANT v;
    PropVariantInit(&v);
    bool ok = false;
    if (SUCCEEDED(r->GetMetadataByName(name, &v))) ok = PropToDouble(v, out);
    PropVariantClear(&v);
    return ok;
}

}  // namespace

int ReadExifOrientation(const std::wstring& path) {
    IWICImagingFactory* f = WicFactory();
    if (!f) return 1;
    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, &dec)))
        return 1;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICMetadataQueryReader* r = nullptr;
    int out = 1;
    if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame &&
        SUCCEEDED(frame->GetMetadataQueryReader(&r)) && r) {
        double d = 0;
        if (GetNum(r, L"/app1/ifd/{ushort=274}", d) && d >= 1 && d <= 8)
            out = (int)d;
        else if (GetNum(r, L"/ifd/{ushort=274}", d) && d >= 1 && d <= 8)
            out = (int)d;
    }
    if (r) r->Release();
    if (frame) frame->Release();
    dec->Release();
    return out;
}

std::vector<ExifEntry> ReadExif(const std::wstring& path) {
    std::vector<ExifEntry> rows;
    IWICImagingFactory* f = WicFactory();
    if (!f) return rows;

    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, &dec)))
        return rows;

    IWICBitmapFrameDecode* frame = nullptr;
    IWICMetadataQueryReader* r = nullptr;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) {
        dec->Release();
        return rows;
    }
    if (FAILED(frame->GetMetadataQueryReader(&r)) || !r) {
        frame->Release();
        dec->Release();
        return rows;
    }

    auto add = [&](const wchar_t* label, const std::wstring& value) {
        if (value.empty()) return;
        rows.push_back({label, value});
    };

    // 相机
    std::wstring make = GetStr(r, L"/app1/ifd/{ushort=271}");
    std::wstring model = GetStr(r, L"/app1/ifd/{ushort=272}");
    std::wstring camera = make;
    if (!model.empty()) {
        if (camera.empty() || model.find(camera) != std::wstring::npos)
            camera = model;                              // 型号本身已含品牌
        else if (camera.find(model) != std::wstring::npos)
            ;                                            // 品牌里已含型号
        else
            camera += L" " + model;
    }
    add(Tr(L"相机"), camera);

    add(Tr(L"镜头"), GetStr(r, L"/app1/ifd/exif/{ushort=42036}"));

    double d = 0;
    if (GetNum(r, L"/app1/ifd/exif/{ushort=33437}", d) && d > 0)
        add(Tr(L"光圈"), L"f/" + Num(d, 1));

    if (GetNum(r, L"/app1/ifd/exif/{ushort=33434}", d) && d > 0) {
        std::wstring s;
        if (d >= 1.0)
            s = Num(d, 1) + Tr(L" 秒");
        else if (d > 0)
            s = L"1/" + Num(1.0 / d, 0) + Tr(L" 秒");
        add(Tr(L"快门"), s);
    }

    if (GetNum(r, L"/app1/ifd/exif/{ushort=34855}", d) && d > 0)
        add(L"ISO", L"ISO " + Num(d, 0));

    if (GetNum(r, L"/app1/ifd/exif/{ushort=37386}", d) && d > 0) {
        std::wstring s = Num(d, 1) + L" mm";
        double mm35 = 0;
        if (GetNum(r, L"/app1/ifd/exif/{ushort=41989}", mm35) && mm35 > 0)
            s += Tr(L"（等效 ") + Num(mm35, 0) + L" mm）";
        add(Tr(L"焦距"), s);
    }

    if (GetNum(r, L"/app1/ifd/exif/{ushort=37380}", d))
        add(Tr(L"曝光补偿"), (d > 0 ? L"+" : L"") + Num(d, 1) + L" EV");

    add(Tr(L"拍摄时间"), GetStr(r, L"/app1/ifd/exif/{ushort=36867}"));
    add(Tr(L"数字化时间"), GetStr(r, L"/app1/ifd/exif/{ushort=36868}"));
    add(Tr(L"修改时间"), GetStr(r, L"/app1/ifd/{ushort=306}"));
    add(Tr(L"作者"), GetStr(r, L"/app1/ifd/{ushort=315}"));
    add(Tr(L"版权"), GetStr(r, L"/app1/ifd/{ushort=33432}"));
    add(Tr(L"软件"), GetStr(r, L"/app1/ifd/{ushort=305}"));

    // GPS 经纬度
    {
        auto gpsCoord = [&](const wchar_t* refName, const wchar_t* valName) -> std::wstring {
            std::wstring ref = GetStr(r, refName);
            PROPVARIANT v;
            PropVariantInit(&v);
            std::wstring out;
            if (SUCCEEDED(r->GetMetadataByName(valName, &v))) {
                double vals[3] = {0, 0, 0};
                int n = 0;
                if (v.vt == (VT_VECTOR | VT_UI4)) {
                    for (UINT i = 0; i + 1 < v.caui.cElems && n < 3; i += 2, ++n) {
                        double num = v.caui.pElems[i], den = v.caui.pElems[i + 1];
                        vals[n] = den != 0 ? num / den : 0;
                    }
                } else if (v.vt == (VT_VECTOR | VT_UI2)) {
                    for (UINT i = 0; i + 1 < v.caui.cElems && n < 3; i += 2, ++n) {
                        double num = v.caui.pElems[i], den = v.caui.pElems[i + 1];
                        vals[n] = den != 0 ? num / den : 0;
                    }
                }
                if (n > 0) {
                    double deg = vals[0] + vals[1] / 60.0 + vals[2] / 3600.0;
                    if (!ref.empty()) out = Num(deg, 5) + L"° " + ref;
                }
            }
            PropVariantClear(&v);
            return out;
        };
        add(Tr(L"GPS 纬度"), gpsCoord(L"/app1/ifd/gps/{ushort=1}", L"/app1/ifd/gps/{ushort=2}"));
        add(Tr(L"GPS 经度"), gpsCoord(L"/app1/ifd/gps/{ushort=3}", L"/app1/ifd/gps/{ushort=4}"));
    }

    r->Release();
    frame->Release();
    dec->Release();
    return rows;
}