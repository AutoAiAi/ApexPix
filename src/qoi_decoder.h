#pragma once

#include <cstdint>
#include <cstddef>
#include "image_doc.h"

// 解码 QOI（Quite OK Image）格式，输出预乘 32bpp BGRA。
// 返回 false 表示数据不是有效 QOI 或尺寸非法。
bool DecodeQoi(const uint8_t* data, size_t len, DIB32& out);