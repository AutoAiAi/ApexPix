#pragma once

#include "image_doc.h"
#include <string>

// HEIC / HEIF / AVIF 解码（内置 libheif + libde265，不依赖系统扩展）。
// 输出统一为预乘 BGRA；maxDim > 0 时按最长边缩到该尺寸。
bool DecodeHeifFile(const std::wstring& path, DIB32& out, int maxDim);
