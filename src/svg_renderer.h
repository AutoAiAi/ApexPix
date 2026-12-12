#pragma once

#include <string>

#include "image_doc.h"

// SVG 子集渲染：path/rect/circle/ellipse/line/polyline/polygon/use/g/text
// 支持 transform、fill/stroke、线性与径向渐变、clipPath、opacity
bool DecodeSvgFile(const std::wstring& path, DIB32& out, int maxDim);

// 同一条渲染管线，但输入是内存里的 SVG 文本（CDR 由 libcdr 现生成 SVG 时用）。
// view 非空时按 {x, y, w, h}（用户单位）指定视口，用于「稿件画在页面框外面」的场合；
// 传 nullptr 等于按文件里的 viewBox 渲染。
bool DecodeSvgData(const char* data, size_t len, DIB32& out, int maxDim, const double* view);

// 只算内容外框（SVG 用户单位），不渲染。用于把「画在页面框外面」的稿件摆正。
bool SvgDataBounds(const char* data, size_t len, double box[4]);