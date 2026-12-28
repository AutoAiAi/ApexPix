#include "viewer_app.h"
#include "i18n.h"

#include "image_ops.h"
#include "embedded_preview.h"
#include "updater.h"
#include "aiphoto_dl.h"
#include "wallmotion_dl.h"
#include "dwg_dl.h"
#include "dwg_plugin.h"
#include "cdr_renderer.h"
#include "dxf_renderer.h"

#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <winspool.h>
#include <shobjidl.h>   // IShellItemImageFactory：系统缩略图兜底
#include <dwmapi.h>
#include <uxtheme.h>
#include <algorithm>
#include <cwctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

namespace {

ULONG_PTR g_gdiToken = 0;
const wchar_t* g_mouseLog = nullptr;  // 调试双击用，见 Run() 里的 IV_MOUSE_LOG

// 已支持打开的扩展名（系统 WIC 光栅 + RAW + 内置 QOI/EMF/WMF/SVG），单一份真源
const wchar_t* kSupportedExts[] = {
    L".jpg",  L".jpeg", L".jpe",  L".jfif", L".exif", L".png",  L".bmp",  L".dib",
    L".rle",  L".gif",  L".tif",  L".tiff", L".ico",  L".icon", L".cur",  L".webp",
    L".avif", L".avifs", L".heic", L".heif", L".hif",  L".avci", L".heics", L".heifs",
    L".avcs", L".dds",  L".wdp",  L".jxr",  L".qoi",  L".emf",  L".wmf",  L".svg",
    L".psd",  L".psb",
    L".pdf",  L".ai",   L".eps",  L".ps",   L".cdr",  L".exr",  L".dxf",  L".dwg",
    L".3fr",  L".ari",  L".arw",  L".bay",  L".cap",  L".cr2",  L".cr3",  L".crw",
    L".dcs",  L".dcr",  L".drf",  L".eip",  L".erf",  L".fff",  L".iiq",  L".k25",
    L".kdc",  L".mef",  L".mos",  L".mrw",  L".nef",  L".nrw",  L".orf",  L".ori",
    L".pef",  L".ptx",  L".pxn",  L".raf",  L".raw",  L".rw2",  L".rwl",  L".sr2",
    L".srf",  L".srw",  L".x3f",  L".dng"};

bool IsImageFile(const std::wstring& name) {
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (auto& c : ext) c = (wchar_t)towlower(c);
    for (auto e : kSupportedExts)
        if (ext == e) return true;
    return false;
}

// 左右键翻页只走"普通图片"；设计稿/文档类（psd/pdf/cdr/ai/eps/ps/dxf）不参与翻页
const wchar_t* kNoPagingExts[] = {L".psd", L".psb", L".pdf", L".ai",
                                  L".eps", L".ps",  L".cdr", L".dxf", L".dwg"};

bool IsPagingImage(const std::wstring& name) {
    if (!IsImageFile(name)) return false;
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (auto& c : ext) c = (wchar_t)towlower(c);
    for (auto e : kNoPagingExts)
        if (ext == e) return false;
    return true;
}

// 系统缩略图兜底：PSB / RAW / HEIC 这类内置解码器啃不动的格式，交给 Windows 的
// 缩略图提供程序（装了 HEIF/RAW 扩展、或第三方解码包时就有图）。
bool ShellThumb(const std::wstring& path, int maxDim, DIB32& out) {
    out = DIB32();
    IShellItem* item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item)
        return false;
    IShellItemImageFactory* fac = nullptr;
    HRESULT hr = item->QueryInterface(IID_PPV_ARGS(&fac));
    item->Release();
    if (FAILED(hr) || !fac) return false;
    SIZE sz{maxDim, maxDim};
    HBITMAP hbm = nullptr;
    hr = fac->GetImage(sz, SIIGBF_RESIZETOFIT | SIIGBF_BIGGERSIZEOK, &hbm);
    fac->Release();
    if (FAILED(hr) || !hbm) return false;

    BITMAP bm{};
    if (!GetObjectW(hbm, sizeof(bm), &bm)) { DeleteObject(hbm); return false; }
    int w = bm.bmWidth, h = bm.bmHeight;
    if (w <= 0 || h <= 0) { DeleteObject(hbm); return false; }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;   // 顶朝下
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    out.w = w;
    out.h = h;
    out.stride = w * 4;
    out.bits.assign((size_t)out.stride * h, 0);
    HDC hdc = GetDC(nullptr);
    int got = GetDIBits(hdc, hbm, 0, (UINT)h, out.bits.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    DeleteObject(hbm);
    if (!got) { out = DIB32(); return false; }
    // 系统缩略图常是不带 alpha 的 DIB，统一按不透明处理
    for (size_t i = 3; i < out.bits.size(); i += 4) out.bits[i] = 255;
    return true;
}

// 缩略图预览开关的索引；-1 表示不受这些开关限制
int ThumbPreviewIndex(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return -1;
    std::wstring e = path.substr(dot);
    for (auto& c : e) c = (wchar_t)towlower(c);
    if (e == L".ai") return 0;
    if (e == L".psd") return 1;
    if (e == L".psb") return 2;
    if (e == L".pdf") return 3;
    if (e == L".tbi") return 4;
    if (e == L".tif" || e == L".tiff") return 5;
    if (e == L".webp") return 7;
    const wchar_t* raws[] = {L".cr2", L".cr3", L".nef", L".arw", L".dng", L".raf",
                             L".orf", L".rw2", L".pef", L".srw", L".raw", L".nrw"};
    for (auto r : raws)
        if (e == r) return 6;
    return -1;
}

// 由同一张表生成文件对话框过滤模式
std::wstring BuildFilterPattern() {
    std::wstring s;
    for (size_t i = 0; i < sizeof(kSupportedExts) / sizeof(*kSupportedExts); ++i) {
        if (i) s += L';';
        s += L"*";
        s += kSupportedExts[i];
    }
    return s;
}

// 自然排序："第2张" 排在 "第10张" 之前
int NatCmp(const std::wstring& a, const std::wstring& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (iswdigit(a[i]) && iswdigit(b[j])) {
            size_t i2 = i, j2 = j;
            while (i2 < a.size() && iswdigit(a[i2])) i2++;
            while (j2 < b.size() && iswdigit(b[j2])) j2++;
            std::wstring na = a.substr(i, i2 - i), nb = b.substr(j, j2 - j);
            size_t za = na.find_first_not_of(L'0');
            size_t zb = nb.find_first_not_of(L'0');
            if (za == std::wstring::npos) na.clear(); else na = na.substr(za);
            if (zb == std::wstring::npos) nb.clear(); else nb = nb.substr(zb);
            if (na.size() != nb.size()) return na.size() < nb.size() ? -1 : 1;
            int c = na.compare(nb);
            if (c) return c < 0 ? -1 : 1;
            i = i2;
            j = j2;
            continue;
        }
        wchar_t ca = (wchar_t)towlower(a[i]), cb = (wchar_t)towlower(b[j]);
        if (ca != cb) return ca < cb ? -1 : 1;
        i++;
        j++;
    }
    if (i < a.size()) return 1;
    if (j < b.size()) return -1;
    return 0;
}

std::wstring BaseName(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

std::wstring DirName(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    if (s == std::wstring::npos) return L".";
    if (s == 0) return p.substr(0, 1);
    return p.substr(0, s);
}

}  // namespace

// ---- 皮肤配色 ----
namespace {

// Windows 应用主题：Personalize\AppsUseLightTheme 1=浅 0=深
bool SystemUsesDark() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD v = 1, sz = sizeof(v);
        if (RegQueryValueExW(hk, L"AppsUseLightTheme", nullptr, nullptr,
                             (BYTE*)&v, &sz) == ERROR_SUCCESS) {
            RegCloseKey(hk);
            return v == 0;
        }
        RegCloseKey(hk);
    }
    return false;
}

void SetLightPalette() {
    UI::kBg = RGB(255, 255, 255);
    UI::kBar = RGB(255, 255, 255);
    UI::kPanel = RGB(250, 250, 251);
    UI::kCanvas = RGB(255, 255, 255);
    UI::kStatus = RGB(255, 255, 255);
    UI::kBorder = RGB(233, 234, 236);
    UI::kText = RGB(43, 46, 51);
    UI::kTextBtn = RGB(88, 93, 101);
    UI::kTextDim = RGB(132, 137, 145);
    UI::kTextFaint = RGB(186, 189, 195);
    UI::kAccent = RGB(58, 132, 255);
    UI::kAccentHover = RGB(84, 150, 255);
    UI::kAccentPress = RGB(40, 112, 232);
    UI::kHover = RGB(240, 241, 243);
    UI::kPressed = RGB(228, 230, 234);
    UI::kActive = RGB(232, 240, 255);
    UI::kSelected = RGB(234, 242, 255);
    UI::kRowHover = RGB(245, 246, 248);
    UI::kThumbBg = RGB(242, 243, 246);
    UI::kCheckA = RGB(248, 248, 250);
    UI::kCheckB = RGB(240, 241, 244);
}

void SetDarkPalette() {
    UI::kBg = RGB(32, 33, 37);
    UI::kBar = RGB(37, 38, 42);
    UI::kPanel = RGB(43, 44, 49);
    UI::kCanvas = RGB(28, 29, 32);
    UI::kStatus = RGB(37, 38, 42);
    UI::kBorder = RGB(58, 60, 66);
    UI::kText = RGB(233, 235, 239);
    UI::kTextBtn = RGB(200, 204, 211);
    UI::kTextDim = RGB(150, 155, 163);
    UI::kTextFaint = RGB(104, 109, 117);
    UI::kAccent = RGB(74, 148, 255);
    UI::kAccentHover = RGB(104, 168, 255);
    UI::kAccentPress = RGB(56, 124, 230);
    UI::kHover = RGB(55, 57, 63);
    UI::kPressed = RGB(68, 71, 78);
    UI::kActive = RGB(38, 62, 100);
    UI::kSelected = RGB(36, 58, 94);
    UI::kRowHover = RGB(49, 51, 57);
    UI::kThumbBg = RGB(56, 58, 64);
    UI::kCheckA = RGB(64, 66, 72);
    UI::kCheckB = RGB(53, 55, 60);
}

}  // namespace

bool UI::IsDarkSkin(int mode) {
    if (mode == SKIN_DARK) return true;
    if (mode == SKIN_FOLLOW) return SystemUsesDark();
    return false;
}

bool UI::ApplySkin(int mode) {
    bool dark = IsDarkSkin(mode);
    if (dark) SetDarkPalette();
    else SetLightPalette();
    return dark;
}

ViewerApp& ViewerApp::Get() {
    static ViewerApp inst;
    return inst;
}

ViewerApp::~ViewerApp() { StopCadRender(); }

// 把命令行按引号切成参数
static void SplitArgs(const std::wstring& s, std::vector<std::wstring>& out) {
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == L' ') ++i;
        if (i >= s.size()) break;
        std::wstring a;
        if (s[i] == L'"') {
            ++i;
            while (i < s.size() && s[i] != L'"') a.push_back(s[i++]);
            if (i < s.size()) ++i;
        } else {
            while (i < s.size() && s[i] != L' ') a.push_back(s[i++]);
        }
        out.push_back(a);
    }
}

// 把解码结果存成 PNG（缩略图相关隐藏模式共用）
static bool SaveDibPng(const DIB32& d, const std::wstring& path) {
    if (d.w <= 0 || d.h <= 0 || d.bits.empty()) return false;
    CLSID pngClsid{};
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (!size) return false;
    auto* info = (Gdiplus::ImageCodecInfo*)malloc(size);
    if (!info) return false;
    Gdiplus::GetImageEncoders(num, size, info);
    for (UINT i = 0; i < num; i++)
        if (wcscmp(info[i].MimeType, L"image/png") == 0) pngClsid = info[i].Clsid;
    free(info);
    Gdiplus::Bitmap bmp(d.w, d.h, d.stride, PixelFormat32bppPARGB, (BYTE*)d.bits.data());
    return bmp.Save(path.c_str(), &pngClsid, nullptr) == Gdiplus::Ok;
}

// 资源管理器缩略图处理器：写/删注册表，免管理员（定义在文件末尾）
static int RegisterThumbProvider(bool install);
static bool ThumbProviderInstalled();

// ---------------- 自动更新 ----------------
namespace {

std::wstring UpdIniPath() {
    wchar_t dir[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dir))) return L"";
    std::wstring d = std::wstring(dir) + L"\\ApexPix";
    CreateDirectoryW(d.c_str(), nullptr);
    return d + L"\\settings.ini";
}

int UpdIniGet(const wchar_t* key, int def) {
    std::wstring p = UpdIniPath();
    if (p.empty()) return def;
    return (int)GetPrivateProfileIntW(L"Update", key, def, p.c_str());
}

void UpdIniSet(const wchar_t* key, long long v) {
    std::wstring p = UpdIniPath();
    if (p.empty()) return;
    wchar_t buf[64]{};
    swprintf_s(buf, L"%lld", v);  // wsprintf 不支持 %lld
    WritePrivateProfileStringW(L"Update", key, buf, p.c_str());
}

// 下载完成的消息载荷（线程 → 主线程）
struct UpdDone {
    bool ok = false;
    bool silent = false;
    wchar_t err[256]{};
    wchar_t path[MAX_PATH]{};
};

}  // namespace


int ViewerApp::Run(HINSTANCE hInst, const wchar_t* cmdLine) {
    inst_ = hInst;

    // 自动更新：新版本 exe 被拉起后在这里等旧进程退出、覆盖、重启
    if (cmdLine && wcsncmp(cmdLine, L"--apply-update ", 15) == 0)
        return Upd::RunApplyUpdate(cmdLine + 15);

    // 调试：IV_MOUSE_LOG=1 时把双击消息记到 %TEMP%\iv_mouse.log
    {
        wchar_t env[8]{};
        if (GetEnvironmentVariableW(L"IV_MOUSE_LOG", env, 8) && env[0] == L'1') {
            wchar_t tmp[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tmp);
            static std::wstring lp = std::wstring(tmp) + L"\\iv_mouse.log";
            g_mouseLog = lp.c_str();
            FILE* lf = _wfopen(g_mouseLog, L"wb");
            if (lf) fclose(lf);
        }
    }

    // 无界面自检：按缩略图尺寸解一张图，输出结果（排查列表缩略图空白）
    if (cmdLine && wcsncmp(cmdLine, L"--thumb-test ", 13) == 0) {
        std::wstring p = cmdLine + 13;
        while (!p.empty() && p.front() == L' ') p.erase(p.begin());
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        Gdiplus::GdiplusStartupInput gi0;
        ULONG_PTR tok0 = 0;
        Gdiplus::GdiplusStartup(&tok0, &gi0, nullptr);
        DIB32 d;
        bool ok = DecodeAnyFile(p, d, 144);
        bool okEmb = false, okShell = false;
        if (!ok) {
            okEmb = DecodeEmbeddedPreview(p, d, 144);
            if (!okEmb) okShell = ShellThumb(p, 144, d);
        }
        std::wstring note = LastSceneNote();
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring out = std::wstring(tmp) + L"\\iv_thumb.txt";
        FILE* f = _wfopen(out.c_str(), L"wb");
        if (f) {
            fprintf(f, "ok=%d w=%d h=%d emb=%d shell=%d note=%ls\n", ok ? 1 : 0, d.w, d.h,
                    okEmb ? 1 : 0, okShell ? 1 : 0, note.c_str());
            fclose(f);
        }
        return 0;
    }

    // 无界面自检：把四页设置算一遍布局，输出控件矩形，检查越界/重叠
    if (cmdLine && wcscmp(cmdLine, L"--settings-layout") == 0) {
        dpi_ = 96;
        ui_ = 1.0f;
        W_ = 1320;
        H_ = 860;
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring out = std::wstring(tmp) + L"\\image_viewer_layout.txt";
        FILE* f = _wfopen(out.c_str(), L"wb");
        if (f) {
            for (int t = 0; t < 5; t++) {
                setTab_ = t;
                LayoutSettings();
                int maxY = 0;
                int bad = 0;
                int limit = rcSetCard_.bottom - S(40);
                for (auto& it : setItems_) {
                    bool footer = (it.id == SETID_RESET_PAGE || it.id == SETID_RESET_ALL ||
                                   it.id == SETID_APPLY || it.id == SETID_CANCEL || it.id == SETID_OK);
                    if (footer) continue;
                    if (it.rc.bottom > maxY) maxY = it.rc.bottom;
                    if (it.rc.bottom > limit) bad++;
                }
                fprintf(f, "tab=%d items=%d maxY=%d footerOverlap=%d\n", t, (int)setItems_.size(),
                        maxY, bad);
                for (auto& it : setItems_) {
                    if (it.kind >= 9 && it.kind != 11 && it.kind != 14)
                        fprintf(f, "  kind=%d id=%d rect=%d,%d,%d,%d\n", it.kind, it.id, it.rc.left,
                                it.rc.top, it.rc.right, it.rc.bottom);
                }
            }
            fclose(f);
        }
        return 0;
    }

    if (cmdLine && wcscmp(cmdLine, L"--settings-dump") == 0) {
        LoadSettings();
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring out = std::wstring(tmp) + L"\\image_viewer_settings.txt";
        FILE* f = _wfopen(out.c_str(), L"wb");
        if (f) {
            fprintf(f,
                    "sidebarAuto=%d multiFrame=%d pointerPaging=%d rawFull=%d smartRotate=%d fsBg=%d "
                    "imageScale=%d folderFlow=%d animAuto=%d zoomHq=%d\n",
                    cfg_.sidebarAuto, cfg_.multiframe, cfg_.pointerPaging, cfg_.rawFull,
                    cfg_.smartRotate, cfg_.fsBg, cfg_.imageScale, cfg_.folderFlow, cfg_.animAuto,
                    cfg_.zoomHq);
            fprintf(f, "topMost=%d skin=%d multiWindow=%d rotateMode=%d psdMode=%d autoRename=%d dblAction=%d wheelOn=%d wheelMode=%d shotKey=%d\n",
                    cfg_.alwaysOnTop, cfg_.skin, cfg_.multiWindow, cfg_.rotateMode, cfg_.psdMode, cfg_.autoRename,
                    cfg_.dblAction, cfg_.wheelOn, cfg_.wheelMode, cfg_.shotKey);
            fprintf(f, "assocProtect=%d assocHint=%d assocRemember=%d badge=%d\n", cfg_.assocProtect,
                    cfg_.assocHint, cfg_.assocRemember, cfg_.badge);
            fprintf(f, "slideOrder=%d slideLoop=%d slideReverse=%d interval=%d effect=%d bg=%d\n",
                    cfg_.slideOrder, cfg_.slideLoop, cfg_.slideReverse, cfg_.slideInterval,
                    cfg_.slideEffect, cfg_.slideBg);
            fclose(f);
        }
        return 0;
    }

    Gdiplus::GdiplusStartupInput gi;
    if (Gdiplus::GdiplusStartup(&g_gdiToken, &gi, nullptr) != Gdiplus::Ok) return 1;

    // 隐藏模式：给资源管理器缩略图 DLL 调用，解一张图存 PNG
    //  3A 全能看图王.exe --thumb-png "<源文件>" "<输出.png>" [最大边长]
    if (cmdLine && wcsncmp(cmdLine, L"--thumb-png ", 12) == 0) {
        std::vector<std::wstring> a;
        SplitArgs(cmdLine + 12, a);
        if (a.size() < 2) return 2;
        int maxDim = a.size() > 2 ? _wtoi(a[2].c_str()) : 512;
        if (maxDim < 16) maxDim = 16;
        if (maxDim > 1024) maxDim = 1024;
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        DIB32 d;
        // 注意：这里绝不能走 ShellThumb，否则会回调到本 DLL 形成死循环
        if (!DecodeAnyFile(a[0], d, maxDim) && !DecodeEmbeddedPreview(a[0], d, maxDim)) return 1;
        return SaveDibPng(d, a[1]) ? 0 : 1;
    }

    // 隐藏模式：把一份 CorelDRAW 稿子的每一页各存一张 PNG（调试矢量渲染用）
    //  3A 全能看图王.exe --cdr-dump "<源文件>" "<输出目录>" [最大边长]
    if (cmdLine && wcsncmp(cmdLine, L"--cdr-dump ", 11) == 0) {
        std::vector<std::wstring> a;
        SplitArgs(cmdLine + 11, a);
        if (a.size() < 2) return 2;
        int maxDim = a.size() > 2 ? _wtoi(a[2].c_str()) : 1400;
        if (maxDim < 64) maxDim = 64;
        CreateDirectoryW(a[1].c_str(), nullptr);
        std::wstring logPath = a[1] + L"\\dump.txt";
        std::wstring figPath = a[1] + L"\\figs.txt";
        DeleteFileW(figPath.c_str());
        FILE* logf = _wfopen(logPath.c_str(), L"wb");
        int pages = 0;
        for (int pg = 0; pg < 64; ++pg) {
            DIB32 d;
            int pc = 0;
            if (!DecodeCdrFile(a[0], d, maxDim, pg, &pc)) break;
            pages = pc;
            wchar_t name[64];
            swprintf_s(name, L"%s\\page%d.png", a[1].c_str(), pg + 1);
            SaveDibPng(d, name);
            CdrDumpFigures(a[0], pg, figPath);
            if (logf) fprintf(logf, "page %d -> %dx%d (pc=%d)\n", pg + 1, d.w, d.h, pc);
            if (pg + 1 >= pc) break;
        }
        if (logf) {
            fprintf(logf, "pages=%d\n", pages);
            fclose(logf);
        }
        return 0;
    }

    // 隐藏模式：独立进程的 AiPhoto 下载窗口
    //  3A 全能看图王.exe --aiphoto-prompt    先问「没装 AiPhoto，要不要装」
    //  3A 全能看图王.exe --aiphoto-download  直接开始下载
    if (cmdLine && (wcscmp(cmdLine, L"--aiphoto-prompt") == 0 ||
                    wcscmp(cmdLine, L"--aiphoto-download") == 0)) {
        return RunAiPhotoDownloader(wcscmp(cmdLine, L"--aiphoto-prompt") == 0);
    }

    if (cmdLine && wcscmp(cmdLine, L"--wallmotion-download") == 0)
        return RunWallMotionDownloader();

    if (cmdLine && wcscmp(cmdLine, L"--dwg-download") == 0)
        return RunDwgPluginDownloader();

    // 隐藏模式：单独弹一次「下载安装 AiPhoto」窗口（验证进度窗与下载链路）
    if (cmdLine && wcscmp(cmdLine, L"--aiphoto-install") == 0) {
        InstallAiPhoto();
        return 0;
    }

    // 隐藏模式：拉一次 AiPhoto 安装包（验证「编辑」按钮的多线程下载链路）
    //  3A 全能看图王.exe --aiphoto-fetch [输出目录]
    if (cmdLine && wcsncmp(cmdLine, L"--aiphoto-fetch", 15) == 0) {
        std::vector<std::wstring> a;
        if (cmdLine[15] == L' ') SplitArgs(cmdLine + 15, a);
        auto pkg = Upd::FetchAiPhotoPkg();
        if (!pkg.ok) {
            Upd::Log(Tr(L"aiphoto-fetch: 取地址失败 %ls"), pkg.error.c_str());
            return 3;
        }
        std::wstring dir = a.empty() ? Upd::PackagesDir() : a[0];
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring path = dir + L"\\" + pkg.fileName;
        volatile LONG pct = 0;
        std::wstring err;
        Upd::Log(L"aiphoto-fetch: %ls size=%lld -> %ls", pkg.url.c_str(), pkg.size,
                 path.c_str());
        bool ok = Upd::DownloadMulti(pkg.url, path, &pct, &err, nullptr, 8);
        if (ok && !pkg.sha256.empty()) {
            std::wstring hex;
            if (Upd::Sha256File(path, &hex) && _wcsicmp(hex.c_str(), pkg.sha256.c_str()) != 0) {
                Upd::Log(Tr(L"aiphoto-fetch: sha256 不符 %ls != %ls"), hex.c_str(),
                         pkg.sha256.c_str());
                ok = false;
                err = Tr(L"sha256 不符");
            }
        }
        Upd::Log(L"aiphoto-fetch: %ls %ls (pct=%ld)", ok ? Tr(L"成功") : Tr(L"失败"), err.c_str(),
                 (long)pct);
        return ok ? 0 : 4;
    }

    // 隐藏模式：只走资源管理器缩略图（验证缩略图提供程序是否装好）
    if (cmdLine && wcsncmp(cmdLine, L"--shell-thumb ", 14) == 0) {        std::vector<std::wstring> a;
        SplitArgs(cmdLine + 14, a);
        if (a.size() < 2) return 2;
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        DIB32 d;
        if (!ShellThumb(a[0], 256, d)) return 1;
        return SaveDibPng(d, a[1]) ? 0 : 1;
    }

    if (cmdLine && (wcscmp(cmdLine, L"--register-thumbs") == 0 ||
                    wcscmp(cmdLine, L"--unregister-thumbs") == 0))
        return RegisterThumbProvider(wcscmp(cmdLine, L"--register-thumbs") == 0);

    // 无界面自检：把四页设置真正画一遍（离屏位图），验证绘制路径不崩
    if (cmdLine && wcscmp(cmdLine, L"--settings-paint") == 0) {
        dpi_ = 96;
        ui_ = 1.0f;
        W_ = 1320;
        H_ = 860;
        RebuildFonts();
        Gdiplus::Bitmap* canvas = new Gdiplus::Bitmap(W_, H_, PixelFormat32bppPARGB);
        {
            // 找 PNG 编码器
            CLSID pngClsid{};
            UINT num = 0, size = 0;
            Gdiplus::GetImageEncodersSize(&num, &size);
            if (size) {
                auto* info = (Gdiplus::ImageCodecInfo*)malloc(size);
                if (info) {
                    Gdiplus::GetImageEncoders(num, size, info);
                    for (UINT i = 0; i < num; i++)
                        if (wcscmp(info[i].MimeType, L"image/png") == 0) pngClsid = info[i].Clsid;
                    free(info);
                }
            }
            int drawn = 0;
            for (int t = 0; t < 5; t++) {
                setTab_ = t;
                setOpen_ = true;
                LayoutSettings();
                {
                    Gdiplus::Graphics g(canvas);
                    g.Clear(Gdiplus::Color(255, 16, 18, 22));
                    PaintSettings(g);
                }
                drawn += (int)setItems_.size();
                wchar_t tmp[MAX_PATH]{};
                GetTempPathW(MAX_PATH, tmp);
                wchar_t name[64];
                wsprintfW(name, L"settings_tab%d.png", t);
                canvas->Save((std::wstring(tmp) + L"\\" + name).c_str(), &pngClsid, nullptr);
            }
            delete canvas;
            wchar_t tmp[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tmp);
            std::wstring out = std::wstring(tmp) + L"\\image_viewer_paint.txt";
            FILE* f = _wfopen(out.c_str(), L"wb");
            if (f) {
                fprintf(f, "painted tabs=5 items=%d\n", drawn);
                fclose(f);
            }
        }
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // 「允许打开多个看图窗口」关闭时：单实例，把文件转给已开的窗口
    LoadSettings();
    if (!cfg_.multiWindow) {
        CreateMutexW(nullptr, FALSE, L"Local\\DoubaoImageViewerSingle");
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND other = FindWindowW(L"DoubaoImageViewer", nullptr);
            if (other) {
                if (cmdLine && *cmdLine) {
                    COPYDATASTRUCT cds{};
                    cds.dwData = 1;
                    cds.cbData = (DWORD)((wcslen(cmdLine) + 1) * sizeof(wchar_t));
                    cds.lpData = (void*)cmdLine;
                    SendMessageW(other, WM_COPYDATA, 0, (LPARAM)&cds);
                }
                ShowWindow(other, SW_RESTORE);
                SetForegroundWindow(other);
            }
            return 0;
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;  // 必须有 CS_DBLCLKS，否则收不到 WM_LBUTTONDBLCLK
    wc.lpfnWndProc = &ViewerApp::StaticWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"DoubaoImageViewer";
    RegisterClassExW(&wc);

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    UINT sysDpi = GetDpiForSystem() ? GetDpiForSystem() : 96;
    int ww = MulDiv(1320, (int)sysDpi, 96);
    int hh = MulDiv(860, (int)sysDpi, 96);
    int aw = work.right - work.left;
    int ah = work.bottom - work.top;
    if (aw > 0 && ww > aw - 60) ww = aw - 60;
    if (ah > 0 && hh > ah - 60) hh = ah - 60;

    hwnd_ = CreateWindowExW(0, L"DoubaoImageViewer", Tr(L"3A 全能看图王"),
                            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, CW_USEDEFAULT,
                            CW_USEDEFAULT, ww, hh, nullptr, nullptr, hInst, this);
    if (!hwnd_) return 1;

    if (cmdLine && *cmdLine) {
        std::wstring raw = cmdLine;
        bool wantSettings = raw.find(L"--settings") != std::wstring::npos;
        std::wstring p = raw;
        if (!p.empty() && p.front() == L'"') {
            size_t e = p.find(L'"', 1);
            p = p.substr(1, e == std::wstring::npos ? std::wstring::npos : e - 1);
        }
        if (!wantSettings && !p.empty()) OpenPath(p);
        if (wantSettings) PostMessageW(hwnd_, WM_APP + 21, 0, 0);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}

LRESULT CALLBACK ViewerApp::StaticWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    ViewerApp* self = nullptr;
    if (m == WM_NCCREATE) {
        auto cs = reinterpret_cast<CREATESTRUCTW*>(l);
        self = reinterpret_cast<ViewerApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = h;
    } else {
        self = reinterpret_cast<ViewerApp*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    if (self) return self->OnMessage(h, m, w, l);
    return DefWindowProcW(h, m, w, l);
}

void ViewerApp::OnCreate() {
    UpdateDpi(GetDpiForWindow(hwnd_));
    DragAcceptFiles(hwnd_, TRUE);
    LoadSettings();
    if (cfg_.shotKey) RegisterHotKey(hwnd_, 1, MOD_CONTROL | MOD_ALT, 'A' + cfg_.shotKeyChar);
    if (cfg_.alwaysOnTop)
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    ApplySkin();

    RECT r;
    GetWindowRect(hwnd_, &r);
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi)) {
        int w = r.right - r.left, h = r.bottom - r.top;
        int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2;
        int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - h) / 2;
        SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }

    ShowWindow(hwnd_, SW_SHOW);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    UpdateWindow(hwnd_);

    // 自动更新：先看有没有上次下好待安装的版本，再排一次延迟检查
    UpdLoadPending();
    updCheckTimer_ = SetTimer(hwnd_, 9, 3000, nullptr);
}

void ViewerApp::ApplySkin() {
    bool dark = UI::ApplySkin(cfg_.skin);
    if (hwnd_) {
        BOOL d = dark ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &d, sizeof(d));
        DwmSetWindowAttribute(hwnd_, 19, &d, sizeof(d));  // 旧版 Win10 属性号
    }
    Invalidate();
}

// ---------------------------------------------------------------------------
// 用 AiPhoto 编辑（github.com/autoaiai/AiPhoto）
// 按钮只对 AiPhoto 能打开的类型出现；点击时先找已安装的 AiPhoto.exe，
// 找到就带着当前文件启动（Electron 单实例会把文件转交给已开着的窗口），
// 没装就提示去 GitHub 下最新版。
// ---------------------------------------------------------------------------
namespace {

const wchar_t* const kAiPhotoUrl = L"https://github.com/autoaiai/AiPhoto/releases/latest";

// 「设置 → 关于」里的官网 / 交流群入口（正式地址定了直接改这两行）
const wchar_t* const kXpicSiteUrl = L"https://autoaiai.com/apexpix/";
const wchar_t* const kXpicSiteText = L"https://autoaiai.com/apexpix/";
const wchar_t* const kXpicGroupUrl = L"https://github.com/AutoAiAi/ApexPix/issues";
const wchar_t* const kXpicGroupText = Tr(L"问题反馈与功能建议：https://github.com/AutoAiAi/ApexPix/issues");

bool AiPhotoFileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// "D:\Program Files\AiPhoto\Uninstall AiPhoto.exe" /currentuser → D:\Program Files\AiPhoto
std::wstring AiPhotoDirOfCommand(std::wstring cmd) {
    size_t q1 = cmd.find(L'"');
    if (q1 != std::wstring::npos) {
        size_t q2 = cmd.find(L'"', q1 + 1);
        cmd = (q2 == std::wstring::npos) ? cmd.substr(q1 + 1) : cmd.substr(q1 + 1, q2 - q1 - 1);
    } else {
        size_t sp = cmd.find(L" /");
        if (sp != std::wstring::npos) cmd = cmd.substr(0, sp);
    }
    while (!cmd.empty() && (cmd.back() == L' ' || cmd.back() == L'\t')) cmd.pop_back();
    size_t slash = cmd.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return std::wstring();
    std::wstring dir = cmd.substr(0, slash);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    return dir;
}

// 某个根键下的卸载项里找 DisplayName 以 AiPhoto 开头的那一条
std::wstring AiPhotoFromUninstall(HKEY root, const wchar_t* sub) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ, &h) != ERROR_SUCCESS) return std::wstring();
    std::wstring found;
    for (DWORD i = 0; found.empty(); ++i) {
        wchar_t name[512]{};
        DWORD nlen = 512;
        if (RegEnumKeyExW(h, i, name, &nlen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        HKEY k = nullptr;
        if (RegOpenKeyExW(h, name, 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
        wchar_t disp[256]{};
        DWORD dsz = sizeof(disp), dtype = 0;
        bool match = RegQueryValueExW(k, L"DisplayName", nullptr, &dtype, (BYTE*)disp, &dsz) ==
                         ERROR_SUCCESS &&
                     dtype == REG_SZ && _wcsnicmp(disp, L"AiPhoto", 7) == 0;
        if (match) {
            std::wstring dir;
            wchar_t loc[512]{};
            DWORD lsz = sizeof(loc);
            if (RegQueryValueExW(k, L"InstallLocation", nullptr, nullptr, (BYTE*)loc, &lsz) == ERROR_SUCCESS)
                dir = loc;
            while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
            if (dir.empty()) {
                wchar_t un[1024]{};
                DWORD usz = sizeof(un);
                if (RegQueryValueExW(k, L"UninstallString", nullptr, nullptr, (BYTE*)un, &usz) == ERROR_SUCCESS)
                    dir = AiPhotoDirOfCommand(un);
            }
            if (!dir.empty()) {
                std::wstring exe = dir + L"\\AiPhoto.exe";
                if (AiPhotoFileExists(exe)) found = exe;
            }
        }
        RegCloseKey(k);
    }
    RegCloseKey(h);
    return found;
}

}  // namespace

bool ViewerApp::CanEditInAiPhoto() const {
    if (!doc_.Valid() || doc_.path.empty()) return false;
    size_t dot = doc_.path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = doc_.path.substr(dot + 1);
    for (auto& ch : ext) ch = (wchar_t)towlower(ch);

    // 与 AiPhoto 1.3.x 的 meta.ts 对齐：位图 / 相机 RAW / HEIF / PSD / PDF / 自有工程
    static const wchar_t* const kExts[] = {
        L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"webp", L"bmp", L"gif", L"tif", L"tiff",
        L"avif", L"svg",
        L"cr2", L"cr3", L"crw", L"nef", L"nrw", L"arw", L"srf", L"sr2", L"dng", L"raf",
        L"orf", L"rw2", L"pef", L"srw", L"raw", L"rwl", L"dcr", L"kdc", L"mrw", L"x3f",
        L"3fr", L"fff", L"iiq", L"mos", L"erf", L"mef", L"rwz", L"gpr", L"braw",
        L"heic", L"heif", L"hif", L"psd", L"pdf", L"aip"};
    for (auto e : kExts)
        if (ext == e) return true;
    return false;
}

std::wstring ViewerApp::FindAiPhoto() const {
    // 1) 卸载项（NSIS 安装器写 DisplayName=AiPhoto x.y.z；InstallLocation 常为空，
    //    目录从 UninstallString 里反推）
    std::wstring exe = AiPhotoFromUninstall(
        HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall");
    if (exe.empty())
        exe = AiPhotoFromUninstall(
            HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall");
    if (exe.empty())
        exe = AiPhotoFromUninstall(
            HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall");
    if (!exe.empty()) return exe;

    // 2) App Paths
    const wchar_t* appPathKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\AiPhoto.exe";
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        wchar_t buf[1024]{};
        DWORD sz = sizeof(buf);
        if (RegGetValueW(root, appPathKey, nullptr, RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS &&
            AiPhotoFileExists(buf))
            return buf;
    }

    // 3) 常见安装位置
    struct Cand {
        const wchar_t* env;
        const wchar_t* tail;
    };
    static const Cand cands[] = {
        {L"LOCALAPPDATA", L"\\Programs\\AiPhoto\\AiPhoto.exe"},
        {L"PROGRAMFILES", L"\\AiPhoto\\AiPhoto.exe"},
        {L"ProgramW6432", L"\\AiPhoto\\AiPhoto.exe"},
        {L"PROGRAMFILES(X86)", L"\\AiPhoto\\AiPhoto.exe"}};
    for (auto& c : cands) {
        wchar_t base[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableW(c.env, base, MAX_PATH);
        if (!n || n >= MAX_PATH) continue;
        std::wstring p = std::wstring(base) + c.tail;
        if (AiPhotoFileExists(p)) return p;
    }
    return std::wstring();
}

void ViewerApp::EditInAiPhoto() {
    if (!doc_.Valid() || doc_.path.empty()) return;
    std::wstring exe = FindAiPhoto();
    // 调试：XPIC_AIPHOTO_FORCE_INSTALL=1 时假装没装，用来走一遍下载安装流程
    if (getenv("XPIC_AIPHOTO_FORCE_INSTALTr(L")) exe.clear();
    if (exe.empty()) {
        // 不在本进程里下载：另起一个进程开下载窗口，关掉看图王也不影响下载
        if (!SpawnAiPhotoDownloader(true))
            MessageBoxW(hwnd_, L")没能启动 AiPhoto 下载窗口，请稍后重试。", Tr(L"用 AiPhoto 编辑"),
                        MB_OK | MB_ICONERROR);
        return;
    }
    std::wstring args = L"\"" + doc_.path + L"\"";
    HINSTANCE r = ShellExecuteW(hwnd_, L"open", exe.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32)
        MessageBoxW(hwnd_, Tr(L"启动 AiPhoto 失败，请确认安装是否完整。"), Tr(L"用 AiPhoto 编辑"),
                    MB_OK | MB_ICONERROR);
}

// ---------------------------------------------------------------------------
// 没装 AiPhoto → 现下现装
//   安装包地址：优先本机清单 F:\AiPhoto\installer\site\AiPhoto.json（可用环境变量
//   XPIC_AIPHOTO_JSON 指到别处），没有就查 GitHub releases/latest。
//   下载：8 线程 Range 分块并发（125MB 单连接会慢得离谱），下完校验 SHA-256，
//   然后直接拉起安装器；安装完再点「编辑」就能用。
// ---------------------------------------------------------------------------
namespace {

volatile LONG g_aiBusy = 0;
const wchar_t* const kAiDlClass = L"XPiCAiPhotoDownload";
enum {
    AI_ID_TITLE = 3001,
    AI_ID_BAR,
    AI_ID_PCT,
    AI_ID_HINT,
    AI_ID_CANCEL,
    AI_DLG_TIMER = 21,
    AI_DLG_DONE = WM_APP + 90
};

struct AiInstallTask {
    volatile LONG pct = 0;
    volatile LONG cancel = 0;
    volatile LONG64 total = 0;
    HWND dlg = nullptr;
    std::wstring path, err, runExe;
    bool ok = false;
    bool cancelled = false;
};

std::wstring HumanMB(long long bytes) {
    wchar_t b[64];
    wsprintfW(b, L"%.1f MB", (double)bytes / 1048576.0);
    return b;
}

void AiDlRefresh(HWND h, AiInstallTask* t) {
    HWND bar = GetDlgItem(h, AI_ID_BAR);
    HWND pct = GetDlgItem(h, AI_ID_PCT);
    LONG p = InterlockedCompareExchange(&t->pct, 0, 0);
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    if (bar) SendMessageW(bar, PBM_SETPOS, (WPARAM)p, 0);
    if (pct) {
        long long total = (long long)InterlockedCompareExchange64(&t->total, 0, 0);
        wchar_t buf[160];
        if (total > 0)
            wsprintfW(buf, Tr(L"%ld%%    已下载 %ls / %ls"), p, HumanMB(total * p / 100).c_str(),
                      HumanMB(total).c_str());
        else
            wsprintfW(buf, Tr(L"%ld%%    正在连接下载服务器…"), p);
        SetWindowTextW(pct, buf);
    }
}

LRESULT CALLBACK AiDlProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    AiInstallTask* t = (AiInstallTask*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
        case WM_CREATE: {
            CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
            t = (AiInstallTask*)cs->lpCreateParams;
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)t);
            t->dlg = h;
            HINSTANCE inst = GetModuleHandleW(nullptr);
            CreateWindowExW(0, L"STATIC", Tr(L"正在下载 AiPhoto 安装包…"),
                            WS_CHILD | WS_VISIBLE, 18, 16, 404, 22, h,
                            (HMENU)(INT_PTR)AI_ID_TITLE, inst, nullptr);
            CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                            WS_CHILD | WS_VISIBLE | PBS_SMOOTH, 18, 46, 404, 20, h,
                            (HMENU)(INT_PTR)AI_ID_BAR, inst, nullptr);
            CreateWindowExW(0, L"STATIC", Tr(L"0%    正在连接下载服务器…"),
                            WS_CHILD | WS_VISIBLE, 18, 74, 404, 20, h,
                            (HMENU)(INT_PTR)AI_ID_PCT, inst, nullptr);
            CreateWindowExW(0, L"STATIC", Tr(L"安装包约 125 MB，8 线程分块加速下载"),
                            WS_CHILD | WS_VISIBLE, 18, 100, 300, 20, h,
                            (HMENU)(INT_PTR)AI_ID_HINT, inst, nullptr);
            CreateWindowExW(0, L"BUTTON", Tr(L"取消"), WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                            322, 98, 100, 30, h, (HMENU)(INT_PTR)AI_ID_CANCEL, inst, nullptr);
            SetTimer(h, AI_DLG_TIMER, 120, nullptr);
            return 0;
        }
        case WM_TIMER:
            if (wp == AI_DLG_TIMER && t) {
                AiDlRefresh(h, t);
                return 0;
            }
            break;
        case WM_COMMAND:
            if (LOWORD(wp) == AI_ID_CANCEL && t) {
                InterlockedExchange(&t->cancel, 1);
                t->cancelled = true;
                EnableWindow(GetDlgItem(h, AI_ID_CANCEL), FALSE);
                SetWindowTextW(GetDlgItem(h, AI_ID_TITLE), Tr(L"正在取消…"));
                return 0;
            }
            break;
        case AI_DLG_DONE:
            if (!t) return 0;
            KillTimer(h, AI_DLG_TIMER);
            AiDlRefresh(h, t);
            DestroyWindow(h);
            return 0;
        case WM_CLOSE:
            if (t) {
                InterlockedExchange(&t->cancel, 1);
                t->cancelled = true;
            }
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void RegisterAiDlClass() {
    static bool done = false;
    if (done) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = AiDlProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = kAiDlClass;
    RegisterClassExW(&wc);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    done = true;
}

std::wstring SafeFileName(std::wstring name, const std::wstring& fallback) {
    std::wstring out;
    for (wchar_t c : name) {
        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' || c == L'"' ||
            c == L'<' || c == L'>' || c == L'|')
            out.push_back(L'_');
        else
            out.push_back(c);
    }
    if (out.empty() || out.size() > 120) return fallback;
    return out;
}

}  // namespace

void ViewerApp::InstallAiPhoto() {
    if (InterlockedCompareExchange(&g_aiBusy, 1, 0) != 0) {
        MessageBoxW(hwnd_, Tr(L"AiPhoto 安装包正在下载，请稍候。"), Tr(L"用 AiPhoto 编辑"),
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    RegisterAiDlClass();

    auto* t = new AiInstallTask();
    RECT rc{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (hwnd_) GetWindowRect(hwnd_, &rc);
    int w = S(460), hgt = S(178);
    int x = rc.left + ((rc.right - rc.left) - w) / 2;
    int y = rc.top + ((rc.bottom - rc.top) - hgt) / 2;
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, kAiDlClass,
                               Tr(L"安装 AiPhoto"), WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                               x, y, w, hgt, hwnd_, nullptr, GetModuleHandleW(nullptr), t);
    if (!dlg) {
        delete t;
        InterlockedExchange(&g_aiBusy, 0);
        return;
    }

    std::thread([t, dlg]() {
        auto pkg = Upd::FetchAiPhotoPkg();
        bool ok = false;
        if (!pkg.ok) {
            t->err = pkg.error.empty() ? Tr(L"获取安装包地址失败") : pkg.error;
        } else {
            std::wstring name = SafeFileName(pkg.fileName, L"AiPhoto-setup.exe");
            if (name.size() < 4 || _wcsicmp(name.c_str() + name.size() - 4, L".exe") != 0)
                name += L".exe";
            t->path = Upd::PackagesDir() + L"\\" + name;
            InterlockedExchange64(&t->total, pkg.size);
            Upd::Log(Tr(L"aiphoto: 下载 %ls -> %ls"), pkg.url.c_str(), t->path.c_str());
            ok = Upd::DownloadMulti(pkg.url, t->path, &t->pct, &t->err, &t->cancel, 16);
            if (ok && !pkg.sha256.empty()) {
                std::wstring hex;
                if (Upd::Sha256File(t->path, &hex)) {
                    if (_wcsicmp(hex.c_str(), pkg.sha256.c_str()) != 0) {
                        ok = false;
                        t->err = Tr(L"安装包校验失败（SHA-256 不一致），可能没下全，请重试。");
                        DeleteFileW(t->path.c_str());
                    }
                }
            }
            if (ok) t->runExe = t->path;
        }
        t->ok = ok;
        PostMessageW(dlg, AI_DLG_DONE, 0, 0);
    }).detach();

    MSG msg;
    while (IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    bool ok = t->ok;
    std::wstring err = t->err, run = t->runExe;
    bool cancelled = t->cancelled;
    delete t;
    InterlockedExchange(&g_aiBusy, 0);

    if (ok && !run.empty()) {
        HINSTANCE r = ShellExecuteW(hwnd_, L"open", run.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if ((INT_PTR)r <= 32) {
            MessageBoxW(hwnd_, Tr(L"安装包下载好了，但启动安装器失败，可在下载目录里手动运行。"),
                        Tr(L"安装 AiPhoto"), MB_OK | MB_ICONWARNING);
            std::wstring dir = Upd::PackagesDir();
            ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return;
    }
    if (cancelled) return;
    std::wstring local = Upd::AiPhotoLocalInstaller();
    std::wstring text = Tr(L"下载 AiPhoto 安装包失败。");
    if (!err.empty()) text += L"\n\n" + err;
    if (!local.empty()) {
        text += Tr(L"\n\n本机已有安装器，是否直接运行它？\n") + local;
        if (MessageBoxW(hwnd_, text.c_str(), Tr(L"安装 AiPhoto"), MB_YESNO | MB_ICONQUESTION) == IDYES)
            ShellExecuteW(hwnd_, L"open", local.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    MessageBoxW(hwnd_, text.c_str(), Tr(L"安装 AiPhoto"), MB_OK | MB_ICONWARNING);
}

void ViewerApp::UpdateDpi(UINT dpi) {
    if (!dpi) dpi = 96;
    dpi_ = dpi;
    ui_ = (float)dpi / 96.0f;
    RebuildFonts();
    Layout();
    Invalidate();
}

void ViewerApp::RebuildFonts() {
    if (!family_) {
        const wchar_t* names[] = {L"Microsoft YaHei UI", L"Microsoft YaHei", L"Segoe UI", L"Arial"};
        for (auto n : names) {
            auto* f = new Gdiplus::FontFamily(n);
            if (f->IsAvailable()) {
                family_ = f;
                break;
            }
            delete f;
        }
        if (!family_) family_ = new Gdiplus::FontFamily(L"Arial");
    }
    delete fBody_;
    delete fSmall_;
    delete fTiny_;
    delete fTitle_;
    delete fBold_;
    fBody_ = new Gdiplus::Font(family_, 13.0f * ui_, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    fSmall_ = new Gdiplus::Font(family_, 11.5f * ui_, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    fTiny_ = new Gdiplus::Font(family_, 10.5f * ui_, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    fTitle_ = new Gdiplus::Font(family_, 16.0f * ui_, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    fBold_ = new Gdiplus::Font(family_, 13.0f * ui_, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
}

void ViewerApp::Layout() {
    if (!hwnd_) return;
    RECT rc;
    GetClientRect(hwnd_, &rc);
    W_ = rc.right;
    H_ = rc.bottom;

    const int tbH = fullscreen_ ? 0 : S(46);    // 标题栏
    const int barH = fullscreen_ ? 0 : S(56);   // 底部工具条
    const int sideW = (!fullscreen_ && sidebar_) ? SideWidth() : 0;

    rcToolbar_ = {0, 0, W_, tbH};
    rcStatus_ = {0, H_, W_, H_};                // 状态栏已并入标题栏
    rcSide_ = {0, tbH, sideW, H_ - barH};
    rcCanvas_ = {sideW, tbH, W_, H_ - barH};
    rcSideSplit_ = {sideW - S(4), tbH, sideW + S(4), H_ - barH};  // 侧栏拖拽分隔条
    if (rcCanvas_.bottom < rcCanvas_.top) rcCanvas_.bottom = rcCanvas_.top;

    // ---------- 画布左右悬浮翻页箭头（全屏也保留） ----------
    buttons_.clear();
    SetRectEmpty(&rcBar_);
    {
        int d = S(64);
        int cy = (rcCanvas_.top + rcCanvas_.bottom) / 2 - d / 2;
        rcArrowL_ = {rcCanvas_.left + S(20), cy, rcCanvas_.left + S(20) + d, cy + d};
        rcArrowR_ = {rcCanvas_.right - S(20) - d, cy, rcCanvas_.right - S(20), cy + d};
    }
    LayoutFsBar();
    if (setOpen_) LayoutSettings();
    if (aboutOpen_) LayoutAbout();
    if (fullscreen_) return;

    // ---------- 标题栏：右侧窗口按钮 ----------
    int bw = S(46), bh = tbH;
    int rx = W_;
    auto addTitleBtn = [&](int id, int icon) {
        rx -= bw;
        Button b;
        b.id = id;
        b.icon = icon;
        b.rc = {rx, 0, rx + bw, bh};
        buttons_.push_back(b);
    };
    auto addTitleBtnT = [&](int id, int icon, const wchar_t* text, int tw) {  // 图标+文字
        rx -= tw;
        Button b;
        b.id = id;
        b.icon = icon;
        b.text = text ? text : L"";
        b.rc = {rx, 0, rx + tw, bh};
        buttons_.push_back(b);
    };
    addTitleBtn(B_CLOSE, IC_CLOSE);
    addTitleBtn(B_MAX, IsZoomed(hwnd_) ? IC_RESTORE : IC_MAXIMIZE);
    addTitleBtn(B_MIN, IC_MINUS);
    rx -= S(8);
    addTitleBtn(B_SHARE, IC_SHARE);
    addTitleBtn(B_MENU, IC_HAMBURGER);
    addTitleBtn(B_SKIN, IC_SKIN);   // 置顶右边：皮肤
    addTitleBtnT(B_WALLMOTION, IC_WALLMOTION, Tr(L"动态桌面"), S(108));  // 置顶与皮肤中间
    addTitleBtn(B_TOPMOST, IC_PIN);
    // 编辑：只在当前文件是 AiPhoto 支持的类型时出现（置顶/皮肤左侧）
    if (CanEditInAiPhoto()) addTitleBtnT(B_EDIT, IC_EDIT, Tr(L"编辑"), S(76));

    // ---------- 底部工具条：居中排布 ----------
    struct Item {
        int id;
        int icon;
        const wchar_t* text;
    };
    static const Item items[] = {
        {B_INFO, IC_INFO, L""},
        {B_ZOOM_RESET, IC_NONE, L"1:1"},
        {B_ZOOM_IN, IC_ZOOM_IN, L""},
        {B_ZOOM_OUT, IC_ZOOM_OUT, L""},
        {B_PREV, IC_CHEV_LEFT, L""},
        {B_NEXT, IC_CHEV_RIGHT, L""},
        {B_ROTATE_CCW, IC_ROT_LEFT, L""},
        {B_ROTATE, IC_ROTATE, L""},
        {B_DELETE, IC_TRASH, L""},
        {B_PRINT, IC_PRINT, L""},
        {B_MORE, IC_MORE, L""},
    };
    const int n = (int)(sizeof(items) / sizeof(items[0]));
    const int ibw = S(44), gap = S(6);
    const int total = n * ibw + (n - 1) * gap;
    int x0 = (W_ - total) / 2;
    int by = H_ - barH + (barH - S(42)) / 2;
    rcBar_ = {x0 - S(10), H_ - barH, x0 + total + S(10), H_};

    for (int i = 0; i < n; ++i) {
        Button b;
        b.id = items[i].id;
        b.icon = items[i].icon;
        b.text = items[i].text ? items[i].text : L"";
        b.round = true;
        b.rc = {x0 + i * (ibw + gap), by, x0 + i * (ibw + gap) + ibw, by + S(42)};
        buttons_.push_back(b);
    }

    // 右下角：收藏 / 所在文件夹
    {
        int cx = W_ - S(18);
        cx -= ibw;
        Button f;
        f.id = B_FAV;
        f.icon = IC_HEART;
        f.round = true;
        f.rc = {cx, by, cx + ibw, by + S(42)};
        buttons_.push_back(f);
        cx -= ibw + S(8);
        Button rv;
        rv.id = B_REVEAL;
        rv.icon = IC_FOLDER;
        rv.round = true;
        rv.rc = {cx, by, cx + ibw, by + S(42)};
        buttons_.push_back(rv);
    }

    // ---------- 多页 PDF：标题栏中间的「− 1/17 +」 ----------
    SetRectEmpty(&rcPdfPill_);
    SetRectEmpty(&rcPdfMinus_);
    SetRectEmpty(&rcPdfPlus_);
    if (cont_) {
        int ph2 = S(28);
        int pw2 = S(154);
        int px = (W_ - pw2) / 2;
        int py = (tbH - ph2) / 2;
        rcPdfPill_ = {px, py, px + pw2, py + ph2};
        rcPdfMinus_ = {px + S(3), py + S(3), px + S(33), py + ph2 - S(3)};
        rcPdfPlus_ = {px + pw2 - S(33), py + S(3), px + pw2 - S(3), py + ph2 - S(3)};
        ContClampScroll();
    }

    // 按钮状态
    for (auto& b : buttons_) {
        if (b.id == B_SIDEBAR) {
            b.toggle = true;
            b.active = sidebar_;
            b.enabled = files_.size() > 1 || PagesMode();
        }
        if (b.id == B_INFO) {
            b.toggle = true;
            b.active = infoOn_;
        }
        if (b.id == B_TOPMOST) {
            b.toggle = true;
            b.active = cfg_.alwaysOnTop;
        }
        if (b.id == B_SKIN) {
            b.toggle = true;
            b.active = UI::IsDarkSkin(cfg_.skin);
        }
        if (b.id == B_EDIT) b.enabled = doc_.Valid();
        if (b.id == B_FAV) {
            b.active = faved_;
            b.icon = faved_ ? IC_HEART_ON : IC_HEART;
            b.enabled = doc_.Valid();
        }
        if (b.id == B_PREV || b.id == B_NEXT) b.enabled = files_.size() > 1 || PagesMode();
        if (b.id == B_ZOOM_OUT || b.id == B_ZOOM_RESET || b.id == B_ZOOM_IN || b.id == B_PRINT ||
            b.id == B_SHARE)
            b.enabled = doc_.Valid();
        if (b.id == B_DELETE) b.enabled = sel_ >= 0 && !PagesMode();
        // 连续阅读时不再旋转/裁剪单页
        if (cont_ && (b.id == B_ROTATE || b.id == B_ROTATE_CCW || b.id == B_CROP)) b.enabled = false;
    }

    // CAD 矢量工具条（画布左上角）：放大 / 缩小 / 适应 / 1:1 / 测量 / 清除
    SetRectEmpty(&rcCadBar_);
    for (int i = 0; i < 6; ++i) SetRectEmpty(&rcCadBtn_[i]);
    if (cad_) {
        static const int kw[6] = {44, 44, 56, 48, 56, 56};
        int pad = S(6), gap = S(4);
        int total = pad * 2;
        for (int i = 0; i < 6; ++i) total += S(kw[i]) + (i ? gap : 0);
        int bh = S(36);
        int bx = rcCanvas_.left + S(14), by = rcCanvas_.top + S(14);
        rcCadBar_ = {bx, by, bx + total, by + bh};
        int x = bx + pad;
        for (int i = 0; i < 6; ++i) {
            rcCadBtn_[i] = {x, by + S(4), x + S(kw[i]), by + bh - S(4)};
            x += S(kw[i]) + gap;
        }
    }

    // EXIF 浮层区域（画布右侧）
    rcInfo_ = {rcCanvas_.right - S(12) - S(320), rcCanvas_.top + S(12), rcCanvas_.right - S(12),
               rcCanvas_.bottom - S(12)};

    // 侧栏右上角：关闭按钮；排序按钮只在多文件列表出现
    rcSideClose_ = {rcSide_.right - S(14) - S(22), rcSide_.top + S(9), rcSide_.right - S(14),
                    rcSide_.top + S(31)};
    if (PagesMode() || files_.size() <= 1) {
        SetRectEmpty(&rcSortBtn_);
    } else {
        rcSortBtn_ = {rcSideClose_.left - S(8) - S(78), rcSide_.top + S(9), rcSideClose_.left - S(8),
                      rcSide_.top + S(31)};
    }
    // 页面 / 书签 两个页签（有书签才出现）
    if (!bookmarks_.empty()) {
        int ty = rcSide_.top + S(54);
        rcSideTabA_ = {rcSide_.left + S(12), ty, rcSide_.left + S(12) + S(62), ty + S(26)};
        rcSideTabB_ = {rcSideTabA_.right + S(6), ty, rcSideTabA_.right + S(6) + S(62), ty + S(26)};
    } else {
        SetRectEmpty(&rcSideTabA_);
        SetRectEmpty(&rcSideTabB_);
    }
    UpdLayout();
}

// 全屏底部浮动工具条：按内容宽度居中排布
void ViewerApp::LayoutFsBar() {
    fsButtons_.clear();
    rcFsBar_ = {0, 0, 0, 0};
    if (!fullscreen_) return;
    if (!doc_.Valid()) return;

    struct Item {
        int id;
        int icon;
        const wchar_t* text;
        bool divider;
    };
    static const Item items[] = {
        {B_INFO, IC_INFO, L"", false},
        {B_NONE, 0, nullptr, true},
        {B_FIT, IC_FIT, L"", false},
        {B_ZOOM_RESET, IC_NONE, L"1:1", false},
        {B_ZOOM_OUT, IC_ZOOM_OUT, L"", false},
        {B_ZOOM_IN, IC_ZOOM_IN, L"", false},
        {B_PREV, IC_PREV_CIRCLE, L"", false},
        {B_NEXT, IC_NEXT_CIRCLE, L"", false},
        {B_ROTATE_CCW, IC_ROT_LEFT, L"", false},
        {B_ROTATE, IC_ROTATE, L"", false},
        {B_DELETE, IC_TRASH, L"", false},
        {B_CROP, IC_CROP, L"", false},
        {B_NONE, 0, nullptr, true},
        {B_REVEAL, IC_FOLDER, L"", false},
        {B_FULLSCREEN, IC_COLLAPSE, L"", false},
    };

    int btnW = S(40), txtW = S(46), divW = S(15), gap = S(2), pad = S(14);
    int total = pad * 2;
    for (const auto& it : items) total += (it.divider ? divW : (it.text && *it.text ? txtW : btnW)) + gap;
    total -= gap;

    int h = S(56);
    int x0 = (W_ - total) / 2;
    if (x0 < S(12)) x0 = S(12);
    int y0 = H_ - S(20) - h;
    if (y0 < 0) y0 = 0;
    rcFsBar_ = {x0, y0, x0 + total, y0 + h};

    int x = x0 + pad;
    int cy = y0 + (h - S(40)) / 2;
    for (const auto& it : items) {
        int w = it.divider ? divW : (it.text && *it.text ? txtW : btnW);
        if (it.divider) {
            Button b;
            b.id = B_NONE;
            b.rc = {x, y0 + S(14), x + divW, y0 + h - S(14)};
            fsButtons_.push_back(b);
        } else {
            Button b;
            b.id = it.id;
            b.icon = it.icon;
            b.text = it.text ? it.text : L"";
            b.round = true;
            b.rc = {x, cy, x + w, cy + S(40)};
            b.enabled = true;
            if (b.id == B_PREV || b.id == B_NEXT) b.enabled = files_.size() > 1 || PagesMode();
            if (b.id == B_DELETE) b.enabled = sel_ >= 0;
            if (b.id == B_INFO) b.active = infoOn_;
            fsButtons_.push_back(b);
        }
        x += w + gap;
    }
}

void ViewerApp::ApplyTitle() {
    std::wstring t = Tr(L"3A 全能看图王");
    if (!doc_.path.empty()) t += L" — " + BaseName(doc_.path);
    else if (!folder_.empty()) t += L" — " + BaseName(folder_);
    SetWindowTextW(hwnd_, t.c_str());
}

void ViewerApp::OnSize(int w, int h) {
    (void)w;
    (void)h;
    Layout();
    if (fit_) FitView();
    else if (cad_) ScheduleDisplayCache();
    Invalidate();
}

void ViewerApp::OnPaint() {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd_, &ps);
    RECT rc;
    GetClientRect(hwnd_, &rc);
    int w = rc.right > 0 ? rc.right : 1;
    int h = rc.bottom > 0 ? rc.bottom : 1;

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    {
        Gdiplus::Graphics g(mem);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        PaintFrame(g, w, h);
    }
    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd_, &ps);
}

LRESULT ViewerApp::OnMessage(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    (void)h;
    switch (m) {
        case WM_CREATE:
            OnCreate();
            return 0;
        case WM_SIZE:
            OnSize(LOWORD(lp), HIWORD(lp));
            return 0;
        case WM_PAINT:
            OnPaint();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE:
            OnMouseMove(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_MOUSELEAVE:
            OnMouseLeave();
            return 0;
        case WM_NCMOUSEMOVE:
            // 光标移到标题栏空白/边框上时清掉按钮悬停态
            if (hover_ != B_NONE && !fullscreen_) {
                POINT np{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &np);
                bool onBtn = false;
                for (const auto& b : buttons_)
                    if (PtInRect(&b.rc, np)) { onBtn = true; break; }
                if (!onBtn) {
                    hover_ = B_NONE;
                    Invalidate();
                }
            }
            break;
        case WM_LBUTTONDOWN:
            if (g_mouseLog) {
                FILE* lf = _wfopen(g_mouseLog, L"a");
                if (lf) { fprintf(lf, "DOWN %d,%d\n", (int)GET_X_LPARAM(lp), (int)GET_Y_LPARAM(lp)); fclose(lf); }
            }
            OnLButtonDown(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_LBUTTONUP:
            OnLButtonUp(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_LBUTTONDBLCLK: {
            if (g_mouseLog) {
                FILE* lf = _wfopen(g_mouseLog, L"a");
                if (lf) { fprintf(lf, "DBLCLK %d,%d doc=%d\n", (int)GET_X_LPARAM(lp), (int)GET_Y_LPARAM(lp), doc_.Valid() ? 1 : 0); fclose(lf); }
            }
            OnDblClick(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        }
        case WM_RBUTTONDOWN:
            OnRButtonDown(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_TIMER:
            if (wp == 1) {
                OnAnimTimer();
                return 0;
            }
            if (wp == 2) {
                OnSlideTimer();
                return 0;
            }
            if (wp == 3) {
                ContTick();
                return 0;
            }
            if (wp == 4) {  // 缩放停稳后按需提升 PDF 矢量页分辨率
                KillTimer(hwnd_, 4);
                hqTimer_ = 0;
                UpgradeVectorResolution();
                BuildDisplayCache();
                BuildCadCache();
                return 0;
            }
            if (wp == 9) {  // 启动后延迟自动检查更新
                KillTimer(hwnd_, 9);
                updCheckTimer_ = 0;
                // 每次启动都检查最新版本（只查 GitHub releases/latest，开销很小），
                // 保证有更新时总是能升到最新版。
                StartUpdateCheck(false);
                return 0;
            }
            if (wp == 10) {  // 下载进度刷新
                if (updState_ == 3) Invalidate();
                return 0;
            }
            break;
        case WM_HOTKEY:
            if (wp == 1) {
                CaptureScreen();
                return 0;
            }
            break;
        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)wp;
            SetTextColor(dc, UI::kText);
            SetBkColor(dc, UI::kBg);
            static HBRUSH br = nullptr;
            static COLORREF lastBg = 0xFFFFFFFF;
            if (!br || lastBg != UI::kBg) {
                if (br) DeleteObject(br);
                br = CreateSolidBrush(UI::kBg);
                lastBg = UI::kBg;
            }
            return (LRESULT)br;
        }
        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd_, &pt);
            OnWheel(pt.x, pt.y, GET_WHEEL_DELTA_WPARAM(wp));
            return 0;
        }
        case WM_KEYDOWN:
            OnKeyDown(wp, (GetKeyState(VK_CONTROL) & 0x8000) != 0);
            return 0;
        case WM_CHAR:
            if (pdfPrintOpen_) {
                PdfPrintOnChar((wchar_t)wp);
                return 0;
            }
            break;
        case WM_DROPFILES:
            OnDrop(reinterpret_cast<HDROP>(wp));
            return 0;
        case WM_COPYDATA: {
            auto cds = reinterpret_cast<COPYDATASTRUCT*>(lp);
            if (cds && cds->dwData == 1 && cds->lpData) {
                std::wstring p((const wchar_t*)cds->lpData);
                if (!p.empty()) OpenPath(p);
            }
            return TRUE;
        }
        case WM_APP_THUMB:
            OnThumbTick();
            return 0;
        case WM_APP + 51:
            ApplyCadCacheResult();
            return 0;
        case WM_APP + 21:  // 命令行 --settings：直接打开设置
            OpenSettings();
            return 0;
        case WM_APP + 30:  // 延后打开文件对话框（空状态双击）
            if (g_mouseLog) {
                FILE* lf = _wfopen(g_mouseLog, L"a");
                if (lf) { fprintf(lf, "WM_APP+30 -> OpenFileDialog\n"); fclose(lf); }
            }
            OpenFileDialog();
            return 0;
        case WM_APP + 40: {  // 检查更新结果（后台线程投递）
            auto* r = reinterpret_cast<Upd::Latest*>(lp);
            InterlockedExchange(&updBusy_, 0);
            UpdIniSet(L"LastCheck", (long long)time(nullptr));
            if (!r) return 0;
            Upd::Log(Tr(L"ui: 检查结果 ok=%d 新版本=%d ver=%ls manual=%d"), r->ok ? 1 : 0,
                     r->hasUpdate ? 1 : 0, r->version.c_str(), updManual_ ? 1 : 0);
            const bool manual = updManual_;
            // 启动时恢复了上次下载的安装包：先和远端最新版本对比，绝不装旧包
            if (updPending_) {
                if (!r->ok) {
                    if (!updPackage_.empty() &&
                        GetFileAttributesW(updPackage_.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        updPending_ = false;
                        updTries_ = 1;
                        UpdSavePending();
                        delete r;
                        PostMessageW(hwnd_, WM_APP + 42, 0, 0);  // 离线时安装包仍可用
                        return 0;
                    }
                    UpdClearPending();
                    updPending_ = false;
                } else if (!r->noRelease && r->hasUpdate &&
                           Upd::CompareVersion(updVersion_, r->version) == 0) {
                    // 已下载的正好是最新版本：直接静默安装
                    updPending_ = false;
                    updTries_ = 1;
                    UpdSavePending();
                    delete r;
                    PostMessageW(hwnd_, WM_APP + 42, 0, 0);
                    return 0;
                } else {
                    // 远端已有更新版本（或当前已是最新）：丢弃旧包，直接下载最新版
                    std::wstring oldPkg = updPackage_;
                    if (!oldPkg.empty() && oldPkg.find(L"://") == std::wstring::npos)
                        DeleteFileW(oldPkg.c_str());
                    UpdClearPending();
                    updPending_ = false;
                    updVersion_.clear();
                    updPackage_.clear();
                    updFileName_.clear();
                    updInstaller_ = false;
                    updTries_ = 0;
                }
            }
            if (!r->ok) {
                if (manual) {
                    updState_ = 6;
                    updError_ = r->error.empty() ? Tr(L"检查更新失败") : r->error;
                } else {
                    updState_ = 0;  // 自动检查出错也不打扰
                }
            } else if (r->noRelease) {
                updState_ = manual ? 5 : 0;
                updVersion_.clear();
                updNotes_.clear();
            } else if (!r->hasUpdate) {
                updState_ = manual ? 5 : 0;  // 自动检查不打扰
                updVersion_ = r->version;
                updNotes_.clear();
            } else {
                updVersion_ = r->version;
                updNotes_ = r->notes;
                updPackage_ = r->url;
                updFileName_ = r->fileName;
                updInstaller_ = r->installer;
                if (manual) {
                    updState_ = 2;
                } else {
                    // 自动发现新版本：显示更新提示和下载进度，下载完成后仍自动静默安装
                    updState_ = 3;
                    Upd::Log(Tr(L"ui: 发现新版本 %ls，后台下载并显示进度"), r->version.c_str());
                    StartUpdateDownload(true);
                }
            }
            delete r;
            UpdLayout();
            Invalidate();
            return 0;
        }
        case WM_APP + 41: {  // 下载结果
            auto* d = reinterpret_cast<UpdDone*>(lp);
            if (updTimer_) {
                KillTimer(hwnd_, 10);
                updTimer_ = 0;
            }
            InterlockedExchange(&updBusy_, 0);
            if (d) {
                if (d->ok) {
                    updPackage_ = d->path;
                    UpdSavePending();
                    if (d->silent) {
                        // 后台更新：下完立即静默安装并重启到新版本
                        Upd::Log(Tr(L"ui: 后台下载完成 %ls，立即静默安装"), d->path);
                        delete d;
                        d = nullptr;
                        ApplyUpdateNow(true);
                        return 0;
                    } else {
                        updState_ = 4;
                        Upd::Log(Tr(L"ui: 下载完成 %ls"), d->path);
                    }
                } else {
                    if (d->silent) {
                        updError_ = d->err[0] ? d->err : Tr(L"下载失败");
                        updState_ = 6;
                        Upd::Log(Tr(L"ui: 后台下载失败 %ls"), updError_.c_str());
                    } else {
                        updState_ = 6;
                        updError_ = d->err[0] ? d->err : Tr(L"下载失败");
                        Upd::Log(Tr(L"ui: 下载失败 %ls"), updError_.c_str());
                    }
                }
                delete d;
            }
            UpdLayout();
            Invalidate();
            return 0;
        }
        case WM_APP + 42:  // 启动时静默安装已下载的新版本
            Upd::Log(Tr(L"ui: 静默安装"));
            ApplyUpdateNow(true);
            return 0;
        case WM_NCCALCSIZE: {
            // 无边框：客户区覆盖整个窗口
            if (wp) {
                auto p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
                if (IsZoomed(hwnd_)) {
                    int fx = GetSystemMetrics(SM_CXSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                    int fy = GetSystemMetrics(SM_CYSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                    p->rgrc[0].left += fx;
                    p->rgrc[0].right -= fx;
                    p->rgrc[0].top += fy;
                    p->rgrc[0].bottom -= fy;
                }
            }
            return 0;
        }
        case WM_NCHITTEST: {
            if (fullscreen_) return HTCLIENT;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            RECT wr;
            GetWindowRect(hwnd_, &wr);
            int x = pt.x - wr.left;
            int y = pt.y - wr.top;
            int edge = S(6);
            if (!IsZoomed(hwnd_)) {
                bool L = x < edge, R = x >= W_ - edge, T = y < edge, B = y >= H_ - edge;
                if (T && L) return HTTOPLEFT;
                if (T && R) return HTTOPRIGHT;
                if (B && L) return HTBOTTOMLEFT;
                if (B && R) return HTBOTTOMRIGHT;
                if (L) return HTLEFT;
                if (R) return HTRIGHT;
                if (T) return HTTOP;
                if (B) return HTBOTTOM;
            }
            if (pdfPrintOpen_ || cadPrintOpen_ || printOpen_ || aboutOpen_ || setOpen_)
                return HTCLIENT;  // 覆盖层弹窗顶部有控件，不能按标题栏拖动拦截
            if (y < rcToolbar_.bottom) {
                POINT c{x, y};
                for (const auto& b : buttons_)
                    if (b.enabled && PtInRect(&b.rc, c)) return HTCLIENT;
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_GETMINMAXINFO: {
            auto mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = S(760);
            mmi->ptMinTrackSize.y = S(560);
            return 0;
        }
        case WM_DPICHANGED: {
            UINT nd = HIWORD(wp);
            auto r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            UpdateDpi(nd);
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd_);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int ViewerApp::HitTest(int x, int y) const {
    POINT p{x, y};
    // 画布左右悬浮箭头（全屏也响应，双击此处也不切全屏）
    const bool hasArrows = doc_.Valid() && !cropOn_ && (files_.size() > 1 || PagesMode());
    if (fullscreen_) {
        if (fsShow_) {
            for (const auto& b : fsButtons_)
                if (b.id != B_NONE && b.enabled && PtInRect(&b.rc, p)) return b.id;
        }
        if (hasArrows) {
            if (PtInRect(&rcArrowL_, p)) return B_PREV;
            if (PtInRect(&rcArrowR_, p)) return B_NEXT;
        }
        return B_NONE;
    }
    for (const auto& b : buttons_) {
        if (b.enabled && PtInRect(&b.rc, p)) return b.id;
    }
    // 画布左右悬浮箭头
    if (hasArrows && !setOpen_) {
        if (PtInRect(&rcArrowL_, p)) return B_PREV;
        if (PtInRect(&rcArrowR_, p)) return B_NEXT;
    }
    return B_NONE;
}

const Button* ViewerApp::FindButton(int id) const {
    for (const auto& b : buttons_)
        if (b.id == id) return &b;
    return nullptr;
}

void ViewerApp::OnMouseMove(int x, int y) {
    if (!tracking_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&tme);
        tracking_ = true;
    }

    if (cadPrintOpen_) {  // CAD「打印图纸」窗口
        if (cadPrintDragging_) {
            if (cadPrintDragMode_ == 1) {
                cadPrintPanX_ += (float)(x - cadPrintDragLast_.x);
                cadPrintPanY_ += (float)(y - cadPrintDragLast_.y);
                cadPrintDragLast_ = {x, y};
                Invalidate();
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return;
            }
            if (cadPrintDragMode_ == 2) {
                float factor = std::pow(1.01f, (float)(cadPrintDragStart_.y - y));
                float target = std::max(0.25f, std::min(8.0f, cadPrintDragZoom0_ * factor));
                float ratio = target / std::max(0.01f, cadPrintViewZoom_);
                if (std::fabs(ratio - 1.0f) > 1e-4f) CadPrintZoomAt(cadPrintDragStart_.x, cadPrintDragStart_.y, ratio);
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                return;
            }
            if (cadPrintDragMode_ == 3) {
                cadPrintBoxEnd_ = {x, y};
                Invalidate();
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                return;
            }
        }
        int hv = CadPrintHitTest(x, y);
        if (hv != cadPrintHover_) {
            cadPrintHover_ = hv;
            Invalidate();
        }
        POINT p{x, y};
        if (hv) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return;
        }
        if (cadPrintPop_ >= 0 && PtInRect(&cadPrintPopRc_, p)) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return;
        }
        if (y < cadPrintWsTop_) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return;
        }
        if (cadPrintTool_ == 1 || cadPrintTool_ == 2) SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        else SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        return;
    }

    if (pdfPrintOpen_) {  // PDF 打印设置弹窗
        if (pdfPrintDragging_) {
            int nx = x - pdfPrintDragOff_.x;
            int ny = y - pdfPrintDragOff_.y;
            int maxX = std::max(0, W_ - pdfPrintDlgW_);
            int maxY = std::max(0, H_ - pdfPrintDlgH_);
            if (nx < 0) nx = 0;
            if (nx > maxX) nx = maxX;
            if (ny < 0) ny = 0;
            if (ny > maxY) ny = maxY;
            pdfPrintDlgX_ = nx;
            pdfPrintDlgY_ = ny;
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            Invalidate();
            return;
        }
        int lx = x - pdfPrintDlgX_, ly = y - pdfPrintDlgY_;
        int hv = 0;
        if (lx >= 0 && ly >= 0 && lx < pdfPrintDlgW_ && ly < pdfPrintDlgH_)
            hv = PdfPrintHitTest(lx, ly);
        if (hv != pdfPrintHover_) {
            pdfPrintHover_ = hv;
            Invalidate();
        }
        if (hv == 7 || hv == 13 || hv == 26) SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
        else if (hv == 61) SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        else if (hv) SetCursor(LoadCursorW(nullptr, IDC_HAND));
        else SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return;
    }

    if (printOpen_) {  // 打印预览里只认自己的按钮
        int hv = PrintHitTest(x, y);
        if (hv != printHover_) {
            printHover_ = hv;
            Invalidate();
        }
        SetCursor(LoadCursorW(nullptr, hv ? IDC_HAND : IDC_ARROW));
        return;
    }

    if (aboutOpen_) {
        int hv = AboutHitTest(x, y);
        if (hv != aboutHover_) {
            aboutHover_ = hv;
            Invalidate();
        }
        SetCursor(LoadCursorW(nullptr, hv ? IDC_HAND : IDC_ARROW));
        return;
    }

    if (sideDrag_) {  // 拖拽侧栏分隔条
        int nw = x;
        int hi = W_ / 2;
        if (hi > S(560)) hi = S(560);
        if (nw < S(180)) nw = S(180);
        if (nw > hi) nw = hi;
        if (nw != SideWidth()) {
            sideWidth_ = nw;
            Layout();
            Invalidate();
        }
        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
        return;
    }

    if (setOpen_) {
        int hv = FindSetting(x, y);
        if (hv != setHover_) {
            setHover_ = hv;
            Invalidate();
        }
        POINT p{x, y};
        bool onCard = PtInRect(&rcSetCard_, p) != 0;
        SetCursor(LoadCursorW(nullptr, (hv != SETID_NONE || onCard) ? IDC_HAND : IDC_ARROW));
        return;
    }

    if (updState_ != 0) {  // 更新卡片上的按钮
        int hv = UpdHitTest(x, y);
        if (hv != updHover_) {
            updHover_ = hv;
            Invalidate();
        }
        if (hv) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return;
        }
    }

    if (cropDragging_) {
        POINT p{x, y};
        if (p.x < rcCanvas_.left) p.x = rcCanvas_.left;
        if (p.x > rcCanvas_.right) p.x = rcCanvas_.right;
        if (p.y < rcCanvas_.top) p.y = rcCanvas_.top;
        if (p.y > rcCanvas_.bottom) p.y = rcCanvas_.bottom;
        cropB_ = p;
        cropHasSel_ = true;
        InvalidateCanvas();
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return;
    }

    if (dragging_ && doc_.Valid()) {
        if (cont_) {
            contScroll_ = dragScroll_ - (float)(y - dragOrigin_.y);
            contPanX_ = dragPanX_ + (float)(x - dragOrigin_.x);
            ContClampScroll();
            ContSyncPage();
            InvalidateCanvas();
            return;
        }
        panX_ = dragPanX_ + (float)(x - dragOrigin_.x);
        panY_ = dragPanY_ + (float)(y - dragOrigin_.y);
        ClampPan();
        if (cad_) InvalidateCanvas();
        else Invalidate();
        return;
    }

    if (cad_) {
        POINT pc{x, y};
        bool onCanvas = PtInRect(&rcCanvas_, pc) != 0;
        if (onCanvas) {
            double wx = 0, wy = 0;
            if (CadScreenToWorld(x, y, wx, wy)) {
                cadCurX_ = wx;
                cadCurY_ = wy;
                cadHasCur_ = true;
            }
        }
        int ch = CadHitTest(x, y);
        if (ch != cadHover_) {
            cadHover_ = ch;
            Invalidate();
        }
        if (ch) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return;
        }
        if (cadMeasureOn_ && onCanvas) {
            if (cadHasCur_) {
                double cx = 0, cy = 0, sc = 1;
                int bw = 0, bh = 0;
                CadSceneInfo(*cad_, &cx, &cy, &sc, &bw, &bh);
                double tol = 12.0 / std::max(1e-9, sc * (double)zoom_);
                double sx = 0, sy = 0;
                if (CadSceneSnap(*cad_, cadCurX_, cadCurY_, tol, &sx, &sy)) {
                    cadSnapActive_ = true;
                    cadSnapX_ = sx; cadSnapY_ = sy;
                    cadCurX_ = sx; cadCurY_ = sy;
                } else {
                    cadSnapActive_ = false;
                }
            } else {
                cadSnapActive_ = false;
            }
            InvalidateCanvas();
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return;
        } else {
            cadSnapActive_ = false;
        }
    }

    int hv = HitTest(x, y);
    int row = RowAt(x, y);
    POINT p{x, y};
    bool onCanvas = PtInRect(&rcCanvas_, p) != 0;
    int pdfHover = 0;
    if (cont_) {
        if (PtInRect(&rcPdfMinus_, p)) pdfHover = 1;
        else if (PtInRect(&rcPdfPlus_, p)) pdfHover = 2;
    }
    bool onSort = sidebar_ && !fullscreen_ && !PagesMode() && PtInRect(&rcSortBtn_, p) != 0;
    int sh = 0;
    if (sidebar_ && !fullscreen_) {
        if (PtInRect(&rcSideClose_, p)) sh = 1;
        else if (!bookmarks_.empty() && PtInRect(&rcSideTabA_, p)) sh = 2;
        else if (!bookmarks_.empty() && PtInRect(&rcSideTabB_, p)) sh = 3;
    }

    // 左右翻页箭头：鼠标靠到画面左右两侧才浮出来，平时隐藏（全屏与窗口模式一致）
    bool arrowL = false, arrowR = false;
    if (!cropOn_ && doc_.Valid() && (files_.size() > 1 || PagesMode())) {
        int band = S(120);
        arrowL = x <= rcCanvas_.left + band;
        arrowR = x >= rcCanvas_.right - band;
    }
    bool arrowChanged = (arrowL != fsNearL_ || arrowR != fsNearR_);
    fsNearL_ = arrowL;
    fsNearR_ = arrowR;

    // 全屏：鼠标移到画面底部（或工具条上）时浮出工具条
    if (fullscreen_) {
        float triggerY = (float)(H_ - S(104));
        if (doc_.Valid()) {
            Gdiplus::RectF ir = ImageRect();
            float belowImage = ir.Y + ir.Height + SF(20);
            if (belowImage < triggerY) triggerY = belowImage;
        }
        float minY = (float)H_ * 0.62f;
        if (triggerY < minY) triggerY = minY;

        bool nearBottom = (float)y >= triggerY;
        bool overBar = fsShow_ && PtInRect(&rcFsBar_, p) != 0;
        bool show = nearBottom || overBar;
        if (show != fsShow_) {
            fsShow_ = show;
            if (!show) hover_ = B_NONE;
            Invalidate();
        }
        if (fsShow_) SetCursor(LoadCursorW(nullptr, hv != B_NONE ? IDC_HAND : IDC_ARROW));
        else SetCursor(LoadCursorW(nullptr, IDC_ARROW));

        if (arrowChanged) Invalidate();

        if (hv != hover_) {
            hover_ = hv;
            Invalidate();
        }
        return;
    }

    bool needRepaint =
        (hv != hover_) || (row != hoverRow_) || (onSort != hoverSort_) || (sh != sideHover_) ||
        (pdfHover != hoverPdf_) || arrowChanged;
    hover_ = hv;
    hoverRow_ = row;
    hoverSort_ = onSort;
    sideHover_ = sh;
    hoverPdf_ = pdfHover;
    if (needRepaint) Invalidate();

    if (cropOn_ && onCanvas) SetCursor(LoadCursorW(nullptr, IDC_CROSS));
    else if (OnSideSplit(x, y)) SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
    else if (hv != B_NONE || row >= 0 || onSort || sh || pdfHover) SetCursor(LoadCursorW(nullptr, IDC_HAND));
    else if (onCanvas && doc_.Valid()) SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
    else SetCursor(LoadCursorW(nullptr, IDC_ARROW));
}

void ViewerApp::OnMouseLeave() {
    tracking_ = false;
    fsNearL_ = fsNearR_ = false;
    if (aboutOpen_) {
        if (aboutHover_ != 0) {
            aboutHover_ = 0;
            Invalidate();
        }
        return;
    }
    if (cadPrintOpen_) {
        if (!cadPrintDragging_ && (cadPrintHover_ != 0 || cadPrintPress_ != 0)) {
            cadPrintHover_ = 0;
            cadPrintPress_ = 0;
            Invalidate();
        }
        return;
    }
    if (pdfPrintOpen_) {
        if (pdfPrintHover_ != 0 || pdfPrintPress_ != 0) {
            pdfPrintHover_ = 0;
            pdfPrintPress_ = 0;
            Invalidate();
        }
        return;
    }
    if (printOpen_) {
        if (printHover_ != 0 || printPress_ != 0) {
            printHover_ = 0;
            printPress_ = 0;
            Invalidate();
        }
        return;
    }
    if (fullscreen_ && fsShow_) {
        fsShow_ = false;
        hover_ = B_NONE;
        Invalidate();
        return;
    }
    if (hover_ != B_NONE || hoverRow_ != -1 || hoverSort_ || sideHover_ || cadHover_) {
        hover_ = B_NONE;
        hoverRow_ = -1;
        hoverSort_ = false;
        sideHover_ = 0;
        cadHover_ = 0;
        cadHasCur_ = false;
        Invalidate();
    }
}

void ViewerApp::OnLButtonDown(int x, int y) {
    POINT p{x, y};
    if (cadPrintOpen_) {
        int hv = CadPrintHitTest(x, y);
        if (cadPrintPop_ >= 0) {
            if (hv >= 30 || PtInRect(&cadPrintPopRc_, p)) {
                if (hv) {
                    cadPrintPress_ = hv;
                    Invalidate();
                }
                return;
            }
            if (!(hv >= 1 && hv <= 15)) {  // 点弹窗、工具条之外：收起弹窗
                cadPrintPop_ = -1;
                cadPrintHover_ = 0;
                cadPrintPress_ = 0;
                Invalidate();
                return;
            }
        }
        if (hv) {
            cadPrintPress_ = hv;
            Invalidate();
            return;
        }
        if (cadPrintLwPanel_ && PtInRect(&cadPrintLwRc_, p)) return;
        if (y < cadPrintWsTop_) return;  // 标题栏空白区
        // 画布区域：按当前工具开始平移 / 缩放 / 框选
        cadPrintPress_ = 0;
        cadPrintDragging_ = true;
        cadPrintDragStart_ = {x, y};
        cadPrintDragLast_ = {x, y};
        cadPrintBoxEnd_ = {x, y};
        cadPrintDragMode_ = (cadPrintTool_ == 0) ? 1 : (cadPrintTool_ == 1 ? 2 : 3);
        cadPrintDragZoom0_ = cadPrintViewZoom_;
        SetCapture(hwnd_);
        Invalidate();
        return;
    }
    if (pdfPrintOpen_) {
        PdfPrintLayout();
        int lx = x - pdfPrintDlgX_, ly = y - pdfPrintDlgY_;
        if (lx < 0 || ly < 0 || lx >= pdfPrintDlgW_ || ly >= pdfPrintDlgH_) {
            if (pdfPrintComboDrop_ || pdfPrintPaperPop_ || pdfPrintMore_) {
                pdfPrintComboDrop_ = 0;
                pdfPrintPaperPop_ = false;
                pdfPrintMore_ = false;
                Invalidate();
            }
            return;  // 模态弹窗：点遮罩不操作背后主界面
        }
        int hv = PdfPrintHitTest(lx, ly);
        if (pdfPrintComboDrop_ || pdfPrintPaperPop_ || pdfPrintMore_) {
            if (hv) {
                if (pdfPrintFocus_ != 0) PdfPrintCommitEdit();
                PdfPrintClick(hv);
            } else {
                pdfPrintComboDrop_ = 0;
                pdfPrintPaperPop_ = false;
                pdfPrintMore_ = false;
                Invalidate();
            }
            return;
        }
        if (hv == 61) {  // 拖动标题栏移动弹窗
            pdfPrintDragging_ = true;
            pdfPrintMoved_ = true;
            pdfPrintDragOff_.x = x - pdfPrintDlgX_;
            pdfPrintDragOff_.y = y - pdfPrintDlgY_;
            SetCapture(hwnd_);
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return;
        }
        if (pdfPrintFocus_ != 0) PdfPrintCommitEdit();
        if (hv) {
            if (hv == 7) {
                PdfPrintBeginEdit(1);
            } else if (hv == 13) {
                pdfPrintRange_ = 2;
                pdfPrintPreviewPage_ = 0;
                PdfPrintRebuildJobs();
                PdfPrintClearPreview();
                PdfPrintBeginEdit(2);
            } else if (hv == 26) {
                pdfPrintScaleMode_ = 3;
                PdfPrintClearPreview();
                PdfPrintBeginEdit(3);
            } else {
                PdfPrintClick(hv);
            }
        } else {
            Invalidate();
        }
        return;
    }
    if (printOpen_) {
        int hv = PrintHitTest(x, y);
        if (printDrop_ >= 0 && hv == 0) {  // 点下拉外面：收起菜单
            printDrop_ = -1;
            printHover_ = 0;
            printPress_ = 0;
            Invalidate();
            return;
        }
        if (hv) {
            printPress_ = hv;
            Invalidate();
        }
        return;
    }
    if (aboutOpen_) {
        int id = AboutHitTest(x, y);
        if (id != 0) {
            aboutPress_ = id;
            Invalidate();
        } else if (!PtInRect(&rcAboutCard_, p)) {
            CloseAbout();  // 点小窗外面关掉
        }
        return;
    }
    if (updState_ != 0) {
        int hv = UpdHitTest(x, y);
        if (hv) {
            updPress_ = hv;
            Invalidate();
            return;
        }
        if (PtInRect(&rcUpdCard_, p)) return;  // 卡片空白处吞掉，别点到底下的画面
    }
    if (OnSideSplit(x, y)) {  // 侧栏分隔条：按下开始调整宽度
        sideDrag_ = true;
        SetCapture(hwnd_);
        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
        return;
    }
    if (setOpen_) {
        int id = FindSetting(x, y);
        if (id != SETID_NONE) {
            setPress_ = id;
            Invalidate();
        } else if (!PtInRect(&rcSetCard_, p)) {
            CloseSettings(false);  // 点面板外关掉
        }
        return;
    }
    // 侧栏关闭 / 页签
    if (sidebar_ && !fullscreen_) {
        if (PtInRect(&rcSideClose_, p)) {
            sidebar_ = false;
            Layout();
            if (fit_) FitView();
            Invalidate();
            return;
        }
        if (!bookmarks_.empty() && (PtInRect(&rcSideTabA_, p) || PtInRect(&rcSideTabB_, p))) {
            int t = PtInRect(&rcSideTabB_, p) ? 1 : 0;
            if (t != sideTab_) {
                sideTab_ = t;
                scroll_ = 0;
                Layout();
                Invalidate();
            }
            return;
        }
    }
    // 排序按钮（页码/书签列表没有排序）
    bool sortShown = !PagesMode() && files_.size() > 1 && rcSortBtn_.right > rcSortBtn_.left;
    if (sidebar_ && !fullscreen_ && sortShown && PtInRect(&rcSortBtn_, p)) {
        ShowSortMenu(p);
        return;
    }
    // CAD 矢量工具条与测量工具
    if (cad_ && PtInRect(&rcCanvas_, p)) {
        int cb = CadHitTest(x, y);
        if (cb) {
            CadActivate(cb);
            return;
        }
        if (cadMeasureOn_) {
            double wx = 0, wy = 0;
            if (CadScreenToWorld(x, y, wx, wy)) {
                double cx = 0, cy = 0, sc = 1;
                int bw = 0, bh = 0;
                CadSceneInfo(*cad_, &cx, &cy, &sc, &bw, &bh);
                double tol = 12.0 / std::max(1e-9, sc * (double)zoom_);
                double sx = 0, sy = 0;
                if (CadSceneSnap(*cad_, wx, wy, tol, &sx, &sy)) { wx = sx; wy = sy; }
                if (cadMeasure_.size() >= 2) cadMeasure_.clear();
                cadMeasure_.push_back({wx, wy});
                cadCurX_ = wx;
                cadCurY_ = wy;
                cadHasCur_ = true;
                Invalidate();
            }
            return;
        }
    }
    SetCapture(hwnd_);
    // 标题栏中间的「− / +」：连续阅读的缩放
    if (cont_) {
        if (PtInRect(&rcPdfMinus_, p)) {
            ContUpdateZoom((int)lround(contPct_ / 1.25));
            return;
        }
        if (PtInRect(&rcPdfPlus_, p)) {
            ContUpdateZoom((int)lround(contPct_ * 1.25));
            return;
        }
    }
    int id = HitTest(x, y);
    if (id != B_NONE) {
        press_ = id;
        Invalidate();
        return;
    }
    int row = RowAt(x, y);
    if (row >= 0) {
        if (MarksTab()) JumpToBookmark(row);
        else if (PagesMode()) JumpToPage(row);
        else LoadIndex(row);
        return;
    }
    if (cropOn_ && PtInRect(&rcCanvas_, p) && doc_.Valid()) {
        cropDragging_ = true;
        cropA_ = p;
        cropB_ = p;
        cropHasSel_ = false;
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return;
    }
    if (PtInRect(&rcCanvas_, p) && doc_.Valid()) {
        // 指针移到画面左右两侧点击翻页
        if (cfg_.pointerPaging && !cropOn_) {
            int edge = S(72);
            if (x < rcCanvas_.left + edge) {
                if (PagesMode()) SwitchPage(-1); else StepImage(-1);
                return;
            }
            if (x > rcCanvas_.right - edge) {
                if (PagesMode()) SwitchPage(1); else StepImage(1);
                return;
            }
        }
        dragging_ = true;
        dragOrigin_ = p;
        dragPanX_ = panX_;
        dragPanY_ = panY_;
        dragScroll_ = contScroll_;
        if (cont_) dragPanX_ = contPanX_;
        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
    }
}

void ViewerApp::OnLButtonUp(int x, int y) {
    if (pdfPrintOpen_) {
        if (pdfPrintDragging_) {
            pdfPrintDragging_ = false;
            if (GetCapture() == hwnd_) ReleaseCapture();
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            Invalidate();
        }
        return;
    }
    if (cadPrintOpen_) {
        if (cadPrintDragging_) {
            int mode = cadPrintDragMode_;
            cadPrintDragging_ = false;
            cadPrintDragMode_ = 0;
            if (GetCapture() == hwnd_) ReleaseCapture();
            if (mode == 3) {
                int dx = abs(cadPrintBoxEnd_.x - cadPrintDragStart_.x);
                int dy = abs(cadPrintBoxEnd_.y - cadPrintDragStart_.y);
                if (dx >= S(6) && dy >= S(6)) {
                    double wx1 = 0, wy1 = 0, wx2 = 0, wy2 = 0;
                    CadPrintScreenToWorld(cadPrintDragStart_.x, cadPrintDragStart_.y, wx1, wy1);
                    CadPrintScreenToWorld(cadPrintBoxEnd_.x, cadPrintBoxEnd_.y, wx2, wy2);
                    double x0 = std::min(wx1, wx2), x1 = std::max(wx1, wx2);
                    double y0 = std::min(wy1, wy2), y1 = std::max(wy1, wy2);
                    if (x1 - x0 > 1e-12 && y1 - y0 > 1e-12) {
                        cadPrintClipValid_ = true;
                        cadPrintClipX0_ = x0;
                        cadPrintClipY0_ = y0;
                        cadPrintClipX1_ = x1;
                        cadPrintClipY1_ = y1;
                        // 框选完成：回到平移并显示裁剪后的打印预览；之后仍可滚轮缩放或再点「框选」调整位置
                        cadPrintTool_ = 0;
                        cadPrintViewZoom_ = 1.0f;
                        cadPrintPanX_ = cadPrintPanY_ = 0.0f;
                    }
                }
            }
            Invalidate();
            return;
        }
        int fire = cadPrintPress_;
        cadPrintPress_ = 0;
        if (fire != 0 && CadPrintHitTest(x, y) == fire) CadPrintClick(fire);
        else Invalidate();
        return;
    }
    if (pdfPrintOpen_) return;
    if (aboutOpen_) {
        int id = AboutHitTest(x, y);
        int fire = aboutPress_;
        aboutPress_ = 0;
        if (fire != 0 && fire == id) AboutAction(fire);
        else Invalidate();
        return;
    }
    if (printPress_ != 0) {
        int fire = printPress_;
        printPress_ = 0;
        if (printOpen_ && PrintHitTest(x, y) == fire) {
            if (fire == 1) PrintNow();
            else if (fire == 2) PrintPreviewClose();
            else if (fire == 3) PrintPreviewGo(-1);
            else if (fire == 4) PrintPreviewGo(1);
            else if (fire >= 10 && fire <= 16) {  // 点选项标题：展开/收起下拉
                int opt = fire - 10;
                printDrop_ = (printDrop_ == opt) ? -1 : opt;
                printHover_ = fire;
            } else if (fire >= 100 && fire < 200) {  // 点下拉项：选中并收起
                int code = fire - 100;
                int opt = code / 8, item = code % 8;
                PrintSetSetting(opt, item);
            }
        }
        Invalidate();
        return;
    }
    if (updPress_ != 0) {
        int fire = updPress_;
        updPress_ = 0;
        if (updState_ != 0 && UpdHitTest(x, y) == fire) UpdAction(fire);
        Invalidate();
        return;
    }
    if (setOpen_) {
        int id = FindSetting(x, y);
        int fire = setPress_;
        setPress_ = SETID_NONE;
        if (fire != SETID_NONE && fire == id) ClickSetting(fire);
        else Invalidate();
        return;
    }
    if (GetCapture() == hwnd_) ReleaseCapture();
    if (sideDrag_) {
        sideDrag_ = false;
        Invalidate();
        return;
    }
    if (cropDragging_) {
        cropDragging_ = false;
        RECT r = CropSelClient();
        if (r.right - r.left < S(6) || r.bottom - r.top < S(6)) cropHasSel_ = false;
        InvalidateCanvas();
        return;
    }
    if (dragging_) {
        dragging_ = false;
        if (cad_) ScheduleDisplayCache();
        return;
    }
    int id = HitTest(x, y);
    if (press_ != B_NONE && press_ == id) {
        int fire = press_;
        press_ = B_NONE;
        Activate(fire);
        return;
    }
    press_ = B_NONE;
    Invalidate();
}

void ViewerApp::OnDblClick(int x, int y) {
    if (cadPrintOpen_) return;
    if (pdfPrintOpen_) return;
    if (printOpen_) return;
    if (setOpen_) return;
    if (aboutOpen_) return;
    POINT p{x, y};
    if (fullscreen_ && fsShow_ && PtInRect(&rcFsBar_, p)) return;
    // 翻页箭头上的双击不切全屏（也不当成"适应窗口"之类的双击动作）
    if (doc_.Valid() && !cropOn_ && (files_.size() > 1 || PagesMode()) &&
        (PtInRect(&rcArrowL_, p) || PtInRect(&rcArrowR_, p)))
        return;
    if (!PtInRect(&rcCanvas_, p)) return;
    if (!doc_.Valid()) {  // 空状态：双击卡片打开图片
        // 不能在鼠标双击消息里直接弹模态框：那一刻第二次按键还没抬起，
        // 抬起会被刚弹出的文件对话框吃掉（表现为“双击没反应”）。转成自定义消息延后弹。
        PostMessageW(hwnd_, WM_APP + 30, 0, 0);
        return;
    }
    if (cropOn_) {
        if (cropHasSel_) SaveCropped();
        return;
    }
    if (cfg_.dblAction == 1) {
        // 返回图片管理窗口：退出全屏并把侧栏列表叫出来
        if (fullscreen_) ToggleFullscreen();
        if (!sidebar_) {
            sidebar_ = true;
            Layout();
        }
        Invalidate();
        return;
    }
    ToggleFullscreen();
}

void ViewerApp::OnRButtonDown(int x, int y) {
    if (cadPrintOpen_) {
        if (cadPrintPop_ >= 0) {
            cadPrintPop_ = -1;
            cadPrintHover_ = 0;
            Invalidate();
        }
        return;
    }
    if (pdfPrintOpen_) {
        pdfPrintComboDrop_ = 0;
        pdfPrintPaperPop_ = false;
        pdfPrintMore_ = false;
        Invalidate();
        return;
    }
    if (printOpen_ || setOpen_ || aboutOpen_) return;
    POINT p{x, y};
    // 底栏「文件夹」按钮：右键 = 在资源管理器里定位当前文件
    if (!fullscreen_) {
        for (const auto& b : buttons_) {
            if (b.id == B_REVEAL && PtInRect(&b.rc, p)) {
                if (doc_.Valid()) RevealInExplorer(doc_.path);
                return;
            }
        }
    }
    int row = RowAt(x, y);
    if (row < 0 || PagesMode() || MarksTab()) return;  // 页码/书签列表没有文件级操作
    if (row != sel_) LoadIndex(row);
    ClientToScreen(hwnd_, &p);
    ShowRowMenu(row, p);
}

void ViewerApp::OnWheel(int x, int y, int delta) {
    if (cadPrintOpen_) {
        if (cadPrintPop_ == 4) {
            POINT p{x, y};
            if (PtInRect(&cadPrintPopRc_, p)) {
                int n = (int)cadPrintLayers_.size();
                int rows = std::max(1, cadPrintPopItemCount_);
                int maxScroll = std::max(0, n - rows);
                cadPrintLayerScroll_ = std::max(0, std::min(maxScroll,
                    cadPrintLayerScroll_ - (delta > 0 ? 2 : -2)));
                Invalidate();
                return;
            }
        }
        if (y >= cadPrintWsTop_) {
            CadPrintZoomAt(x, y, delta > 0 ? 1.12f : (1.0f / 1.12f));
            return;
        }
        return;
    }
    if (pdfPrintOpen_) {
        if (pdfPrintComboDrop_ || pdfPrintPaperPop_ || pdfPrintMore_) return;
        if (pdfPrintJobs_.size() > 1) PdfPrintPreviewGo(delta > 0 ? -1 : 1);
        return;
    }
    if (printOpen_) {  // 预览里滚轮翻页
        if (printPages_ > 1) PrintPreviewGo(delta > 0 ? -1 : 1);
        return;
    }
    if (aboutOpen_) return;
    if (setOpen_) {
        POINT p{x, y};
        if (PtInRect(&rcSetBody_, p)) ScrollSettings(-(delta / WHEEL_DELTA) * S(56));
        return;
    }
    POINT p{x, y};
    if (PtInRect(&rcSide_, p)) {
        if (ListCount() <= 0) return;
        scroll_ -= (delta / WHEEL_DELTA) * RowH() * 3;
        ClampScroll();
        Invalidate();
        return;
    }
    if (PtInRect(&rcCanvas_, p) && doc_.Valid()) {
        if (cont_) {  // 连续阅读：滚轮只管上下滚
            ContScrollBy(-(float)(delta / WHEEL_DELTA) * SF(140));
            return;
        }
        if (!cfg_.wheelOn) return;
        if (cfg_.wheelMode == 1) {  // 滚轮翻页
            if (PagesMode()) SwitchPage(delta > 0 ? -1 : 1);
            else StepImage(delta > 0 ? -1 : 1);
            Invalidate();
            return;
        }
        if (cfg_.wheelMode == 2) {  // 上下移动图片
            panY_ += (float)(delta / WHEEL_DELTA) * SF(80);
            ClampPan();
            if (cad_) ScheduleDisplayCache();
            Invalidate();
            return;
        }
        float f = delta > 0 ? 1.15f : 1.0f / 1.15f;
        SetZoom(zoom_ * f, p);
        if (cad_) {
            // 只刷画布和顶部标题（缩放百分比），不重绘侧栏，滚轮缩放更跟手
            RECT tr{0, 0, W_, S(52)};
            InvalidateRect(hwnd_, &tr, FALSE);
            InvalidateCanvas();
        } else {
            Invalidate();
        }
    }
}

void ViewerApp::OnKeyDown(WPARAM vk, bool ctrl) {
    if (cadPrintOpen_) {
        if (vk == VK_ESCAPE) {
            if (cadPrintPop_ >= 0) {
                cadPrintPop_ = -1;
                cadPrintHover_ = 0;
                Invalidate();
            } else {
                CadPrintClose();
            }
        } else if ((vk == 'P' && ctrl) || vk == VK_RETURN) {
            CadPrintConfirm();
        } else if (vk == VK_DELETE) {  // 清除框选
            cadPrintClipValid_ = false;
            cadPrintDragMode_ = 0;
            cadPrintDragging_ = false;
            Invalidate();
        }
        return;
    }
    if (pdfPrintOpen_) {
        if (pdfPrintFocus_ != 0) {
            if (vk == VK_ESCAPE) {
                pdfPrintFocus_ = 0;
                pdfPrintEditAll_ = false;
                pdfPrintEdit_.clear();
                Invalidate();
            } else if (vk == VK_RETURN) {
                PdfPrintCommitEdit();
            } else if (vk == VK_BACK) {
                if (pdfPrintEditAll_) {
                    pdfPrintEdit_.clear();
                    pdfPrintEditAll_ = false;
                    Invalidate();
                } else if (!pdfPrintEdit_.empty()) {
                    pdfPrintEdit_.pop_back();
                    Invalidate();
                }
            }
            return;
        }
        if (vk == VK_ESCAPE) {
            if (pdfPrintComboDrop_) {
                pdfPrintComboDrop_ = 0;
                Invalidate();
            } else if (pdfPrintPaperPop_) {
                pdfPrintPaperPop_ = false;
                Invalidate();
            } else if (pdfPrintMore_) {
                pdfPrintMore_ = false;
                Invalidate();
            } else {
                PdfPrintClose();
            }
        } else if ((vk == 'P' && ctrl) || vk == VK_RETURN) {
            PdfPrintNow();
        } else if (vk == VK_LEFT || vk == VK_PRIOR) {
            PdfPrintPreviewGo(-1);
        } else if (vk == VK_RIGHT || vk == VK_NEXT) {
            PdfPrintPreviewGo(1);
        }
        return;
    }
    if (printOpen_) {
        if (vk == VK_ESCAPE) {
            if (printDrop_ >= 0) {  // 先收起下拉，再按一次才关预览
                printDrop_ = -1;
                printHover_ = 0;
                Invalidate();
            } else {
                PrintPreviewClose();
            }
        } else if (vk == 'P' && ctrl) PrintNow();
        else if (vk == VK_LEFT || vk == VK_PRIOR) PrintPreviewGo(-1);
        else if (vk == VK_RIGHT || vk == VK_NEXT) PrintPreviewGo(1);
        return;
    }
    if (setOpen_) {
        if (vk == VK_ESCAPE) CloseSettings(false);
        return;
    }
    if (aboutOpen_) {
        if (vk == VK_ESCAPE) CloseAbout();
        return;
    }
    if (vk == 'P' && ctrl) {
        PrintCurrent();
        return;
    }
    if (vk == VK_F5) {
        if (slideOn_) StopSlideshow(); else StartSlideshow();
        return;
    }
    if (vk == VK_ESCAPE && slideOn_) {
        StopSlideshow();
        return;
    }
    POINT center{(rcCanvas_.left + rcCanvas_.right) / 2, (rcCanvas_.top + rcCanvas_.bottom) / 2};
    switch (vk) {
        case VK_UP:
            if (cont_) {
                ContScrollBy(-SF(160));
            } else if (doc_.Valid()) {
                panY_ += SF(80);
                ClampPan();
                if (cad_) ScheduleDisplayCache();
                Invalidate();
            }
            break;
        case VK_DOWN:
            if (cont_) {
                ContScrollBy(SF(160));
            } else if (doc_.Valid()) {
                panY_ -= SF(80);
                ClampPan();
                if (cad_) ScheduleDisplayCache();
                Invalidate();
            }
            break;
        case VK_LEFT:
            StepImage(-1);
            break;
        case VK_PRIOR:
            if (doc_.Valid() && doc_.pageCount > 1)
                SwitchPage(-1);
            else
                StepImage(-1);
            break;
        case VK_RIGHT:
            StepImage(1);
            break;
        case VK_NEXT:
            if (doc_.Valid() && doc_.pageCount > 1)
                SwitchPage(1);
            else
                StepImage(1);
            break;
        case VK_SPACE:
            TogglePlay();
            break;
        case VK_DELETE:
            if (sel_ >= 0 && !PagesMode()) DeleteFileAt(sel_);
            break;
        case VK_F2:
            if (sel_ >= 0 && !PagesMode()) BeginRename(sel_);
            break;
        case 'S':
            if (ctrl) SaveCurrentAs();
            break;
        case 'O':
            if (ctrl) OpenFileDialog();
            break;
        case VK_ADD:
        case VK_OEM_PLUS:
            if (doc_.Valid()) {
                SetZoom(zoom_ * 1.25f, center);
                Invalidate();
            }
            break;
        case VK_SUBTRACT:
        case VK_OEM_MINUS:
            if (doc_.Valid()) {
                SetZoom(zoom_ / 1.25f, center);
                Invalidate();
            }
            break;
        case '0':
            FitView();
            Invalidate();
            break;
        case '1':
            if (doc_.Valid()) {
                SetZoom(1.0f, center);
                Invalidate();
            }
            break;
        case 'R':
            if (doc_.Valid()) {
                bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                int dir = shift ? 270 : 90;
                if (cfg_.rotateMode == 0 && doc_.pageCount <= 1 && doc_.bmp) {
                    // 旋转原图片：直接转像素（保存时写入旋转后的内容）
                    Gdiplus::Bitmap* rot = RenderRotated(doc_.bmp, dir);
                    if (rot) {
                        delete doc_.bmp;
                        doc_.bmp = rot;
                        int ow = doc_.w, oh = doc_.h;
                        doc_.w = oh;
                        doc_.h = ow;
                        doc_.rotation = 0;
                        if (fit_) FitView();
                        ClampPan();
                        Invalidate();
                        break;
                    }
                }
                doc_.rotation = (doc_.rotation + dir) % 360;
                if (fit_) FitView();
                ClampPan();
                Invalidate();
            }
            break;
        case 'F':
        case VK_F11:
            ToggleFullscreen();
            break;
        case 'I':
            ToggleInfo();
            break;
        case 'C':
            ToggleCrop();
            break;
        case VK_RETURN:
            if (cropOn_ && cropHasSel_) SaveCropped();
            break;
        case VK_ESCAPE:
            if (cropOn_) {
                ToggleCrop();
            } else if (fullscreen_) {
                ToggleFullscreen();
            }
            break;
        default:
            break;
    }
}

void ViewerApp::OnDrop(HDROP drop) {
    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    if (n > 0) {
        wchar_t buf[32768];
        if (DragQueryFileW(drop, 0, buf, 32768)) OpenPath(buf);
    }
    DragFinish(drop);
}

void ViewerApp::Activate(int id) {
    POINT center{(rcCanvas_.left + rcCanvas_.right) / 2, (rcCanvas_.top + rcCanvas_.bottom) / 2};
    switch (id) {
        case B_OPEN_FILE:
            OpenFileDialog();
            break;
        case B_OPEN_DIR:
            OpenFolderDialog();
            break;
        case B_PREV:
            if (PagesMode()) SwitchPage(-1);
            else StepImage(-1);
            break;
        case B_NEXT:
            if (PagesMode()) SwitchPage(1);
            else StepImage(1);
            break;
        case B_PLAY:
            TogglePlay();
            return;
        case B_INFO:
            ToggleInfo();
            return;
        case B_SAVEAS:
            SaveCurrentAs();
            return;
        case B_ZOOM_IN:
            if (doc_.Valid()) SetZoom(zoom_ * 1.25f, center);
            break;
        case B_ZOOM_OUT:
            if (doc_.Valid()) SetZoom(zoom_ / 1.25f, center);
            break;
        case B_ZOOM_RESET:
            if (doc_.Valid()) SetZoom(1.0f, center);
            break;
        case B_ROTATE:
            if (doc_.Valid()) {
                doc_.rotation = (doc_.rotation + 90) % 360;
                if (fit_) FitView();
                ClampPan();
            }
            break;
        case B_ROTATE_CCW:
            if (doc_.Valid()) {
                doc_.rotation = (doc_.rotation + 270) % 360;
                if (fit_) FitView();
                ClampPan();
            }
            break;
        case B_DELETE:
            if (sel_ >= 0 && !PagesMode()) DeleteFileAt(sel_);
            return;
        case B_REVEAL:
            OpenFolderDialog();
            break;
        case B_SIDEBAR:
            sidebar_ = !sidebar_;
            Layout();
            if (fit_) FitView();
            break;
        case B_FULLSCREEN:
            ToggleFullscreen();
            return;
        case B_SETTINGS:
            OpenSettings();
            return;
        case B_TOPMOST:
            cfg_.alwaysOnTop = !cfg_.alwaysOnTop;
            SetWindowPos(hwnd_, cfg_.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SaveSettings();
            break;
        case B_SKIN: {
            POINT pt{0, 0};
            if (const Button* b = FindButton(B_SKIN)) {
                pt.x = b->rc.left;
                pt.y = b->rc.bottom + S(2);
            } else {
                pt.x = W_ / 2;
                pt.y = rcToolbar_.bottom;
            }
            ClientToScreen(hwnd_, &pt);
            ShowSkinMenu(pt);
            return;
        }
        case B_EDIT:
            EditInAiPhoto();
            return;
        case B_WALLMOTION:
            if (!SpawnWallMotionDownloader())
                MessageBoxW(hwnd_, Tr(L"没能启动动态桌面下载窗口，请稍后重试。"),
                            Tr(L"动态桌面"), MB_OK | MB_ICONERROR);
            return;
        case B_DWGPLUG:
            if (!DwgPluginInstalled()) {
                if (MessageBoxW(hwnd_,
                                Tr(L"打开 DWG 图纸需要「DWG 打开插件」（约 3 MB，独立下载）。\n\n现在下载并安装吗？"),
                                Tr(L"DWG 打开插件"), MB_YESNO | MB_ICONQUESTION) == IDYES)
                    SpawnDwgPluginDownloader();
            } else {
                std::wstring dir = DwgPluginDir();
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            return;
        case B_MENU:
        case B_MORE: {
            // 菜单贴着按钮弹出：标题栏按钮向下弹，底部工具条按钮向上弹
            POINT pt{0, 0};
            bool above = false;
            if (const Button* b = FindButton(id)) {
                pt.x = b->rc.left;
                pt.y = b->rc.bottom + S(2);
                if (id == B_MORE) {
                    pt.y = b->rc.top - S(2);
                    above = true;
                }
            } else {
                pt.x = W_ / 2;
                pt.y = rcToolbar_.bottom;
            }
            ClientToScreen(hwnd_, &pt);
            ShowMainMenu(pt, above);
            return;
        }
        case B_SHARE:
            if (doc_.Valid()) CopyCurrentToClipboard();
            return;
        case B_PRINT:
            PrintCurrent();
            return;
        case B_FAV:
            ToggleFavorite();
            return;
        case B_MIN:
            ShowWindow(hwnd_, SW_MINIMIZE);
            return;
        case B_MAX:
            ShowWindow(hwnd_, IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
            return;
        case B_CLOSE:
            PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            return;
        case B_FIT:
            FitView();
            break;
        case B_CROP:
            ToggleCrop();
            return;
        default:
            break;
    }
    Layout();
    Invalidate();
}

void ViewerApp::ToggleFullscreen() {
    if (!fullscreen_) {
        place_.length = sizeof(place_);
        GetWindowPlacement(hwnd_, &place_);
        styleSaved_ = GetWindowLongPtrW(hwnd_, GWL_STYLE);

        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
        SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED);
        fullscreen_ = true;
        fsShow_ = false;
    } else {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, styleSaved_);
        SetWindowPlacement(hwnd_, &place_);
        fullscreen_ = false;
        fsShow_ = false;
        hover_ = B_NONE;
    }
    Layout();
    if (fit_) FitView();
    Invalidate();
}

namespace {

std::wstring FavoriteFilePath() {
    wchar_t buf[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::wstring d = std::wstring(buf) + L"\\ApexPix";
    CreateDirectoryW(d.c_str(), nullptr);
    return d + L"\\favorites.txt";
}

std::vector<std::wstring> ReadFavorites() {
    std::vector<std::wstring> out;
    FILE* f = _wfopen(FavoriteFilePath().c_str(), L"rb");
    if (!f) return out;
    std::string data;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
    fclose(f);
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF && (unsigned char)data[1] == 0xBB &&
        (unsigned char)data[2] == 0xBF)
        data.erase(0, 3);
    size_t pos = 0;
    while (pos <= data.size() && !data.empty()) {
        size_t e = data.find('\n', pos);
        std::string line = data.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) {
            int wl = MultiByteToWideChar(CP_UTF8, 0, line.c_str(), (int)line.size(), nullptr, 0);
            std::wstring w((size_t)wl, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, line.c_str(), (int)line.size(), &w[0], wl);
            out.push_back(w);
        }
        if (e == std::string::npos) break;
        pos = e + 1;
    }
    return out;
}

void WriteFavorites(const std::vector<std::wstring>& v) {
    std::string data;
    for (const auto& s : v) {
        int l = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
        std::string u((size_t)l, '\0');
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &u[0], l, nullptr, nullptr);
        data += u;
        data += "\r\n";
    }
    FILE* f = _wfopen(FavoriteFilePath().c_str(), L"wb");
    if (!f) return;
    if (!data.empty()) fwrite(data.data(), 1, data.size(), f);
    fclose(f);
}

}  // namespace

bool ViewerApp::IsFavorite(const std::wstring& path) const {
    if (path.empty()) return false;
    for (const auto& s : ReadFavorites())
        if (_wcsicmp(s.c_str(), path.c_str()) == 0) return true;
    return false;
}

void ViewerApp::ToggleFavorite() {
    if (!doc_.Valid()) return;
    auto list = ReadFavorites();
    bool removed = false;
    for (size_t i = 0; i < list.size(); ++i) {
        if (_wcsicmp(list[i].c_str(), doc_.path.c_str()) == 0) {
            list.erase(list.begin() + i);
            removed = true;
            break;
        }
    }
    if (!removed) list.push_back(doc_.path);
    WriteFavorites(list);
    faved_ = !removed;
    Layout();
    Invalidate();
}

// 打印：直接调用 Windows 自带的打印对话框，确认后送入本机打印队列。
// 不再弹出内置的纸面预览页；预览里的旧函数保留但不再进入。
namespace {

// 打一页到 DC：先把图合成进内存里的 32bpp DIB（白底），再用 GDI 搬过去。
// 直接把 GDI+ Graphics 画在打印机 DC 上在部分驱动里会整页空白，这里绕开这条路。
bool BlitPageToDC(HDC hdc, Gdiplus::Bitmap* bmp, int x, int y, int w, int h) {
    if (!hdc || !bmp || w <= 0 || h <= 0) return false;
    // 打印机 DC 可能是 1200dpi，目标矩形能有上万个像素：直接建那么大的 32bpp DIB
    // 会占几百 MB，分配失败就整页空白。这里按最长边限制把中间层降下来，
    // 再交给 StretchBlt 放大到打印机分辨率。
    const int kMaxSide = 2800;
    int sw = w, sh = h;
    if (w > kMaxSide || h > kMaxSide) {
        const float k = (float)kMaxSide / (float)std::max(w, h);
        sw = std::max(1, (int)lround((float)w * k));
        sh = std::max(1, (int)lround((float)h * k));
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = sw;
    bi.bmiHeader.biHeight = -sh;  // 自上而下
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib) return false;
    HDC mem = CreateCompatibleDC(hdc);
    if (!mem) {
        DeleteObject(dib);
        return false;
    }
    HGDIOBJ old = SelectObject(mem, dib);
    bool ok = false;
    {
        Gdiplus::Graphics g(mem);
        // 关键：打印机 DC 的显示单位是 1/100 英寸，Graphics 默认 PageUnit=UnitDisplay，
        // 1200dpi 下 1 单位 = 12 像素，直接按像素坐标画会被放大十几倍并裁到页外（整页空白）。
        g.SetPageUnit(Gdiplus::UnitPixel);
        g.Clear(Gdiplus::Color(255, 255, 255, 255));
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.DrawImage(bmp, Gdiplus::RectF(0, 0, (float)sw, (float)sh), 0, 0,
                    (float)bmp->GetWidth(), (float)bmp->GetHeight(), Gdiplus::UnitPixel);
        g.Flush();
        SetStretchBltMode(hdc, HALFTONE);
        SetBrushOrgEx(hdc, 0, 0, nullptr);
        ok = StretchBlt(hdc, x, y, w, h, mem, 0, 0, sw, sh, SRCCOPY) != FALSE;
    }
    SelectObject(mem, old);
    DeleteDC(mem);
    DeleteObject(dib);
    return ok;
}

DWORD PaperToDevMode(int paperIdx) {
    switch (paperIdx) {
        case 1: return DMPAPER_A3;
        case 2: return DMPAPER_A5;
        case 3: return DMPAPER_LETTER;
        default: return DMPAPER_A4;
    }
}

bool OpenPrinterDC(HWND owner, bool withUI, PRINTDLGW& pd, int paperIdx, int orient) {
    pd = PRINTDLGW{};
    pd.lStructSize = sizeof(pd);
    pd.hwndOwner = owner;
    pd.nCopies = 1;
    if (!withUI) {
        // 只量纸张，不弹界面
        pd.Flags = PD_RETURNDC | PD_RETURNDEFAULT | PD_NOSELECTION | PD_NOPAGENUMS;
        return PrintDlgW(&pd) != FALSE && pd.hDC != nullptr;
    }
    // 先取默认打印机的 DEVMODE，把预览里选的纸张/方向作为系统打印对话框的初始设置。
    PRINTDLGW def{};
    def.lStructSize = sizeof(def);
    def.hwndOwner = owner;
    def.Flags = PD_RETURNDEFAULT;
    if (PrintDlgW(&def) && (def.hDevMode || def.hDevNames)) {
        if (def.hDevMode) {
            DEVMODEW* dm = (DEVMODEW*)GlobalLock(def.hDevMode);
            if (dm) {
                dm->dmFields |= DM_ORIENTATION;
                dm->dmOrientation = orient ? DMORIENT_LANDSCAPE : DMORIENT_PORTRAIT;
                if (paperIdx >= 0) {
                    dm->dmFields |= DM_PAPERSIZE;
                    dm->dmPaperSize = PaperToDevMode(paperIdx);
                    dm->dmFields &= ~(DM_PAPERLENGTH | DM_PAPERWIDTH);
                }
                GlobalUnlock(def.hDevMode);
            }
        }
        pd = def;
        pd.lStructSize = sizeof(pd);
        pd.hwndOwner = owner;
        pd.nCopies = 1;
        pd.hDC = nullptr;
        pd.Flags = PD_RETURNDC | PD_ALLPAGES | PD_NOSELECTION | PD_NOPAGENUMS;
        if (PrintDlgW(&pd) != FALSE && pd.hDC != nullptr) return true;
        if (pd.hDevMode) { GlobalFree(pd.hDevMode); pd.hDevMode = nullptr; }
        if (pd.hDevNames) { GlobalFree(pd.hDevNames); pd.hDevNames = nullptr; }
        return false;
    }
    if (def.hDevMode) GlobalFree(def.hDevMode);
    if (def.hDevNames) GlobalFree(def.hDevNames);
    pd = PRINTDLGW{};
    pd.lStructSize = sizeof(pd);
    pd.hwndOwner = owner;
    pd.nCopies = 1;
    pd.Flags = PD_RETURNDC | PD_ALLPAGES | PD_NOSELECTION | PD_NOPAGENUMS;
    return PrintDlgW(&pd) != FALSE && pd.hDC != nullptr;
}

void ClosePrinterDC(PRINTDLGW& pd) {
    if (pd.hDC) DeleteDC(pd.hDC);
    if (pd.hDevMode) GlobalFree(pd.hDevMode);
    if (pd.hDevNames) GlobalFree(pd.hDevNames);
    pd.hDC = nullptr;
    pd.hDevMode = nullptr;
    pd.hDevNames = nullptr;
}

// ---------- PDF 打印对话框辅助：打印机枚举、DEVMODE、页码范围 ----------
std::wstring TrimTextW(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) ++a;
    while (b > a && iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::wstring> EnumPrinterNames() {
    std::vector<std::wstring> names;
    DWORD needed = 0, count = 0;
    EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, nullptr, 0, &needed,
                  &count);
    if (needed == 0) return names;
    std::vector<BYTE> buf(needed + 1024);
    if (!EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, buf.data(),
                       (DWORD)buf.size(), &needed, &count))
        return names;
    auto* info = (PRINTER_INFO_4W*)buf.data();
    for (DWORD i = 0; i < count; ++i) {
        if (!info[i].pPrinterName) continue;
        std::wstring n = info[i].pPrinterName;
        bool dup = false;
        for (const auto& v : names)
            if (_wcsicmp(v.c_str(), n.c_str()) == 0) { dup = true; break; }
        if (!dup) names.push_back(n);
    }
    // 默认打印机排第一位，下拉列表更直观
    wchar_t def[512]{};
    DWORD dn = 512;
    if (GetDefaultPrinterW(def, &dn) && def[0]) {
        for (size_t i = 0; i < names.size(); ++i) {
            if (_wcsicmp(names[i].c_str(), def) == 0) {
                std::wstring d = names[i];
                names.erase(names.begin() + (ptrdiff_t)i);
                names.insert(names.begin(), d);
                break;
            }
        }
    }
    return names;
}

bool LoadPrinterDefaultDevMode(const std::wstring& printer, std::vector<BYTE>& out) {
    out.clear();
    if (printer.empty()) return false;
    HANDLE h = nullptr;
    if (!OpenPrinterW(const_cast<wchar_t*>(printer.c_str()), &h, nullptr)) return false;
    LONG sz = DocumentPropertiesW(nullptr, h, const_cast<wchar_t*>(printer.c_str()), nullptr,
                                 nullptr, 0);
    if (sz < (LONG)sizeof(DEVMODEW)) {
        ClosePrinter(h);
        return false;
    }
    out.assign((size_t)sz, 0);
    DEVMODEW* dm = (DEVMODEW*)out.data();
    dm->dmSize = sizeof(DEVMODEW);
    LONG r = DocumentPropertiesW(nullptr, h, const_cast<wchar_t*>(printer.c_str()), dm, nullptr,
                                 DM_OUT_BUFFER);
    ClosePrinter(h);
    if (r < 0) {
        out.clear();
        return false;
    }
    return true;
}

// 解析 "1-4, 6, 9-10" 这样的页码范围（1 起）；无效或空返回 false
bool ParsePageRange(const std::wstring& text, int pageCount, std::vector<int>& out) {
    out.clear();
    if (pageCount <= 0) return false;
    std::wstring s;
    for (wchar_t c : text) {
        if (c == L'，' || c == L'、' || c == L';' || c == L'；') c = L',';
        if (c == L'－' || c == L'—' || c == L'–') c = L'-';
        s.push_back(c);
    }
    size_t i = 0;
    std::set<int> uniq;
    while (i < s.size()) {
        size_t j = s.find(L',', i);
        if (j == std::wstring::npos) j = s.size();
        std::wstring tok = TrimTextW(s.substr(i, j - i));
        i = j + 1;
        if (tok.empty()) continue;
        size_t dash = tok.find(L'-');
        auto readNum = [&](const std::wstring& t, long& v) -> bool {
            std::wstring q = TrimTextW(t);
            if (q.empty()) return false;
            for (wchar_t c : q)
                if (!iswdigit(c)) return false;
            wchar_t* end = nullptr;
            v = wcstol(q.c_str(), &end, 10);
            return end && *end == 0;
        };
        long a = 0, b = 0;
        if (dash == std::wstring::npos) {
            if (!readNum(tok, a)) return false;
            b = a;
        } else {
            if (!readNum(tok.substr(0, dash), a)) return false;
            if (!readNum(tok.substr(dash + 1), b)) return false;
            if (a > b) return false;
        }
        if (a < 1 || b < 1 || a > pageCount) return false;
        if (b > pageCount) b = pageCount;
        if (b - a > 20000) return false;
        for (long p = a; p <= b; ++p) uniq.insert((int)p);
        if (uniq.size() > 20000) return false;
    }
    if (uniq.empty()) return false;
    out.assign(uniq.begin(), uniq.end());
    return true;
}

// 多页/每张纸的网格：nup = 1,2,4,6,9,16；orient 0 纵向 1 横向
void NupGrid(int nup, int orient, int* cols, int* rows) {
    int c = 1, r = 1;
    switch (nup) {
        case 2: c = orient ? 2 : 1; r = orient ? 1 : 2; break;
        case 4: c = 2; r = 2; break;
        case 6: c = orient ? 3 : 2; r = orient ? 2 : 3; break;
        case 9: c = 3; r = 3; break;
        case 16: c = 4; r = 4; break;
        default: c = 1; r = 1; break;
    }
    if (cols) *cols = c;
    if (rows) *rows = r;
}

// PDF 打印位图属性：灰度 + 节省墨水/墨粉（整体减淡，向白纸靠拢）
void BuildPdfPrintAttr(Gdiplus::ImageAttributes& ia, bool gray, bool saver) {
    Gdiplus::ColorMatrix cm{};
    for (int i = 0; i < 5; ++i) cm.m[i][i] = 1.0f;
    if (gray) {
        const float wr = 0.299f, wg = 0.587f, wb = 0.114f;
        cm.m[0][0] = wr; cm.m[0][1] = wr; cm.m[0][2] = wr;
        cm.m[1][0] = wg; cm.m[1][1] = wg; cm.m[1][2] = wg;
        cm.m[2][0] = wb; cm.m[2][1] = wb; cm.m[2][2] = wb;
    }
    if (saver) {
        const float k = 0.80f, add = 0.20f;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) cm.m[r][c] *= k;
        cm.m[4][0] = add;
        cm.m[4][1] = add;
        cm.m[4][2] = add;
    }
    ia.SetColorMatrix(&cm);
}

}  // namespace

// 取某页的位图；多页文档里不是当前页就现解一张（*owned 表示要自己 delete）
Gdiplus::Bitmap* ViewerApp::PrintSourcePage(int pageIndex, bool* owned) {
    if (owned) *owned = false;
    const int pages = (doc_.pageCount > 1) ? doc_.pageCount : 1;
    if (pages <= 1 || pageIndex == doc_.pageIndex || pageIndex == contPixPage_) return doc_.bmp;
    DIB32 tmp;
    if (!DecodePageThumb(doc_.path, doc_.codec, pageIndex, tmp, 2400)) return nullptr;
    if (tmp.w <= 0 || tmp.h <= 0) return nullptr;
    // 不能直接用 src.Clone：src 是基于外部像素缓冲的 Bitmap，Clone 出来的对象在 tmp 释放后
    // 会变空白（实测多页打印第 2 页起整页空白）。这里拷贝进 GDI+ 自己分配内存的 Bitmap。
    Gdiplus::Bitmap* copy = new Gdiplus::Bitmap(tmp.w, tmp.h, PixelFormat32bppPARGB);
    if (!copy || copy->GetLastStatus() != Gdiplus::Ok) {
        delete copy;
        return nullptr;
    }
    Gdiplus::Rect rr(0, 0, tmp.w, tmp.h);
    Gdiplus::BitmapData bd{};
    if (copy->LockBits(&rr, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Gdiplus::Ok) {
        delete copy;
        return nullptr;
    }
    const int rowBytes = std::min(tmp.stride, bd.Stride > 0 ? bd.Stride : -bd.Stride);
    for (int y = 0; y < tmp.h; ++y)
        memcpy((BYTE*)bd.Scan0 + (ptrdiff_t)y * bd.Stride,
               tmp.bits.data() + (size_t)y * (size_t)tmp.stride, (size_t)rowBytes);
    copy->UnlockBits(&bd);
    if (owned) *owned = true;
    return copy;
}

void ViewerApp::PrintPaperMm(float* wmm, float* hmm) const {
    static const float kPaper[4][2] = {
        {210.0f, 297.0f}, {297.0f, 420.0f}, {148.0f, 210.0f}, {215.9f, 279.4f}};
    int pi = printPaper_;
    if (pi < 0 || pi > 3) pi = 0;
    float w = kPaper[pi][0], h = kPaper[pi][1];
    if (printOrient_ == 1) std::swap(w, h);
    if (wmm) *wmm = w;
    if (hmm) *hmm = h;
}

int ViewerApp::PrintNup() const {
    static const int kNup[4] = {1, 2, 4, 6};
    int i = printNupIdx_;
    if (i < 0 || i > 3) i = 0;
    return kNup[i];
}

int ViewerApp::PrintTotalSheets() const {
    const int src = std::max(1, printSrcPages_);
    if (printRange_ == 1) return 1;
    const int nup = PrintNup();
    return std::max(1, (src + nup - 1) / nup);
}

void ViewerApp::PrintPreviewReset() {
    printSrcPages_ = (doc_.Valid() && doc_.pageCount > 1) ? doc_.pageCount : 1;
    printPages_ = PrintTotalSheets();
    if (printRange_ == 1) printPage_ = 0;
    if (printPage_ < 0) printPage_ = 0;
    if (printPage_ > printPages_ - 1) printPage_ = printPages_ - 1;
}

int ViewerApp::PrintOptionCount(int opt) const {
    static const int kCount[7] = {4, 2, 4, 2, 4, 2, 2};
    return (opt >= 0 && opt < 7) ? kCount[opt] : 0;
}

int ViewerApp::PrintOptionCurrent(int opt) const {
    switch (opt) {
        case 0: return (printPaper_ >= 0 && printPaper_ < 4) ? printPaper_ : 0;
        case 1: return printOrient_ ? 1 : 0;
        case 2: return (printMargin_ >= 0 && printMargin_ < 4) ? printMargin_ : 0;
        case 3: return (printScaleMode_ >= 0 && printScaleMode_ < 2) ? printScaleMode_ : 0;
        case 4: return (printNupIdx_ >= 0 && printNupIdx_ < 4) ? printNupIdx_ : 0;
        case 5: return printGray_ ? 1 : 0;
        case 6: return printRange_ ? 1 : 0;
        default: return 0;
    }
}

const wchar_t* ViewerApp::PrintOptionLabel(int opt, int idx) const {
    static const wchar_t* kPaper[4] = {L"A4", L"A3", L"A5", L"Letter"};
    static const wchar_t* kOrient[2] = {L"纵向", L"横向"};
    static const wchar_t* kMargin[4] = {L"无", L"窄 5mm", L"标准 12mm", L"宽 20mm"};
    static const wchar_t* kScale[2] = {L"适应页面", L"填满页面（裁切）"};
    static const wchar_t* kNup[4] = {L"1 页", L"2 页", L"4 页", L"6 页"};
    static const wchar_t* kColor[2] = {L"彩色", L"黑白"};
    static const wchar_t* kRange[2] = {L"全部页面", L"仅当前页"};
    if (idx < 0 || idx >= PrintOptionCount(opt)) return L"";
    switch (opt) {
        case 0: return kPaper[idx];
        case 1: return Tr(kOrient[idx]);
        case 2: return Tr(kMargin[idx]);
        case 3: return Tr(kScale[idx]);
        case 4: return Tr(kNup[idx]);
        case 5: return Tr(kColor[idx]);
        case 6: return Tr(kRange[idx]);
        default: return L"";
    }
}

RECT ViewerApp::PrintDropRect(int opt) const {
    if (opt < 0 || opt >= 7) return RECT{0, 0, 0, 0};
    const int count = PrintOptionCount(opt);
    const int ih = S(34), pad = S(4);
    const int h = count * ih + pad * 2;
    const RECT& base = rcPrintOpt_[opt];
    RECT r{base.left, base.bottom + S(4), base.right, base.bottom + S(4) + h};
    if (r.bottom > H_ - S(12)) {  // 底部放不下就向上展开
        r.bottom = base.top - S(4);
        r.top = r.bottom - h;
    }
    return r;
}

int ViewerApp::PrintDropItemAt(int x, int y, int opt) const {
    if (opt < 0 || opt >= 7) return -1;
    RECT r = PrintDropRect(opt);
    POINT p{x, y};
    if (!PtInRect(&r, p)) return -1;
    const int ih = S(34), pad = S(4);
    int idx = (y - (r.top + pad)) / ih;
    if (idx < 0 || idx >= PrintOptionCount(opt)) return -1;
    return idx;
}

void ViewerApp::PrintSetSetting(int opt, int val) {
    const int oldNup = PrintNup();
    const int firstSrc = (printRange_ == 1) ? (doc_.Valid() ? doc_.pageIndex : 0) : printPage_ * oldNup;
    if (val < 0 || val >= PrintOptionCount(opt)) return;
    switch (opt) {
        case 0: printPaper_ = val; break;
        case 1: printOrient_ = val; break;
        case 2: printMargin_ = val; break;
        case 3: printScaleMode_ = val; break;
        case 4: printNupIdx_ = val; break;
        case 5: printGray_ = val; break;
        case 6: printRange_ = val; break;
        default: return;
    }
    printDrop_ = -1;
    printHover_ = 0;
    printSrcPages_ = (doc_.Valid() && doc_.pageCount > 1) ? doc_.pageCount : 1;
    printPages_ = PrintTotalSheets();
    if (printRange_ == 1) {
        printPage_ = 0;
    } else {
        const int newNup = PrintNup();
        printPage_ = std::max(0, firstSrc / newNup);
        if (printPage_ > printPages_ - 1) printPage_ = printPages_ - 1;
    }
    printSheetPage_ = -1;
    PrintPreviewLayout();
    Invalidate();
}

void ViewerApp::CadPrintRebuildLayers() {
    cadPrintLayers_.clear();
    cadPrintLayerScroll_ = 0;
    if (cad_) CadSceneLayers(*cad_, cadPrintLayers_);
}

void ViewerApp::CadPrintOpen() {
    if (!cad_) return;
    cadPrintOpen_ = true;
    printOpen_ = false;
    cadPrintTool_ = 0;              // 默认平移
    cadPrintPop_ = -1;
    cadPrintLwPanel_ = true;        // 默认展开「线宽设置」
    cadPrintLwOn_ = true;
    cadPrintMono_ = false;
    cadPrintLwScale_ = 1.0f;
    cadPrintClipValid_ = false;
    cadPrintViewZoom_ = 1.0f;
    cadPrintPanX_ = 0.0f;
    cadPrintPanY_ = 0.0f;
    cadPrintDragging_ = false;
    cadPrintDragMode_ = 0;
    cadPrintHover_ = 0;
    cadPrintPress_ = 0;
    // CAD 图纸默认横向、A4、标准页边距、1 份（可在工具栏里改）
    printOrient_ = 1;
    printPaper_ = 0;
    printMargin_ = 2;
    printCopies_ = 1;
    if (cadPrintPrinter_.empty()) {
        PRINTDLGW q{};
        if (OpenPrinterDC(hwnd_, false, q, printPaper_, printOrient_)) {
            if (q.hDevNames) {
                DEVNAMES* dn = (DEVNAMES*)GlobalLock(q.hDevNames);
                if (dn) {
                    const wchar_t* names = (const wchar_t*)dn;
                    const wchar_t* dev = names + dn->wDeviceOffset;
                    if (dev && *dev) cadPrintPrinter_ = dev;
                    GlobalUnlock(q.hDevNames);
                }
            }
            if (cadPrintDevMode_.empty() && q.hDevMode) {
                DEVMODEW* dm = (DEVMODEW*)GlobalLock(q.hDevMode);
                if (dm) {
                    size_t sz = (size_t)dm->dmSize + dm->dmDriverExtra;
                    if (sz >= sizeof(DEVMODEW)) {
                        cadPrintDevMode_.assign((const BYTE*)dm, (const BYTE*)dm + sz);
                    }
                    GlobalUnlock(q.hDevMode);
                }
            }
            ClosePrinterDC(q);
        }
    }
    if (cadPrintPrinter_.empty()) cadPrintPrinter_ = L"默认打印机";
    CadPrintRebuildLayers();
    CadPrintLayout();
    Invalidate();
}

void ViewerApp::CadPrintClose() {
    cadPrintOpen_ = false;
    CadPrintReleaseViewCache();
    cadPrintPop_ = -1;
    cadPrintDragging_ = false;
    cadPrintDragMode_ = 0;
    cadPrintHover_ = 0;
    cadPrintPress_ = 0;
    if (GetCapture() == hwnd_) ReleaseCapture();
    Invalidate();
}

void ViewerApp::CadPrintLayout() {
    cadPrintHeaderH_ = S(38);
    cadPrintToolbarH_ = S(46);
    cadPrintWsTop_ = cadPrintHeaderH_ + cadPrintToolbarH_;
    for (auto& r : cadPrintBtnRc_) SetRectEmpty(&r);
    SetRectEmpty(&cadPrintLwRc_);
    SetRectEmpty(&cadPrintLwMinusRc_);
    SetRectEmpty(&cadPrintLwPlusRc_);
    SetRectEmpty(&cadPrintLwCloseRc_);
    SetRectEmpty(&cadPrintPopRc_);
    cadPrintPopItemCount_ = 0;
    for (auto& r : cadPrintPopItemRc_) SetRectEmpty(&r);

    // 顶部工具条：左侧 5 个操作 + 右侧 9 个显示工具 + 关闭
    static const int leftIds[5] = {1, 2, 3, 4, 5};
    static const int leftW[5] = {92, 92, 92, 92, 102};
    int y0 = cadPrintHeaderH_ + S(4);
    int hh = S(38);
    int x = S(12);
    for (int i = 0; i < 5; ++i) {
        int w = S(leftW[i]);
        cadPrintBtnRc_[leftIds[i]] = {x, y0, x + w, y0 + hh};
        x += w + S(4);
    }
    static const int rightIds[9] = {6, 7, 8, 9, 10, 11, 12, 13, 14};
    static const int rightW[9] = {64, 64, 64, 64, 64, 64, 94, 64, 64};
    int totalRight = 0;
    for (int i = 0; i < 9; ++i) totalRight += S(rightW[i]) + (i ? S(2) : 0);
    int rx = W_ - S(12) - totalRight;
    if (rx < x + S(10)) rx = x + S(10);  // 窄窗口尽量不重叠
    x = rx;
    for (int i = 0; i < 9; ++i) {
        int w = S(rightW[i]);
        cadPrintBtnRc_[rightIds[i]] = {x, y0, x + w, y0 + hh};
        x += w + S(2);
    }
    cadPrintBtnRc_[15] = {W_ - S(42), S(5), W_ - S(10), S(33)};

    // 线宽设置浮动面板
    if (cadPrintLwPanel_) {
        int px = S(14), py = cadPrintWsTop_ + S(12), pw = S(196), ph = S(116);
        cadPrintLwRc_ = {px, py, px + pw, py + ph};
        cadPrintLwCloseRc_ = {px + pw - S(30), py + S(6), px + pw - S(8), py + S(28)};
        int by = py + S(44), bs = S(28);
        cadPrintLwMinusRc_ = {px + S(16), by, px + S(16) + bs, by + bs};
        cadPrintLwPlusRc_ = {px + pw - S(16) - bs, by, px + pw - S(16), by + bs};
    }

    // 弹出面板
    if (cadPrintPop_ >= 0) {
        int pw = S(300), ph = S(132), px = S(12), py = cadPrintWsTop_ + S(4);
        switch (cadPrintPop_) {
            case 0: pw = S(320); ph = S(128); px = cadPrintBtnRc_[1].left; break;
            case 1: pw = S(248); ph = S(128); px = cadPrintBtnRc_[2].left; break;
            case 2: pw = S(322); ph = S(224); px = cadPrintBtnRc_[3].left; break;
            case 3: pw = S(320); ph = S(132); px = cadPrintBtnRc_[4].left; break;
            case 4: pw = S(248); px = cadPrintBtnRc_[10].left; break;
            default: break;
        }
        if (px + pw > W_ - S(8)) px = W_ - S(8) - pw;
        if (px < S(8)) px = S(8);
        if (cadPrintPop_ == 4) {
            int n = (int)cadPrintLayers_.size();
            int rows = std::min(n, 10);
            int maxRows = (H_ - py - S(62)) / std::max(1, S(28));
            if (maxRows < 1) maxRows = 1;
            if (rows > maxRows) rows = maxRows;
            if (rows < 1) rows = 1;
            cadPrintPopItemCount_ = rows;
            ph = S(44) + rows * S(28) + S(18);
            cadPrintPopRc_ = {px, py, px + pw, py + ph};
            for (int i = 0; i < rows; ++i) {
                int iy = py + S(42) + i * S(28);
                cadPrintPopItemRc_[i] = {px + S(8), iy, px + pw - S(8), iy + S(28)};
            }
        } else {
            if (py + ph > H_ - S(8)) py = std::max(cadPrintWsTop_ + S(2), H_ - S(8) - ph);
            cadPrintPopRc_ = {px, py, px + pw, py + ph};
            if (cadPrintPop_ == 0) {
                cadPrintPopItemCount_ = 1;
                cadPrintPopItemRc_[0] = {px + S(16), py + ph - S(44), px + pw - S(16), py + ph - S(12)};
            } else if (cadPrintPop_ == 1) {
                cadPrintPopItemCount_ = 2;
                cadPrintPopItemRc_[0] = {px + S(20), py + S(54), px + S(48), py + S(82)};
                cadPrintPopItemRc_[1] = {px + pw - S(48), py + S(54), px + pw - S(20), py + S(82)};
            } else if (cadPrintPop_ == 2) {
                cadPrintPopItemCount_ = 10;
                // 纸张 4 项
                int cw = (pw - S(32) - S(18)) / 4;
                for (int i = 0; i < 4; ++i) {
                    int ix = px + S(16) + i * (cw + S(6));
                    cadPrintPopItemRc_[i] = {ix, py + S(56), ix + cw, py + S(86)};
                }
                // 方向 2 项
                cw = S(86);
                for (int i = 0; i < 2; ++i) {
                    int ix = px + S(16) + i * (cw + S(8));
                    cadPrintPopItemRc_[4 + i] = {ix, py + S(110), ix + cw, py + S(140)};
                }
                // 页边距 4 项
                cw = (pw - S(32) - S(18)) / 4;
                for (int i = 0; i < 4; ++i) {
                    int ix = px + S(16) + i * (cw + S(6));
                    cadPrintPopItemRc_[6 + i] = {ix, py + S(164), ix + cw, py + S(194)};
                }
            } else if (cadPrintPop_ == 3) {
                cadPrintPopItemCount_ = 1;
                cadPrintPopItemRc_[0] = {px + S(16), py + ph - S(46), px + pw - S(16), py + ph - S(12)};
            }
        }
    }

    // 纸面预览位置：把整张纸按窗口大小适配，再叠加预览平移/缩放
    int wsX = 0, wsY = cadPrintWsTop_, wsW = W_, wsH = H_ - cadPrintWsTop_;
    float wmm = 210.0f, hmm = 297.0f;
    PrintPaperMm(&wmm, &hmm);
    float availW = std::max(80.0f, (float)wsW - (float)S(64));
    float availH = std::max(80.0f, (float)wsH - (float)S(64));
    float k = std::min(availW / std::max(1.0f, wmm), availH / std::max(1.0f, hmm));
    float bw = wmm * k, bh = hmm * k;
    float z = std::max(0.25f, std::min(8.0f, cadPrintViewZoom_));
    float pw = bw * z, ph = bh * z;
    float cx = (float)wsX + (float)wsW * 0.5f + cadPrintPanX_;
    float cy = (float)wsY + (float)wsH * 0.5f + cadPrintPanY_;
    cadPrintPaperRc_ = {(LONG)lround(cx - pw * 0.5f), (LONG)lround(cy - ph * 0.5f),
                        (LONG)lround(cx + pw * 0.5f), (LONG)lround(cy + ph * 0.5f)};
    static const float kCadMargin[4] = {0.0f, 5.0f, 12.0f, 20.0f};
    int mi = (printMargin_ >= 0 && printMargin_ < 4) ? printMargin_ : 2;
    float mx = pw * kCadMargin[mi] / std::max(1.0f, wmm);
    float my = ph * kCadMargin[mi] / std::max(1.0f, hmm);
    cadPrintPrintableRc_ = {cadPrintPaperRc_.left + (LONG)lround(mx),
                            cadPrintPaperRc_.top + (LONG)lround(my),
                            cadPrintPaperRc_.right - (LONG)lround(mx),
                            cadPrintPaperRc_.bottom - (LONG)lround(my)};
}

int ViewerApp::CadPrintHitTest(int x, int y) {
    if (!cadPrintOpen_) return 0;
    CadPrintLayout();
    POINT p{x, y};
    for (int id = 1; id <= 15; ++id) {
        if (PtInRect(&cadPrintBtnRc_[id], p)) return id;
    }
    if (cadPrintLwPanel_ && cadPrintLwRc_.right > cadPrintLwRc_.left) {
        if (PtInRect(&cadPrintLwMinusRc_, p)) return 21;
        if (PtInRect(&cadPrintLwPlusRc_, p)) return 22;
        if (PtInRect(&cadPrintLwCloseRc_, p)) return 23;
    }
    if (cadPrintPop_ >= 0) {
        for (int i = 0; i < cadPrintPopItemCount_ && i < 16; ++i) {
            if (cadPrintPopItemRc_[i].right > cadPrintPopItemRc_[i].left &&
                PtInRect(&cadPrintPopItemRc_[i], p))
                return 30 + i;
        }
    }
    return 0;
}

void ViewerApp::CadPrintClick(int id) {
    if (!cadPrintOpen_) return;
    if (id == 15) {  // 关闭
        CadPrintClose();
        return;
    }
    if (id >= 1 && id <= 4) {
        cadPrintPop_ = (cadPrintPop_ == id - 1) ? -1 : (id - 1);
        if (cadPrintPop_ == 4) cadPrintLayerScroll_ = 0;
        cadPrintHover_ = id;
        Invalidate();
        return;
    }
    if (id == 5) {  // 确认打印
        CadPrintConfirm();
        return;
    }
    if (id >= 6 && id <= 14) {
        cadPrintPop_ = -1;
        switch (id) {
            case 6:
                if (cadPrintTool_ == 2) {
                    cadPrintViewZoom_ = 1.0f;
                    cadPrintPanX_ = cadPrintPanY_ = 0.0f;
                }
                cadPrintTool_ = 0;
                break;                                             // 平移
            case 7:
                if (cadPrintTool_ == 2) {
                    cadPrintViewZoom_ = 1.0f;
                    cadPrintPanX_ = cadPrintPanY_ = 0.0f;
                }
                cadPrintTool_ = 1;
                break;                                             // 缩放
            case 8:
                if (cadPrintTool_ != 2) {
                    cadPrintViewZoom_ = 1.0f;
                    cadPrintPanX_ = cadPrintPanY_ = 0.0f;
                }
                cadPrintTool_ = 2;
                cadPrintPop_ = -1;
                break;  // 框选（完整图纸视图，可缩放后重复框选）
            case 9:                                           // 全图：清除框选并复位预览
                cadPrintClipValid_ = false;
                cadPrintViewZoom_ = 1.0f;
                cadPrintPanX_ = cadPrintPanY_ = 0.0f;
                cadPrintTool_ = 0;
                break;
            case 10: cadPrintPop_ = 4; cadPrintLayerScroll_ = 0; break;  // 图层
            case 11: cadPrintLwOn_ = !cadPrintLwOn_; break;    // 线宽
            case 12: cadPrintLwPanel_ = !cadPrintLwPanel_; break;  // 线宽设置
            case 13: cadPrintMono_ = true; break;              // 黑白
            case 14: cadPrintMono_ = false; break;             // 彩色
            default: break;
        }
        cadPrintHover_ = id;
        Invalidate();
        return;
    }
    if (id == 21) {  // 线宽 -
        cadPrintLwScale_ = std::max(0.1f, (float)((int)lround(cadPrintLwScale_ * 10.0f) - 1) / 10.0f);
        Invalidate();
        return;
    }
    if (id == 22) {  // 线宽 +
        cadPrintLwScale_ = std::min(4.0f, (float)((int)lround(cadPrintLwScale_ * 10.0f) + 1) / 10.0f);
        Invalidate();
        return;
    }
    if (id == 23) {  // 关闭线宽设置面板
        cadPrintLwPanel_ = false;
        cadPrintHover_ = 0;
        Invalidate();
        return;
    }
    if (id >= 30 && id < 46) {
        int item = id - 30;
        switch (cadPrintPop_) {
            case 0:  // 打印设置：选择打印机 / 属性
                if (item == 0) CadPrintChoosePrinter();
                break;
            case 1:  // 份数
                if (item == 0) printCopies_ = std::max(1, printCopies_ - 1);
                else if (item == 1) printCopies_ = std::min(99, printCopies_ + 1);
                break;
            case 2:  // 页面设置
                if (item >= 0 && item <= 3) printPaper_ = item;
                else if (item == 4) printOrient_ = 0;
                else if (item == 5) printOrient_ = 1;
                else if (item >= 6 && item <= 9) printMargin_ = item - 6;
                CadPrintLayout();
                break;
            case 3:  // 批量打印
                if (item == 0) {
                    cadPrintPop_ = -1;
                    CadPrintBatch();
                    return;
                }
                break;
            case 4: {  // 图层可见性
                int idx = cadPrintLayerScroll_ + item;
                if (idx >= 0 && idx < (int)cadPrintLayers_.size()) {
                    cadPrintLayers_[idx].visible = !cadPrintLayers_[idx].visible;
                }
                break;
            }
            default: break;
        }
        Invalidate();
    }
}

bool ViewerApp::CadPrintRegion(double* x0, double* y0, double* x1, double* y1) const {
    if (cadPrintClipValid_) {
        if (x0) *x0 = std::min(cadPrintClipX0_, cadPrintClipX1_);
        if (x1) *x1 = std::max(cadPrintClipX0_, cadPrintClipX1_);
        if (y0) *y0 = std::min(cadPrintClipY0_, cadPrintClipY1_);
        if (y1) *y1 = std::max(cadPrintClipY0_, cadPrintClipY1_);
        return true;
    }
    if (!cad_) return false;
    CadSceneBounds(*cad_, x0, y0, x1, y1);
    return true;
}

void ViewerApp::CadPrintScreenToWorld(int x, int y, double& wx, double& wy) const {
    wx = 0;
    wy = 0;
    if (!cadPrintClipValid_ && !cad_) return;
    double rx0 = 0, ry0 = 0, rx1 = 1, ry1 = 1;
    if (cadPrintTool_ == 2 && cad_) {
        CadSceneBounds(*cad_, &rx0, &ry0, &rx1, &ry1);  // 框选时始终按完整图纸映射
    } else if (!CadPrintRegion(&rx0, &ry0, &rx1, &ry1)) {
        return;
    }
    double rw = std::max(1e-9, rx1 - rx0), rh = std::max(1e-9, ry1 - ry0);
    RECT pr = cadPrintPrintableRc_;
    double pw = std::max(1.0, (double)(pr.right - pr.left));
    double ph = std::max(1.0, (double)(pr.bottom - pr.top));
    double s = std::min(pw / rw, ph / rh);
    double pcx = ((double)pr.left + (double)pr.right) * 0.5;
    double pcy = ((double)pr.top + (double)pr.bottom) * 0.5;
    double rcx = (rx0 + rx1) * 0.5, rcy = (ry0 + ry1) * 0.5;
    wx = rcx + ((double)x - pcx) / s;
    wy = rcy - ((double)y - pcy) / s;
}

void ViewerApp::CadPrintZoomAt(int x, int y, float factor) {
    if (factor <= 0) return;
    float nz = std::max(0.25f, std::min(8.0f, cadPrintViewZoom_ * factor));
    float actual = nz / std::max(0.01f, cadPrintViewZoom_);
    float cx = (float)W_ * 0.5f;
    float cy = (float)cadPrintWsTop_ + (float)(H_ - cadPrintWsTop_) * 0.5f;
    float mx = (float)x - cx;
    float my = (float)y - cy;
    cadPrintPanX_ = mx - (mx - cadPrintPanX_) * actual;
    cadPrintPanY_ = my - (my - cadPrintPanY_) * actual;
    cadPrintViewZoom_ = nz;
    Invalidate();
}

void ViewerApp::CadPrintDrawSheet(Gdiplus::Graphics& g, const CadScene& scene, float pageW,
                                  float pageH, const std::set<std::string>& hidden, bool useClip,
                                  const RECT* viewport, float lineRefW) {
    if (pageW <= 1.0f || pageH <= 1.0f) return;
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    g.FillRectangle(&white, 0.0f, 0.0f, pageW, pageH);
    float wmm = 210.0f, hmm = 297.0f;
    PrintPaperMm(&wmm, &hmm);
    static const float kCadMargin[4] = {0.0f, 5.0f, 12.0f, 20.0f};
    int mi = (printMargin_ >= 0 && printMargin_ < 4) ? printMargin_ : 2;
    float mx = pageW * kCadMargin[mi] / std::max(1.0f, wmm);
    float my = pageH * kCadMargin[mi] / std::max(1.0f, hmm);
    float ax = mx, ay = my, aw = pageW - 2.0f * mx, ah = pageH - 2.0f * my;
    if (aw < 10.0f || ah < 10.0f) {
        ax = pageW * 0.03f;
        ay = pageH * 0.03f;
        aw = pageW - 2.0f * ax;
        ah = pageH - 2.0f * ay;
    }
    double rx0 = 0, ry0 = 0, rx1 = 1, ry1 = 1;
    if (useClip && cadPrintClipValid_) {
        rx0 = std::min(cadPrintClipX0_, cadPrintClipX1_);
        rx1 = std::max(cadPrintClipX0_, cadPrintClipX1_);
        ry0 = std::min(cadPrintClipY0_, cadPrintClipY1_);
        ry1 = std::max(cadPrintClipY0_, cadPrintClipY1_);
    } else {
        CadSceneBounds(scene, &rx0, &ry0, &rx1, &ry1);
    }
    double rw = rx1 - rx0, rh = ry1 - ry0;
    if (rw < 1e-9) rw = 1.0;
    if (rh < 1e-9) rh = 1.0;
    double s = std::min((double)aw / rw, (double)ah / rh);
    if (s <= 0) return;
    double rcx = (rx0 + rx1) * 0.5, rcy = (ry0 + ry1) * 0.5;
    double scx = 0, scy = 0, sceneScale = 1.0;
    int bw = 0, bh = 0;
    CadSceneInfo(scene, &scx, &scy, &sceneScale, &bw, &bh);
    if (sceneScale < 1e-12) sceneScale = 1.0;
    float zoom = (float)(s / sceneScale);
    if (zoom <= 0.0f) return;
    CadPrintOptions opt;
    opt.whitePaper = true;
    opt.monochrome = cadPrintMono_;
    opt.useLineWeight = cadPrintLwOn_;
    opt.lineWeightScale = cadPrintLwScale_;
    // 基准线宽 0.28mm（按纸张物理宽度换算成当前输出像素），线宽缩放范围 0.1~4 倍
    // 预览放大时用未放大的基准宽度，避免线宽随视口倍率变粗发糊
    float refW = (lineRefW > 1.0f) ? lineRefW : pageW;
    opt.baseLinePx = std::max(0.7f, refW * (0.28f / std::max(1.0f, wmm)));
    opt.hiddenLayers = &hidden;
    if (viewport) {
        // 只绘制当前可视区域对应的世界范围，放大后预览不再遍历整份图纸
        const double ofx = (double)ax + (double)aw * 0.5;
        const double ofy = (double)ay + (double)ah * 0.5;
        double vx0 = std::max(ofx - aw * 0.5, std::min(ofx + aw * 0.5, (double)viewport->left));
        double vx1 = std::max(ofx - aw * 0.5, std::min(ofx + aw * 0.5, (double)viewport->right));
        double vy0 = std::max(ofy - ah * 0.5, std::min(ofy + ah * 0.5, (double)viewport->top));
        double vy1 = std::max(ofy - ah * 0.5, std::min(ofy + ah * 0.5, (double)viewport->bottom));
        if (vx1 > vx0 && vy1 > vy0) {
            double wx0 = rcx + (vx0 - ofx) / s;
            double wx1 = rcx + (vx1 - ofx) / s;
            double wy1 = rcy - (vy0 - ofy) / s;
            double wy0 = rcy - (vy1 - ofy) / s;
            double mxx = std::fabs(wx1 - wx0) * 0.03 + 1e-6;
            double myy = std::fabs(wy1 - wy0) * 0.03 + 1e-6;
            opt.hasCull = true;
            opt.cullX0 = std::min(wx0, wx1) - mxx;
            opt.cullX1 = std::max(wx0, wx1) + mxx;
            opt.cullY0 = std::min(wy0, wy1) - myy;
            opt.cullY1 = std::max(wy0, wy1) + myy;
        }
    }
    Gdiplus::GraphicsState gs = g.Save();
    g.SetClip(Gdiplus::RectF(ax, ay, aw, ah), Gdiplus::CombineModeIntersect);
    double tx = ((double)ax + (double)aw * 0.5) + s * (scx - rcx);
    double ty = ((double)ay + (double)ah * 0.5) - s * (scy - rcy);
    g.TranslateTransform((Gdiplus::REAL)tx, (Gdiplus::REAL)ty);
    PaintCadScenePrint(g, scene, zoom, opt);
    g.Restore(gs);
}

void ViewerApp::CadPrintReleaseViewCache() {
    if (cadPrintViewBmp_) {
        delete cadPrintViewBmp_;
        cadPrintViewBmp_ = nullptr;
    }
    cadPrintViewKey_ = 0;
    cadPrintViewW_ = cadPrintViewH_ = 0;
}

unsigned long long ViewerApp::CadPrintViewCacheKey(const RECT& vis) const {
    unsigned long long h = 1469598103934665603ULL;
    auto mix = [&](unsigned long long v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    auto mixF = [&](double v) {
        unsigned long long b = 0;
        std::memcpy(&b, &v, sizeof(v));
        mix(b);
    };
    mix((unsigned long long)(uintptr_t)cad_.get());
    mix(cadPrintTool_ == 2 ? 1ULL : 0ULL);
    bool useClip = (cadPrintTool_ != 2) && cadPrintClipValid_;
    mix(useClip ? 1ULL : 0ULL);
    if (useClip) {
        mixF(cadPrintClipX0_); mixF(cadPrintClipY0_);
        mixF(cadPrintClipX1_); mixF(cadPrintClipY1_);
    }
    mix((unsigned long long)printPaper_);
    mix((unsigned long long)printOrient_);
    mix((unsigned long long)printMargin_);
    mix(cadPrintMono_ ? 1ULL : 0ULL);
    mix(cadPrintLwOn_ ? 1ULL : 0ULL);
    mixF(cadPrintLwScale_);
    mixF(cadPrintViewZoom_);
    mixF(cadPrintPanX_);
    mixF(cadPrintPanY_);
    mix((unsigned long long)vis.left); mix((unsigned long long)vis.top);
    mix((unsigned long long)vis.right); mix((unsigned long long)vis.bottom);
    mix((unsigned long long)cadPrintPaperRc_.left);
    mix((unsigned long long)cadPrintPaperRc_.top);
    mix((unsigned long long)cadPrintPaperRc_.right);
    mix((unsigned long long)cadPrintPaperRc_.bottom);
    mix((unsigned long long)W_); mix((unsigned long long)H_);
    for (const auto& l : cadPrintLayers_) {
        mix(l.visible ? 1ULL : 0ULL);
        for (unsigned char c : l.key) mix((unsigned long long)c + 17ULL);
        mix(0xFFULL);
    }
    return h;
}

Gdiplus::Bitmap* ViewerApp::CadPrintEnsureViewBitmap(const RECT& vis, unsigned long long key) {
    int vw = vis.right - vis.left, vh = vis.bottom - vis.top;
    if (!cad_ || vw <= 0 || vh <= 0) return nullptr;
    if (cadPrintViewBmp_ && cadPrintViewKey_ == key &&
        cadPrintViewW_ == vw && cadPrintViewH_ == vh)
        return cadPrintViewBmp_;
    CadPrintReleaseViewCache();
    cadPrintViewBmp_ = new Gdiplus::Bitmap(vw, vh, PixelFormat32bppPARGB);
    if (!cadPrintViewBmp_ || cadPrintViewBmp_->GetLastStatus() != Gdiplus::Ok) {
        CadPrintReleaseViewCache();
        return nullptr;
    }
    cadPrintViewBmp_->SetResolution((Gdiplus::REAL)std::max(72, (int)dpi_),
                                    (Gdiplus::REAL)std::max(72, (int)dpi_));
    {
        Gdiplus::Graphics gr(cadPrintViewBmp_);
        gr.Clear(Gdiplus::Color(255, 255, 255, 255));
        gr.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        gr.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        gr.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        float prX = (float)(cadPrintPaperRc_.left - vis.left);
        float prY = (float)(cadPrintPaperRc_.top - vis.top);
        gr.TranslateTransform(prX, prY);
        float pw = (float)std::max<LONG>(1, cadPrintPaperRc_.right - cadPrintPaperRc_.left);
        float ph = (float)std::max<LONG>(1, cadPrintPaperRc_.bottom - cadPrintPaperRc_.top);
        RECT localVp{vis.left - cadPrintPaperRc_.left, vis.top - cadPrintPaperRc_.top,
                     vis.right - cadPrintPaperRc_.left, vis.bottom - cadPrintPaperRc_.top};
        std::set<std::string> hidden;
        for (const auto& l : cadPrintLayers_)
            if (!l.visible) hidden.insert(l.key);
        bool useClip = (cadPrintTool_ != 2) && cadPrintClipValid_;
        float refW = pw / std::max(0.25f, cadPrintViewZoom_);
        CadPrintDrawSheet(gr, *cad_, pw, ph, hidden, useClip, &localVp, refW);
    }
    cadPrintViewKey_ = key;
    cadPrintViewW_ = vw;
    cadPrintViewH_ = vh;
    return cadPrintViewBmp_;
}

void ViewerApp::CadPrintChoosePrinter() {
    if (!cadPrintOpen_) return;
    PRINTDLGW pd{};
    pd.lStructSize = sizeof(pd);
    pd.hwndOwner = hwnd_;
    pd.nCopies = 1;
    pd.Flags = PD_RETURNDC | PD_ALLPAGES | PD_NOSELECTION | PD_NOPAGENUMS;
    if (PrintDlgW(&pd) == FALSE || !pd.hDC) {
        if (pd.hDevMode) GlobalFree(pd.hDevMode);
        if (pd.hDevNames) GlobalFree(pd.hDevNames);
        Invalidate();
        return;
    }
    std::wstring dev;
    if (pd.hDevNames) {
        DEVNAMES* dn = (DEVNAMES*)GlobalLock(pd.hDevNames);
        if (dn) {
            const wchar_t* names = (const wchar_t*)dn;
            const wchar_t* d = names + dn->wDeviceOffset;
            if (d && *d) dev = d;
            GlobalUnlock(pd.hDevNames);
        }
    }
    if (pd.hDevMode) {
        DEVMODEW* dm = (DEVMODEW*)GlobalLock(pd.hDevMode);
        if (dm) {
            size_t sz = (size_t)dm->dmSize + dm->dmDriverExtra;
            if (sz >= sizeof(DEVMODEW)) {
                cadPrintDevMode_.assign((const BYTE*)dm, (const BYTE*)dm + sz);
            }
            if (dev.empty() && dm->dmDeviceName[0]) dev = dm->dmDeviceName;
            GlobalUnlock(pd.hDevMode);
        }
    }
    if (!dev.empty()) cadPrintPrinter_ = dev;
    ClosePrinterDC(pd);
    Invalidate();
}

bool ViewerApp::CadPrintGetPrinterDC(PRINTDLGW& pd, HDC& hdc, bool& fromPd) {
    hdc = nullptr;
    fromPd = false;
    pd = PRINTDLGW{};
    if (!cadPrintPrinter_.empty() && !cadPrintDevMode_.empty() &&
        cadPrintDevMode_.size() >= sizeof(DEVMODEW)) {
        std::vector<BYTE> dmBytes = cadPrintDevMode_;
        DEVMODEW* dm = (DEVMODEW*)dmBytes.data();
        dm->dmFields |= DM_ORIENTATION | DM_PAPERSIZE | DM_COPIES;
        dm->dmOrientation = printOrient_ ? DMORIENT_LANDSCAPE : DMORIENT_PORTRAIT;
        dm->dmPaperSize = PaperToDevMode(printPaper_);
        dm->dmFields &= ~(DM_PAPERLENGTH | DM_PAPERWIDTH);
        dm->dmCopies = 1;  // 份数由应用逐份出页，避免驱动重复乘份数
        hdc = CreateDCW(L"WINSPOOL", cadPrintPrinter_.c_str(), nullptr, dm);
        if (hdc) return true;
    }
    if (!OpenPrinterDC(hwnd_, true, pd, printPaper_, printOrient_)) return false;
    hdc = pd.hDC;
    fromPd = true;
    return hdc != nullptr;
}

void ViewerApp::CadPrintConfirm() {
    if (!cad_ || !cadPrintOpen_) return;
    PRINTDLGW pd{};
    HDC hdc = nullptr;
    bool fromPd = false;
    if (!CadPrintGetPrinterDC(pd, hdc, fromPd)) return;  // 取消
    auto closeDc = [&]() {
        if (fromPd) ClosePrinterDC(pd);
        else if (hdc) DeleteDC(hdc);
    };
    const int pw = GetDeviceCaps(hdc, PHYSICALWIDTH);
    const int ph = GetDeviceCaps(hdc, PHYSICALHEIGHT);
    const int ox = GetDeviceCaps(hdc, PHYSICALOFFSETX);
    const int oy = GetDeviceCaps(hdc, PHYSICALOFFSETY);
    int destX = ox, destY = oy, destW = pw - 2 * ox, destH = ph - 2 * oy;
    if (destW <= 0 || destH <= 0) {
        destX = 0; destY = 0; destW = pw; destH = ph;
    }
    if (destW <= 0 || destH <= 0) {
        closeDc();
        MessageBoxW(hwnd_, Tr(L"打印失败：无法读取纸张尺寸，请检查打印机设置。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }
    float wmm = 210.0f, hmm = 297.0f;
    PrintPaperMm(&wmm, &hmm);
    const int kMaxSide = 2800;
    int rw, rh;
    if (wmm >= hmm) {
        rw = kMaxSide;
        rh = std::max(1, (int)lround((double)kMaxSide * (double)hmm / (double)wmm));
    } else {
        rh = kMaxSide;
        rw = std::max(1, (int)lround((double)kMaxSide * (double)wmm / (double)hmm));
    }
    std::set<std::string> hidden;
    for (const auto& li : cadPrintLayers_)
        if (!li.visible) hidden.insert(li.key);
    Gdiplus::Bitmap* sheet = new Gdiplus::Bitmap(rw, rh, PixelFormat32bppPARGB);
    if (!sheet || sheet->GetLastStatus() != Gdiplus::Ok) {
        delete sheet;
        closeDc();
        MessageBoxW(hwnd_, Tr(L"打印失败：内存不足，无法生成打印页面。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }
    {
        Gdiplus::Graphics g(sheet);
        g.SetPageUnit(Gdiplus::UnitPixel);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        CadPrintDrawSheet(g, *cad_, (float)rw, (float)rh, hidden, true);
        g.Flush();
    }
    std::wstring docName = BaseName(doc_.path);
    DOCINFOW di{};
    di.cbSize = sizeof(di);
    di.lpszDocName = docName.c_str();
    if (StartDocW(hdc, &di) <= 0) {
        delete sheet;
        closeDc();
        MessageBoxW(hwnd_, Tr(L"打印失败：无法启动打印任务，请检查打印机。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }
    int copies = std::max(1, std::min(99, printCopies_));
    for (int c = 0; c < copies; ++c) {
        if (StartPage(hdc) > 0) {
            BlitPageToDC(hdc, sheet, destX, destY, destW, destH);
            EndPage(hdc);
        }
    }
    EndDoc(hdc);
    delete sheet;
    closeDc();
    CadPrintClose();
}

void ViewerApp::CadPrintBatch() {
    if (!cad_ || !cadPrintOpen_) return;
    std::vector<std::wstring> paths;
    for (const auto& f : files_) {
        size_t dot = f.path.find_last_of(L'.');
        if (dot == std::wstring::npos) continue;
        std::wstring ext = f.path.substr(dot);
        for (auto& c : ext) c = (wchar_t)towlower(c);
        if (ext == L".dwg" || ext == L".dxf") paths.push_back(f.path);
    }
    if (paths.empty()) paths.push_back(doc_.path);
    PRINTDLGW pd{};
    HDC hdc = nullptr;
    bool fromPd = false;
    if (!CadPrintGetPrinterDC(pd, hdc, fromPd)) return;
    auto closeDc = [&]() {
        if (fromPd) ClosePrinterDC(pd);
        else if (hdc) DeleteDC(hdc);
    };
    const int pw = GetDeviceCaps(hdc, PHYSICALWIDTH);
    const int ph = GetDeviceCaps(hdc, PHYSICALHEIGHT);
    const int ox = GetDeviceCaps(hdc, PHYSICALOFFSETX);
    const int oy = GetDeviceCaps(hdc, PHYSICALOFFSETY);
    int destX = ox, destY = oy, destW = pw - 2 * ox, destH = ph - 2 * oy;
    if (destW <= 0 || destH <= 0) { destX = 0; destY = 0; destW = pw; destH = ph; }
    if (destW <= 0 || destH <= 0) {
        closeDc();
        MessageBoxW(hwnd_, Tr(L"打印失败：无法读取纸张尺寸，请检查打印机设置。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }
    float wmm = 210.0f, hmm = 297.0f;
    PrintPaperMm(&wmm, &hmm);
    const int kMaxSide = 2800;
    int rw, rh;
    if (wmm >= hmm) {
        rw = kMaxSide;
        rh = std::max(1, (int)lround((double)kMaxSide * (double)hmm / (double)wmm));
    } else {
        rh = kMaxSide;
        rw = std::max(1, (int)lround((double)kMaxSide * (double)wmm / (double)hmm));
    }
    std::set<std::string> hidden;
    for (const auto& li : cadPrintLayers_)
        if (!li.visible) hidden.insert(li.key);
    std::wstring folder = folder_.empty() ? L"批量打印" : BaseName(folder_);
    std::wstring docName = L"批量打印 - " + folder;
    DOCINFOW di{};
    di.cbSize = sizeof(di);
    di.lpszDocName = docName.c_str();
    if (StartDocW(hdc, &di) <= 0) {
        closeDc();
        MessageBoxW(hwnd_, Tr(L"批量打印失败：无法启动打印任务，请检查打印机。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }
    int printed = 0;
    int copies = std::max(1, std::min(99, printCopies_));
    for (const auto& path : paths) {
        std::shared_ptr<CadScene> scene;
        if (!doc_.path.empty() && _wcsicmp(path.c_str(), doc_.path.c_str()) == 0) scene = cad_;
        else scene = LoadCadScene(path, 0);
        if (!scene) continue;
        Gdiplus::Bitmap sheet(rw, rh, PixelFormat32bppPARGB);
        if (sheet.GetLastStatus() != Gdiplus::Ok) continue;
        {
            Gdiplus::Graphics g(&sheet);
            g.SetPageUnit(Gdiplus::UnitPixel);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            CadPrintDrawSheet(g, *scene, (float)rw, (float)rh, hidden, false);
            g.Flush();
        }
        for (int c = 0; c < copies; ++c) {
            if (StartPage(hdc) > 0) {
                BlitPageToDC(hdc, &sheet, destX, destY, destW, destH);
                EndPage(hdc);
            }
        }
        ++printed;
    }
    EndDoc(hdc);
    closeDc();
    if (printed <= 0) {
        MessageBoxW(hwnd_, Tr(L"批量打印：没有可打印的 CAD 图纸。"), Tr(L"打印"), MB_OK | MB_ICONINFORMATION);
        return;
    }
    CadPrintClose();
}

void ViewerApp::PrintCurrent() {
    if (!doc_.Valid()) return;
    if (cad_) {
        CadPrintOpen();
        return;
    }
    if (doc_.codec == Codec::Pdf) {
        PdfPrintOpen();
        return;
    }
    printOpen_ = true;
    printHover_ = 0;
    printPress_ = 0;
    printDrop_ = -1;
    printSrcPages_ = (doc_.pageCount > 1) ? doc_.pageCount : 1;
    printPages_ = PrintTotalSheets();
    if (printRange_ == 1) {
        printPage_ = 0;
    } else {
        const int cur = doc_.pageIndex >= 0 ? doc_.pageIndex : 0;
        printPage_ = std::min(printPages_ - 1, std::max(0, cur / PrintNup()));
    }
    printSheetPage_ = -1;
    PrintPreviewLayout();
    Invalidate();
}

void ViewerApp::PrintPreviewClose() {
    printOpen_ = false;
    printHover_ = 0;
    printPress_ = 0;
    printDrop_ = -1;
    if (printSheet_) {
        delete printSheet_;
        printSheet_ = nullptr;
    }
    printSheetPage_ = -1;
    Invalidate();
}

void ViewerApp::PrintPreviewGo(int delta) {
    int p = printPage_ + delta;
    if (p < 0) p = 0;
    if (p > printPages_ - 1) p = printPages_ - 1;
    if (p == printPage_) return;
    printPage_ = p;
    PrintPreviewLayout();
    Invalidate();
}

void ViewerApp::PrintPreviewLayout() {
    if (!printOpen_) return;

    float wmm = 210.0f, hmm = 297.0f;
    PrintPaperMm(&wmm, &hmm);
    const float aspect = (wmm > 0.0f) ? (hmm / wmm) : 1.414f;

    const int sideW = (W_ < S(900)) ? S(196) : S(236);
    const int sideX = S(24);
    const int topY = S(64);
    const int bottomH = S(88);
    const int panelH = std::max(S(280), H_ - topY - bottomH);
    rcPrintPanel_ = {sideX, topY, sideX + sideW, topY + panelH};

    const int rowX1 = sideX + S(12), rowX2 = sideX + sideW - S(12);
    int rowY = topY + S(48);
    const int rowH = S(42), rowGap = S(8);
    for (int i = 0; i < 7; ++i) {
        rcPrintOpt_[i] = {rowX1, rowY, rowX2, rowY + rowH};
        rowY += rowH + rowGap;
    }

    const int pvX = sideX + sideW + S(26);
    const int pvY = topY;
    const int pvW = std::max(S(160), W_ - pvX - S(28));
    const int pvH = std::max(S(160), H_ - topY - S(96));

    float paperH = (float)pvH;
    float paperW = paperH / aspect;
    if (paperW > (float)pvW) {
        paperW = (float)pvW;
        paperH = paperW * aspect;
    }
    if (paperH > (float)pvH) {
        paperH = (float)pvH;
        paperW = paperH / aspect;
    }
    const float left = (float)pvX + ((float)pvW - paperW) / 2.0f;
    const float top = (float)pvY + ((float)pvH - paperH) / 2.0f;
    rcPrintPaper_ = {(LONG)lround(left), (LONG)lround(top), (LONG)lround(left + paperW),
                     (LONG)lround(top + paperH)};

    const int bh = S(38);
    int by = rcPrintPaper_.bottom + S(14);
    const int maxBy = H_ - S(28) - bh;
    if (by > maxBy) by = maxBy;
    const int gap = S(12), bw = S(112);
    const int navW = (printPages_ > 1) ? (S(34) * 2 + S(58)) : 0;
    const int navGap = (printPages_ > 1) ? S(20) : 0;
    const int rowW = navW + navGap + bw * 2 + gap;
    int bx = (pvX + pvW / 2) - rowW / 2;
    if (bx < S(16)) bx = S(16);

    if (printPages_ > 1) {
        rcPrintPrev_ = {bx, by, bx + S(34), by + bh};
        rcPrintNext_ = {bx + S(34) + S(58), by, bx + S(34) + S(58) + S(34), by + bh};
        bx += navW + navGap;
    } else {
        rcPrintPrev_ = rcPrintNext_ = RECT{0, 0, 0, 0};
    }
    rcPrintB1_ = {bx, by, bx + bw, by + bh};
    rcPrintB2_ = {bx + bw + gap, by, bx + bw + gap + bw, by + bh};

    const int pw = rcPrintPaper_.right - rcPrintPaper_.left;
    const int ph = rcPrintPaper_.bottom - rcPrintPaper_.top;
    if (printSheet_ && printSheetPage_ == printPage_ && printSheetPxW_ == pw &&
        printSheetPxH_ == ph)
        return;
    PrintPreviewRebuild();
}

// 把一张纸画到 g 里：白纸 + 按当前设置排版（纸面尺寸 sw × sh，单位与 g 坐标一致）
void ViewerApp::DrawPrintSheet(Gdiplus::Graphics& g, int sheetIndex, float sw, float sh) {
    g.SetPageUnit(Gdiplus::UnitPixel);
    g.Clear(Gdiplus::Color(255, 255, 255, 255));
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    if (sw < 8.0f || sh < 8.0f) return;

    int srcPages = std::max(1, printSrcPages_);
    if (printRange_ == 0 && srcPages > (doc_.pageCount > 1 ? doc_.pageCount : 1))
        srcPages = (doc_.pageCount > 1) ? doc_.pageCount : 1;
    const int nup = PrintNup();
    const bool onlyCur = (printRange_ == 1);
    const int gridN = onlyCur ? 1 : nup;
    int cols = 1, rows = 1;
    if (gridN == 2) {
        if (printOrient_ == 0) { cols = 1; rows = 2; }
        else { cols = 2; rows = 1; }
    } else if (gridN == 4) {
        cols = 2; rows = 2;
    } else if (gridN == 6) {
        if (printOrient_ == 0) { cols = 2; rows = 3; }
        else { cols = 3; rows = 2; }
    }

    float wmm = 210.0f, hmm = 297.0f;
    PrintPaperMm(&wmm, &hmm);
    static const float kMarginMm[4] = {0.0f, 5.0f, 12.0f, 20.0f};
    int mi = printMargin_;
    if (mi < 0 || mi > 3) mi = 2;
    const float m = kMarginMm[mi];
    float mx = (wmm > 0.0f) ? sw * (m / wmm) : 0.0f;
    float my = (hmm > 0.0f) ? sh * (m / hmm) : 0.0f;
    if (mx * 2.0f > sw * 0.45f) mx = sw * 0.225f;
    if (my * 2.0f > sh * 0.45f) my = sh * 0.225f;
    const float ax = mx, ay = my;
    const float aw = std::max(4.0f, sw - 2.0f * mx), ah = std::max(4.0f, sh - 2.0f * my);

    float gapX = 0.0f, gapY = 0.0f;
    if (gridN > 1) {
        const float gm = 3.0f;  // 多联时页与页之间留 3mm 缝隙
        gapX = (wmm > 0.0f) ? sw * (gm / wmm) : sw * 0.01f;
        gapY = (hmm > 0.0f) ? sh * (gm / hmm) : sh * 0.01f;
    }
    const float cw = (aw - gapX * (cols - 1)) / cols;
    const float ch = (ah - gapY * (rows - 1)) / rows;
    if (cw < 2.0f || ch < 2.0f) return;

    int startSrc = 0, count = 0;
    if (onlyCur) {
        startSrc = doc_.Valid() ? std::max(0, doc_.pageIndex) : 0;
        count = 1;
    } else {
        startSrc = sheetIndex * nup;
        count = std::min(nup, srcPages - startSrc);
        if (count <= 0) return;
    }

    Gdiplus::ImageAttributes ia;
    if (printGray_ == 1) {
        Gdiplus::ColorMatrix cm = {{
            {0.299f, 0.299f, 0.299f, 0.0f, 0.0f},
            {0.587f, 0.587f, 0.587f, 0.0f, 0.0f},
            {0.114f, 0.114f, 0.114f, 0.0f, 0.0f},
            {0.0f, 0.0f, 0.0f, 1.0f, 0.0f},
            {0.0f, 0.0f, 0.0f, 0.0f, 1.0f}}};
        ia.SetColorMatrix(&cm);
    }
    const Gdiplus::ImageAttributes* attr = (printGray_ == 1) ? &ia : nullptr;

    for (int i = 0; i < count; ++i) {
        const int col = i % cols, row = i / cols;
        const float cx = ax + col * (cw + gapX);
        const float cy = ay + row * (ch + gapY);
        bool owned = false;
        Gdiplus::Bitmap* page = PrintSourcePage(startSrc + i, &owned);
        if (!page) continue;
        const float iw = (float)page->GetWidth();
        const float ih = (float)page->GetHeight();
        if (iw > 0.0f && ih > 0.0f) {
            const Gdiplus::GraphicsState st = g.Save();
            g.SetClip(Gdiplus::RectF(cx, cy, cw, ch), Gdiplus::CombineModeIntersect);
            if (printScaleMode_ == 1) {
                // 填满页面：按比例放大到铺满单元格，居中裁切
                const float cellAspect = cw / ch;
                const float imgAspect = iw / ih;
                float sx = 0.0f, sy = 0.0f, scw = iw, sch = ih;
                if (imgAspect > cellAspect) {
                    scw = ih * cellAspect;
                    sx = (iw - scw) / 2.0f;
                } else {
                    sch = iw / cellAspect;
                    sy = (ih - sch) / 2.0f;
                }
                g.DrawImage(page, Gdiplus::RectF(cx, cy, cw, ch), sx, sy, scw, sch,
                            Gdiplus::UnitPixel, attr);
            } else {
                // 适应页面：完整显示并居中
                float s = std::min(cw / iw, ch / ih);
                if (s <= 0.0f) s = 1.0f;
                const float dw = iw * s, dh = ih * s;
                const float dx = cx + (cw - dw) / 2.0f;
                const float dy = cy + (ch - dh) / 2.0f;
                g.DrawImage(page, Gdiplus::RectF(dx, dy, dw, dh), 0.0f, 0.0f, iw, ih,
                            Gdiplus::UnitPixel, attr);
            }
            g.Restore(st);
        }
        if (owned) delete page;
    }
}

void ViewerApp::PrintPreviewRebuild() {
    if (printSheet_) {
        delete printSheet_;
        printSheet_ = nullptr;
    }
    printSheetPage_ = -1;

    const int pw = rcPrintPaper_.right - rcPrintPaper_.left;
    const int ph = rcPrintPaper_.bottom - rcPrintPaper_.top;
    if (pw < 8 || ph < 8) return;

    // 位图按 1.5 倍纸面分辨率画，缩放时不会糊
    const int rw = (int)lround((float)pw * 1.5f);
    const int rh = (int)lround((float)ph * 1.5f);

    Gdiplus::Bitmap* sheet = new Gdiplus::Bitmap(rw, rh, PixelFormat32bppPARGB);
    if (!sheet || sheet->GetLastStatus() != Gdiplus::Ok) {
        delete sheet;
        return;
    }
    {
        Gdiplus::Graphics g(sheet);
        DrawPrintSheet(g, printPage_, (float)rw, (float)rh);
        g.Flush();
    }
    printSheet_ = sheet;
    printSheetPage_ = printPage_;
    printSheetPxW_ = pw;
    printSheetPxH_ = ph;
}

void ViewerApp::PrintNow() {
    if (!doc_.Valid()) return;
    printSrcPages_ = (doc_.pageCount > 1) ? doc_.pageCount : 1;
    printPages_ = PrintTotalSheets();
    if (printPage_ < 0 || printPage_ > printPages_ - 1) printPage_ = 0;

    PRINTDLGW pd{};
    if (!OpenPrinterDC(hwnd_, true, pd, printPaper_, printOrient_)) return;  // 用户在对话框里取消了
    HDC hdc = pd.hDC;

    const int pw = GetDeviceCaps(hdc, PHYSICALWIDTH);
    const int ph = GetDeviceCaps(hdc, PHYSICALHEIGHT);
    const int ox = GetDeviceCaps(hdc, PHYSICALOFFSETX);
    const int oy = GetDeviceCaps(hdc, PHYSICALOFFSETY);
    int destX = ox, destY = oy, destW = pw - 2 * ox, destH = ph - 2 * oy;
    if (destW <= 0 || destH <= 0) {
        destX = 0;
        destY = 0;
        destW = pw;
        destH = ph;
    }
    if (destW <= 0 || destH <= 0) {
        ClosePrinterDC(pd);
        MessageBoxW(hwnd_, Tr(L"打印失败：无法读取纸张尺寸，请检查打印机设置。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }

    // 纸张中间层最长边 2800 像素（约 240~300dpi），避免高 dpi 打印机建几百 MB 位图
    const int kMaxSide = 2800;
    int rw, rh;
    if (destW >= destH) {
        rw = kMaxSide;
        rh = std::max(1, (int)lround((double)kMaxSide * (double)destH / (double)destW));
    } else {
        rh = kMaxSide;
        rw = std::max(1, (int)lround((double)kMaxSide * (double)destW / (double)destH));
    }

    std::wstring docName = BaseName(doc_.path);
    DOCINFOW di{};
    di.cbSize = sizeof(di);
    di.lpszDocName = docName.c_str();

    if (StartDocW(hdc, &di) <= 0) {
        ClosePrinterDC(pd);
        MessageBoxW(hwnd_, Tr(L"打印失败：无法启动打印任务，请检查打印机。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }

    for (int s = 0; s < printPages_; ++s) {
        Gdiplus::Bitmap* sheet = new Gdiplus::Bitmap(rw, rh, PixelFormat32bppPARGB);
        if (!sheet || sheet->GetLastStatus() != Gdiplus::Ok) {
            delete sheet;
            continue;
        }
        {
            Gdiplus::Graphics g(sheet);
            DrawPrintSheet(g, s, (float)rw, (float)rh);
            g.Flush();
        }
        if (StartPage(hdc) > 0) {
            BlitPageToDC(hdc, sheet, destX, destY, destW, destH);
            EndPage(hdc);
        }
        delete sheet;
    }

    EndDoc(hdc);
    ClosePrinterDC(pd);
    PrintPreviewClose();
}

// ==================== PDF 打印设置窗口（经典 Windows 打印对话框） ====================

void ViewerApp::PdfPrintOpen() {
    if (!doc_.Valid() || doc_.codec != Codec::Pdf) return;
    cadPrintOpen_ = false;
    printOpen_ = false;
    pdfPrintOpen_ = true;
    pdfPrintDragging_ = false;
    pdfPrintMoved_ = false;
    pdfPrintDlgX_ = pdfPrintDlgY_ = 0;
    pdfPrintDlgW_ = pdfPrintDlgH_ = 0;
    pdfPrintComboDrop_ = 0;
    pdfPrintPaperPop_ = false;
    pdfPrintMore_ = false;
    pdfPrintFocus_ = 0;
    pdfPrintEditAll_ = false;
    pdfPrintEdit_.clear();
    pdfPrintHint_.clear();
    pdfPrintHover_ = 0;
    pdfPrintPress_ = 0;
    pdfPrintCopies_ = 1;
    pdfPrintGray_ = false;
    pdfPrintSaver_ = false;
    pdfPrintRange_ = 0;
    pdfPrintSubset_ = 0;
    pdfPrintMore_ = false;
    pdfPrintSizeMode_ = 0;
    pdfPrintScaleMode_ = 0;
    pdfPrintScalePct_ = 100.0;
    pdfPrintPaperByPdf_ = false;
    pdfPrintOrientMode_ = 0;
    pdfPrintNup_ = 1;
    pdfPrintPosterGrid_ = 2;
    pdfPrintPosterCut_ = true;
    pdfPrintAnnot_ = 0;
    pdfPrintPaper_ = 0;  // 默认 A4（21 x 29.7 厘米）
    pdfPrintPreviewPage_ = 0;

    if (pdfPrintSheet_) {
        delete pdfPrintSheet_;
        pdfPrintSheet_ = nullptr;
    }
    pdfPrintSheetJob_ = -1;
    pdfPrintPageCache_.clear();

    const int n = std::max(1, doc_.pageCount > 0 ? doc_.pageCount : 1);
    wchar_t fullRange[64];
    if (n > 1) swprintf(fullRange, 64, L"1-%d", n);
    else swprintf(fullRange, 64, L"1");
    pdfPrintPagesText_ = fullRange;

    // 每页物理尺寸（mm，含旋转）
    pdfPrintPageSizes_.clear();
    std::vector<std::pair<double, double>> pts;
    if (PdfPageSizesPts(doc_.path, pts)) {
        pdfPrintPageSizes_.reserve(pts.size());
        for (const auto& pr : pts) {
            pdfPrintPageSizes_.emplace_back((float)(pr.first * 25.4 / 72.0),
                                            (float)(pr.second * 25.4 / 72.0));
        }
    }
    if (pdfPrintPageSizes_.empty()) pdfPrintPageSizes_.assign((size_t)n, {210.0f, 297.0f});
    while ((int)pdfPrintPageSizes_.size() < n) pdfPrintPageSizes_.push_back({210.0f, 297.0f});

    // 打印机列表与默认 DEVMODE
    pdfPrintPrinters_ = EnumPrinterNames();
    pdfPrintDevMode_.clear();
    pdfPrintPrinter_.clear();
    if (!pdfPrintPrinters_.empty()) {
        wchar_t def[512]{};
        DWORD dn = 512;
        if (GetDefaultPrinterW(def, &dn) && def[0]) {
            for (const auto& s : pdfPrintPrinters_) {
                if (_wcsicmp(s.c_str(), def) == 0) { pdfPrintPrinter_ = s; break; }
            }
        }
        if (pdfPrintPrinter_.empty()) pdfPrintPrinter_ = pdfPrintPrinters_[0];
        LoadPrinterDefaultDevMode(pdfPrintPrinter_, pdfPrintDevMode_);
    }

    pdfPrintPreviewPage_ = std::max(0, std::min(n - 1, doc_.pageIndex));
    PdfPrintRebuildJobs();
    if (pdfPrintPreviewPage_ < 0) pdfPrintPreviewPage_ = 0;
    PdfPrintLayout();
    Invalidate();
}

void ViewerApp::PdfPrintClose() {
    if (!pdfPrintOpen_) return;
    pdfPrintOpen_ = false;
    pdfPrintDragging_ = false;
    if (GetCapture() == hwnd_) ReleaseCapture();
    pdfPrintComboDrop_ = 0;
    pdfPrintPaperPop_ = false;
    pdfPrintMore_ = false;
    pdfPrintFocus_ = 0;
    pdfPrintEdit_.clear();
    pdfPrintHover_ = 0;
    pdfPrintPress_ = 0;
    pdfPrintHint_.clear();
    if (pdfPrintSheet_) {
        delete pdfPrintSheet_;
        pdfPrintSheet_ = nullptr;
    }
    pdfPrintSheetJob_ = -1;
    pdfPrintPageCache_.clear();
    if (GetCapture() == hwnd_) ReleaseCapture();
    Invalidate();
}

void ViewerApp::PdfPrintClearPreview() {
    if (pdfPrintSheet_) {
        delete pdfPrintSheet_;
        pdfPrintSheet_ = nullptr;
    }
    pdfPrintSheetJob_ = -1;
    pdfPrintSheetPxW_ = pdfPrintSheetPxH_ = 0;
}

void ViewerApp::PdfPrintRebuildJobs() {
    pdfPrintJobs_.clear();
    pdfPrintRangeValid_ = true;
    if (!doc_.Valid()) return;
    const int n = std::max(1, doc_.pageCount > 0 ? doc_.pageCount : 1);

    std::vector<int> sel;
    if (pdfPrintRange_ == 0) {
        sel.reserve((size_t)n);
        for (int i = 0; i < n; ++i) sel.push_back(i);
    } else if (pdfPrintRange_ == 1) {
        sel.push_back(std::max(0, std::min(n - 1, doc_.pageIndex)));
    } else {
        std::vector<int> oneBased;
        if (!ParsePageRange(pdfPrintPagesText_, n, oneBased)) {
            pdfPrintRangeValid_ = false;
            return;
        }
        for (int p : oneBased) sel.push_back(p - 1);
    }

    if (pdfPrintSubset_ == 1 || pdfPrintSubset_ == 2) {
        std::vector<int> filt;
        for (int p : sel) {
            bool odd = ((p + 1) % 2) == 1;  // 1 起页码的奇数页
            if ((pdfPrintSubset_ == 1 && odd) || (pdfPrintSubset_ == 2 && !odd)) filt.push_back(p);
        }
        sel.swap(filt);
    }
    if (sel.empty()) {
        pdfPrintRangeValid_ = false;
        return;
    }

    const int mode = std::max(0, std::min(3, pdfPrintSizeMode_));
    if (mode == 0) {
        for (int p : sel) {
            PdfPrintJob j;
            j.pages.push_back(p);
            pdfPrintJobs_.push_back(j);
        }
    } else if (mode == 1) {
        const int grid = std::max(2, std::min(4, pdfPrintPosterGrid_));
        for (int p : sel) {
            for (int r = 0; r < grid; ++r) {
                for (int c = 0; c < grid; ++c) {
                    PdfPrintJob j;
                    j.pages.push_back(p);
                    j.tile = true;
                    j.tileCol = c;
                    j.tileRow = r;
                    j.tileCols = grid;
                    j.tileRows = grid;
                    pdfPrintJobs_.push_back(j);
                }
            }
        }
    } else if (mode == 2) {
        const int nup = std::max(1, std::min(16, pdfPrintNup_));
        for (size_t i = 0; i < sel.size(); i += (size_t)nup) {
            PdfPrintJob j;
            for (int k = 0; k < nup && i + (size_t)k < sel.size(); ++k)
                j.pages.push_back(sel[i + (size_t)k]);
            pdfPrintJobs_.push_back(j);
        }
    } else {  // 小册子：按对折装订顺序排成每面 2 页
        const int cnt = (int)sel.size();
        const int total = ((cnt + 3) / 4) * 4;
        auto at = [&](int idx) -> int {
            if (idx < 0 || idx >= cnt) return -1;
            return sel[(size_t)idx];
        };
        for (int k = 0; k < total / 2; ++k) {
            int left = (k % 2 == 0) ? (total - 1 - k) : k;
            int right = (k % 2 == 0) ? k : (total - 1 - k);
            PdfPrintJob j;
            j.pages.push_back(at(left));
            j.pages.push_back(at(right));
            pdfPrintJobs_.push_back(j);
        }
    }

    if (pdfPrintPreviewPage_ < 0) pdfPrintPreviewPage_ = 0;
    if (pdfPrintPreviewPage_ >= (int)pdfPrintJobs_.size())
        pdfPrintPreviewPage_ = std::max(0, (int)pdfPrintJobs_.size() - 1);
}

void ViewerApp::PdfPrintPageSizeMm(int pageIndex, float* wmm, float* hmm) const {
    float w = 210.0f, h = 297.0f;
    if (pageIndex >= 0 && pageIndex < (int)pdfPrintPageSizes_.size()) {
        w = pdfPrintPageSizes_[(size_t)pageIndex].first;
        h = pdfPrintPageSizes_[(size_t)pageIndex].second;
    }
    if (wmm) *wmm = w;
    if (hmm) *hmm = h;
}

int ViewerApp::PdfPrintJobOrient(const PdfPrintJob& job) const {
    if (pdfPrintOrientMode_ == 1) return 0;
    if (pdfPrintOrientMode_ == 2) return 1;
    if (pdfPrintSizeMode_ == 3) return 1;  // 小册子对折后默认横向展开
    for (int p : job.pages) {
        if (p < 0) continue;
        float w = 210.0f, h = 297.0f;
        PdfPrintPageSizeMm(p, &w, &h);
        return (w > h) ? 1 : 0;
    }
    return 0;
}

int ViewerApp::PdfPrintJobPaperIndex(const PdfPrintJob& job) const {
    if (!pdfPrintPaperByPdf_) return std::max(0, std::min(3, pdfPrintPaper_));
    int p = -1;
    for (int v : job.pages)
        if (v >= 0) { p = v; break; }
    if (p < 0) return std::max(0, std::min(3, pdfPrintPaper_));
    float sw = 210.0f, sh = 297.0f;
    PdfPrintPageSizeMm(p, &sw, &sh);
    if (sw > sh) std::swap(sw, sh);
    static const float kStd[4][2] = {
        {210.0f, 297.0f}, {297.0f, 420.0f}, {148.0f, 210.0f}, {215.9f, 279.4f}};
    int best = 0;
    float bestDiff = 1e9f;
    for (int i = 0; i < 4; ++i) {
        float d = std::fabs(kStd[i][0] - sw) + std::fabs(kStd[i][1] - sh);
        if (d < bestDiff) { bestDiff = d; best = i; }
    }
    return best;
}

void ViewerApp::PdfPrintJobPaperMm(const PdfPrintJob& job, float* wmm, float* hmm) const {
    static const float kPaper[4][2] = {
        {210.0f, 297.0f}, {297.0f, 420.0f}, {148.0f, 210.0f}, {215.9f, 279.4f}};
    float w = 210.0f, h = 297.0f;
    if (pdfPrintPaperByPdf_) {
        int p = -1;
        for (int v : job.pages)
            if (v >= 0) { p = v; break; }
        if (p >= 0) {
            PdfPrintPageSizeMm(p, &w, &h);
        } else {
            int pi = std::max(0, std::min(3, pdfPrintPaper_));
            w = kPaper[pi][0];
            h = kPaper[pi][1];
        }
        if (pdfPrintSizeMode_ == 3) {  // 小册子：双页展开横向
            if (w < h) std::swap(w, h);
        } else if (pdfPrintOrientMode_ != 0) {
            int want = pdfPrintOrientMode_ - 1;  // 0 纵 1 横
            if (want == 1 && w < h) std::swap(w, h);
            if (want == 0 && w > h) std::swap(w, h);
        }
    } else {
        int pi = std::max(0, std::min(3, pdfPrintPaper_));
        w = kPaper[pi][0];
        h = kPaper[pi][1];
        if (PdfPrintJobOrient(job) == 1) std::swap(w, h);
    }
    if (wmm) *wmm = w;
    if (hmm) *hmm = h;
}

float ViewerApp::PdfPrintScaleForJob(const PdfPrintJob& job, int* basisPage) const {
    int p = -1;
    for (int v : job.pages)
        if (v >= 0) { p = v; break; }
    if (basisPage) *basisPage = p;
    if (p < 0) return 1.0f;
    float sw = 210.0f, sh = 297.0f, pw = 210.0f, ph = 297.0f;
    PdfPrintPageSizeMm(p, &sw, &sh);
    PdfPrintJobPaperMm(job, &pw, &ph);
    if (sw < 1.0f || sh < 1.0f || pw < 1.0f || ph < 1.0f) return 1.0f;
    const float margin = 4.0f;
    const float availW = std::max(1.0f, pw - 2.0f * margin);
    const float availH = std::max(1.0f, ph - 2.0f * margin);

    if (pdfPrintSizeMode_ == 1) {  // 海报：一格纸装整页的一部分
        const int grid = std::max(2, std::min(4, pdfPrintPosterGrid_));
        return std::min(availW * (float)grid / sw, availH * (float)grid / sh);
    }
    if (pdfPrintSizeMode_ == 2) {  // 多页
        int cols = 1, rows = 1;
        NupGrid(pdfPrintNup_, (ph >= pw) ? 0 : 1, &cols, &rows);
        const float gap = 3.0f;
        const float cw = std::max(1.0f, (availW - gap * (cols - 1)) / (float)cols);
        const float ch = std::max(1.0f, (availH - gap * (rows - 1)) / (float)rows);
        return std::min(cw / sw, ch / sh);
    }
    if (pdfPrintSizeMode_ == 3) {  // 小册子：一面 2 页
        const float gap = 3.0f;
        const float cw = std::max(1.0f, (availW - gap) * 0.5f);
        return std::min(cw / sw, availH / sh);
    }
    const float fit = std::min(availW / sw, availH / sh);
    switch (pdfPrintScaleMode_) {
        case 1: return 1.0f;
        case 2: return std::min(1.0f, fit);
        case 3: return (float)std::max(0.01, std::min(10.0, pdfPrintScalePct_ / 100.0));
        default: return fit;
    }
}

Gdiplus::Bitmap* ViewerApp::PdfPrintGetPageBitmap(int pageIndex, int maxDim, bool cache,
                                                  bool* owned) {
    if (owned) *owned = false;
    if (pageIndex < 0) return nullptr;
    if (cache) {
        auto it = pdfPrintPageCache_.find(pageIndex);
        if (it != pdfPrintPageCache_.end()) return it->second.get();
    }
    DIB32 d;
    if (!DecodePdfFile(doc_.path, d, maxDim, pageIndex, nullptr)) return nullptr;
    if (d.w <= 0 || d.h <= 0) return nullptr;
    Gdiplus::Bitmap* copy = new Gdiplus::Bitmap(d.w, d.h, PixelFormat32bppPARGB);
    if (!copy || copy->GetLastStatus() != Gdiplus::Ok) {
        delete copy;
        return nullptr;
    }
    Gdiplus::Rect rr(0, 0, d.w, d.h);
    Gdiplus::BitmapData bd{};
    if (copy->LockBits(&rr, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &bd) !=
        Gdiplus::Ok) {
        delete copy;
        return nullptr;
    }
    const int rowBytes = std::min(d.stride, bd.Stride > 0 ? bd.Stride : -bd.Stride);
    for (int y = 0; y < d.h; ++y)
        memcpy((BYTE*)bd.Scan0 + (ptrdiff_t)y * bd.Stride,
               d.bits.data() + (size_t)y * (size_t)d.stride, (size_t)rowBytes);
    copy->UnlockBits(&bd);
    if (cache) {
        pdfPrintPageCache_[pageIndex] = std::shared_ptr<Gdiplus::Bitmap>(copy);
        return copy;
    }
    if (owned) *owned = true;
    return copy;
}

void ViewerApp::PdfPrintDrawSheet(Gdiplus::Graphics& g, int jobIndex, float sw, float sh,
                                  bool forOutput) {
    g.SetPageUnit(Gdiplus::UnitPixel);
    g.Clear(Gdiplus::Color(255, 255, 255, 255));
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    if (jobIndex < 0 || jobIndex >= (int)pdfPrintJobs_.size() || sw < 8.0f || sh < 8.0f) return;

    const PdfPrintJob job = pdfPrintJobs_[(size_t)jobIndex];
    float pmW = 210.0f, pmH = 297.0f;
    PdfPrintJobPaperMm(job, &pmW, &pmH);
    if (pmW < 1.0f || pmH < 1.0f) return;

    const float marginMm = 4.0f;
    float ax = sw * marginMm / pmW;
    float ay = sh * marginMm / pmH;
    float aw = sw - 2.0f * ax;
    float ah = sh - 2.0f * ay;
    if (aw < 8.0f || ah < 8.0f) {
        ax = sw * 0.02f;
        ay = sh * 0.02f;
        aw = sw - 2.0f * ax;
        ah = sh - 2.0f * ay;
    }
    const int maxDim = forOutput ? 2400 : 1100;
    Gdiplus::ImageAttributes ia;
    BuildPdfPrintAttr(ia, pdfPrintGray_, pdfPrintSaver_);

    // 海报：把整页放大铺到 cols×rows 的纸面网格上，每张纸只画自己那一块
    if (pdfPrintSizeMode_ == 1 && job.tile) {
        int p = -1;
        for (int v : job.pages)
            if (v >= 0) { p = v; break; }
        bool owned = false;
        Gdiplus::Bitmap* bmp = PdfPrintGetPageBitmap(p, maxDim, !forOutput, &owned);
        if (!bmp) return;
        const int cols = std::max(1, job.tileCols), rows = std::max(1, job.tileRows);
        const float gridW = aw * (float)cols, gridH = ah * (float)rows;
        const float iw = (float)bmp->GetWidth(), ih = (float)bmp->GetHeight();
        const float s = std::min(gridW / std::max(1.0f, iw), gridH / std::max(1.0f, ih));
        const float dw = iw * s, dh = ih * s;
        const float baseX = ax - (float)job.tileCol * aw + (gridW - dw) * 0.5f;
        const float baseY = ay - (float)job.tileRow * ah + (gridH - dh) * 0.5f;
        Gdiplus::GraphicsState st = g.Save();
        g.SetClip(Gdiplus::RectF(ax, ay, aw, ah), Gdiplus::CombineModeIntersect);
        g.DrawImage(bmp, Gdiplus::RectF(baseX, baseY, dw, dh), 0.0f, 0.0f, iw, ih,
                    Gdiplus::UnitPixel, &ia);
        g.Restore(st);
        if (pdfPrintPosterCut_) {
            // 裁剪标记：四角小折线
            const float len = std::max(4.0f, sw * 0.018f);
            Gdiplus::Pen pen(Gdiplus::Color(255, 110, 110, 110), std::max(1.0f, sw * 0.0012f));
            for (int k = 0; k < 4; ++k) {
                float cx = (k % 2 == 0) ? ax : (ax + aw);
                float cy = (k / 2 == 0) ? ay : (ay + ah);
                float dx = (k % 2 == 0) ? len : -len;
                float dy = (k / 2 == 0) ? len : -len;
                g.DrawLine(&pen, cx, cy, cx + dx, cy);
                g.DrawLine(&pen, cx, cy, cx, cy + dy);
            }
        }
        if (owned) delete bmp;
        return;
    }

    // 大小模式：单页，按 适合 / 实际大小 / 缩小过大 / 自定义比例 绘制
    if (pdfPrintSizeMode_ == 0) {
        int p = job.pages.empty() ? -1 : job.pages[0];
        if (p < 0) return;
        bool owned = false;
        Gdiplus::Bitmap* bmp = PdfPrintGetPageBitmap(p, maxDim, !forOutput, &owned);
        if (!bmp) return;
        float srcW = 210.0f, srcH = 297.0f;
        PdfPrintPageSizeMm(p, &srcW, &srcH);
        const float sc = PdfPrintScaleForJob(job, nullptr);
        const float unitW = sw / pmW, unitH = sh / pmH;
        const float dw = srcW * sc * unitW;
        const float dh = srcH * sc * unitH;
        const float dx = ax + (aw - dw) * 0.5f;
        const float dy = ay + (ah - dh) * 0.5f;
        Gdiplus::GraphicsState st = g.Save();
        g.SetClip(Gdiplus::RectF(ax, ay, aw, ah), Gdiplus::CombineModeIntersect);
        const float iw = (float)bmp->GetWidth(), ih = (float)bmp->GetHeight();
        g.DrawImage(bmp, Gdiplus::RectF(dx, dy, dw, dh), 0.0f, 0.0f, iw, ih,
                    Gdiplus::UnitPixel, &ia);
        g.Restore(st);
        if (owned) delete bmp;
        return;
    }

    // 多页 / 小册子：每张纸上按网格排多页
    int cols = 1, rows = 1;
    if (pdfPrintSizeMode_ == 2) {
        NupGrid(pdfPrintNup_, (pmH >= pmW) ? 0 : 1, &cols, &rows);
    } else {
        cols = 2;
        rows = 1;
    }
    const float gapMm = 3.0f;
    const float gapX = sw * gapMm / pmW;
    const float gapY = sh * gapMm / pmH;
    const float cw = (aw - gapX * (cols - 1)) / (float)cols;
    const float ch = (ah - gapY * (rows - 1)) / (float)rows;
    if (cw < 2.0f || ch < 2.0f) return;
    const int cells = cols * rows;
    for (int i = 0; i < cells && i < (int)job.pages.size(); ++i) {
        const int p = job.pages[(size_t)i];
        if (p < 0) continue;
        const int col = i % cols, row = i / cols;
        const float cx = ax + (float)col * (cw + gapX);
        const float cy = ay + (float)row * (ch + gapY);
        bool owned = false;
        Gdiplus::Bitmap* bmp = PdfPrintGetPageBitmap(p, maxDim, !forOutput, &owned);
        if (!bmp) continue;
        const float iw = (float)bmp->GetWidth(), ih = (float)bmp->GetHeight();
        const float s = std::min(cw / std::max(1.0f, iw), ch / std::max(1.0f, ih));
        const float dw = iw * s, dh = ih * s;
        const float dx = cx + (cw - dw) * 0.5f;
        const float dy = cy + (ch - dh) * 0.5f;
        Gdiplus::GraphicsState st = g.Save();
        g.SetClip(Gdiplus::RectF(cx, cy, cw, ch), Gdiplus::CombineModeIntersect);
        g.DrawImage(bmp, Gdiplus::RectF(dx, dy, dw, dh), 0.0f, 0.0f, iw, ih,
                    Gdiplus::UnitPixel, &ia);
        g.Restore(st);
        if (owned) delete bmp;
    }
}

void ViewerApp::PdfPrintRebuildPreview() {
    if (pdfPrintSheet_) {
        delete pdfPrintSheet_;
        pdfPrintSheet_ = nullptr;
    }
    pdfPrintSheetJob_ = -1;
    const int pw = pdfPrintRcPaper_.right - pdfPrintRcPaper_.left;
    const int ph = pdfPrintRcPaper_.bottom - pdfPrintRcPaper_.top;
    if (!pdfPrintOpen_ || pw < 8 || ph < 8 || pdfPrintJobs_.empty()) return;
    if (pdfPrintPreviewPage_ < 0 || pdfPrintPreviewPage_ >= (int)pdfPrintJobs_.size()) return;
    const int rw = (int)lround((float)pw * 1.7f);
    const int rh = (int)lround((float)ph * 1.7f);
    Gdiplus::Bitmap* sheet = new Gdiplus::Bitmap(rw, rh, PixelFormat32bppPARGB);
    if (!sheet || sheet->GetLastStatus() != Gdiplus::Ok) {
        delete sheet;
        return;
    }
    {
        Gdiplus::Graphics g(sheet);
        PdfPrintDrawSheet(g, pdfPrintPreviewPage_, (float)rw, (float)rh, false);
        g.Flush();
    }
    pdfPrintSheet_ = sheet;
    pdfPrintSheetJob_ = pdfPrintPreviewPage_;
    pdfPrintSheetPxW_ = pw;
    pdfPrintSheetPxH_ = ph;
}

void ViewerApp::PdfPrintEnsurePreview() {
    if (!pdfPrintOpen_) return;
    const int pw = pdfPrintRcPaper_.right - pdfPrintRcPaper_.left;
    const int ph = pdfPrintRcPaper_.bottom - pdfPrintRcPaper_.top;
    if (pw < 8 || ph < 8 || pdfPrintJobs_.empty()) {
        PdfPrintClearPreview();
        return;
    }
    if (pdfPrintSheet_ && pdfPrintSheetJob_ == pdfPrintPreviewPage_ &&
        pdfPrintSheetPxW_ == pw && pdfPrintSheetPxH_ == ph)
        return;
    PdfPrintRebuildPreview();
}

void ViewerApp::PdfPrintPreviewGo(int delta) {
    const int total = (int)pdfPrintJobs_.size();
    if (total <= 0) return;
    int p = pdfPrintPreviewPage_ + delta;
    if (p < 0) p = 0;
    if (p >= total) p = total - 1;
    if (p == pdfPrintPreviewPage_) return;
    pdfPrintPreviewPage_ = p;
    PdfPrintClearPreview();
    Invalidate();
}

void ViewerApp::PdfPrintBeginEdit(int field) {
    pdfPrintFocus_ = field;
    pdfPrintEditAll_ = true;
    pdfPrintComboDrop_ = 0;
    pdfPrintMore_ = false;
    pdfPrintPaperPop_ = false;
    if (field == 1) {
        pdfPrintEdit_ = std::to_wstring(std::max(1, std::min(99, pdfPrintCopies_)));
    } else if (field == 2) {
        pdfPrintEdit_ = pdfPrintPagesText_;
    } else if (field == 3) {
        wchar_t buf[32];
        if (std::fabs(pdfPrintScalePct_ - floor(pdfPrintScalePct_ + 0.5)) < 0.05)
            swprintf(buf, 32, L"%d", (int)floor(pdfPrintScalePct_ + 0.5));
        else
            swprintf(buf, 32, L"%.1f", pdfPrintScalePct_);
        pdfPrintEdit_ = buf;
    }
    Invalidate();
}

void ViewerApp::PdfPrintCommitEdit() {
    if (pdfPrintFocus_ == 0) return;
    const int f = pdfPrintFocus_;
    const std::wstring s = TrimTextW(pdfPrintEdit_);
    pdfPrintFocus_ = 0;
    pdfPrintEditAll_ = false;
    pdfPrintEdit_.clear();
    if (f == 1) {
        if (!s.empty()) {
            bool digits = true;
            for (wchar_t c : s)
                if (!iswdigit(c)) { digits = false; break; }
            if (digits) {
                long v = wcstol(s.c_str(), nullptr, 10);
                pdfPrintCopies_ = (int)std::max(1L, std::min(99L, v));
            }
        }
    } else if (f == 2) {
        if (!s.empty() && s != pdfPrintPagesText_) {
            pdfPrintPagesText_ = s;
            if (pdfPrintRange_ == 2) {
                pdfPrintPreviewPage_ = 0;
                PdfPrintRebuildJobs();
                PdfPrintClearPreview();
            }
        }
    } else if (f == 3) {
        std::wstring q = s;
        for (wchar_t& c : q)
            if (c == L',' || c == L'，') c = L'.';
        wchar_t* end = nullptr;
        double v = q.empty() ? 0.0 : wcstod(q.c_str(), &end);
        if (end && *end == 0 && v > 0.0) {
            pdfPrintScalePct_ = std::max(1.0, std::min(1000.0, v));
            pdfPrintScaleMode_ = 3;
            PdfPrintClearPreview();
        }
    }
    Invalidate();
}

void ViewerApp::PdfPrintOnChar(wchar_t ch) {
    if (!pdfPrintOpen_ || pdfPrintFocus_ == 0) return;
    if (ch < 32 || ch == 127) return;
    const int f = pdfPrintFocus_;
    bool ok = false;
    if (f == 1) ok = iswdigit(ch) != 0;
    else if (f == 2) ok = (iswdigit(ch) != 0) || ch == L',' || ch == L'-' || ch == L' ' ||
                          ch == L'，' || ch == L'、';
    else if (f == 3) ok = (iswdigit(ch) != 0) || ch == L'.' || ch == L',';
    if (!ok) return;
    if (pdfPrintEditAll_) {
        pdfPrintEdit_.clear();
        pdfPrintEditAll_ = false;
    }
    const size_t maxLen = (f == 1) ? 2 : ((f == 2) ? 40 : 6);
    if (pdfPrintEdit_.size() >= maxLen) return;
    if (f == 1 && ch == L'0' && pdfPrintEdit_.empty()) return;
    if (f == 3 && ch == L'.' && pdfPrintEdit_.find(L'.') != std::wstring::npos) return;
    if (f == 3 && ch == L',' && pdfPrintEdit_.find(L'.') != std::wstring::npos) return;
    if (f == 3 && pdfPrintEdit_.empty() && ch == L'.') pdfPrintEdit_ = L"0";
    pdfPrintEdit_.push_back(ch);
    Invalidate();
}

bool ViewerApp::PdfPrintPrinterDialog(bool advanced) {
    if (pdfPrintPrinter_.empty()) return false;
    HANDLE h = nullptr;
    if (!OpenPrinterW(const_cast<wchar_t*>(pdfPrintPrinter_.c_str()), &h, nullptr)) {
        MessageBoxW(hwnd_, Tr(L"无法打开打印机，请检查打印机是否已连接。"), Tr(L"打印"),
                    MB_OK | MB_ICONWARNING);
        return false;
    }
    LONG sz = DocumentPropertiesW(hwnd_, h, const_cast<wchar_t*>(pdfPrintPrinter_.c_str()),
                                  nullptr, nullptr, 0);
    bool changed = false;
    if (sz >= (LONG)sizeof(DEVMODEW)) {
        std::vector<BYTE> out((size_t)sz, 0);
        DEVMODEW* dmOut = (DEVMODEW*)out.data();
        dmOut->dmSize = sizeof(DEVMODEW);
        LONG r = -1;
        if (advanced) {
            std::vector<BYTE> in = pdfPrintDevMode_;
            if (in.size() < sizeof(DEVMODEW)) {
                in.assign((size_t)sz, 0);
                ((DEVMODEW*)in.data())->dmSize = sizeof(DEVMODEW);
                DocumentPropertiesW(hwnd_, h, const_cast<wchar_t*>(pdfPrintPrinter_.c_str()),
                                    (DEVMODEW*)in.data(), nullptr, DM_OUT_BUFFER);
            }
            r = AdvancedDocumentPropertiesW(hwnd_, h,
                                            const_cast<wchar_t*>(pdfPrintPrinter_.c_str()),
                                            dmOut, (DEVMODEW*)in.data());
        } else {
            std::vector<BYTE> in = pdfPrintDevMode_;
            if (in.size() < sizeof(DEVMODEW)) {
                in.assign((size_t)sz, 0);
                ((DEVMODEW*)in.data())->dmSize = sizeof(DEVMODEW);
                DocumentPropertiesW(hwnd_, h, const_cast<wchar_t*>(pdfPrintPrinter_.c_str()),
                                    (DEVMODEW*)in.data(), nullptr, DM_OUT_BUFFER);
            }
            r = DocumentPropertiesW(hwnd_, h, const_cast<wchar_t*>(pdfPrintPrinter_.c_str()),
                                    dmOut, (DEVMODEW*)in.data(), DM_IN_PROMPT | DM_OUT_BUFFER);
        }
        if (r == IDOK) {
            pdfPrintDevMode_ = out;
            changed = true;
            pdfPrintHint_ = Tr(L"已更新打印机设置。");
        }
    }
    ClosePrinter(h);
    Invalidate();
    return changed;
}

void ViewerApp::PdfPrintNow() {
    if (!pdfPrintOpen_) return;
    PdfPrintCommitEdit();
    if (pdfPrintJobs_.empty()) {
        MessageBoxW(hwnd_,
                    pdfPrintRangeValid_ ? Tr(L"没有可打印的页面。") :
                        Tr(L"页码范围无效，请输入如 1-4 或 1,3,5 的页码。"),
                    Tr(L"打印"), MB_OK | MB_ICONWARNING);
        return;
    }
    if (pdfPrintPrinter_.empty()) {
        MessageBoxW(hwnd_, Tr(L"未检测到可用的打印机。"), Tr(L"打印"), MB_OK | MB_ICONWARNING);
        return;
    }

    std::vector<BYTE> dmBase = pdfPrintDevMode_;
    if (dmBase.size() < sizeof(DEVMODEW)) LoadPrinterDefaultDevMode(pdfPrintPrinter_, dmBase);
    if (dmBase.size() < sizeof(DEVMODEW)) dmBase.assign((size_t)sizeof(DEVMODEW) + 256, 0);
    {
        DEVMODEW* d = (DEVMODEW*)dmBase.data();
        if (d->dmSize < sizeof(DEVMODEW)) d->dmSize = sizeof(DEVMODEW);
    }

    auto makeDmForJob = [&](const PdfPrintJob& job) {
        std::vector<BYTE> b = dmBase;
        DEVMODEW* d = (DEVMODEW*)b.data();
        d->dmFields |= DM_ORIENTATION | DM_PAPERSIZE | DM_COLOR | DM_COPIES;
        d->dmFields &= ~(DWORD)(DM_PAPERLENGTH | DM_PAPERWIDTH);
        d->dmOrientation = (PdfPrintJobOrient(job) == 1) ? DMORIENT_LANDSCAPE : DMORIENT_PORTRAIT;
        d->dmPaperSize = PaperToDevMode(PdfPrintJobPaperIndex(job));
        d->dmColor = pdfPrintGray_ ? DMCOLOR_MONOCHROME : DMCOLOR_COLOR;
        d->dmCopies = 1;
        return b;
    };

    std::vector<BYTE> firstDm = makeDmForJob(pdfPrintJobs_[0]);
    HDC hdc = CreateDCW(L"WINSPOOL", pdfPrintPrinter_.c_str(), nullptr, (DEVMODEW*)firstDm.data());
    if (!hdc) hdc = CreateDCW(L"WINSPOOL", pdfPrintPrinter_.c_str(), nullptr, nullptr);
    if (!hdc) {
        MessageBoxW(hwnd_, Tr(L"打印失败：无法连接所选打印机，请检查打印机设置。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }

    std::wstring docName = BaseName(doc_.path);
    DOCINFOW di{};
    di.cbSize = sizeof(di);
    di.lpszDocName = docName.c_str();
    if (StartDocW(hdc, &di) <= 0) {
        DeleteDC(hdc);
        MessageBoxW(hwnd_, Tr(L"打印失败：无法启动打印任务，请检查打印机。"), Tr(L"打印"),
                    MB_OK | MB_ICONERROR);
        return;
    }

    const int copies = std::max(1, std::min(99, pdfPrintCopies_));
    int printed = 0;
    int curOrient = PdfPrintJobOrient(pdfPrintJobs_[0]);
    int curPaper = PdfPrintJobPaperIndex(pdfPrintJobs_[0]);
    const int kMaxSide = 2800;
    for (int c = 0; c < copies; ++c) {
        for (size_t ji = 0; ji < pdfPrintJobs_.size(); ++ji) {
            const PdfPrintJob& job = pdfPrintJobs_[ji];
            const int wantOrient = PdfPrintJobOrient(job);
            const int wantPaper = PdfPrintJobPaperIndex(job);
            if (wantOrient != curOrient || wantPaper != curPaper) {
                std::vector<BYTE> nd = makeDmForJob(job);
                if (ResetDCW(hdc, (DEVMODEW*)nd.data()) != nullptr) {
                    curOrient = wantOrient;
                    curPaper = wantPaper;
                }
            }
            int pw = GetDeviceCaps(hdc, PHYSICALWIDTH);
            int ph = GetDeviceCaps(hdc, PHYSICALHEIGHT);
            int ox = GetDeviceCaps(hdc, PHYSICALOFFSETX);
            int oy = GetDeviceCaps(hdc, PHYSICALOFFSETY);
            int destX = ox, destY = oy, destW = pw - 2 * ox, destH = ph - 2 * oy;
            if (destW <= 0 || destH <= 0) {
                destX = 0;
                destY = 0;
                destW = pw;
                destH = ph;
            }
            if (destW <= 0 || destH <= 0) continue;

            int rw, rh;
            if (destW >= destH) {
                rw = kMaxSide;
                rh = std::max(1, (int)lround((double)kMaxSide * (double)destH / (double)destW));
            } else {
                rh = kMaxSide;
                rw = std::max(1, (int)lround((double)kMaxSide * (double)destW / (double)destH));
            }
            Gdiplus::Bitmap* sheet = new Gdiplus::Bitmap(rw, rh, PixelFormat32bppPARGB);
            if (!sheet || sheet->GetLastStatus() != Gdiplus::Ok) {
                delete sheet;
                continue;
            }
            {
                Gdiplus::Graphics g(sheet);
                PdfPrintDrawSheet(g, (int)ji, (float)rw, (float)rh, true);
                g.Flush();
            }
            if (StartPage(hdc) > 0) {
                BlitPageToDC(hdc, sheet, destX, destY, destW, destH);
                EndPage(hdc);
                ++printed;
            }
            delete sheet;
        }
    }
    EndDoc(hdc);
    DeleteDC(hdc);
    if (printed <= 0) {
        MessageBoxW(hwnd_, Tr(L"打印失败：没有页面被发送到打印机，请检查打印机状态。"),
                    Tr(L"打印"), MB_OK | MB_ICONERROR);
        return;
    }
    PdfPrintClose();
}

void ViewerApp::PdfPrintLayout() {
    if (!pdfPrintOpen_) return;
    auto empty = [](RECT& r) { SetRectEmpty(&r); };
    empty(pdfPrintRcPrinter_); empty(pdfPrintRcProp_); empty(pdfPrintRcAdv_); empty(pdfPrintRcHelp_);
    empty(pdfPrintRcCopies_); empty(pdfPrintRcCopiesUp_); empty(pdfPrintRcCopiesDown_);
    empty(pdfPrintRcGray_); empty(pdfPrintRcSaver_);
    empty(pdfPrintRcRangeAll_); empty(pdfPrintRcRangeCur_); empty(pdfPrintRcRangeCustom_);
    empty(pdfPrintRcPagesEdit_); empty(pdfPrintRcMore_);
    for (auto& r : pdfPrintRcMode_) empty(r);
    empty(pdfPrintRcFit_); empty(pdfPrintRcActual_); empty(pdfPrintRcShrink_);
    empty(pdfPrintRcCustom_); empty(pdfPrintRcScaleEdit_); empty(pdfPrintRcPaperByPdf_);
    for (auto& r : pdfPrintRcPoster_) empty(r);
    empty(pdfPrintRcPosterCut_);
    for (auto& r : pdfPrintRcNup_) empty(r);
    for (auto& r : pdfPrintRcOrient_) empty(r);
    empty(pdfPrintRcAnnot_); empty(pdfPrintRcAnnotBtn_);
    empty(pdfPrintRcPageSetup_); empty(pdfPrintRcPrint_); empty(pdfPrintRcCancel_);
    empty(pdfPrintRcPrev_); empty(pdfPrintRcNext_); empty(pdfPrintRcPaper_);
    for (auto& r : pdfPrintRcPrinterItem_) empty(r);
    for (auto& r : pdfPrintRcAnnotItem_) empty(r);
    for (auto& r : pdfPrintRcPaperItem_) empty(r);
    empty(pdfPrintRcPrinterDrop_); empty(pdfPrintRcAnnotDrop_); empty(pdfPrintRcPaperPop_);
    empty(pdfPrintRcMorePop_);
    for (auto& r : pdfPrintRcMoreItem_) empty(r);
    empty(pdfPrintRcClose_); empty(pdfPrintRcTitle_);
    pdfPrintPrinterCount_ = 0;

    // 弹窗尺寸（参考经典打印对话框比例），居中悬浮在窗口上方
    int dw = std::max(S(480), std::min(W_ - S(16), S(1010)));
    int dh = std::max(S(420), std::min(H_ - S(16), S(770)));
    if (dw > W_) dw = W_;
    if (dh > H_) dh = H_;
    pdfPrintTitleH_ = S(34);
    if (!pdfPrintDragging_ && !pdfPrintMoved_) {
        pdfPrintDlgX_ = (W_ - dw) / 2;
        pdfPrintDlgY_ = (H_ - dh) / 2;
    }
    if (pdfPrintDlgX_ < 0) pdfPrintDlgX_ = 0;
    if (pdfPrintDlgX_ > W_ - dw) pdfPrintDlgX_ = std::max(0, W_ - dw);
    if (pdfPrintDlgY_ < 0) pdfPrintDlgY_ = 0;
    if (pdfPrintDlgY_ > H_ - dh) pdfPrintDlgY_ = std::max(0, H_ - dh);
    pdfPrintDlgW_ = dw;
    pdfPrintDlgH_ = dh;
    pdfPrintRcTitle_ = {0, 0, dw, pdfPrintTitleH_};
    pdfPrintRcClose_ = {dw - S(38), S(5), dw - S(8), pdfPrintTitleH_ - S(5)};

    const int pad = S(14);
    int leftW = std::max(S(560), (int)(dw * 0.57f));
    if (leftW > dw - S(330) - S(18)) leftW = std::max(S(380), dw - S(330) - S(18));
    pdfPrintLeftW_ = leftW;
    pdfPrintRightX_ = leftW + S(18);
    pdfPrintRightW_ = std::max(S(240), dw - pdfPrintRightX_ - pad);

    // 打印机行
    int y = pdfPrintTitleH_ + S(8);
    const int printerW = std::min(S(430), std::max(S(220), leftW - S(84) - S(190)));
    pdfPrintRcPrinter_ = {S(84), y, S(84) + printerW, y + S(30)};
    int bx = pdfPrintRcPrinter_.right + S(8);
    pdfPrintRcProp_ = {bx, y, bx + S(82), y + S(30)};
    bx = pdfPrintRcProp_.right + S(8);
    pdfPrintRcAdv_ = {bx, y, bx + S(82), y + S(30)};
    pdfPrintRcHelp_ = {dw - pad - S(78), y, dw - pad, y + S(30)};

    // 份数 / 灰度 / 节省墨水
    int y2 = y + S(42);
    pdfPrintRcCopies_ = {S(80), y2, S(124), y2 + S(28)};
    int spx = pdfPrintRcCopies_.right;
    pdfPrintRcCopiesUp_ = {spx, y2, spx + S(20), y2 + S(14)};
    pdfPrintRcCopiesDown_ = {spx, y2 + S(14), spx + S(20), y2 + S(28)};
    int cx = S(176);
    pdfPrintRcGray_ = {cx, y2 - S(1), cx + S(300), y2 + S(21)};
    pdfPrintRcSaver_ = {cx, y2 + S(23), cx + S(300), y2 + S(45)};
    const int topSep = y2 + S(54);

    // 要打印的页面
    int yp = topSep + S(8);
    pdfPrintYPages_ = yp;
    pdfPrintRcRangeAll_ = {pad, yp + S(28), pad + S(220), yp + S(50)};
    pdfPrintRcRangeCur_ = {pad, yp + S(54), pad + S(220), yp + S(76)};
    pdfPrintRcRangeCustom_ = {pad, yp + S(80), pad + S(88), yp + S(102)};
    pdfPrintRcPagesEdit_ = {pad + S(92), yp + S(77), pad + S(92) + S(200), yp + S(105)};
    pdfPrintRcMore_ = {pad, yp + S(112), pad + S(190), yp + S(134)};
    int moreTop = pdfPrintRcMore_.bottom + S(2);
    pdfPrintRcMorePop_ = {pad, moreTop, pad + S(220), moreTop + S(8) + S(28) * 3};
    for (int i = 0; i < 3; ++i) {
        pdfPrintRcMoreItem_[i] = {pdfPrintRcMorePop_.left + S(4),
                                   pdfPrintRcMorePop_.top + S(4) + i * S(28),
                                   pdfPrintRcMorePop_.right - S(4),
                                   pdfPrintRcMorePop_.top + S(4) + (i + 1) * S(28)};
    }
    const int yEndPages = yp + S(140);

    // 调整页面大小和处理页面
    int ys = yEndPages + S(12);
    pdfPrintYSize_ = ys;
    int sx0 = pad, sx1 = leftW - pad;
    int mgap = S(8);
    int mw = std::max(S(70), (sx1 - sx0 - mgap * 3) / 4);
    for (int i = 0; i < 4; ++i) {
        int mx = sx0 + i * (mw + mgap);
        pdfPrintRcMode_[i] = {mx, ys + S(28), mx + mw, ys + S(28) + S(46)};
    }
    int sy = ys + S(86);
    if (pdfPrintSizeMode_ == 0) {
        pdfPrintRcFit_ = {sx0, sy, sx0 + S(250), sy + S(24)};
        pdfPrintRcActual_ = {sx0, sy + S(28), sx0 + S(250), sy + S(52)};
        pdfPrintRcShrink_ = {sx0, sy + S(56), sx0 + S(260), sy + S(80)};
        pdfPrintRcCustom_ = {sx0, sy + S(84), sx0 + S(170), sy + S(108)};
        pdfPrintRcScaleEdit_ = {sx0 + S(194), sy + S(84), sx0 + S(194) + S(74), sy + S(112)};
        pdfPrintRcPaperByPdf_ = {sx0, sy + S(124), sx0 + S(390), sy + S(146)};
    } else if (pdfPrintSizeMode_ == 1) {
        int pw2 = S(96), px2 = sx0;
        for (int i = 0; i < 3; ++i) {
            pdfPrintRcPoster_[i] = {px2, sy + S(32), px2 + pw2, sy + S(32) + S(32)};
            px2 += pw2 + S(10);
        }
        pdfPrintRcPosterCut_ = {sx0, sy + S(74), sx0 + S(260), sy + S(96)};
    } else if (pdfPrintSizeMode_ == 2) {
        int ngap = S(6);
        int nw = std::max(S(54), (sx1 - sx0 - ngap * 5) / 6);
        for (int i = 0; i < 6; ++i) {
            int nx = sx0 + i * (nw + ngap);
            pdfPrintRcNup_[i] = {nx, sy + S(28), nx + nw, sy + S(28) + S(34)};
        }
    }
    int yOri = sy + S(152);
    pdfPrintYOrient_ = yOri;
    for (int i = 0; i < 3; ++i) {
        pdfPrintRcOrient_[i] = {sx0, yOri + S(26) + i * S(26), sx0 + S(280),
                                yOri + S(26) + i * S(26) + S(22)};
    }

    // 底部按钮
    const int bh = S(34);
    const int by = dh - S(52);
    pdfPrintRcPageSetup_ = {pad, by, pad + S(124), by + bh};
    int bw = S(88);
    pdfPrintRcCancel_ = {dw - pad - bw, by, dw - pad, by + bh};
    pdfPrintRcPrint_ = {pdfPrintRcCancel_.left - S(8) - bw, by, pdfPrintRcCancel_.left - S(8),
                        by + bh};

    // 右侧：注释和表单 + 预览
    const int rx = pdfPrintRightX_, rw = pdfPrintRightW_;
    const int ry = topSep + S(8);
    pdfPrintRcAnnot_ = {rx, ry + S(26), rx + rw, ry + S(56)};
    pdfPrintRcAnnotBtn_ = {rx, ry + S(64), rx + S(150), ry + S(94)};
    pdfPrintRcAnnotDrop_ = {rx, pdfPrintRcAnnot_.bottom + S(2), rx + rw,
                            pdfPrintRcAnnot_.bottom + S(2) + S(8) + S(28) * 3};
    for (int i = 0; i < 3; ++i) {
        pdfPrintRcAnnotItem_[i] = {pdfPrintRcAnnotDrop_.left + S(4),
                                    pdfPrintRcAnnotDrop_.top + S(4) + i * S(28),
                                    pdfPrintRcAnnotDrop_.right - S(4),
                                    pdfPrintRcAnnotDrop_.top + S(4) + (i + 1) * S(28)};
    }

    int scaleY = pdfPrintRcAnnotBtn_.bottom + S(34);
    int pvTop = scaleY + S(58);
    int navY = dh - S(104);
    int pvBottom = navY - S(16);
    int pvLeft = rx + S(18), pvRight = rx + rw - S(18);
    float availW = (float)std::max(S(60), pvRight - pvLeft);
    float availH = (float)std::max(S(60), pvBottom - pvTop);
    float wmm = 210.0f, hmm = 297.0f;
    if (!pdfPrintJobs_.empty() && pdfPrintPreviewPage_ >= 0 &&
        pdfPrintPreviewPage_ < (int)pdfPrintJobs_.size()) {
        PdfPrintJobPaperMm(pdfPrintJobs_[(size_t)pdfPrintPreviewPage_], &wmm, &hmm);
    }
    if (wmm < 1.0f || hmm < 1.0f) { wmm = 210.0f; hmm = 297.0f; }
    float paperH = availH;
    float paperW = paperH * wmm / hmm;
    if (paperW > availW) {
        paperW = availW;
        paperH = paperW * hmm / wmm;
    }
    float pl = (float)pvLeft + (availW - paperW) * 0.5f;
    float pt = (float)pvTop + (availH - paperH) * 0.5f;
    pdfPrintRcPaper_ = {(LONG)lround(pl), (LONG)lround(pt), (LONG)lround(pl + paperW),
                        (LONG)lround(pt + paperH)};
    pdfPrintRcPrev_ = {rx, navY, rx + S(34), navY + S(32)};
    pdfPrintRcNext_ = {rx + rw - S(34), navY, rx + rw, navY + S(32)};

    // 打印机下拉列表（最多 32 项）
    int pcount = std::min((int)pdfPrintPrinters_.size(), 32);
    int ih = S(28);
    int dropX = pdfPrintRcPrinter_.left;
    int dropY = pdfPrintRcPrinter_.bottom + S(2);
    int dropW = pdfPrintRcPrinter_.right - pdfPrintRcPrinter_.left;
    int maxRows = std::max(1, (dh - dropY - S(16) - S(8)) / ih);
    int rows = std::min(pcount, maxRows);
    pdfPrintPrinterCount_ = rows;
    if (rows > 0) {
        pdfPrintRcPrinterDrop_ = {dropX, dropY, dropX + dropW, dropY + S(8) + rows * ih};
        for (int i = 0; i < rows; ++i) {
            pdfPrintRcPrinterItem_[i] = {dropX + S(4), dropY + S(4) + i * ih,
                                          dropX + dropW - S(4), dropY + S(4) + (i + 1) * ih};
        }
    }

    // 页面设置纸张弹窗（向上弹出）
    int ppw = S(236), phh = S(38) + 4 * S(30) + S(8);
    int ppx = pdfPrintRcPageSetup_.left;
    int ppy = pdfPrintRcPageSetup_.top - phh - S(4);
    if (ppy < S(12)) ppy = S(12);
    pdfPrintRcPaperPop_ = {ppx, ppy, ppx + ppw, ppy + phh};
    for (int i = 0; i < 4; ++i) {
        pdfPrintRcPaperItem_[i] = {ppx + S(4), ppy + S(34) + i * S(30), ppx + ppw - S(4),
                                    ppy + S(34) + (i + 1) * S(30)};
    }
}

int ViewerApp::PdfPrintHitTest(int x, int y) {
    if (!pdfPrintOpen_) return 0;
    PdfPrintLayout();
    POINT p{x, y};
    auto hit = [&](const RECT& r, int id) { return (r.right > r.left && PtInRect(&r, p)) ? id : 0; };
    if (int h = hit(pdfPrintRcClose_, 60)) return h;
    if (pdfPrintComboDrop_ == 1) {
        for (int i = 0; i < pdfPrintPrinterCount_; ++i) {
            if (int h = hit(pdfPrintRcPrinterItem_[i], 200 + i)) return h;
        }
        if (hit(pdfPrintRcPrinter_, 1)) return 1;
        return 0;
    }
    if (pdfPrintComboDrop_ == 2) {
        for (int i = 0; i < 3; ++i)
            if (int h = hit(pdfPrintRcAnnotItem_[i], 300 + i)) return h;
        if (hit(pdfPrintRcAnnot_, 41)) return 41;
        return 0;
    }
    if (pdfPrintPaperPop_) {
        for (int i = 0; i < 4; ++i)
            if (int h = hit(pdfPrintRcPaperItem_[i], 48 + i)) return h;
        if (hit(pdfPrintRcPageSetup_, 43)) return 43;
        return 0;
    }
    if (pdfPrintMore_) {
        for (int i = 0; i < 3; ++i)
            if (int h = hit(pdfPrintRcMoreItem_[i], 15 + i)) return h;
        if (hit(pdfPrintRcMore_, 14)) return 14;
        return 0;
    }
    if (int h = hit(pdfPrintRcTitle_, 61)) return h;
    if (int h = hit(pdfPrintRcPrinter_, 1)) return h;
    if (int h = hit(pdfPrintRcProp_, 2)) return h;
    if (int h = hit(pdfPrintRcAdv_, 3)) return h;
    if (int h = hit(pdfPrintRcHelp_, 4)) return h;
    if (int h = hit(pdfPrintRcCopiesDown_, 5)) return h;
    if (int h = hit(pdfPrintRcCopiesUp_, 6)) return h;
    if (int h = hit(pdfPrintRcCopies_, 7)) return h;
    if (int h = hit(pdfPrintRcGray_, 8)) return h;
    if (int h = hit(pdfPrintRcSaver_, 9)) return h;
    if (int h = hit(pdfPrintRcRangeAll_, 10)) return h;
    if (int h = hit(pdfPrintRcRangeCur_, 11)) return h;
    if (int h = hit(pdfPrintRcRangeCustom_, 12)) return h;
    if (int h = hit(pdfPrintRcPagesEdit_, 13)) return h;
    if (int h = hit(pdfPrintRcMore_, 14)) return h;
    for (int i = 0; i < 4; ++i)
        if (int h = hit(pdfPrintRcMode_[i], 18 + i)) return h;
    if (int h = hit(pdfPrintRcFit_, 22)) return h;
    if (int h = hit(pdfPrintRcActual_, 23)) return h;
    if (int h = hit(pdfPrintRcShrink_, 24)) return h;
    if (int h = hit(pdfPrintRcCustom_, 25)) return h;
    if (int h = hit(pdfPrintRcScaleEdit_, 26)) return h;
    if (int h = hit(pdfPrintRcPaperByPdf_, 27)) return h;
    for (int i = 0; i < 3; ++i)
        if (int h = hit(pdfPrintRcPoster_[i], 28 + i)) return h;
    if (int h = hit(pdfPrintRcPosterCut_, 31)) return h;
    for (int i = 0; i < 6; ++i)
        if (int h = hit(pdfPrintRcNup_[i], 32 + i)) return h;
    for (int i = 0; i < 3; ++i)
        if (int h = hit(pdfPrintRcOrient_[i], 38 + i)) return h;
    if (int h = hit(pdfPrintRcAnnot_, 41)) return h;
    if (int h = hit(pdfPrintRcAnnotBtn_, 42)) return h;
    if (int h = hit(pdfPrintRcPageSetup_, 43)) return h;
    if (int h = hit(pdfPrintRcPrint_, 44)) return h;
    if (int h = hit(pdfPrintRcCancel_, 45)) return h;
    if (int h = hit(pdfPrintRcPrev_, 46)) return h;
    if (int h = hit(pdfPrintRcNext_, 47)) return h;
    return 0;
}

void ViewerApp::PdfPrintClick(int id) {
    if (!pdfPrintOpen_) return;
    if (id == 60) { PdfPrintClose(); return; }
    if (id == 61) return;
    auto closePopups = [&]() {
        pdfPrintComboDrop_ = 0;
        pdfPrintPaperPop_ = false;
        pdfPrintMore_ = false;
    };
    auto rebuild = [&](bool resetPreview) {
        if (resetPreview) {
            pdfPrintPreviewPage_ = 0;
            PdfPrintClearPreview();
        }
        PdfPrintRebuildJobs();
        PdfPrintClearPreview();
        Invalidate();
    };
    if (id >= 200 && id < 232) {
        int idx = id - 200;
        if (idx >= 0 && idx < (int)pdfPrintPrinters_.size()) {
            pdfPrintPrinter_ = pdfPrintPrinters_[(size_t)idx];
            LoadPrinterDefaultDevMode(pdfPrintPrinter_, pdfPrintDevMode_);
            pdfPrintHint_.clear();
        }
        pdfPrintComboDrop_ = 0;
        Invalidate();
        return;
    }
    if (id >= 300 && id < 303) {
        pdfPrintAnnot_ = id - 300;
        pdfPrintComboDrop_ = 0;
        Invalidate();
        return;
    }
    if (id >= 48 && id <= 51) {
        pdfPrintPaper_ = id - 48;
        pdfPrintPaperPop_ = false;
        PdfPrintClearPreview();
        Invalidate();
        return;
    }
    if (id >= 15 && id <= 17) {
        pdfPrintSubset_ = id - 15;
        pdfPrintMore_ = false;
        rebuild(true);
        return;
    }
    switch (id) {
        case 1: {
            const int cur = pdfPrintComboDrop_;
            closePopups();
            pdfPrintComboDrop_ = (cur == 1) ? 0 : 1;
            break;
        }
        case 2:
            if (pdfPrintPrinter_.empty()) {
                MessageBoxW(hwnd_, Tr(L"未检测到可用的打印机。"), Tr(L"打印"), MB_OK | MB_ICONWARNING);
            } else {
                PdfPrintPrinterDialog(false);
            }
            break;
        case 3:
            if (pdfPrintPrinter_.empty()) {
                MessageBoxW(hwnd_, Tr(L"未检测到可用的打印机。"), Tr(L"打印"), MB_OK | MB_ICONWARNING);
            } else {
                PdfPrintPrinterDialog(true);
            }
            break;
        case 4:
            pdfPrintHint_ = Tr(L"可在“属性/高级”中设置打印机纸张、质量和方向。");
            break;
        case 5:
            pdfPrintCopies_ = std::max(1, pdfPrintCopies_ - 1);
            break;
        case 6:
            pdfPrintCopies_ = std::min(99, pdfPrintCopies_ + 1);
            break;
        case 7:
            PdfPrintBeginEdit(1);
            return;
        case 8:
            pdfPrintGray_ = !pdfPrintGray_;
            PdfPrintClearPreview();
            break;
        case 9:
            pdfPrintSaver_ = !pdfPrintSaver_;
            PdfPrintClearPreview();
            break;
        case 10:
            pdfPrintRange_ = 0;
            rebuild(true);
            return;
        case 11:
            pdfPrintRange_ = 1;
            rebuild(true);
            return;
        case 12:
            pdfPrintRange_ = 2;
            rebuild(true);
            return;
        case 13:
            pdfPrintRange_ = 2;
            pdfPrintPreviewPage_ = 0;
            PdfPrintRebuildJobs();
            PdfPrintClearPreview();
            PdfPrintBeginEdit(2);
            return;
        case 14:
            closePopups();
            pdfPrintMore_ = true;
            break;
        case 18: case 19: case 20: case 21:
            closePopups();
            pdfPrintSizeMode_ = id - 18;
            if (pdfPrintSizeMode_ == 2 && pdfPrintNup_ <= 1) pdfPrintNup_ = 2;
            rebuild(true);
            return;
        case 22: case 23: case 24:
            pdfPrintScaleMode_ = id - 22;
            PdfPrintClearPreview();
            break;
        case 25:
            pdfPrintScaleMode_ = 3;
            PdfPrintClearPreview();
            break;
        case 26:
            pdfPrintScaleMode_ = 3;
            PdfPrintClearPreview();
            PdfPrintBeginEdit(3);
            return;
        case 27:
            pdfPrintPaperByPdf_ = !pdfPrintPaperByPdf_;
            PdfPrintClearPreview();
            break;
        case 28: case 29: case 30:
            pdfPrintPosterGrid_ = id - 26;
            rebuild(true);
            return;
        case 31:
            pdfPrintPosterCut_ = !pdfPrintPosterCut_;
            PdfPrintClearPreview();
            break;
        case 32: case 33: case 34: case 35: case 36: case 37: {
            static const int kNup[6] = {1, 2, 4, 6, 9, 16};
            pdfPrintNup_ = kNup[id - 32];
            rebuild(true);
            return;
        }
        case 38: case 39: case 40:
            pdfPrintOrientMode_ = id - 38;
            PdfPrintClearPreview();
            break;
        case 41:
            closePopups();
            pdfPrintComboDrop_ = (pdfPrintComboDrop_ == 2) ? 0 : 2;
            break;
        case 42:
            if (pdfPrintAnnot_ == 2)
                pdfPrintHint_ = Tr(L"注释小结：当前 PDF 没有可单独打印的标记。");
            else
                pdfPrintHint_ = Tr(L"注释小结：当前 PDF 没有可汇总的批注或表单内容。");
            break;
        case 43:
            closePopups();
            pdfPrintPaperPop_ = true;
            break;
        case 44:
            PdfPrintNow();
            return;
        case 45:
            PdfPrintClose();
            return;
        case 46:
            PdfPrintPreviewGo(-1);
            return;
        case 47:
            PdfPrintPreviewGo(1);
            return;
        default:
            break;
    }
    Invalidate();
}

void ViewerApp::ShowMainMenu(POINT screenPt, bool above) {
    enum {
        M_OPEN_FILE = 1001,
        M_OPEN_DIR,
        M_SAVEAS,
        M_CROP,
        M_FIT,
        M_SIDEBAR,
        M_INFO,
        M_SETTINGS,
        M_FULLSCREEN,
        M_REVEAL,
        M_THUMBS,
        M_DWGPLUG,
        M_ABOUT
    };
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, M_OPEN_FILE, Tr(L"打开图片…\tCtrl+O"));
    AppendMenuW(menu, MF_STRING, M_OPEN_DIR, Tr(L"打开文件夹…"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, M_SAVEAS, Tr(L"另存为…\tCtrl+S"));
    AppendMenuW(menu, MF_STRING, M_CROP, Tr(L"裁剪…\tC"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, M_FIT, Tr(L"适应窗口\tW"));
    AppendMenuW(menu, MF_STRING | (infoOn_ ? MF_CHECKED : 0), M_INFO, Tr(L"图片信息\tI"));
    AppendMenuW(menu, MF_STRING | (sidebar_ ? MF_CHECKED : 0), M_SIDEBAR, Tr(L"文件列表\tTab"));
    AppendMenuW(menu, MF_STRING, M_REVEAL, Tr(L"在文件夹中显示"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (ThumbProviderInstalled() ? MF_CHECKED : 0), M_THUMBS,
                Tr(L"资源管理器显示缩略图"));
    AppendMenuW(menu, MF_STRING, M_DWGPLUG,
                DwgPluginInstalled() ? Tr(L"DWG 打开插件目录…") : Tr(L"下载 DWG 打开插件…"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, M_SETTINGS, Tr(L"设置…"));
    AppendMenuW(menu, MF_STRING, M_FULLSCREEN, Tr(L"全屏\tF11"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, M_ABOUT, Tr(L"关于…"));

    UINT flags = TPM_RETURNCMD | TPM_RIGHTBUTTON | (above ? TPM_BOTTOMALIGN : TPM_TOPALIGN) |
                 TPM_LEFTALIGN;
    UINT cmd = TrackPopupMenu(menu, flags, screenPt.x, screenPt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
        case M_OPEN_FILE: OpenFileDialog(); break;
        case M_OPEN_DIR: OpenFolderDialog(); break;
        case M_SAVEAS: SaveCurrentAs(); break;
        case M_CROP: ToggleCrop(); break;
        case M_FIT: FitView(); Layout(); Invalidate(); break;
        case M_INFO: ToggleInfo(); break;
        case M_DWGPLUG:
            if (!DwgPluginInstalled()) {
                if (MessageBoxW(hwnd_,
                                Tr(L"打开 DWG 图纸需要「DWG 打开插件」（约 3 MB，独立下载）。\n\n现在下载并安装吗？"),
                                Tr(L"DWG 打开插件"), MB_YESNO | MB_ICONQUESTION) == IDYES)
                    SpawnDwgPluginDownloader();
            } else {
                std::wstring dir = DwgPluginDir();
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case M_SIDEBAR:
            sidebar_ = !sidebar_;
            Layout();
            if (fit_) FitView();
            Invalidate();
            break;
        case M_REVEAL:
            if (doc_.Valid()) RevealInExplorer(doc_.path);
            break;
        case M_SETTINGS: OpenSettings(); break;
        case M_FULLSCREEN: ToggleFullscreen(); break;
        case M_ABOUT:
            // 独立「关于」小窗（软件更新 / 官网 / 交流群）
            OpenAbout();
            break;
        case M_THUMBS: {
            bool on = !ThumbProviderInstalled();
            RegisterThumbProvider(on);
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
            MessageBoxW(hwnd_,
                        on ? Tr(L"已开启：资源管理器里 PSD / PDF / CDR / RAW / EXR 等格式会显示缩略图。\n如果还是旧图标，重启一次资源管理器即可。")
                           : Tr(L"已关闭资源管理器缩略图。"),
                        Tr(L"资源管理器缩略图"), MB_OK | MB_ICONINFORMATION);
            break;
        }
        default: break;
    }
}

void ViewerApp::ShowSkinMenu(POINT screenPt) {
    enum { S_LIGHT = 1, S_DARK, S_FOLLOW };
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (cfg_.skin == UI::SKIN_LIGHT ? MF_CHECKED : 0), S_LIGHT,
                Tr(L"浅色皮肤"));
    AppendMenuW(menu, MF_STRING | (cfg_.skin == UI::SKIN_DARK ? MF_CHECKED : 0), S_DARK,
                Tr(L"深色皮肤"));
    AppendMenuW(menu, MF_STRING | (cfg_.skin == UI::SKIN_FOLLOW ? MF_CHECKED : 0), S_FOLLOW,
                Tr(L"跟随系统"));

    UINT flags = TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_TOPALIGN | TPM_LEFTALIGN;
    UINT cmd = TrackPopupMenu(menu, flags, screenPt.x, screenPt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    if (!cmd) return;

    int old = cfg_.skin;
    if (cmd == S_LIGHT) cfg_.skin = UI::SKIN_LIGHT;
    else if (cmd == S_DARK) cfg_.skin = UI::SKIN_DARK;
    else if (cmd == S_FOLLOW) cfg_.skin = UI::SKIN_FOLLOW;
    if (cfg_.skin != old) {
        ApplySkin();
        Layout();   // 刷新皮肤按钮的选中态
        SaveSettings();
    }
}

void ViewerApp::OpenFileDialog() {
    wchar_t buf[32768] = {};
    if (!doc_.path.empty()) lstrcpynW(buf, doc_.path.c_str(), 32768);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;

    // 动态拼接过滤串（双 \0 结尾）
    std::wstring pattern = BuildFilterPattern();
    std::wstring filter = Tr(L"支持的图片 (");
    filter += pattern;
    filter += L")";
    filter.push_back(L'\0');
    filter += pattern;
    filter.push_back(L'\0');
    filter += Tr(L"所有文件");
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');

    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 32768;
    ofn.lpstrTitle = Tr(L"打开图片");
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    BOOL got = GetOpenFileNameW(&ofn);
    if (g_mouseLog) {
        FILE* lf = _wfopen(g_mouseLog, L"a");
        if (lf) { fprintf(lf, "GetOpenFileName -> %d err=%lu\n", got ? 1 : 0, CommDlgExtendedError()); fclose(lf); }
    }
    if (got) OpenPath(buf);
}

void ViewerApp::OpenFolderDialog() {
    // 现代「选择文件夹」对话框（资源管理器风格，能点选、输入路径、新建文件夹）
    IFileDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER,
                                   __uuidof(IFileDialog), (void**)&dlg)) &&
        dlg) {
        DWORD opt = 0;
        if (SUCCEEDED(dlg->GetOptions(&opt)))
            dlg->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        dlg->SetTitle(Tr(L"选择图片所在的文件夹"));
        // 默认停在当前打开的文件夹
        if (!folder_.empty()) {
            IShellItem* it = nullptr;
            HRESULT hri = SHCreateItemFromParsingName(folder_.c_str(), nullptr, IID_PPV_ARGS(&it));
            if (SUCCEEDED(hri) && it) {
                dlg->SetFolder(it);
                it->Release();
            }
        }
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItem* it = nullptr;
            if (SUCCEEDED(dlg->GetResult(&it)) && it) {
                wchar_t* p = nullptr;
                if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    LoadFolder(p, L"");
                    CoTaskMemFree(p);
                }
                it->Release();
            }
        }
        dlg->Release();
        return;
    }

    // 退路：老式 Shell 文件夹浏览
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd_;
    bi.lpszTitle = Tr(L"选择图片所在的文件夹");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH] = {};
    if (SHGetPathFromIDListW(pidl, path)) LoadFolder(path, L"");
    CoTaskMemFree(pidl);
}

void ViewerApp::OpenPath(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        LoadFolder(path, L"");
    } else {
        LoadSingleFile(path);  // 打开单个文件就只加载这一个，不去枚举它所在的文件夹
    }
}

// 只加载一个文件：列表里只有它自己，侧栏按内容决定是否出现
void ViewerApp::LoadSingleFile(const std::wstring& path) {
    // 普通图片：顺手把同目录的其它图片也扫进来，左右键就能一路翻；设计稿/文档类不翻
    if (IsPagingImage(BaseName(path))) {
        LoadFolder(DirName(path), path, true);
        return;
    }
    folder_.clear();
    files_.clear();
    sel_ = -1;
    scroll_ = 0;
    ClearThumbs();

    FileItem it;
    it.name = BaseName(path);
    it.path = path;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        it.size = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        it.mtime = ((unsigned long long)fad.ftLastWriteTime.dwHighDateTime << 32) |
                   fad.ftLastWriteTime.dwLowDateTime;
    }
    files_.push_back(std::move(it));

    LoadIndex(0);
    Invalidate();
}

void ViewerApp::ClearThumbs() {
    for (auto& kv : thumbs_) {
        delete kv.second->bmp;
        delete kv.second;
    }
    thumbs_.clear();
    for (auto& kv : pageThumbs_) {
        delete kv.second->bmp;
        delete kv.second;
    }
    pageThumbs_.clear();
    pendingThumbs_.clear();
    pendingPages_.clear();
    pageThumbPath_.clear();
}

void ViewerApp::LoadBookmarks() {
    bookmarks_.clear();
    bookmarksFor_.clear();
    if (!doc_.Valid() || doc_.codec != Codec::Pdf || doc_.pageCount <= 1) return;
    if (LoadPdfOutlines(doc_.path, bookmarks_)) {
        bookmarksFor_ = doc_.path;
    } else {
        bookmarks_.clear();
    }
}

void ViewerApp::JumpToBookmark(int index) {
    if (index < 0 || index >= (int)bookmarks_.size()) return;
    int p = bookmarks_[index].page;
    if (p < 0 || p >= doc_.pageCount) return;
    JumpToPage(p);
}

// 侧栏只在打开多页文档（页码列表）时自动出现；打开图片 / 文件夹默认收起来，需要时按 Tab 手动开
void ViewerApp::UpdateSidebarAuto() {
    bool need = PagesMode() && cfg_.sidebarAuto;
    if (need != sideAuto_) {
        sideAuto_ = need;
        sidebar_ = need;
    }
}

void ViewerApp::LoadFolder(const std::wstring& dir, const std::wstring& focusPath,
                          bool pagingImagesOnly) {
    folder_ = dir;
    files_.clear();
    sel_ = -1;
    scroll_ = 0;
    ClearThumbs();

    WIN32_FIND_DATAW fd;
    std::wstring pattern = dir;
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') pattern += L"\\";
    pattern += L"*";

    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring name = fd.cFileName;
            if (pagingImagesOnly ? !IsPagingImage(name) : !IsImageFile(name)) continue;
            FileItem it;
            it.name = name;
            it.path = dir + L"\\" + name;
            it.size = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            it.mtime = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) |
                       fd.ftLastWriteTime.dwLowDateTime;
            files_.push_back(std::move(it));
            if (files_.size() >= 8000) break;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    ApplySort();

    int target = 0;
    if (!focusPath.empty()) {
        for (size_t i = 0; i < files_.size(); ++i) {
            if (_wcsicmp(files_[i].path.c_str(), focusPath.c_str()) == 0) {
                target = (int)i;
                break;
            }
        }
    }

    Layout();
    if (!files_.empty()) {
        LoadIndex(target);
    } else {
        doc_.Clear();
        errMsg_.clear();
        ApplyTitle();
    }
    Invalidate();
}

void ViewerApp::LoadIndex(int index) {
    if (index < 0 || index >= (int)files_.size()) return;
    sel_ = index;
    errMsg_.clear();
    if (hqTimer_) {
        KillTimer(hwnd_, 4);
        hqTimer_ = 0;
    }
    ResetAnimation();
    ReleaseDisplayCache();
    CancelCadRender();
    ReleaseCadCache();
    cad_.reset();
    cadMeasureOn_ = false;
    cadMeasure_.clear();
    cadSnapActive_ = false;
    cadHasCur_ = false;
    cadHover_ = 0;
    if (pageThumbPath_ != files_[index].path) {
        for (auto& kv : pageThumbs_) {
            delete kv.second->bmp;
            delete kv.second;
        }
        pageThumbs_.clear();
        pendingPages_.clear();
        pageThumbPath_.clear();
    }
    // 大图解码提示：常见位图让解码器直接按目标边长缩放解码，避免先解全尺寸再缩；
    // PSD/PDF/CDR/CAD 等特殊格式仍走各自管线（后面按原逻辑 DownscaleDoc）。
    int decodeHint = 0;
    bool isCad = false;
    Codec cadCodec = Codec::Unknown;
    {
        std::wstring ext;
        size_t dot = files_[index].path.find_last_of(L'.');
        if (dot != std::wstring::npos) ext = files_[index].path.substr(dot);
        auto isExt = [&](std::initializer_list<const wchar_t*> xs) {
            for (const wchar_t* e : xs)
                if (_wcsicmp(ext.c_str(), e) == 0) return true;
            return false;
        };
        bool raw = isExt({L".cr2", L".cr3", L".nef", L".arw", L".dng", L".raf", L".orf", L".rw2"});
        if (isExt({L".dwg"})) { isCad = true; cadCodec = Codec::Dwg; }
        if (isExt({L".dxf"})) { isCad = true; cadCodec = Codec::Dxf; }
        bool special = isExt({L".psd", L".psb", L".pdf", L".cdr", L".svg", L".ai", L".eps",
                              L".ps", L".dxf", L".dwg", L".exr", L".qoi", L".emf", L".wmf"});
        if (!special) {
            if (raw && !cfg_.rawFull) decodeHint = 2400;
            if (cfg_.imageScale == 0)
                decodeHint = decodeHint ? std::min(decodeHint, 4096) : 4096;
        }
    }
    // CAD 直接只加载一次矢量场景，不再先栅格化整张图（大图纸打开时间/内存直接减半）
    bool loadOk = false;
    if (isCad) {
        cad_ = LoadCadScene(files_[index].path, 0);
        if (cad_) {
            int cw = 0, ch = 0;
            CadSceneInfo(*cad_, nullptr, nullptr, nullptr, &cw, &ch);
            loadOk = doc_.LoadCadPlaceholder(files_[index].path, cw, ch, cadCodec);
            if (loadOk) doc_.note = Tr(L"CAD 矢量模式");
        } else {
            doc_.path = files_[index].path;
            doc_.format = DetectFormatName(files_[index].path);
            doc_.codec = cadCodec;
            loadOk = false;
        }
    } else {
        loadOk = doc_.Load(files_[index].path, decodeHint);
    }
    if (!loadOk) {
        if (doc_.codec == Codec::Dwg) {
            if (!DwgPluginInstalled()) {
                errMsg_ = Tr(L"打开 DWG 需要先下载 DWG 打开插件");
                if (MessageBoxW(hwnd_,
                                Tr(L"打开 DWG 图纸需要单独下载「DWG 打开插件」（约 3 MB）。\n\n现在下载并安装吗？"),
                                Tr(L"DWG 打开插件"), MB_YESNO | MB_ICONQUESTION) == IDYES)
                    SpawnDwgPluginDownloader();
            } else {
                errMsg_ = Tr(L"DWG 图纸解析失败");
            }
        } else {
            std::wstring fmt = doc_.format;
            if (fmt.empty()) fmt = Tr(L"这个");
            errMsg_ = Tr(L"暂不支持打开 ") + fmt + Tr(L" 文件");
        }
    } else {
        // 兼容兜底：非 .dxf/.dwg 扩展但被识别成 CAD 的文件仍补加载矢量场景
        if (doc_.Valid() && !cad_ && (doc_.codec == Codec::Dxf || doc_.codec == Codec::Dwg)) {
            cad_ = LoadCadScene(doc_.path, 0);
            if (cad_) doc_.note = Tr(L"CAD 矢量模式");
        }
        // PSD 兼容模式：优先用文件内嵌的合成预览图（对特殊混合/效果更保险）
        {
            std::wstring ext;
            size_t dot = doc_.path.find_last_of(L'.');
            if (dot != std::wstring::npos) ext = doc_.path.substr(dot);
            if (cfg_.psdMode == 2 && (_wcsicmp(ext.c_str(), L".psd") == 0 || _wcsicmp(ext.c_str(), L".psb") == 0)) {
                DIB32 pv;
                if (DecodeEmbeddedPreview(doc_.path, pv, 0) && pv.w * 2 >= doc_.w && pv.h * 2 >= doc_.h)
                    doc_.ReplacePixels(std::move(pv));
            }
        }
        // 动图：帧数 > 1 则自动播放
        if (anim_.Open(doc_.path) && anim_.FrameCount() > 1) {
            isAnim_ = true;
            animFrame_ = 0;
            animPlaying_ = cfg_.animAuto && cfg_.multiframe;
            if (animPlaying_) StartAnimTimer();
        }
        // 尺寸优化：RAW 原图 / 最佳尺寸
        if (doc_.Valid() && doc_.pageCount <= 1) {
            std::wstring ext;
            size_t dot = doc_.path.find_last_of(L'.');
            if (dot != std::wstring::npos) ext = doc_.path.substr(dot);
            bool raw = (_wcsicmp(ext.c_str(), L".cr2") == 0 || _wcsicmp(ext.c_str(), L".cr3") == 0 ||
                        _wcsicmp(ext.c_str(), L".nef") == 0 || _wcsicmp(ext.c_str(), L".arw") == 0 ||
                        _wcsicmp(ext.c_str(), L".dng") == 0 || _wcsicmp(ext.c_str(), L".raf") == 0 ||
                        _wcsicmp(ext.c_str(), L".orf") == 0 || _wcsicmp(ext.c_str(), L".rw2") == 0);
            // PSD / PSB 长图（灯箱、展架、详情页长图）按总像素保护，不做 4096 边长压缩，
            // 否则长条稿会被等比缩到很窄，放大时发虚。
            bool psdDoc = (_wcsicmp(ext.c_str(), L".psd") == 0 || _wcsicmp(ext.c_str(), L".psb") == 0);
            int lim = 0;
            if (raw && !cfg_.rawFull) lim = 2400;
            if (cfg_.imageScale == 0) {
                if (psdDoc) {
                    const long long px = (long long)doc_.w * (long long)doc_.h;
                    const long long kMaxPsdPx = 80LL * 1000 * 1000;
                    if (px > kMaxPsdPx) {
                        double aspect = (double)std::max(doc_.w, doc_.h) / std::max(1, std::min(doc_.w, doc_.h));
                        lim = (int)std::ceil(std::sqrt((double)kMaxPsdPx * aspect));
                    }
                } else {
                    lim = lim ? std::min(lim, 4096) : 4096;
                }
            }
            if (lim) DownscaleDoc(lim);
            // 智能旋转：按 EXIF 拍摄方向显示
            if (cfg_.smartRotate) {
                int o = ReadExifOrientation(doc_.path);
                doc_.rotation = (o == 3) ? 180 : (o == 6) ? 90 : (o == 8) ? 270 : 0;
            }
        }
    }
    if (PagesMode()) pageThumbPath_ = files_[index].path;
    faved_ = doc_.Valid() && IsFavorite(doc_.path);
    bookmarks_.clear();
    bookmarksFor_.clear();
    sideTab_ = 0;
    // 多页 PDF：整本竖排连续阅读
    ContReload();
    if (doc_.Valid() && doc_.codec == Codec::Pdf && doc_.pageCount > 1) LoadBookmarks();
    exif_.clear();
    exifFor_.clear();
    if (infoOn_) RefreshExif();
    UpdateSidebarAuto();
    Layout();
    FitView();
    if (cad_) ApplyCadSavedView();
    BuildDisplayCache();
    BuildCadCache();
    EnsureVisible(PagesMode() ? doc_.pageIndex : index);
    ApplyTitle();
    Invalidate();
}

void ViewerApp::DownscaleDoc(int maxDim) {
    if (!doc_.bmp || maxDim <= 0) return;
    int w = doc_.w, h = doc_.h;
    if (w <= maxDim && h <= maxDim) return;
    float sc = std::min((float)maxDim / w, (float)maxDim / h);
    int nw = std::max(1, (int)(w * sc + 0.5f));
    int nh = std::max(1, (int)(h * sc + 0.5f));
    Gdiplus::Bitmap* nb = new Gdiplus::Bitmap(nw, nh, PixelFormat32bppPARGB);
    if (!nb) return;
    {
        Gdiplus::Graphics gg(nb);
        gg.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        gg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        gg.DrawImage(doc_.bmp, 0, 0, nw, nh);
    }
    delete doc_.bmp;
    doc_.bmp = nb;
    doc_.w = nw;
    doc_.h = nh;
}

void ViewerApp::StepImage(int delta) {
    if (files_.size() <= 1) return;
    const int n = (int)files_.size();
    const int cur = sel_ < 0 ? 0 : sel_;
    const int dir = delta >= 0 ? 1 : -1;

    // 只在这批文件里存在普通图片时才跳过特殊格式（全是 psd/pdf 时照旧翻）
    bool anyPaging = false;
    for (const auto& f : files_)
        if (IsPagingImage(f.name)) { anyPaging = true; break; }

    int i = cur;
    for (int step = 0; step < n; ++step) {
        i += dir;
        if (i < 0 || i >= n) {
            if (step > 0) return;  // 中途跳过了若干特殊格式，到头就停
            if (cfg_.folderFlow == 1 && OpenNextFolder(dir)) return;
            if (cfg_.folderFlow == 2)
                i = (i + n) % n;  // 本文件夹循环
            else
                return;  // 停住
        }
        if (!anyPaging || IsPagingImage(files_[i].name)) {
            LoadIndex(i);
            return;
        }
    }
}

// PDF / CDR 多页：在文档内部翻页（不切换文件）
void ViewerApp::SwitchPage(int delta) {
    if (!doc_.Valid() || doc_.pageCount <= 1) return;
    int idx = doc_.pageIndex + delta;
    if (idx < 0 || idx >= doc_.pageCount) return;
    JumpToPage(idx);
}

void ViewerApp::JumpToPage(int idx) {
    if (!doc_.Valid() || doc_.pageCount <= 1) return;
    if (idx < 0) idx = 0;
    if (idx >= doc_.pageCount) idx = doc_.pageCount - 1;
    if (cont_) {
        ContJumpTo(idx);
        return;
    }
    if (idx == doc_.pageIndex) return;
    if (!doc_.LoadPage(idx)) return;
    contPixPage_ = doc_.pageIndex;
    FitView();
    ApplyTitle();
    EnsureVisible(idx);
    Invalidate();
}

int ViewerApp::RowAt(int x, int y) const {
    if (!sidebar_ || fullscreen_) return -1;
    if (rcSide_.right <= 0) return -1;
    POINT p{x, y};
    if (!PtInRect(&rcSide_, p)) return -1;
    int listTop = rcSide_.top + SideHeadH();
    if (y < listTop || y >= rcSide_.bottom) return -1;
    int idx = (y - listTop + scroll_) / RowH();
    if (idx < 0 || idx >= ListCount()) return -1;
    return idx;
}

void ViewerApp::ClampScroll() {
    int listH = rcSide_.bottom - (rcSide_.top + SideHeadH());
    if (listH < 0) listH = 0;
    int total = ListCount() * RowH();
    int maxScroll = total - listH;
    if (maxScroll < 0) maxScroll = 0;
    if (scroll_ < 0) scroll_ = 0;
    if (scroll_ > maxScroll) scroll_ = maxScroll;
}

void ViewerApp::EnsureVisible(int index) {
    if (!sidebar_) return;
    int listTop = rcSide_.top + SideHeadH();
    int listH = rcSide_.bottom - listTop;
    if (listH <= 0) return;
    int top = index * RowH();
    int bottom = top + RowH();
    if (top < scroll_) scroll_ = top;
    if (bottom > scroll_ + listH) scroll_ = bottom - listH;
    ClampScroll();
}

Gdiplus::RectF ViewerApp::ImageRect() const {
    float cw = (float)(rcCanvas_.right - rcCanvas_.left);
    float ch = (float)(rcCanvas_.bottom - rcCanvas_.top);
    float iw = (float)doc_.w;
    float ih = (float)doc_.h;
    if (doc_.rotation % 180 != 0) std::swap(iw, ih);
    float dw = iw * zoom_;
    float dh = ih * zoom_;
    float cx = (float)rcCanvas_.left + cw / 2.0f + panX_;
    float cy = (float)rcCanvas_.top + ch / 2.0f + panY_;
    return Gdiplus::RectF(cx - dw / 2.0f, cy - dh / 2.0f, dw, dh);
}

void ViewerApp::FitView() {
    fit_ = true;
    panX_ = 0.0f;
    panY_ = 0.0f;
    if (!doc_.Valid()) {
        zoom_ = 1.0f;
        return;
    }
    if (cont_) {
        ContUpdateZoom(100);
        return;
    }
    float cw = (float)(rcCanvas_.right - rcCanvas_.left) - S(64);
    float ch = (float)(rcCanvas_.bottom - rcCanvas_.top) - S(64);
    if (cw < 32) cw = 32;
    if (ch < 32) ch = 32;
    float iw = (float)doc_.w;
    float ih = (float)doc_.h;
    if (doc_.rotation % 180 != 0) std::swap(iw, ih);
    float z = cw / iw;
    float z2 = ch / ih;
    if (z2 < z) z = z2;
    if (z > 1.0f) z = 1.0f;
    if (z < 0.02f) z = 0.02f;
    zoom_ = z;
    ScheduleVectorUpgrade();
    ScheduleDisplayCache();
}

// DWG 打开时按文件保存的 VPORT *Active 初始视口显示，和 CAD 打开后的视野一致；
// 按“适应窗口”时才回到全图。
void ViewerApp::ApplyCadSavedView() {
    if (!cad_ || !doc_.Valid() || cont_) return;
    double vx = 0, vy = 0, vw = 0, vh = 0;
    if (!CadSceneSavedView(*cad_, &vx, &vy, &vw, &vh) || !(vw > 0) || !(vh > 0)) return;
    double sc = 1, sceneCx = 0, sceneCy = 0;
    CadSceneInfo(*cad_, &sceneCx, &sceneCy, &sc, nullptr, nullptr);
    double cw = (double)(rcCanvas_.right - rcCanvas_.left);
    double ch = (double)(rcCanvas_.bottom - rcCanvas_.top);
    if (cw < 8 || ch < 8 || !(sc > 0)) return;
    double z = std::min(cw / (vw * sc), ch / (vh * sc));
    if (!std::isfinite(z) || z <= 0) return;
    if (z > 20000.0) z = 20000.0;
    if (z < 0.02) z = 0.02;
    zoom_ = (float)z;
    panX_ = -(vx - sceneCx) * sc * z;
    panY_ = (vy - sceneCy) * sc * z;
    fit_ = false;
}

void ViewerApp::SetZoom(float z, POINT anchor) {
    if (!doc_.Valid()) return;
    if (z < 0.02f) z = 0.02f;
    // CAD 矢量放大不设 32 倍上限：可一直放大查看细节（内部用 2 万倍做浮点安全上限）
    const float kMaxZoom = cad_ ? 20000.0f : 32.0f;
    if (z > kMaxZoom) z = kMaxZoom;

    if (cont_) {
        float cur = (doc_.w > 0) ? ContPageW() / (float)doc_.w : 1.0f;
        if (cur <= 0.0f) return;
        long np = lround((double)contPct_ * (double)z / (double)cur);
        ContUpdateZoom((int)np);
        return;
    }

    // 用双精度计算缩放锚点，深度放大时平移不丢精度、不跳动
    double iw = (double)doc_.w, ih = (double)doc_.h;
    if (doc_.rotation % 180 != 0) std::swap(iw, ih);
    double oldDW = iw * (double)zoom_;
    double oldDH = ih * (double)zoom_;
    double ccx = (double)rcCanvas_.left + (double)(rcCanvas_.right - rcCanvas_.left) / 2.0;
    double ccy = (double)rcCanvas_.top + (double)(rcCanvas_.bottom - rcCanvas_.top) / 2.0;
    double oldCX = ccx + panX_;
    double oldCY = ccy + panY_;
    double nx = oldDW > 0.0 ? ((double)anchor.x - (oldCX - oldDW / 2.0)) / oldDW : 0.5;
    double ny = oldDH > 0.0 ? ((double)anchor.y - (oldCY - oldDH / 2.0)) / oldDH : 0.5;

    zoom_ = z;
    fit_ = false;

    double dw = iw * (double)zoom_;
    double dh = ih * (double)zoom_;
    panX_ = ((double)anchor.x - nx * dw + dw / 2.0) - ccx;
    panY_ = ((double)anchor.y - ny * dh + dh / 2.0) - ccy;
    ClampPan();
    ScheduleVectorUpgrade();
    ScheduleDisplayCache();
}

// 单页 PDF 是矢量页：初始按 1600px 栅格化够浏览用，放大后按当前显示像素
// 延迟重渲染一份高分辨率位图替换，保证继续放大时文字/线条仍然清晰。
void ViewerApp::ScheduleVectorUpgrade() {
    if (!doc_.Valid() || doc_.codec != Codec::Pdf || cont_) return;
    if (!hqTimer_) hqTimer_ = SetTimer(hwnd_, 4, 160, nullptr);
}

void ViewerApp::UpgradeVectorResolution() {
    if (!doc_.Valid() || doc_.codec != Codec::Pdf || cont_ || doc_.path.empty()) return;
    const double dispW = std::fabs((double)doc_.w * (double)zoom_);
    const double dispH = std::fabs((double)doc_.h * (double)zoom_);
    const double needLong = std::max(dispW, dispH);
    const int curLong = std::max(doc_.w, doc_.h);
    if (curLong <= 0 || needLong <= curLong * 1.08) return;

    // 单页位图上限：约 32MP 且最长边不超过 7600px，避免极端放大占满内存
    const double aspect = (double)curLong / std::max(1, std::min(doc_.w, doc_.h));
    double capLong = std::sqrt(32.0e6 * aspect);
    if (capLong > 7600.0) capLong = 7600.0;
    int target = (int)std::ceil(needLong * 1.03);
    if (target > (int)capLong) target = (int)capLong;
    if (target <= (int)(curLong * 1.08)) return;

    const std::wstring path = doc_.path;
    const int page = doc_.pageIndex;
    DIB32 d;
    int pc = 0;
    if (!DecodePdfFile(path, d, target, page, &pc)) return;
    if (!doc_.Valid() || doc_.path != path || doc_.pageIndex != page || cont_) return;
    const int oldW = doc_.w;
    if (!doc_.ReplacePixels(std::move(d))) return;
    // 保持屏幕上显示尺寸不变：源图变清晰了，对应显示比例等比缩小
    if (oldW > 0 && doc_.w > 0) zoom_ *= (float)oldW / (float)doc_.w;
    Invalidate();
}

// ---------------- 大图显示缓存 ----------------
void ViewerApp::ReleaseDisplayCache() {
    if (dispCache_) {
        delete dispCache_;
        dispCache_ = nullptr;
    }
    dispCachePx_.clear();
    dispCachePx_.shrink_to_fit();
    dispCacheGen_ = 0;
    dispCacheW_ = dispCacheH_ = 0;
}

void ViewerApp::ScheduleDisplayCache() {
    if (!doc_.Valid() || cont_) return;
    if (cad_) {
        // CAD 缩放后去抖：连续滚轮期间不重画几十万图元，停手后立即后台重建清晰缓存；
        // 去抖窗口缩短到 60ms，配合后台可中断重绘，放大/缩小后清晰画面出现更快
        if (hqTimer_) KillTimer(hwnd_, 4);
        hqTimer_ = SetTimer(hwnd_, 4, 60, nullptr);
        return;
    }
    if (!cfg_.zoomHq) return;
    if (!hqTimer_) hqTimer_ = SetTimer(hwnd_, 4, 160, nullptr);
}

void ViewerApp::BuildDisplayCache() {
    if (!doc_.Valid() || cad_ || cont_ || !doc_.bmp || !cfg_.zoomHq || zoom_ <= 0) {
        if (dispCache_) ReleaseDisplayCache();
        return;
    }
    const long long srcPx = (long long)doc_.w * (long long)doc_.h;
    // 小图本身重绘很快，不做缓存
    if (srcPx < 4LL * 1000 * 1000 || zoom_ >= 0.85f || zoom_ > 2.0f) {
        if (dispCache_) ReleaseDisplayCache();
        return;
    }
    int tw = (int)llround((double)doc_.w * (double)zoom_);
    int th = (int)llround((double)doc_.h * (double)zoom_);
    if (tw < 16 || th < 16) {
        if (dispCache_) ReleaseDisplayCache();
        return;
    }
    // 缓存上限约 8MP、最长边 4096，既明显小于原图又不占太多内存
    const long long kMaxPx = 8LL * 1000 * 1000;
    double cap = 1.0;
    long long tp = (long long)tw * (long long)th;
    if (tp > kMaxPx) cap = std::min(cap, std::sqrt((double)kMaxPx / (double)tp));
    int mx = std::max(tw, th);
    if (mx > 4096) cap = std::min(cap, 4096.0 / (double)mx);
    if (cap < 1.0) {
        tw = std::max(1, (int)llround(tw * cap));
        th = std::max(1, (int)llround(th * cap));
    }
    if ((long long)tw * th >= srcPx * 92 / 100) {
        if (dispCache_) ReleaseDisplayCache();
        return;
    }
    if (dispCache_ && dispCacheGen_ == doc_.generation && dispCacheW_ == tw && dispCacheH_ == th)
        return;

    const std::vector<BYTE>& px = doc_.Pixels();
    const int stride = doc_.PixelStride();
    const int sw = doc_.w, sh = doc_.h;
    if (stride <= 0 || px.size() < (size_t)stride * (size_t)sh) return;

    std::vector<BYTE> dst((size_t)tw * (size_t)th * 4);
    // 区域平均（盒式滤波）：预乘 alpha 下直接按通道取均值即可，缩小时不闪烁不出锯齿
    for (int y = 0; y < th; ++y) {
        int y0 = (int)((long long)y * sh / th);
        int y1 = (int)((long long)(y + 1) * sh / th);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        BYTE* drow = dst.data() + (size_t)y * (size_t)tw * 4;
        for (int x = 0; x < tw; ++x) {
            int x0 = (int)((long long)x * sw / tw);
            int x1 = (int)((long long)(x + 1) * sw / tw);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            unsigned long long sb = 0, sg = 0, sr = 0, sa = 0, cnt = 0;
            for (int sy = y0; sy < y1; ++sy) {
                const BYTE* srow = px.data() + (size_t)sy * (size_t)stride + (size_t)x0 * 4;
                for (int sx = x0; sx < x1; ++sx, srow += 4) {
                    sb += srow[0]; sg += srow[1]; sr += srow[2]; sa += srow[3];
                    ++cnt;
                }
            }
            if (!cnt) cnt = 1;
            BYTE* d = drow + (size_t)x * 4;
            d[0] = (BYTE)(sb / cnt);
            d[1] = (BYTE)(sg / cnt);
            d[2] = (BYTE)(sr / cnt);
            d[3] = (BYTE)(sa / cnt);
        }
    }

    ReleaseDisplayCache();
    dispCachePx_ = std::move(dst);
    dispCache_ = new Gdiplus::Bitmap(tw, th, tw * 4, PixelFormat32bppPARGB, dispCachePx_.data());
    if (!dispCache_ || dispCache_->GetLastStatus() != Gdiplus::Ok) {
        ReleaseDisplayCache();
        return;
    }
    dispCacheGen_ = doc_.generation;
    dispCacheW_ = tw;
    dispCacheH_ = th;
    InvalidateCanvas();
}

void ViewerApp::ReleaseCadCache() {
    if (cadCache_) {
        delete cadCache_;
        cadCache_ = nullptr;
    }
    cadCacheScene_ = nullptr;
    cadCacheW_ = cadCacheH_ = 0;
    cadCacheZoom_ = 0.0f;
    cadCacheView_ = false;
    cadCachePanX_ = cadCachePanY_ = 0.0f;
}

void ViewerApp::CancelCadRender() {
    {
        std::lock_guard<std::mutex> lk(cadRenderMu_);
        cadRenderJob_ = false;
        cadRenderScene_.reset();
        cadRenderCancel_.store(true, std::memory_order_relaxed);
        ++cadRenderJobGen_;
    }
    cadCachePending_ = false;
    cadCacheWantZoom_ = 0.0f;
    cadCacheWantView_ = false;
    cadCacheWantPanX_ = cadCacheWantPanY_ = 0.0f;
    cadCacheWantW_ = cadCacheWantH_ = 0;
    {
        std::lock_guard<std::mutex> lk(cadResultMu_);
        if (cadRenderResult_.bmp) delete cadRenderResult_.bmp;
        cadRenderResult_ = {};
    }
}

void ViewerApp::StopCadRender() {
    {
        std::lock_guard<std::mutex> lk(cadRenderMu_);
        cadRenderStop_ = true;
        cadRenderJob_ = false;
        cadRenderCancel_.store(true, std::memory_order_relaxed);
    }
    cadRenderCv_.notify_all();
    if (cadRenderThread_.joinable()) cadRenderThread_.join();
    CancelCadRender();
}

void ViewerApp::RequestCadCache(float cacheZoom, int bw, int bh, bool viewMode, float panX,
                                float panY) {
    if (!cad_ || !hwnd_) return;
    {
        std::lock_guard<std::mutex> lk(cadRenderMu_);
        if (!cadRenderThread_.joinable()) {
            cadRenderThread_ = std::thread(&ViewerApp::CadCacheWorkerMain, this);
        }
        cadRenderScene_ = cad_;
        cadRenderZoom_ = cacheZoom;
        // bw/bh 是目标位图的最终像素尺寸（整图缓存：base*zoom；视口缓存：画布+留边）
        cadRenderBaseW_ = bw;
        cadRenderBaseH_ = bh;
        cadRenderView_ = viewMode;
        cadRenderPanX_ = panX;
        cadRenderPanY_ = panY;
        // 通知后台：正在渲染的旧缩放/旧平移结果已过期，尽快退出
        cadRenderCancel_.store(true, std::memory_order_relaxed);
        ++cadRenderJobGen_;
        cadRenderJob_ = true;
    }
    cadCacheWantZoom_ = cacheZoom;
    cadCacheWantView_ = viewMode;
    cadCacheWantPanX_ = panX;
    cadCacheWantPanY_ = panY;
    cadCacheWantW_ = bw;
    cadCacheWantH_ = bh;
    cadCachePending_ = true;
    cadRenderCv_.notify_one();
}

void ViewerApp::CadCacheWorkerMain() {
    for (;;) {
        std::shared_ptr<CadScene> scene;
        float cz = 1.0f;
        int bw = 0, bh = 0;
        bool viewMode = false;
        float panX = 0.0f, panY = 0.0f;
        uint64_t gen = 0;
        {
            std::unique_lock<std::mutex> lk(cadRenderMu_);
            cadRenderCv_.wait(lk, [&] { return cadRenderStop_ || cadRenderJob_; });
            if (cadRenderStop_) break;
            cadRenderJob_ = false;
            scene = cadRenderScene_;
            cz = cadRenderZoom_;
            bw = cadRenderBaseW_;
            bh = cadRenderBaseH_;
            viewMode = cadRenderView_;
            panX = cadRenderPanX_;
            panY = cadRenderPanY_;
            gen = cadRenderJobGen_;
            // 已取出当前最新任务，开始渲染前清掉取消标记；渲染途中有新请求会再次置位
            cadRenderCancel_.store(false, std::memory_order_relaxed);
        }
        if (!scene || bw <= 0 || bh <= 0 || !(cz > 0.0f)) continue;
        const int cw = bw, ch = bh;
        if (cw < 8 || ch < 8) continue;
        Gdiplus::Bitmap* nb = new Gdiplus::Bitmap(cw, ch, PixelFormat32bppPARGB);
        if (!nb || nb->GetLastStatus() != Gdiplus::Ok) {
            delete nb;
            nb = nullptr;
        } else {
            Gdiplus::Graphics gg(nb);
            gg.Clear(Gdiplus::Color(255, 0, 0, 0));
            if (viewMode) {
                // 视口快照：场景原点落在位图内的位置由当时 pan 决定，整张位图按当前缩放 1:1 呈现
                gg.TranslateTransform((Gdiplus::REAL)(cw / 2.0f + panX),
                                      (Gdiplus::REAL)(ch / 2.0f + panY));
                // 高倍视口渲染：把屏幕范围换算成世界坐标裁剪框，只画视口内的图元/块，
                // 避免每次缩放都遍历整张图纸的几十万图元；并支持被新缩放中断。
                double scx = 0, scy = 0, ssc = 1.0;
                CadSceneInfo(*scene, &scx, &scy, &ssc, nullptr, nullptr);
                const double k = ssc * (double)cz;
                if (k > 1e-12) {
                    const double pad = 6.0 / k;  // 6px 留边，避免边缘粗线/文字被裁
                    const double wx0 = scx + (0.0 - (cw / 2.0 + (double)panX)) / k - pad;
                    const double wx1 = scx + ((double)cw - (cw / 2.0 + (double)panX)) / k + pad;
                    const double wyTop = scy - (0.0 - (ch / 2.0 + (double)panY)) / k + pad;
                    const double wyBot = scy - ((double)ch - (ch / 2.0 + (double)panY)) / k - pad;
                    PaintCadSceneView(gg, *scene, cz, wx0, wyBot, wx1, wyTop, &cadRenderCancel_);
                } else {
                    PaintCadScene(gg, *scene, cz);
                }
            } else {
                gg.TranslateTransform((Gdiplus::REAL)(cw / 2.0f), (Gdiplus::REAL)(ch / 2.0f));
                PaintCadScene(gg, *scene, cz);
            }
        }
        bool stale = false;
        {
            std::lock_guard<std::mutex> lk(cadRenderMu_);
            if (cadRenderStop_) {
                delete nb;
                break;
            }
            if (cadRenderCancel_.load(std::memory_order_relaxed) || !nb || cadRenderJob_ ||
                cadRenderJobGen_ != gen)
                stale = true;
        }
        if (stale) {
            delete nb;
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(cadResultMu_);
            if (cadRenderResult_.bmp) delete cadRenderResult_.bmp;
            cadRenderResult_.bmp = nb;
            cadRenderResult_.scene = scene;
            cadRenderResult_.zoom = cz;
            cadRenderResult_.w = cw;
            cadRenderResult_.h = ch;
            cadRenderResult_.view = viewMode;
            cadRenderResult_.panX = panX;
            cadRenderResult_.panY = panY;
        }
        if (hwnd_) PostMessageW(hwnd_, WM_APP + 51, 0, 0);
    }
}

void ViewerApp::ApplyCadCacheResult() {
    CadRenderResult res;
    {
        std::lock_guard<std::mutex> lk(cadResultMu_);
        res = cadRenderResult_;
        cadRenderResult_ = {};
    }
    if (!res.bmp) return;
    bool sameView = res.view == cadCacheWantView_ && res.w == cadCacheWantW_ &&
                    res.h == cadCacheWantH_;
    if (res.view) {
        sameView = sameView && std::fabs((double)res.panX - (double)cadCacheWantPanX_) <= 0.5 &&
                   std::fabs((double)res.panY - (double)cadCacheWantPanY_) <= 0.5;
    }
    bool match = cad_ && res.scene == cad_ && doc_.Valid() && !cont_ && sameView &&
                 std::fabs((double)res.zoom - (double)cadCacheWantZoom_) <=
                     1e-5 * std::max(1.0, (double)cadCacheWantZoom_);
    if (!match) {
        delete res.bmp;
        return;
    }
    if (cadCache_) delete cadCache_;
    cadCache_ = res.bmp;
    cadCacheScene_ = cad_.get();
    cadCacheW_ = res.w;
    cadCacheH_ = res.h;
    cadCacheZoom_ = res.zoom;
    cadCacheView_ = res.view;
    cadCachePanX_ = res.panX;
    cadCachePanY_ = res.panY;
    cadCachePending_ = false;
    InvalidateCanvas();
}

void ViewerApp::BuildCadCache() {
    if (!cad_ || !doc_.Valid() || !doc_.bmp || cont_ || zoom_ <= 0) {
        if (cadCache_) ReleaseCadCache();
        return;
    }
    const int baseW = doc_.w, baseH = doc_.h;
    if (baseW <= 0 || baseH <= 0) {
        if (cadCache_) ReleaseCadCache();
        return;
    }
    // 常规缩放缓存整张场景（上限约 6MP、最长边 4096）。
    // 放大到整图缓存放不下时，改为按“当前视口 + 留边”以当前缩放的矢量分辨率渲染快照：
    // 位图与屏幕像素 1:1，不做上采样，因此再大的缩放倍率放大后依然清晰。
    const long long kMaxPx = 6LL * 1000 * 1000;
    const int kMaxLong = 4096;
    const double dz = (double)zoom_;
    const double dispW = (double)baseW * dz;
    const double dispH = (double)baseH * dz;
    bool viewMode = false;
    float cacheZoom = (float)dz;
    int bw = 0, bh = 0;
    float panCacheX = 0.0f, panCacheY = 0.0f;
    if (dispW > (double)kMaxLong || dispH > (double)kMaxLong ||
        dispW * dispH > (double)kMaxPx) {
        int cw = rcCanvas_.right - rcCanvas_.left;
        int ch = rcCanvas_.bottom - rcCanvas_.top;
        if (cw < 8 || ch < 8) return;
        // 四周多渲染一屏边距（上限 512px），小幅平移/拖动时仍完全覆盖，不露黑边
        const int margin = std::min(512, std::max(cw, ch) / 2);
        viewMode = true;
        bw = cw + 2 * margin;
        bh = ch + 2 * margin;
        cacheZoom = (float)dz;
        panCacheX = (float)panX_;
        panCacheY = (float)panY_;
    } else {
        bw = (int)llround((double)baseW * (double)cacheZoom);
        bh = (int)llround((double)baseH * (double)cacheZoom);
    }
    if (bw < 8 || bh < 8) {
        if (cadCache_) ReleaseCadCache();
        return;
    }
    const bool sameCache =
        cadCache_ && cadCacheScene_ == cad_.get() && cadCacheView_ == viewMode &&
        cadCacheW_ == bw && cadCacheH_ == bh &&
        std::fabs(cadCacheZoom_ - cacheZoom) <= 1e-5f * std::max(1.0f, cacheZoom) &&
        (!viewMode || (std::fabs(cadCachePanX_ - panCacheX) <= 0.05f &&
                       std::fabs(cadCachePanY_ - panCacheY) <= 0.05f));
    if (sameCache) return;

    // 已有缓存时异步按新缩放重建：交互期间先拉伸旧缓存保持流畅，停手后再替换清晰版本
    if (cadCache_ && cadCacheScene_ == cad_.get() && hwnd_) {
        if (cadCachePending_ && cadCacheWantView_ == viewMode && cadCacheWantW_ == bw &&
            cadCacheWantH_ == bh &&
            std::fabs(cadCacheWantZoom_ - cacheZoom) <= 1e-5f * std::max(1.0f, cacheZoom) &&
            (!viewMode || (std::fabs(cadCacheWantPanX_ - panCacheX) <= 0.05f &&
                           std::fabs(cadCacheWantPanY_ - panCacheY) <= 0.05f)))
            return;
        RequestCadCache(cacheZoom, bw, bh, viewMode, panCacheX, panCacheY);
        return;
    }

    Gdiplus::Bitmap* nb = new Gdiplus::Bitmap(bw, bh, PixelFormat32bppPARGB);
    if (!nb || nb->GetLastStatus() != Gdiplus::Ok) {
        delete nb;
        return;
    }
    {
        Gdiplus::Graphics gg(nb);
        gg.Clear(Gdiplus::Color(255, 0, 0, 0));
        if (viewMode) {
            // 首次打开（还没有缓存）时也和后台 worker 走同一套视口渲染：
            // 按当前 pan 定位场景并只画视口内图元，避免首次打开全量绘制卡顿，
            // 且与后台重建出的视口快照保持完全一致。
            gg.TranslateTransform((Gdiplus::REAL)(bw / 2.0f + panCacheX),
                                  (Gdiplus::REAL)(bh / 2.0f + panCacheY));
            double scx = 0, scy = 0, ssc = 1.0;
            CadSceneInfo(*cad_, &scx, &scy, &ssc, nullptr, nullptr);
            const double k = ssc * (double)cacheZoom;
            if (k > 1e-12) {
                const double pad = 6.0 / k;
                const double wx0 = scx + (0.0 - (bw / 2.0 + (double)panCacheX)) / k - pad;
                const double wx1 = scx + ((double)bw - (bw / 2.0 + (double)panCacheX)) / k + pad;
                const double wyTop = scy - (0.0 - (bh / 2.0 + (double)panCacheY)) / k + pad;
                const double wyBot = scy - ((double)bh - (bh / 2.0 + (double)panCacheY)) / k - pad;
                PaintCadSceneView(gg, *cad_, cacheZoom, wx0, wyBot, wx1, wyTop, nullptr);
            } else {
                PaintCadScene(gg, *cad_, cacheZoom);
            }
        } else {
            gg.TranslateTransform((Gdiplus::REAL)(bw / 2.0f), (Gdiplus::REAL)(bh / 2.0f));
            PaintCadScene(gg, *cad_, cacheZoom);
        }
    }
    ReleaseCadCache();
    cadCache_ = nb;
    cadCacheScene_ = cad_.get();
    cadCacheW_ = bw;
    cadCacheH_ = bh;
    cadCacheZoom_ = cacheZoom;
    cadCacheView_ = viewMode;
    cadCachePanX_ = panCacheX;
    cadCachePanY_ = panCacheY;
    cadCacheWantZoom_ = cacheZoom;
    cadCacheWantView_ = viewMode;
    cadCacheWantPanX_ = panCacheX;
    cadCacheWantPanY_ = panCacheY;
    cadCacheWantW_ = bw;
    cadCacheWantH_ = bh;
    cadCachePending_ = false;
    InvalidateCanvas();
}

void ViewerApp::ClearCad() {
    CancelCadRender();
    ReleaseCadCache();
    cad_.reset();
    cadMeasureOn_ = false;
    cadMeasure_.clear();
    cadSnapActive_ = false;
    cadHasCur_ = false;
    cadHover_ = 0;
    SetRectEmpty(&rcCadBar_);
    for (int i = 0; i < 6; ++i) SetRectEmpty(&rcCadBtn_[i]);
}

bool ViewerApp::CadScreenToWorld(int x, int y, double& wx, double& wy) const {
    if (!cad_) return false;
    double cx = 0, cy = 0, sc = 1;
    int bw = 0, bh = 0;
    CadSceneInfo(*cad_, &cx, &cy, &sc, &bw, &bh);
    double ccx = (double)rcCanvas_.left + (double)(rcCanvas_.right - rcCanvas_.left) / 2.0 + panX_;
    double ccy = (double)rcCanvas_.top + (double)(rcCanvas_.bottom - rcCanvas_.top) / 2.0 + panY_;
    double dx = (double)x - ccx;
    double dy = (double)y - ccy;
    if (doc_.rotation) {
        double a = -doc_.rotation * 3.14159265358979323846 / 180.0;
        double ca = cos(a), sa = sin(a);
        double rx = dx * ca - dy * sa, ry = dx * sa + dy * ca;
        dx = rx;
        dy = ry;
    }
    double k = sc * zoom_;
    if (k < 1e-12) return false;
    wx = cx + dx / k;
    wy = cy - dy / k;
    return true;
}

bool ViewerApp::CadWorldToScreen(double wx, double wy, float& sx, float& sy) const {
    if (!cad_) return false;
    double cx = 0, cy = 0, sc = 1;
    int bw = 0, bh = 0;
    CadSceneInfo(*cad_, &cx, &cy, &sc, &bw, &bh);
    double ccx = (double)rcCanvas_.left + (double)(rcCanvas_.right - rcCanvas_.left) / 2.0 + panX_;
    double ccy = (double)rcCanvas_.top + (double)(rcCanvas_.bottom - rcCanvas_.top) / 2.0 + panY_;
    double k = sc * zoom_;
    double dx = (wx - cx) * k;
    double dy = -(wy - cy) * k;
    if (doc_.rotation) {
        double a = doc_.rotation * 3.14159265358979323846 / 180.0;
        double ca = cos(a), sa = sin(a);
        double rx = dx * ca - dy * sa, ry = dx * sa + dy * ca;
        dx = rx;
        dy = ry;
    }
    sx = (float)(ccx + dx);
    sy = (float)(ccy + dy);
    return true;
}

int ViewerApp::CadHitTest(int x, int y) const {
    if (!cad_) return 0;
    POINT p{x, y};
    for (int i = 0; i < 6; ++i)
        if (PtInRect(&rcCadBtn_[i], p)) return i + 1;
    return 0;
}

void ViewerApp::CadActivate(int idx) {
    if (!cad_ || !doc_.Valid()) return;
    POINT center{(rcCanvas_.left + rcCanvas_.right) / 2, (rcCanvas_.top + rcCanvas_.bottom) / 2};
    switch (idx) {
        case 1: SetZoom(zoom_ * 1.25f, center); break;
        case 2: SetZoom(zoom_ / 1.25f, center); break;
        case 3: FitView(); Invalidate(); break;
        case 4: SetZoom(1.0f, center); break;
        case 5:
            cadMeasureOn_ = !cadMeasureOn_;
            if (!cadMeasureOn_) { cadMeasure_.clear(); cadSnapActive_ = false; }
            Invalidate();
            break;
        case 6:
            cadMeasure_.clear();
            cadSnapActive_ = false;
            Invalidate();
            break;
        default: break;
    }
}

void ViewerApp::ClampPan() {
    if (cont_) {
        ContClampScroll();
        return;
    }
    double iw = (double)doc_.w;
    double ih = (double)doc_.h;
    if (doc_.rotation % 180 != 0) std::swap(iw, ih);
    double dw = iw * (double)zoom_;
    double dh = ih * (double)zoom_;
    double cw = (double)(rcCanvas_.right - rcCanvas_.left);
    double ch = (double)(rcCanvas_.bottom - rcCanvas_.top);
    double mx = (dw - cw) / 2.0;
    double my = (dh - ch) / 2.0;
    if (cad_) {
        // CAD 会按文件保存的视口（VPORT）停在非居中位置，且深倍率下需要在画布外留白查看；
        // 允许平移量放宽到“至少保留约 1/4 画面可见”，否则打开后第一次缩放/拖动会被
        // 强制拉回居中，出现视图跳变、放大后目标区域跑出屏幕（显示不完整/黑屏）。
        mx = std::max(mx, (cw + dw) * 0.5 - dw * 0.25);
        my = std::max(my, (ch + dh) * 0.5 - dh * 0.25);
    } else {
        if (mx < 0) mx = 0;
        if (my < 0) my = 0;
    }
    if (panX_ > mx) panX_ = mx;
    if (panX_ < -mx) panX_ = -mx;
    if (panY_ > my) panY_ = my;
    if (panY_ < -my) panY_ = -my;
}

// ==================== 连续阅读（多页 PDF 竖排） ====================

void ViewerApp::ContClear() {
    for (auto& kv : contPages_) {
        delete kv.second->bmp;
        delete kv.second;
    }
    contPages_.clear();
    contPending_.clear();
    if (contTimer_) {
        KillTimer(hwnd_, 3);
        contTimer_ = 0;
    }
    contRenderW_ = 0;
}

void ViewerApp::ContReload() {
    ContClear();
    contScroll_ = 0.0f;
    contPanX_ = 0.0f;
    contPct_ = 100;
    contPixPage_ = doc_.pageIndex;
    cont_ = doc_.Valid() && doc_.codec == Codec::Pdf && doc_.pageCount > 1;
    zoom_ = 1.0f;
    fit_ = true;
    panX_ = panY_ = 0.0f;
}

float ViewerApp::ContGap() const { return SF(16); }
float ViewerApp::ContTop() const { return SF(20); }

float ViewerApp::ContPageW() const {
    float cw = (float)(rcCanvas_.right - rcCanvas_.left) - SF(56);
    if (cw < SF(160)) cw = SF(160);
    return cw * (float)contPct_ / 100.0f;
}

float ViewerApp::ContPageH() const {
    if (!doc_.Valid() || doc_.w <= 0) return 0.0f;
    return ContPageW() * (float)doc_.h / (float)doc_.w;
}

float ViewerApp::ContContentH() const {
    int n = doc_.pageCount;
    if (n <= 0) return 0.0f;
    return ContTop() * 2.0f + n * ContPageH() + (n - 1) * ContGap();
}

float ViewerApp::ContMaxScroll() const {
    float view = (float)(rcCanvas_.bottom - rcCanvas_.top);
    float m = ContContentH() - view;
    return m > 0.0f ? m : 0.0f;
}

float ViewerApp::ContPageY(int page) const {
    return ContTop() + page * (ContPageH() + ContGap()) - contScroll_;
}

void ViewerApp::ContClampScroll() {
    float m = ContMaxScroll();
    if (contScroll_ < 0.0f) contScroll_ = 0.0f;
    if (contScroll_ > m) contScroll_ = m;
    ContClampPan();
}

// 放大到超过画布宽度时允许左右拖动
void ViewerApp::ContClampPan() {
    float cw = (float)(rcCanvas_.right - rcCanvas_.left) - SF(24);
    float over = (ContPageW() - cw) / 2.0f;
    if (over < 0.0f) over = 0.0f;
    if (contPanX_ > over) contPanX_ = over;
    if (contPanX_ < -over) contPanX_ = -over;
}

void ViewerApp::ContSyncPage() {
    if (!cont_) return;
    float step = ContPageH() + ContGap();
    if (step <= 0.0f) return;
    int p = (int)std::floor(((float)contScroll_ + (float)(rcCanvas_.bottom - rcCanvas_.top) * 0.40f -
                             ContTop()) / step);
    if (p < 0) p = 0;
    if (p >= doc_.pageCount) p = doc_.pageCount - 1;
    if (p != doc_.pageIndex) {
        doc_.pageIndex = p;
        ApplyTitle();
        EnsureVisible(p);
        if (sidebar_) InvalidateRect(hwnd_, &rcSide_, FALSE);  // 左栏页码高亮实时跟随
    }
}

void ViewerApp::ContJumpTo(int page) {
    if (!cont_) return;
    if (page < 0) page = 0;
    if (page >= doc_.pageCount) page = doc_.pageCount - 1;
    contScroll_ = page * (ContPageH() + ContGap());
    ContClampScroll();
    ContSyncPage();
    doc_.pageIndex = page;
    EnsureVisible(page);
    ApplyTitle();
    Invalidate();
}

void ViewerApp::ContScrollBy(float dy) {
    if (!cont_) return;
    contScroll_ += dy;
    ContClampScroll();
    ContSyncPage();
    InvalidateCanvas();
}

void ViewerApp::ContUpdateZoom(int pct) {
    if (!cont_) return;
    if (pct < 25) pct = 25;
    if (pct > 400) pct = 400;
    // 以视口顶部所在的页内位置为锚点，缩放后仍停在同一处
    float oldStep = ContPageH() + ContGap();
    float anchor = oldStep > 0.0f ? contScroll_ / oldStep : 0.0f;
    contPct_ = pct;
    float newStep = ContPageH() + ContGap();
    contScroll_ = anchor * newStep;
    if (contPct_ <= 100) contPanX_ = 0.0f;
    ContClampScroll();
    zoom_ = (doc_.w > 0) ? ContPageW() / (float)doc_.w : 1.0f;
    ContSyncPage();
    Invalidate();
}

void ViewerApp::ContRequest(int page) {
    if (!cont_) return;
    if (page < 0 || page >= doc_.pageCount) return;
    if (contPages_.find(page) != contPages_.end()) return;
    if (std::find(contPending_.begin(), contPending_.end(), page) != contPending_.end()) return;
    if (contPending_.size() >= 8) return;
    contPending_.push_back(page);
    if (!contTimer_) contTimer_ = SetTimer(hwnd_, 3, 15, nullptr);
}

void ViewerApp::ContTick() {
    if (!cont_) {
        if (contTimer_) {
            KillTimer(hwnd_, 3);
            contTimer_ = 0;
        }
        return;
    }
    int targetW = (int)ContPageW();
    if (targetW < 120) targetW = 120;
    if (targetW > 10000) targetW = 10000;
    if (contRenderW_ == 0) contRenderW_ = targetW;

    // 每页的栅格化像素：随缩放比例提高；按 32MP 总像素和 8000 最长边兜底，
    // 保证放大后矢量文字/线条清晰，又不至于单页占掉几百 MB。
    int longEdge = (int)std::max(ContPageW(), ContPageH());
    if (longEdge < 160) longEdge = 160;
    {
        double hi = std::max(ContPageW(), ContPageH());
        double lo = std::max(1.0f, std::min(ContPageW(), ContPageH()));
        double capEdge = std::sqrt(32.0e6 * (hi / lo));
        if (capEdge > 8000.0) capEdge = 8000.0;
        if (longEdge > (int)capEdge) longEdge = (int)capEdge;
        if (longEdge < 160) longEdge = 160;
    }

    // 每次只渲染一页，滚动/缩放时不卡
    while (!contPending_.empty()) {
        int pg = contPending_.front();
        contPending_.pop_front();
        if (pg < 0 || pg >= doc_.pageCount) continue;
        if (contPages_.find(pg) != contPages_.end()) continue;

        DIB32 d;
        if (!DecodePageThumb(doc_.path, doc_.codec, pg, d, longEdge)) continue;

        auto* cp = new ContPage();
        cp->px = std::move(d.bits);
        cp->bmp = new Gdiplus::Bitmap(d.w, d.h, d.stride, PixelFormat32bppPARGB, cp->px.data());
        if (!cp->bmp || cp->bmp->GetLastStatus() != Gdiplus::Ok) {
            delete cp->bmp;
            delete cp;
            continue;
        }
        contPages_[pg] = cp;
        break;
    }

    // 只留视口附近的页，远处的扔掉省内存；高倍率下页面位图很大，只保留相邻页
    float step = ContPageH() + ContGap();
    int cur = step > 0.0f ? (int)(contScroll_ / step) : 0;
    int keep = (longEdge > 3000) ? 1 : 3;
    for (auto it = contPages_.begin(); it != contPages_.end();) {
        if (it->first < cur - keep || it->first > cur + keep) {
            delete it->second->bmp;
            delete it->second;
            it = contPages_.erase(it);
        } else {
            ++it;
        }
    }

    if (contPending_.empty() && contTimer_) {
        KillTimer(hwnd_, 3);
        contTimer_ = 0;
    }
    InvalidateRect(hwnd_, &rcCanvas_, FALSE);
}

void ViewerApp::EnsureCurrentPagePixels() {
    if (!cont_ || !doc_.Valid() || doc_.pageCount <= 1) return;
    if (doc_.pageIndex == contPixPage_) return;
    if (doc_.LoadPage(doc_.pageIndex)) contPixPage_ = doc_.pageIndex;
}

ThumbInfo* ViewerApp::GetThumb(int index) {
    if (index < 0 || index >= (int)files_.size()) return nullptr;
    auto it = thumbs_.find(files_[index].path);
    return it == thumbs_.end() ? nullptr : it->second;
}

void ViewerApp::RequestThumb(int index) {
    if (index < 0 || index >= (int)files_.size()) return;
    if (GetThumb(index)) return;
    {
        // 设置里关掉「缩略图预览」的格式不排队解码，免得每帧都白试一次
        int ti = ThumbPreviewIndex(files_[index].path);
        if (ti >= 0 && !cfg_.thumbPrev[ti]) return;
    }
    if (std::find(pendingThumbs_.begin(), pendingThumbs_.end(), index) != pendingThumbs_.end()) return;
    if (pendingThumbs_.size() > 24) return;
    pendingThumbs_.push_back(index);
}

ThumbInfo* ViewerApp::GetPageThumb(int page) {
    auto it = pageThumbs_.find(page);
    return it == pageThumbs_.end() ? nullptr : it->second;
}

void ViewerApp::RequestPageThumb(int page) {
    if (!PagesMode()) return;
    if (page < 0 || page >= doc_.pageCount) return;
    if (GetPageThumb(page)) return;
    if (std::find(pendingPages_.begin(), pendingPages_.end(), page) != pendingPages_.end()) return;
    if (pendingPages_.size() > 24) return;
    pendingPages_.push_back(page);
}

void ViewerApp::OnThumbTick() {
    thumbPosted_ = false;
    int budget = 4;
    bool made = false;
    while (!pendingThumbs_.empty() && budget-- > 0) {
        int idx = pendingThumbs_.front();
        pendingThumbs_.pop_front();
        if (idx < 0 || idx >= (int)files_.size()) continue;
        if (GetThumb(idx)) continue;
        {
            int ti = ThumbPreviewIndex(files_[idx].path);
            if (ti >= 0 && !cfg_.thumbPrev[ti]) continue;
        }

        DIB32 d;
        if (!DecodeAnyFile(files_[idx].path, d, S(48) * 3)) {
            // 内置解码器啃不动的（RAW/PSB/HEIC…）：先抠文件里自带的大预览图，
            // 再不行才问系统缩略图（要有对应的编解码扩展）
            bool emb = DecodeEmbeddedPreview(files_[idx].path, d, S(48) * 3);
            bool sh = false;
            if (!emb) sh = ShellThumb(files_[idx].path, S(48) * 3, d);
            if (g_mouseLog) {
                FILE* lf = _wfopen(g_mouseLog, L"a");
                if (lf) { fprintf(lf, "THUMBFAIL %ls emb=%d shell=%d\n", files_[idx].path.c_str(), emb ? 1 : 0, sh ? 1 : 0); fclose(lf); }
            }
            if (!emb && !sh) continue;
        }

        auto* t = new ThumbInfo();
        t->w = d.w;
        t->h = d.h;
        t->px = std::move(d.bits);
        t->bmp = new Gdiplus::Bitmap(d.w, d.h, d.stride, PixelFormat32bppPARGB, t->px.data());
        if (!t->bmp || t->bmp->GetLastStatus() != Gdiplus::Ok) {
            delete t->bmp;
            delete t;
            continue;
        }
        thumbs_[files_[idx].path] = t;
        made = true;
    }
    // 多页文档的页码缩略图：一页一张，按可见顺序慢慢补（每帧只补一张，滚动不顿）
    if (PagesMode()) {
        int pbudget = 1;
        while (!pendingPages_.empty() && pbudget-- > 0) {
            int pg = pendingPages_.front();
            pendingPages_.pop_front();
            if (!doc_.Valid() || pg < 0 || pg >= doc_.pageCount) continue;
            if (GetPageThumb(pg)) continue;

            DIB32 d;
            if (!DecodePageThumb(doc_.path, doc_.codec, pg, d, S(48) * 5)) continue;

            auto* t = new ThumbInfo();
            t->w = d.w;
            t->h = d.h;
            t->px = std::move(d.bits);
            t->bmp = new Gdiplus::Bitmap(d.w, d.h, d.stride, PixelFormat32bppPARGB, t->px.data());
            if (!t->bmp || t->bmp->GetLastStatus() != Gdiplus::Ok) {
                delete t->bmp;
                delete t;
                continue;
            }
            pageThumbs_[pg] = t;
            made = true;
        }
    } else {
        pendingPages_.clear();
    }
    if (!made) return;  // 没有新图就别再触发重画，否则会空转
    RECT side = rcSide_;
    InvalidateRect(hwnd_, &side, FALSE);
}

std::wstring ViewerApp::FormatSize(unsigned long long n) const {
    wchar_t buf[64];
    if (n < 1024ull) {
        return std::to_wstring(n) + L" B";
    } else if (n < 1024ull * 1024ull) {
        swprintf(buf, 64, L"%.1f KB", n / 1024.0);
    } else {
        swprintf(buf, 64, L"%.1f MB", n / (1024.0 * 1024.0));
    }
    return buf;
}
// ==================== 动图 ====================

void ViewerApp::ResetAnimation() {
    StopAnimTimer();
    anim_.Close();
    isAnim_ = false;
    animPlaying_ = false;
    animFrame_ = 0;
}

void ViewerApp::StartAnimTimer() {
    if (!isAnim_ || !animPlaying_) return;
    animTimer_ = SetTimer(hwnd_, 1, (UINT)anim_.DelayMs(animFrame_), nullptr);
}

void ViewerApp::StopAnimTimer() {
    if (animTimer_) {
        KillTimer(hwnd_, 1);
        animTimer_ = 0;
    }
}

void ViewerApp::TogglePlay() {
    if (!isAnim_ || !cfg_.multiframe) return;
    animPlaying_ = !animPlaying_;
    if (animPlaying_)
        StartAnimTimer();
    else
        StopAnimTimer();
    Layout();
    Invalidate();
}

void ViewerApp::OnAnimTimer() {
    if (!isAnim_ || !animPlaying_) return;
    int n = anim_.FrameCount();
    if (n <= 1) return;
    animFrame_ = (animFrame_ + 1) % n;
    DIB32 d;
    if (anim_.Decode(animFrame_, d)) doc_.ReplacePixels(std::move(d));
    InvalidateCanvas();
    SetTimer(hwnd_, 1, (UINT)anim_.DelayMs(animFrame_), nullptr);
}

// ==================== EXIF ====================

void ViewerApp::RefreshExif() {
    if (!doc_.Valid()) {
        exif_.clear();
        exifFor_.clear();
        return;
    }
    if (exifFor_ == doc_.path) return;
    exif_ = ReadExif(doc_.path);
    exifFor_ = doc_.path;
}

void ViewerApp::ToggleInfo() {
    if (!doc_.Valid()) return;
    infoOn_ = !infoOn_;
    if (infoOn_) RefreshExif();
    Layout();
    Invalidate();
}

// ==================== 排序 / 文件操作 ====================

void ViewerApp::ApplySort() {
    std::wstring keep = (sel_ >= 0 && sel_ < (int)files_.size()) ? files_[sel_].path : L"";
    int mode = sortMode_;
    bool asc = sortAsc_;
    std::sort(files_.begin(), files_.end(), [mode, asc](const FileItem& a, const FileItem& b) {
        int c = 0;
        if (mode == 1) {
            if (a.size != b.size) c = a.size < b.size ? -1 : 1;
        } else if (mode == 2) {
            if (a.mtime != b.mtime) c = a.mtime < b.mtime ? -1 : 1;
        }
        if (c == 0) c = NatCmp(a.name, b.name);
        return asc ? c < 0 : c > 0;
    });
    if (!keep.empty()) {
        for (size_t i = 0; i < files_.size(); ++i) {
            if (_wcsicmp(files_[i].path.c_str(), keep.c_str()) == 0) {
                sel_ = (int)i;
                break;
            }
        }
    }
    ClampScroll();
}

void ViewerApp::ShowSortMenu(POINT screenPt) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (sortMode_ == 0 ? MF_CHECKED : 0), 1, Tr(L"按名称"));
    AppendMenuW(menu, MF_STRING | (sortMode_ == 1 ? MF_CHECKED : 0), 2, Tr(L"按大小"));
    AppendMenuW(menu, MF_STRING | (sortMode_ == 2 ? MF_CHECKED : 0), 3, Tr(L"按修改时间"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (sortAsc_ ? MF_CHECKED : 0), 4, Tr(L"升序"));
    AppendMenuW(menu, MF_STRING | (!sortAsc_ ? MF_CHECKED : 0), 5, Tr(L"降序"));
    int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN, screenPt.x,
                                  screenPt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    if (cmd == 0) return;
    if (cmd <= 3) sortMode_ = cmd - 1;
    else sortAsc_ = (cmd == 4);
    ApplySort();
    InvalidateSide();
}

void ViewerApp::ShowRowMenu(int index, POINT screenPt) {
    if (index < 0 || index >= (int)files_.size()) return;
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, Tr(L"打开"));
    AppendMenuW(menu, MF_STRING, 2, Tr(L"在资源管理器中显示"));
    AppendMenuW(menu, MF_STRING, 3, Tr(L"复制完整路径"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 4, Tr(L"重命名\tF2"));
    AppendMenuW(menu, MF_STRING, 5, Tr(L"删除到回收站\tDel"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 6, Tr(L"设为桌面壁纸"));
    int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN, screenPt.x,
                                  screenPt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    if (cmd == 0) return;
    const std::wstring path = files_[index].path;
    switch (cmd) {
        case 1: LoadIndex(index); break;
        case 2: RevealInExplorer(path); break;
        case 3: CopyTextToClipboard(hwnd_, path); break;
        case 4: BeginRename(index); break;
        case 5: DeleteFileAt(index); break;
        case 6:
            if (SetWallpaper(path)) MessageBoxW(hwnd_, Tr(L"已设为桌面壁纸。"), Tr(L"3A 全能看图王"),
                                                MB_OK | MB_ICONINFORMATION);
            break;
        default: break;
    }
}

void ViewerApp::DeleteFileAt(int index) {
    if (index < 0 || index >= (int)files_.size()) return;
    std::wstring path = files_[index].path;
    std::wstring msg = Tr(L"确定要把\n") + files_[index].name + Tr(L"\n移到回收站吗？");
    if (MessageBoxW(hwnd_, msg.c_str(), Tr(L"删除文件"), MB_YESNO | MB_ICONWARNING) != IDYES) return;
    if (!DeleteToRecycleBin(hwnd_, path)) {
        MessageBoxW(hwnd_, Tr(L"删除失败，文件可能被占用。"), Tr(L"3A 全能看图王"), MB_OK | MB_ICONERROR);
        return;
    }
    StopAnimTimer();
    // 单文件模式没有文件夹列表可回填，删掉后直接回到空状态
    if (folder_.empty()) {
        files_.clear();
        sel_ = -1;
        scroll_ = 0;
        ClearThumbs();
        doc_.Clear();
        ResetAnimation();
        UpdateSidebarAuto();
        Layout();
        ApplyTitle();
        Invalidate();
        return;
    }
    std::wstring dir = folder_;
    LoadFolder(dir, L"");
    int want = index;
    if (want >= (int)files_.size()) want = (int)files_.size() - 1;
    if (want >= 0) LoadIndex(want);
}

void ViewerApp::BeginRename(int index) {
    if (index < 0 || index >= (int)files_.size()) return;
    CommitRename(false);
    renameIndex_ = index;
    EnsureVisible(index);
    int listTop = rcSide_.top + SideHeadH();
    int rowTop = listTop + index * RowHeight() - scroll_;
    int left = rcSide_.left + S(8) + S(11) + S(38) + S(11);
    int right = rcSide_.right - S(18);
    int top = rowTop + S(7);
    int hgt = S(24);
    if (right - left < S(40)) return;
    rcRenameBox_ = {left, top, right, top + hgt};
    editRename_ = CreateWindowExW(0, L"EDIT", files_[index].name.c_str(),
                                  WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, left, top, right - left,
                                  hgt, hwnd_, nullptr, inst_, nullptr);
    if (!editRename_) return;
    SetWindowTheme(editRename_, L"", L"");  // 关闭主题，让 WM_CTLCOLOREDIT 生效
    SendMessageW(editRename_, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    SetWindowLongPtrW(editRename_, GWLP_WNDPROC, (LONG_PTR)&ViewerApp::RenameEditProc);
    SetFocus(editRename_);
    SendMessageW(editRename_, EM_SETSEL, 0, (LPARAM)-1);
    InvalidateSide();
}

void ViewerApp::CommitRename(bool accept) {
    if (!editRename_) return;
    HWND h = editRename_;
    editRename_ = nullptr;
    int idx = renameIndex_;
    renameIndex_ = -1;

    wchar_t buf[512] = {};
    if (accept) GetWindowTextW(h, buf, 512);
    DestroyWindow(h);
    SetFocus(hwnd_);

    if (!accept || buf[0] == 0 || idx < 0 || idx >= (int)files_.size()) {
        InvalidateSide();
        return;
    }
    std::wstring oldPath = files_[idx].path;
    std::wstring dir = DirName(oldPath);
    std::wstring newPath = dir + L"\\" + buf;
    if (_wcsicmp(oldPath.c_str(), newPath.c_str()) == 0) {
        InvalidateSide();
        return;
    }
    if (!MoveFileW(oldPath.c_str(), newPath.c_str())) {
        MessageBoxW(hwnd_, Tr(L"重命名失败：目标文件已存在或名称非法。"), Tr(L"3A 全能看图王"),
                    MB_OK | MB_ICONERROR);
        InvalidateSide();
        return;
    }
    if (folder_.empty()) LoadSingleFile(newPath);
    else LoadFolder(dir, newPath);
}

// ==================== 裁剪 / 另存为 ====================

void ViewerApp::ToggleCrop() {
    if (!doc_.Valid() && !cropOn_) return;
    if (cont_) return;  // 连续阅读下不做单页裁剪
    cropOn_ = !cropOn_;
    cropHasSel_ = false;
    cropDragging_ = false;
    Layout();
    Invalidate();
}

RECT ViewerApp::CropSelClient() const {
    RECT r;
    r.left = std::min(cropA_.x, cropB_.x);
    r.top = std::min(cropA_.y, cropB_.y);
    r.right = std::max(cropA_.x, cropB_.x);
    r.bottom = std::max(cropA_.y, cropB_.y);
    return r;
}

bool ViewerApp::PromptSavePath(std::wstring& outPath, const wchar_t* defName) {
    wchar_t buf[32768] = {};
    if (defName) lstrcpynW(buf, defName, 32768);
    std::wstring filter = Tr(L"PNG 图片");
    filter.push_back(L'\0');
    filter += L"*.png";
    filter.push_back(L'\0');
    filter += Tr(L"JPEG 图片");
    filter.push_back(L'\0');
    filter += L"*.jpg;*.jpeg";
    filter.push_back(L'\0');
    filter += Tr(L"BMP 图片");
    filter.push_back(L'\0');
    filter += L"*.bmp";
    filter.push_back(L'\0');
    filter += Tr(L"所有文件");
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');
    filter.push_back(L'\0');

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 32768;
    ofn.lpstrTitle = Tr(L"另存为");
    ofn.lpstrDefExt = L"png";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetSaveFileNameW(&ofn)) return false;
    outPath = buf;
    return true;
}

void ViewerApp::SaveCropped() {
    if (!doc_.Valid() || !cropHasSel_) return;
    Gdiplus::RectF ir = ImageRect();
    RECT sel = CropSelClient();

    // 与图片显示区域求交
    float l = std::max((float)sel.left, ir.X);
    float t = std::max((float)sel.top, ir.Y);
    float r = std::min((float)sel.right, ir.X + ir.Width);
    float b = std::min((float)sel.bottom, ir.Y + ir.Height);
    if (r - l < 4.0f || b - t < 4.0f) {
        MessageBoxW(hwnd_, Tr(L"请先在图片上拖出一个裁剪框。"), Tr(L"裁剪"), MB_OK | MB_ICONINFORMATION);
        return;
    }

    // 换算为显示位图上的像素矩形
    Gdiplus::Bitmap* display = RenderRotated(doc_.bmp, doc_.rotation);
    if (!display) return;
    float dw = (float)display->GetWidth();
    float dh = (float)display->GetHeight();
    float fx = (l - ir.X) / ir.Width;
    float fy = (t - ir.Y) / ir.Height;
    float fw = (r - l) / ir.Width;
    float fh = (b - t) / ir.Height;
    int cx = (int)(fx * dw + 0.5f);
    int cy = (int)(fy * dh + 0.5f);
    int cw = (int)(fw * dw + 0.5f);
    int chh = (int)(fh * dh + 0.5f);
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx + cw > (int)dw) cw = (int)dw - cx;
    if (cy + chh > (int)dh) chh = (int)dh - cy;
    if (cw < 1 || chh < 1) {
        delete display;
        return;
    }

    Gdiplus::Bitmap* cropped = display->Clone(cx, cy, cw, chh, PixelFormat32bppPARGB);
    delete display;
    if (!cropped) return;

    std::wstring base = BaseName(doc_.path);
    size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos) base = base.substr(0, dot);
    std::wstring def = base + L"_裁剪.png";
    std::wstring out;
    if (PromptSavePath(out, def.c_str())) {
        bool ok = SaveImageAs(cropped, out);
        delete cropped;
        if (ok) {
            cropOn_ = false;
            cropHasSel_ = false;
            LoadSingleFile(out);  // 只看刚存下的这张，不把它的文件夹铺进侧栏
            MessageBoxW(hwnd_, (Tr(L"裁剪结果已保存到：\n") + out).c_str(), Tr(L"保存成功"),
                        MB_OK | MB_ICONINFORMATION);
            return;
        }
        MessageBoxW(hwnd_, Tr(L"保存失败，请检查路径或格式。"), Tr(L"3A 全能看图王"), MB_OK | MB_ICONERROR);
    } else {
        delete cropped;
    }
}

void ViewerApp::SaveCurrentAs() {
    if (!doc_.Valid()) return;
    std::wstring base = BaseName(doc_.path);
    size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos) base = base.substr(0, dot);
    std::wstring def = base + L"_另存.png";
    if (cfg_.autoRename) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t buf[64];
        swprintf(buf, 64, L"_另存_%04d%02d%02d_%02d%02d%02d.png", st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
        def = base + buf;
    }
    std::wstring out;
    if (!PromptSavePath(out, def.c_str())) return;

    EnsureCurrentPagePixels();
    Gdiplus::Bitmap* display = RenderRotated(doc_.bmp, doc_.rotation);
    if (!display) return;
    bool ok = SaveImageAs(display, out);
    delete display;
    if (ok) {
        MessageBoxW(hwnd_, (Tr(L"已保存到：\n") + out).c_str(), Tr(L"保存成功"),
                    MB_OK | MB_ICONINFORMATION);
    } else {
        MessageBoxW(hwnd_, Tr(L"保存失败，请检查路径或格式。"), Tr(L"3A 全能看图王"), MB_OK | MB_ICONERROR);
    }
}

// ---------------- 设置 ----------------
namespace {

// 能打开的所有格式都在这里登记（顺序即设置页显示顺序）
const wchar_t* kAssocExts[kAssocCount] = {
    L".jpg",  L".jpeg", L".png",  L".bmp",  L".gif",  L".webp", L".tif",  L".tiff",
    L".ico",  L".cur",  L".heic", L".heif", L".avif", L".jxr",  L".qoi",  L".psd",
    L".psb",  L".pdf",  L".ai",   L".eps",  L".ps",   L".svg",  L".cdr",  L".dxf",
    L".dwg",  L".emf",  L".wmf",  L".exr",  L".dds",  L".cr2",  L".cr3",  L".nef",
    L".arw",  L".dng",  L".raf",  L".orf",  L".rw2"};
const wchar_t* kAssocNames[kAssocCount] = {
    L"JPG 图片",  L"JPEG 图片", L"PNG 图片",  L"BMP 位图",  L"GIF 动图",  L"WebP 图片",
    L"TIFF 图片", L"TIFF 图片", L"ICO 图标",  L"CUR 光标",  L"HEIC 照片", L"HEIF 照片",
    L"AVIF 图片", L"JPEG XR",   L"QOI 图片",  L"PSD 文档",  L"PSB 文档",  L"PDF 文档",
    L"AI 矢量",   L"EPS 矢量",   L"PS 文档",   L"SVG 矢量",  L"CDR 文档",  L"DXF 图纸",
    L"DWG 图纸",  L"EMF 图元",  L"WMF 图元",  L"EXR 图像",  L"DDS 贴图",  L"CR2 照片",
    L"CR3 照片",  L"NEF 照片",  L"ARW 照片",  L"DNG 照片",  L"RAF 照片",  L"ORF 照片",
    L"RW2 照片"};
const wchar_t* kThumbNames[8] = {L"AI", L"PSD", L"PSB", L"PDF", L"TBI", L"TIF", L"RAW", L"WEBP"};

std::wstring SettingsIniPath() {
    wchar_t dir[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dir))) return L"";
    std::wstring d = std::wstring(dir) + L"\\ApexPix";
    CreateDirectoryW(d.c_str(), nullptr);
    std::wstring p = d + L"\\settings.ini";
    // 改名后首次启动：把旧目录下的配置一次性迁过来
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring old = std::wstring(dir) + L"\\万能图片查看器\\settings.ini";
        if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES)
            CopyFileW(old.c_str(), p.c_str(), FALSE);
    }
    return p;
}

int IniInt(const wchar_t* sec, const wchar_t* key, int def) {
    std::wstring p = SettingsIniPath();
    if (p.empty()) return def;
    return (int)GetPrivateProfileIntW(sec, key, def, p.c_str());
}

void IniSet(const wchar_t* sec, const wchar_t* key, int v) {
    std::wstring p = SettingsIniPath();
    if (p.empty()) return;
    wchar_t buf[32];
    wsprintfW(buf, L"%d", v);
    WritePrivateProfileStringW(sec, key, buf, p.c_str());
}

}  // namespace

void ViewerApp::LoadSettings() {
    AppSettings d;
    cfg_.sidebarAuto = IniInt(L"General", L"SidebarAuto", d.sidebarAuto) != 0;
    cfg_.pageCards = IniInt(L"General", L"PageCards", d.pageCards) != 0;
    cfg_.multiframe = IniInt(L"General", L"MultiFrame", d.multiframe) != 0;
    cfg_.pointerPaging = IniInt(L"General", L"PointerPaging", d.pointerPaging) != 0;
    cfg_.rawFull = IniInt(L"General", L"RawFull", d.rawFull) != 0;
    cfg_.smartRotate = IniInt(L"General", L"SmartRotate", d.smartRotate) != 0;
    cfg_.fsBg = IniInt(L"General", L"FsBg", d.fsBg);
    cfg_.imageScale = IniInt(L"General", L"ImageScale", d.imageScale);
    cfg_.folderRemember = IniInt(L"General", L"FolderRemember", d.folderRemember) != 0;
    cfg_.folderFlow = IniInt(L"General", L"FolderFlow", d.folderFlow);
    cfg_.animAuto = IniInt(L"General", L"AnimAuto", d.animAuto) != 0;
    cfg_.zoomHq = IniInt(L"General", L"ZoomHq", d.zoomHq) != 0;

    cfg_.alwaysOnTop = IniInt(L"Habit", L"TopMost", d.alwaysOnTop) != 0;
    cfg_.skin = IniInt(L"Habit", L"Skin", d.skin);
    if (cfg_.skin < 0 || cfg_.skin > 2) cfg_.skin = 0;
    cfg_.multiWindow = IniInt(L"Habit", L"MultiWindow", d.multiWindow) != 0;
    cfg_.rotateMode = IniInt(L"Habit", L"RotateMode", d.rotateMode);
    cfg_.psdMode = IniInt(L"Habit", L"PsdMode", d.psdMode);
    cfg_.autoRename = IniInt(L"Habit", L"AutoRename", d.autoRename) != 0;
    cfg_.dblAction = IniInt(L"Habit", L"DblAction", d.dblAction);
    cfg_.wheelOn = IniInt(L"Habit", L"WheelOn", d.wheelOn) != 0;
    cfg_.wheelMode = IniInt(L"Habit", L"WheelMode", d.wheelMode);
    cfg_.shotKey = IniInt(L"Habit", L"ShotKey", d.shotKey) != 0;
    cfg_.shotKeyChar = IniInt(L"Habit", L"ShotKeyChar", d.shotKeyChar) % 4;
    int langVal = IniInt(L"Habit", L"Language", -1);
    bool langFromRegistry = false;
    if (langVal < 0) {
        // 首次运行且配置里还没记录语言：读取安装程序按安装语言写入的注册表项
        HKEY hkLang = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\ApexPix", 0, KEY_READ, &hkLang) ==
            ERROR_SUCCESS) {
            DWORD v = 0, sz = sizeof(v), type = 0;
            if (RegQueryValueExW(hkLang, L"Language", nullptr, &type, (BYTE*)&v, &sz) ==
                    ERROR_SUCCESS &&
                type == REG_DWORD) {
                langVal = (int)v;
                langFromRegistry = true;
            }
            RegCloseKey(hkLang);
        }
    }
    cfg_.lang = langVal >= 0 ? langVal : d.lang;
    if (cfg_.lang < 0 || cfg_.lang > 1) cfg_.lang = 0;
    // 首次从安装器读取的语言立即写入配置，后续升级不再被安装器覆盖
    if (langFromRegistry) IniSet(L"Habit", L"Language", cfg_.lang);

    cfg_.assocHint = IniInt(L"Assoc", L"Hint", d.assocHint) != 0;
    cfg_.assocProtect = IniInt(L"Assoc", L"Protect", d.assocProtect) != 0;
    cfg_.assocRemember = IniInt(L"Assoc", L"Remember", d.assocRemember) != 0;
    cfg_.badge = IniInt(L"Assoc", L"Badge", d.badge) != 0;
    for (int i = 0; i < kAssocCount; i++) {
        wchar_t k[24];
        wsprintfW(k, L"Pick%d", i);
        cfg_.assocPick[i] = IniInt(L"Assoc", k, 1) != 0;
    }
    for (int i = 0; i < 8; i++) {
        wchar_t k[24];
        wsprintfW(k, L"Thumb%d", i);
        cfg_.thumbPrev[i] = IniInt(L"Assoc", k, 1) != 0;
    }
    cfg_.slideOrder = IniInt(L"Slide", L"Order", d.slideOrder);
    cfg_.slideLoop = IniInt(L"Slide", L"Loop", d.slideLoop ? 1 : 0) != 0;
    cfg_.slideReverse = IniInt(L"Slide", L"Reverse", d.slideReverse ? 1 : 0) != 0;
    cfg_.slideInterval = IniInt(L"Slide", L"Interval", d.slideInterval);
    if (cfg_.slideInterval < 1) cfg_.slideInterval = 1;
    if (cfg_.slideInterval > 120) cfg_.slideInterval = 120;
    cfg_.slideEffect = IniInt(L"Slide", L"Effect", d.slideEffect);
    cfg_.slideBg = IniInt(L"Slide", L"Bg", d.slideBg);

    // 旧版 [viewer] 键迁移（只在没有新键时读一次）
    if (IniInt(L"General", L"FsBg", -999) == -999) {
        cfg_.sidebarAuto = IniInt(L"viewer", L"sidebarAuto", cfg_.sidebarAuto ? 1 : 0) != 0;
        cfg_.pageCards = IniInt(L"viewer", L"pageCards", cfg_.pageCards ? 1 : 0) != 0;
        cfg_.fsBg = IniInt(L"viewer", L"fsBg", cfg_.fsBg);
        cfg_.folderFlow = IniInt(L"viewer", L"wrapNav", 1) ? 2 : 0;
        cfg_.animAuto = IniInt(L"viewer", L"animAuto", cfg_.animAuto ? 1 : 0) != 0;
        cfg_.zoomHq = IniInt(L"viewer", L"zoomHq", cfg_.zoomHq ? 1 : 0) != 0;
        cfg_.alwaysOnTop = IniInt(L"viewer", L"alwaysOnTop", cfg_.alwaysOnTop ? 1 : 0) != 0;
        cfg_.dblAction = IniInt(L"viewer", L"dblFullscreen", 1) ? 0 : 1;
        cfg_.wheelMode = IniInt(L"viewer", L"wheelMode", cfg_.wheelMode);
    }
    g_lang = cfg_.lang;
}

void ViewerApp::SaveSettings() {
    IniSet(L"General", L"SidebarAuto", cfg_.sidebarAuto);
    IniSet(L"General", L"PageCards", cfg_.pageCards);
    IniSet(L"General", L"PageCards", cfg_.pageCards);
    IniSet(L"General", L"MultiFrame", cfg_.multiframe);
    IniSet(L"General", L"PointerPaging", cfg_.pointerPaging);
    IniSet(L"General", L"RawFull", cfg_.rawFull);
    IniSet(L"General", L"SmartRotate", cfg_.smartRotate);
    IniSet(L"General", L"FsBg", cfg_.fsBg);
    IniSet(L"General", L"ImageScale", cfg_.imageScale);
    IniSet(L"General", L"FolderRemember", cfg_.folderRemember);
    IniSet(L"General", L"FolderFlow", cfg_.folderFlow);
    IniSet(L"General", L"AnimAuto", cfg_.animAuto);
    IniSet(L"General", L"ZoomHq", cfg_.zoomHq);
    IniSet(L"Habit", L"TopMost", cfg_.alwaysOnTop);
    IniSet(L"Habit", L"Skin", cfg_.skin);
    IniSet(L"Habit", L"MultiWindow", cfg_.multiWindow);
    IniSet(L"Habit", L"RotateMode", cfg_.rotateMode);
    IniSet(L"Habit", L"PsdMode", cfg_.psdMode);
    IniSet(L"Habit", L"AutoRename", cfg_.autoRename);
    IniSet(L"Habit", L"DblAction", cfg_.dblAction);
    IniSet(L"Habit", L"WheelOn", cfg_.wheelOn);
    IniSet(L"Habit", L"WheelMode", cfg_.wheelMode);
    IniSet(L"Habit", L"ShotKey", cfg_.shotKey);
    IniSet(L"Habit", L"ShotKeyChar", cfg_.shotKeyChar);
    IniSet(L"Habit", L"Language", cfg_.lang);
    IniSet(L"Assoc", L"Hint", cfg_.assocHint);
    IniSet(L"Assoc", L"Protect", cfg_.assocProtect);
    IniSet(L"Assoc", L"Remember", cfg_.assocRemember);
    IniSet(L"Assoc", L"Badge", cfg_.badge);
    for (int i = 0; i < kAssocCount; i++) {
        wchar_t k[24];
        wsprintfW(k, L"Pick%d", i);
        IniSet(L"Assoc", k, cfg_.assocPick[i]);
    }
    for (int i = 0; i < 8; i++) {
        wchar_t k[24];
        wsprintfW(k, L"Thumb%d", i);
        IniSet(L"Assoc", k, cfg_.thumbPrev[i]);
    }
    IniSet(L"Slide", L"Order", cfg_.slideOrder);
    IniSet(L"Slide", L"Loop", cfg_.slideLoop);
    IniSet(L"Slide", L"Reverse", cfg_.slideReverse);
    IniSet(L"Slide", L"Interval", cfg_.slideInterval);
    IniSet(L"Slide", L"Effect", cfg_.slideEffect);
    IniSet(L"Slide", L"Bg", cfg_.slideBg);
}

void ViewerApp::ApplySettings() {
    g_lang = cfg_.lang;
    ApplySkin();
    ApplyTitle();
    SetWindowPos(hwnd_, cfg_.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (cfg_.shotKey)
        RegisterHotKey(hwnd_, 1, MOD_CONTROL | MOD_ALT, 'A' + cfg_.shotKeyChar);
    else
        UnregisterHotKey(hwnd_, 1);
    // 页码卡片/紧凑切换会改变行高
    ClampScroll();
    Layout();
    UpdateSidebarAuto();
    if (slideOn_) {
        if (slideTimer_) KillTimer(hwnd_, 2);
        slideTimer_ = SetTimer(hwnd_, 2, 100, nullptr);
    }
    Invalidate();
}

void ViewerApp::OpenSettings() {
    setOpen_ = true;
    cfgBackup_ = cfg_;
    setTab_ = 0;
    setHover_ = setPress_ = SETID_NONE;
    LayoutSettings();
    Invalidate();
}

void ViewerApp::CloseSettings(bool apply) {
    if (apply) {
        ApplySettings();
        SaveSettings();
    } else {
        // 取消：回到打开设置前的状态
        cfg_ = cfgBackup_;
        ApplySettings();
    }
    setOpen_ = false;
    setHover_ = setPress_ = SETID_NONE;
    setItems_.clear();
    Invalidate();
}

// ---------------------------------------------------------------------------
// 关于弹层：参考 3A 桌面整理的深色小窗（软件更新 / 官网 / 交流群）
// ---------------------------------------------------------------------------
void ViewerApp::OpenAbout() {
    aboutOpen_ = true;
    aboutHover_ = aboutPress_ = 0;
    aboutBuildDate_.clear();
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(exe, GetFileExInfoStandard, &fad)) {
        FILETIME loc = fad.ftLastWriteTime, lt{};
        FileTimeToLocalFileTime(&loc, &lt);
        SYSTEMTIME st{};
        FileTimeToSystemTime(&lt, &st);
        wchar_t buf[32]{};
        swprintf(buf, 32, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
        aboutBuildDate_ = buf;
    }
    LayoutAbout();
    Invalidate();
}

void ViewerApp::CloseAbout() {
    aboutOpen_ = false;
    aboutHover_ = aboutPress_ = 0;
    Invalidate();
}

void ViewerApp::LayoutAbout() {
    int cw = S(480), ch = S(476);
    if (cw > W_ - S(24)) cw = W_ - S(24);
    if (ch > H_ - S(24)) ch = H_ - S(24);
    int cx = (W_ - cw) / 2, cy = (H_ - ch) / 2;
    rcAboutCard_ = {cx, cy, cx + cw, cy + ch};
    rcAboutCheck_ = {cx + S(24), cy + S(152), cx + S(128), cy + S(182)};
    rcAboutSite_ = {cx + S(24), cy + S(272), cx + S(128), cy + S(302)};
    rcAboutGroup_ = {cx + S(24), cy + S(388), cx + S(128), cy + S(418)};
    rcAboutClose_ = {cx + cw - S(24) - S(88), cy + S(430), cx + cw - S(24), cy + S(460)};
}

int ViewerApp::AboutHitTest(int x, int y) const {
    POINT p{x, y};
    if (PtInRect(&rcAboutClose_, p)) return 1;
    if (PtInRect(&rcAboutCheck_, p)) return 2;
    if (PtInRect(&rcAboutSite_, p)) return 3;
    if (PtInRect(&rcAboutGroup_, p)) return 4;
    return 0;
}

void ViewerApp::AboutAction(int id) {
    switch (id) {
        case 1: CloseAbout(); break;
        case 2:
            // 关掉关于小窗，走主窗口的检查更新流程（进度卡片显示在主窗口上）
            CloseAbout();
            StartUpdateCheck(true);
            break;
        case 3:
            ShellExecuteW(hwnd_, L"open", kXpicSiteUrl, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case 4:
            ShellExecuteW(hwnd_, L"open", kXpicGroupUrl, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        default: break;
    }
}

// 生成某一页的控件表：绘制与命中测试共用
void ViewerApp::LayoutSettings() {
    setItems_.clear();

    int cw = S(680), ch = S(720);
    if (cw > W_ - S(24)) cw = W_ - S(24);
    if (ch > H_ - S(24)) ch = H_ - S(24);
    int cx = (W_ - cw) / 2, cy = (H_ - ch) / 2;
    rcSetCard_ = {cx, cy, cx + cw, cy + ch};
    int th = S(38);
    rcSetTitle_ = {cx, cy, cx + cw, cy + th};
    rcSetClose_ = {cx + cw - S(34), cy + S(4), cx + cw - S(6), cy + S(32)};

    int navW = S(g_lang == 1 ? 148 : 116);
    for (int i = 0; i < 5; i++) {
        int y = cy + S(54) + i * S(42);
        rcSetNav_[i] = {cx + S(8), y, cx + navW, y + S(34)};
    }

    int x = cx + navW + S(12);
    int w = cx + cw - S(16) - x;
    rcSetBody_ = {cx + navW + S(4), cy + S(46), cx + cw - S(8), cy + ch - S(52)};
    const int y0 = rcSetBody_.top + S(6);
    if (setScroll_ < 0) setScroll_ = 0;
    if (setContentH_ > 0) {
        int maxS = setContentH_ - (rcSetBody_.bottom - rcSetBody_.top);
        if (maxS < 0) maxS = 0;
        if (setScroll_ > maxS) setScroll_ = maxS;
    }
    int y = y0 - setScroll_;
    int rowH = S(24), secH = S(22);

    auto add = [&](int kind, int id, const wchar_t* t, int h, const wchar_t* t2 = L"") {
        SetItem it;
        it.kind = kind;
        it.id = (id > 0 && id < SETID_OPT_BASE) ? id + SETID_OPT_BASE : id;
        it.text = t ? t : L"";
        it.text2 = t2 ? t2 : L"";
        it.rc = {x, y, x + w, y + h};
        setItems_.push_back(it);
        y += h;
        return &setItems_.back();
    };
    auto gap = [&](int h = 6) { y += S(h); };
    auto sect = [&](const wchar_t* t) {
        if (y > y0 + 2) y += S(4);  // 分组之间留一点呼吸感
        add(1, SETID_NONE, t, secH);
    };
    auto check = [&](int id, const wchar_t* t) { add(2, id, t, rowH); };
    auto radio = [&](int id, const wchar_t* t) { add(3, id, t, rowH); };
    auto note = [&](const wchar_t* t) { add(5, SETID_NONE, t, S(20)); };
    auto drop = [&](int id, const wchar_t* t, const wchar_t* v) { add(9, id, t, S(26), v); };

    if (setTab_ == 0) {
        sect(Tr(L"界面语言"));
        drop(OPT_LANG, Tr(L"显示语言"), cfg_.lang == 0 ? L"简体中文" : L"English");
        gap();
        sect(Tr(L"辅助看图工具"));
        check(OPT_SIDEBAR_AUTO, Tr(L"打开多页文档（PDF 等）时显示缩略图栏"));
        check(OPT_MULTIFRAME, Tr(L"启用多帧图片查看工具（GIF / WEBP 动图播放）"));
        check(OPT_POINTER_PAGE, Tr(L"启用鼠标指针翻页（指针移到画面左右两侧点击翻页）"));
        check(OPT_RAW_FULL, Tr(L"RAW 文件原图查看（按原始尺寸解码，会拖慢打开速度）"));
        gap();
        sect(Tr(L"智能旋转数码照片"));
        check(OPT_SMART_ROTATE, Tr(L"按拍摄时的横竖方向播放数码照片"));
        note(Tr(L"竖着拍的数码照片会自动旋转显示，但不会保存旋转后的照片。"));
        gap();
        sect(Tr(L"全屏背景设置"));
        radio(OPT_FS_TRANS, Tr(L"透明（显示桌面壁纸）"));
        radio(OPT_FS_OPAQUE, Tr(L"不透明（纯黑底）"));
        gap();
        sect(Tr(L"图片量化尺寸优化"));
        radio(OPT_SCALE_FIT, Tr(L"缩小到最佳尺寸（推荐）"));
        radio(OPT_SCALE_FULL, Tr(L"对原图进行编辑（图片处理速度会过慢）"));
        gap();
        sect(Tr(L"文件夹穿透"));
        check(OPT_FOLDER_REMEMBER, Tr(L"记住我的选择，当浏览完当前文件夹时"));
        radio(OPT_FOLDER_NEXT, Tr(L"总是自动前往下一个文件夹"));
        radio(OPT_FOLDER_LOOP, Tr(L"总在本文件夹内循环浏览"));
    } else if (setTab_ == 1) {
        sect(Tr(L"看图窗口使用习惯"));
        check(OPT_TOPMOST, Tr(L"窗口总处于所有窗口最前面"));
        check(OPT_MULTI_WINDOW, Tr(L"允许打开多个看图窗口"));
        gap();
        sect(Tr(L"旋转图片"));
        radio(OPT_ROT_ORIGINAL, Tr(L"旋转原图片（会改变原图体积）"));
        radio(OPT_ROT_VIEW, Tr(L"仅旋转视图（不改变原图）"));
        note(Tr(L"部分格式图片不支持原图旋转时，将自动旋转视图。"));
        gap();
        sect(Tr(L"PSD 图片打开模式"));
        radio(OPT_PSD_DEFAULT, Tr(L"默认为高速模式，可手动切换至兼容模式"));
        radio(OPT_PSD_FAST, Tr(L"强制使用高速模式"));
        radio(OPT_PSD_COMPAT, Tr(L"强制使用兼容模式"));
        gap();
        sect(Tr(L"编辑图片"));
        check(OPT_AUTO_RENAME, Tr(L"另存图片时自动重命名"));
        gap();
        sect(Tr(L"在查看界面中双击图片"));
        radio(OPT_DBL_FULL, Tr(L"在全屏和窗口模式间切换"));
        radio(OPT_DBL_MANAGE, Tr(L"返回图片管理窗口"));
        gap();
        sect(Tr(L"鼠标滚轮设置"));
        check(OPT_WHEEL_ON, Tr(L"启用鼠标滚轮"));
        radio(OPT_WHEEL_PAGE, Tr(L"鼠标滚轮为翻页"));
        radio(OPT_WHEEL_ZOOM, Tr(L"鼠标滚轮为缩放"));
        radio(OPT_WHEEL_MOVE, Tr(L"鼠标滚轮为上下移动图片"));
        gap();
        sect(Tr(L"快捷键设置"));
        {
            SetItem ck;
            ck.kind = 2;
            ck.id = SETID_OPT_BASE + OPT_SHOT_KEY;
            ck.text = Tr(L"截图    Ctrl + Alt +");
            ck.rc = {x, y, x + w - S(70), y + rowH};
            setItems_.push_back(ck);
            SetItem dd;
            dd.kind = 15;
            dd.id = SETID_OPT_BASE + OPT_SHOT_KEY_CHAR;
            dd.text2 = std::wstring(1, (wchar_t)(L'A' + cfg_.shotKeyChar));
            dd.rc = {x + w - S(64), y + S(2), x + w, y + rowH - S(2)};
            setItems_.push_back(dd);
            y += rowH;
        }
    } else if (setTab_ == 2) {
        sect(Tr(L"格式关联保护"));
        add(12, OPT_ASSOC_ALL, Tr(L"全选"), rowH);
        for (int i = 0; i < kAssocCount; i++) add(10, OPT_ASSOC_ROW0 + i, Tr(kAssocNames[i]), rowH, kAssocExts[i]);
        note(Tr(L"关联中的图片格式显示为当前系统默认打开方式。"));
        check(OPT_ASSOC_HINT, Tr(L"提示关联中的图片格式"));
        check(OPT_ASSOC_PROTECT, Tr(L"开启格式关联保护功能"));
        check(OPT_ASSOC_REMEMBER, Tr(L"不再弹提示，直接设置已勾选的关联格式"));
        gap(2);
        {
            SetItem ab;
            ab.kind = 4;
            ab.id = SETID_OPT_BASE + OPT_ASSOC_APPLY;
            ab.text = Tr(L"应用到已勾选的格式");
            ab.rc = {x + w / 2 - S(110), y, x + w / 2 + S(110), y + S(28)};
            setItems_.push_back(ab);
            y += S(28);
        }
        gap(6);
        sect(Tr(L"缩略图预览"));
        {
            float cw4 = (float)w / 4.0f;
            for (int i = 0; i < 8; i++) {
                int rr = i / 4, cc = i % 4;
                SetItem it;
                it.kind = 2;
                it.id = SETID_OPT_BASE + OPT_THUMB_PREV0 + i;
                it.text = kThumbNames[i];
                it.rc = {x + (int)(cc * cw4), y + rr * S(26), x + (int)((cc + 1) * cw4),
                         y + rr * S(26) + S(26)};
                setItems_.push_back(it);
            }
            y += S(52);
        }
        check(OPT_BADGE, Tr(L"显示缩略图格式角标"));
        gap();
        {
            SetItem db;
            db.kind = 4;
            db.id = SETID_OPT_BASE + OPT_OPEN_DEFAULTAPPS;
            db.text = Tr(L"打开 Windows 默认应用设置");
            db.rc = {x + w / 2 - S(120), y, x + w / 2 + S(120), y + S(28)};
            setItems_.push_back(db);
        }
    } else if (setTab_ == 3) {
        sect(Tr(L"默认播放顺序"));
        radio(OPT_SLIDE_SEQ, Tr(L"顺序播放"));
        radio(OPT_SLIDE_RAND, Tr(L"随机播放"));
        check(OPT_SLIDE_LOOP, Tr(L"循环播放"));
        check(OPT_SLIDE_REVERSE, Tr(L"倒序播放"));
        note(Tr(L"（和目前看图顺序保持一致）"));
        gap(2);
        sect(Tr(L"默认播放速度"));
        add(14, SETID_NONE, Tr(L"间隔"), S(30), L"3");
        {
            RECT rr = setItems_.back().rc;
            SetItem mi;
            mi.kind = 7;
            mi.id = SETID_OPT_BASE + OPT_SLIDE_MINUS;
            mi.rc = {rr.left + S(150), rr.top + S(4), rr.left + S(172), rr.top + S(26)};
            setItems_.push_back(mi);
            SetItem pl;
            pl.kind = 8;
            pl.id = SETID_OPT_BASE + OPT_SLIDE_PLUS;
            pl.rc = {rr.left + S(178), rr.top + S(4), rr.left + S(200), rr.top + S(26)};
            setItems_.push_back(pl);
        }
        gap(2);
        sect(Tr(L"默认过渡效果"));
        drop(OPT_SLIDE_EFFECT, Tr(L"过渡效果"), cfg_.slideEffect == 1 ? Tr(L"淡入淡出") : Tr(L"无效果"));
        gap(2);
        sect(Tr(L"默认播放背景"));
        drop(OPT_SLIDE_BG, Tr(L"播放背景"),
             cfg_.slideBg == 1 ? Tr(L"深灰") : (cfg_.slideBg == 2 ? Tr(L"白色") : Tr(L"纯黑")));
        gap();
        {
            SetItem lb;
            lb.kind = 11;
            lb.id = SETID_NONE;
            lb.text = Tr(L"预览：");
            lb.rc = {x + w / 2 - S(120), y, x + w / 2 + S(120), y + S(20)};
            setItems_.push_back(lb);
            y += S(20);
        }
        y += S(2);
        SetItem pv;
        pv.kind = 11;
        pv.id = SETID_NONE;
        pv.rc = {x + w / 2 - S(120), y, x + w / 2 + S(120), y + S(120)};
        setItems_.push_back(pv);
        rcSetPreview_ = pv.rc;
        y += S(120);
        gap(6);
        add(4, OPT_SLIDE_START, Tr(L"开始播放幻灯片（F5）"), S(28));
    } else if (setTab_ == 4) {
        // 关于：推荐 AiPhoto / 版本 / 检查更新 / 官网 / 交流群
        sect(Tr(L"推荐：AiPhoto 免费修图"));
        note(Tr(L"免费的 AI 人像修图：液化磨皮、证件照裁切、批量出图。"));
        note(Tr(L"看图时点标题栏「编辑」，当前这张图直接送过去接着修。"));
        add(4, OPT_ABOUT_AIPHOTO, Tr(L"下载并安装 AiPhoto"), S(28));
        note(Tr(L"约 125 MB，8 线程加速；下载在独立窗口，关掉看图王也不中断。"));
        gap();
        sect(Tr(L"DWG 打开插件"));
        {
            bool installed = DwgPluginInstalled();
            note(installed ? Tr(L"已安装，可直接打开 .dwg 图纸。")
                           : Tr(L"DWG 图纸需要单独下载插件（约 3 MB），不随主程序安装。"));
            add(4, OPT_ABOUT_DWG, installed ? Tr(L"打开 DWG 插件目录") : Tr(L"下载 DWG 打开插件"),
                S(28));
        }
        gap();
        sect(Tr(L"软件更新"));
        {
            std::wstring ver = Tr(L"当前版本  ") + Upd::CurrentVersion();
            note(ver.c_str());
        }
        add(4, OPT_ABOUT_UPDATE, Tr(L"检查更新"), S(28));
        note(Tr(L"有新版本会在右下角提示，后台下载，安装后自动替换。"));
        gap();
        sect(Tr(L"官网"));
        add(4, OPT_ABOUT_SITE, Tr(L"访问官网"), S(28));
        note(kXpicSiteText);
        gap();
        sect(Tr(L"交流群"));
        add(4, OPT_ABOUT_GROUP, Tr(L"加入交流群"), S(28));
        note(kXpicGroupText);
    }

    setContentH_ = y + setScroll_ - y0 + S(10);

    // 底部按钮（「关于」页没有可改的选项，只留一个关闭）
    int by = cy + ch - S(40);
    int bw = S(78);
    if (setTab_ == 4) {
        SetItem e; e.kind = 4; e.text = Tr(L"关闭"); e.rc = {cx + cw - S(16) - bw, by, cx + cw - S(16), by + S(28)}; e.id = SETID_CLOSE; setItems_.push_back(e);
    } else {
    SetItem a; a.kind = 4; a.text = Tr(L"恢复本页默认"); a.rc = {cx + S(16), by, cx + S(16) + S(96), by + S(28)}; a.id = SETID_RESET_PAGE; setItems_.push_back(a);
    SetItem b; b.kind = 4; b.text = Tr(L"恢复全部默认"); b.rc = {cx + S(120), by, cx + S(120) + S(96), by + S(28)}; b.id = SETID_RESET_ALL; setItems_.push_back(b);
    SetItem c; c.kind = 4; c.text = Tr(L"应用"); c.rc = {cx + cw - S(16) - bw * 3 - S(16), by, cx + cw - S(16) - bw * 2 - S(16), by + S(28)}; c.id = SETID_APPLY; setItems_.push_back(c);
    SetItem d; d.kind = 4; d.text = Tr(L"取消"); d.rc = {cx + cw - S(16) - bw * 2 - S(8), by, cx + cw - S(16) - bw - S(8), by + S(28)}; d.id = SETID_CANCEL; setItems_.push_back(d);
    SetItem e; e.kind = 4; e.text = Tr(L"确定"); e.rc = {cx + cw - S(16) - bw, by, cx + cw - S(16), by + S(28)}; e.id = SETID_OK; setItems_.push_back(e);
    }
}

int ViewerApp::FindSetting(int x, int y) const {
    POINT p{x, y};
    if (PtInRect(&rcSetClose_, p)) return SETID_CLOSE;
    for (int i = 0; i < 5; i++)
        if (PtInRect(&rcSetNav_[i], p)) return SETID_TAB0 + i;
    if (y < rcSetBody_.top || y >= rcSetBody_.bottom) {
        // 正文区以外只可能是底部按钮
        for (auto& it : setItems_) {
            if (it.rc.top >= rcSetBody_.top && it.rc.bottom <= rcSetBody_.bottom) continue;
            if (it.id == SETID_NONE) continue;
            if (x >= it.rc.left && x < it.rc.right && y >= it.rc.top && y < it.rc.bottom) return it.id;
        }
        return SETID_NONE;
    }
    for (auto& it : setItems_) {
        if (it.id == SETID_NONE) continue;  // 纯展示项不参与命中，避免盖住同位置的可点控件
        if (it.rc.top < rcSetBody_.top || it.rc.bottom > rcSetBody_.bottom) continue;  // 滚出可视区
        if (x >= it.rc.left && x < it.rc.right && y >= it.rc.top && y < it.rc.bottom) return it.id;
    }
    return SETID_NONE;
}

int ViewerApp::SettingOptAt(int x, int y) const {
    for (auto& it : setItems_) {
        if (it.kind != 2 && it.kind != 3 && it.kind != 9 && it.kind != 10 && it.kind != 12) continue;
        if (it.rc.top < rcSetBody_.top || it.rc.bottom > rcSetBody_.bottom) continue;
        if (x >= it.rc.left && x < it.rc.right && y >= it.rc.top && y < it.rc.bottom) return it.id;
    }
    return SETID_NONE;
}

void ViewerApp::ScrollSettings(int dy) {
    int bodyH = rcSetBody_.bottom - rcSetBody_.top;
    int maxS = setContentH_ - bodyH;
    if (maxS <= 0) return;
    setScroll_ += dy;
    if (setScroll_ < 0) setScroll_ = 0;
    if (setScroll_ > maxS) setScroll_ = maxS;
    LayoutSettings();
    Invalidate();
}

void ViewerApp::ClickSetting(int id) {
    if (id >= SETID_TAB0 && id <= SETID_TAB4) {
        if (id == SETID_TAB4) {  // 「关于」改为独立深色小窗
            CloseSettings(false);
            OpenAbout();
            return;
        }
        setTab_ = id - SETID_TAB0;
        setScroll_ = 0;
        LayoutSettings();
        Invalidate();
        return;
    }
    if (id >= SETID_OPT_BASE) id -= SETID_OPT_BASE;
    switch (id) {
        case SETID_CLOSE:
        case SETID_CANCEL:
            if (slideOn_) StopSlideshow();
            CloseSettings(false);
            return;
        case SETID_OK:
            CloseSettings(true);
            return;
        case SETID_APPLY:
            ApplySettings();
            SaveSettings();
            return;
        case SETID_RESET_PAGE: {
            AppSettings d;
            if (setTab_ == 0) {
                cfg_.sidebarAuto = d.sidebarAuto;
                cfg_.multiframe = d.multiframe;
                cfg_.pointerPaging = d.pointerPaging;
                cfg_.rawFull = d.rawFull;
                cfg_.smartRotate = d.smartRotate;
                cfg_.fsBg = d.fsBg;
                cfg_.imageScale = d.imageScale;
                cfg_.folderRemember = d.folderRemember;
                cfg_.folderFlow = d.folderFlow;
            } else if (setTab_ == 1) {
                cfg_.alwaysOnTop = d.alwaysOnTop;
                cfg_.multiWindow = d.multiWindow;
                cfg_.rotateMode = d.rotateMode;
                cfg_.psdMode = d.psdMode;
                cfg_.autoRename = d.autoRename;
                cfg_.dblAction = d.dblAction;
                cfg_.wheelOn = d.wheelOn;
                cfg_.wheelMode = d.wheelMode;
                cfg_.shotKey = d.shotKey;
            } else if (setTab_ == 2) {
                for (int i = 0; i < kAssocCount; i++) cfg_.assocPick[i] = true;
                for (int i = 0; i < 8; i++) cfg_.thumbPrev[i] = true;
                cfg_.assocHint = d.assocHint;
                cfg_.assocProtect = d.assocProtect;
                cfg_.assocRemember = d.assocRemember;
                cfg_.badge = d.badge;
            } else {
                cfg_.slideOrder = d.slideOrder;
                cfg_.slideLoop = d.slideLoop;
                cfg_.slideReverse = d.slideReverse;
                cfg_.slideInterval = d.slideInterval;
                cfg_.slideEffect = d.slideEffect;
                cfg_.slideBg = d.slideBg;
            }
            ApplySettings();
            LayoutSettings();
            Invalidate();
            return;
        }
        case SETID_RESET_ALL:
            cfg_ = AppSettings();
            ApplySettings();
            LayoutSettings();
            Invalidate();
            return;
        case OPT_LANG: {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING | (cfg_.lang == 0 ? MF_CHECKED : 0), 1, L"简体中文");
            AppendMenuW(menu, MF_STRING | (cfg_.lang == 1 ? MF_CHECKED : 0), 2, L"English");
            POINT pt{};
            GetCursorPos(&pt);
            UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
            DestroyMenu(menu);
            if (cmd == 1) cfg_.lang = 0;
            else if (cmd == 2) cfg_.lang = 1;
            else return;
            break;
        }
        case OPT_SIDEBAR_AUTO: cfg_.sidebarAuto = !cfg_.sidebarAuto; break;
        case OPT_MULTIFRAME: cfg_.multiframe = !cfg_.multiframe; break;
        case OPT_POINTER_PAGE: cfg_.pointerPaging = !cfg_.pointerPaging; break;
        case OPT_RAW_FULL: cfg_.rawFull = !cfg_.rawFull; break;
        case OPT_SMART_ROTATE: cfg_.smartRotate = !cfg_.smartRotate; break;
        case OPT_FS_TRANS: cfg_.fsBg = 0; break;
        case OPT_FS_OPAQUE: cfg_.fsBg = 1; break;
        case OPT_SCALE_FIT: cfg_.imageScale = 0; break;
        case OPT_SCALE_FULL: cfg_.imageScale = 1; break;
        case OPT_FOLDER_REMEMBER: cfg_.folderRemember = !cfg_.folderRemember; break;
        case OPT_FOLDER_NEXT: cfg_.folderFlow = 1; break;
        case OPT_FOLDER_LOOP: cfg_.folderFlow = 2; break;
        case OPT_TOPMOST: cfg_.alwaysOnTop = !cfg_.alwaysOnTop; break;
        case OPT_MULTI_WINDOW: cfg_.multiWindow = !cfg_.multiWindow; break;
        case OPT_ROT_ORIGINAL: cfg_.rotateMode = 0; break;
        case OPT_ROT_VIEW: cfg_.rotateMode = 1; break;
        case OPT_PSD_DEFAULT: cfg_.psdMode = 0; break;
        case OPT_PSD_FAST: cfg_.psdMode = 1; break;
        case OPT_PSD_COMPAT: cfg_.psdMode = 2; break;
        case OPT_AUTO_RENAME: cfg_.autoRename = !cfg_.autoRename; break;
        case OPT_DBL_FULL: cfg_.dblAction = 0; break;
        case OPT_DBL_MANAGE: cfg_.dblAction = 1; break;
        case OPT_WHEEL_ON: cfg_.wheelOn = !cfg_.wheelOn; break;
        case OPT_WHEEL_PAGE: cfg_.wheelMode = 1; break;
        case OPT_WHEEL_ZOOM: cfg_.wheelMode = 0; break;
        case OPT_WHEEL_MOVE: cfg_.wheelMode = 2; break;
        case OPT_SHOT_KEY: cfg_.shotKey = !cfg_.shotKey; break;
        case OPT_SHOT_KEY_CHAR: cfg_.shotKeyChar = (cfg_.shotKeyChar + 1) % 4; break;
        case OPT_ASSOC_HINT: cfg_.assocHint = !cfg_.assocHint; break;
        case OPT_ASSOC_PROTECT: cfg_.assocProtect = !cfg_.assocProtect; break;
        case OPT_ASSOC_REMEMBER: cfg_.assocRemember = !cfg_.assocRemember; break;
        case OPT_BADGE: cfg_.badge = !cfg_.badge; break;
        case OPT_ASSOC_ALL: {
            bool all = true;
            for (int i = 0; i < kAssocCount; i++) all = all && cfg_.assocPick[i];
            for (int i = 0; i < kAssocCount; i++) cfg_.assocPick[i] = !all;
            break;
        }
        case OPT_ASSOC_APPLY: {
            if (!cfg_.assocProtect) {
                MessageBoxW(hwnd_, Tr(L"请先勾选「开启格式关联保护功能」，再应用关联。"), Tr(L"格式关联"),
                            MB_OK | MB_ICONINFORMATION);
                return;
            }
            int n = 0;
            for (int i = 0; i < kAssocCount; i++) n += cfg_.assocPick[i] ? 1 : 0;
            if (n == 0) {
                MessageBoxW(hwnd_, Tr(L"请至少勾选一个要关联的格式。"), Tr(L"格式关联"), MB_OK | MB_ICONINFORMATION);
                return;
            }
            if (!cfg_.assocRemember) {
                std::wstring msg = Tr(L"将把 ") + std::to_wstring(n) + Tr(L" 个格式关联到本程序（仅当前用户）。\n继续吗？");
                if (MessageBoxW(hwnd_, msg.c_str(), Tr(L"格式关联"), MB_YESNO | MB_ICONQUESTION) != IDYES)
                    return;
            }
            ApplyAssociation(true);
            if (cfg_.assocHint) {
                std::wstring msg = Tr(L"已设置 ") + std::to_wstring(n) + Tr(L" 个格式的默认打开方式。\n如系统仍弹「打开方式」，请在默认应用设置里选择本程序。");
                MessageBoxW(hwnd_, msg.c_str(), Tr(L"格式关联"), MB_OK | MB_ICONINFORMATION);
            }
            return;
        }
        case OPT_OPEN_DEFAULTAPPS:
            ShellExecuteW(hwnd_, L"open", L"ms-settings:defaultapps", nullptr, nullptr, SW_SHOWNORMAL);
            return;
        case OPT_ABOUT_UPDATE: {
            // 关掉设置面板再走原来的检查更新流程，进度卡片画在主窗口上
            CloseSettings(true);
            StartUpdateCheck(true);
            return;
        }
        case OPT_ABOUT_SITE:
            ShellExecuteW(hwnd_, L"open", kXpicSiteUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return;
        case OPT_ABOUT_GROUP:
            ShellExecuteW(hwnd_, L"open", kXpicGroupUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return;
        case OPT_ABOUT_AIPHOTO:
            // 独立进程下载，关掉看图王不影响
            SpawnAiPhotoDownloader(false);
            return;
        case OPT_ABOUT_DWG:
            if (DwgPluginInstalled()) {
                std::wstring dir = DwgPluginDir();
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else {
                SpawnDwgPluginDownloader();
            }
            return;
        case OPT_SLIDE_SEQ: cfg_.slideOrder = 0; break;
        case OPT_SLIDE_RAND: cfg_.slideOrder = 1; break;
        case OPT_SLIDE_LOOP: cfg_.slideLoop = !cfg_.slideLoop; break;
        case OPT_SLIDE_REVERSE: cfg_.slideReverse = !cfg_.slideReverse; break;
        case OPT_SLIDE_MINUS: if (cfg_.slideInterval > 1) cfg_.slideInterval--; break;
        case OPT_SLIDE_PLUS: if (cfg_.slideInterval < 120) cfg_.slideInterval++; break;
        case OPT_SLIDE_EFFECT: cfg_.slideEffect = (cfg_.slideEffect + 1) % 2; break;
        case OPT_SLIDE_BG: cfg_.slideBg = (cfg_.slideBg + 1) % 3; break;
        case OPT_SLIDE_START:
            CloseSettings(true);
            StartSlideshow();
            return;
        default:
            if (id >= OPT_ASSOC_ROW0 && id < OPT_ASSOC_ROW0 + kAssocCount) cfg_.assocPick[id - OPT_ASSOC_ROW0] = !cfg_.assocPick[id - OPT_ASSOC_ROW0];
            else if (id >= OPT_THUMB_PREV0 && id < OPT_THUMB_PREV0 + 8) {
                cfg_.thumbPrev[id - OPT_THUMB_PREV0] = !cfg_.thumbPrev[id - OPT_THUMB_PREV0];
                ClearThumbs();  // 重新按新开关生成缩略图
            }
            else return;
    }
    ApplySettings();
    LayoutSettings();
    Invalidate();
}

std::wstring ViewerApp::DefaultAppForExt(const wchar_t* ext) const {
    wchar_t buf[256]{};
    DWORD n = (DWORD)sizeof(buf) / sizeof(wchar_t);
    if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_FRIENDLYAPPNAME, ext, nullptr, buf, &n)) && buf[0])
        return buf;
    return Tr(L"未关联");
}

// 只写真 HKCU\Software\Classes，不动 HKLM；清理由同一按钮反向完成
void ViewerApp::ApplyAssociation(bool on) {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    auto writeProgId = [&](const std::wstring& pid) {
        HKEY hk = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, pid.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            const wchar_t* desc = Tr(L"3A 全能看图王");
            RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)desc, (DWORD)((wcslen(desc) + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
        }
        std::wstring cmdKey = pid + L"\\shell\\open\\command";
        if (RegCreateKeyExW(HKEY_CURRENT_USER, cmdKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            std::wstring cmd = L"\"" + std::wstring(exe) + L"\" \"%1\"";
            RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)cmd.c_str(),
                           (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
        }
        std::wstring iconKey = pid + L"\\DefaultIcon";
        if (RegCreateKeyExW(HKEY_CURRENT_USER, iconKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            std::wstring icon = std::wstring(exe) + L",0";
            RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)icon.c_str(),
                           (DWORD)((icon.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
        }
    };
    for (int i = 0; i < kAssocCount; i++) {
        if (!cfg_.assocPick[i]) continue;
        std::wstring ext = kAssocExts[i];
        std::wstring progId = L"ApexPix" + ext;
        HKEY hk = nullptr;
        std::wstring extKey = L"Software\\Classes\\" + ext;
        if (on) {
            if (RegCreateKeyExW(HKEY_CURRENT_USER, extKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
                RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)progId.c_str(),
                               (DWORD)((progId.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(hk);
            }
            writeProgId(L"Software\\Classes\\" + progId);
            // 兼容改名前的旧开方式缓存：UserChoice 里仍可能记着 DoubaoPicViewer.<ext>，
            // 旧 ProgID 被删掉会导致资源管理器每次打开都弹“选择一个应用”。
            writeProgId(L"Software\\Classes\\DoubaoPicViewer" + ext);
        } else {
            // 只清理指向本程序的键
            wchar_t cur[256]{};
            DWORD cb = sizeof(cur);
            if (RegGetValueW(HKEY_CURRENT_USER, extKey.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, cur, &cb) == ERROR_SUCCESS &&
                progId == cur) {
                RegDeleteKeyW(HKEY_CURRENT_USER, extKey.c_str());
            }
            RegDeleteKeyW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + progId + L"\\shell\\open\\command").c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + progId + L"\\shell\\open").c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + progId + L"\\shell").c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + progId + L"\\DefaultIcon").c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + progId).c_str());
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

// ---------------- 幻灯片 ----------------
void ViewerApp::StartSlideshow() {
    if (!doc_.Valid() && files_.empty()) return;
    if (files_.size() < 2 && !(doc_.Valid() && doc_.pageCount > 1)) return;
    slideOn_ = true;
    if (!fullscreen_) ToggleFullscreen();
    slideLast_ = GetTickCount64();
    slideFade_ = 100;
    if (!slideTimer_) slideTimer_ = SetTimer(hwnd_, 2, 100, nullptr);
    Invalidate();
}

void ViewerApp::StopSlideshow() {
    slideOn_ = false;
    if (slideTimer_) {
        KillTimer(hwnd_, 2);
        slideTimer_ = 0;
    }
    delete slidePrev_;
    slidePrev_ = nullptr;
    slideFade_ = 100;
    Invalidate();
}

void ViewerApp::SlideAdvance() {
    int total = PagesMode() ? doc_.pageCount : (int)files_.size();
    if (total < 2) return;
    int dir = cfg_.slideReverse ? -1 : 1;
    int next = -1;
    if (cfg_.slideOrder == 1) {
        for (int k = 0; k < 24; k++) {
            int r = rand() % total;
            if (r != (PagesMode() ? doc_.pageIndex : sel_)) { next = r; break; }
        }
        if (next < 0) next = rand() % total;
    } else {
        int cur = PagesMode() ? doc_.pageIndex : sel_;
        next = cur + dir;
        if (next >= total || next < 0) {
            if (!cfg_.slideLoop) {
                StopSlideshow();
                return;
            }
            next = (next < 0) ? total - 1 : 0;
        }
    }
    if (cfg_.slideEffect == 1 && doc_.bmp) {
        delete slidePrev_;
        slidePrev_ = doc_.bmp->Clone(0, 0, doc_.bmp->GetWidth(), doc_.bmp->GetHeight(),
                                     PixelFormat32bppPARGB);
        slideFade_ = 0;
    }
    if (PagesMode()) JumpToPage(next); else LoadIndex(next);
    slideLast_ = GetTickCount64();
}

void ViewerApp::OnSlideTimer() {
    if (!slideOn_) return;
    if (slideFade_ < 100) {
        slideFade_ += 12;
        if (slideFade_ > 100) slideFade_ = 100;
        InvalidateCanvas();
        if (slideFade_ >= 100) {
            delete slidePrev_;
            slidePrev_ = nullptr;
        }
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (now - slideLast_ >= (ULONGLONG)cfg_.slideInterval * 1000) SlideAdvance();
}

void ViewerApp::CopyCurrentToClipboard() {
    if (!doc_.bmp) return;
    EnsureCurrentPagePixels();
    Gdiplus::Bitmap* src = doc_.rotation ? RenderRotated(doc_.bmp, doc_.rotation) : doc_.bmp;
    if (!src) return;
    HBITMAP hbm = nullptr;
    if (src->GetHBITMAP(Gdiplus::Color(255, 255, 255, 255), &hbm) != Gdiplus::Ok || !hbm) {
        if (src != doc_.bmp) delete src;
        return;
    }
    if (OpenClipboard(hwnd_)) {
        EmptyClipboard();
        SetClipboardData(CF_BITMAP, hbm);
        CloseClipboard();
    } else {
        DeleteObject(hbm);
    }
    if (src != doc_.bmp) delete src;
}

// Ctrl+Alt+字母：把整个屏幕（多显示器合并）截到剪贴板
void ViewerApp::CaptureScreen() {
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w <= 0 || h <= 0) return;
    HDC src = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(src);
    HBITMAP bmp = CreateCompatibleBitmap(src, w, h);
    if (bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, h, src, x, y, SRCCOPY | CAPTUREBLT);
        SelectObject(mem, old);
        if (OpenClipboard(hwnd_)) {
            EmptyClipboard();
            SetClipboardData(CF_BITMAP, bmp);
            CloseClipboard();
        } else {
            DeleteObject(bmp);
        }
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, src);
}

// 文件夹穿透：在当前文件夹的父目录里找相邻文件夹
bool ViewerApp::OpenNextFolder(int dir) {
    if (folder_.empty()) return false;
    size_t slash = folder_.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    std::wstring parent = folder_.substr(0, slash);
    if (parent.size() == 2 && parent[1] == L':') parent += L"\\";
    std::vector<std::wstring> dirs;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((parent + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") != 0 &&
            wcscmp(fd.cFileName, L"..") != 0)
            dirs.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(dirs.begin(), dirs.end());
    if (dirs.empty()) return false;
    std::wstring cur = folder_;
    size_t p2 = cur.find_last_of(L"\\/");
    std::wstring curName = (p2 == std::wstring::npos) ? cur : cur.substr(p2 + 1);
    int idx = -1;
    for (size_t i = 0; i < dirs.size(); i++)
        if (_wcsicmp(dirs[i].c_str(), curName.c_str()) == 0) idx = (int)i;
    if (idx < 0) return false;
    int n = (int)dirs.size();
    int nxt = idx + dir;
    if (nxt < 0 || nxt >= n) {
        if (cfg_.folderFlow != 2) return false;
        nxt = (nxt < 0) ? n - 1 : 0;
    }
    LoadFolder(parent + L"\\" + dirs[nxt], L"");
    return true;
}

void ViewerApp::InvalidateCanvas() {
    RECT r = rcCanvas_;
    InvalidateRect(hwnd_, &r, FALSE);
}

void ViewerApp::InvalidateSide() {
    RECT r = rcSide_;
    InvalidateRect(hwnd_, &r, FALSE);
}

LRESULT CALLBACK ViewerApp::RenameEditProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto& app = ViewerApp::Get();
    if (m == WM_KEYDOWN) {
        if (w == VK_RETURN) {
            app.CommitRename(true);
            return 0;
        }
        if (w == VK_ESCAPE) {
            app.CommitRename(false);
            return 0;
        }
    }
    if (m == WM_CHAR && (w == VK_RETURN || w == VK_ESCAPE)) return 0;
    if (m == WM_NCDESTROY) {
        SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)&DefWindowProcW);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------- 资源管理器缩略图提供程序注册 ----------------
// 写 HKCU\Software\Classes：当前用户生效、免管理员、可随时 --unregister-thumbs 撤销
static const wchar_t* kThumbClsid = L"{9C6E1B7A-3C0D-4B57-8A2E-5F1D2C3B4A61}";
static const wchar_t* kThumbHandlerGuid = L"{e357fccd-a995-4576-b01f-234630154e96}";

// 只接管 Windows 自己解不出来的格式。系统本来就有缩略图的（jpg/png/gif/tif/webp/heic…）
// 和 CorelDRAW 已注册的 cdr 都不碰，免得把系统里更快的处理器换成慢的。
static const wchar_t* kThumbExts[] = {
    L".psd", L".psb", L".pdf", L".ai",  L".eps", L".ps",  L".svg", L".dxf",
    L".emf", L".wmf", L".exr", L".qoi", L".dds", L".cr2", L".cr3", L".nef",
    L".arw", L".dng", L".raf", L".orf", L".rw2"};
static const int kThumbExtCount = (int)(sizeof(kThumbExts) / sizeof(kThumbExts[0]));

// 在指定根键下写 CLSID + 各扩展名的缩略图处理器（HKLM 需要管理员，失败就只留在 HKCU）
static bool WriteThumbKeys(HKEY root, const std::wstring& dll) {
    std::wstring clsidKey = std::wstring(L"Software\\Classes\\CLSID\\") + kThumbClsid;
    HKEY k = nullptr;
    if (RegCreateKeyExW(root, clsidKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) !=
        ERROR_SUCCESS)
        return false;
    const wchar_t* name = Tr(L"3A 全能看图王 缩略图");
    RegSetValueExW(k, nullptr, 0, REG_SZ, (const BYTE*)name,
                   (DWORD)((wcslen(name) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);

    std::wstring inproc = clsidKey + L"\\InprocServer32";
    if (RegCreateKeyExW(root, inproc.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) ==
        ERROR_SUCCESS) {
        RegSetValueExW(k, nullptr, 0, REG_SZ, (const BYTE*)dll.c_str(),
                       (DWORD)((dll.size() + 1) * sizeof(wchar_t)));
        const wchar_t* model = L"Apartment";
        RegSetValueExW(k, L"ThreadingModel", 0, REG_SZ, (const BYTE*)model,
                       (DWORD)((wcslen(model) + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
    for (int i = 0; i < kThumbExtCount; ++i) {
        std::wstring sub = std::wstring(L"Software\\Classes\\") + kThumbExts[i] +
                           L"\\ShellEx\\" + kThumbHandlerGuid;
        if (RegCreateKeyExW(root, sub.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) ==
            ERROR_SUCCESS) {
            RegSetValueExW(k, nullptr, 0, REG_SZ, (const BYTE*)kThumbClsid,
                           (DWORD)((wcslen(kThumbClsid) + 1) * sizeof(wchar_t)));
            RegCloseKey(k);
        }
    }
    return true;
}

static int RegisterThumbProvider(bool install) {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring exePath = exe;
    size_t slash = exePath.find_last_of(L'\\');
    std::wstring dir = (slash == std::wstring::npos) ? L"" : exePath.substr(0, slash + 1);
    std::wstring dll = dir + L"thumbprov.dll";

    std::wstring clsidKey = std::wstring(L"Software\\Classes\\CLSID\\") + kThumbClsid;
    if (!install) {
        for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
            SHDeleteKeyW(root, clsidKey.c_str());
            for (int i = 0; i < kThumbExtCount; ++i) {
                std::wstring sub = std::wstring(L"Software\\Classes\\") + kThumbExts[i] +
                                   L"\\ShellEx\\" + kThumbHandlerGuid;
                SHDeleteKeyW(root, sub.c_str());
            }
        }
        return 0;
    }

    bool hkcu = WriteThumbKeys(HKEY_CURRENT_USER, dll);
    bool hklm = WriteThumbKeys(HKEY_LOCAL_MACHINE, dll);  // 有管理员权限时一起写，最稳
    return (hkcu || hklm) ? 0 : 1;
}
static bool ThumbProviderInstalled() {
    const wchar_t* sub = L"Software\\Classes\\.psd\\ShellEx\\{e357fccd-a995-4576-b01f-234630154e96}";
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        HKEY k = nullptr;
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &k) == ERROR_SUCCESS) {
            wchar_t v[64]{};
            DWORD cb = sizeof(v), type = 0;
            LONG r = RegQueryValueExW(k, nullptr, nullptr, &type, (BYTE*)v, &cb);
            RegCloseKey(k);
            if (r == ERROR_SUCCESS && _wcsicmp(v, kThumbClsid) == 0) return true;
        }
    }
    return false;
}
// ---------------- 自动更新：界面与流程 ----------------
// 参照 AiPhoto：查到新版本先默默下好（下到 %LOCALAPPDATA%\3A 全能看图王\updates），
// 下完提示「立即重启」；没点的话下次启动静默装（新版本起来后会自己清掉 pending）。

void ViewerApp::UpdLayout() {
    SetRectEmpty(&rcUpdCard_);
    SetRectEmpty(&rcUpdB1_);
    SetRectEmpty(&rcUpdB2_);
    if (updState_ == 0 || W_ <= 0 || H_ <= 0) return;

    int cw = S(470);
    int ch = (updState_ == 2 && !updNotes_.empty())
                 ? S(158)
                 : (updState_ == 3 || updState_ == 6 ? S(132) : S(116));
    int x = (W_ - cw) / 2;
    int y = H_ - S(56) - S(18) - ch;
    if (y < S(64)) y = S(64);
    rcUpdCard_ = {x, y, x + cw, y + ch};

    int bw = S(96), bh = S(32), pad = S(16);
    int by = rcUpdCard_.bottom - pad - bh;
    rcUpdB1_ = {rcUpdCard_.right - pad - bw, by, rcUpdCard_.right - pad, by + bh};
    if (updState_ == 2 || updState_ == 4 || updState_ == 6)
        rcUpdB2_ = {rcUpdB1_.left - S(8) - bw, by, rcUpdB1_.left - S(8), by + bh};
}

int ViewerApp::UpdHitTest(int x, int y) const {
    if (updState_ == 0) return 0;
    POINT p{x, y};
    if (rcUpdB1_.right > rcUpdB1_.left && PtInRect(&rcUpdB1_, p)) return 1;
    if (rcUpdB2_.right > rcUpdB2_.left && PtInRect(&rcUpdB2_, p)) return 2;
    return 0;
}

void ViewerApp::UpdAction(int which) {
    if (which == 1) {
        if (updState_ == 2) {
            StartUpdateDownload();
        } else if (updState_ == 3) {
            updState_ = 0;  // 后台继续下，下完再弹卡片
            updHover_ = 0;
            Invalidate();
        } else if (updState_ == 4) {
            ApplyUpdateNow();
        } else if (updState_ == 5) {
            updState_ = 0;
            Invalidate();
        } else if (updState_ == 6) {
            StartUpdateCheck(true);
        }
        return;
    }
    // which == 2
    if (updState_ == 6) UpdClearPending();
    updState_ = 0;
    updHover_ = 0;
    Invalidate();
}

void ViewerApp::StartUpdateCheck(bool manual) {
    if (InterlockedCompareExchange(&updBusy_, 1, 0) != 0) {
        if (manual)
            MessageBoxW(hwnd_, Tr(L"正在检查或下载更新，请稍候再看。"), Tr(L"检查更新"),
                        MB_OK | MB_ICONINFORMATION);
        return;
    }
    updManual_ = manual;
    updState_ = manual ? 1 : 0;  // 自动检查完全静默，不显示「检查中」
    updError_.clear();
    UpdLayout();
    Invalidate();
    HWND hw = hwnd_;
    std::thread([hw]() {
        auto* r = new Upd::Latest(Upd::FetchLatest());
        if (!PostMessageW(hw, WM_APP + 40, 0, (LPARAM)r)) delete r;
    }).detach();
}

void ViewerApp::StartUpdateDownload(bool silent) {
    if (updPackage_.empty()) return;
    if (InterlockedCompareExchange(&updBusy_, 1, 0) != 0) return;
    updState_ = 3;  // 自动/手动下载都显示更新提示卡片
    InterlockedExchange(&updPct_, 0);
    UpdLayout();
    Invalidate();
    if (!updTimer_) updTimer_ = SetTimer(hwnd_, 10, 150, nullptr);

    std::wstring url = updPackage_;
    std::wstring name = updFileName_;
    if (name.empty()) name = L"ApexPix-update.exe";
    std::wstring safe;
    for (wchar_t c : name)
        if (iswalnum(c) || c == L'.' || c == L'-' || c == L'_') safe.push_back(c);
    if (safe.empty()) safe = L"ApexPix-update.exe";
    std::wstring path = Upd::UpdatesDir() + L"\\" + safe;
    DeleteFileW(path.c_str());

    HWND hw = hwnd_;
    volatile LONG* pct = &updPct_;
    std::thread([hw, url, path, pct, silent]() {
        auto* d = new UpdDone();
        d->silent = silent;
        std::wstring err;
        bool ok = false;
        for (int attempt = 1; attempt <= 3 && !ok; ++attempt) {
            if (attempt == 1) InterlockedExchange(pct, 0);  // 重试时保留断点百分比，不闪回 0%
            err.clear();
            ok = Upd::DownloadMulti(url, path, pct, &err, nullptr, 12, true);
            if (!ok && attempt < 3) {
                Upd::Log(Tr(L"ui: 下载失败（第 %d 次）%ls，续传重试"), attempt, err.c_str());
                Sleep(1500 * attempt);
            }
        }
        std::wstring finalPath = path;
        if (ok && path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".zip") == 0) {
            std::wstring dir = path.substr(0, path.size() - 4);
            std::wstring exe;
            if (!Upd::ExtractZip(path, dir, &exe, &err))
                ok = false;
            else
                finalPath = exe;
        }
        d->ok = ok;
        if (!ok) wcsncpy(d->err, err.c_str(), 255);
        wcsncpy(d->path, finalPath.c_str(), MAX_PATH - 1);
        if (!PostMessageW(hw, WM_APP + 41, 0, (LPARAM)d)) delete d;
    }).detach();
}

void ViewerApp::ApplyUpdateNow(bool silent) {
    if (updPackage_.empty() ||
        GetFileAttributesW(updPackage_.c_str()) == INVALID_FILE_ATTRIBUTES) {
        UpdClearPending();
        if (silent) {
            Upd::Log(Tr(L"ui: 静默安装失败：安装包不见了"));
            return;
        }
        updState_ = 6;
        updError_ = Tr(L"安装包不见了，请重新下载");
        UpdLayout();
        Invalidate();
        return;
    }
    wchar_t target[MAX_PATH]{};
    GetModuleFileNameW(nullptr, target, MAX_PATH);
    Upd::Log(Tr(L"ui: 安装 pkg=%ls installer=%d"), updPackage_.c_str(), updInstaller_ ? 1 : 0);
    bool launched = updInstaller_ ? Upd::LaunchInstallerUpdate(updPackage_, target)
                                  : Upd::LaunchApply(updPackage_, target);
    if (!launched) {
        Upd::Log(Tr(L"ui: 启动更新进程失败"));
        if (silent) return;
        updState_ = 6;
        updError_ = Tr(L"无法启动新版本，可到发布页手动下载");
        UpdLayout();
        Invalidate();
        return;
    }
    if (updInstaller_) UpdClearPending();  // 安装包自己会重启程序，清掉待装标记避免二次启动安装
    DestroyWindow(hwnd_);  // 剩下的交给新进程：等本进程退出 → 覆盖 → 重启
}

void ViewerApp::UpdSavePending() {
    std::wstring ini = Upd::PendingFile();
    // 只存文件名：避免 ini 走 ANSI 码页时中文路径被写坏
    std::wstring name = updPackage_;
    size_t sl = name.find_last_of(L"\\/");
    if (sl != std::wstring::npos) name = name.substr(sl + 1);
    wchar_t tries[16];
    wsprintfW(tries, L"%d", updTries_);
    WritePrivateProfileStringW(L"Pending", L"Version", updVersion_.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Pending", L"File", name.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Pending", L"Install", updInstaller_ ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"Pending", L"Tries", tries, ini.c_str());
}

void ViewerApp::UpdClearPending() {
    DeleteFileW(Upd::PendingFile().c_str());
}

void ViewerApp::UpdLoadPending() {
    std::wstring ini = Upd::PendingFile();
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    wchar_t ver[64]{}, file[MAX_PATH]{};
    GetPrivateProfileStringW(L"Pending", L"Version", L"", ver, 64, ini.c_str());
    GetPrivateProfileStringW(L"Pending", L"File", L"", file, MAX_PATH, ini.c_str());
    int tries = (int)GetPrivateProfileIntW(L"Pending", L"Tries", 0, ini.c_str());
    std::wstring pkg = file;
    if (!pkg.empty() && pkg.find(L':') == std::wstring::npos)  // 存的是文件名
        pkg = Upd::UpdatesDir() + L"\\" + pkg;
    if (!ver[0] || pkg.empty() || GetFileAttributesW(pkg.c_str()) == INVALID_FILE_ATTRIBUTES ||
        Upd::CompareVersion(ver, XPIC_VERSION) <= 0 || tries > 0) {
        UpdClearPending();
        DeleteFileW(pkg.c_str());
        return;
    }
    updVersion_ = ver;
    updPackage_ = pkg;
    updInstaller_ = GetPrivateProfileIntW(L"Pending", L"Install", 0, ini.c_str()) != 0;
    updTries_ = 0;
    updPending_ = true;  // 先等更新检查拿到最新版本；若已有更新版则丢弃旧包直接下最新版
}