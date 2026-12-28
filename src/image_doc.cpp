#include "image_doc.h"
#include "i18n.h"

#include "qoi_decoder.h"
#include "svg_renderer.h"
#include "psd_decoder.h"
#include "embedded_preview.h"
#include "pdf_renderer.h"
#include "ps_renderer.h"
#include "exr_decoder.h"
#include "heic_decoder.h"
#include "dxf_renderer.h"
#include "dwg_plugin.h"
#include "cdr_renderer.h"
#include "cdr_preview.h"
#include "cdr_com.h"
#include "cdr_svg.h"

#include <wincodec.h>
#include <cwctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

// 本次解码的场景说明（给状态栏）：新版 CDR 只能出预览，或者用了同目录的高清替代文件
std::wstring g_sceneNote;

const std::wstring& SceneNote() { return g_sceneNote; }

// CorelDRAW 矢量出图的位图缓存：同一个 cdr 再打开时不用重画一遍（首次 6 秒左右）
bool LoadRawRaster(const std::wstring& p, DIB32& out) {
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return false;
    char magic[4] = {0};
    int w = 0, h = 0, stride = 0;
    bool ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, "RWA1", 4) == 0 &&
              fread(&w, 4, 1, f) == 1 && fread(&h, 4, 1, f) == 1 && fread(&stride, 4, 1, f) == 1 &&
              w > 0 && h > 0 && stride >= w * 4 && w < 20000 && h < 20000;
    if (ok) {
        out.w = w;
        out.h = h;
        out.stride = stride;
        out.bits.resize((size_t)stride * h);
        ok = fread(out.bits.data(), 1, out.bits.size(), f) == out.bits.size();
    }
    fclose(f);
    if (!ok) out = DIB32();
    return ok;
}

bool SaveRawRaster(const std::wstring& p, const DIB32& d) {
    if (d.w <= 0 || d.h <= 0) return false;
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite("RWA1", 1, 4, f) == 4 && fwrite(&d.w, 4, 1, f) == 1 &&
              fwrite(&d.h, 4, 1, f) == 1 && fwrite(&d.stride, 4, 1, f) == 1 &&
              fwrite(d.bits.data(), 1, d.bits.size(), f) == d.bits.size();
    fclose(f);
    return ok;
}

// 同目录同名的高清旁路：CorelDRAW 导出的 PDF/SVG/位图，能和 .cdr 同名放在一起
bool TrySidecarFile(const std::wstring& cdrPath, DIB32& out, int maxDim, std::wstring& used) {
    size_t slash = cdrPath.find_last_of(L"\\/");
    std::wstring dir = (slash == std::wstring::npos) ? L"" : cdrPath.substr(0, slash + 1);
    std::wstring file = (slash == std::wstring::npos) ? cdrPath : cdrPath.substr(slash + 1);
    size_t dot = file.find_last_of(L'.');
    std::wstring stem = (dot == std::wstring::npos) ? file : file.substr(0, dot);
    static const wchar_t* kExts[] = {L".pdf", L".svg", L".tif", L".tiff", L".png", L".jpg", L".jpeg"};
    for (const wchar_t* e : kExts) {
        std::wstring cand = dir + stem + e;
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        DIB32 tmp;
        if (DecodeAnyFile(cand, tmp, maxDim) && tmp.w > 0 && tmp.h > 0) {
            out = std::move(tmp);
            used = cand;
            return true;
        }
    }
    return false;
}

IWICImagingFactory* WicFactory() {
    static IWICImagingFactory* factory = nullptr;
    if (!factory) {
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        if (FAILED(hr)) factory = nullptr;
    }
    return factory;
}

std::wstring LowerExt(const std::wstring& p) {
    size_t dot = p.find_last_of(L'.');
    if (dot == std::wstring::npos) return L"";
    std::wstring e = p.substr(dot + 1);
    for (auto& c : e) c = (wchar_t)towlower(c);
    return e;
}

// 扩展名 → 显示名映射（覆盖「已支持 + 计划中」的格式，便于状态栏准确命名）
const std::wstring& NameForExt(const std::wstring& e) {
    struct Pair {
        const wchar_t* ext;
        const wchar_t* name;
    };
    static const Pair table[] = {
        {L"jpg", L"JPEG"},    {L"jpeg", L"JPEG"},   {L"jpe", L"JPEG"},    {L"jfif", L"JPEG"},
        {L"exif", L"JPEG"},   {L"png", L"PNG"},     {L"bmp", L"BMP"},     {L"dib", L"BMP"},
        {L"rle", L"BMP"},     {L"gif", L"GIF"},     {L"tif", L"TIFF"},    {L"tiff", L"TIFF"},
        {L"ico", L"ICO"},     {L"icon", L"ICO"},    {L"cur", L"CUR"},     {L"webp", L"WebP"},
        {L"avif", L"AVIF"},   {L"avifs", L"AVIF"},  {L"heic", L"HEIF"},   {L"heif", L"HEIF"},
        {L"hif", L"HEIF"},    {L"avci", L"HEIF"},   {L"heics", L"HEIF"},  {L"heifs", L"HEIF"},
        {L"avcs", L"HEIF"},   {L"dds", L"DDS"},     {L"wdp", L"JPEG XR"}, {L"jxr", L"JPEG XR"},
        {L"qoi", L"QOI"},     {L"emf", L"EMF"},     {L"wmf", L"WMF"},     {L"svg", L"SVG"},
        {L"ai", L"AI"},       {L"cdr", L"CDR"},     {L"dxf", L"DXF"},     {L"dwg", L"DWG"},     {L"eps", L"EPS"},
        {L"pdf", L"PDF"},     {L"psd", L"PSD"},     {L"psb", L"PSB"},     {L"exr", L"EXR"},
        {L"jxl", L"JPEG XL"}, {L"3fr", L"RAW"},     {L"ari", L"RAW"},     {L"arw", L"RAW"},
        {L"bay", L"RAW"},     {L"cap", L"RAW"},     {L"cr2", L"RAW"},     {L"cr3", L"RAW"},
        {L"crw", L"RAW"},     {L"dcs", L"RAW"},     {L"dcr", L"RAW"},     {L"drf", L"RAW"},
        {L"eip", L"RAW"},     {L"erf", L"RAW"},     {L"fff", L"RAW"},     {L"iiq", L"RAW"},
        {L"k25", L"RAW"},     {L"kdc", L"RAW"},     {L"mef", L"RAW"},     {L"mos", L"RAW"},
        {L"mrw", L"RAW"},     {L"nef", L"RAW"},     {L"nrw", L"RAW"},     {L"orf", L"RAW"},
        {L"ori", L"RAW"},     {L"pef", L"RAW"},     {L"ptx", L"RAW"},     {L"pxn", L"RAW"},
        {L"raf", L"RAW"},     {L"raw", L"RAW"},     {L"rw2", L"RAW"},     {L"rwl", L"RAW"},
        {L"sr2", L"RAW"},     {L"srf", L"RAW"},     {L"srw", L"RAW"},     {L"x3f", L"RAW"},
        {L"dng", L"RAW"},
    };
    static std::wstring fallback;
    for (auto& p : table)
        if (e == p.ext) {
            static std::wstring name = p.name;
            return name;
        }
    fallback = e;
    for (auto& c : fallback) c = (wchar_t)towupper(c);
    return fallback;
}

}  // namespace

bool ReadWholeFile(const std::wstring& path, std::vector<BYTE>& out) {
    out.clear();
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long n = ftell(f);
    if (n <= 0 || n > 512L * 1024 * 1024) {
        fclose(f);
        return false;
    }
    rewind(f);
    out.resize((size_t)n);
    size_t rd = fread(out.data(), 1, (size_t)n, f);
    fclose(f);
    return rd == (size_t)n;
}

Codec SniffCodec(const uint8_t* head, size_t len, const std::wstring& path) {
    if (head && len >= 4) {
        // 常见位图先按魔数认定为 WIC，避免文件头里的 SVG 元数据（如 PNG 的 C2PA
        // caBX 内容凭证中内嵌 OpenAI 图标 SVG）被误判成 SVG 而显示成水印图标
        static const uint8_t kPng[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        if (len >= 8 && memcmp(head, kPng, 8) == 0) return Codec::Wic;
        if (len >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) return Codec::Wic;
        if (len >= 6 && (memcmp(head, "GIF87a", 6) == 0 || memcmp(head, "GIF89a", 6) == 0))
            return Codec::Wic;
        if (head[0] == 'B' && head[1] == 'M') return Codec::Wic;
        if (len >= 4 && ((head[0] == 'I' && head[1] == 'I' && head[2] == 0x2A && head[3] == 0x00) ||
                         (head[0] == 'M' && head[1] == 'M' && head[2] == 0x00 && head[3] == 0x2A)))
            return Codec::Wic;
        if (len >= 12 && memcmp(head, "RIFF", 4) == 0 && memcmp(head + 8, "WEBP", 4) == 0)
            return Codec::Wic;
        if (head[0] == 'q' && head[1] == 'o' && head[2] == 'i' && head[3] == 'f') return Codec::Qoi;
        // EMF：ENHMETAHEADER.iType = 1 (LE)
        if (head[0] == 0x01 && head[1] == 0x00 && head[2] == 0x00 && head[3] == 0x00)
            return Codec::Emf;
        // Placeable WMF key 0x9AC6CDD7；非 placeable WMF 头 01 00 09 00
        if (head[0] == 0xD7 && head[1] == 0xCD && head[2] == 0xC6 && head[3] == 0x9A)
            return Codec::Wmf;
        if (head[0] == 0x01 && head[1] == 0x00 && head[2] == 0x09 && head[3] == 0x00)
            return Codec::Wmf;
        // PSD / PSB：文件签名 8BPS
        if (head[0] == '8' && head[1] == 'B' && head[2] == 'P' && head[3] == 'S') return Codec::Psd;
        // PDF：%PDF
        if (head[0] == '%' && head[1] == 'P' && head[2] == 'D' && head[3] == 'F') return Codec::Pdf;
        // EPS / AI（PostScript 家族）
        if (head[0] == '%' && head[1] == '!' && head[2] == 'P' && head[3] == 'S') return Codec::Preview;
        // CDR：RIFF....CDR（CDR2~CDR13 旧容器）
        if (len >= 12 && head[0] == 'R' && head[1] == 'I' && head[2] == 'F' && head[3] == 'F' &&
            head[8] == 'C' && head[9] == 'D' && head[10] == 'R')
            return Codec::Cdr;
        // CDR：ZIP 容器（X4 以后），内嵌 mimetype=application/x-vnd.corel...
        if (head[0] == 'P' && head[1] == 'K' && head[2] == 0x03 && head[3] == 0x04) {
            size_t scan = len < 512 ? len : 512;
            for (size_t i = 0; i + 12 <= scan; ++i) {
                if (memcmp(head + i, "x-vnd.corel", 11) == 0) return Codec::Cdr;
            }
        }
        // AutoCAD DWG：AC10xx（R10~R2018 文件头）
        if (len >= 6 && memcmp(head, "AC10", 4) == 0 && head[4] >= '0' && head[4] <= '9' &&
            head[5] >= '0' && head[5] <= '9')
            return Codec::Dwg;
        // OpenEXR：76 2F 31 01
        if (head[0] == 0x76 && head[1] == 0x2F && head[2] == 0x31 && head[3] == 0x01) return Codec::Exr;
        // HEIC / HEIF / AVIF：ISO BMFF，[4..7]="ftyp"，brand 在 [8..11]
        if (len >= 12 && memcmp(head + 4, "ftyp", 4) == 0) {
            const char* brand = (const char*)(head + 8);
            static const char* kHeifBrands[] = {"heic", "heix", "hevc", "heim", "heis", "hevm",
                                                "hevs", "mif1", "mif2", "msf1", "heif", "avif",
                                                "avis"};
            for (const char* b : kHeifBrands) {
                if (memcmp(brand, b, 4) == 0) return Codec::Heif;
            }
        }
    }
    // AI 也有以 PDF 兼容格式保存的，扩展名兜底
    std::wstring e0 = LowerExt(path);
    if (e0 == L"pdf") return Codec::Pdf;
    if (e0 == L"ai" || e0 == L"eps" || e0 == L"ps") return Codec::Preview;
    if (e0 == L"cdr") return Codec::Cdr;
    if (e0 == L"dxf") return Codec::Dxf;
    if (e0 == L"dwg") return Codec::Dwg;
    std::wstring e = LowerExt(path);
    if (e == L"emf") return Codec::Emf;
    if (e == L"wmf") return Codec::Wmf;

    // SVG：文本文件，前 1KB 里出现 <svg 即认定（兼容 BOM/XML 声明/注释在前的写法）
    if (head && len > 8) {
        size_t scan = len < 1024 ? len : 1024;
        for (size_t i = 0; i + 4 <= scan; ++i) {
            if (head[i] != '<') continue;
            if ((head[i + 1] == 's' || head[i + 1] == 'S') &&
                (head[i + 2] == 'v' || head[i + 2] == 'V') &&
                (head[i + 3] == 'g' || head[i + 3] == 'G')) {
                if (i + 4 >= scan) return Codec::Svg;
                char c = (char)head[i + 4];
                if (c == ' ' || c == '>' || c == '\t' || c == '\r' || c == '\n' || c == '/')
                    return Codec::Svg;
            }
        }
    }
    if (e == L"svg") return Codec::Svg;
    return Codec::Wic;
}

bool DecodeQoiFile(const std::wstring& path, DIB32& out) {
    std::vector<BYTE> buf;
    if (!ReadWholeFile(path, buf)) return false;
    return DecodeQoi(buf.data(), buf.size(), out);
}

bool DecodeMetafile(const std::wstring& path, DIB32& out, bool isWmf, int maxDim) {
    out = DIB32();

    int w = 0, h = 0;
    if (!isWmf) {
        // EMF：rclFrame 单位 0.01mm，换算 96dpi 像素
        HENHMETAFILE hemf = GetEnhMetaFileW(path.c_str());
        if (!hemf) return false;
        ENHMETAHEADER eh{};
        UINT got = GetEnhMetaFileHeader(hemf, sizeof(eh), &eh);
        DeleteEnhMetaFile(hemf);
        if (got < sizeof(eh)) return false;
        w = MulDiv(eh.rclFrame.right - eh.rclFrame.left, 96, 2540);
        h = MulDiv(eh.rclFrame.bottom - eh.rclFrame.top, 96, 2540);
    } else {
        // Placeable WMF：自读 22 字节头拿 twips 与 inch
        FILE* f = _wfopen(path.c_str(), L"rb");
        if (!f) return false;
        uint8_t ph[22] = {};
        size_t n = fread(ph, 1, sizeof(ph), f);
        fclose(f);
        if (n == sizeof(ph) && ph[0] == 0xD7 && ph[1] == 0xCD && ph[2] == 0xC6 && ph[3] == 0x9A) {
            int16_t left = 0, top = 0, right = 0, bottom = 0;
            uint16_t inch = 0;
            std::memcpy(&left, ph + 6, 2);
            std::memcpy(&top, ph + 8, 2);
            std::memcpy(&right, ph + 10, 2);
            std::memcpy(&bottom, ph + 12, 2);
            std::memcpy(&inch, ph + 14, 2);
            if (inch == 0) inch = 1440;
            w = MulDiv((int)right - (int)left, 96, (int)inch);
            h = MulDiv((int)bottom - (int)top, 96, (int)inch);
        }
    }

    if (w <= 0 || h <= 0) {
        w = 800;
        h = 600;
    }

    int cap = maxDim > 0 ? maxDim : 4096;
    double scale = (double)cap / (double)(w > h ? w : h);
    if (scale > 1.0) scale = 1.0;
    w = (int)(w * scale + 0.5);
    h = (int)(h * scale + 0.5);
    if (w < 8) w = 8;
    if (h < 8) h = 8;

    Gdiplus::Metafile mf(path.c_str());
    if (mf.GetLastStatus() != Gdiplus::Ok) return false;

    Gdiplus::Bitmap bmp(w, h, PixelFormat32bppPARGB);
    {
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.Clear(Gdiplus::Color(255, 255, 255, 255));  // 矢量默认白底
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.DrawImage(&mf, Gdiplus::RectF(0, 0, (Gdiplus::REAL)w, (Gdiplus::REAL)h));
    }

    out.w = w;
    out.h = h;
    out.stride = w * 4;
    out.bits.resize((size_t)w * h * 4);
    Gdiplus::Rect lock(0, 0, w, h);
    Gdiplus::BitmapData bd;
    if (bmp.LockBits(&lock, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &bd) != Gdiplus::Ok)
        return false;
    for (int y = 0; y < h; ++y) {
        const BYTE* src = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
        std::memcpy(out.bits.data() + (size_t)y * out.stride, src, (size_t)w * 4);
    }
    bmp.UnlockBits(&bd);
    return true;
}

bool DecodeWicFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();
    IWICImagingFactory* factory = WicFactory();
    if (!factory) return false;

    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr) || !decoder) return false;

    bool ok = false;
    bool isGif = false;
    {
        GUID fmt{};
        if (SUCCEEDED(decoder->GetContainerFormat(&fmt)))
            isGif = IsEqualGUID(fmt, GUID_ContainerFormatGif);
    }
    IWICBitmapFrameDecode* frame = nullptr;
    if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
        UINT srcW = 0, srcH = 0;
        if (SUCCEEDED(frame->GetSize(&srcW, &srcH)) && srcW > 0 && srcH > 0) {
            IWICBitmapSource* source = frame;
            source->AddRef();

            double scale = 1.0;
            if (maxDim > 0) {
                double s = (double)maxDim / (double)(srcW > srcH ? srcW : srcH);
                if (s < 1.0) scale = s;
            } else {
                double pixels = (double)srcW * (double)srcH;
                if (pixels > 64000000.0) scale = std::sqrt(64000000.0 / pixels);
            }

            IWICBitmapScaler* scaler = nullptr;
            if (scale < 1.0 && SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler) {
                UINT nw = (UINT)(srcW * scale + 0.5);
                UINT nh = (UINT)(srcH * scale + 0.5);
                if (nw < 1) nw = 1;
                if (nh < 1) nh = 1;
                if (SUCCEEDED(scaler->Initialize(source, nw, nh, WICBitmapInterpolationModeFant))) {
                    source->Release();
                    source = scaler;
                    scaler = nullptr;
                }
            }
            if (scaler) scaler->Release();

            IWICFormatConverter* converter = nullptr;
            if (SUCCEEDED(factory->CreateFormatConverter(&converter)) && converter) {
                hr = converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                           nullptr, 0.0, WICBitmapPaletteTypeCustom);
                if (SUCCEEDED(hr)) {
                    UINT cw = 0, ch = 0;
                    if (SUCCEEDED(converter->GetSize(&cw, &ch)) && cw > 0 && ch > 0) {
                        UINT stride = cw * 4;
                        out.w = (int)cw;
                        out.h = (int)ch;
                        out.stride = (int)stride;
                        out.bits.resize((size_t)stride * ch);
                        if (SUCCEEDED(converter->CopyPixels(nullptr, stride, (UINT)out.bits.size(),
                                                            out.bits.data()))) {
                            ok = true;
                        }
                    }
                }
                converter->Release();
            }
            source->Release();
        }
        frame->Release();
    }
    decoder->Release();
    // 静态（单帧）GIF：透明区域按白色显示
    if (ok && isGif) DibCompositeOverWhite(out);
    return ok;
}

bool DecodeWicCmykFile(const std::wstring& path, std::vector<uint8_t>& cmyk, int& w, int& h) {
    cmyk.clear();
    w = h = 0;
    IWICImagingFactory* factory = WicFactory();
    if (!factory) return false;

    IWICBitmapDecoder* decoder = nullptr;
    if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, &decoder)) ||
        !decoder)
        return false;

    bool ok = false;
    IWICBitmapFrameDecode* frame = nullptr;
    if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
        WICPixelFormatGUID fmt = {};
        UINT cw = 0, ch = 0;
        if (SUCCEEDED(frame->GetPixelFormat(&fmt)) && SUCCEEDED(frame->GetSize(&cw, &ch)) &&
            cw > 0 && ch > 0) {
            // 原生 4 分量（Cmyk32）
            cmyk.resize((size_t)cw * ch * 4);
            if (IsEqualGUID(fmt, GUID_WICPixelFormat32bppCMYK)) {
                if (SUCCEEDED(frame->CopyPixels(nullptr, cw * 4, (UINT)cmyk.size(), cmyk.data()))) {
                    w = (int)cw;
                    h = (int)ch;
                    ok = true;
                }
            } else {
                // 解出来不是 CMYK（例如解码器已转 RGB），交给调用方走别的路
                cmyk.clear();
            }
        }
        frame->Release();
    }
    decoder->Release();
    return ok;
}

std::wstring DetectFormatName(const std::wstring& path) {
    std::vector<BYTE> head;
    head.resize(32);
    FILE* f = _wfopen(path.c_str(), L"rb");
    size_t n = 0;
    if (f) {
        n = fread(head.data(), 1, head.size(), f);
        fclose(f);
    }
    if (n >= 4) {
        if (head[0] == 'q' && head[1] == 'o' && head[2] == 'i' && head[3] == 'f') return L"QOI";
        if (head[0] == 0x01 && head[1] == 0x00 && head[2] == 0x00 && head[3] == 0x00) return L"EMF";
        if ((head[0] == 0xD7 && head[1] == 0xCD && head[2] == 0xC6 && head[3] == 0x9A) ||
            (head[0] == 0x01 && head[1] == 0x00 && head[2] == 0x09 && head[3] == 0x00))
            return L"WMF";
        if (head[0] == 0x25 && head[1] == 0x50 && head[2] == 0x44 && head[3] == 0x46) return L"PDF";
        if (head[0] == 0x38 && head[1] == 0x42 && head[2] == 0x50 && head[3] == 0x53) return L"PSD/PSB";
        if (head[0] == 0x49 && head[1] == 0x49 && head[2] == 0x2A && head[3] == 0x00) return L"TIFF";
        if (head[0] == 0x4D && head[1] == 0x4D && head[2] == 0x00 && head[3] == 0x2A) return L"TIFF";
        if (head[0] == 'R' && head[1] == 'I' && head[2] == 'F' && head[3] == 'F' && n >= 12 &&
            head[8] == 'C' && head[9] == 'D' && head[10] == 'R')
            return L"CorelDRAW";
        if (head[0] == 'P' && head[1] == 'K' && head[2] == 0x03 && head[3] == 0x04) return L"CorelDRAW";
        if (head[0] == 'A' && head[1] == 'C' && head[2] == '1' && head[3] == '0') return L"DWG";
    }
    return NameForExt(LowerExt(path));
}

// 判断位图是否有可见内容（非全白/全透明）。用于校验 CorelDRAW 矢量导出结果，
// 避免某些稿件 PDF 解析结果整页空白时把原本可用解析结果覆盖掉。
static bool DihHasInk(const DIB32& d)
{
    if (d.w <= 0 || d.h <= 0 || d.bits.empty() || d.stride <= 0) return false;
    int stepX = d.w > 400 ? d.w / 200 : 1;
    int stepY = d.h > 400 ? d.h / 200 : 1;
    long long total = 0, ink = 0, accent = 0;
    int r0 = -1, g0 = 0, b0 = 0;
    for (int y = 0; y < d.h; y += stepY) {
        const BYTE* row = d.bits.data() + (size_t)y * (size_t)d.stride;
        for (int x = 0; x < d.w; x += stepX) {
            ++total;
            const BYTE* q = row + (size_t)x * 4;
            if (q[3] > 8 && (q[0] < 245 || q[1] < 245 || q[2] < 245)) {
                ++ink;
                if (r0 < 0) { r0 = q[2]; g0 = q[1]; b0 = q[0]; }
                else if (abs((int)q[2] - r0) + abs((int)q[1] - g0) + abs((int)q[0] - b0) > 30) ++accent;
            }
        }
    }
    if (total <= 0) return false;
    if (ink < std::max<long long>(4, total / 2000)) return false;
    // 整页几乎都是同一种纯色（只画出背景、文字/图形全丢）也视为无效
    if (ink > total * 97 / 100 && accent < std::max<long long>(12, total / 500)) return false;
    return true;
}

// 读取/渲染 CorelDRAW 矢量 PDF 的指定页面；tiles>1 时把宽页按水平等分切成虚拟页
static bool ServeCdrVectorPage(const CdrVector& vec, int pageIndex, int maxDim, DIB32& out,
                               int* pageCount)
{
    if (vec.tiles < 0 || pageIndex < 0 || pageIndex >= vec.pages) return false;
    const int kDim = (maxDim > 0 && maxDim < 2000) ? maxDim : 2000;
    int pdfPage = pageIndex;
    double x0 = vec.l, y0 = vec.b, x1 = vec.r, y1 = vec.t;
    if (vec.tiles > 1) {
        if (pageIndex >= vec.tiles || vec.pageW <= 1 || vec.pageH <= 1) return false;
        pdfPage = 0;
        double sliceW = vec.pageW / (double)vec.tiles;
        x0 = pageIndex * sliceW;
        x1 = (pageIndex + 1) * sliceW;
        y0 = 0;
        y1 = vec.pageH;
    }
    std::wstring key = vec.pdfPath + L".p" + std::to_wstring(pageIndex) + L"." +
                       std::to_wstring(kDim) + L".raw";
    DIB32 vimg;
    if (LoadRawRaster(key, vimg)) {
        if (DihHasInk(vimg)) {
            out = std::move(vimg);
            if (pageCount) *pageCount = vec.pages;
            g_sceneNote = Tr(L"CorelDRAW 矢量出图");
            return true;
        }
        DeleteFileW(key.c_str());
    }
    int vpc = 0;
    PdfSetPageBoxOverride(x0, y0, x1, y1);
    if (DecodePdfFile(vec.pdfPath, vimg, kDim, pdfPage, &vpc) && DihHasInk(vimg)) {
        PdfClearPageBoxOverride();
        SaveRawRaster(key, vimg);
        out = std::move(vimg);
        if (pageCount) *pageCount = (vec.tiles > 1) ? vec.pages : (vpc > 0 ? vpc : vec.pages);
        g_sceneNote = Tr(L"CorelDRAW 矢量出图");
        return true;
    }
    PdfClearPageBoxOverride();
    return false;
}

bool DecodeAnyFile(const std::wstring& path, DIB32& out, int maxDim, Codec* codecOut,
                   int pageIndex, int* pageCount) {
    g_sceneNote.clear();
    if (pageCount) *pageCount = 0;
    std::vector<BYTE> head;
    head.resize(1024);
    size_t n = 0;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (f) {
        n = fread(head.data(), 1, head.size(), f);
        fclose(f);
    }
    Codec c = SniffCodec(head.data(), n, path);
    if (codecOut) *codecOut = c;

    switch (c) {
        case Codec::Qoi:
            return DecodeQoiFile(path, out);
        case Codec::Emf:
            return DecodeMetafile(path, out, false, maxDim);
        case Codec::Wmf:
            return DecodeMetafile(path, out, true, maxDim);
        case Codec::Svg:
            return DecodeSvgFile(path, out, maxDim);
        case Codec::Psd:
            return DecodePsdFile(path, out, maxDim);
        case Codec::Pdf: {
            // 先按页面渲染（矢量 + 文本 + 图像），失败再退回内嵌位图
            int pc = 0;
            if (DecodePdfFile(path, out, maxDim, pageIndex, &pc)) {
                if (pageCount) *pageCount = pc;
                return true;
            }
            return DecodeEmbeddedPreview(path, out, maxDim);
        }
        case Codec::Preview: {
            // EPS / 老式 AI：先按 PostScript 解释，失败再退回内嵌位图
            if (DecodePsFile(path, out, maxDim)) return true;
            return DecodeEmbeddedPreview(path, out, maxDim);
        }
        case Codec::Cdr: {
            // 列表缩略图这类小尺寸请求先走「取 CorelDRAW 自带的页面预览图」，几十毫秒；
            // 主图则用内置 libcdr 做完整矢量渲染，失败再往下补救。
            if (maxDim > 0 && maxDim <= 320 && DecodeCdrFastPreview(path, out, maxDim)) return true;

            // 出过 CorelDRAW 矢量图的文件，缓存命中就直接用，连 libcdr 都不必解析
            // （矢量稿在 1600 线上会略软，这里给到 2000 线；同一文件的结果存盘复用）
            auto serveVector = [&](const CdrVector& vec) -> bool {
                return ServeCdrVectorPage(vec, pageIndex, maxDim, out, pageCount);
            };

            if (CdrComAvailable()) {
                CdrVector cached;
                if (CdrFindCachedVector(path, cached) && serveVector(cached)) return true;
            }

            // 内置矢量解析（cdr_renderer.cpp）优先：同一份 libcdr 解析结果直接画，
            // 文本能按文本框宽度折行、字号按 pt 还原，版面最接近 CorelDRAW。
            // 走 SVG 那条路时每段文字都是没有宽度的 <text>，必然单行溢出。
            int pc = 0;
            bool parsed = DecodeCdrFile(path, out, maxDim, pageIndex, &pc);
            bool hasBitmaps = CdrHasEmbeddedBitmaps(path);
            if (parsed && out.w > 0) {
                // libcdr 把多页/隐藏层拼成横向超宽版面（内容范围远超页面框）时，
                // 本机若装有 CorelDRAW，优先用它的矢量 PDF 出图，版面最准确。
                if (CdrLastContentOverflow() && CdrComAvailable()) {
                    CdrVector vec;
                    if (CdrExportVectorPdf(path, vec) && serveVector(vec)) {
                        g_sceneNote = Tr(L"CorelDRAW 矢量出图");
                        return true;
                    }
                }
                if (pageCount) *pageCount = pc;
                // 有 Bitmaps.dat 却一张都没解出来：照片在容器/PowerClip 里，
                // SVG 那条路一样解不出，但文字排版至少是对的，仍然用这份。
                if (hasBitmaps && CdrRasterCount() < 1)
                    g_sceneNote = Tr(L"矢量版面（照片未能从文件里解出）");
                return true;
            }

            // 内置解析一张位图都没解出来（稿件把照片放在容器/PowerClip 里）：
            // 再用 libcdr → SVG 这条路试一次，它偶尔能把这类图片带出来。
            bool svgMissingImages = false;
            DIB32 svgPending;
            int svgPendingPages = 0;
            {
                int spc = 0;
                bool sawImages = false;
                DIB32 svgImg;
                if (DecodeCdrSvgFile(path, svgImg, maxDim, pageIndex, &spc, &sawImages) &&
                    svgImg.w > 0 && svgImg.h > 0) {
                    if (CdrHasEmbeddedBitmaps(path)) {
                        svgMissingImages = true;
                        svgPending = std::move(svgImg);
                        svgPendingPages = spc;
                    } else {
                        out = std::move(svgImg);
                        if (pageCount) *pageCount = spc;
                        g_sceneNote = Tr(L"CorelDRAW 矢量出图");
                        return true;
                    }
                }
            }

            // 内置解析不完整（新版 CorelDRAW 的私有格式读不全）：按下面的顺序补救
            // 1) 同目录同名的高清文件（用户手工导出的 PDF/位图）
            DIB32 hi;
            std::wstring used;
            if (TrySidecarFile(path, hi, maxDim, used)) {
                out = std::move(hi);
                std::wstring ext = used.substr(used.find_last_of(L'.') + 1);
                for (auto& ch : ext) ch = (wchar_t)towupper(ch);
                g_sceneNote = Tr(L"由同名 .") + ext + Tr(L" 提供高清画面");
                if (pageCount) *pageCount = 0;
                return true;
            }

            // 2) 以前成功导出过的 CorelDRAW 矢量（缓存）继续用；不再现场调 CorelDRAW：
            //    进程内 PublishToPDF 对这些稿件不稳定（0x80020009），还会把打开时间拖到几十秒。
            //    与 XNoda 一样，CDR 的解析就靠 libcdr 这条线。

            // 3) libcdr 已经解析出了矢量内容、只是照片没解出来：仍然给矢量版面，
            //    比 256×271 的整页预览强得多
            if (svgMissingImages && svgPending.w > 0) {
                out = std::move(svgPending);
                if (pageCount) *pageCount = svgPendingPages;
                g_sceneNote = Tr(L"矢量版面（照片未能从文件里解出）");
                return true;
            }

            // 4) 退回文件自带的页面预览（256×271 那种）
            if (parsed) {
                DIB32 preview;
                if (DecodeCdrFastPreview(path, preview, maxDim) && preview.w > 0 && preview.h > 0) {
                    out = std::move(preview);
                    g_sceneNote = Tr(L"预览级（新版 CorelDRAW 矢量未解析）");
                }
                if (pageCount) *pageCount = pc;
                return true;
            }
            if (DecodeCdrFastPreview(path, out, maxDim)) {
                g_sceneNote = Tr(L"仅文件自带预览图");
                return true;
            }
            return false;
        }
        case Codec::Exr:
            return DecodeExrFile(path, out, maxDim);
        case Codec::Heif:
            // 内置 libheif（HEVC 静图）：不依赖系统 HEIF/HEVC 扩展
            if (DecodeHeifFile(path, out, maxDim)) return true;
            // 退路 1：装了 HEIF 扩展的机器交给 WIC
            if (DecodeWicFile(path, out, maxDim)) return true;
            // 退路 2：容器里带的预览图
            return DecodeEmbeddedPreview(path, out, maxDim);
        case Codec::Dwg:
            return DecodeDwgFile(path, out, maxDim);
        case Codec::Dxf:
            return DecodeDxfFile(path, out, maxDim);
        default:
            return DecodeWicFile(path, out, maxDim);
    }
}

bool DecodePageThumb(const std::wstring& path, Codec codec, int pageIndex, DIB32& out, int maxDim) {
    int pc = 0;
    switch (codec) {
        case Codec::Pdf:
            return DecodePdfFile(path, out, maxDim, pageIndex, &pc);
        case Codec::Cdr: {
            // 已有 CorelDRAW 矢量缓存时缩略图也走同一份矢量结果，保证封面/分页与大图一致
            if (CdrComAvailable()) {
                CdrVector vec;
                if (CdrFindCachedVector(path, vec) && ServeCdrVectorPage(vec, pageIndex, maxDim, out, &pc))
                    return true;
            }
            // 不能走 DecodeAnyFile：小尺寸请求会被「取 CorelDRAW 自带页面预览」的捷径拦下，
            // 那样每一页拿到的都是同一个封面。
            return DecodeCdrFile(path, out, maxDim, pageIndex, &pc);
        }
        default:
            return false;
    }
}

// 上一次解码的附加说明（CDR 预览兜底 / 同名高清替代），供状态栏显示
const std::wstring& LastSceneNote() { return g_sceneNote; }

// 是否存在真正的透明像素：小图全扫，大图按网格抽样（透明背景面积通常很大，
// 抽样足够判定；逐像素扫一张 8000×8000 的图要几百毫秒，不划算）
static bool HasTransparentPixel(const DIB32& d)
{
    if (d.w <= 0 || d.h <= 0 || d.bits.empty()) return false;
    const int stepX = d.w > 2048 ? d.w / 512 : 1;
    const int stepY = d.h > 2048 ? d.h / 512 : 1;
    for (int y = 0; y < d.h; y += stepY) {
        const BYTE* row = d.bits.data() + (size_t)y * (size_t)d.stride;
        for (int x = 0; x < d.w; x += stepX)
            if (row[(size_t)x * 4 + 3] != 255) return true;
    }
    return false;
}

void ImageDoc::Clear() {
    ++generation;
    if (bmp) {
        delete bmp;
        bmp = nullptr;
    }
    pixels_.clear();
    pixels_.shrink_to_fit();
    path.clear();
    w = h = 0;
    rotation = 0;
    hasAlpha = false;
    bytes = 0;
    format.clear();
    codec = Codec::Unknown;
    pageIndex = 0;
    pageCount = 0;
    note.clear();
}

bool ImageDoc::ReplacePixels(DIB32&& d) {
    if (d.w <= 0 || d.h <= 0 || d.bits.empty()) return false;
    Gdiplus::Bitmap* b =
        new Gdiplus::Bitmap(d.w, d.h, d.stride, PixelFormat32bppPARGB, d.bits.data());
    if (!b || b->GetLastStatus() != Gdiplus::Ok) {
        delete b;
        return false;
    }
    if (bmp) delete bmp;
    bmp = b;
    w = d.w;
    h = d.h;
    hasAlpha = HasTransparentPixel(d);
    pixels_ = std::move(d.bits);
    ++generation;
    return true;
}

bool ImageDoc::Load(const std::wstring& p, int decodeMaxDim) {
    Clear();
    path = p;
    format = DetectFormatName(p);

    DIB32 d;
    Codec c = Codec::Unknown;
    int pc = 0;
    if (!DecodeAnyFile(p, d, decodeMaxDim, &c, 0, &pc)) {
        codec = c;
        return false;
    }

    Gdiplus::Bitmap* b = new Gdiplus::Bitmap(d.w, d.h, d.stride, PixelFormat32bppPARGB, d.bits.data());
    if (!b || b->GetLastStatus() != Gdiplus::Ok) {
        delete b;
        return false;
    }

    bmp = b;
    w = d.w;
    h = d.h;
    hasAlpha = HasTransparentPixel(d);
    codec = c;
    pageIndex = 0;
    pageCount = pc;
    pixels_ = std::move(d.bits);
    ++generation;
    note = LastSceneNote();

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) {
        bytes = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    }
    return true;
}

bool ImageDoc::LoadCadPlaceholder(const std::wstring& p, int cw, int ch, Codec c) {
    Clear();
    path = p;
    format = DetectFormatName(p);
    codec = c;
    w = std::max(1, cw);
    h = std::max(1, ch);
    pageIndex = 0;
    pageCount = 1;
    hasAlpha = false;
    pixels_.assign(4, 0);
    bmp = new Gdiplus::Bitmap(1, 1, 4, PixelFormat32bppPARGB, pixels_.data());
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) {
        Clear();
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) {
        bytes = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    }
    ++generation;
    return true;
}

bool ImageDoc::LoadPage(int idx) {
    if ((codec != Codec::Pdf && codec != Codec::Cdr) || pageCount <= 1) return false;
    if (idx < 0) idx = 0;
    if (idx >= pageCount) idx = pageCount - 1;

    DIB32 d;
    int pc = pageCount;
    if (!DecodeAnyFile(path, d, 0, nullptr, idx, &pc)) return false;
    if (!ReplacePixels(std::move(d))) return false;
    pageIndex = idx;
    if (pc > 0) pageCount = pc;
    return true;
}