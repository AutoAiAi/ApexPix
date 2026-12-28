#pragma once
#include <string>
#include "image_doc.h"

// 自研 PDF 页面渲染器：解析对象 / 内容流，把指定页画成位图
// 支持：矢量路径（含贝塞尔）、填充与描边、裁剪、文本、图像 XObject、Form XObject、
//       着色图案（轴向/径向渐变）、平铺图案（PatternType 1）、页面旋转
// pageIndex 从 0 开始；pageCount 回传总页数（可为空）
bool DecodePdfFile(const std::wstring& path, DIB32& out, int maxDim, int pageIndex = 0,
                   int* pageCount = nullptr);

// 大纲（书签）：标题、层级、目标页（0 起，-1 表示没解析到目标）
struct PdfBookmark {
    std::wstring title;
    int page = -1;
    int level = 0;
};
bool LoadPdfOutlines(const std::wstring& path, std::vector<PdfBookmark>& out);

// 下一页渲染改用指定可见框（PDF 用户坐标，单位 pt，y 向上）。
// 用于 CorelDRAW 导出的 PDF：页面框和内容范围对不上时，按内容外框出图。只生效一次。
void PdfSetPageBoxOverride(double x0, double y0, double x1, double y1);
void PdfClearPageBoxOverride();

// 第一页的可见框尺寸（pt），只解析不渲染
bool PdfPageSizePts(const std::wstring& path, double* outW, double* outH);

// 所有页的可见框尺寸（pt，已按页面旋转交换宽高），只解析不渲染
bool PdfPageSizesPts(const std::wstring& path, std::vector<std::pair<double, double>>& out);
