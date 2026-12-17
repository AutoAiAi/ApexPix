// cdr_svg.cpp —— CorelDRAW 解析（与 XNoda 同一套做法）
//
// XNoda（矢量工程）解析 CDR 的路子是：
//   libcdr 读私有格式 → librevenge 的 SVG 生成器把每页写成 SVG → SVG 渲染
// 好处是完全在进程内完成，不需要装 CorelDRAW，也不依赖 COM。
//
// 本文件把这套做法接到「3A 全能看图王」：libcdr 生成 SVG 后直接喂给已有的
// svg_renderer，不再自己实现一套绘图回调。
//
// 两个必须自己处理的细节：
//   1) CorelDRAW 的稿件常常并不画在页面框里（本机的「刘萍展架」内容框约是 A4 的 6 倍），
//      按页面框渲染会得到一张全白图。所以先粗渲染一遍量出墨迹范围，再按这个
//      内容外框正式渲染。
//   2) librevenge 打开文件用的是 fopen，Windows 下必须传本地代码页路径；
//      含中文的路径直接传 UTF-8 会安静地打不开。
#include "cdr_svg.h"

#include <windows.h>

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <libcdr/libcdr.h>
#include <librevenge-generators/librevenge-generators.h>
#include <librevenge-stream/librevenge-stream.h>
#include <librevenge/librevenge.h>

#include "svg_renderer.h"

namespace {

// librevenge 用 fopen 打开文件，Windows 下必须给本地代码页路径
std::string NarrowPath(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, 0);
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

}  // namespace

bool CdrSvgPageCount(const std::wstring& path, int* pageCount)
{
    if (pageCount) *pageCount = 0;
    std::string narrow = NarrowPath(path);
    if (narrow.empty()) return false;

    librevenge::RVNGFileStream input(narrow.c_str());
    if (!libcdr::CDRDocument::isSupported(&input)) return false;

    librevenge::RVNGStringVector docs;
    librevenge::RVNGSVGDrawingGenerator painter(docs, librevenge::RVNGString());
    if (!libcdr::CDRDocument::parse(&input, &painter) || docs.empty()) return false;
    if (pageCount) *pageCount = (int)docs.size();
    return true;
}

bool DecodeCdrSvgFile(const std::wstring& path, DIB32& out, int maxDim, int pageIndex,
                      int* pageCount, bool* sawImages)
{
    out = DIB32();
    if (pageCount) *pageCount = 0;
    if (sawImages) *sawImages = false;

    std::string narrow = NarrowPath(path);
    if (narrow.empty()) return false;

    librevenge::RVNGFileStream input(narrow.c_str());
    if (!libcdr::CDRDocument::isSupported(&input)) return false;

    // 空前缀让生成器输出 <svg>/<path>，而不是 <svg:svg>/<svg:path>
    librevenge::RVNGStringVector docs;
    librevenge::RVNGSVGDrawingGenerator painter(docs, librevenge::RVNGString());
    if (!libcdr::CDRDocument::parse(&input, &painter) || docs.empty()) return false;

    const int total = (int)docs.size();
    if (pageCount) *pageCount = total;
    int page = pageIndex;
    if (page < 0) page = 0;
    if (page >= total) page = total - 1;

    const char* text = docs[unsigned(page)].cstr();
    if (!text) return false;
    const size_t len = strlen(text);
    if (len < 32) return false;
    const std::string svg(text, len);

    if (sawImages) *sawImages = svg.find("<image") != std::string::npos;

    // CDR 的稿件常常画在页面框外面（本身就是 8 倍 A4 的一大张），按页面框渲染只有白底。
    // 所以量出所有图元的范围，改写根节点的 width/height/viewBox，再交给 SVG 渲染器。
    double geo[4] = {0, 0, 0, 0};
    std::string drawSvg = svg;
    if (SvgDataBounds(svg.data(), svg.size(), geo) && geo[2] > 1.0 && geo[3] > 1.0) {
        // 量到的外框只包含图元本体，文字的实际字宽会往外探一点，留 3% 余量免得贴边被切
        const double pad = 0.03 * std::max(geo[2], geo[3]);
        const double x = geo[0] - pad;
        const double y = geo[1] - pad;
        const double w = geo[2] + pad * 2;
        const double h = geo[3] + pad * 2;
        size_t tagEnd = svg.find('>');
        if (tagEnd != std::string::npos && tagEnd < 4096) {
            char head[512];
            snprintf(head, sizeof(head),
                     "<svg version=\"1.1\" xmlns=\"http://www.w3.org/2000/svg\" "
                     "xmlns:xlink=\"http://www.w3.org/1999/xlink\" width=\"%.4f\" height=\"%.4f\" "
                     "viewBox=\"%.4f %.4f %.4f %.4f\"",
                     w, h, x, y, w, h);
            drawSvg = std::string(head) + svg.substr(tagEnd);
        }
    }

    // 调试：把将要渲染的 SVG 存一份，方便和文件渲染对照
    if (GetEnvironmentVariableW(L"CDR_SVG_DUMP", nullptr, 0) != 0) {
        wchar_t dir[MAX_PATH * 2] = {0};
        GetEnvironmentVariableW(L"CDR_SVG_DUMP", dir, MAX_PATH * 2);
        std::wstring f = std::wstring(dir) + L"\\cdr_draw.svg";
        FILE* fp = _wfopen(f.c_str(), L"wb");
        if (fp) {
            fwrite(drawSvg.data(), 1, drawSvg.size(), fp);
            fclose(fp);
        }
    }

    const int want = maxDim > 0 ? maxDim : 2000;
    if (!DecodeSvgData(drawSvg.data(), drawSvg.size(), out, want, nullptr)) return false;
    return out.w > 0 && out.h > 0;
}