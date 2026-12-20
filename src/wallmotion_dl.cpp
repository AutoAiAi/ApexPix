#include "wallmotion_dl.h"
#include "i18n.h"
#include "updater.h"

#include <windows.h>
#include <shellapi.h>

#include <string>
#include <thread>

namespace {

const wchar_t* const kCls = L"XPicWallMotionDownloader";
const UINT WM_WM_DONE = WM_APP + 72;
const UINT_PTR kTimer = 12;

enum WmState { WM_DOWN, WM_OK, WM_FAIL, WM_CANCEL };

struct WallUi {
    WmState st = WM_DOWN;
    volatile LONG pct = 0;
    volatile LONG cancel = 0;
    volatile LONG running = 0;
    volatile LONG64 total = 0;
    std::wstring path, err, runExe;
    HWND hwnd = nullptr;
    int dpi = 96;
    int hot = 0;  // 1 = 右按钮 2 = 左按钮
    RECT rb1{}, rb2{};
    bool b1Primary = true;
    std::wstring b1, b2;
    long long lastBytes = 0;
    DWORD lastMs = 0;
    double speed = 0.0;
};

int g_dpi = 96;
inline int P(int v) { return MulDiv(v, g_dpi, 96); }

HFONT Font(int px, int weight) {
    return CreateFontW(-P(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

void TextIn(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF col, UINT flags) {
    HFONT old = (HFONT)SelectObject(dc, f);
    SetTextColor(dc, col);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, s.c_str(), (int)s.size(), &r, flags);
    SelectObject(dc, old);
}

void FillRound(HDC dc, RECT r, int rad, COLORREF c) {
    HBRUSH br = CreateSolidBrush(c);
    HPEN pn = CreatePen(PS_SOLID, 1, c);
    HBRUSH ob = (HBRUSH)SelectObject(dc, br);
    HPEN op = (HPEN)SelectObject(dc, pn);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad * 2, rad * 2);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pn);
}

void StrokeRound(HDC dc, RECT r, int rad, COLORREF c) {
    HPEN pn = CreatePen(PS_SOLID, 1, c);
    HPEN op = (HPEN)SelectObject(dc, pn);
    HBRUSH ob = (HBRUSH)SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad * 2, rad * 2);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pn);
}

void SetupButtons(WallUi* ui) {
    switch (ui->st) {
        case WM_DOWN:
            ui->b1 = Tr(L"取消");
            ui->b2 = Tr(L"最小化");
            ui->b1Primary = false;
            break;
        case WM_CANCEL:
            ui->b1 = Tr(L"重新下载");
            ui->b2 = Tr(L"关闭");
            ui->b1Primary = true;
            break;
        case WM_OK:
            ui->b1 = Tr(L"关闭");
            ui->b2 = Tr(L"打开下载目录");
            ui->b1Primary = true;
            break;
        default:
            ui->b1 = Tr(L"重试");
            ui->b2 = Tr(L"关闭");
            ui->b1Primary = true;
            break;
    }
}

void LayoutButtons(WallUi* ui) {
    RECT rc;
    GetClientRect(ui->hwnd, &rc);
    int bw = P(116), bh = P(34), gap = P(10);
    int right = rc.right - P(26), bottom = rc.bottom - P(22);
    ui->rb1 = {right - bw, bottom - bh, right, bottom};
    ui->rb2 = {right - bw - gap - bw, bottom - bh, right - bw - gap, bottom};
}

std::wstring HumanMB(long long bytes) {
    wchar_t b[64];
    swprintf_s(b, 64, L"%.1f MB", (double)bytes / 1048576.0);
    return b;
}

void Paint(WallUi* ui, HDC dc) {
    RECT rc;
    GetClientRect(ui->hwnd, &rc);
    HBRUSH bg = CreateSolidBrush(RGB(255, 255, 255));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);

    int L = P(28), R = rc.right - P(28);
    HFONT fTitle = Font(19, FW_SEMIBOLD);
    HFONT fBody = Font(13, FW_NORMAL);
    HFONT fSmall = Font(12, FW_NORMAL);
    HFONT fNum = Font(20, FW_SEMIBOLD);

    RECT rTitle{L, P(22), R, P(22) + P(34)};
    std::wstring title;
    switch (ui->st) {
        case WM_DOWN: title = Tr(L"正在下载 3A 动态桌面"); break;
        case WM_OK: title = Tr(L"下载完成，正在启动 3A 动态桌面"); break;
        case WM_CANCEL: title = Tr(L"已取消下载"); break;
        default: title = Tr(L"下载失败"); break;
    }
    TextIn(dc, title, rTitle, fTitle, RGB(31, 35, 41), DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    RECT body{L, P(66), R, rc.bottom - P(70)};
    switch (ui->st) {
        case WM_DOWN: {
            LONG p = InterlockedCompareExchange(&ui->pct, 0, 0);
            if (p < 0) p = 0;
            if (p > 100) p = 100;
            long long total = (long long)InterlockedCompareExchange64(&ui->total, 0, 0);

            RECT l1{L, P(76), R, P(76) + P(26)};
            std::wstring line1 = total > 0
                                     ? Tr(L"已下载 ") + HumanMB(total * p / 100) + L" / " + HumanMB(total)
                                     : Tr(L"正在连接下载服务器…");
            if (total > 0 && ui->speed > 1.0) {
                wchar_t sp[64];
                if (ui->speed >= 1048576.0)
                    swprintf_s(sp, 64, L"  ·  %.1f MB/s", ui->speed / 1048576.0);
                else
                    swprintf_s(sp, 64, L"  ·  %ld KB/s", (long)(ui->speed / 1024.0));
                line1 += sp;
            }
            TextIn(dc, line1, l1, fBody, RGB(100, 106, 115), DT_LEFT | DT_SINGLELINE | DT_VCENTER);

            RECT num{P(200), P(64), R, P(64) + P(34)};
            wchar_t pc[16];
            wsprintfW(pc, L"%ld%%", p);
            TextIn(dc, pc, num, fNum, RGB(51, 112, 255), DT_RIGHT | DT_SINGLELINE | DT_VCENTER);

            RECT track{L, P(112), R, P(112) + P(10)};
            FillRound(dc, track, P(5), RGB(239, 240, 241));
            if (p > 0) {
                RECT fill = track;
                fill.right = track.left + (int)((long long)(track.right - track.left) * p / 100);
                if (fill.right - fill.left < P(10)) fill.right = fill.left + P(10);
                FillRound(dc, fill, P(5), RGB(51, 112, 255));
            }

            RECT l2{L, P(134), R, P(134) + P(24)};
            TextIn(dc, Tr(L"正在从 GitHub 下载最新版 · 关掉看图王不影响下载 · 可最小化到任务栏"),
                   l2, fSmall, RGB(140, 145, 152), DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            break;
        }
        case WM_OK: {
            std::wstring s = Tr(L"最新版已下载并启动，入口在系统托盘（右下角白色小鱼图标）。\n\n") + ui->path;
            TextIn(dc, s, body, fBody, RGB(100, 106, 115), DT_LEFT | DT_TOP | DT_WORDBREAK);
            break;
        }
        default: {
            std::wstring s = ui->err.empty() ? Tr(L"下载没有完成，可以重试一次。") : ui->err;
            TextIn(dc, s, body, fBody, RGB(100, 106, 115), DT_LEFT | DT_TOP | DT_WORDBREAK);
            break;
        }
    }

    LayoutButtons(ui);
    auto drawBtn = [&](RECT b, const std::wstring& text, bool primary, bool hot) {
        int rad = P(6);
        if (primary) {
            FillRound(dc, b, rad, hot ? RGB(29, 91, 232) : RGB(51, 112, 255));
            TextIn(dc, text, b, fBody, RGB(255, 255, 255), DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        } else {
            FillRound(dc, b, rad, hot ? RGB(235, 237, 240) : RGB(245, 246, 247));
            StrokeRound(dc, b, rad, RGB(222, 224, 227));
            TextIn(dc, text, b, fBody, RGB(31, 35, 41), DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        }
    };
    drawBtn(ui->rb1, ui->b1, ui->b1Primary, ui->hot == 1);
    drawBtn(ui->rb2, ui->b2, false, ui->hot == 2);

    DeleteObject(fTitle);
    DeleteObject(fBody);
    DeleteObject(fSmall);
    DeleteObject(fNum);
}

void StartDownload(WallUi* ui);

void OnButton(WallUi* ui, int idx) {
    switch (ui->st) {
        case WM_DOWN:
            if (idx == 1) {
                InterlockedExchange(&ui->cancel, 1);
                ui->b1 = Tr(L"正在取消…");
                InvalidateRect(ui->hwnd, nullptr, FALSE);
            } else {
                ShowWindow(ui->hwnd, SW_MINIMIZE);
            }
            break;
        case WM_OK:
            if (idx == 1) DestroyWindow(ui->hwnd);
            else {
                std::wstring path = ui->path;
                size_t slash = path.find_last_of(L"\\/");
                std::wstring dir = slash == std::wstring::npos ? Upd::PackagesDir() : path.substr(0, slash);
                ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        default:
            if (idx == 1) StartDownload(ui);
            else DestroyWindow(ui->hwnd);
            break;
    }
}

void StartDownload(WallUi* ui) {
    ui->st = WM_DOWN;
    SetupButtons(ui);
    InterlockedExchange(&ui->pct, 0);
    InterlockedExchange(&ui->cancel, 0);
    InterlockedExchange(&ui->running, 1);
    InterlockedExchange64(&ui->total, 0);
    ui->err.clear();
    ui->lastBytes = 0;
    ui->lastMs = 0;
    ui->speed = 0.0;
    SetTimer(ui->hwnd, kTimer, 120, nullptr);
    InvalidateRect(ui->hwnd, nullptr, FALSE);

    HWND h = ui->hwnd;
    // 独立线程下载：窗口关闭只置空 hwnd 并请求取消，ui 随进程结束回收
    std::thread([ui, h]() {
        WallUi* u = ui;
        auto pkg = Upd::FetchWallMotionPkg();
        if (!pkg.ok) {
            u->st = WM_FAIL;
            u->err = pkg.error.empty() ? Tr(L"没能取到最新版地址，请检查网络后重试。") : pkg.error;
            InterlockedExchange(&u->running, 0);
            if (u->hwnd) PostMessageW(h, WM_WM_DONE, 0, 0);
            return;
        }
        std::wstring name = pkg.fileName.empty() ? L"3A-WallMotion.exe" : pkg.fileName;
        if (name.size() < 4 || _wcsicmp(name.c_str() + name.size() - 4, L".exe") != 0)
            name += L".exe";
        // 每个版本单独目录，保留原文件名；旧版本正在运行也不会占用新版本文件
        std::wstring dir = Upd::PackagesDir() + L"\\WallMotion";
        if (!pkg.version.empty()) dir += L"\\v" + pkg.version;
        CreateDirectoryW((Upd::PackagesDir() + L"\\WallMotion").c_str(), nullptr);
        CreateDirectoryW(dir.c_str(), nullptr);
        u->path = dir + L"\\" + name;
        InterlockedExchange64(&u->total, pkg.size);
        Upd::Log(L"wallmotion(dl): %ls -> %ls size=%lld", pkg.url.c_str(), u->path.c_str(), pkg.size);

        bool cached = false;
        if (pkg.size > 0) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(u->path.c_str(), GetFileExInfoStandard, &fad) &&
                (((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) == pkg.size)
                cached = true;
        }
        bool ok = cached;
        if (cached) {
            InterlockedExchange(&u->pct, 100);
        } else {
            ok = Upd::DownloadMulti(pkg.url, u->path, &u->pct, &u->err, &u->cancel, 8, false);
        }
        bool cancelled = (!ok && InterlockedCompareExchange(&u->cancel, 0, 0) != 0);
        if (cancelled) u->err = Tr(L"下载已停止，下次重新开始。");
        u->st = ok ? WM_OK : (cancelled ? WM_CANCEL : WM_FAIL);
        if (ok) u->runExe = u->path;
        InterlockedExchange(&u->running, 0);
        if (u->hwnd) PostMessageW(h, WM_WM_DONE, ok ? 1 : 0, 0);
    }).detach();
}

LRESULT CALLBACK WallProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    WallUi* ui = (WallUi*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
        case WM_CREATE: {
            CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
            ui = (WallUi*)cs->lpCreateParams;
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)ui);
            ui->hwnd = h;
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            if (!ui) break;
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);
            HDC buf = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
            HBITMAP ob = (HBITMAP)SelectObject(buf, bmp);
            Paint(ui, buf);
            BitBlt(dc, 0, 0, rc.right, rc.bottom, buf, 0, 0, SRCCOPY);
            SelectObject(buf, ob);
            DeleteObject(bmp);
            DeleteDC(buf);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!ui) break;
            POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
            int hot = 0;
            if (PtInRect(&ui->rb1, p)) hot = 1;
            else if (PtInRect(&ui->rb2, p)) hot = 2;
            if (hot != ui->hot) {
                ui->hot = hot;
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_LBUTTONUP: {
            if (!ui) break;
            POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
            if (PtInRect(&ui->rb1, p)) OnButton(ui, 1);
            else if (PtInRect(&ui->rb2, p)) OnButton(ui, 2);
            return 0;
        }
        case WM_TIMER:
            if (wp == kTimer) {
                if (ui) {
                    LONG p = InterlockedCompareExchange(&ui->pct, 0, 0);
                    long long total = (long long)InterlockedCompareExchange64(&ui->total, 0, 0);
                    long long bytes = total > 0 ? total * (p < 0 ? 0 : p) / 100 : 0;
                    DWORD now = GetTickCount();
                    if (!ui->lastMs) {
                        ui->lastMs = now;
                        ui->lastBytes = bytes;
                    } else if (now > ui->lastMs && bytes > ui->lastBytes) {
                        double inst = (double)(bytes - ui->lastBytes) * 1000.0 /
                                      (double)(now - ui->lastMs);
                        ui->speed = ui->speed > 0 ? ui->speed * 0.6 + inst * 0.4 : inst;
                        ui->lastMs = now;
                        ui->lastBytes = bytes;
                    }
                }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            break;
        case WM_WM_DONE: {
            if (!ui) break;
            KillTimer(h, kTimer);
            SetupButtons(ui);
            InvalidateRect(h, nullptr, FALSE);
            if (wp == 1 && !ui->runExe.empty()) {
                HINSTANCE r = ShellExecuteW(nullptr, L"open", ui->runExe.c_str(), nullptr, nullptr,
                                            SW_SHOWNORMAL);
                if ((INT_PTR)r <= 32) {
                    ui->st = WM_FAIL;
                    ui->err = Tr(L"最新版下好了，但启动失败，可以用「打开下载目录」手动运行。");
                    SetupButtons(ui);
                    InvalidateRect(h, nullptr, FALSE);
                }
            }
            return 0;
        }
        case WM_CLOSE:
            if (ui) {
                if (InterlockedCompareExchange(&ui->running, 0, 0) != 0)
                    InterlockedExchange(&ui->cancel, 1);
            }
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            if (ui) ui->hwnd = nullptr;
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int ScaleFromScreen() {
    HDC dc = GetDC(nullptr);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    if (dpi < 96) dpi = 96;
    return dpi;
}

}  // namespace

int RunWallMotionDownloader() {
    g_dpi = ScaleFromScreen();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WallProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    WallUi* ui = new WallUi();
    ui->dpi = g_dpi;
    ui->st = WM_DOWN;
    SetupButtons(ui);

    int cw = P(560), ch = P(300);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    RECT frame{0, 0, cw, ch};
    AdjustWindowRectEx(&frame, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE,
                       WS_EX_DLGMODALFRAME);
    int ww = frame.right - frame.left, wh = frame.bottom - frame.top;
    int x = (sw - ww) / 2, y = (sh - wh) / 2;

    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_APPWINDOW, kCls,
                             Tr(L"下载 3A 动态桌面"),
                             WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                             x, y, ww, wh, nullptr, nullptr, wc.hInstance, ui);
    if (!h) return 1;
    ShowWindow(h, SW_SHOW);
    UpdateWindow(h);
    StartDownload(ui);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

bool SpawnWallMotionDownloader() {
    if (HWND ex = FindWindowW(kCls, nullptr)) {
        if (IsIconic(ex)) ShowWindow(ex, SW_RESTORE);
        SetForegroundWindow(ex);
        return true;
    }
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    std::wstring cmd = std::wstring(L"\"") + exe + L"\" --wallmotion-download";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, const_cast<wchar_t*>(cmd.c_str()), nullptr, nullptr, FALSE,
                        CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}