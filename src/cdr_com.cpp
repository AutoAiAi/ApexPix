#include "cdr_com.h"

#include "pdf_renderer.h"

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>

#include <cstdio>
#include <cstdarg>
#include <cwchar>
#include <vector>

namespace {

// ---------------- 缓存 ----------------

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring CacheDir() {
    wchar_t buf[MAX_PATH * 2] = {0};
    std::wstring base;
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH * 2)) base = buf;
    if (base.empty()) base = L".";
    std::wstring root = base + L"\\ApexPix";
    std::wstring dir = root + L"\\cdr_cache";
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// 缓存版本：导出参数变化时递增，旧缓存自动失效
const wchar_t kCacheVersion[] = L"cdrvec-v4-offpage-guard";

bool CachePaths(const std::wstring& cdrPath, std::wstring& pdf, std::wstring& meta) {
    HANDLE h = CreateFileW(cdrPath.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    sz.QuadPart = 0;
    GetFileSizeEx(h, &sz);
    FILETIME ft;
    ZeroMemory(&ft, sizeof(ft));
    GetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);

    unsigned long long hash = 1469598103934665603ull;
    auto mix = [&](const void* p, size_t n) {
        const unsigned char* b = (const unsigned char*)p;
        for (size_t i = 0; i < n; ++i) {
            hash ^= b[i];
            hash *= 1099511628211ull;
        }
    };
    mix(kCacheVersion, sizeof(kCacheVersion));
    mix(cdrPath.data(), cdrPath.size() * sizeof(wchar_t));
    mix(&sz.QuadPart, sizeof(sz.QuadPart));
    mix(&ft, sizeof(ft));

    std::wstring dir = CacheDir();
    wchar_t name[40] = {0};
    const wchar_t* hex = L"0123456789abcdef";
    for (int i = 0; i < 16; ++i) name[i] = hex[(hash >> ((15 - i) * 4)) & 0xF];
    name[16] = 0;
    pdf = dir + L"\\" + name + L".pdf";
    meta = dir + L"\\" + name + L".txt";
    return true;
}

void LogLine(const wchar_t* fmt, ...) {
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::wstring p = CacheDir() + L"\\cdr.log";
        f = _wfopen(p.c_str(), L"ab");
    }
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fwprintf(f, L"\n");
    fflush(f);
}

bool WriteMeta(const std::wstring& metaPath, const CdrVector& v) {
    FILE* f = _wfopen(metaPath.c_str(), L"wb");
    if (!f) return false;
    fwprintf(f, L"%.4f %.4f %.4f %.4f %d %d %.4f %.4f\n", v.l, v.b, v.r, v.t, v.pages, v.tiles,
             v.pageW, v.pageH);
    fclose(f);
    return true;
}

bool ReadMeta(const std::wstring& metaPath, CdrVector& v) {
    FILE* f = _wfopen(metaPath.c_str(), L"rb");
    if (!f) return false;
    double l = 0, b = 0, r = 0, t = 0, pw = 0, ph = 0;
    int pages = 1, tiles = 1;
    int n = fwscanf(f, L"%lf %lf %lf %lf %d %d %lf %lf", &l, &b, &r, &t, &pages, &tiles, &pw, &ph);
    fclose(f);
    if (n != 8) return false;
    v.l = l;
    v.b = b;
    v.r = r;
    v.t = t;
    v.pages = pages > 0 ? pages : 1;
    v.tiles = (tiles == -1) ? -1 : (tiles > 0 ? tiles : 1);
    v.pageW = pw;
    v.pageH = ph;
    return true;
}

// ---------------- 极简 IDispatch 后期绑定 ----------------

unsigned long long g_deadline = 0;

class Disp {
public:
    Disp() {}
    ~Disp() {
        if (p_) p_->Release();
    }
    Disp(const Disp&) = delete;
    Disp& operator=(const Disp&) = delete;
    Disp(Disp&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    Disp& operator=(Disp&& o) noexcept {
        if (this != &o) {
            if (p_) p_->Release();
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    void adopt(IDispatch* p) {
        if (p_) p_->Release();
        p_ = p;
    }
    bool ok() const { return p_ != nullptr; }

    // 调一次；CorelDRAW 忙时（拒绝调用）会一直等，直到总时限
    HRESULT Call(const wchar_t* name, std::vector<VARIANT>& args, VARIANT* out, WORD flags) {
        if (!p_) return E_POINTER;
        DISPID id = 0;
        OLECHAR* nm = const_cast<OLECHAR*>(name);
        HRESULT hr = p_->GetIDsOfNames(IID_NULL, &nm, 1, LOCALE_USER_DEFAULT, &id);
        if (FAILED(hr)) return hr;

        for (;;) {
            std::vector<VARIANT> rev(args.rbegin(), args.rend());
            DISPPARAMS dp;
            ZeroMemory(&dp, sizeof(dp));
            dp.cArgs = (UINT)rev.size();
            dp.rgvarg = rev.empty() ? nullptr : rev.data();
            DISPID putId = DISPID_PROPERTYPUT;
            if (flags & DISPATCH_PROPERTYPUT) {
                dp.cNamedArgs = 1;
                dp.rgdispidNamedArgs = &putId;
            }
            VARIANT local;
            VariantInit(&local);
            EXCEPINFO ei;
            ZeroMemory(&ei, sizeof(ei));
            UINT errArg = 0;
            hr = p_->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, flags, &dp, out ? out : &local, &ei,
                            &errArg);
            if (!out) VariantClear(&local);
            if (FAILED(hr) && ei.bstrDescription && wcslen(name) < 64) {
                LogLine(L"[cdr]   %s failed: %s", name, ei.bstrDescription);
            }
            if (ei.bstrDescription) SysFreeString(ei.bstrDescription);
            if (ei.bstrSource) SysFreeString(ei.bstrSource);
            if ((hr == RPC_E_CALL_REJECTED || hr == RPC_E_SERVERCALL_RETRYLATER) &&
                GetTickCount64() < g_deadline) {
                Sleep(250);
                continue;
            }
            break;
        }
        for (auto& a : args) {
            if (a.vt == VT_BSTR && a.bstrVal) {
                SysFreeString(a.bstrVal);
                a.bstrVal = nullptr;
                a.vt = VT_EMPTY;
            }
        }
        return hr;
    }

private:
    IDispatch* p_ = nullptr;
};

VARIANT VStr(const std::wstring& s) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocStringLen(s.c_str(), (UINT)s.size());
    return v;
}

VARIANT VI4(long n) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = n;
    return v;
}

VARIANT VDbl(double x) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_R8;
    v.dblVal = x;
    return v;
}

// 取子对象（属性或方法返回 IDispatch）
bool GetObj(Disp& src, const wchar_t* name, Disp& out) {
    if (!src.ok()) return false;
    std::vector<VARIANT> args;
    VARIANT v;
    VariantInit(&v);
    HRESULT hr = src.Call(name, args, &v, DISPATCH_PROPERTYGET | DISPATCH_METHOD);
    if (FAILED(hr) || v.vt != VT_DISPATCH) {
        VariantClear(&v);
        return false;
    }
    IDispatch* p = v.pdispVal;
    v.vt = VT_EMPTY;
    out.adopt(p);
    return true;
}

bool GetItem(Disp& src, const wchar_t* name, long idx, Disp& out) {
    if (!src.ok()) return false;
    std::vector<VARIANT> args{VI4(idx)};
    VARIANT v;
    VariantInit(&v);
    HRESULT hr = src.Call(name, args, &v, DISPATCH_PROPERTYGET | DISPATCH_METHOD);
    if (FAILED(hr) || v.vt != VT_DISPATCH) {
        VariantClear(&v);
        return false;
    }
    IDispatch* p = v.pdispVal;
    v.vt = VT_EMPTY;
    out.adopt(p);
    return true;
}

bool GetNum(Disp& src, const wchar_t* name, double& out) {
    if (!src.ok()) return false;
    std::vector<VARIANT> args;
    VARIANT v;
    VariantInit(&v);
    HRESULT hr = src.Call(name, args, &v, DISPATCH_PROPERTYGET | DISPATCH_METHOD);
    bool ok = SUCCEEDED(hr);
    if (ok) {
        if (v.vt == VT_R8) out = v.dblVal;
        else if (v.vt == VT_I4) out = (double)v.lVal;
        else if (v.vt == VT_R4) out = (double)v.fltVal;
        else if (v.vt == VT_I2) out = (double)v.iVal;
        else if (v.vt == VT_I8) out = (double)v.llVal;
        else ok = false;
    }
    VariantClear(&v);
    return ok;
}

bool PutBool(Disp& src, const wchar_t* name, bool val) {
    if (!src.ok()) return false;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    std::vector<VARIANT> args{v};
    return SUCCEEDED(src.Call(name, args, nullptr, DISPATCH_PROPERTYPUT));
}

bool PutLong(Disp& src, const wchar_t* name, long val) {
    if (!src.ok()) return false;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = val;
    std::vector<VARIANT> args{v};
    return SUCCEEDED(src.Call(name, args, nullptr, DISPATCH_PROPERTYPUT));
}

// PublishToPDF 的参数在不同版本里按值/按引用都可能，两种都试
bool PublishPdf(Disp& doc, const std::wstring& path) {
    auto tryByVal = [&]() -> bool {
        std::vector<VARIANT> args{VStr(path)};
        HRESULT hr = doc.Call(L"PublishToPDF", args, nullptr, DISPATCH_METHOD);
        LogLine(L"[cdr] PublishToPDF(byval) hr=0x%08X", (unsigned)hr);
        return SUCCEEDED(hr);
    };
    if (tryByVal()) return true;
    // 有些稿件（例如「名片转曲」）第一次必抛 DISP_E_EXCEPTION，重试只是白等
    if (GetTickCount64() > g_deadline) {
        LogLine(L"[cdr] publish budget exhausted, give up");
        return false;
    }

    // 文档刚打开时偶发被拒：激活后再试一次
    {
        std::vector<VARIANT> none;
        doc.Call(L"Activate", none, nullptr, DISPATCH_METHOD);
    }
    Sleep(800);
    if (GetTickCount64() > g_deadline) {
        LogLine(L"[cdr] publish budget exhausted after activate");
        return false;
    }
    if (tryByVal()) return true;

    BSTR b = SysAllocStringLen(path.c_str(), (UINT)path.size());
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR | VT_BYREF;
    v.pbstrVal = &b;
    std::vector<VARIANT> args{v};
    HRESULT hr = doc.Call(L"PublishToPDF", args, nullptr, DISPATCH_METHOD);
    SysFreeString(b);
    LogLine(L"[cdr] PublishToPDF(byref) hr=0x%08X", (unsigned)hr);
    return SUCCEEDED(hr);
}

// 让本机 CorelDRAW 打开 cdr 并导出矢量 PDF，同时回传内容外框（pt）
bool ExportInProcess(const std::wstring& cdr, const std::wstring& pdf, CdrVector& box) {
    struct CoGuard {
        bool on = false;
        ~CoGuard() {
            if (on) CoUninitialize();
        }
    } cog;
    cog.on = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    g_deadline = GetTickCount64() + 22000;
    unsigned long long t0 = GetTickCount64();

    CLSID clsid;
    if (FAILED(CLSIDFromProgID(L"CorelDRAW.Application.22", &clsid))) {
        LogLine(L"[cdr] no ProgID");
        return false;
    }

    Disp app;
    bool created = false;
    IUnknown* unk = nullptr;
    if (SUCCEEDED(GetActiveObject(clsid, nullptr, &unk)) && unk) {
        IDispatch* d = nullptr;
        unk->QueryInterface(IID_IDispatch, (void**)&d);
        unk->Release();
        if (d) app.adopt(d);
    }
    // 探测一下拿到的实例是否真活着：ROT 里可能留着已经退出的服务器残影，
    // 这种代理上简单属性可能还有响应，但 PublishToPDF 这类重活必然失败
    if (app.ok()) {
        double probe = -1;
        bool alive = GetNum(app, L"Version", probe);
        LogLine(L"[cdr] active instance probe=%d ver=%.1f t=%llums", alive ? 1 : 0, probe,
                GetTickCount64() - t0);
        if (!alive) app.adopt(nullptr);
    }
    if (!app.ok()) {
        IDispatch* d = nullptr;
        if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_LOCAL_SERVER, IID_IDispatch,
                                    (void**)&d)) ||
            !d)
            return false;
        app.adopt(d);
        created = true;
        LogLine(L"[cdr] created new instance t=%llums", GetTickCount64() - t0);
    }
    if (created) {
        PutBool(app, L"Visible", false);
        PutBool(app, L"EventsEnabled", false);
    }

    Disp doc;
    {
        std::vector<VARIANT> args{VStr(cdr)};
        VARIANT v;
        VariantInit(&v);
        HRESULT hr = app.Call(L"OpenDocument", args, &v, DISPATCH_METHOD);
        LogLine(L"[cdr] OpenDocument hr=0x%08X t=%llums", (unsigned)hr,
                GetTickCount64() - t0);
        if (FAILED(hr) || v.vt != VT_DISPATCH) {
            VariantClear(&v);
            if (created) {
                std::vector<VARIANT> none;
                app.Call(L"Quit", none, nullptr, DISPATCH_METHOD);
            }
            return false;
        }
        IDispatch* dp = v.pdispVal;
        v.vt = VT_EMPTY;
        doc.adopt(dp);
    }

    // 先读取页面结构与第 1 页对象范围（在发布前处理，便于把超出页面的内容一起导出）
    double l = 1e30, b = 1e30, r = -1e30, t = -1e30;
    double pageW = 0, pageH = 0;
    int pageCount = 1;
    int tiles = 1;
    bool virtualTiles = false;
    bool vectorIncomplete = false;
    {
        Disp pages;
        if (GetObj(doc, L"Pages", pages)) {
            double pc = 0;
            if (GetNum(pages, L"Count", pc) && pc > 0) pageCount = (int)pc;
            box.pages = pageCount;
            bool otherEmpty = true;
            Disp page;
            if (GetItem(pages, L"Item", 1, page)) {
                GetNum(page, L"SizeWidth", pageW);
                GetNum(page, L"SizeHeight", pageH);
                Disp shapes;
                int count = 0;
                if (GetObj(page, L"Shapes", shapes)) {
                    double n = 0;
                    GetNum(shapes, L"Count", n);
                    count = (int)n;
                    int cap = count > 20000 ? 20000 : count;
                    for (int i = 1; i <= cap; ++i) {
                        Disp sh;
                        if (!GetItem(shapes, L"Item", i, sh)) continue;
                        Disp bb;
                        if (!GetObj(sh, L"BoundingBox", bb)) continue;
                        double sl = 0, sb = 0, sr = 0, st = 0;
                        if (!GetNum(bb, L"Left", sl) || !GetNum(bb, L"Bottom", sb) ||
                            !GetNum(bb, L"Right", sr) || !GetNum(bb, L"Top", st))
                            continue;
                        if (sl < l) l = sl;
                        if (sb < b) b = sb;
                        if (sr > r) r = sr;
                        if (st > t) t = st;
                    }
                }
                // 其余页是否为空（单页溢出但后面只有空白页的常见情况）
                for (int pi = 2; pi <= pageCount && pi <= 64; ++pi) {
                    Disp pg;
                    if (!GetItem(pages, L"Item", pi, pg)) continue;
                    double sc = 0;
                    Disp shs;
                    if (GetObj(pg, L"Shapes", shs)) GetNum(shs, L"Count", sc);
                    if (sc > 0) otherEmpty = false;
                }
                // 内容偏离页面原点（往左/下越界）或纵向大幅越界：这类稿件通常把多张
                // 设计稿散放在页面外，CorelDRAW 按页面框导出会裁掉大半内容（展厅施工、
                // 背景灯箱花纹等），应交给内置解析渲染全部内容，不用这里的页面裁切结果。
                bool pageContained = (l >= -pageW * 0.02 && b >= -pageH * 0.02 &&
                                      r <= pageW * 1.03 && t <= pageH * 1.03);
                if (!pageContained && !(l >= -pageW * 0.02 && b >= -pageH * 0.02 &&
                                        t <= pageH * 1.03 && r > pageW * 1.03))
                    vectorIncomplete = true;

                // 内容横向超出页面右边界且后面没有其他有内容的页：把第 1 页页面临时扩到
                // 内容总宽度并整体左移回原位，导出成一张宽 PDF，显示端再按原页宽切成虚拟页。
                if (count > 0 && pageW > 1 && pageH > 1 && otherEmpty &&
                    l > -pageW * 0.02 && b > -pageH * 0.02 && t <= pageH * 1.03 &&
                    r > pageW * 1.03) {
                    int cand = (int)llround(r / pageW);
                    if (cand >= 2 && cand <= 8) {
                        double newW = r;
                        double newH = pageH;
                        double dx = (newW - pageW) / 2.0;
                        double dy = (newH - pageH) / 2.0;
                        std::vector<VARIANT> szArgs{VDbl(newW), VDbl(newH)};
                        HRESULT hrSz = page.Call(L"SetSize", szArgs, nullptr, DISPATCH_METHOD);
                        int moved = 0, failed = 0;
                        if (SUCCEEDED(hrSz)) {
                            double mx = -l - dx;
                            double my = -b - dy;
                            for (int i = 1; i <= count; ++i) {
                                Disp sh;
                                if (!GetItem(shapes, L"Item", i, sh)) { ++failed; continue; }
                                std::vector<VARIANT> mv{VDbl(mx), VDbl(my)};
                                HRESULT hrMv = sh.Call(L"Move", mv, nullptr, DISPATCH_METHOD);
                                if (SUCCEEDED(hrMv)) ++moved; else ++failed;
                            }
                        }
                        LogLine(L"[cdr] widen page %.2fx%.2f -> %.2fx%.2f tiles=%d moved=%d/%d hr=0x%08X",
                                pageW, pageH, newW, newH, cand, moved, count, (unsigned)hrSz);
                        if (moved == count && failed == 0 && count > 0) {
                            pageW = newW;
                            pageH = newH;
                            tiles = cand;
                            virtualTiles = true;
                            box.pages = tiles;
                            box.tiles = tiles;
                        }
                    }
                }
            }
        }
    }
    // 明确设置发布范围：超宽拼页只导第 1 页（虚拟页由显示端切），其余按整份文档
    // （pdfWholeDocument=0, pdfCurrentPage=1），否则 CorelDRAW 默认可能只导出当前页
    {
        Disp pdfSet;
        if (GetObj(doc, L"PDFSettings", pdfSet)) {
            bool okRange = PutLong(pdfSet, L"PublishRange", virtualTiles ? 1 : 0);
            LogLine(L"[cdr] PDFSettings.PublishRange=%d ok=%d", virtualTiles ? 1 : 0, okRange ? 1 : 0);
        } else {
            LogLine(L"[cdr] PDFSettings unavailable");
        }
    }
    bool pdfOk = PublishPdf(doc, pdf);

    std::vector<VARIANT> none;
    doc.Call(L"Close", none, nullptr, DISPATCH_METHOD);
    if (created) app.Call(L"Quit", none, nullptr, DISPATCH_METHOD);
    app.adopt(nullptr);

    // 保存是异步的：等文件落盘（成长稳定）
    if (pdfOk) {
        unsigned long long until = GetTickCount64() + 15000;
        unsigned long long lastSize = 0;
        while (GetTickCount64() < until) {
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExW(pdf.c_str(), GetFileExInfoStandard, &fa)) {
                unsigned long long size =
                    ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
                if (size > 1024 && size == lastSize) break;
                lastSize = size;
            }
            Sleep(300);
        }
        LogLine(L"[cdr] pdf size=%llu t=%llums", lastSize, GetTickCount64() - t0);
    }
    if (!pdfOk || !FileExists(pdf)) return false;

    double wp = 0, hp = 0;
    PdfPageSizePts(pdf, &wp, &hp);
    // 校验导出页数是否与文档页数一致（防止只导出了当前页）
    {
        std::vector<std::pair<double, double>> szs;
        int pdfPages = PdfPageSizesPts(pdf, szs) ? (int)szs.size() : 0;
        LogLine(L"[cdr] pages com=%d pdf=%d tiles=%d virtual=%d", box.pages, pdfPages, tiles,
                virtualTiles ? 1 : 0);
        int expect = virtualTiles ? 1 : box.pages;
        if (box.pages > 0 && pdfPages > 0 && pdfPages != expect) {
            LogLine(L"[cdr] page count mismatch (expect=%d pdf=%d)", expect, pdfPages);
        }
    }
    if (vectorIncomplete) {
        box.tiles = -1;
        box.pages = pageCount;
        box.pageW = wp;
        box.pageH = hp;
        LogLine(L"[cdr] content off-page bbox=(%.1f,%.1f)-(%.1f,%.1f) page=%.1fx%.1f -> builtin fallback",
                l, b, r, t, pageW, pageH);
        return true;
    }
    box.tiles = virtualTiles ? tiles : 1;
    box.pageW = wp;
    box.pageH = hp;
    if (virtualTiles) {
        box.l = 0;
        box.b = 0;
        box.r = wp;
        box.t = hp;
        box.pages = tiles;
        return true;
    }

    if (r - l > 1 && t - b > 1) {
        double k = 72.0;
        if (PdfPageSizePts(pdf, &wp, &hp) && pageW > 0 && wp > 0) k = wp / pageW;
        // 只取页面内部可见范围，避免把跨页/页外对象并进来导致整页裁切错位
        if (pageW > 0) {
            l = std::max(0.0, l);
            r = std::min(pageW, r);
        }
        if (pageH > 0) {
            b = std::max(0.0, b);
            t = std::min(pageH, t);
        }
        if (r - l > 1 && t - b > 1) {
            box.l = l * k;
            box.b = b * k;
            box.r = r * k;
            box.t = t * k;
        }
    }
    return true;
}

}  // namespace

bool CdrComAvailable() {
    CLSID clsid;
    return SUCCEEDED(CLSIDFromProgID(L"CorelDRAW.Application.22", &clsid)) ||
           SUCCEEDED(CLSIDFromProgID(L"CorelDRAW.Application", &clsid));
}

bool CdrFindCachedVector(const std::wstring& cdrPath, CdrVector& out) {
    std::wstring pdf, meta;
    if (!CachePaths(cdrPath, pdf, meta)) return false;
    if (!FileExists(pdf)) return false;
    CdrVector cached;
    if (!ReadMeta(meta, cached)) return false;
    // 缓存的 PDF 页数必须与元数据一致，避免旧版只导出一页的缓存被复用
    std::vector<std::pair<double, double>> szs;
    int expectPdf = cached.tiles > 1 ? 1 : cached.pages;
    if (!PdfPageSizesPts(pdf, szs) || (int)szs.size() != expectPdf) return false;
    cached.pdfPath = pdf;
    out = cached;
    return true;
}

bool CdrExportVectorPdf(const std::wstring& cdrPath, CdrVector& out) {
    std::wstring pdf, meta;
    if (!CachePaths(cdrPath, pdf, meta)) return false;

    if (FileExists(pdf) && ReadMeta(meta, out)) {
        std::vector<std::pair<double, double>> szs;
        int expectPdf = out.tiles > 1 ? 1 : out.pages;
        if (PdfPageSizesPts(pdf, szs) && (int)szs.size() == expectPdf) {
            out.pdfPath = pdf;
            return true;
        }
    }

    // CorelDRAW 只认 .pdf 结尾的输出名，先导到 xxx_t.pdf 再改名
    std::wstring tmpPdf = pdf.substr(0, pdf.size() - 4) + L"_t.pdf";
    DeleteFileW(tmpPdf.c_str());

    CdrVector box;
    bool ok = ExportInProcess(cdrPath, tmpPdf, box);
    if (!ok) {
        DeleteFileW(tmpPdf.c_str());
        LogLine(L"[cdr] export failed");
        return false;
    }
    if (!MoveFileExW(tmpPdf.c_str(), pdf.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpPdf.c_str());
        return false;
    }
    box.pdfPath = pdf;
    WriteMeta(meta, box);
    out = box;
    return true;
}
