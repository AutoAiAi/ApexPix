#pragma once
#include <string>
#include "image_doc.h"

// PSD / PSB 合并图像解码：读取文件末尾的合并图像数据（raw / RLE / ZIP）
// 支持 RGB、灰度、索引色、CMYK、Lab，8/16/32 位，PSB 的 64 位长度字段
bool DecodePsdFile(const std::wstring& path, DIB32& out, int maxDim);
