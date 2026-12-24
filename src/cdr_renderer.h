#pragma once

#include <string>

#include "image_doc.h"

// 自研 CDR 渲染器：用内置的 libcdr（CorelDRAW 官方开源解码器，MPL 2.0）解析
// CorelDRAW 的 RIFF(CDR2~CDR13) 与 ZIP(CDR X4 以后) 两种容器，
// 再通过 RVNGDrawingInterface 回调用 GDI+ 自绘成位图（不依赖任何 DLL）。
// 支持：路径/矩形/椭圆/多边形/折线、纯色与线性渐变填充、描边（线宽/端点/连接/虚线）、
//       文本对象（字体/字号/颜色/对齐）、嵌入位图、多页
// pageIndex 从 0 开始；pageCount 回传总页数（可为空）
bool DecodeCdrFile(const std::wstring& path, DIB32& out, int maxDim, int pageIndex = 0,
                   int* pageCount = nullptr);
// 上一次矢量解析实际识别出的位图对象数量（0 表示整份文档没有可绘制的位图）
long CdrRasterCount();
// 上一次解析的内容范围明显超出页面框（疑似 libcdr 把多页/隐藏层拼进同一页）
bool CdrLastContentOverflow();

// 调试：把某一页的图元清单追加到文本文件（排查“图片没进框 / 文字排版不对”用）
bool CdrDumpFigures(const std::wstring& path, int pageIndex, const std::wstring& outTxt);
