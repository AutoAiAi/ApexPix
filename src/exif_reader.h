#pragma once

#include <string>
#include <vector>

struct ExifEntry {
    std::wstring label;
    std::wstring value;
};

// 读取图片的 EXIF / 基本元信息，按界面展示顺序返回；无数据时返回空
std::vector<ExifEntry> ReadExif(const std::wstring& path);

// 读取 EXIF Orientation（1~8），读不到返回 1
int ReadExifOrientation(const std::wstring& path);