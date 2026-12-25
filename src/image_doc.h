#pragma once

#include <windows.h>
#include <gdiplus.h>
#include <cstdint>
#include <string>
#include <vector>

struct DIB32 {
    int w = 0;
    int h = 0;
    int stride = 0;
    std::vector<BYTE> bits;  // 预乘 32bpp BGRA
};

// 把预乘 BGRA 合成到纯白底上（透明 GIF 的“透明”部分按白色显示，而不是透出窗口底色）。
// 预乘格式下这一步就是每个通道补 (255 - alpha)，然后把 alpha 置 255。
inline void DibCompositeOverWhite(DIB32& d) {
    BYTE* p = d.bits.data();
    const size_t n = d.bits.size();
    for (size_t i = 0; i + 3 < n; i += 4) {
        const BYTE a = p[i + 3];
        if (a == 255) continue;
        const BYTE inv = (BYTE)(255 - a);
        p[i + 0] = (BYTE)(p[i + 0] + inv);
        p[i + 1] = (BYTE)(p[i + 1] + inv);
        p[i + 2] = (BYTE)(p[i + 2] + inv);
        p[i + 3] = 255;
    }
}

// 内置解码后端
enum class Codec {
    Unknown,
    Qoi,
    Emf,
    Wmf,
    Svg,
    Psd,
    Pdf,      // 容器型：抽取内嵌位图做有限预览
    Preview,  // AI / EPS：内嵌位图预览
    Cdr,      // CorelDRAW：内置 libcdr 解析 + 自绘完整矢量
    Exr,      // OpenEXR 扫描线图像
    Dxf,      // CAD 简易矢量预览
    Dwg,      // DWG：需单独下载的 DWG 打开插件（转 DXF 后复用矢量渲染）
    Heif,     // HEIC / HEIF / AVIF：内置 libheif + libde265
    Wic  // 系统 WIC：光栅 + RAW 兜底
};

// 依据魔数 + 扩展名判断走哪个后端
Codec SniffCodec(const uint8_t* head, size_t len, const std::wstring& path);

// 读取文件全部字节
bool ReadWholeFile(const std::wstring& path, std::vector<BYTE>& out);

// 各后端解码，输出统一为预乘 BGRA 像素
bool DecodeQoiFile(const std::wstring& path, DIB32& out);
bool DecodeMetafile(const std::wstring& path, DIB32& out, bool isWmf, int maxDim);
bool DecodeWicFile(const std::wstring& path, DIB32& out, int maxDim);

// 只取 WIC 的原生 CMYK 数据（Adobe 四分量 JPEG 用），由调用方按 ICC 做色彩转换
bool DecodeWicCmykFile(const std::wstring& path, std::vector<uint8_t>& cmyk, int& w, int& h);

// 统一解码入口：嗅探后分发到对应后端（主图与缩略图共用）
// pageIndex / pageCount 仅对多页格式（PDF）有意义；pageCount 可传 nullptr
bool DecodeAnyFile(const std::wstring& path, DIB32& out, int maxDim, Codec* codecOut = nullptr,
                   int pageIndex = 0, int* pageCount = nullptr);

// 多页文档某一页的缩略图（PDF / CDR）：直接走对应后端，不受「小尺寸先取内嵌预览」的捷径影响
bool DecodePageThumb(const std::wstring& path, Codec codec, int pageIndex, DIB32& out, int maxDim);

// 上一次解码的附加说明（CDR 走预览兜底、或用同名高清文件替代时填），给状态栏用
const std::wstring& LastSceneNote();

// 返回格式显示名（优先魔数，其次扩展名映射），未知时回退为大写扩展名
std::wstring DetectFormatName(const std::wstring& path);

class ImageDoc {
public:
    ImageDoc() = default;
    ~ImageDoc() { Clear(); }
    ImageDoc(const ImageDoc&) = delete;
    ImageDoc& operator=(const ImageDoc&) = delete;

    void Clear();
    // decodeMaxDim > 0 时允许解码器直接按该边长缩放解码（大图打开提速，避免先解全尺寸再缩）
    bool Load(const std::wstring& path, int decodeMaxDim = 0);
    // CAD（DXF/DWG）：矢量场景单独加载，主文档只占位记录尺寸/格式，不再额外栅格化一遍
    bool LoadCadPlaceholder(const std::wstring& path, int w, int h, Codec c);
    // 多页文档（PDF）翻到第 idx 页；成功则替换当前像素
    bool LoadPage(int idx);
    // 用新像素替换当前显示（动图切帧用），尺寸变化时同步更新 w/h
    bool ReplacePixels(DIB32&& d);

    bool Valid() const { return bmp != nullptr; }
    // 像素内容版本号（加载/换页/换帧递增），供显示缓存判断是否失效
    unsigned long long generation = 0;
    int PixelStride() const { return h > 0 ? (int)(pixels_.size() / (size_t)h) : 0; }
    const std::vector<BYTE>& Pixels() const { return pixels_; }

    Gdiplus::Bitmap* bmp = nullptr;
    std::wstring path;
    int w = 0;
    int h = 0;
    int rotation = 0;
    // 图像里有真正的透明像素（PNG / 带 alpha 的 TIFF、WebP 等，GIF 已合成白底不算）
    bool hasAlpha = false;
    unsigned long long bytes = 0;
    std::wstring format;
    Codec codec = Codec::Unknown;
    int pageIndex = 0;  // 当前页（从 0 开始）
    int pageCount = 0;  // 只有 PDF 会 > 0
    std::wstring note;  // 状态栏附加说明（预览级 / 由同名高清文件提供）

private:
    // GDI+ 的 Bitmap 直接引用这块内存，必须在 Bitmap 生命周期内保持有效。
    std::vector<BYTE> pixels_;
};