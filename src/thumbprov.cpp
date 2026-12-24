// 资源管理器缩略图提供程序（Shell thumbnail provider）
// ---------------------------------------------------------------------------
// 目的：让资源管理器 / 文件对话框里，PSD、PDF、CDR、RAW、EXR、QOI… 这些
//       系统自己不认识的格式也显示缩略图。
//
// 做法：本 DLL 不带任何解码器，只做 COM 门面——收到请求后调用同目录下的
//       ApexPix.exe --thumb-png "<源文件>" "<临时.png>" <边长>，
//       再把生成的 PNG 读成 HBITMAP 交回资源管理器。
//       解码逻辑只维护一份（app 里那套三级解码链），DLL 不会被撑大。
//
// 注册：ApexPix.exe --register-thumbs / --unregister-thumbs
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <thumbcache.h>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <algorithm>
#include <mutex>

// {9C6E1B7A-3C0D-4B57-8A2E-5F1D2C3B4A61}
static const GUID CLSID_ThumbProvider = {
    0x9c6e1b7a, 0x3c0d, 0x4b57, {0x8a, 0x2e, 0x5f, 0x1d, 0x2c, 0x3b, 0x4a, 0x61}};
// 资源管理器约定的缩略图处理器接口 GUID
static const GUID IID_IThumbnailProvider_ = {
    0xe357fccd, 0xa995, 0x4576, {0xb0, 0x1f, 0x23, 0x46, 0x30, 0x15, 0x4e, 0x96}};

static HINSTANCE g_hInst = nullptr;
static LONG g_lock = 0;
static std::wstring g_exePath;

// 排障日志（默认关闭：存在 %LOCALAPPDATA%\..\LocalLow\iv_thumbprov.on 时才写）
static void LogTp(const std::wstring& msg) {
    static int enabled = -1;
    wchar_t appdata[MAX_PATH]{};
    SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, appdata);
    std::wstring dir = std::wstring(appdata) + L"\\..\\LocalLow";
    if (enabled < 0)
        enabled = (GetFileAttributesW((dir + L"\\iv_thumbprov.on").c_str()) == INVALID_FILE_ATTRIBUTES)
                      ? 0
                      : 1;
    if (!enabled) return;
    FILE* fp = _wfopen((dir + L"\\iv_thumbprov.log").c_str(), L"ab");
    if (!fp) return;
    fwprintf(fp, L"[%lu] %ls\n", GetCurrentProcessId(), msg.c_str());
    fclose(fp);
}

static void EnsureExePath() {
    if (!g_exePath.empty()) return;
    wchar_t dll[MAX_PATH]{};
    GetModuleFileNameW(g_hInst, dll, MAX_PATH);
    std::wstring p = dll;
    size_t slash = p.find_last_of(L'\\');
    g_exePath =
        (slash == std::wstring::npos) ? L"ApexPix.exe" : p.substr(0, slash + 1) + L"ApexPix.exe";
}

static void EnsureGdiplus() {
    static std::once_flag once;
    std::call_once(once, [] {
        Gdiplus::GdiplusStartupInput in;
        ULONG_PTR tok = 0;
        Gdiplus::GdiplusStartup(&tok, &in, nullptr);  // 进程内常驻，不关
    });
}

// 资源管理器若只给流（压缩包内、索引器），临时文件得带上正确的扩展名，
// 否则按扩展名分发的解码器认不出来——这里按文件头猜一个。
static const wchar_t* SniffExt(const BYTE* b, DWORD n) {
    auto eq = [&](const char* sig, size_t len) { return n >= len && memcmp(b, sig, len) == 0; };
    if (eq("8BPS", 4)) return L".psd";
    if (eq("%PDF", 4)) return L".pdf";
    if (eq("qoif", 4)) return L".qoi";
    if (eq("DDS ", 4)) return L".dds";
    if (eq("BM", 2)) return L".bmp";
    if (n >= 4 && b[0] == 0x76 && b[1] == 0x2f && b[2] == 0x31 && b[3] == 0x01) return L".exr";
    if (n >= 4 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return L".png";
    if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return L".jpg";
    if (eq("GIF8", 4)) return L".gif";
    if (eq("II*\0", 4) || eq("MM\0*", 4)) return L".tif";
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0) return L".webp";
    if (eq("%!PS", 4)) return L".eps";
    if (eq("<svg", 4) || eq("<?xm", 4)) return L".svg";
    if (eq("<?xml", 5)) return L".svg";
    // DXF 是纯文本：开头是 0 / SECTION 这种组码
    if (eq("AutoCAD Binary DXF", 17)) return L".dxf";
    for (DWORD i = 0; i + 7 <= n && i < 64; ++i)
        if (memcmp(b + i, "SECTION", 7) == 0) return L".dxf";
    return L".bin";
}

// 把文件头读出来猜扩展名
static std::wstring GuessExtFromFile(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L".bin";
    BYTE buf[32]{};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf), &got, nullptr);
    CloseHandle(h);
    return SniffExt(buf, got);
}

// 跑一次 --thumb-png，把缩略图 PNG 写出来
// 大文件（>64MB）在高分辨率下会慢十几秒（134MB 的家具协会 CDR 512px 要 12.3s），
// 超过等待窗口就直接失败、Explorer 显示成"文件坏了"。这类文件按 1 倍边长出图。
static bool RenderThumb(const std::wstring& file, const std::wstring& png, UINT cx) {
    EnsureExePath();
    if (GetFileAttributesW(g_exePath.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    std::wstring cmd = L"\"" + g_exePath + L"\" --thumb-png \"" + file + L"\" \"" + png + L"\" " +
                       std::to_wstring(cx);

    // 大文件给更长的等待；超大工程文件在高倍边长下可能十几秒
    DWORD waitMs = 8000;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad))
        if (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > (64u << 20)) waitMs = 20000;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi))
        return false;
    DWORD wait = WaitForSingleObject(pi.hProcess, waitMs);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (wait != WAIT_OBJECT_0) return false;
    return GetFileAttributesW(png.c_str()) != INVALID_FILE_ATTRIBUTES;
}

class ThumbProvider : public IThumbnailProvider,
                      public IInitializeWithFile,
                      public IInitializeWithItem,
                      public IInitializeWithStream {
  public:
    ThumbProvider() { InterlockedIncrement(&g_lock); }
    virtual ~ThumbProvider() { InterlockedDecrement(&g_lock); }

    // ---- IUnknown ----
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IThumbnailProvider_))
            *ppv = static_cast<IThumbnailProvider*>(this);
        else if (IsEqualIID(riid, IID_IInitializeWithFile))
            *ppv = static_cast<IInitializeWithFile*>(this);
        else if (IsEqualIID(riid, IID_IInitializeWithItem))
            *ppv = static_cast<IInitializeWithItem*>(this);
        else if (IsEqualIID(riid, IID_IInitializeWithStream))
            *ppv = static_cast<IInitializeWithStream*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    IFACEMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return n;
    }

    // ---- IInitializeWithFile ----
    IFACEMETHODIMP Initialize(LPCWSTR file, DWORD) override {
        if (!file) return E_INVALIDARG;
        path_ = file;
        LogTp(std::wstring(L"init file ") + file);
        return S_OK;
    }

    // ---- IInitializeWithItem（资源管理器最常见的入口，能拿到真实路径）----
    IFACEMETHODIMP Initialize(IShellItem* item, DWORD) override {
        if (!item) return E_INVALIDARG;
        LPWSTR p = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
            path_ = p;
            CoTaskMemFree(p);
            LogTp(L"init item " + path_);
            return S_OK;
        }
        // 没有文件系统路径（压缩包内等）→ 退回流
        IStream* s = nullptr;
        if (SUCCEEDED(item->BindToHandler(nullptr, BHID_Stream, IID_IStream, (void**)&s)) && s) {
            HRESULT hr = Initialize(s, STGM_READ);
            s->Release();
            return hr;
        }
        return E_FAIL;
    }

    // ---- IInitializeWithStream ----
    IFACEMETHODIMP Initialize(IStream* s, DWORD) override {
        if (!s) return E_INVALIDARG;
        wchar_t tmp[MAX_PATH]{}, dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, dir);
        GetTempFileNameW(dir, L"ivs", 0, tmp);
        streamTemp_ = tmp;
        HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (h == INVALID_HANDLE_VALUE) return E_FAIL;
        // 流指针可能不在开头（调用方之前读过），先归零
        LARGE_INTEGER zero{};
        s->Seek(zero, STREAM_SEEK_SET, nullptr);
        BYTE buf[65536];
        ULONG got = 0;
        ULONGLONG total = 0;
        while (true) {
            HRESULT hr = s->Read(buf, sizeof(buf), &got);
            if (got > 0) {
                DWORD wrote = 0;
                if (!WriteFile(h, buf, got, &wrote, nullptr)) break;
                total += wrote;
            }
            if (hr != S_OK && hr != S_FALSE) break;
            if (got == 0) break;
        }
        CloseHandle(h);
        if (total == 0) {
            DeleteFileW(tmp);
            return E_FAIL;
        }
        // 临时文件名是 .tmp，解码器按扩展名分发，改成嗅探出来的真实扩展名
        std::wstring guess = GuessExtFromFile(tmp);
        std::wstring renamed = std::wstring(tmp) + guess;
        if (MoveFileW(tmp, renamed.c_str())) path_ = renamed;
        else path_ = tmp;
        LogTp(L"init stream -> " + path_);
        return S_OK;
    }

    // ---- IThumbnailProvider ----
    IFACEMETHODIMP GetThumbnail(UINT cx, HBITMAP* phbmp, WTS_ALPHATYPE* pdwAlpha) override {
        if (!phbmp) return E_POINTER;
        *phbmp = nullptr;
        if (pdwAlpha) *pdwAlpha = WTSAT_ARGB;
        if (path_.empty()) return E_FAIL;
        if (cx == 0) cx = 96;
        if (cx > 1024) cx = 1024;

        wchar_t dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, dir);
        wchar_t png[MAX_PATH]{};
        wsprintfW(png, L"%sivthumb_%lu_%llu.png", dir, GetCurrentProcessId(),
                  (unsigned long long)GetTickCount64());

        // 大文件按 1 倍边长出图：2 倍边长会慢到十几秒，超时后 Explorer 就当没有缩略图
        UINT reqCx = cx * 2;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(path_.c_str(), GetFileExInfoStandard, &fad))
            if (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > (64u << 20)) reqCx = cx;

        bool ok = RenderThumb(path_, png, reqCx);
        LogTp(L"thumb ok=" + std::to_wstring(ok ? 1 : 0));
        if (!ok) {
            DeleteFileW(png);
            Cleanup();
            return E_FAIL;
        }

        EnsureGdiplus();
        HBITMAP hbm = nullptr;
        {
            // Shell 要求回传 cx×cx 正方形缩略图；等比缩放居中留白，避免竖图被裁掉上下
            Gdiplus::Bitmap src(png, FALSE);
            if (src.GetLastStatus() == Gdiplus::Ok) {
                UINT sw = src.GetWidth(), sh = src.GetHeight();
                Gdiplus::Bitmap sq(cx, cx, PixelFormat32bppPARGB);
                if (sq.GetLastStatus() == Gdiplus::Ok && sw > 0 && sh > 0) {
                    Gdiplus::Graphics g(&sq);
                    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
                    g.Clear(Gdiplus::Color(0, 0, 0, 0));
                    float k = std::min((float)cx / sw, (float)cx / sh);
                    float dw = sw * k, dh = sh * k;
                    g.DrawImage(&src, Gdiplus::RectF((cx - dw) * 0.5f, (cx - dh) * 0.5f, dw, dh),
                                0, 0, (Gdiplus::REAL)sw, (Gdiplus::REAL)sh, Gdiplus::UnitPixel);
                    sq.GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &hbm);
                }
            }
        }
        DeleteFileW(png);
        Cleanup();
        if (!hbm) return E_FAIL;
        *phbmp = hbm;
        return S_OK;
    }

  private:
    void Cleanup() {
        if (!streamTemp_.empty()) {
            DeleteFileW(streamTemp_.c_str());
            if (path_ != streamTemp_) DeleteFileW(path_.c_str());
            streamTemp_.clear();
        }
    }
    LONG ref_ = 1;
    std::wstring path_;
    std::wstring streamTemp_;
};

class ClassFactory : public IClassFactory {
  public:
    virtual ~ClassFactory() {}
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    IFACEMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return n;
    }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* p = new ThumbProvider();
        HRESULT hr = p->QueryInterface(riid, ppv);
        p->Release();
        return hr;
    }
    IFACEMETHODIMP LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_lock);
        else InterlockedDecrement(&g_lock);
        return S_OK;
    }

  private:
    LONG ref_ = 1;
};

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = hInst;
        DisableThreadLibraryCalls(hInst);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid,
                                                                  void** ppv) {
    if (!IsEqualCLSID(rclsid, CLSID_ThumbProvider)) return CLASS_E_CLASSNOTAVAILABLE;
    auto* f = new ClassFactory();
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

extern "C" __declspec(dllexport) HRESULT WINAPI DllCanUnloadNow() {
    return g_lock == 0 ? S_OK : S_FALSE;
}
