#pragma once
// 自动更新：从 GitHub 仓库 AutoAiAi/ApexPix 的 Release 取最新版本
// （做法参照 AiPhoto：查版本 → 后台下载 → 校验 PE 头 → 结束后台替换 exe 再启动）
#include <windows.h>
#include <string>
#include <vector>

#define XPIC_VERSION L"1.0.5"
#define XPIC_VERSION_ANSI "1.0.5.0"

namespace Upd {

extern const wchar_t* kRepoPage;      // 发布页
extern const wchar_t* kRepoApiLatest; // releases/latest

// 当前版本 / 比较（a>b 返回 1，相等 0，a<b 返回 -1）
std::wstring CurrentVersion();
int CompareVersion(const std::wstring& a, const std::wstring& b);
// "v1.2.3" / "1.2" / "1.2.3-beta" → "1.2.3"
std::wstring NormalizeVersion(const std::wstring& s);

struct Latest {
    bool ok = false;         // 请求本身是否成功
    bool hasUpdate = false;  // 是否比本机新
    bool noRelease = false;  // 仓库还没有发布
    bool installer = false;  // 更新资源是安装包（Inno Setup），不是裸 exe
    std::wstring version;    // 归一化版本号
    std::wstring tag;        // 原始 tag
    std::wstring url;        // 安装包下载地址（.exe / .zip）
    std::wstring fileName;   // 资源文件名
    long long size = 0;
    std::wstring notes;      // 更新说明
    std::wstring pageUrl;    // 发布页
    std::wstring error;      // 失败原因
};

// 同步请求，调用方自己放后台线程
Latest FetchLatest();

// 下载到文件；pct（0~100）可为空
bool Download(const std::wstring& url, const std::wstring& path, volatile LONG* pct,
              std::wstring* err);

// 多线程分块下载（HTTP Range，默认 8 线程）。服务器不支持 Range 时自动退回单线程。
// cancel 置 1 可中断（可为空）。
bool DownloadMulti(const std::wstring& url, const std::wstring& path, volatile LONG* pct,
                   std::wstring* err, volatile LONG* cancel = nullptr, int threads = 8,
                   bool allowMirror = true);

// ------------------------------------------------------------------ AiPhoto 安装包
// 「用 AiPhoto 编辑」时没装就现下现装：先读本机清单
//   F:\AiPhoto\installer\site\AiPhoto.json（可用 XPIC_AIPHOTO_JSON 覆盖）
// 找不到再走 GitHub releases/latest（autoaiai/AiPhoto）。
struct AiPhotoPkg {
    bool ok = false;
    std::wstring url;       // 安装包下载地址
    std::wstring fileName;  // AiPhoto-1.2.6-win-x64.exe
    std::wstring version;
    std::wstring sha256;    // 清单里有就校验
    long long size = 0;
    std::wstring error;
};
AiPhotoPkg FetchAiPhotoPkg();

// ------------------------------------------------------------------ 3A 动态桌面（WallMotion）
// 标题栏「动态桌面」按钮：点击直接下载 AutoAiAi/WallMotion 最新版
// （GitHub releases/latest，优先免安装的单文件 3A-WallMotion.exe）。
struct WallMotionPkg {
    bool ok = false;
    std::wstring url;
    std::wstring fileName;
    std::wstring version;
    long long size = 0;
    std::wstring error;
};
WallMotionPkg FetchWallMotionPkg();

// 本地安装器目录（存在 AiPhoto-Installer.exe 时直接用，不必下载）
std::wstring AiPhotoLocalInstaller();

// SHA-256 十六进制（小写）；失败返回 false
bool Sha256File(const std::wstring& path, std::wstring* hex);

// %LOCALAPPDATA%\ApexPix\packages
std::wstring PackagesDir();

// %LOCALAPPDATA%\ApexPix\updates
std::wstring UpdatesDir();
std::wstring PendingFile();   // 记着「已下载待安装」的版本与路径

// 记一行日志到 %LOCALAPPDATA%\ApexPix\updates\update.log（排错用）
void Log(const wchar_t* fmt, ...);

// 解压 zip（调 PowerShell Expand-Archive），返回里面挑出来的 exe
bool ExtractZip(const std::wstring& zip, const std::wstring& dir, std::wstring* exeOut,
                std::wstring* err);

// 启动新版本 exe，让它在本进程退出后覆盖 target 再启动 target
bool LaunchApply(const std::wstring& newExe, const std::wstring& targetExe);
// 安装包更新：静默运行 Inno Setup 安装包覆盖当前目录，装完由安装包自动重启程序
bool LaunchInstallerUpdate(const std::wstring& setupExe, const std::wstring& targetExe);
// 处理 --apply-update "<target>" <pid>：等待、覆盖、重启，返回退出码
int RunApplyUpdate(const std::wstring& args);

}  // namespace Upd
