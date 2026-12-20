// 自动更新（GitHub Release）
// ---------------------------------------------------------------------------
// 参照 AiPhoto 的做法，但这里只有一个 exe，不需要安装器：
//   ① 查 https://api.github.com/repos/AutoAiAi/ApexPix/releases/latest
//   ② 有新版本就在后台把安装包下到 %LOCALAPPDATA%\全能看图王\updates
//   ③ 下完验 PE 头（远端返回错误页时别把 HTML 当 exe）
//   ④ 用户点「立即更新」→ 启动新 exe 的 --apply-update 模式：等旧进程退出，
//      覆盖旧 exe，再重新启动，然后本进程退出
#include "updater.h"
#include "i18n.h"

#include <winhttp.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <shellapi.h>
#include <cstdio>
#include <cstdarg>
#include <cwctype>
#include <map>
#include <memory>
#include <atomic>
#include <thread>
#include <vector>
#include <mutex>
#include <deque>
#include <algorithm>
#include <string>

namespace Upd {

const wchar_t* kRepoPage = L"https://github.com/AutoAiAi/ApexPix";
const wchar_t* kRepoApiLatest = L"https://api.github.com/repos/AutoAiAi/ApexPix/releases/latest";

// ---------------------------------------------------------------- 小工具

static std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n, nullptr, nullptr);
    return out;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
    return out;
}

std::wstring CurrentVersion() { return XPIC_VERSION; }

std::wstring NormalizeVersion(const std::wstring& s) {
    size_t i = 0;
    while (i < s.size() && !iswdigit(s[i])) ++i;
    std::wstring v;
    for (; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (iswdigit(c) || c == L'.') {
            v.push_back(c);
        } else if (c == L'-' || c == L'+' || c == L' ') {
            break;  // 预发布后缀不参与比较
        } else {
            break;
        }
    }
    while (!v.empty() && v.back() == L'.') v.pop_back();
    return v;
}

// GitHub 的 updated_at（如 2026-12-17T02:23:19Z）→ 100ns ticks；解析失败返回 0。
static unsigned long long IsoUtcTicks(const std::wstring& s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (swscanf_s(s.c_str(), L"%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
    if (y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    SYSTEMTIME st{};
    st.wYear = (WORD)y;
    st.wMonth = (WORD)mo;
    st.wDay = (WORD)d;
    st.wHour = (WORD)h;
    st.wMinute = (WORD)mi;
    st.wSecond = (WORD)sec;
    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

// 当前 exe 的创建时间（安装/覆盖成文件的时间），用来判断同版本资源是否比本机新。
static unsigned long long ExeCreationTicks() {
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(exe, GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = fad.ftCreationTime.dwLowDateTime;
    u.HighPart = fad.ftCreationTime.dwHighDateTime;
    return u.QuadPart;
}

int CompareVersion(const std::wstring& a, const std::wstring& b) {
    std::wstring x = NormalizeVersion(a), y = NormalizeVersion(b);
    const wchar_t* p = x.c_str();
    const wchar_t* q = y.c_str();
    for (int i = 0; i < 4; ++i) {
        int nx = 0, ny = 0;
        while (*p >= L'0' && *p <= L'9') nx = nx * 10 + (*p++ - L'0');
        while (*q >= L'0' && *q <= L'9') ny = ny * 10 + (*q++ - L'0');
        if (nx != ny) return nx > ny ? 1 : -1;
        if (*p == L'.') ++p;
        if (*q == L'.') ++q;
    }
    return 0;
}

// ---------------------------------------------------------------- JSON（够用就行）

struct JVal {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    std::wstring s;
    double num = 0;
    std::vector<JVal> arr;
    std::vector<std::pair<std::wstring, JVal>> obj;

    const JVal* get(const wchar_t* key) const {
        for (const auto& kv : obj)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
    std::wstring str(const wchar_t* key) const {
        const JVal* v = get(key);
        return (v && v->t == STR) ? v->s : std::wstring();
    }
};

namespace {

struct JParser {
    const std::string& src;
    size_t i = 0;
    explicit JParser(const std::string& s) : src(s) {}

    void ws() {
        while (i < src.size() && (src[i] == ' ' || src[i] == '\t' || src[i] == '\n' ||
                                  src[i] == '\r'))
            ++i;
    }
    bool lit(const char* w) {
        size_t n = strlen(w);
        if (src.compare(i, n, w) != 0) return false;
        i += n;
        return true;
    }
    static void putUtf8(std::string& o, unsigned cp) {
        if (cp < 0x80) {
            o.push_back((char)cp);
        } else if (cp < 0x800) {
            o.push_back((char)(0xC0 | (cp >> 6)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            o.push_back((char)(0xE0 | (cp >> 12)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            o.push_back((char)(0xF0 | (cp >> 18)));
            o.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    bool parseString(std::wstring& out) {
        if (i >= src.size() || src[i] != '"') return false;
        ++i;
        std::string raw;
        while (i < src.size() && src[i] != '"') {
            char c = src[i++];
            if (c != '\\') {
                raw.push_back(c);
                continue;
            }
            if (i >= src.size()) break;
            char e = src[i++];
            switch (e) {
                case 'n': raw.push_back('\n'); break;
                case 't': raw.push_back('\t'); break;
                case 'r': raw.push_back('\r'); break;
                case 'b': raw.push_back('\b'); break;
                case 'f': raw.push_back('\f'); break;
                case 'u': {
                    if (i + 4 > src.size()) return false;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = src[i + k];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    }
                    i += 4;
                    putUtf8(raw, cp);
                    break;
                }
                default: raw.push_back(e); break;
            }
        }
        if (i >= src.size()) return false;
        ++i;
        out = Utf8ToWide(raw);
        return true;
    }
    bool parseValue(JVal& v, int depth = 0) {
        if (depth > 40) return false;
        ws();
        if (i >= src.size()) return false;
        char c = src[i];
        if (c == '{') {
            v.t = JVal::OBJ;
            ++i;
            ws();
            if (i < src.size() && src[i] == '}') {
                ++i;
                return true;
            }
            while (true) {
                ws();
                std::wstring k;
                if (!parseString(k)) return false;
                ws();
                if (i >= src.size() || src[i] != ':') return false;
                ++i;
                JVal child;
                if (!parseValue(child, depth + 1)) return false;
                v.obj.emplace_back(k, std::move(child));
                ws();
                if (i < src.size() && src[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < src.size() && src[i] == '}') {
                    ++i;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            v.t = JVal::ARR;
            ++i;
            ws();
            if (i < src.size() && src[i] == ']') {
                ++i;
                return true;
            }
            while (true) {
                JVal child;
                if (!parseValue(child, depth + 1)) return false;
                v.arr.push_back(std::move(child));
                ws();
                if (i < src.size() && src[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < src.size() && src[i] == ']') {
                    ++i;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            v.t = JVal::STR;
            return parseString(v.s);
        }
        if (lit("true")) {
            v.t = JVal::BOOL;
            v.num = 1;
            return true;
        }
        if (lit("false")) {
            v.t = JVal::BOOL;
            return true;
        }
        if (lit("null")) {
            v.t = JVal::NUL;
            return true;
        }
        // 数字
        size_t st = i;
        if (i < src.size() && (src[i] == '-' || src[i] == '+')) ++i;
        bool any = false;
        while (i < src.size() && ((src[i] >= '0' && src[i] <= '9') || src[i] == '.' || src[i] == 'e' ||
                                  src[i] == 'E' || src[i] == '-' || src[i] == '+')) {
            any = true;
            ++i;
        }
        if (!any) return false;
        v.t = JVal::NUM;
        v.num = atof(src.substr(st, i - st).c_str());
        return true;
    }
};

}  // namespace

// ---------------------------------------------------------------- HTTP

namespace {

struct Url {
    std::wstring host, path;
    INTERNET_PORT port = 443;
    bool https = true;
};

bool CrackUrl(const std::wstring& url, Url& out) {
    std::wstring u = url;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(u.c_str(), (DWORD)u.size(), 0, &uc)) return false;
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength) out.path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    out.port = uc.nPort;
    out.https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    if (out.path.empty()) out.path = L"/";
    return true;
}

// GET 到内存
bool HttpGetToBuffer(const std::wstring& url, std::string& body, std::wstring* err,
                     DWORD* statusOut) {
    Url u;
    if (!CrackUrl(url, u)) {
        if (err) *err = Tr(L"地址格式不对");
        return false;
    }
    HINTERNET ses = WinHttpOpen(L"ApexPix-Updater/1.0 (+https://github.com/AutoAiAi/ApexPix)",
                                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {
        if (err) *err = Tr(L"WinHTTP 初始化失败");
        return false;
    }
    WinHttpSetTimeouts(ses, 8000, 8000, 12000, 20000);
    DWORD proto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &proto, sizeof(proto));

    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
    if (con) {
        DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (req) {
            DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
            WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
            const wchar_t* hdr =
                L"User-Agent: ApexPix-Updater/1.0\r\n"
                L"Accept: application/vnd.github+json\r\n"
                L"Cache-Control: no-cache\r\n";
            if (WinHttpSendRequest(req, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD code = 0, len = sizeof(code);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &len,
                                    WINHTTP_NO_HEADER_INDEX);
                if (statusOut) *statusOut = code;
                if (code == 200) {
                    DWORD got = 0;
                    char buf[8192];
                    while (WinHttpReadData(req, buf, sizeof(buf), &got) && got > 0)
                        body.append(buf, got);
                    ok = !body.empty();
                    if (!ok && err) *err = Tr(L"服务器返回空内容");
                } else if (err) {
                    wchar_t b[64];
                    wsprintfW(b, L"HTTP %lu", code);
                    *err = b;
                }
            } else if (err) {
                *err = Tr(L"网络请求失败");
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    } else if (err) {
        *err = Tr(L"连不上服务器");
    }
    WinHttpCloseHandle(ses);
    return ok;
}

}  // namespace

// ---------------------------------------------------------------- 查版本

static void CleanNotes(std::wstring& s) {
    std::wstring o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\r') continue;
        o.push_back(s[i] == L'#' ? L' ' : s[i]);
    }
    while (!o.empty() && (o.back() == L'\n' || o.back() == L' ')) o.pop_back();
    while (!o.empty() && (o.front() == L'\n' || o.front() == L' ')) o.erase(o.begin());
    if (o.size() > 500) o = o.substr(0, 500) + L"…";
    s = o;
}

Latest FetchLatest() {
    Latest r;
    r.pageUrl = kRepoPage;

    // 测试/内网镜像可覆盖：XPIC_UPDATE_API 指向同格式的 releases/latest JSON
    std::wstring api = kRepoApiLatest;
    wchar_t env[1024]{};
    if (GetEnvironmentVariableW(L"XPIC_UPDATE_API", env, 1024) && env[0]) api = env;

    Log(L"check: GET %ls", api.c_str());

    std::string body;
    std::wstring err;
    DWORD code = 0;
    if (!HttpGetToBuffer(api, body, &err, &code)) {
        if (code == 404) {
            r.ok = true;
            r.noRelease = true;  // 仓库还没有发布过
            Log(Tr(L"check: 404，仓库还没有 Release"));
            return r;
        }
        r.error = err.empty() ? Tr(L"检查更新失败") : err;
        if (code) {
            wchar_t b[32];
            wsprintfW(b, L" (HTTP %lu)", code);
            r.error += b;
        }
        Log(Tr(L"check: 失败 %ls"), r.error.c_str());
        return r;
    }

    JVal root;
    JParser p(body);
    if (!p.parseValue(root) || root.t != JVal::OBJ) {
        r.error = Tr(L"版本信息解析失败");
        return r;
    }
    r.ok = true;
    r.tag = root.str(L"tag_name");
    r.version = NormalizeVersion(r.tag);
    std::wstring html = root.str(L"html_url");
    if (!html.empty()) r.pageUrl = html;
    r.notes = root.str(L"body");
    CleanNotes(r.notes);
    if (r.version.empty()) {
        r.error = Tr(L"发布里没有版本号");
        return r;
    }

    // 选资源：优先 exe，其次 zip
    const JVal* assets = root.get(L"assets");
    std::wstring exeUrl, exeName, zipUrl, zipName;
    std::wstring exeUpdated, zipUpdated;
    unsigned long long exeUpdatedTicks = 0, zipUpdatedTicks = 0;
    long long exeSize = 0;
    bool exeInstaller = false;
    if (assets && assets->t == JVal::ARR) {
        for (const auto& a : assets->arr) {
            if (a.t != JVal::OBJ) continue;
            std::wstring name = a.str(L"name");
            std::wstring url = a.str(L"browser_download_url");
            if (url.empty()) continue;
            std::wstring lower = name;
            for (auto& c : lower) c = (wchar_t)towlower(c);
            const JVal* sz = a.get(L"size");
            long long bytes = (sz && sz->t == JVal::NUM) ? (long long)sz->num : 0;
            if (lower.size() > 4 && lower.substr(lower.size() - 4) == L".exe") {
                // 安装包（如 ApexPix-1.0.0-win-x64.exe）优先于裸 exe：装完会同步
                // 更新快捷方式、卸载项和缩略图组件；裸 exe 仍兼容旧的覆盖更新方式。
                bool isSetup = lower.find(L"win-x64") != std::wstring::npos ||
                               lower.find(L"setup") != std::wstring::npos ||
                               lower.find(L"installer") != std::wstring::npos;
                if (exeUrl.empty() || (isSetup && !exeInstaller)) {
                    exeUrl = url;
                    exeName = name;
                    exeSize = bytes;
                    exeInstaller = isSetup;
                    exeUpdated = a.str(L"updated_at");
                    exeUpdatedTicks = IsoUtcTicks(exeUpdated);
                }
            } else if (lower.size() > 4 && lower.substr(lower.size() - 4) == L".zip") {
                if (zipUrl.empty()) {
                    zipUrl = url;
                    zipName = name;
                    zipUpdated = a.str(L"updated_at");
                    zipUpdatedTicks = IsoUtcTicks(zipUpdated);
                }
            }
        }
    }
    if (!exeUrl.empty()) {
        r.url = exeUrl;
        r.fileName = exeName;
        r.size = exeSize;
        r.installer = exeInstaller;
    } else if (!zipUrl.empty()) {
        r.url = zipUrl;
        r.fileName = zipName;
    } else {
        r.error = Tr(L"这次发布里没有 exe / zip 安装包");
        return r;
    }
    // 版本号相同就是最新版，不再因为 Release 重传过安装包（资源更新时间变新）
    // 反复提示/下载更新；只有远端版本号更高才算有更新。
    const int vcmp = CompareVersion(r.version, CurrentVersion());
    r.hasUpdate = vcmp > 0;
    Log(Tr(L"check: 最新=%ls 本机=%ls 有更新=%d(版本=%d) pkg=%ls"), r.version.c_str(),
        CurrentVersion().c_str(), r.hasUpdate ? 1 : 0, vcmp, r.url.c_str());
    return r;
}

// ---------------------------------------------------------------- 下载

std::wstring UpdatesDir() {
    wchar_t appdata[MAX_PATH]{};
    std::wstring dir;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, appdata)))
        dir = std::wstring(appdata) + L"\\ApexPix\\updates";
    else
        dir = L".\\updates";
    // 逐级建
    std::wstring cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == L'\\' && cur.size() > 3) CreateDirectoryW(cur.c_str(), nullptr);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring PendingFile() { return UpdatesDir() + L"\\pending.ini"; }

void Log(const wchar_t* fmt, ...) {
    static CRITICAL_SECTION cs;
    static bool inited = false;
    if (!inited) { InitializeCriticalSection(&cs); inited = true; }
    wchar_t msg[1024]{};
    va_list ap;
    va_start(ap, fmt);
    vswprintf_s(msg, fmt, ap);
    va_end(ap);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t line[1200]{};
    swprintf_s(line, L"%02d-%02d %02d:%02d:%02d [%lu] %ls\r\n", st.wMonth, st.wDay, st.wHour,
               st.wMinute, st.wSecond, (unsigned long)GetCurrentProcessId(), msg);
    EnterCriticalSection(&cs);
    std::wstring path = UpdatesDir() + L"\\update.log";
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        // 文件过大就重开一份
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 256 * 1024) {
            CloseHandle(h);
            DeleteFileW(path.c_str());
            h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        if (h != INVALID_HANDLE_VALUE) {
            // 首次写入带 BOM，记事本才不会乱码
            LARGE_INTEGER zero{};
            if (GetFileSizeEx(h, &zero) && zero.QuadPart == 0) {
                const unsigned char bom[2] = {0xFF, 0xFE};
                DWORD w = 0;
                WriteFile(h, bom, 2, &w, nullptr);
            }
            DWORD w = 0;
            WriteFile(h, line, (DWORD)(wcslen(line) * sizeof(wchar_t)), &w, nullptr);
            CloseHandle(h);
        }
    }
    LeaveCriticalSection(&cs);
}

bool Download(const std::wstring& url, const std::wstring& path, volatile LONG* pct,
              std::wstring* err) {
    Url u;
    if (!CrackUrl(url, u)) {
        if (err) *err = Tr(L"下载地址格式不对");
        return false;
    }
    Log(L"download: %ls -> %ls", url.c_str(), path.c_str());
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (err) *err = Tr(L"无法写入下载文件");
        return false;
    }

    HINTERNET ses = WinHttpOpen(L"ApexPix-Updater/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    bool ok = false;
    if (ses) {
        WinHttpSetTimeouts(ses, 15000, 15000, 30000, 60000);
        DWORD proto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &proto, sizeof(proto));
        HINTERNET con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
        if (con) {
            HINTERNET req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr,
                                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                               u.https ? WINHTTP_FLAG_SECURE : 0);
            if (req) {
                DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
                WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
                const wchar_t* hdr = L"User-Agent: ApexPix-Updater/1.0\r\n";
                if (WinHttpSendRequest(req, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(req, nullptr)) {
                    DWORD code = 0, cl = sizeof(code);
                    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &cl,
                                        WINHTTP_NO_HEADER_INDEX);
                    unsigned long long total = 0;
                    wchar_t lenBuf[64]{};
                    DWORD lb = sizeof(lenBuf);
                    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                                            WINHTTP_HEADER_NAME_BY_INDEX, lenBuf, &lb,
                                            WINHTTP_NO_HEADER_INDEX))
                        total = _wcstoui64(lenBuf, nullptr, 10);
                    if (code == 200) {
                        DWORD got = 0;
                        unsigned long long done = 0;
                        char buf[65536];
                        ok = true;
                        while (WinHttpReadData(req, buf, sizeof(buf), &got) && got > 0) {
                            DWORD wrote = 0;
                            if (!WriteFile(file, buf, got, &wrote, nullptr) || wrote != got) {
                                ok = false;
                                if (err) *err = Tr(L"写磁盘失败");
                                break;
                            }
                            done += got;
                            if (pct && total)
                                InterlockedExchange(pct, (LONG)(done * 100 / total));
                        }
                        if (ok && total && done != total) {
                            ok = false;
                            if (err) *err = Tr(L"下载不完整");
                        }
                    } else if (err) {
                        wchar_t b[64];
                        wsprintfW(b, L"HTTP %lu", code);
                        *err = b;
                    }
                } else if (err) {
                    *err = Tr(L"下载请求失败");
                }
                WinHttpCloseHandle(req);
            }
            WinHttpCloseHandle(con);
        } else if (err) {
            *err = Tr(L"连不上下载服务器");
        }
        WinHttpCloseHandle(ses);
    }
    CloseHandle(file);
    if (!ok) {
        Log(Tr(L"download: 失败 %ls"), err ? err->c_str() : L"?");
        DeleteFileW(path.c_str());
        return false;
    }
    // 验 PE 头：远端挂掉时常回一个 HTML 错误页
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        BYTE mz[2]{};
        DWORD rd = 0;
        ReadFile(h, mz, 2, &rd, nullptr);
        CloseHandle(h);
        if (rd != 2 || mz[0] != 'M' || mz[1] != 'Z') {
            // zip 允许 PK 头
            HANDLE z = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            BYTE pk[2]{};
            if (z != INVALID_HANDLE_VALUE) {
                ReadFile(z, pk, 2, &rd, nullptr);
                CloseHandle(z);
            }
            if (rd != 2 || pk[0] != 'P' || pk[1] != 'K') {
                DeleteFileW(path.c_str());
                if (err) *err = Tr(L"下载到的不是可执行文件");
                return false;
            }
        }
    }
    if (pct) InterlockedExchange(pct, 100);
    Log(Tr(L"download: 完成"));
    return true;
}

// ---------------------------------------------------------------- 多线程下载
// 大文件（AiPhoto 安装包 100MB+）单连接只能跑到一条 TCP 的带宽，这里按 Range
// 切 8 段并发拉，最后拼成一个文件。取不到 Content-Range 就老实退回单线程。

namespace {

bool ProbeRanges(const std::wstring& url, long long* total, bool* acceptRanges,
                 std::wstring* err) {
    *total = 0;
    *acceptRanges = false;
    Url u;
    if (!CrackUrl(url, u)) {
        if (err) *err = Tr(L"下载地址格式不对");
        return false;
    }
    HINTERNET ses = WinHttpOpen(L"ApexPix-Dl/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    bool ok = false;
    if (ses) {
        // 探测只发一个 1 字节请求，超时收紧：直链抖时别让用户干等半分钟
        WinHttpSetTimeouts(ses, 4000, 6000, 6000, 7000);
        DWORD proto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &proto, sizeof(proto));
        HINTERNET con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
        if (con) {
            HINTERNET req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr,
                                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                               u.https ? WINHTTP_FLAG_SECURE : 0);
            if (req) {
                DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
                WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
                const wchar_t* hdr = L"User-Agent: ApexPix-Dl/1.0\r\nRange: bytes=0-0\r\n";
                if (WinHttpSendRequest(req, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(req, nullptr)) {
                    DWORD code = 0, cl = sizeof(code);
                    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &cl,
                                        WINHTTP_NO_HEADER_INDEX);
                    if (code == 206 || code == 200) {
                        wchar_t ct[96]{};
                        DWORD ctb = sizeof(ct);
                        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_TYPE,
                                                WINHTTP_HEADER_NAME_BY_INDEX, ct, &ctb,
                                                WINHTTP_NO_HEADER_INDEX) &&
                            wcsstr(ct, L"text/html")) {
                            if (err) *err = Tr(L"镜像返回网页");
                            WinHttpCloseHandle(req);
                            WinHttpCloseHandle(con);
                            WinHttpCloseHandle(ses);
                            return false;
                        }
                    }
                    if (code == 206) {
                        wchar_t cr[128]{};
                        DWORD cb = sizeof(cr);
                        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_RANGE,
                                                WINHTTP_HEADER_NAME_BY_INDEX, cr, &cb,
                                                WINHTTP_NO_HEADER_INDEX)) {
                            const wchar_t* slash = wcschr(cr, L'/');
                            if (slash) *total = _wcstoui64(slash + 1, nullptr, 10);
                        }
                        *acceptRanges = (*total > 0);
                        ok = true;
                    } else if (code == 200) {
                        wchar_t lenBuf[64]{};
                        DWORD lb = sizeof(lenBuf);
                        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                                                WINHTTP_HEADER_NAME_BY_INDEX, lenBuf, &lb,
                                                WINHTTP_NO_HEADER_INDEX))
                            *total = _wcstoui64(lenBuf, nullptr, 10);
                        ok = true;  // 能下，但不支持分段
                    } else if (err) {
                        wchar_t b[64];
                        wsprintfW(b, L"HTTP %lu", code);
                        *err = b;
                    }
                }
                WinHttpCloseHandle(req);
            }
            WinHttpCloseHandle(con);
        }
        WinHttpCloseHandle(ses);
    }
    return ok;
}

// 参考 AiPhoto：GitHub 直链在境内经常握手超时，先并行探测多个加速源，原站兜底
std::vector<std::wstring> BuildMirrors(const std::wstring& url) {
    std::vector<std::wstring> out;
    bool isGh = url.find(L"github.com/") != std::wstring::npos ||
                url.find(L"githubusercontent.com/") != std::wstring::npos;
    if (isGh) {
        static const wchar_t* kProxies[] = {
            L"https://gh-proxy.com/",
            L"https://ghfast.top/",
            L"https://ghproxy.net/",
        };
        for (const wchar_t* px : kProxies) out.push_back(std::wstring(px) + url);
    }
    out.push_back(url);
    return out;
}

// 拉 1 MB 采样，返回字节/秒（<=0 表示这条不通）
double SampleSpeed(const std::wstring& url) {
    Url u;
    if (!CrackUrl(url, u)) return 0.0;
    HINTERNET ses = WinHttpOpen(L"ApexPix-Dl/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0.0;
    WinHttpSetTimeouts(ses, 9000, 9000, 9000, 9000);
    DWORD proto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &proto, sizeof(proto));
    double bps = 0.0;
    HINTERNET con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
    if (con) {
        HINTERNET req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           u.https ? WINHTTP_FLAG_SECURE : 0);
        if (req) {
            DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
            WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
            const wchar_t* hdr = L"User-Agent: ApexPix-Dl/1.0\r\nAccept-Encoding: identity\r\n"
                                 L"Range: bytes=0-1048575\r\n";
            if (WinHttpSendRequest(req, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD code = 0, cl = sizeof(code);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &cl,
                                    WINHTTP_NO_HEADER_INDEX);
                if (code == 206 || code == 200) {
                    std::vector<char> buf(131072);
                    long long got = 0;
                    DWORD n = 0;
                    ULONGLONG t0 = GetTickCount64();
                    while (got < (1LL << 20)) {
                        if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &n) || !n) break;
                        got += n;
                        if (GetTickCount64() - t0 > 8000) break;
                    }
                    double sec = (double)(GetTickCount64() - t0) / 1000.0;
                    if (sec > 0.05) bps = (double)got / sec;
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return bps;
}

// 单次请求拉 [from,end]，返回这次真正写进文件的字节数（0 = 这轮没拿到）
// 连接复用：con 由调用方持有，请求失败才关掉重开，避免 1MB 一块就重握一次 TLS
long long PullChunkOnce(HINTERNET ses, HINTERNET& con, const Url& u, HANDLE file, long long from,
                        long long end, volatile LONG64* shared, volatile LONG* cancel,
                        volatile LONG* badStatus, volatile LONG* stop2 = nullptr) {
    if (from > end) return 0;
    if (!con) {
        con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
        if (!con) return 0;
    }
    HINTERNET req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       u.https ? WINHTTP_FLAG_SECURE : 0);
    long long written = 0;
    if (req) {
        DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
        wchar_t hdr[192];
        wsprintfW(hdr,
                  L"User-Agent: ApexPix-Dl/1.0\r\nAccept-Encoding: identity\r\n"
                  L"Connection: keep-alive\r\nRange: bytes=%I64d-%I64d\r\n", from, end);
        if (WinHttpSendRequest(req, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr)) {
            DWORD code = 0, cl = sizeof(code);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &code, &cl,
                                WINHTTP_NO_HEADER_INDEX);
            if (code == 206) {
                LARGE_INTEGER off;
                off.QuadPart = from;
                SetFilePointerEx(file, off, nullptr, FILE_BEGIN);
                std::vector<char> buf(262144);
                DWORD got = 0;
                while (from + written <= end) {
                    DWORD ask = (DWORD)((end - (from + written) + 1) < (long long)buf.size()
                                            ? (end - (from + written) + 1)
                                            : (long long)buf.size());
                    if (!WinHttpReadData(req, buf.data(), ask, &got) || got == 0) break;
                    if ((cancel && *cancel) || (stop2 && *stop2)) break;
                    DWORD wrote = 0;
                    if (!WriteFile(file, buf.data(), got, &wrote, nullptr) || wrote != got) break;
                    written += got;
                    InterlockedExchangeAdd64(shared, (LONG64)got);
                }
                WinHttpCloseHandle(req);
                // 读中断（超时/被掐）说明这条连接脏了，交给上层下一轮
                if (from + written <= end) { WinHttpCloseHandle(con); con = nullptr; }
                return written;
            }
            InterlockedExchange(badStatus, code ? (LONG)code : 1);
        }
        WinHttpCloseHandle(req);
    }
    WinHttpCloseHandle(con);
    con = nullptr;
    return written;
}

// ---------------------------------------------------------------- 断点续传状态
// 参考 AiPhoto 的 ai/download.mjs：下载落 `.part`，断了保留字节，重试/重启后
// 用 Range 从已落盘的位置接着下（416 就从头，源变了/大小变了就丢弃旧进度）。
// 多线程模式下每个 512KB~4MB 块单独记进度，进度写 `.part.state`（临时文件原子替换）。

struct DlStateHeader {
    unsigned int magic;
    unsigned int version;
    unsigned long long urlHash;
    long long total;
    long long chunk;
    long long count;
};
static const unsigned int kDlStateMagic = 0x50584441u;
static const unsigned int kDlStateVer = 2;

unsigned long long HashUrl(const std::wstring& s) {
    unsigned long long h = 1469598103934665603ULL;
    for (wchar_t c : s) {
        h ^= (unsigned long long)(unsigned short)c;
        h *= 1099511628211ULL;
    }
    return h;
}

bool SaveDlState(const std::wstring& statePath, const DlStateHeader& h,
                 const std::vector<LONG64>& got) {
    if (got.size() != (size_t)h.count) return false;
    std::wstring tmp = statePath + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(f, &h, sizeof(h), &w, nullptr) && w == sizeof(h);
    if (ok) {
        std::vector<LONG64> vals(got.size());
        for (size_t i = 0; i < got.size(); ++i)
            vals[i] = InterlockedCompareExchange64((volatile LONG64*)&got[i], 0, 0);
        const DWORD bytes = (DWORD)(vals.size() * sizeof(LONG64));
        ok = WriteFile(f, vals.data(), bytes, &w, nullptr) && w == bytes;
    }
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), statePath.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool LoadDlState(const std::wstring& statePath, const DlStateHeader& want,
                 std::vector<LONG64>* got) {
    HANDLE f = CreateFileW(statePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DlStateHeader h{};
    DWORD rd = 0;
    bool ok = ReadFile(f, &h, sizeof(h), &rd, nullptr) && rd == sizeof(h) &&
              h.magic == want.magic && h.version == want.version &&
              h.urlHash == want.urlHash && h.total == want.total &&
              h.chunk == want.chunk && h.count == want.count &&
              h.count > 0 && h.count <= 100000;
    std::vector<LONG64> vals;
    if (ok) {
        vals.resize((size_t)h.count);
        const DWORD bytes = (DWORD)(vals.size() * sizeof(LONG64));
        ok = ReadFile(f, vals.data(), bytes, &rd, nullptr) && rd == bytes;
    }
    CloseHandle(f);
    if (!ok) return false;
    for (long long i = 0; i < h.count; ++i) {
        const long long start = i * h.chunk;
        long long len = h.total - start;
        if (len > h.chunk) len = h.chunk;
        if (len <= 0) { vals[(size_t)i] = 0; continue; }
        if (vals[(size_t)i] < 0) vals[(size_t)i] = 0;
        if (vals[(size_t)i] > len) vals[(size_t)i] = len;
    }
    *got = vals;
    return true;
}

// 小文件或服务器不支持 Range 时走顺序流：落 `.part`，失败保留，重试用 Range 续传。
bool DownloadSingleResume(const std::wstring& url, const std::wstring& path,
                          volatile LONG* pct, std::wstring* err, volatile LONG* cancel) {
    Url u;
    if (!CrackUrl(url, u)) {
        if (err) *err = Tr(L"下载地址格式不对");
        return false;
    }
    const std::wstring part = path + L".part";
    const std::wstring state = part + L".state";
    // 旧的多线程稀疏 part 不能按顺序流续传
    if (GetFileAttributesW(state.c_str()) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(part.c_str());
        DeleteFileW(state.c_str());
    }
    for (int round = 0; round < 2; ++round) {
        unsigned long long have = 0;
        HANDLE pf = CreateFileW(part.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (pf != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(pf, &sz) && sz.QuadPart > 0) have = (unsigned long long)sz.QuadPart;
            CloseHandle(pf);
        }
        HINTERNET ses = WinHttpOpen(L"ApexPix-Dl/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses) {
            if (err) *err = Tr(L"无法初始化下载");
            return false;
        }
        WinHttpSetTimeouts(ses, 15000, 15000, 20000, 30000);
        DWORD proto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &proto, sizeof(proto));
        bool got416 = false, finished = false, failed = false;
        HINTERNET con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
        HINTERNET req = nullptr;
        if (con)
            req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     u.https ? WINHTTP_FLAG_SECURE : 0);
        if (req) {
            DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
            WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
            std::wstring hdr = L"User-Agent: ApexPix-Dl/1.0\r\nAccept-Encoding: identity\r\n";
            if (have > 0) {
                wchar_t rb[64];
                wsprintfW(rb, L"Range: bytes=%I64u-\r\n", have);
                hdr += rb;
            }
            if (WinHttpSendRequest(req, hdr.c_str(), (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD code = 0, cl = sizeof(code);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &cl,
                                    WINHTTP_NO_HEADER_INDEX);
                if (code == 416) {
                    got416 = true;
                } else if (code == 200 || code == 206) {
                    const bool more = (code == 206 && have > 0);
                    if (!more) have = 0;
                    unsigned long long total = 0;
                    wchar_t cr[128]{};
                    DWORD cb = sizeof(cr);
                    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_RANGE,
                                            WINHTTP_HEADER_NAME_BY_INDEX, cr, &cb,
                                            WINHTTP_NO_HEADER_INDEX)) {
                        const wchar_t* slash = wcschr(cr, L'/');
                        if (slash) total = _wcstoui64(slash + 1, nullptr, 10);
                    }
                    if (!total) {
                        wchar_t lenBuf[64]{};
                        DWORD lb = sizeof(lenBuf);
                        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                                                WINHTTP_HEADER_NAME_BY_INDEX, lenBuf, &lb,
                                                WINHTTP_NO_HEADER_INDEX)) {
                            unsigned long long clen = _wcstoui64(lenBuf, nullptr, 10);
                            if (clen > 0) total = clen + (more ? have : 0);
                        }
                    }
                    if (total && have > total) {
                        got416 = true;
                    } else {
                        HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE,
                                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                               more ? OPEN_EXISTING : CREATE_ALWAYS,
                                               FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (f == INVALID_HANDLE_VALUE) {
                            failed = true;
                            if (err) *err = Tr(L"无法写入下载文件");
                        } else {
                            if (more) {
                                LARGE_INTEGER off;
                                off.QuadPart = (LONGLONG)have;
                                SetFilePointerEx(f, off, nullptr, FILE_BEGIN);
                            }
                            unsigned long long done = more ? have : 0;
                            if (pct && total) InterlockedExchange(pct, (LONG)(done * 100 / total));
                            std::vector<char> buf(131072);
                            bool ioOk = true;
                            DWORD got = 0;
                            for (;;) {
                                if (cancel && *cancel) { ioOk = false; break; }
                                if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &got)) {
                                    ioOk = false;
                                    break;
                                }
                                if (got == 0) break;
                                DWORD wrote = 0;
                                if (!WriteFile(f, buf.data(), got, &wrote, nullptr) || wrote != got) {
                                    ioOk = false;
                                    if (err) *err = Tr(L"写磁盘失败");
                                    break;
                                }
                                done += got;
                                if (pct && total) {
                                    LONG p = (LONG)(done * 100 / total);
                                    if (p > 99) p = 99;
                                    InterlockedExchange(pct, p);
                                }
                            }
                            CloseHandle(f);
                            if (cancel && *cancel) {
                                if (err) *err = Tr(L"已取消");
                                failed = true;
                            } else if (!ioOk) {
                                if (!err || err->empty()) *err = Tr(L"下载中断，重试会从断点继续");
                                failed = true;
                            } else if (total && done != total) {
                                if (err) *err = Tr(L"下载不完整，重试会从断点继续");
                                failed = true;
                            } else {
                                finished = true;
                            }
                        }
                    }
                } else {
                    failed = true;
                    if (err) {
                        wchar_t b[64];
                        wsprintfW(b, L"HTTP %lu", code);
                        *err = b;
                    }
                }
            } else {
                failed = true;
                if (err) *err = Tr(L"下载请求失败，重试会从断点继续");
            }
        } else {
            failed = true;
            if (err) *err = Tr(L"连不上下载服务器");
        }
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        if (got416) {
            DeleteFileW(part.c_str());
            if (pct) InterlockedExchange(pct, 0);
            continue;  // .part 比远端还长/续传位置无效：清掉从头下
        }
        if (failed || !finished) return false;
        HANDLE vf = CreateFileW(part.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        unsigned char magic[2]{};
        DWORD rd = 0;
        bool valid = vf != INVALID_HANDLE_VALUE && ReadFile(vf, magic, 2, &rd, nullptr) &&
                     rd == 2 && ((magic[0] == 'M' && magic[1] == 'Z') ||
                                 (magic[0] == 'P' && magic[1] == 'K'));
        if (vf != INVALID_HANDLE_VALUE) CloseHandle(vf);
        if (!valid) {
            DeleteFileW(part.c_str());
            if (pct) InterlockedExchange(pct, 0);
            if (err) *err = Tr(L"下载到的不是可执行文件");
            return false;
        }
        if (!MoveFileExW(part.c_str(), path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            if (err) *err = Tr(L"无法保存下载文件");
            return false;
        }
        if (pct) InterlockedExchange(pct, 100);
        Log(Tr(L"dl-single: 完成 -> %ls"), path.c_str());
        return true;
    }
    if (err) *err = Tr(L"续传位置无效");
    return false;
}

}  // namespace

bool DownloadMulti(const std::wstring& url, const std::wstring& path, volatile LONG* pct,
                   std::wstring* err, volatile LONG* cancel, int threads, bool allowMirror) {
    if (threads <= 0) threads = 12;
    long long total = 0;
    bool ranges = false;
    std::wstring perr;
    // 直链 + 镜像并行探测，最多等 12 秒：WinHTTP 偶发卡在代理/握手时不至于
    // 把窗口钉在 0% 上；探测不过关的照样留在候选池里（单连接抖，并发常常能跑）
    struct ProbeOut {
        std::mutex m;
        long long total = 0;
        bool ranges = false;
        bool ok = false;
        bool done = false;
    };
    std::vector<std::wstring> cands;
    cands.push_back(url);
    if (allowMirror) cands = BuildMirrors(url);
    std::vector<std::shared_ptr<ProbeOut>> outs;
    std::vector<std::thread> probes;
    for (const auto& cand : cands) {
        auto out = std::make_shared<ProbeOut>();
        outs.push_back(out);
        probes.emplace_back([cand, out]() {
            long long t = 0;
            bool r = false;
            std::wstring e;
            bool ok = ProbeRanges(cand, &t, &r, &e);
            std::lock_guard<std::mutex> lk(out->m);
            out->total = t;
            out->ranges = r;
            out->ok = ok;
            out->done = true;
        });
    }
    std::vector<std::wstring> live;
    long long chosenTotal = 0;
    std::wstring singleUrl;
    DWORD probeT0 = GetTickCount();
    DWORD firstOkAt = 0;
    while (GetTickCount() - probeT0 < 20000) {
        int doneCnt = 0;
        for (size_t i = 0; i < outs.size(); ++i) {
            std::lock_guard<std::mutex> lk(outs[i]->m);
            if (!outs[i]->done) continue;
            ++doneCnt;
            if (outs[i]->ok && outs[i]->total > 0) {
                if (chosenTotal <= 0) chosenTotal = outs[i]->total;
                if (singleUrl.empty()) singleUrl = cands[i];
            }
        }
        if ((int)outs.size() == doneCnt) break;
        if (chosenTotal > 0) {
            if (!firstOkAt) firstOkAt = GetTickCount();
            // 拿到一个可用源后再等 1.2 秒收集其它同大小镜像，凑多源并行
            if (GetTickCount() - firstOkAt >= 1200) break;
        } else if ((int)outs.size() == doneCnt) {
            break;
        }
        Sleep(80);
    }
    for (auto& t : probes) t.detach();  // 可能卡在系统网络栈里，不阻塞下载

    for (size_t i = 0; i < outs.size(); ++i) {
        std::lock_guard<std::mutex> lk(outs[i]->m);
        if (!outs[i]->done || !outs[i]->ok || outs[i]->total <= 0) continue;
        if (chosenTotal <= 0) chosenTotal = outs[i]->total;
    }
    if (chosenTotal <= 0) {
        Log(Tr(L"dl-multi: 20 秒内所有源都无响应（探测 %zu 个），稍后重试"), cands.size());
        if (err && err->empty()) *err = Tr(L"连接更新服务器超时");
        return false;
    }
    total = chosenTotal;
    for (size_t i = 0; i < outs.size(); ++i) {
        std::lock_guard<std::mutex> lk(outs[i]->m);
        if (!outs[i]->done || !outs[i]->ok || !outs[i]->ranges) continue;
        if (outs[i]->total != total) continue;  // 镜像缓存了旧包，大小对不上就不用
        live.push_back(cands[i]);
    }
    bool haveRanges = !live.empty();
    if (!haveRanges) {
        // 服务器不支持分段：用探测成功的单源走顺序续传
        if (singleUrl.empty()) singleUrl = url;
        live.push_back(singleUrl);
    }
    std::wstring useUrl = live.front();
    ranges = haveRanges;
    if (live.size() > 1) {
        // 直链和镜像一起用：哪条快、哪条没被限流就自动多给任务
        Log(Tr(L"dl-multi: 多源并行（%zu 个可用源，直链大小一致）"), live.size());
    }
    Log(Tr(L"dl-multi: url=%ls total=%lld ranges=%d threads=%d 候选=%zu 可用=%zu"),
        useUrl.c_str(), total, ranges ? 1 : 0, threads, cands.size(), live.size());
    // 太小或者不分段：顺序流，同样落 .part，断了从已有字节续传
    if (!ranges || total < (1LL << 20) || threads < 2)
        return DownloadSingleResume(useUrl, path, pct, err, cancel);

    if (threads > 24) threads = 24;
    // 分块 + 多轮：东西切成 1~4 MB 的小块，谁抢到谁拉；
    // 某块中途断了就留到下一轮给别的连接接手，只补没拿到的那一段。
    long long chunk = total / (long long)(threads * 6);
    if (chunk < (512LL << 10)) chunk = 512LL << 10;
    if (chunk > (4LL << 20)) chunk = 4LL << 20;
    std::vector<std::pair<long long, long long>> chunks;
    chunks.reserve((size_t)(total / chunk + 1));
    for (long long st = 0; st < total; st += chunk) {
        long long e = st + chunk - 1;
        if (e > total - 1) e = total - 1;
        chunks.emplace_back(st, e);
    }

    const std::wstring partPath = path + L".part";
    const std::wstring statePath = partPath + L".state";
    std::vector<LONG64> gotChunk(chunks.size(), 0);
    DlStateHeader sh{};
    sh.magic = kDlStateMagic;
    sh.version = kDlStateVer;
    sh.urlHash = HashUrl(url);
    sh.total = total;
    sh.chunk = chunk;
    sh.count = (long long)chunks.size();
    bool resumed = false;
    {
        HANDLE pf = CreateFileW(partPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        bool partSizeOk = false;
        if (pf != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            partSizeOk = GetFileSizeEx(pf, &sz) && sz.QuadPart == total;
            CloseHandle(pf);
        }
        if (partSizeOk) resumed = LoadDlState(statePath, sh, &gotChunk);
        if (!resumed) {
            DeleteFileW(partPath.c_str());
            DeleteFileW(statePath.c_str());
            gotChunk.assign(chunks.size(), 0);
            HANDLE nf = CreateFileW(partPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
            if (nf == INVALID_HANDLE_VALUE) {
                if (err) *err = Tr(L"无法写入下载文件");
                return false;
            }
            LARGE_INTEGER sz;
            sz.QuadPart = total;
            SetFilePointerEx(nf, sz, nullptr, FILE_BEGIN);
            SetEndOfFile(nf);
            CloseHandle(nf);
        }
    }
    long long resumedBytes = 0;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const long long len = chunks[i].second - chunks[i].first + 1;
        long long g = (long long)InterlockedCompareExchange64((volatile LONG64*)&gotChunk[i], 0, 0);
        if (g < 0) g = 0;
        if (g > len) g = len;
        InterlockedExchange64((volatile LONG64*)&gotChunk[i], (LONG64)g);
        resumedBytes += g;
    }
    if (resumedBytes > 0) {
        Log(Tr(L"dl-multi: 断点续传，已有 %lld/%lld 字节（%lld%%）"), resumedBytes, total,
            total ? resumedBytes * 100 / total : 0);
        if (pct) InterlockedExchange(pct, total ? (LONG)(resumedBytes * 100 / total) : 0);
    } else if (pct) {
        InterlockedExchange(pct, 0);
    }

    std::vector<Url> srcUrls(live.size());
    for (size_t sidx = 0; sidx < live.size(); ++sidx) {
        if (!CrackUrl(live[sidx], srcUrls[sidx])) {
            if (err) *err = Tr(L"下载地址解析失败");
            return false;
        }
    }
    int workers = threads;
    if ((int)chunks.size() < workers) workers = (int)chunks.size();
    if (workers < 1) workers = 1;
    volatile LONG64 done = resumedBytes;
    volatile LONG badStatus = 0;
    volatile LONG abortNow = 0;
    std::wstring pathCopy = partPath;
    // 每条源的冷却时间（GetTickCount64）：撞 429 就先别碰它，任务自动走另一条
    std::vector<long long> banUntil(live.size(), 0);
    std::vector<long long> srcBytes(live.size(), 0);
    std::vector<int> srcGood(live.size(), 0);  // 命中成功率打分，谁靠谱多用谁
    // 抢块队列：没有轮次屏障，谁空谁拿，拉不动的块立刻回队给别人
    std::mutex qm;
    std::deque<size_t> qd;
    for (size_t k = 0; k < chunks.size(); ++k) {
        const long long len = chunks[k].second - chunks[k].first + 1;
        long long g = (long long)InterlockedCompareExchange64((volatile LONG64*)&gotChunk[k], 0, 0);
        if (g < len) qd.push_back(k);
    }
    std::vector<int> ctry(chunks.size(), 0);
    std::atomic<int> remaining{(int)qd.size()};
    std::vector<std::thread> pool;
    if (remaining.load() > 0) {
        if (workers > (int)qd.size()) workers = (int)qd.size();
        for (int i = 0; i < workers; ++i) {
            pool.emplace_back([&, i]() {
                HANDLE file = CreateFileW(pathCopy.c_str(), GENERIC_WRITE,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
                HINTERNET ses = WinHttpOpen(L"ApexPix-Dl/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
                if (file == INVALID_HANDLE_VALUE || !ses) {
                    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                    if (ses) WinHttpCloseHandle(ses);
                    InterlockedExchange(&abortNow, 1);
                    return;
                }
                WinHttpSetTimeouts(ses, 8000, 8000, 10000, 10000);
                DWORD proto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
                WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &proto, sizeof(proto));
                std::vector<HINTERNET> con(live.size(), nullptr);
                while (remaining.load() > 0) {
                    if ((cancel && *cancel) || abortNow) break;
                    size_t idx = 0;
                    bool took = false;
                    {
                        std::lock_guard<std::mutex> lk(qm);
                        if (!qd.empty()) {
                            idx = qd.front();
                            qd.pop_front();
                            took = true;
                        }
                    }
                    if (!took) {
                        Sleep(20);
                        continue;
                    }
                    const long long chunkLen = chunks[idx].second - chunks[idx].first + 1;
                    bool full = false;
                    for (int t = 0; t < 4 && !full; ++t) {
                        if ((cancel && *cancel) || abortNow) break;
                        long long curGot =
                            (long long)InterlockedCompareExchange64((volatile LONG64*)&gotChunk[idx], 0, 0);
                        long long from = chunks[idx].first + curGot;
                        if (from > chunks[idx].second) {
                            full = true;
                            break;
                        }
                        // 跳过冷却中的源，再按成功率挑最靠谱的那条；
                        // 一直超时的源分数会掉到 0，不会再让 worker 白等
                        size_t pick = live.size();
                        size_t startAt = (idx + (size_t)i) % live.size();
                        int bestScore = -1;
                        for (size_t k = 0; k < live.size(); ++k) {
                            size_t cand = (startAt + k) % live.size();
                            if ((long long)InterlockedCompareExchange64(
                                    (volatile LONG64*)&banUntil[cand], 0, 0) >
                                (long long)GetTickCount64())
                                continue;
                            int sc = (int)srcGood[cand];
                            if (sc > bestScore) {
                                bestScore = sc;
                                pick = cand;
                            }
                        }
                        if (pick == live.size()) {  // 全在冷却，等一下再来
                            Sleep(80);
                            continue;
                        }
                        long long n = PullChunkOnce(ses, con[pick], srcUrls[pick], file, from,
                                                    chunks[idx].second, &done, cancel, &badStatus,
                                                    &abortNow);
                        if (n > 0) {
                            LONG64 newGot = InterlockedExchangeAdd64(
                                                (volatile LONG64*)&gotChunk[idx], (LONG64)n) +
                                            (LONG64)n;
                            InterlockedExchangeAdd64((volatile LONG64*)&srcBytes[pick], (LONG64)n);
                            InterlockedExchange((volatile LONG*)&srcGood[pick], srcGood[pick] + 1);
                            if (newGot >= chunkLen) full = true;
                            continue;
                        }
                        // 冷却别太长：一个 429 不该让一堆连接一起等 3 秒
                        long long cool = (badStatus == 429 || badStatus == 403) ? 1200 : 500;
                        InterlockedExchange64((volatile LONG64*)&banUntil[pick],
                                              (LONG64)(GetTickCount64() + (ULONGLONG)cool));
                        if (srcGood[pick] > 0)
                            InterlockedExchange((volatile LONG*)&srcGood[pick], srcGood[pick] - 1);
                        Sleep(60);
                    }
                    if ((cancel && *cancel) || abortNow) break;
                    if (full) {
                        remaining.fetch_sub(1);
                    } else {
                        int c = 0;
                        {
                            std::lock_guard<std::mutex> lk(qm);
                            c = ++ctry[idx];
                            if (c <= 12) qd.push_back(idx);
                        }
                        if (c > 12) {
                            Log(Tr(L"dl-multi: 块 %zu 本轮放弃（重试 %d 次），已下部分保留"), idx, c);
                            remaining.fetch_sub(1);
                        }
                    }
                }
                for (HINTERNET& c : con)
                    if (c) WinHttpCloseHandle(c);
                WinHttpCloseHandle(ses);
                CloseHandle(file);
            });
        }
    }
    {
        LONG lastPct = -1;
        long long lastD = resumedBytes;
        DWORD lastMove = GetTickCount();
        DWORD lastClear = lastMove;
        DWORD lastSave = lastMove;
        while (remaining.load() > 0 && !abortNow) {
            Sleep(150);
            const DWORD now = GetTickCount();
            long long d = (long long)InterlockedCompareExchange64(&done, 0, 0);
            LONG p = total ? (LONG)(d * 100 / total) : 0;
            if (p > 99) p = 99;
            if (pct) InterlockedExchange(pct, p);
            if (p / 10 != lastPct / 10) {
                lastPct = p;
                Log(L"dl-multi: %ld%% (%lld/%lld)", p, d, total);
            }
            if (now - lastSave >= 500) {
                SaveDlState(statePath, sh, gotChunk);
                lastSave = now;
            }
            if (d > lastD) {
                lastD = d;
                lastMove = now;
            } else {
                DWORD idle = now - lastMove;
                // 全源同时被限流/抖起来时，光靠冷却会一直干等：定期全部解封
                if (idle > 12000 && now - lastClear > 12000) {
                    lastClear = now;
                    for (size_t si = 0; si < live.size(); ++si)
                        InterlockedExchange64((volatile LONG64*)&banUntil[si], 0);
                    Log(Tr(L"dl-multi: 卡了 %lu 秒，清空源冷却重试"), idle / 1000);
                }
                // 45 秒没有新字节：保留 .part 和进度退出本轮，外层重试会接着下
                if (idle > 20000) {
                    Log(Tr(L"dl-multi: 20 秒没有新数据，保留进度退出本轮"));
                    InterlockedExchange(&abortNow, 1);
                    break;
                }
            }
            if (cancel && *cancel) {
                InterlockedExchange(&abortNow, 1);
                break;
            }
        }
    }
    for (auto& t : pool) t.join();
    SaveDlState(statePath, sh, gotChunk);

    if (cancel && *cancel) {
        if (err) *err = Tr(L"已取消");
        Log(Tr(L"dl-multi: 已取消，保留 .part 进度"));
        return false;
    }
    bool allFull = true;
    for (size_t k = 0; k < chunks.size(); ++k) {
        const long long len = chunks[k].second - chunks[k].first + 1;
        long long g = (long long)InterlockedCompareExchange64((volatile LONG64*)&gotChunk[k], 0, 0);
        if (g < len) {
            allFull = false;
            break;
        }
    }
    if (!allFull) {
        Log(Tr(L"dl-multi: 本轮未完成 got=%lld/%lld，保留 .part 与进度"), (long long)done, total);
        if (err) *err = Tr(L"下载中断，已保留进度，重试会继续");
        return false;
    }
    if (pct) InterlockedExchange(pct, 100);

    for (size_t sidx = 0; sidx < live.size(); ++sidx)
        Log(Tr(L"dl-multi: %ls 贡献 %lld 字节"),
            live[sidx].find(L"ghfast.top") != std::wstring::npos ? L"ghfast" : Tr(L"直链"),
            (long long)srcBytes[sidx]);
    {
        HANDLE vf = CreateFileW(partPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        unsigned char magic[2]{};
        DWORD rd = 0;
        bool valid = vf != INVALID_HANDLE_VALUE && ReadFile(vf, magic, 2, &rd, nullptr) &&
                     rd == 2 && ((magic[0] == 'M' && magic[1] == 'Z') ||
                                 (magic[0] == 'P' && magic[1] == 'K'));
        if (vf != INVALID_HANDLE_VALUE) CloseHandle(vf);
        LARGE_INTEGER fsz{};
        HANDLE sf = CreateFileW(partPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        bool sizeOk = sf != INVALID_HANDLE_VALUE && GetFileSizeEx(sf, &fsz) &&
                      fsz.QuadPart == total;
        if (sf != INVALID_HANDLE_VALUE) CloseHandle(sf);
        if (!valid || !sizeOk) {
            Log(Tr(L"dl-multi: 校验失败 valid=%d size=%lld/%lld"), valid ? 1 : 0,
                (long long)fsz.QuadPart, total);
            DeleteFileW(partPath.c_str());
            DeleteFileW(statePath.c_str());
            if (err) *err = Tr(L"下载文件校验失败");
            if (pct) InterlockedExchange(pct, 0);
            return false;
        }
    }
    if (!MoveFileExW(partPath.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (err) *err = Tr(L"无法保存下载文件");
        Log(Tr(L"dl-multi: 保存失败 %ls -> %ls"), partPath.c_str(), path.c_str());
        return false;
    }
    DeleteFileW(statePath.c_str());
    Log(Tr(L"dl-multi: 完成 %lld 字节"), total);
    return true;
}

// ---------------------------------------------------------------- AiPhoto 安装包

std::wstring PackagesDir() {
    wchar_t appdata[MAX_PATH]{};
    std::wstring dir;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, appdata)))
        dir = std::wstring(appdata) + L"\\ApexPix\\packages";
    else
        dir = L".\\packages";
    std::wstring cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == L'\\' && cur.size() > 3) CreateDirectoryW(cur.c_str(), nullptr);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// 本机安装器（开发机 / 内网镜像）：F:\AiPhoto\installer\AiPhoto-Installer.exe
std::wstring AiPhotoLocalInstaller() {
    std::wstring dir = L"F:\\AiPhoto\\installer";
    wchar_t env[1024]{};
    if (GetEnvironmentVariableW(L"XPIC_AIPHOTO_INSTALLER_DIR", env, 1024) && env[0]) dir = env;
    std::wstring exe = dir + L"\\AiPhoto-Installer.exe";
    DWORD a = GetFileAttributesW(exe.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return exe;
    return std::wstring();
}

namespace {

bool ReadTextFileAuto(const std::wstring& path, std::string* utf8Out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::string raw;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) raw.append(buf, got);
    CloseHandle(h);
    if (raw.size() >= 2 && (unsigned char)raw[0] == 0xFF && (unsigned char)raw[1] == 0xFE) {
        std::wstring w((const wchar_t*)(raw.data() + 2), (raw.size() - 2) / sizeof(wchar_t));
        *utf8Out = WideToUtf8(w);
        return true;
    }
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF) raw.erase(0, 3);  // UTF-8 BOM
    *utf8Out = raw;
    return true;
}

// 从 releases/latest JSON 里挑 Windows 安装包
AiPhotoPkg PkgFromReleaseJson(const std::string& body, long long manifestSize) {
    AiPhotoPkg p;
    JVal root;
    JParser jp(body);
    if (!jp.parseValue(root) || root.t != JVal::OBJ) {
        p.error = Tr(L"版本信息解析失败");
        return p;
    }
    p.version = NormalizeVersion(root.str(L"tag_name"));
    const JVal* assets = root.get(L"assets");
    if (!assets || assets->t != JVal::ARR) {
        p.error = Tr(L"发布里没有安装包");
        return p;
    }
    for (const auto& a : assets->arr) {
        if (a.t != JVal::OBJ) continue;
        std::wstring name = a.str(L"name");
        std::wstring url = a.str(L"browser_download_url");
        if (name.empty() || url.empty()) continue;
        std::wstring low = name;
        for (auto& c : low) c = (wchar_t)towlower(c);
        if (low.size() < 4 || low.substr(low.size() - 4) != L".exe") continue;
        p.url = url;
        p.fileName = name;
        const JVal* sz = a.get(L"size");
        p.size = (sz && sz->t == JVal::NUM) ? (long long)sz->num : manifestSize;
        p.ok = true;
        return p;
    }
    p.error = Tr(L"发布里没有 .exe 安装包");
    return p;
}

}  // namespace

AiPhotoPkg FetchAiPhotoPkg() {
    AiPhotoPkg p;
    // ① 本机清单：AiPhoto 官网 feed（开发机上就是 F:\AiPhoto\installer\site\AiPhoto.json）
    std::wstring manifest = L"F:\\AiPhoto\\installer\\site\\AiPhoto.json";
    wchar_t env[1024]{};
    if (GetEnvironmentVariableW(L"XPIC_AIPHOTO_JSON", env, 1024) && env[0]) manifest = env;
    std::string text;
    if (ReadTextFileAuto(manifest, &text) && !text.empty()) {
        JVal v;
        JParser jp(text);
        if (jp.parseValue(v) && v.t == JVal::OBJ) {
            p.version = v.str(L"version");
            p.url = v.str(L"file");
            p.fileName = v.str(L"fileName");
            p.sha256 = v.str(L"sha256");
            const JVal* sz = v.get(L"size");
            if (sz && sz->t == JVal::NUM) p.size = (long long)sz->num;
            if (!p.url.empty()) {
                p.ok = true;
                Log(Tr(L"aiphoto: 清单 %ls -> %ls"), manifest.c_str(), p.url.c_str());
                return p;
            }
        }
    }
    // ② GitHub releases/latest
    std::wstring api = L"https://api.github.com/repos/autoaiai/AiPhoto/releases/latest";
    if (GetEnvironmentVariableW(L"XPIC_AIPHOTO_API", env, 1024) && env[0]) api = env;
    std::string body;
    std::wstring err;
    DWORD code = 0;
    if (!HttpGetToBuffer(api, body, &err, &code)) {
        p.error = err.empty() ? Tr(L"查不到 AiPhoto 安装包") : err;
        return p;
    }
    return PkgFromReleaseJson(body, 0);
}

WallMotionPkg FetchWallMotionPkg() {
    WallMotionPkg p;
    wchar_t env[1024]{};
    std::wstring api = L"https://api.github.com/repos/AutoAiAi/WallMotion/releases/latest";
    if (GetEnvironmentVariableW(L"XPIC_WALLMOTION_API", env, 1024) && env[0]) api = env;
    std::string body;
    std::wstring err;
    DWORD code = 0;
    if (!HttpGetToBuffer(api, body, &err, &code)) {
        p.error = err.empty() ? Tr(L"查不到动态桌面安装包") : err;
        return p;
    }
    JVal root;
    JParser jp(body);
    if (!jp.parseValue(root) || root.t != JVal::OBJ) {
        p.error = Tr(L"版本信息解析失败");
        return p;
    }
    p.version = NormalizeVersion(root.str(L"tag_name"));
    const JVal* assets = root.get(L"assets");
    if (!assets || assets->t != JVal::ARR) {
        p.error = Tr(L"发布里没有可下载文件");
        return p;
    }
    int bestScore = 0;
    for (const auto& a : assets->arr) {
        if (a.t != JVal::OBJ) continue;
        std::wstring name = a.str(L"name");
        std::wstring url = a.str(L"browser_download_url");
        if (name.empty() || url.empty()) continue;
        std::wstring low = name;
        for (auto& c : low) c = (wchar_t)towlower(c);
        if (low.size() < 4 || low.substr(low.size() - 4) != L".exe") continue;
        int score = 1;
        // 优先免安装单文件，其次任意不含 setup/install 的 exe
        if (low.find(L"wallmotion") != std::wstring::npos) score = 2;
        if (low.find(L"setup") == std::wstring::npos &&
            low.find(L"install") == std::wstring::npos)
            score += 2;
        if (low == L"3a-wallmotion.exe") score = 10;
        if (score > bestScore) {
            bestScore = score;
            p.url = url;
            p.fileName = name;
            const JVal* sz = a.get(L"size");
            p.size = (sz && sz->t == JVal::NUM) ? (long long)sz->num : 0;
        }
    }
    if (p.url.empty()) {
        p.error = Tr(L"发布里没有 .exe 可执行文件");
        return p;
    }
    p.ok = true;
    Log(L"wallmotion: 最新版=%ls 文件=%ls size=%lld", p.version.c_str(), p.fileName.c_str(), p.size);
    return p;
}

bool Sha256File(const std::wstring& path, std::wstring* hex) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
        CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
        unsigned char buf[65536];
        DWORD got = 0;
        while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0)
            CryptHashData(hash, buf, got, 0);
        unsigned char digest[32]{};
        DWORD dlen = sizeof(digest);
        if (CryptGetHashParam(hash, HP_HASHVAL, digest, &dlen, 0) && dlen == 32) {
            std::wstring s;
            wchar_t b[8];
            for (int i = 0; i < 32; ++i) {
                wsprintfW(b, L"%02x", digest[i]);
                s += b;
            }
            *hex = s;
            ok = true;
        }
    }
    if (hash) CryptDestroyHash(hash);
    if (prov) CryptReleaseContext(prov, 0);
    CloseHandle(h);
    return ok;
}

// ---------------------------------------------------------------- 解压 / 应用

bool ExtractZip(const std::wstring& zip, const std::wstring& dir, std::wstring* exeOut,
                std::wstring* err) {
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring cmd = L"powershell -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive "
                       L"-LiteralPath '" +
                       zip + L"' -DestinationPath '" + dir + L"' -Force\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi)) {
        if (err) *err = Tr(L"解压失败（起不了 PowerShell）");
        return false;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*.exe").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = Tr(L"压缩包里没有 exe");
        return false;
    }
    *exeOut = dir + L"\\" + fd.cFileName;
    FindClose(h);
    return true;
}

bool LaunchApply(const std::wstring& newExe, const std::wstring& targetExe) {
    wchar_t cmd[2048]{};
    swprintf_s(cmd, L"\"%ls\" --apply-update \"%ls\" %lu", newExe.c_str(), targetExe.c_str(),
               (unsigned long)GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        return false;
    Log(Tr(L"apply: 已启动更新进程 cmd=%ls"), cmd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool LaunchInstallerUpdate(const std::wstring& setupExe, const std::wstring& targetExe) {
    std::wstring dir = targetExe;
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        dir.resize(slash);
    else
        dir.clear();

    std::wstring cmd = L"\"" + setupExe +
                       L"\" /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /CLOSEAPPLICATIONS";
    if (!dir.empty()) cmd += L" /DIR=\"" + dir + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si,
                        &pi))
        return false;
    Log(Tr(L"apply-installer: 已启动安装包 cmd=%ls"), cmd.c_str());
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static bool CopyOver(const std::wstring& src, const std::wstring& dst) {
    std::wstring tmp = dst + L".new";
    if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE)) return false;
    for (int i = 0; i < 40; ++i) {
        if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        Sleep(250);
    }
    DeleteFileW(tmp.c_str());
    return false;
}

int RunApplyUpdate(const std::wstring& args) {
    // 参数：<目标 exe> <旧进程 pid>
    std::vector<std::wstring> a;
    size_t i = 0;
    while (i < args.size()) {
        while (i < args.size() && args[i] == L' ') ++i;
        if (i >= args.size()) break;
        std::wstring s;
        if (args[i] == L'"') {
            ++i;
            while (i < args.size() && args[i] != L'"') s.push_back(args[i++]);
            if (i < args.size()) ++i;
        } else {
            while (i < args.size() && args[i] != L' ') s.push_back(args[i++]);
        }
        a.push_back(s);
    }
    if (a.size() < 2) return 2;

    std::wstring target = a[0];
    DWORD pid = (DWORD)_wtoi(a[1].c_str());
    Log(Tr(L"apply-run: 目标=%ls 等旧进程=%lu"), target.c_str(), (unsigned long)pid);
    HANDLE old = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (old) {
        WaitForSingleObject(old, 60000);
        CloseHandle(old);
    }
    Sleep(400);

    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);

    bool ok = false;
    for (int i = 0; i < 6 && !ok; ++i) {
        ok = CopyOver(self, target);
        if (!ok) Sleep(700);
    }
    Log(Tr(L"apply-run: 覆盖=%d"), ok ? 1 : 0);
    if (ok) {
        // 装好了就清掉待装标记，避免新版本启动后又弹一次「已就绪」
        DeleteFileW(PendingFile().c_str());
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + target + L"\"";
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(0);
        if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si,
                           &pi)) {
            Log(Tr(L"apply-run: 已重启 %ls"), target.c_str());
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    } else {
        Log(Tr(L"apply-run: 覆盖失败"));
    }
    return ok ? 0 : 1;
}

}  // namespace Upd
