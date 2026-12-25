#include "dwg_plugin.h"
#include "dxf_renderer.h"
#include "i18n.h"
#include "updater.h"

#include <cstdio>
#include <cwchar>
#include <vector>

const wchar_t* const kDwgPluginUrl =
    L"https://github.com/AutoAiAi/ApexPix/releases/download/v1.0.7/ApexPix-DWG-Plugin-1.0.0.zip";
const wchar_t* const kDwgPluginFileName = L"ApexPix-DWG-Plugin-1.0.0.zip";
const long long kDwgPluginSize = 9528785;

namespace {

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, buf, MAX_PATH)) return L"";
    std::wstring s = buf;
    size_t p = s.find_last_of(L"\\/");
    return p == std::wstring::npos ? L"" : s.substr(0, p);
}

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring Hex64(unsigned long long v) {
    wchar_t b[32];
    swprintf_s(b, 32, L"%016llx", v);
    return b;
}

std::wstring CacheKey(const std::wstring& path) {
    unsigned long long h = 1469598103934665603ULL;
    auto mix = [&](const void* data, size_t n) {
        const unsigned char* p = (const unsigned char*)data;
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    };
    mix(path.data(), path.size() * sizeof(wchar_t));
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        unsigned long long sz = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        unsigned long long tm = ((unsigned long long)fad.ftLastWriteTime.dwHighDateTime << 32) |
                                fad.ftLastWriteTime.dwLowDateTime;
        mix(&sz, sizeof(sz));
        mix(&tm, sizeof(tm));
    }
    return Hex64(h);
}

void RemoveTreeQuiet(const std::wstring& dir) {
    std::wstring cmd = L"powershell -NoProfile -ExecutionPolicy Bypass -Command \"Remove-Item "
                       L"-LiteralPath '" + dir + L"' -Recurse -Force -ErrorAction SilentlyContinue\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 15000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

}  // namespace

std::wstring DwgPluginDir() { return Upd::PackagesDir() + L"\\DwgPlugin"; }

std::wstring FindDwgConverter() {
    const std::wstring name = L"dwg2dxf.exe";
    std::vector<std::wstring> cands;
    std::wstring exe = ExeDir();
    if (!exe.empty()) {
        cands.push_back(exe + L"\\" + name);                 // 绿色版：exe 同目录
        cands.push_back(exe + L"\\DwgPlugin\\" + name);      // 便携插件目录
        cands.push_back(exe + L"\\plugins\\DwgPlugin\\" + name);
    }
    std::wstring dir = DwgPluginDir();
    cands.push_back(dir + L"\\" + name);
    // 兼容解压后多一层目录的情况
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*\\" + name).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // 通配只匹配到目录名时忽略
        } else {
            cands.push_back(dir + L"\\" + fd.cFileName);
        }
        FindClose(h);
    }
    h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
                std::wstring sub = dir + L"\\" + fd.cFileName + L"\\" + name;
                if (FileExists(sub)) cands.push_back(sub);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (auto& p : cands)
        if (FileExists(p)) return p;
    return L"";
}

bool InstallDwgPluginZip(const std::wstring& zip, std::wstring* err) {
    if (!FileExists(zip)) {
        if (err) *err = Tr(L"插件安装包不存在");
        return false;
    }
    std::wstring dir = DwgPluginDir();
    CreateDirectoryW(Upd::PackagesDir().c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);

    std::wstring tmp = Upd::PackagesDir() + L"\\DwgPlugin_tmp_" + std::to_wstring(GetCurrentProcessId());
    RemoveTreeQuiet(tmp);
    CreateDirectoryW(tmp.c_str(), nullptr);
    std::wstring exeOut, zerr;
    if (!Upd::ExtractZip(zip, tmp, &exeOut, &zerr)) {
        if (err) *err = zerr.empty() ? Tr(L"插件解压失败") : zerr;
        RemoveTreeQuiet(tmp);
        return false;
    }
    // 把解压出来的全部文件（exe / dll / 许可文件）复制到插件目录
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((tmp + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = Tr(L"插件解压失败");
        RemoveTreeQuiet(tmp);
        return false;
    }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring src = tmp + L"\\" + fd.cFileName;
        std::wstring dst = dir + L"\\" + fd.cFileName;
        if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            if (err) *err = Tr(L"插件文件复制失败（可能被占用）");
            FindClose(h);
            RemoveTreeQuiet(tmp);
            return false;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    RemoveTreeQuiet(tmp);

    if (!DwgPluginInstalled()) {
        if (err) *err = Tr(L"插件装好了但没找到 dwg2dxf.exe");
        return false;
    }
    Upd::Log(L"dwg plugin installed: %ls", FindDwgConverter().c_str());
    return true;
}

std::wstring ConvertDwgToDxf(const std::wstring& path) {
    std::wstring conv = FindDwgConverter();
    if (conv.empty()) return L"";

    std::wstring cacheDir = Upd::PackagesDir() + L"\\cache\\dwg";
    CreateDirectoryW((Upd::PackagesDir() + L"\\cache").c_str(), nullptr);
    CreateDirectoryW(cacheDir.c_str(), nullptr);
    std::wstring dxf = cacheDir + L"\\" + CacheKey(path) + L".dxf";
    if (!FileExists(dxf) || GetFileAttributesW(dxf.c_str()) == INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(dxf.c_str());
        std::wstring tmp = dxf + L".tmp" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                           std::to_wstring(GetTickCount64());
        std::wstring cmd = L"\"" + conv + L"\" -y -o \"" + tmp + L"\" \"" + path + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(0);
        if (!CreateProcessW(conv.c_str(), buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) {
            Upd::Log(L"dwg2dxf: CreateProcess failed err=%lu", GetLastError());
            return L"";
        }
        DWORD wr = WaitForSingleObject(pi.hProcess, 180000);
        DWORD ec = 1;
        if (wr == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
        }
        GetExitCodeProcess(pi.hProcess, &ec);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        bool produced = GetFileAttributesExW(tmp.c_str(), GetFileExInfoStandard, &fad) &&
                        (((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) > 32;
        if (!produced) {
            DeleteFileW(tmp.c_str());
            Upd::Log(L"dwg2dxf: convert failed exit=%lu in=%ls", ec, path.c_str());
            return L"";
        }
        if (!MoveFileExW(tmp.c_str(), dxf.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            // 缓存写不进去也直接用临时文件渲染
            return tmp;
        }
    }
    return dxf;
}

bool DecodeDwgFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();
    std::wstring dxf = ConvertDwgToDxf(path);
    if (dxf.empty()) return false;
    bool ok = DecodeDxfFile(dxf, out, maxDim);
    if (!ok) Upd::Log(L"dwg2dxf: render failed dxf=%ls", dxf.c_str());
    return ok;
}
