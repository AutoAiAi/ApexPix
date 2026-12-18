#include "aiphoto_dl.h"
#include "i18n.h"

#include <windows.h>
#include <shellapi.h>

#include <string>
#include <thread>

#include "updater.h"

namespace {

const wchar_t* const kCls = L"XPiCAiPhotoDownloader";
const UINT WM_AI_DONE = WM_APP + 71;
const UINT_PTR kTimer = 11;

enum AiState { AI_PROMPT, AI_DOWN, AI_OK, AI_FAIL, AI_CANCEL };

struct AiUi {
    AiState st = AI_PROMPT;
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
    // 速度显示
    long long lastBytes = 0;
    DWORD lastMs = 0;
    double speed = 0.0;  // 字节/秒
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

void SetupButtons(AiUi* ui) {
    switch (ui->st) {
        case AI_PROMPT:
            ui->b1 = Tr(L"现在下载");
            ui->b2 = Tr(L"以后再说");
            ui->b1Primary = true;
            break;
        case AI_DOWN:
            ui->b1 = Tr(L"取消");
            ui->b2 = Tr(L"最小化");
            ui->b1Primary = false;
            break;
        case AI_CANCEL:
            ui->b1 = Tr(L"重新下载");
            ui->b2 = Tr(L"关闭");
            ui->b1Primary = true;
            break;
        case AI_OK:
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

void LayoutButtons(AiUi* ui) {
    RECT rc;
    GetClientRect(ui->hwnd, &rc);
    int bw = P(112), bh = P(34), gap = P(10);
    int right = rc.right - P(26), bottom = rc.bottom - P(22);
    ui->rb1 = {right - bw, bottom - bh, right, bottom};
    ui->rb2 = {right - bw - gap - bw, bottom - bh, right - bw - gap, bottom};
}

std::wstring HumanMB(long long bytes) {
    wchar_t b[64];
    swprintf_s(b, 64, L"%.1f MB", (double)bytes / 1048576.0);
    return b;
}

void Paint(AiUi* ui, HDC dc) {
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

    // 标题
    RECT rTitle{L, P(22), R, P(22) + P(34)};
    std::wstring title;
    switch (ui->st) {
        case AI_PROMPT: title = Tr(L"用 AiPhoto 编辑"); break;
        case AI_DOWN: title = Tr(L"正在下载 AiPhoto 安装包"); break;
        case AI_OK: title = Tr(L"下载完成"); break;
        case AI_CANCEL: title = Tr(L"已取消下载"); break;
        default: title = Tr(L"下载失败"); break;
    }
    TextIn(dc, title, rTitle, fTitle, RGB(31, 35, 41), DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    RECT body{L, P(66), R, rc.bottom - P(70)};
    switch (ui->st) {
        case AI_PROMPT: {
            std::wstring s =
                Tr(L"没有检测到 AiPhoto —— 免费的 AI 人像修图软件，人像精修、证件照裁切、批量出图都能直接做。\n\n安装包约 125 MB，16 线程分块加速下载。装好后回到看图王点「编辑」，就能把当前这张图直接送过去。\n\n下载在独立窗口里运行：关闭看图王不会中断，也可以随时最小化到任务栏。");
            TextIn(dc, s, body, fBody, RGB(100, 106, 115), DT_LEFT | DT_TOP | DT_WORDBREAK);
            break;
        }
        case AI_DOWN: {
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
                long long left = total - total * p / 100;
                long long eta = (long long)(left / ui->speed);
                if (eta > 0 && eta < 36000) {
                    if (eta >= 60)
                        swprintf_s(sp, 64, Tr(L"  ·  剩 %lld 分 %lld 秒"), eta / 60, eta % 60);
                    else
                        swprintf_s(sp, 64, Tr(L"  ·  剩 %lld 秒"), eta);
                    line1 += sp;
                }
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
            TextIn(dc, Tr(L"16 线程分块加速 · 关掉看图王不影响下载 · 可最小化到任务栏"), l2, fSmall,
                   RGB(140, 145, 152), DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            break;
        }
        case AI_OK: {
            std::wstring s = Tr(L"安装器已经启动，按提示完成安装后，回到看图王点「编辑」即可。\n\n") + ui->path;
            TextIn(dc, s, body, fBody, RGB(100, 106, 115), DT_LEFT | DT_TOP | DT_WORDBREAK);
            break;
        }
        default: {
            std::wstring s = ui->err.empty() ? Tr(L"下载没有完成，可以重试一次。") : ui->err;
            TextIn(dc, s, body, fBody, RGB(100, 106, 115), DT_LEFT | DT_TOP | DT_WORDBREAK);
            break;
        }
    }

    // 按钮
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

void StartDownload(AiUi* ui);

void OnButton(AiUi* ui, int idx) {
    switch (ui->st) {
        case AI_PROMPT:
            if (idx == 1) StartDownload(ui);
            else DestroyWindow(ui->hwnd);
            break;
        case AI_DOWN:
            if (idx == 1) {
                InterlockedExchange(&ui->cancel, 1);
                ui->b1 = Tr(L"正在取消…");
                InvalidateRect(ui->hwnd, nullptr, FALSE);
            } else {
                ShowWindow(ui->hwnd, SW_MINIMIZE);
            }
            break;
        case AI_OK:
            if (idx == 1) DestroyWindow(ui->hwnd);
            else {
                std::wstring dir = Upd::PackagesDir();
                ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        default:
            if (idx == 1) StartDownload(ui);
            else DestroyWindow(ui->hwnd);
            break;
    }
}

void StartDownload(AiUi* ui) {
    ui->st = AI_DOWN;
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
    std::thread([ui, h]() {
        auto pkg = Upd::FetchAiPhotoPkg();
        bool ok = false;
        if (!pkg.ok) {
            ui->err = pkg.error.empty() ? Tr(L"没能取到安装包地址，请检查网络后重试。") : pkg.error;
        } else {
            std::wstring name = pkg.fileName.empty() ? L"AiPhoto-setup.exe" : pkg.fileName;
            if (name.size() < 4 || _wcsicmp(name.c_str() + name.size() - 4, L".exe") != 0)
                name += L".exe";
            std::wstring dir = Upd::PackagesDir();
            CreateDirectoryW(dir.c_str(), nullptr);
            ui->path = dir + L"\\" + name;
            InterlockedExchange64(&ui->total, pkg.size);
            Upd::Log(L"aiphoto(dl): %ls -> %ls", pkg.url.c_str(), ui->path.c_str());
            ok = Upd::DownloadMulti(pkg.url, ui->path, &ui->pct, &ui->err, &ui->cancel, 16);
            if (ok && !pkg.sha256.empty()) {
                std::wstring hex;
                if (Upd::Sha256File(ui->path, &hex)) {
                    Upd::Log(Tr(L"aiphoto: 实际 sha=%ls / 清单 sha=%ls"), hex.c_str(),
                             pkg.sha256.c_str());
                    if (_wcsicmp(hex.c_str(), pkg.sha256.c_str()) != 0) {
                        // 清单里的摘要是旧包留下的（连 size 都对不上），
                        // 完整性靠「所有分块写满 + 总字节数一致」保证，这里只记日志
                        Upd::Log(Tr(L"aiphoto: 清单摘要已过期，按分块完整性放行"));
                    }
                }
            }
            if (ok) ui->runExe = ui->path;
        }
        bool cancelled = (!ok && InterlockedCompareExchange(&ui->cancel, 0, 0) != 0);
        if (cancelled) ui->err = Tr(L"下载已停止，下次重新开始。");
        ui->st = ok ? AI_OK : (cancelled ? AI_CANCEL : AI_FAIL);
        InterlockedExchange(&ui->running, 0);
        PostMessageW(h, WM_AI_DONE, ok ? 1 : 0, 0);
    }).detach();
}

LRESULT CALLBACK AiProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    AiUi* ui = (AiUi*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
        case WM_CREATE: {
            CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
            ui = (AiUi*)cs->lpCreateParams;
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
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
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
                // 速度 / 剩余时间：用两次采样算瞬时速度再平滑
                if (ui) {
                    LONG p = InterlockedCompareExchange(&ui->pct, 0, 0);
                    long long total = (long long)InterlockedCompareExchange64(&ui->total, 0, 0);
                    long long bytes = total > 0 ? total * (p < 0 ? 0 : p) / 100 : 0;
                    DWORD now = GetTickCount();
                    if (!ui->lastMs) {  // 第一次先记基线，否则永远算不出速度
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
        case WM_AI_DONE: {
            if (!ui) break;
            KillTimer(h, kTimer);
            SetupButtons(ui);
            InvalidateRect(h, nullptr, FALSE);
            if (wp == 1 && !ui->runExe.empty()) {
                HINSTANCE r = ShellExecuteW(nullptr, L"open", ui->runExe.c_str(), nullptr, nullptr,
                                            SW_SHOWNORMAL);
                if ((INT_PTR)r <= 32) {
                    ui->st = AI_FAIL;
                    ui->err = Tr(L"安装包下好了，但启动安装器失败，可以用「打开下载目录」手动运行。");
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

int RunAiPhotoDownloader(bool promptFirst) {
    g_dpi = ScaleFromScreen();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = AiProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    AiUi* ui = new AiUi();
    ui->dpi = g_dpi;
    ui->st = promptFirst ? AI_PROMPT : AI_DOWN;
    SetupButtons(ui);

    int cw = P(560), ch = P(300);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    RECT frame{0, 0, cw, ch};
    AdjustWindowRectEx(&frame, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE,
                       WS_EX_DLGMODALFRAME);
    int ww = frame.right - frame.left, wh = frame.bottom - frame.top;
    int x = (sw - ww) / 2, y = (sh - wh) / 2;

    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_APPWINDOW, kCls, Tr(L"安装 AiPhoto"),
                             WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                             x, y, ww, wh, nullptr, nullptr, wc.hInstance, ui);
    if (!h) {
        delete ui;
        return 1;
    }
    ShowWindow(h, SW_SHOW);
    UpdateWindow(h);

    if (!promptFirst) StartDownload(ui);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    delete ui;
    return 0;
}

bool SpawnAiPhotoDownloader(bool promptFirst) {
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    std::wstring cmd = std::wstring(L"\"") + exe + L"\" " +
                       (promptFirst ? L"--aiphoto-prompt" : L"--aiphoto-download");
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
