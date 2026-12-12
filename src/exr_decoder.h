#pragma once
#include <string>
#include "image_doc.h"

// OpenEXR 扫描线图像解码：NONE / RLE / ZIPS / ZIP 压缩，HALF / FLOAT / UINT 通道
// 输出 8 位预览（Reinhard 压缩 + sRGB 伽马）
bool DecodeExrFile(const std::wstring& path, DIB32& out, int maxDim);
