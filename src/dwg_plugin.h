#pragma once
// DWG 打开插件：独立下载 LibreDWG 转换器（dwg2dxf），把 DWG 转成 DXF 后复用内置 DXF 渲染。
#include <windows.h>
#include <string>
#include "image_doc.h"

// 在线插件包（作为 ApexPix release 的附加资产单独下载）
extern const wchar_t* const kDwgPluginUrl;
extern const wchar_t* const kDwgPluginFileName;
extern const long long kDwgPluginSize;

// 插件安装目录：%LOCALAPPDATA%\ApexPix\packages\DwgPlugin
std::wstring DwgPluginDir();
// 找到可用的 dwg2dxf.exe；未安装返回空串
std::wstring FindDwgConverter();
inline bool DwgPluginInstalled() { return !FindDwgConverter().empty(); }

// 把插件 zip 解压安装到 DwgPluginDir()
bool InstallDwgPluginZip(const std::wstring& zip, std::wstring* err);

// DWG 解码入口（供 image_doc.cpp 调用）：内部调用 dwg2dxf -> DecodeDxfFile
bool DecodeDwgFile(const std::wstring& path, DIB32& out, int maxDim);
// 只转换为 DXF 并返回缓存路径（供矢量 CAD 场景加载复用），失败返回空串
std::wstring ConvertDwgToDxf(const std::wstring& path);

