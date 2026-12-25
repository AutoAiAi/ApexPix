#pragma once
// DWG 打开插件：自研 dwg-kernel 静态链接成独立 DLL（ApexPixDwg.dll），负责 DWG -> JSON。
// 没有解码器时由界面提示下载；解码器可放 exe 同目录或 DwgPlugin 目录。
#include <windows.h>
#include <string>
#include "image_doc.h"

// 在线插件包（作为 ApexPix release 的附加资产单独下载）
extern const wchar_t* const kDwgPluginUrl;
extern const wchar_t* const kDwgPluginFileName;
extern const long long kDwgPluginSize;

// 插件安装目录：%LOCALAPPDATA%\ApexPix\packages\DwgPlugin
std::wstring DwgPluginDir();
// 找到可用的 ApexPixDwg.dll；未安装返回空串
std::wstring FindDwgDecoder();
inline bool DwgPluginInstalled() { return !FindDwgDecoder().empty(); }
// 解码器版本号（失败返回空串）
std::wstring DwgDecoderVersion();

// 把插件 zip 解压安装到 DwgPluginDir()
bool InstallDwgPluginZip(const std::wstring& zip, std::wstring* err);

// 调用 DLL 把 DWG 解成 dwg-kernel JSON
bool DecodeDwgToJson(const std::wstring& path, std::string& jsonOut, std::wstring* err);

// DWG 解码入口（供 image_doc.cpp 调用）：DLL -> JSON -> 共用 CAD 渲染
bool DecodeDwgFile(const std::wstring& path, DIB32& out, int maxDim);