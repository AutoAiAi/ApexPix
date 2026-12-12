// ps_renderer.h —— PostScript / EPS 页面渲染（Level 1/2 子集）
#pragma once

#include <string>
#include "image_doc.h"

// 渲染 EPS/PS 的第一页（EPS 通常只有一页）。
// 失败返回 false；成功时 out 为预乘 BGRA。
bool DecodePsFile(const std::wstring& path, DIB32& out, int maxDim);
