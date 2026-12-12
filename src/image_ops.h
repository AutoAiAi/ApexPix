#pragma once

#include <windows.h>
#include <gdiplus.h>
#include <string>

// 按扩展名编码保存（png / jpg / bmp / gif / tif）
bool SaveImageAs(Gdiplus::Bitmap* bmp, const std::wstring& path);

// 生成「显示态」整图（应用旋转），调用方负责 delete
Gdiplus::Bitmap* RenderRotated(Gdiplus::Bitmap* src, int rotation);

// 删除到回收站（可撤销）
bool DeleteToRecycleBin(HWND owner, const std::wstring& path);

// 文本写入剪贴板
void CopyTextToClipboard(HWND owner, const std::wstring& text);

// 设为桌面壁纸
bool SetWallpaper(const std::wstring& path);

// 在资源管理器中定位文件
void RevealInExplorer(const std::wstring& path);