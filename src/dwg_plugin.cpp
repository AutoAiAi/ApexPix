#include "dwg_plugin.h"
#include "dxf_renderer.h"
#include "i18n.h"
#include "updater.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <vector>

// 插件包（单独发布）：内含 ApexPixDwg.dll（dwg-kernel 静态链接）
const wchar_t* const kDwgPluginUrl =
    L"https://github.com/AutoAiAi/ApexPix/releases/download/v1.0.7/ApexPix-DWG-Plugin-2.0.0.zip";
const wchar_t* const kDwgPluginFileName = L"ApexPix-DWG-Plugin-2.0.0.zip";
const long long kDwgPluginSize = 2506068;

namespace {

const wchar_t* const kDecoderNames[] = {L"ApexPixDwg.dll", L"dwg_kernel.dll"};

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

struct DwgDll {
    HMODULE mod = nullptr;
    const char* (*version)() = nullptr;
    char* (*decode)(const void*, size_t, size_t*) = nullptr;
    void (*freeBuf)(char*, size_t) = nullptr;
    const char* (*lastError)() = nullptr;
};

DwgDll& Dll() {
    static DwgDll d;
    return d;
}

bool EnsureDll(std::wstring* errOut = nullptr) {
    DwgDll& d = Dll();
    if (d.mod) return true;
    std::wstring path = FindDwgDecoder();
    if (path.empty()) {
        if (errOut) *errOut = Tr(L"没有找到 DWG 解码器，请先下载 DWG 打开插件。");
        return false;
    }
    HMODULE h = LoadLibraryW(path.c_str());
    if (!h) {
        if (errOut) *errOut = L"LoadLibrary failed: " + std::to_wstring(GetLastError());
        return false;
    }
    auto ver = (const char* (*)())GetProcAddress(h, "ApexDwgVersion");
    auto dec = (char* (*)(const void*, size_t, size_t*))GetProcAddress(h, "ApexDwgDecode");
    auto fr = (void (*)(char*, size_t))GetProcAddress(h, "ApexDwgFree");
    auto le = (const char* (*)())GetProcAddress(h, "ApexDwgLastError");
    if (!dec || !fr || !ver || !le) {
        FreeLibrary(h);
        if (errOut) *errOut = L"DWG 解码器 DLL 导出不完整。";
        return false;
    }
    d.mod = h;
    d.version = ver;
    d.decode = dec;
    d.freeBuf = fr;
    d.lastError = le;
    Upd::Log(L"dwg decoder loaded: %ls (%hs)", path.c_str(), d.version());
    return true;
}

}  // namespace

std::wstring DwgPluginDir() { return Upd::PackagesDir() + L"\\DwgPlugin"; }

std::wstring FindDwgDecoder() {
    std::vector<std::wstring> cands;
    std::wstring exe = ExeDir();
    std::wstring dir = DwgPluginDir();
    auto addDir = [&](const std::wstring& base) {
        for (auto* n : kDecoderNames) {
            std::wstring p = base + L"\\" + n;
            for (auto& c : cands)
                if (_wcsicmp(c.c_str(), p.c_str()) == 0) return;
            cands.push_back(p);
        }
    };
    if (!exe.empty()) {
        addDir(exe);
        addDir(exe + L"\\DwgPlugin");
        addDir(exe + L"\\plugins\\DwgPlugin");
    }
    addDir(dir);
    // 兼容解压后带一层子目录
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0)
                addDir(dir + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (auto& p : cands)
        if (FileExists(p)) return p;
    return L"";
}

std::wstring DwgDecoderVersion() {
    DwgDll& d = Dll();
    if (!EnsureDll()) return L"";
    const char* v = d.version ? d.version() : nullptr;
    if (!v) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, v, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, v, -1, &w[0], n);
    return w;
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
    {
        // 插件包只有 dll（没有 exe），直接用 PowerShell Expand-Archive 解压
        std::wstring cmd = L"powershell -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive "
                           L"-LiteralPath '" + zip + L"' -DestinationPath '" + tmp + L"' -Force\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(0);
        DWORD wr = 1;
        if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 60000);
            GetExitCodeProcess(pi.hProcess, &wr);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (wr != 0) {
            if (err) *err = Tr(L"插件解压失败");
            RemoveTreeQuiet(tmp);
            return false;
        }
    }
    // 把解压出来的全部文件（dll / 许可文件）复制到插件目录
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
        // 旧版 dll 被占用时尝试改名再覆盖（旧文件不删）
        if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            if (err) *err = Tr(L"插件文件复制失败（可能被占用）");
            FindClose(h);
            RemoveTreeQuiet(tmp);
            return false;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    RemoveTreeQuiet(tmp);

    // 若此前加载失败/占用了旧 DLL，这里清空缓存以便下次重新加载
    DwgDll& d = Dll();
    if (d.mod) {
        FreeLibrary(d.mod);
        d = DwgDll();
    }
    if (!DwgPluginInstalled()) {
        if (err) *err = Tr(L"插件装好了但没找到 ApexPixDwg.dll");
        return false;
    }
    Upd::Log(L"dwg plugin installed: %ls", FindDwgDecoder().c_str());
    return true;
}

bool DecodeDwgToJson(const std::wstring& path, std::string& jsonOut, std::wstring* err) {
    jsonOut.clear();
    DwgDll& d = Dll();
    if (!EnsureDll(err)) return false;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = L"无法打开文件: " + std::to_wstring(GetLastError());
        return false;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) {
        CloseHandle(h);
        if (err) *err = L"文件为空或无法读取大小。";
        return false;
    }
    std::vector<unsigned char> data((size_t)sz.QuadPart);
    DWORD total = 0;
    while (total < data.size()) {
        DWORD got = 0;
        DWORD want = (DWORD)std::min<size_t>(data.size() - total, 1u << 24);
        if (!ReadFile(h, data.data() + total, want, &got, nullptr) || got == 0) break;
        total += got;
    }
    CloseHandle(h);
    if (total != data.size()) {
        if (err) *err = L"读取 DWG 文件失败。";
        return false;
    }

    size_t outLen = 0;
    char* json = d.decode(data.data(), data.size(), &outLen);
    if (!json) {
        const char* le = d.lastError ? d.lastError() : "decode failed";
        std::wstring werr;
        if (le) {
            int n = MultiByteToWideChar(CP_UTF8, 0, le, -1, nullptr, 0);
            if (n > 1) {
                werr.resize((size_t)n - 1);
                MultiByteToWideChar(CP_UTF8, 0, le, -1, &werr[0], n);
            }
        }
        if (err) *err = Tr(L"DWG 解码失败") + (werr.empty() ? L"" : L": " + werr);
        return false;
    }
    jsonOut.assign(json, outLen ? outLen : strlen(json));
    d.freeBuf(json, outLen);
    return !jsonOut.empty();
}

bool DecodeDwgFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();
    // LoadCadScene(.dwg) 会调用 DecodeDwgToJson 再走统一的 CAD 场景渲染
    auto scene = LoadCadScene(path, maxDim);
    if (!scene) return false;
    bool ok = RenderCadSceneToDib(scene, out);
    if (!ok) Upd::Log(L"dwg decode: render failed %ls", path.c_str());
    return ok;
}