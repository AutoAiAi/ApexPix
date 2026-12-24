// cdr_renderer.cpp —— CorelDRAW (.cdr) 完整矢量预览
//
// 解码由 libcdr 完成（CorelDRAW 官方开源实现，MPL 2.0）。它把文档解析结果通过
// librevenge 的 RVNGDrawingInterface 回调吐出来；这里实现该接口，先把每个图元
// 收进显示列表（记录矢量路径、样式、文本、嵌入位图），算出内容包围盒后再统一
// 变换、用 GDI+ 一次性画成位图。不依赖任何外部 DLL。
//
// 为什么要两段式：CorelDRAW 文档里的对象坐标是「文档绝对坐标」，常常和 libcdr
// 给出的页面框（svg:width/height）不一致（例如页面 1190×1683 pt，而图形画在
// 2821,608 这种位置）。直接按页面框绘制会得到一张白纸，所以先量出真实内容范围，
// 内容完全落在页面外时改用内容包围盒取景。
#include "cdr_renderer.h"
#include "image_ops.h"

#include <windows.h>
#include <gdiplus.h>
#include <shlwapi.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <zlib.h>
#include <algorithm>
#include <map>
#include <set>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <librevenge/librevenge.h>

#include "svg_renderer.h"
#include <librevenge-stream/librevenge-stream.h>
#include <libcdr/libcdr.h>

using namespace Gdiplus;
using namespace librevenge;

namespace {

const double kPi = 3.14159265358979323846;
long dbgGraphicImages = 0;
long dbgFillImages = 0;
unsigned long dbgFillBytes = 0;
bool dbgText = false;
// 「有 draw:fill-image 就按位图填充」的开关，CDR_NO_FILLIMG_UPGRADE=1 退回平涂
// （用来 A/B 核对这条规则对别的文件有没有副作用）
bool g_fillImgFill = (getenv("CDR_NO_FILLIMG_UPGRADE") == nullptr);

// ------------------------------------------------------------------ 属性读取
// 把所有长度统一换算成 pt（1pt = 1/72 inch），GDI+ 内部用 UnitPoint 正好对齐
double Len(const RVNGPropertyList& p, const char* key, double dflt = 0.0)
{
    const RVNGProperty* pr = p[key];
    if (!pr) return dflt;
    double v = pr->getDouble();
    switch (pr->getUnit()) {
        case RVNG_INCH: return v * 72.0;
        case RVNG_POINT: return v;
        case RVNG_TWIP: return v / 20.0;
        default: return v;  // PERCENT / GENERIC 按原值
    }
}

double Num(const RVNGPropertyList& p, const char* key, double dflt = 0.0)
{
    const RVNGProperty* pr = p[key];
    return pr ? pr->getDouble() : dflt;
}

std::string Str(const RVNGPropertyList& p, const char* key, const char* dflt = "")
{
    const RVNGProperty* pr = p[key];
    return pr ? std::string(pr->getStr().cstr()) : std::string(dflt);
}

bool Has(const RVNGPropertyList& p, const char* key) { return p[key] != nullptr; }

std::vector<BYTE> DecodeBinaryProp(const RVNGPropertyList& p, const char* key)
{
    const RVNGProperty* pr = p[key];
    if (!pr) return {};
    // 新接口直接拿原始二进制，避免大位图在 base64 编解码上耗费数秒
    if (const RVNGBinaryData* bin = pr->getBinary()) {
        const unsigned char* raw = bin->getDataBuffer();
        unsigned long sz = bin->size();
        if (!raw || !sz) return {};
        return std::vector<BYTE>(raw, raw + sz);
    }
    // 兼容只有 getStr() 的实现（旧实现返回 base64，需要解回字节）
    RVNGBinaryData data(pr->getStr());
    if (data.empty()) return {};
    const unsigned char* raw = data.getDataBuffer();
    unsigned long sz = data.size();
    if (!raw || !sz) return {};
    return std::vector<BYTE>(raw, raw + sz);
}

Bitmap* DecodeImageBytes(const std::vector<BYTE>& b)
{
    if (b.empty()) return nullptr;
    IStream* s = SHCreateMemStream(b.data(), (UINT)b.size());
    if (!s) return nullptr;
    Bitmap* img = Bitmap::FromStream(s);
    s->Release();
    if (!img || img->GetLastStatus() != Ok) {
        delete img;
        return nullptr;
    }
    return img;
}

inline int PxLuma(const BYTE* p) { return (int)(0.229 * p[2] + 0.587 * p[1] + 0.114 * p[0] + 0.5); }
inline int PxSat(const BYTE* p)
{
    int mx = std::max(p[0], std::max(p[1], p[2]));
    int mn = std::min(p[0], std::min(p[1], p[2]));
    return mx - mn;
}

// CorelDRAW 的「位图透明」在 CDR 里是独立记录，libcdr 不解析，导出的位图就把背景烘成
// 「大黑边框 + 中性灰渐变」，直接画出来就是黑框方块。这里按像素自己还原一份 alpha：
// 从黑边内侧漫水填充，容忍缓慢的渐变过渡，遇到产品边缘（颜色突变）就停下。
// 只有「四边有实心黑框 + 内部大面积中性灰」的图才处理，普通照片原样返回。
Bitmap* KeyNeutralBackdrop(Bitmap* src)
{
    if (!src) return nullptr;
    UINT w = src->GetWidth(), h = src->GetHeight();
    if (w < 64 || h < 64 || (unsigned long long)w * h > 40ull * 1000 * 1000) return nullptr;

    BitmapData bd;
    Rect lock(0, 0, (INT)w, (INT)h);
    if (src->LockBits(&lock, ImageLockModeRead, PixelFormat32bppARGB, &bd) != Ok) return nullptr;
    const int stride = bd.Stride;
    std::vector<BYTE> px((size_t)stride * h);
    memcpy(px.data(), bd.Scan0, px.size());
    src->UnlockBits(&bd);

    auto at = [&](int x, int y) -> BYTE* { return px.data() + (size_t)y * stride + x * 4; };
    auto blackish = [&](int x, int y) { return PxLuma(at(x, y)) < 45; };

    int maxT = (int)std::min<UINT>(h / 4, 400);
    int tT = 0, tB = 0, tL = 0, tR = 0;
    while (tT < maxT) {
        int dark = 0;
        for (int x = 0; x < (int)w; x += 2) dark += blackish(x, tT) ? 1 : 0;
        if (dark < (int)(w / 2) * 0.9) break;
        ++tT;
    }
    while (tB < maxT) {
        int dark = 0;
        for (int x = 0; x < (int)w; x += 2) dark += blackish(x, (int)h - 1 - tB) ? 1 : 0;
        if (dark < (int)(w / 2) * 0.9) break;
        ++tB;
    }
    int maxL = (int)std::min<UINT>(w / 4, 400);
    while (tL < maxL) {
        int dark = 0;
        for (int y = 0; y < (int)h; y += 2) dark += blackish(tL, y) ? 1 : 0;
        if (dark < (int)(h / 2) * 0.9) break;
        ++tL;
    }
    while (tR < maxL) {
        int dark = 0;
        for (int y = 0; y < (int)h; y += 2) dark += blackish((int)w - 1 - tR, y) ? 1 : 0;
        if (dark < (int)(h / 2) * 0.9) break;
        ++tR;
    }
    int minSide = (int)std::min(w, h);
    if (tT < minSide / 100 || tB < minSide / 100 || tL < minSide / 100 || tR < minSide / 100)
        return nullptr;  // 没有实心黑框，不是这种图
    int x0 = tL, y0 = tT, x1 = (int)w - tR, y1 = (int)h - tB;
    if (x1 - x0 < 32 || y1 - y0 < 32) return nullptr;

    // 内部必须是中性灰（渐变底、无彩色），否则可能是正常照片
    int neutral = 0, samples = 0;
    int stepX = std::max(1, (x1 - x0) / 40), stepY = std::max(1, (y1 - y0) / 40);
    for (int y = y0; y < y1; y += stepY) {
        for (int x = x0; x < x1; x += stepX) {
            BYTE* p = at(x, y);
            int l = PxLuma(p);
            if (PxSat(p) <= 20 && l > 40 && l < 250) ++neutral;
            ++samples;
        }
    }
    if (samples < 16 || neutral < samples * 65 / 100) return nullptr;

    // 漫水填充：只走颜色缓慢变化的中性底色，产品边缘色差大，走不过去
    std::vector<BYTE> bg((size_t)w * h, 0);
    std::vector<int> stack;
    stack.reserve((size_t)w * h / 4);
    auto pushSeed = [&](int x, int y) {
        if (x < x0 || x >= x1 || y < y0 || y >= y1) return;
        if (bg[(size_t)y * w + x]) return;
        bg[(size_t)y * w + x] = 1;
        stack.push_back(y * (int)w + x);
    };
    for (int x = x0; x < x1; ++x) { pushSeed(x, y0); pushSeed(x, y1 - 1); }
    for (int y = y0; y < y1; ++y) { pushSeed(x0, y); pushSeed(x1 - 1, y); }

    const int tol = 8;
    // 渐变底常是「一圈圈平涂的色阶」，相邻环之间色差会突然跳一下。
    // 除了容忍缓慢过渡，还允许跨过「局部纯色的中性灰块」这种阶跃，
    // 但要求它是 3x3 平整、亮度不太暗，避免把产品的金属面吃掉。
    auto flatNeutral = [&](int x, int y) {
        if (x < 1 || y < 1 || x >= (int)w - 1 || y >= (int)h - 1) return false;
        int mn = 255, mx = 0, sat = 0;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                BYTE* q = at(x + dx, y + dy);
                int l = PxLuma(q);
                if (l < mn) mn = l;
                if (l > mx) mx = l;
                sat = std::max(sat, PxSat(q));
            }
        }
        return (mx - mn) <= 10 && sat <= 18 && mn >= 70 && mx <= 252;
    };
    while (!stack.empty()) {
        int idx = stack.back();
        stack.pop_back();
        int cx = idx % (int)w, cy = idx / (int)w;
        BYTE* cp = at(cx, cy);
        static const int kDx[4] = {-1, 1, 0, 0}, kDy[4] = {0, 0, -1, 1};
        for (int k = 0; k < 4; ++k) {
            int dx = kDx[k], dy = kDy[k];
            int hit = 0;
            // 先按颜色连续走；色阶之间常有 1~2px 的接缝，允许跨过去接着走
            for (int st = 1; st <= 3; ++st) {
                int nx = cx + dx * st, ny = cy + dy * st;
                if (nx < x0 || nx >= x1 || ny < y0 || ny >= y1) break;
                if (bg[(size_t)ny * w + nx]) break;
                BYTE* np = at(nx, ny);
                if (PxSat(np) > 24) break;
                int d = std::max(abs((int)np[0] - (int)cp[0]),
                                 std::max(abs((int)np[1] - (int)cp[1]), abs((int)np[2] - (int)cp[2])));
                if (d <= tol) { hit = st; break; }
                if (st >= 2 && d <= 46 && flatNeutral(nx, ny)) { hit = st; break; }
            }
            for (int st = 1; st <= hit; ++st) {
                int nx = cx + dx * st, ny = cy + dy * st;
                if (bg[(size_t)ny * w + nx]) continue;
                bg[(size_t)ny * w + nx] = 1;
                stack.push_back(ny * (int)w + nx);
            }
        }
    }

    size_t bgCount = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) bgCount += bg[(size_t)y * w + x];
    size_t area = (size_t)(x1 - x0) * (size_t)(y1 - y0);
    if (bgCount < area / 5 || bgCount > area * 95 / 100) return nullptr;  // 抠不出像样的底

    // 生成带 alpha 的图：背景透明，边缘做一次 3x3 柔化
    std::vector<BYTE> mask((size_t)w * h);
    for (int y = 0; y < (int)h; ++y) {
        for (int x = 0; x < (int)w; ++x) {
            bool in = (x >= x0 && x < x1 && y >= y0 && y < y1);
            mask[(size_t)y * w + x] = (in && !bg[(size_t)y * w + x]) ? 255 : 0;
        }
    }
    std::vector<BYTE> soft = mask;
    for (int y = 1; y + 1 < (int)h; ++y) {
        for (int x = 1; x + 1 < (int)w; ++x) {
            int sum = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) sum += mask[(size_t)(y + dy) * w + (x + dx)];
            soft[(size_t)y * w + x] = (BYTE)(sum / 9);
        }
    }

    Bitmap* outBmp = new Bitmap((INT)w, (INT)h, PixelFormat32bppPARGB);
    if (outBmp->GetLastStatus() != Ok) { delete outBmp; return nullptr; }
    BitmapData od;
    if (outBmp->LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &od) != Ok) {
        delete outBmp;
        return nullptr;
    }
    for (int y = 0; y < (int)h; ++y) {
        BYTE* dst = (BYTE*)od.Scan0 + (size_t)y * od.Stride;
        for (int x = 0; x < (int)w; ++x) {
            BYTE a = soft[(size_t)y * w + x];
            const BYTE* s = at(x, y);
            dst[x * 4 + 0] = (BYTE)((s[0] * a + 127) / 255);  // 预乘
            dst[x * 4 + 1] = (BYTE)((s[1] * a + 127) / 255);
            dst[x * 4 + 2] = (BYTE)((s[2] * a + 127) / 255);
            dst[x * 4 + 3] = a;
        }
    }
    outBmp->UnlockBits(&od);
    return outBmp;
}

// ----------------------------------------------------------------- 位图透明
bool ReadAll(const std::wstring& path, std::vector<unsigned char>& out);  // 定义在文件后部
// CorelDRAW 的「位图透明」并没有写进页面对象里（transparency 是空的），而是把 alpha
// 存成一张与彩图同尺寸的 8bpp 图，和彩图一起放在 content/data/Bitmaps.dat 里；
// libcdr 只读彩图，所以背景被烘成「黑框 + 灰渐变」。这里自己从 CDR（ZIP 容器）
// 里把那张蒙版捞出来，按 alpha 合成，效果就和 CorelDRAW 里一致。

inline uint32_t Rd32(const BYTE* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint16_t Rd16(const BYTE* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

std::wstring g_cdrPath;  // 当前正在渲染的 CDR（蒙版按文件缓存）

bool ReadZipEntry(const std::wstring& path, const char* want, std::vector<BYTE>& out)
{
    std::vector<BYTE> f;
    if (!ReadAll(path, f)) return false;
    if (f.size() < 22 || f[0] != 'P' || f[1] != 'K') return false;
    size_t eocd = (size_t)-1;
    size_t from = f.size() > 66560 ? f.size() - 66560 : 0;
    for (size_t i = f.size() - 22; i >= from && i < f.size(); --i) {
        if (f[i] == 'P' && f[i + 1] == 'K' && f[i + 2] == 5 && f[i + 3] == 6) {
            eocd = i;
            break;
        }
        if (i == from) break;
    }
    if (eocd == (size_t)-1) return false;
    size_t cdOff = Rd32(&f[eocd + 16]);
    size_t count = Rd16(&f[eocd + 10]);
    for (size_t k = 0; k < count; ++k) {
        if (cdOff + 46 > f.size()) return false;
        const BYTE* e = &f[cdOff];
        if (!(e[0] == 'P' && e[1] == 'K' && e[2] == 1 && e[3] == 2)) return false;
        size_t nameLen = Rd16(e + 28), extraLen = Rd16(e + 30), commLen = Rd16(e + 32);
        std::string name((const char*)e + 46, nameLen);
        uint16_t method = Rd16(e + 10);
        size_t compSize = Rd32(e + 20), uncompSize = Rd32(e + 24);
        size_t localOff = Rd32(e + 42);
        cdOff += 46 + nameLen + extraLen + commLen;
        if (name != want) continue;
        if (localOff + 30 > f.size()) return false;
        size_t lnLen = Rd16(&f[localOff + 26]), leLen = Rd16(&f[localOff + 28]);
        size_t data = localOff + 30 + lnLen + leLen;
        if (data + compSize > f.size()) compSize = f.size() - data;
        if (method == 0) {
            out.assign(f.begin() + data, f.begin() + data + compSize);
            return true;
        }
        if (method != 8) return false;
        out.assign(uncompSize ? uncompSize : compSize * 3, 0);
        z_stream zs{};
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
        zs.next_in = (Bytef*)&f[data];
        zs.avail_in = (uInt)compSize;
        zs.next_out = out.data();
        zs.avail_out = (uInt)out.size();
        int rc = inflate(&zs, Z_FINISH);
        size_t got = out.size() - zs.avail_out;
        inflateEnd(&zs);
        if (rc != Z_STREAM_END) return false;
        out.resize(got);
        return true;
    }
    return false;
}

// 在解压后的 Bitmaps.dat 里找「宽高与彩图一致、8bpp、size=stride*h」的 alpha 图
struct MaskCache {
    std::wstring path;
    size_t fsize = 0;
    unsigned long long mtime = 0;
    std::vector<BYTE> bits;
    std::vector<std::pair<int, std::vector<BYTE>>> masks;  // key = w*100000 + h
};
MaskCache g_maskCache;

// X3 及更早的 CDR 不是 ZIP 容器，位图数据整块放在 RIFF 的 cmpr（zlib）块里，
// content/data/Bitmaps.dat 这条路根本走不通。这里把文件里所有 zlib 流解出来
// 拼成一块再扫蒙版记录（中国画荷花的 27 张柔边位图全靠这张蒙版才不是实心色块）。
static void ReadRiffBitmaps(const std::wstring& path, std::vector<BYTE>& out)
{
    std::vector<BYTE> f;
    if (!ReadAll(path, f)) return;
    const size_t kMaxTotal = (size_t)384 * 1024 * 1024;
    for (size_t i = 0; i + 2 < f.size(); ++i) {
        if (f[i] != 0x78) continue;
        BYTE cm = f[i + 1];
        if (cm != 0x01 && cm != 0x9C && cm != 0xDA) continue;
        // zlib 包装（CDR 的 cmpr 块）和裸 deflate 都试一遍
        for (int pass = 0; pass < 2; ++pass) {
            z_stream zs{};
            if (inflateInit2(&zs, pass == 0 ? MAX_WBITS : -MAX_WBITS) != Z_OK) continue;
            std::vector<BYTE> buf;
            size_t cap = 4 * 1024 * 1024;
            buf.resize(cap);
            zs.next_in = (Bytef*)&f[i];
            zs.avail_in = (uInt)(f.size() - i);
            zs.next_out = buf.data();
            zs.avail_out = (uInt)cap;
            int rc = Z_OK;
            while (true) {
                rc = inflate(&zs, Z_NO_FLUSH);
                if (rc == Z_STREAM_END) break;
                if (rc != Z_OK) break;
                if (zs.avail_out == 0) {
                    size_t used = buf.size() - zs.avail_out;
                    if (buf.size() >= kMaxTotal) break;
                    buf.resize(buf.size() * 2);
                    zs.next_out = buf.data() + used;
                    zs.avail_out = (uInt)(buf.size() - used);
                } else if (zs.avail_in == 0) {
                    break;  // 输入耗尽但流没结束，数据不完整
                }
            }
            size_t got = buf.size() - zs.avail_out;
            inflateEnd(&zs);
            if (rc != Z_STREAM_END || got < 1024) continue;
            if (out.size() + got > kMaxTotal) return;
            out.insert(out.end(), buf.begin(), buf.begin() + got);
            if (getenv("CDR_DEBUG_MASK"))
                fprintf(stderr, "[mask] riff zlib @%zu pass=%d -> %zu bytes\n", i, pass, got);
            break;
        }
    }
}

// 老版 CDR 的「把整张照片裁进一堆拼块 / 相框」：Corel 只存占位灰（178,178,178），
// 照片本体是 RIFF cmpr 块里一块裸 24bpp DIB（宽高/步长/长度都在 bmp 头里）。这里
// 把它捞出来，按所有灰色拼块的并集裁一次，就等于 Corel 的拼图效果。
Bitmap* g_riffPhoto = nullptr;
bool g_riffPhotoTried = false;

Bitmap* RiffPhoto()
{
    if (g_riffPhotoTried) return g_riffPhoto;
    g_riffPhotoTried = true;
    if (g_cdrPath.empty()) return nullptr;
    std::vector<BYTE> buf;
    ReadRiffBitmaps(g_cdrPath, buf);
    if (getenv("CDR_DEBUG_MASK"))
        fprintf(stderr, "[photo] riff buffer %zu bytes\n", buf.size());
    if (buf.size() < 4096) return nullptr;
    // bmp 头：u32 w, u32 h, u32 planes=1, u32 bpp, u32 stride, u32 len，像素在 +56
    for (size_t i = 0; i + 60 < buf.size(); ++i)
    {
        const BYTE *p = &buf[i];
        const uint32_t w = Rd32(p), h = Rd32(p + 4);
        const uint32_t planes = Rd32(p + 8), bpp = Rd32(p + 12);
        const uint32_t stride = Rd32(p + 16), dlen = Rd32(p + 20);
        if (w < 64 || h < 64 || w > 8000 || h > 8000) continue;
        if (planes != 1 || (bpp != 24 && bpp != 32)) continue;
        if (stride < w * (bpp / 8) || dlen != (uint32_t)((size_t)stride * h)) continue;
        const size_t dataOff = i + 56;
        if (dataOff + dlen > buf.size()) continue;
        Bitmap *bmp = new Bitmap((INT)w, (INT)h, PixelFormat32bppPARGB);
        if (!bmp || bmp->GetLastStatus() != Ok) { delete bmp; return nullptr; }
        BitmapData bd;
        Rect lock(0, 0, (INT)w, (INT)h);
        if (bmp->LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Ok) {
            delete bmp;
            return nullptr;
        }
        for (uint32_t y = 0; y < h; ++y) {
            const BYTE *src = &buf[dataOff + (size_t)(h - 1 - y) * stride];  // DIB 自下而上
            BYTE *dst = (BYTE *)bd.Scan0 + (size_t)y * bd.Stride;
            for (uint32_t x = 0; x < w; ++x) {
                dst[x * 4 + 0] = src[x * 3 + 0];
                dst[x * 4 + 1] = src[x * 3 + 1];
                dst[x * 4 + 2] = src[x * 3 + 2];
                dst[x * 4 + 3] = 255;
            }
        }
        bmp->UnlockBits(&bd);
        if (getenv("CDR_DEBUG_MASK"))
            fprintf(stderr, "[photo] dib %ux%u bpp=%u at %zu\n", w, h, bpp, i);
        g_riffPhoto = bmp;
        return bmp;
    }
    return nullptr;
}

const std::vector<BYTE>* CdrAlphaPlane(int w, int h)
{
    if (g_cdrPath.empty()) return nullptr;
    if (getenv("CDR_DEBUG_MASK")) fprintf(stderr, "[mask] ask %dx%d path=%d\n", w, h, (int)g_cdrPath.size());
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    unsigned long long fsize = 0, mtime = 0;
    if (!GetFileAttributesExW(g_cdrPath.c_str(), GetFileExInfoStandard, &fa)) return nullptr;
    fsize = fa.nFileSizeLow;
    mtime = ((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    if (g_maskCache.path != g_cdrPath || g_maskCache.fsize != fsize || g_maskCache.mtime != mtime) {
        g_maskCache.path = g_cdrPath;
        g_maskCache.fsize = fsize;
        g_maskCache.mtime = mtime;
        g_maskCache.bits.clear();
        g_maskCache.masks.clear();
        if (!ReadZipEntry(g_cdrPath, "content/data/Bitmaps.dat", g_maskCache.bits))
            g_maskCache.bits.clear();
        if (g_maskCache.bits.empty() && !_wgetenv(L"CDR_MASK_RIFF_NO"))
            ReadRiffBitmaps(g_cdrPath, g_maskCache.bits);
    }
    if (g_maskCache.bits.empty()) return nullptr;
    int key = w * 100000 + h;
    for (auto& m : g_maskCache.masks)
        if (m.first == key) return &m.second;
    const std::vector<BYTE>& b = g_maskCache.bits;
    if (b.size() < 64) return nullptr;
    // 记录头到像素数据的偏移量随容器版本变化：ZIP 里的 Bitmaps.dat 是 52，
    // RIFF/cmpr 里的 bmp 记录是 78。两个都试，取「不是常量」的那一个。
    int offs[2] = {52, 78};
    if (const wchar_t* e = _wgetenv(L"CDR_MASK_OFF")) { offs[0] = _wtoi(e); offs[1] = offs[0]; }
    for (size_t i = 0; i + 56 < b.size(); ++i) {
        if ((int)Rd32(&b[i]) != w || (int)Rd32(&b[i + 4]) != h) continue;
        if (Rd32(&b[i + 12]) != 8) continue;
        uint32_t stride = Rd32(&b[i + 16]);
        uint32_t size = Rd32(&b[i + 20]);
        if (stride < (uint32_t)w || stride > (uint32_t)w + 64) continue;
        if (size != (uint32_t)(stride * (uint32_t)h)) continue;
        std::vector<BYTE> best;
        for (int k = 0; k < 2; ++k) {
            size_t data = i + (size_t)offs[k];
            if (data + size > b.size()) continue;
            std::vector<BYTE> plane((size_t)w * h, 0);
            for (int y = 0; y < h; ++y)
                memcpy(plane.data() + (size_t)y * w, &b[data + (size_t)y * stride], (size_t)w);
            bool anyLow = false, anyHigh = false;
            for (size_t q = 0; q < plane.size(); q += 7) {
                if (plane[q] < 8) anyLow = true;
                else if (plane[q] > 248) anyHigh = true;
            }
            if (anyLow && anyHigh) { best = std::move(plane); break; }
            if (best.empty()) best = std::move(plane);  // 兜底：先用第一个能解出来的
        }
        if (best.empty()) continue;
        std::vector<BYTE>& plane = best;
        if (!_wgetenv(L"CDR_MASK_NOFLIP")) {  // 蒙版是自下而上的行序，按 BMP 习惯翻回来
            for (int y = 0; y < h / 2; ++y)
                std::swap_ranges(plane.begin() + (size_t)y * w, plane.begin() + (size_t)(y + 1) * w,
                                 plane.begin() + (size_t)(h - 1 - y) * w);
        }
        if (_wgetenv(L"CDR_MASK_FLIPX")) {
            for (int y = 0; y < h; ++y)
                std::reverse(plane.begin() + (size_t)y * w, plane.begin() + (size_t)(y + 1) * w);
        }
        g_maskCache.masks.emplace_back(key, std::move(plane));
        return &g_maskCache.masks.back().second;
    }
    g_maskCache.masks.emplace_back(key, std::vector<BYTE>());  // 记一笔「没有」
    return nullptr;
}

// 彩图 + alpha 合成成预乘 BGRA
Bitmap* ApplyAlphaPlane(Bitmap* src, const std::vector<BYTE>& plane)
{
    UINT w = src->GetWidth(), h = src->GetHeight();
    if (plane.size() < (size_t)w * h) return nullptr;
    BitmapData bd;
    Rect lock(0, 0, (INT)w, (INT)h);
    if (src->LockBits(&lock, ImageLockModeRead, PixelFormat32bppARGB, &bd) != Ok) return nullptr;
    std::vector<BYTE> px((size_t)bd.Stride * h);
    memcpy(px.data(), bd.Scan0, px.size());
    src->UnlockBits(&bd);

    Bitmap* outBmp = new Bitmap((INT)w, (INT)h, PixelFormat32bppPARGB);
    if (outBmp->GetLastStatus() != Ok) { delete outBmp; return nullptr; }
    BitmapData od;
    if (outBmp->LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &od) != Ok) {
        delete outBmp;
        return nullptr;
    }
    for (int y = 0; y < (int)h; ++y) {
        const BYTE* s = px.data() + (size_t)y * bd.Stride;
        BYTE* d = (BYTE*)od.Scan0 + (size_t)y * od.Stride;
        for (int x = 0; x < (int)w; ++x) {
            BYTE a = plane[(size_t)y * w + x];
            d[x * 4 + 0] = (BYTE)((s[x * 4 + 0] * a + 127) / 255);
            d[x * 4 + 1] = (BYTE)((s[x * 4 + 1] * a + 127) / 255);
            d[x * 4 + 2] = (BYTE)((s[x * 4 + 2] * a + 127) / 255);
            d[x * 4 + 3] = a;
        }
    }
    outBmp->UnlockBits(&od);
    return outBmp;
}

// 这份位图字节是不是「32 位 BMP 且 alpha 全 0」：Corel 常见写法，alpha 没用，
// 真正的透明在另一张蒙版里。
static bool CdrBmpAlphaAllZero(const std::vector<BYTE>& b)
{
    if (b.size() < 54 || b[0] != 'B' || b[1] != 'M') return false;
    if (Rd32(&b[14]) != 40) return false;
    const int w = (int)(int32_t)Rd32(&b[18]);
    const int h = (int)(int32_t)Rd32(&b[22]);
    if (w <= 0 || h <= 0 || Rd16(&b[28]) != 32) return false;
    const size_t stride = (size_t)w * 4;
    if (b.size() < 54 + stride * (size_t)h) return false;
    const size_t n = (size_t)w * (size_t)h;
    const size_t step = n / 4096 ? n / 4096 : 1;
    const BYTE* px = &b[54];
    for (size_t i = 0; i < n; i += step)
        if (px[i * 4 + 3] != 0) return false;
    return true;
}

// 「烘进底图」的另一种形态：位图存成 32 位但 alpha 全 0，画面外围铺一整片纯色
// （Corel 常见的中性灰 192）。四边命中率高、整体覆盖率合理时把它抠成透明。
Bitmap* KeyFlatSurround(Bitmap* src)
{
    if (!src) return nullptr;
    UINT w = src->GetWidth(), h = src->GetHeight();
    if (w < 32 || h < 32 || (unsigned long long)w * h > 40ull * 1000 * 1000) return nullptr;

    BitmapData bd;
    Rect lock(0, 0, (INT)w, (INT)h);
    if (src->LockBits(&lock, ImageLockModeRead, PixelFormat32bppARGB, &bd) != Ok) return nullptr;
    const int stride = bd.Stride;
    std::vector<BYTE> px((size_t)stride * h);
    memcpy(px.data(), bd.Scan0, px.size());
    src->UnlockBits(&bd);
    auto at = [&](int x, int y) -> BYTE* { return px.data() + (size_t)y * stride + x * 4; };

    const BYTE* c = at(0, 0);
    if (PxSat(c) > 24) return nullptr;            // 角落必须是中性色（灰/黑/白）
    if (c[0] >= 245 && c[1] >= 245 && c[2] >= 245) return nullptr; // 纯白底（二维码等）不抠
    const int tol = 10;
    auto same = [&](const BYTE* p) {
        return abs((int)p[0] - (int)c[0]) <= tol &&
               abs((int)p[1] - (int)c[1]) <= tol &&
               abs((int)p[2] - (int)c[2]) <= tol;
    };

    // 四条边的命中率都得高，避免「照片角落恰好是灰」这种误判
    int edgeHit = 0, edgeAll = 0;
    for (int x = 0; x < (int)w; ++x) { edgeAll += 2; edgeHit += same(at(x, 0)) + same(at(x, (int)h - 1)); }
    for (int y = 1; y + 1 < (int)h; ++y) { edgeAll += 2; edgeHit += same(at(0, y)) + same(at((int)w - 1, y)); }
    if (edgeAll == 0 || edgeHit < edgeAll * 85 / 100) return nullptr;

    // 覆盖率：太少抠不出底，几乎整张是纯色块则别动
    size_t hit = 0, total = 0;
    for (int y = 0; y < (int)h; y += 2)
        for (int x = 0; x < (int)w; x += 2) { ++total; hit += same(at(x, y)); }
    if (total == 0 || hit < total / 8 || hit > total * 92 / 100) return nullptr;

    std::vector<BYTE> mask((size_t)w * h);
    for (int y = 0; y < (int)h; ++y)
        for (int x = 0; x < (int)w; ++x)
            mask[(size_t)y * w + x] = same(at(x, y)) ? 0 : 255;
    std::vector<BYTE> soft = mask;
    for (int y = 1; y + 1 < (int)h; ++y)
        for (int x = 1; x + 1 < (int)w; ++x) {
            int sum = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) sum += mask[(size_t)(y + dy) * w + (x + dx)];
            soft[(size_t)y * w + x] = (BYTE)(sum / 9);
        }

    Bitmap* outBmp = new Bitmap((INT)w, (INT)h, PixelFormat32bppPARGB);
    if (outBmp->GetLastStatus() != Ok) { delete outBmp; return nullptr; }
    BitmapData od;
    if (outBmp->LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &od) != Ok) {
        delete outBmp;
        return nullptr;
    }
    for (int y = 0; y < (int)h; ++y) {
        BYTE* dst = (BYTE*)od.Scan0 + (size_t)y * od.Stride;
        for (int x = 0; x < (int)w; ++x) {
            BYTE a = soft[(size_t)y * w + x];
            const BYTE* s = at(x, y);
            dst[x * 4 + 0] = (BYTE)((s[0] * a + 127) / 255);
            dst[x * 4 + 1] = (BYTE)((s[1] * a + 127) / 255);
            dst[x * 4 + 2] = (BYTE)((s[2] * a + 127) / 255);
            dst[x * 4 + 3] = a;
        }
    }
    outBmp->UnlockBits(&od);
    return outBmp;
}

// CDR 里的位图：先解出来，再尽量还原 Corel 的位图透明
// libcdr 把位图写成 32 位 BI_RGB 的 BMP（alpha 在第四字节里），而 GDI+ 对
// BI_RGB 的 32 位 BMP 一律按不透明处理，软边位图就变成一块实色（中国画荷花的
// 花瓣：607×939 带渐变 alpha，画出来是硬边红块）。这里自己按字节解一遍：
// 只有「确实存在大比例半透明像素」时才接管，alpha 全 0 / 全 255 的仍走原路径。
static Bitmap* DecodeDib32Alpha(const std::vector<BYTE>& b)
{
    if (_wgetenv(L"CDR_DIB_ALPHA_NO")) return nullptr;
    if (b.size() < 54 || b[0] != 'B' || b[1] != 'M') return nullptr;
    if (Rd32(&b[14]) != 40) return nullptr;
    const int w = (int)(int32_t)Rd32(&b[18]);
    const int hRaw = (int)(int32_t)Rd32(&b[22]);
    if (w <= 0 || hRaw == 0 || Rd16(&b[28]) != 32) return nullptr;
    if (Rd32(&b[30]) != 0) return nullptr;  // 只要 BI_RGB
    const int h = hRaw < 0 ? -hRaw : hRaw;
    if ((unsigned long long)w * h > 40ull * 1000 * 1000) return nullptr;
    const size_t stride = (size_t)w * 4;
    if (b.size() < 54 + stride * (size_t)h) return nullptr;

    const BYTE* px = &b[54];
    const size_t n = (size_t)w * (size_t)h;
    const size_t step = n / 8192 ? n / 8192 : 1;
    size_t sample = 0, soft = 0, zero = 0, full = 0;
    for (size_t i = 0; i < n; i += step) {
        BYTE a = px[i * 4 + 3];
        ++sample;
        if (a == 0) ++zero;
        else if (a >= 250) ++full;
        else ++soft;
    }
    if (sample == 0) return nullptr;
    const double softFrac = (double)soft / (double)sample;
    const double zeroFrac = (double)zero / (double)sample;
    if (_wgetenv(L"CDR_DEBUG_DIB"))
        fprintf(stderr, "dib32 %dx%d soft=%.1f%% zero=%.1f%% full=%.1f%%\n", w, h,
                softFrac * 100, zeroFrac * 100, (double)full / (double)sample * 100);
    // 软边要够多；全 0 的交给下面的「全零 alpha」分支（那种 alpha 是垃圾，不是透明）
    if (softFrac < 0.02 || zeroFrac > 0.98) return nullptr;

    Bitmap* out = new Bitmap(w, h, PixelFormat32bppPARGB);
    if (!out || out->GetLastStatus() != Ok) { delete out; return nullptr; }
    BitmapData od;
    Rect lock(0, 0, w, h);
    if (out->LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &od) != Ok) {
        delete out;
        return nullptr;
    }
    for (int y = 0; y < h; ++y) {
        const BYTE* s = px + (size_t)(hRaw > 0 ? (h - 1 - y) : y) * stride;
        BYTE* d = (BYTE*)od.Scan0 + (size_t)y * od.Stride;
        for (int x = 0; x < w; ++x) {
            const BYTE a = s[x * 4 + 3];
            d[x * 4 + 0] = (BYTE)((s[x * 4 + 0] * a + 127) / 255);
            d[x * 4 + 1] = (BYTE)((s[x * 4 + 1] * a + 127) / 255);
            d[x * 4 + 2] = (BYTE)((s[x * 4 + 2] * a + 127) / 255);
            d[x * 4 + 3] = a;
        }
    }
    out->UnlockBits(&od);
    return out;
}

// 32 位 BMP 的第四字节在 BI_RGB 下是「未使用」，不是 alpha。Corel 存的照片常是这种
// 写法（整片 alpha=0），GDI+ 照 ARGB 解释就成了全透明图——源图还在，画出来什么都没有。
// CDR_BMP32_OPAQUE=1 时按 BI_RGB 语义当不透明解出来。
static Bitmap* DecodeBmp32Opaque(const std::vector<BYTE>& b)
{
    if (b.size() < 54 || b[0] != 'B' || b[1] != 'M') return nullptr;
    if (Rd32(&b[14]) != 40) return nullptr;
    const int w = (int)(int32_t)Rd32(&b[18]);
    const int hRaw = (int)(int32_t)Rd32(&b[22]);
    if (w <= 0 || hRaw == 0 || Rd16(&b[28]) != 32 || Rd32(&b[30]) != 0) return nullptr;
    const int h = hRaw < 0 ? -hRaw : hRaw;
    const size_t stride = (size_t)w * 4;
    if (b.size() < 54 + stride * (size_t)h) return nullptr;
    if ((unsigned long long)w * h > 40ull * 1000 * 1000) return nullptr;

    Bitmap* out = new Bitmap(w, h, PixelFormat32bppPARGB);
    if (!out || out->GetLastStatus() != Ok) { delete out; return nullptr; }
    BitmapData od;
    Rect lock(0, 0, w, h);
    if (out->LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &od) != Ok) {
        delete out;
        return nullptr;
    }
    const BYTE* px = &b[54];
    for (int y = 0; y < h; ++y) {
        const BYTE* s = px + (size_t)(hRaw > 0 ? (h - 1 - y) : y) * stride;
        BYTE* d = (BYTE*)od.Scan0 + (size_t)y * od.Stride;
        for (int x = 0; x < w; ++x) {
            d[x * 4 + 0] = s[x * 4 + 0];
            d[x * 4 + 1] = s[x * 4 + 1];
            d[x * 4 + 2] = s[x * 4 + 2];
            d[x * 4 + 3] = 255;
        }
    }
    out->UnlockBits(&od);
    return out;
}

Bitmap* SvgFillToBitmap(const std::vector<BYTE>& b, double* tileW, double* tileH);

Bitmap* DecodeCdrImage(const std::vector<BYTE>& b)
{
    if (const wchar_t* dd = _wgetenv(L"CDR_IMG_DUMP")) {
        static int dumpN = 0;
        wchar_t dp[MAX_PATH];
        swprintf_s(dp, MAX_PATH, L"%s\\img_%03d_%zu.bin", dd, dumpN++, b.size());
        if (FILE* df = _wfopen(dp, L"wb")) {
            fwrite(b.data(), 1, b.size(), df);
            fclose(df);
        }
    }
    if (Bitmap* dib = DecodeDib32Alpha(b)) return dib;
    // 32 位 BI_RGB 的第四字节本来就是“未使用”。Corel 存文件时把它填 0，
    // GDI+ 按 alpha=0 解出来会整张透明；按 BI_RGB 语义直接当不透明图解码。
    const bool alphaAllZero = CdrBmpAlphaAllZero(b);
    Bitmap* img = nullptr;
    if (alphaAllZero) img = DecodeBmp32Opaque(b);
    if (!img) img = DecodeImageBytes(b);
    if (!img && alphaAllZero && _wgetenv(L"CDR_BMP32_OPAQUE"))
        img = DecodeBmp32Opaque(b);
    if (!img) {
        // libcdr 把 PowerClip / 无容器框的矢量内容转成内联 SVG 再当图片交过来。
        // 采集阶段已经用 SvgFillToBitmap 量过尺寸并建了图元，绘制阶段必须同样能解，
        // 否则整段内容会静默消失（北国风情画 144 段内容就是这样整页丢失的）。
        double tw = 0, th = 0;
        if (Bitmap* svg = SvgFillToBitmap(b, &tw, &th)) return svg;
        return nullptr;
    }
    // 32bpp BI_RGB + 整片 alpha=0：GDI+ 会解成全透明（等于没画），按 BI_RGB 语义重解成不透明
    if (CdrBmpAlphaAllZero(b) && _wgetenv(L"CDR_BMP32_OPAQUE")) {
        if (Bitmap* op = DecodeBmp32Opaque(b)) {
            delete img;
            img = op;
        }
    }
    UINT w = img->GetWidth(), h = img->GetHeight();
    // ① 首选：CDR 里存的 8bpp alpha 蒙版（和 CorelDRAW 显示完全一致）
    //    注意 Bitmaps.dat 里同尺寸的 8bpp 记录未必是这张图的蒙版（可能是别的位图
    //    或分隔数据），误用会把整张照片压暗。只有「明显是蒙版」才用：要么有成片
    //    全透明像素（抠图），要么几乎全不透明（不掉色）。
    if (!_wgetenv(L"CDR_MASK_NO"))
    if (const std::vector<BYTE>* plane = CdrAlphaPlane((int)w, (int)h)) {
        size_t n = plane->size();
        size_t zeros = 0, opaque = 0;
        for (size_t i = 0; i < n; ++i) {
            BYTE a = (*plane)[i];
            if (a < 8) ++zeros;
            else if (a > 248) ++opaque;
        }
        double zeroFrac = n ? (double)zeros / (double)n : 0.0;
        double opaqueFrac = n ? (double)opaque / (double)n : 0.0;
        // 成片全透明（抠图）必须同时有可观的不透明前景；否则只是一张整体偏暗的
        // 普通位图（二维码.cdr 的 8bpp 数据就是这种），套上去整张图会变幽灵。
        const bool realMask = (zeroFrac > 0.02 && opaqueFrac >= 0.01) || opaqueFrac > 0.90;
        if (_wgetenv(L"CDR_DEBUG_MASK"))
            fprintf(stderr, "cdr-mask %ux%u zero=%.1f%% opaque=%.1f%% use=%d\n", w, h,
                    zeroFrac * 100, opaqueFrac * 100, realMask ? 1 : 0);
        if (realMask) {
            Bitmap* comp = ApplyAlphaPlane(img, *plane);
            if (comp) {
                delete img;
                return comp;
            }
        }
    }
    // ② 兜底：从像素里把「黑框 + 中性灰渐变」抠掉（CDR_KEY_NO=1 可关，便于排查误判）
    if (_wgetenv(L"CDR_KEY_NO")) return img;
    Bitmap* keyed = KeyNeutralBackdrop(img);
    if (keyed) {
        delete img;
        return keyed;
    }
    // ③ 再兜底：32 位但 alpha 全 0 的位图，外围常烘着一整片纯中性灰
    //    （区徽.cdr 的香港徽记：500×500、灰 192 铺底）。只对「alpha 一行都非零」的源图动手。
    if (!_wgetenv(L"CDR_FLATKEY_NO") && (CdrBmpAlphaAllZero(b) || _wgetenv(L"CDR_FLAT_ANY"))) {
        Bitmap* flat = KeyFlatSurround(img);
        if (flat) {
            delete img;
            return flat;
        }
    }
    return img;
}


// libcdr 遇到 CDR 的「矢量图案填充」时，会把整份 SVG 文档塞进 draw:fill-image。
// 这类数据用位图解码必然失败（GDI+ 只认 PNG/JPEG 等），改走自家 SVG 管线渲染，
// 再按 SVG 的 viewBox 尺寸当"瓷砖"平铺——CorelDRAW 的图案填充正是这个语义。
Bitmap* SvgFillToBitmap(const std::vector<BYTE>& b, double* tileW, double* tileH)
{
    *tileW = 0;
    *tileH = 0;
    if (b.size() < 16) return nullptr;
    const char* p = (const char*)b.data();
    if (memcmp(p, "<?xml", 5) != 0 && memcmp(p, "<svg", 4) != 0) return nullptr;

    std::string s(p, b.size());
    size_t vb = s.find("viewBox=");
    if (vb != std::string::npos) {
        size_t q1 = s.find('"', vb);
        size_t q2 = (q1 == std::string::npos) ? std::string::npos : s.find('"', q1 + 1);
        if (q1 != std::string::npos && q2 != std::string::npos) {
            std::string num = s.substr(q1 + 1, q2 - q1 - 1);
            double v[4] = {0, 0, 0, 0};
            int n = 0;
            const char* c = num.c_str();
            char* end = nullptr;
            while (n < 4) {
                double t = strtod(c, &end);
                if (end == c) break;
                v[n++] = t;
                c = end;
                while (*c == ' ' || *c == ',') ++c;
            }
            if (n == 4 && v[2] > 0 && v[3] > 0) {
                *tileW = v[2];
                *tileH = v[3];
            }
        }
    }

    DIB32 d;
    if (!DecodeSvgData(p, b.size(), d, 1024, nullptr)) return nullptr;
    if (d.w <= 0 || d.h <= 0 || d.bits.empty()) return nullptr;

    Bitmap* bmp = new Bitmap(d.w, d.h, PixelFormat32bppPARGB);
    if (bmp->GetLastStatus() != Ok) {
        delete bmp;
        return nullptr;
    }
    BitmapData bd;
    Rect lock(0, 0, d.w, d.h);
    if (bmp->LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Ok) {
        delete bmp;
        return nullptr;
    }
    for (int y = 0; y < d.h; ++y)
        memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride, d.bits.data() + (size_t)y * d.stride,
               (size_t)d.w * 4);
    bmp->UnlockBits(&bd);
    // CDR_FILLPNG=<目录> 时把解码出来的图案瓦片存成 PNG，直接看图案解成什么样
    if (const wchar_t* dp = _wgetenv(L"CDR_FILLPNG")) {
        static int pngN = 0;
        wchar_t path[MAX_PATH];
        swprintf_s(path, MAX_PATH, L"%s\\tile_%03d.png", dp, pngN++);
        SaveImageAs(bmp, path);
    }
    return bmp;
}

std::wstring Utf8ToWide(const char* s){    if (!s || !*s) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return std::wstring();
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

// 老版 CDR 里有些中文是按 GBK 双字节原样存的，libcdr 若把它当 UTF-16 读，
// 就变成「每个字节对成一个码点」的乱码：GBK 的 D6 D0（中）→ U+D6D0（훐），
// 整句显示成韩文。这里按同样的规则反推回字节，用 936 代码页重解一次。
// 只在「非 ASCII 字符全部落在韩文音节区」时动手，避免误伤真正的中文。
static std::wstring RepairDbcsMojibake(const std::wstring& w)
{
    if (w.empty()) return w;
    bool anyHangul = false;
    for (size_t i = 0; i < w.size(); ++i)
    {
        const unsigned cp = (unsigned)w[i];
        if (cp < 0x80) continue;
        if (cp >= 0xAC00 && cp <= 0xD7A3) { anyHangul = true; continue; }
        return w;                       // 有别的非 ASCII 字符，不像这种乱码
    }
    if (!anyHangul) return w;

    std::string bytes;
    bytes.reserve(w.size() * 2);
    for (size_t i = 0; i < w.size(); ++i)
    {
        const unsigned cp = (unsigned)w[i];
        if (cp < 0x80) { bytes.push_back((char)cp); continue; }
        const unsigned char lead = (unsigned char)(cp >> 8);
        const unsigned char trail = (unsigned char)(cp & 0xFF);
        if (lead < 0x81 || lead > 0xFE || trail < 0x40 || trail > 0xFE)
            return w;
        bytes.push_back((char)lead);
        bytes.push_back((char)trail);
    }
    const int n = MultiByteToWideChar(936, 0, bytes.c_str(), (int)bytes.size(), nullptr, 0);
    if (n <= 0) return w;
    std::wstring out((size_t)n, L'\0');
    if (MultiByteToWideChar(936, 0, bytes.c_str(), (int)bytes.size(), &out[0], n) <= 0)
        return w;
    for (size_t i = 0; i < out.size(); ++i)
        if (out[i] == 0xFFFD) return w;  // 解不出来就别换
    if (getenv("CDR_DEBUG_TEXT"))
        fwprintf(stderr, L"[text] repair dbcs: %ls -> %ls\n", w.c_str(), out.c_str());
    return out;
}

// 另一种乱码：CDR 里 UTF-16LE 的字节被两两对调后当 GBK 双字节解了。
// 例：「设计」UTF-16LE = BE 8B A1 8B → 对调 → 8B BE 8B A1 = GBK「嬀嫛」。
// 只在「非 ASCII 全是 CJK 汉字、且反推回来全是干净的 CJK/ASCII」时才替换。
static std::wstring RepairUtf16SwapMojibake(const std::wstring& w)
{
    bool anyCjk = false;
    for (size_t i = 0; i < w.size(); ++i)
    {
        const unsigned cp = (unsigned)w[i];
        if (cp < 0x80) continue;
        if (cp >= 0x4E00 && cp <= 0x9FFF) { anyCjk = true; continue; }
        return w;
    }
    if (!anyCjk) return w;
    // 逐字按 936 编回字节（任何一个编不出来就放弃）
    std::string bytes;
    bytes.reserve(w.size() * 2);
    for (size_t i = 0; i < w.size(); ++i)
    {
        const wchar_t ch = w[i];
        if ((unsigned)ch < 0x80) { bytes.push_back((char)ch); continue; }
        BOOL used = FALSE;
        char buf[4] = {0};
        int n = WideCharToMultiByte(936, WC_NO_BEST_FIT_CHARS, &ch, 1, buf, sizeof(buf), nullptr, &used);
        if (n != 2 || used) return w;
        bytes.push_back(buf[0]);
        bytes.push_back(buf[1]);
    }
    if (bytes.size() % 2) return w;
    std::wstring out;
    out.reserve(bytes.size() / 2);
    for (size_t i = 0; i < bytes.size(); i += 2)
    {
        const wchar_t u = (wchar_t)((unsigned char)bytes[i ^ 1] | ((unsigned)(unsigned char)bytes[i] << 8));
        const unsigned cp = (unsigned)u;
        // 只接受 ASCII / CJK 汉字 / 全角标点，其它（韩文、私用区、控制符）判失败
        if (cp == 0x20 || (cp >= 0x21 && cp <= 0x7E) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
            (cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF00 && cp <= 0xFFEF))
            out.push_back(u);
        else
            return w;
    }
    if (getenv("CDR_DEBUG_TEXT"))
        fwprintf(stderr, L"[text] repair utf16swap: %ls -> %ls\n", w.c_str(), out.c_str());
    return out;
}

// 又一种：UTF-16LE 字节被直接当成 GBK 双字节解了（没有对调）。
// 例：「巴斯」UTF-16LE = F4 5D AF 65 → GBK 读作「鬩痚」。
// 只在「原文是rare字（GBK 扩展区，不在 GB2312 一级字库）、解出来是 GB2312
// 一级常用字」时替换，避免把正常汉字误改。
static bool GbkIsLevel1(unsigned short u)
{
    if (u < 0x80) return true;
    BOOL used = FALSE;
    char b[4] = {0};
    int n = WideCharToMultiByte(936, WC_NO_BEST_FIT_CHARS, (LPCWCH)&u, 1, b, 4, nullptr, &used);
    if (n != 2 || used) return false;
    const unsigned char l = (unsigned char)b[0], t = (unsigned char)b[1];
    return l >= 0xB0 && l <= 0xD7 && t >= 0xA1 && t <= 0xFE;
}

static std::wstring RepairGbkWideAsUtf16(const std::wstring& w)
{
    if (w.empty()) return w;
    std::wstring out;
    out.reserve(w.size());
    bool changed = false;
    size_t i = 0;
    while (i < w.size())
    {
        // 收集一段「罕见汉字」连续段
        size_t j = i;
        std::string bytes;
        while (j < w.size() && (unsigned)w[j] >= 0x80)
        {
            BOOL used = FALSE;
            char b[4] = {0};
            int n = WideCharToMultiByte(936, WC_NO_BEST_FIT_CHARS, &w[j], 1, b, 4, nullptr, &used);
            if (n != 2 || used) break;
            const unsigned short cu = (unsigned short)w[j];
            if (GbkIsLevel1(cu)) break;   // 常用字，不是这种乱码字节
            bytes.push_back(b[0]);
            bytes.push_back(b[1]);
            ++j;
        }
        if (bytes.size() >= 4 && bytes.size() % 4 == 0)
        {
            std::wstring dec;
            bool ok = true;
            for (size_t k = 0; k < bytes.size(); k += 4)
            {
                const unsigned short u1 = (unsigned short)((unsigned char)bytes[k] |
                                                           ((unsigned)(unsigned char)bytes[k + 1] << 8));
                const unsigned short u2 = (unsigned short)((unsigned char)bytes[k + 2] |
                                                           ((unsigned)(unsigned char)bytes[k + 3] << 8));
                if (!GbkIsLevel1(u1) || !GbkIsLevel1(u2) ||
                    (u1 < 0x80) != (u2 < 0x80) || u1 < 0x80)
                {
                    ok = false;
                    break;
                }
                dec.push_back((wchar_t)u1);
                dec.push_back((wchar_t)u2);
            }
            if (ok && !dec.empty())
            {
                out += dec;
                changed = true;
                i = j;
                continue;
            }
        }
        out.push_back(w[i]);
        ++i;
    }
    if (!changed) return w;
    if (getenv("CDR_DEBUG_TEXT"))
        fwprintf(stderr, L"[text] repair gbk-wide: %ls -> %ls\n", w.c_str(), out.c_str());
    return out;
}

std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

Color ParseColor(const std::string& s, BYTE alpha = 255)
{
    if (s.empty() || s[0] != '#') return Color(alpha, 0, 0, 0);
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return 0;
    };
    if (s.size() >= 7)
        return Color(alpha, (BYTE)(hex(s[1]) * 16 + hex(s[2])), (BYTE)(hex(s[3]) * 16 + hex(s[4])),
                     (BYTE)(hex(s[5]) * 16 + hex(s[6])));
    if (s.size() >= 4)
        return Color(alpha, (BYTE)(hex(s[1]) * 17), (BYTE)(hex(s[2]) * 17), (BYTE)(hex(s[3]) * 17));
    return Color(alpha, 0, 0, 0);
}

// ------------------------------------------------------------------ 样式
struct GradStop
{
    float off = 0;
    Color col;
};

struct Style
{
    int fill = 0;  // 0 无，1 纯色，2 渐变，3 位图填充
    Color fillColor = Color(255, 0, 0, 0);
    std::vector<GradStop> stops;
    std::vector<BYTE> fillImg;
    double fillTileW = 0;   // 图案瓦片在文档里的实际尺寸（pt），0 = 用 SVG 的 viewBox
    double fillTileH = 0;
    double fillOffX = 0;    // 平铺相位（占瓦片宽/高的比例，0..1）
    double fillOffY = 0;
    float angle = 0;   // 度
    bool radial = false;
    bool square = false;
    bool squareFar = false;
    int stroke = 0;    // 0 无，1 实线，2 虚线
    Color strokeColor = Color(255, 0, 0, 0);
    float strokeW = 0;
    int cap = 0;       // 0 butt, 1 round, 2 square
    int join = 0;      // 0 miter, 1 round, 2 bevel
    std::vector<float> dash;
    float opacity = 1.0f;
    // 填充透明度渐变：trA/trB 是沿填充渐变轴起点/终点的 alpha（1 = 完全不透明）
    float trA = 1.0f;
    float trB = 1.0f;
    bool evenOdd = true;
    // 对象实参里的渐变两端色（draw:start-color / draw:end-color）。blend 生成的一整组
    // 图元共用挂在 props 上的那条渐变列表，每个对象真正该用的颜色只在这两个实参里
    // （蝴蝶身体的上下圆帽：实参是 #cc6600→#ff9900，列表却是全页那条淡渐变）。
    bool hasAttrCol = false;
    Color attrA = Color(255, 0, 0, 0);
    Color attrB = Color(255, 0, 0, 0);
};

struct TextRun
{
    std::wstring text;
    std::wstring font;
    float size = 12;
    Color color = Color(255, 0, 0, 0);
    bool bold = false;
    bool italic = false;
};

struct TextLine
{
    std::vector<TextRun> runs;
    int align = 0;  // 0 left, 1 center, 2 right
};

// ------------------------------------------------------------------ 显示列表
struct Fig
{
    enum Kind { Shape, Image, Text } kind = Shape;

    GraphicsPath path;
    Style st;

    // Image：保留原始编码字节，绘制时再解码，避免长期持有 GDI+ 对象
    std::vector<BYTE> img;
    float ix = 0, iy = 0, iw = 0, ih = 0;
    float rotate = 0;
    bool mirrorX = false;
    bool mirrorY = false;

    // Text
    float tx = 0, ty = 0, tw = 0, th = 0;
    float trot = 0;     // 文本旋转角（度，Corel 的竖排文字就是 90/-90）
    std::vector<TextLine> lines;

    // PowerClip 容器裁剪框（文档坐标）；libcdr 直绘模式经 startLayer 传入
    RectF clip{};
    bool hasClip = false;

    // PowerClip 内容画布 → 容器框 的缩放/平移（内容自成一套坐标时要补）
    bool hasXf = false;
    float xfS = 1, xfDx = 0, xfDy = 0;
    // PowerClip 内容段号（libcdr 直绘模式打标记，渲染侧负责落框）
    int unit = -1;
    // 图元原始类型：0 路径/多边形、1 矩形、2 椭圆
    int prim = 0;

    // 水印盘：文件里排在最后、实际压在底层的大色块（不重排下标，绘制时先画）
    bool toBack = false;
    // 压在底板上的半透明大水印：贴到底板之后、裁进底板轮廓、不透明度另算
    const Fig* wmClip = nullptr;
    // 被整块底板压暗的图（刘萍展架左栏顶部场景图）：画完按底板色叠一层半透明
    float heroDim = 0.0f;
    float heroCr = 0, heroCg = 0, heroCb = 0;
    bool heroAnchor = false;   // hero 照片按裁剪框左对齐铺满（而不是居中/按原落位偏右裁）

    // 图元所属页面（解析缓存收集全部页面，渲染时按页过滤）
    int page = -1;
    // 混合（Blend）步序号：>=0 表示这一份被判定为混合中间步，绘制时用色相环插值
    // 得到的纯色代替文件里那份「所有步都一样」的渐变（Corel 的彩虹混合是运行时算的）
    int blendIdx = -1;
    int blendN = 0;
    // 混合步的色相偏移（度）：Corel 的 Blend 每步颜色是运行时按色相环插值出来的，
    // 文件里所有步共用同一条渐变，所以只能按「步序号/总步数」自己算。
    double blendHue = 0.0;
    // 该步在链里的序号与链长（链=沿混合路径的一串同尺寸同渐变的步）
    int blendSeq = 0;
    int blendChain = 0;
};

// 复制一个图元（GraphicsPath 不可拷贝，只能 Clone）。混合步补全时用来复制同款步。
inline std::unique_ptr<Fig> CloneFig(const Fig* src)
{
    std::unique_ptr<Fig> c(new Fig());
    c->kind = src->kind;
    c->st = src->st;
    c->img = src->img;
    c->ix = src->ix; c->iy = src->iy; c->iw = src->iw; c->ih = src->ih;
    c->rotate = src->rotate;
    c->mirrorX = src->mirrorX; c->mirrorY = src->mirrorY;
    c->tx = src->tx; c->ty = src->ty; c->tw = src->tw; c->th = src->th;
    c->trot = src->trot;
    c->toBack = src->toBack;
    c->heroAnchor = src->heroAnchor;
    c->lines = src->lines;
    c->clip = src->clip;
    c->hasClip = src->hasClip;
    c->hasXf = src->hasXf; c->xfS = src->xfS; c->xfDx = src->xfDx; c->xfDy = src->xfDy;
    c->unit = src->unit;
    c->prim = src->prim;
    c->page = src->page;
    // GraphicsPath 的拷贝构造/赋值都是私有的，只能把子路径并进来
    c->path.AddPath(const_cast<GraphicsPath*>(&src->path), FALSE);
    return c;
}

// 字体族缓存项（只增不减，见 PickFamily 里的说明）
struct FamilyEntry
{
    std::wstring name;
    FontFamily* fam = nullptr;
};

// 纯拉丁文本（无 CJK/全角字符）—— 缺字体时用 Arial 替，宽度比雅黑更接近
// CorelDRAW 的排法（「Full category」实测 Corel 148.8，雅黑只排到 132.6）
static bool TextIsLatin(const std::wstring& t)
{
    if (t.empty()) return false;
    for (wchar_t c : t)
        if (c > 0x7F) return false;
    return true;
}

// ------------------------------------------------------------------ 绘制辅助
const FontFamily* PickFamily(const std::wstring& name, bool latinOnly = false)
{
    // GDI+ 对象不能放进函数静态变量：它们会在 GdiplusShutdown 之后析构，届时
    // GdipDeleteFontFamily 拿到的是非法句柄（实测会 0xC0000005）。所以缓存用
    // 裸指针并刻意不释放，规模也就几十个字体名。
    static std::vector<FamilyEntry>* cache = new std::vector<FamilyEntry>();
    static const wchar_t* kFallbacks[] = {L"Microsoft YaHei", L"SimHei", L"SimSun", L"Arial"};

    auto lookup = [](const std::wstring& key) -> FontFamily* {
        for (auto& e : *cache)
            if (e.name == key) return e.fam;
        FontFamily* fam = new FontFamily(key.c_str());
        // GetLastStatus 对未安装的字体名也可能返回 Ok（GDI+ 是延迟解析的），
        // 必须再用 IsAvailable 确认，否则「华文细黑」会被当成存在、实际却
        // 由系统悄悄换成别的字体，排出来的字宽和 CorelDRAW 差一截。
        if (fam->GetLastStatus() != Ok || !fam->IsAvailable()) {
            delete fam;
            return nullptr;
        }
        cache->push_back(FamilyEntry{key, fam});
        return fam;
    };

    if (!name.empty()) {
        FontFamily* fam = lookup(name);
        if (fam) return fam;
        // libcdr 有时只把字体名的 UTF-16 低字节带出来（「思源黑体 CN Normal」变成
        // \x1d\x90\xd1S CN Normal），直接查不到已安装字体，就会落到 Arial，
        // 中文字宽整体偏宽 3%，整段折行比 CorelDRAW 少排一个字。这里拿低字节
        // 签名去扫系统字体，找回真正的字族。
        bool damaged = false;
        for (wchar_t c : name)
            if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) damaged = true;
        if (damaged) {
            static std::vector<std::pair<std::wstring, std::wstring>>* sig = nullptr;
            if (!sig) {
                sig = new std::vector<std::pair<std::wstring, std::wstring>>();
                InstalledFontCollection col;
                INT cnt = col.GetFamilyCount();
                std::vector<FontFamily> all((size_t)std::max(0, cnt));
                INT found = 0;
                if (cnt > 0 && col.GetFamilies(cnt, all.data(), &found) == Ok) {
                    for (INT i = 0; i < found; ++i) {
                        WCHAR nm[LF_FACESIZE] = {0};
                        if (all[i].GetFamilyName(nm) != Ok) continue;
                        std::wstring fn = nm;
                        std::wstring s2;
                        for (wchar_t c : fn) s2.push_back((wchar_t)(c & 0xFF));
                        sig->push_back(std::make_pair(s2, fn));
                    }
                }
            }
            for (auto& e : *sig)
                if (e.first.size() == name.size() &&
                    std::equal(e.first.begin(), e.first.end(), name.begin()))
                    if (FontFamily* f2 = lookup(e.second)) {
                        if (dbgText) fprintf(stderr, "pickfont: %.24ls -> %.24ls (sig)\n",
                                             name.c_str(), e.second.c_str());
                        return f2;
                    }
        }
    }
    if (latinOnly) {
        if (FontFamily* fam = lookup(L"Arial")) {
            if (dbgText && !name.empty()) fprintf(stderr, "pickfont: %.24ls -> Arial (latin fallback)\n",
                                                   name.c_str());
            return fam;
        }
    }
    for (auto fb : kFallbacks) {
        FontFamily* fam = lookup(fb);
        if (fam) {
            if (dbgText && !name.empty()) fprintf(stderr, "pickfont: %.24ls -> %.24ls (fallback)\n",
                                                   name.c_str(), fb);
            return fam;
        }
    }
    // 兜底：用通用无衬线族名建一个（GDI+ 里 GenericSansSerif() 是常量引用，
    // 不能拿去构造新的 FontFamily）
    FontFamily* fam = lookup(L"Arial");
    if (!fam) fam = lookup(L"Microsoft Sans Serif");
    return fam;
}

// ------------------------------------------------------------------ Painter
class CdrPainter : public RVNGDrawingInterface
{
public:
    explicit CdrPainter(int targetPage = -1) : target_(targetPage) {}
    ~CdrPainter() override = default;

    int pageCount() const { return pageCount_; }
    double pageW() const { return pageW_; }
    double pageH() const { return pageH_; }
    double pageW(int i) const { return (i >= 0 && i < (int)pageDims_.size()) ? pageDims_[i].first : 612.0; }
    double pageH(int i) const { return (i >= 0 && i < (int)pageDims_.size()) ? pageDims_[i].second : 792.0; }
    std::vector<std::unique_ptr<Fig>>& figs() { return figs_; }
    // 段号 → 容器框（libcdr 在 orphan 段上打的 cdr:frame-*）
    const std::map<int, RectF>& frameHints() const { return frameHints_; }

    // ---------------------------------------------------------- 文档/页面
    void startDocument(const RVNGPropertyList&) override {}
    void endDocument() override {}
    void setDocumentMetaData(const RVNGPropertyList&) override {}
    void defineEmbeddedFont(const RVNGPropertyList&) override {}

    void startPage(const RVNGPropertyList& p) override
    {
        pageIndex_ = pageCount_++;
        double w = Len(p, "svg:width", 612.0);
        double h = Len(p, "svg:height", 792.0);
        pageW_ = (w > 0) ? w : 612.0;
        pageH_ = (h > 0) ? h : 792.0;
        pageDims_.emplace_back(pageW_, pageH_);
        // 收集全部页面：解析缓存复用同一份图元列表，渲染时按 Fig::page 过滤。
        active_ = (target_ < 0 || pageIndex_ == target_);
        style_ = Style();
    }

    void endPage() override { active_ = false; }
    void startMasterPage(const RVNGPropertyList& p) override { startPage(p); }
    void endMasterPage() override { endPage(); }

    void setStyle(const RVNGPropertyList& p) override { ApplyStyle(p, style_); }

    void startLayer(const RVNGPropertyList& p) override
    {
        // libcdr 直绘模式用带 librevenge:clip-* 层包裹 PowerClip 内容；
        // 普通组标记也走 startLayer/endLayer，压入空矩形保持栈平衡。
        if (GetEnvironmentVariableW(L"CDR_DEBUG", nullptr, 0) > 0)
            fprintf(stderr, "cdr-layer: clip-x=%s\n", Has(p, "librevenge:clip-x") ? "yes" : "no");
        if (Has(p, "librevenge:clip-x")) {
            float x = (float)Len(p, "librevenge:clip-x");
            float y = (float)Len(p, "librevenge:clip-y");
            float w = (float)Len(p, "librevenge:clip-width");
            float h = (float)Len(p, "librevenge:clip-height");
            clipStack_.push_back(RectF(x, y, w, h));
        } else if (!clipStack_.empty()) {
            // 无裁剪属性的普通组标记：继承当前裁剪状态（PowerClip 内容
            // 里的组标记不能把外层裁剪顶掉）
            clipStack_.push_back(clipStack_.back());
        } else {
            clipStack_.push_back(RectF());
        }
        Xf xf;
        // 普通组标记要继承外层的段落号与变换，否则 PowerClip 内容里再套一层
        // 组，里面的图片就丢了 cdr:unit 标记，不会被裁到容器框里
        if (!xfStack_.empty()) xf = xfStack_.back();
        if (Has(p, "cdr:unit")) xf.unit = (int)Num(p, "cdr:unit", -1.0);
        // orphan 段的容器框：libcdr 在 collectVect 时记下的 m_currentBBox
        if (Has(p, "cdr:frame-x") && xf.unit >= 0) {
            RectF fr((float)Len(p, "cdr:frame-x"), (float)Len(p, "cdr:frame-y"),
                     (float)Len(p, "cdr:frame-width"), (float)Len(p, "cdr:frame-height"));
            if (fr.Width > 0 && fr.Height > 0) frameHints_[xf.unit] = fr;
        }
        if (Has(p, "cdr:xf-scale")) {
            xf.has = true;
            xf.s = (float)Num(p, "cdr:xf-scale", 1.0);
            xf.dx = (float)Num(p, "cdr:xf-dx", 0.0);
            xf.dy = (float)Num(p, "cdr:xf-dy", 0.0);
        }
        xfStack_.push_back(xf);
    }
    void endLayer() override
    {
        if (!clipStack_.empty()) clipStack_.pop_back();
        if (!xfStack_.empty()) xfStack_.pop_back();
    }
    void startEmbeddedGraphics(const RVNGPropertyList&) override {}
    void endEmbeddedGraphics() override {}
    void openGroup(const RVNGPropertyList&) override {}
    void closeGroup() override {}

    // ---------------------------------------------------------- 图元
    void drawRectangle(const RVNGPropertyList& p) override
    {
        if (!active_) return;
        Style st = style_;
        ApplyStyle(p, st);
        auto f = NewFig(Fig::Shape);
        double x = Len(p, "svg:x"), y = Len(p, "svg:y");
        double w = Len(p, "svg:width"), h = Len(p, "svg:height");
        f->path.AddRectangle(RectF((REAL)x, (REAL)y, (REAL)w, (REAL)h));
        f->prim = 1;
        f->st = st;
    }

    void drawEllipse(const RVNGPropertyList& p) override
    {
        if (!active_) return;
        Style st = style_;
        ApplyStyle(p, st);
        auto f = NewFig(Fig::Shape);
        double cx = Len(p, "svg:cx"), cy = Len(p, "svg:cy");
        double rx = Len(p, "svg:rx"), ry = Len(p, "svg:ry");
        if (rx <= 0 && Has(p, "svg:r")) rx = ry = Len(p, "svg:r");
        f->path.AddEllipse(RectF((REAL)(cx - rx), (REAL)(cy - ry), (REAL)(2 * rx), (REAL)(2 * ry)));
        f->prim = 2;
        f->st = st;
    }

    void drawPolygon(const RVNGPropertyList& p) override { DrawPoly(p, true); }
    void drawPolyline(const RVNGPropertyList& p) override { DrawPoly(p, false); }

    void drawPath(const RVNGPropertyList& p) override
    {
        if (!active_) return;
        Style st = style_;
        ApplyStyle(p, st);
        auto f = NewFig(Fig::Shape);
        if (!BuildPath(p, f->path)) {
            figs_.pop_back();
            return;
        }
        f->st = st;
        if (getenv("CDR_DEBUG_STOPS")) {
            char b[160];
            int n = 0;
            if (st.stops.size() >= 2) {
                n = snprintf(b, sizeof(b), "[pstops] n=%d c0=%02x%02x%02x c1=%02x%02x%02x rad=%d ang=%.0f",
                             (int)st.stops.size(), st.stops[0].col.GetRed(), st.stops[0].col.GetGreen(),
                             st.stops[0].col.GetBlue(), st.stops[1].col.GetRed(), st.stops[1].col.GetGreen(),
                             st.stops[1].col.GetBlue(), st.radial ? 1 : 0, st.angle);
            } else {
                n = snprintf(b, sizeof(b), "[pstops] n=%d fill=%d col=%02x%02x%02x", (int)st.stops.size(),
                             st.fill, st.fillColor.GetRed(), st.fillColor.GetGreen(), st.fillColor.GetBlue());
            }
            if (n > 0) fprintf(stderr, "%s\n", b);
        }
    }

    void drawConnector(const RVNGPropertyList& p) override
    {
        if (!active_) return;
        Style st = style_;
        ApplyStyle(p, st);
        auto f = NewFig(Fig::Shape);
        if (Has(p, "svg:d")) {
            if (!BuildPath(p, f->path)) {
                figs_.pop_back();
                return;
            }
        } else {
            f->path.AddLine((REAL)Len(p, "svg:x1"), (REAL)Len(p, "svg:y1"), (REAL)Len(p, "svg:x2"),
                            (REAL)Len(p, "svg:y2"));
        }
        f->st = st;
    }

    void drawGraphicObject(const RVNGPropertyList& p) override
    {
        if (GetEnvironmentVariableW(L"CDR_DEBUG", nullptr, 0) > 0)
            fprintf(stderr, "cdr-debug: drawGraphicObject active=%d page=%d target=%d\n",
                    (int)active_, pageIndex_, target_);
        if (!active_) return;
        static const bool dbgImgProps = GetEnvironmentVariableW(L"CDR_DEBUG_IMG", nullptr, 0) > 0;
        if (dbgImgProps) {
            RVNGPropertyList::Iter it(p);
            int n = 0;
            while (it.next() && n < 40) {
                const char* k = it.key();
                if (!k) break;
                if (strcmp(k, "office:binary-data") == 0) { fprintf(stderr, "cdr-img-key: %s\n", k); ++n; continue; }
                const RVNGProperty* v = it();
                fprintf(stderr, "cdr-img-key: %s = %s\n", k,
                        v ? v->getStr().cstr() : "");
                ++n;
            }
        }
        ++dbgGraphicImages;
        std::vector<BYTE> raw = DecodeBinaryProp(p, "office:binary-data");
        if (raw.empty()) return;

        // 调试：CDR_DUMP_IMG=<目录> 时把每张嵌入位图的原始字节落盘，便于查透明通道
        if (const wchar_t* dir = _wgetenv(L"CDR_DUMP_IMG")) {
            wchar_t path[MAX_PATH];
            wsprintfW(path, L"%s\\img%d.bin", dir, dbgGraphicImages - 1);
            FILE* f = _wfopen(path, L"wb");
            if (f) {
                fwrite(raw.data(), 1, raw.size(), f);
                fclose(f);
            }
        }

        // 先解一次拿到真实像素尺寸（CDR 里有时不给 svg:width/height）
        Bitmap* img = DecodeImageBytes(raw);
        if (!img) {
            // libcdr 把矢量内容（例如 PowerClip 里的一整段图形）转成内联 SVG
            // 之后再作为图片交给渲染器，这里按 SVG 解一次
            double tw = 0, th = 0;
            Bitmap* svgBmp = SvgFillToBitmap(raw, &tw, &th);
            if (getenv("CDR_DEBUG_IMFIG"))
                fprintf(stderr, "[svgimg] %s len=%zu %gx%g\n", svgBmp ? "ok" : "FAIL",
                        raw.size(), tw, th);
            if (!svgBmp) return;
            img = svgBmp;
        }
        UINT iw = img->GetWidth(), ih = img->GetHeight();
        delete img;
        if (!iw || !ih) return;

        auto f = NewFig(Fig::Image);
        f->img = std::move(raw);
        // libcdr 的「无容器框内容按并集铺页」路径已经把坐标换算成页面坐标，
        // 不能再当 PowerClip 段落处理（否则会因配不到容器框而被整段丢弃）。
        if (Has(p, "cdr:as-is")) f->unit = -1;
        f->ix = (float)Len(p, "svg:x");
        f->iy = (float)Len(p, "svg:y");
        f->iw = (float)Len(p, "svg:width");
        f->ih = (float)Len(p, "svg:height");
        if (f->iw <= 0 || f->ih <= 0) {
            f->iw = (float)iw;
            f->ih = (float)ih;
        }
        f->rotate = (float)Num(p, "librevenge:rotate");
        if (const RVNGProperty* pr = p["draw:mirror-horizontal"]) f->mirrorX = pr->getInt() != 0;
        if (const RVNGProperty* pr = p["draw:mirror-vertical"]) f->mirrorY = pr->getInt() != 0;
    }

    // ---------------------------------------------------------- 文本
    void startTextObject(const RVNGPropertyList& p) override
    {
        if (!active_) return;
        textActive_ = true;
        boxX_ = Len(p, "svg:x");
        boxY_ = Len(p, "svg:y");
        boxW_ = Len(p, "svg:width");
        boxH_ = Len(p, "svg:height");
        textRot_ = (float)Num(p, "librevenge:rotate");
        if (getenv("CDR_DUMP_PROPS")) {
            RVNGPropertyList::Iter it(p);
            for (; it.next();)
                fprintf(stderr, "prop: %s = %s\n", it.key(), it()->getStr().cstr());
            fprintf(stderr, "prop: ----\n");
        }
        lines_.clear();
        cur_ = TextLine();
        lastSize_ = 12;
        span_ = TextRun();
    }

    void endTextObject() override
    {
        if (!active_) {
            textActive_ = false;
            return;
        }
        FlushLine();
        if (!lines_.empty()) {
            auto f = NewFig(Fig::Text);
            f->tx = (float)boxX_;
            f->ty = (float)boxY_;
            f->tw = (float)boxW_;
            f->th = (float)boxH_;
            f->lines = lines_;
            f->trot = textRot_;
            if (dbgText) {
                std::string head;
                for (auto& r : lines_[0].runs) {
                    head += std::string(r.text.begin(), r.text.end());
                    if (head.size() > 24) break;
                }
                std::string face;
                for (auto& r : lines_[0].runs) {
                    face += " [";
                    face += std::string(r.font.begin(), r.font.end());
                    char b[24];
                    snprintf(b, sizeof(b), " %.1f]", r.size);
                    face += b;
                }
                fprintf(stderr, "cdr-text: x=%.2f y=%.2f w=%.2f h=%.2f lines=%zu color=%08lx%s \"%s\"\n",
                        f->tx, f->ty, f->tw, f->th, f->lines.size(),
                        lines_[0].runs.empty() ? 0ul : (unsigned long)lines_[0].runs[0].color.GetValue(),
                        face.c_str(), head.c_str());
            }
        }
        lines_.clear();
        textActive_ = false;
    }

    void openParagraph(const RVNGPropertyList& p) override
    {
        if (!active_) return;
        FlushLine();
        cur_ = TextLine();
        std::string a = Str(p, "fo:text-align");
        if (a == "end" || a == "right") cur_.align = 2;
        else if (a == "center") cur_.align = 1;
    }

    void closeParagraph() override { if (active_) FlushLine(); }

    void openSpan(const RVNGPropertyList& p) override
    {
        if (!active_) return;
        span_ = TextRun();
        std::string f = Str(p, "style:font-name");
        if (f.empty()) f = Str(p, "fo:font-family");
        span_.font = Utf8ToWide(f.c_str());
        double sz = Len(p, "fo:font-size", 12.0);
        span_.size = (float)(sz > 0 ? sz : 12.0);
        lastSize_ = span_.size;
        std::string c = Str(p, "fo:color");
        if (!c.empty()) span_.color = ParseColor(c);
        std::string wgt = Str(p, "fo:font-weight");
        span_.bold = (wgt == "bold" || wgt == "600" || wgt == "700" || wgt == "800" || wgt == "900");
        span_.italic = (Str(p, "fo:font-style") == "italic");
    }

    void closeSpan() override {}
    void insertText(const RVNGString& t) override
    {
        if (!active_) return;
        TextRun r = span_;
        r.text = RepairGbkWideAsUtf16(RepairUtf16SwapMojibake(RepairDbcsMojibake(Utf8ToWide(t.cstr()))));
        if (!r.text.empty()) cur_.runs.push_back(r);
    }
    void insertSpace() override
    {
        if (!active_) return;
        TextRun r = span_;
        r.text = L" ";
        cur_.runs.push_back(r);
    }
    void insertTab() override { insertSpace(); }
    void insertLineBreak() override { FlushLine(); }
    void insertField(const RVNGPropertyList&) override {}

    // 表格 / 列表：CDR 基本不用，保持空实现
    void startTableObject(const RVNGPropertyList&) override {}
    void endTableObject() override {}
    void openTableRow(const RVNGPropertyList&) override {}
    void closeTableRow() override {}
    void openTableCell(const RVNGPropertyList&) override {}
    void closeTableCell() override {}
    void insertCoveredTableCell(const RVNGPropertyList&) override {}
    void openOrderedListLevel(const RVNGPropertyList&) override {}
    void openUnorderedListLevel(const RVNGPropertyList&) override {}
    void closeOrderedListLevel() override {}
    void closeUnorderedListLevel() override {}
    void openListElement(const RVNGPropertyList&) override
    {
        if (!active_) return;
        FlushLine();
        cur_ = TextLine();
    }
    void closeListElement() override { if (active_) FlushLine(); }
    void defineParagraphStyle(const RVNGPropertyList&) override {}
    void defineCharacterStyle(const RVNGPropertyList&) override {}
    void openLink(const RVNGPropertyList&) override {}
    void closeLink() override {}

private:
    Fig* NewFig(Fig::Kind k)
    {
        figs_.emplace_back(new Fig());
        figs_.back()->kind = k;
        figs_.back()->page = pageIndex_;
        if (!clipStack_.empty() && clipStack_.back().Width > 0 && clipStack_.back().Height > 0) {
            figs_.back()->clip = clipStack_.back();
            figs_.back()->hasClip = true;
        }
        if (!xfStack_.empty() && xfStack_.back().has) {
            figs_.back()->hasXf = true;
            figs_.back()->xfS = xfStack_.back().s;
            figs_.back()->xfDx = xfStack_.back().dx;
            figs_.back()->xfDy = xfStack_.back().dy;
        }
        if (!xfStack_.empty()) figs_.back()->unit = xfStack_.back().unit;
        return figs_.back().get();
    }

    void ApplyStyle(const RVNGPropertyList& p, Style& st)
    {
        // 试验：props 里完全没有填充信息时，不要沿用上一个对象的填充。
        // 以前 st 是从 style_（上一个样式）拷来的，没写 fill 的对象会继承前一个的
        // 渐变/位图，整页出现「同一张图案」的串色（花布.cdr 的 7 层图案互相串）。
        if (getenv("CDR_NOFILL_RESET") && !Has(p, "draw:fill") && !Has(p, "draw:fill-image") &&
            !Has(p, "draw:fill-color") && !Has(p, "draw:start-color")) {
            st.fill = 0;
            st.stops.clear();
            st.fillImg.clear();
            st.hasAttrCol = false;
        }
        if (Has(p, "draw:fill")) {
            std::string f = Str(p, "draw:fill");
            if (f == "solid") st.fill = 1;
            else if (f == "gradient") st.fill = 2;
            else if (f == "bitmap" || f == "pattern") st.fill = 3;
            else st.fill = 0;
        }
        if (Has(p, "draw:fill-image")) {
            st.fillImg = DecodeBinaryProp(p, "draw:fill-image");
            ++dbgFillImages;
            dbgFillBytes += (unsigned long)st.fillImg.size();
            // 图案瓦片的实际尺寸与平铺相位：libcdr 把 Corel 的 tile 尺寸和
            // fill transform 翻译成 svg:width/height 与 ref-point-x/y
            if (Has(p, "svg:width")) st.fillTileW = Len(p, "svg:width");
            if (Has(p, "svg:height")) st.fillTileH = Len(p, "svg:height");
            if (Has(p, "draw:fill-image-ref-point-x")) st.fillOffX = Len(p, "draw:fill-image-ref-point-x");
            if (Has(p, "draw:fill-image-ref-point-y")) st.fillOffY = Len(p, "draw:fill-image-ref-point-y");
            if (const char* tk = getenv("CDR_TILE_K")) {
                double k = atof(tk);
                if (k > 0) st.fillTileW *= k, st.fillTileH *= k;
            }
            // 有些「位图填充」libcdr 只给出 draw:fill=solid + 一张图（球体的
            // 红色渐变瓦片就是这种），按图填而不是平涂近黑色
            
        }
        if (Has(p, "draw:fill-color")) st.fillColor = ParseColor(Str(p, "draw:fill-color"));
        if (Has(p, "draw:style")) {
            std::string s = Str(p, "draw:style");
            st.radial = (s == "radial" || s == "ellipsoid");
            // Corel 的方形（square）喷色填充：中心点由 centerX/YOffset 给出，常常
            // 远在对象外面（足球的整页底色中心就在页面左缘外），整个对象落在
            // 渐变的外圈 → 看上去是一整块纯色。以前按线性渐变画，整页被拉成
            // 上绿下白。中心点离对象中心超过 2 个包围盒时按「外圈色 = stops[0]」
            // 平涂；CDR_SQUARE_OLD=1 回退，CDR_SQUARE_ALL=1 对所有方形填充平涂。
            if (s == "square") {
                double cx = Has(p, "svg:cx") ? Num(p, "svg:cx", 50.0) : 50.0;
                double cy = Has(p, "svg:cy") ? Num(p, "svg:cy", 50.0) : 50.0;
                // libcdr 给的 svg:cx/cy（0.5 + centerOffset/200）在这个版本里
                // 对不上真实中心点（足球的真实中心在页面左缘外，值却是 0.255），
                // 没法靠它判断「中心在不在对象里」。改用 libcdr 另发的原始偏移量
                // cdr:grad-cx/cy：偏移量为 0 → 中心就在对象中心，是真正的同心方形
                // 渐变（口红）；偏移量非 0 → 中心远在对象外，整个对象落在渐变外圈，
                // 看上去就是一块纯色（足球的整页底色）。
                int gcx = Has(p, "cdr:grad-cx") ? (int)Num(p, "cdr:grad-cx", 0.0) : 0;
                int gcy = Has(p, "cdr:grad-cy") ? (int)Num(p, "cdr:grad-cy", 0.0) : 0;
                st.square = !_wgetenv(L"CDR_SQUARE_OLD");
                st.squareFar = (gcx != 0 || gcy != 0) || _wgetenv(L"CDR_SQUARE_ALL") != nullptr;
                if (getenv("CDR_DEBUG_GRAD"))
                    fprintf(stderr, "[square] cx=%.3f cy=%.3f raw=(%d,%d) far=%d\n", cx, cy, gcx,
                            gcy, (int)st.squareFar);
            }
        }
        if (Has(p, "draw:angle")) st.angle = (float)Num(p, "draw:angle");

        if (const RVNGPropertyListVector* gv = p.child("svg:linearGradient")) {
            st.stops.clear();
            // svg:offset 有的文件给百分比（0..100），有的给小数（0..1）。
            // 以前一律 /100，遇到小数就全塌成 0 → 整条渐变退化成纯色
            // （展厅施工的黄色工装/警示牌就是这么糊成一片棕的）
            double maxOff = 0;
            for (unsigned long i = 0; i < gv->count(); ++i) {
                double v = Num((*gv)[i], "svg:offset", 0.0);
                if (v > maxOff) maxOff = v;
            }
            double offScale = (maxOff > 1.001) ? 0.01 : 1.0;
            for (unsigned long i = 0; i < gv->count(); ++i) {
                const RVNGPropertyList& s = (*gv)[i];
                GradStop gs;
                gs.off = (float)(Num(s, "svg:offset") * offScale);
                if (gs.off < 0) gs.off = 0;
                if (gs.off > 1) gs.off = 1;
                gs.col = ParseColor(Str(s, "svg:stop-color"));
                // svg:stop-opacity 也有两种写法：百分比 0..100 或小数 0..1。
                // libcdr 声明成 RVNG_PERCENT 却塞的是 0..1 的小数，一律 /100
                // 会让色标透明度变成 0.003 → 渐变整体近乎全透明（展厅施工的
                // 黄色工装/警示牌就是这么消失的）。
                double op = Num(s, "svg:stop-opacity", -1.0);
                if (op >= 0.0) {
                    double a = (op > 1.001) ? op / 100.0 : op;
                    if (a < 0) a = 0;
                    if (a > 1) a = 1;
                    gs.col = Color((BYTE)(255.0 * a + 0.5), gs.col.GetR(), gs.col.GetG(),
                                   gs.col.GetB());
                }
                st.stops.push_back(gs);
            }
            if (!st.stops.empty()) st.fill = 2;
        }
        // Corel 的渐变常以 draw:start-color / draw:end-color 形式给出（没有
        // svg:linearGradient 的色标表），以前只认色标表，这类渐变就被丢掉、
        // 整个图形不画（例如「灵鲨科技」的橙红圆标）。
        if (st.fill == 2 && st.stops.empty() && Has(p, "draw:start-color")) {
            Color a = ParseColor(Str(p, "draw:start-color"));
            Color b = Has(p, "draw:end-color") ? ParseColor(Str(p, "draw:end-color")) : a;
            st.stops.clear();
            GradStop s0;
            s0.off = 0;
            s0.col = a;
            GradStop s1;
            s1.off = 1;
            s1.col = b;
            st.stops.push_back(s0);
            st.stops.push_back(s1);
        }
        // 试验：libcdr 的 draw:start-color / draw:end-color 是每个对象自己的实参，
        // 而挂在 props 上的渐变定义列表可能是别处共享的（蝴蝶的身体圆帽就是这样：
        // 实参是 #cc6600→#ff9900，渐变列表却是全页那条淡渐变）。
        if (Has(p, "draw:start-color") && Has(p, "draw:end-color")) {
            st.hasAttrCol = true;
            st.attrA = ParseColor(Str(p, "draw:start-color"));
            st.attrB = ParseColor(Str(p, "draw:end-color"));
            if (getenv("CDR_STOP_FROM_ATTR")) {
                st.stops.clear();
                GradStop q0; q0.off = 0; q0.col = st.attrA;
                GradStop q1; q1.off = 1; q1.col = st.attrB;
                st.stops.push_back(q0);
                st.stops.push_back(q1);
                st.fill = 2;
            }
        }
        // 老版 CDR 的 fountain fill 里经常出现「两个色标颜色完全相同」的情况
        // （色标表没被解析出来，留下的默认黑色）。这种填充在 Corel 里其实等价于
        // 纯色填充，颜色取 draw:fill-color，照默认黑色画会把整只钟盘涂黑。
        if (st.fill == 2 && st.stops.size() >= 2) {
            bool same = true;
            for (size_t i = 1; i < st.stops.size(); ++i)
                if (st.stops[i].col.GetValue() != st.stops[0].col.GetValue()) { same = false; break; }
            if (same) {
                st.fill = 1;
                bool fBlack = st.fillColor.GetRed() == 0 && st.fillColor.GetGreen() == 0 &&
                              st.fillColor.GetBlue() == 0;
                if (fBlack && !(st.stops[0].col.GetRed() == 0 && st.stops[0].col.GetGreen() == 0 &&
                                st.stops[0].col.GetBlue() == 0))
                    st.fillColor = st.stops[0].col;
            }
        }

        if (Has(p, "draw:stroke")) {
            std::string s = Str(p, "draw:stroke");
            st.stroke = (s == "solid") ? 1 : (s == "dash") ? 2 : 0;
        }
        if (Has(p, "svg:stroke-color")) st.strokeColor = ParseColor(Str(p, "svg:stroke-color"));
        if (Has(p, "svg:stroke-width")) st.strokeW = (float)Len(p, "svg:stroke-width");
        // 有描边但没有宽度（Corel 的 hairline/「细线」）时以前按 0 处理，等于整条
        // 轮廓不画——键盘那 1816 个键帽就是这样，白底白键没有黑边，整排键糊成
        // 一块白。Corel 的细线实际按 1 个单位画，这里补一个默认宽度。
        if (st.stroke != 0 && st.strokeW <= 0 && !getenv("CDR_HAIRLINE_NO")) {
            st.strokeW = 1.0f;
            if (const char* hk = getenv("CDR_HAIRLINE_K")) st.strokeW *= (float)atof(hk);
        }
        {
            const char* k = getenv("CDR_STROKE_K");
            if (k && k[0]) st.strokeW *= (float)atof(k);
        }
        if (Has(p, "svg:stroke-linecap")) {
            std::string c = Str(p, "svg:stroke-linecap");
            st.cap = (c == "round") ? 1 : (c == "square" || c == "projecting") ? 2 : 0;
        }
        if (Has(p, "svg:stroke-linejoin")) {
            std::string j = Str(p, "svg:stroke-linejoin");
            st.join = (j == "round") ? 1 : (j == "bevel") ? 2 : 0;
        }
        if (const RVNGPropertyListVector* dv = p.child("draw:stroke-dash")) {
            st.dash.clear();
            for (unsigned long i = 0; i < dv->count(); ++i) {
                const RVNGPropertyList& d = (*dv)[i];
                int dots = (int)Num(d, "draw:dots1", 1);
                float dotLen = (float)Len(d, "draw:dots1-length", 2.0);
                if (dotLen <= 0) dotLen = std::max(1.0f, st.strokeW);
                for (int k = 0; k < dots && k < 16; ++k) st.dash.push_back(dotLen);
                float gap = (float)Len(d, "draw:distance", dotLen);
                if (gap > 0) st.dash.push_back(gap);
            }
            if (st.stroke == 0 && !st.dash.empty()) st.stroke = 2;
        }
        if (getenv("CDR_DEBUG_STROKE") && st.stroke != 0)
            fprintf(stderr, "[stroke] type=%d w=%.3f dash=%zu color=%d,%d,%d\n", st.stroke, st.strokeW,
                    st.dash.size(), (int)st.strokeColor.GetRed(), (int)st.strokeColor.GetGreen(),
                    (int)st.strokeColor.GetBlue());
        if (Has(p, "draw:opacity")) {
            double op = Num(p, "draw:opacity", 100.0);
            st.opacity = (float)(op > 1.0 ? op / 100.0 : op);
            if (getenv("CDR_OP_FORCE")) st.opacity = 1.0f;
            if (GetEnvironmentVariableW(L"CDR_DEBUG", nullptr, 0) > 0)
                fprintf(stderr, "cdr-opacity: %.4f\n", st.opacity);
        }
        // 位图填充上的「几乎全透明」是 Corel 的十连叠影（软盘.cdr 里 #0~#11 是
        // 12 张同图、尺寸递增 0.1pt、op 各 0.01）。按 1% 叠出来只有 11% 的可见度，
        // 磁盘面整体发白；Corel 实际把它们按不透明画。位图填充 + op<5% 一律按不透明。
        if (st.fill == 3 && st.opacity < 0.05f && !getenv("CDR_BMP_OP_NO")) {
            st.opacity = 1.0f;
            if (GetEnvironmentVariableW(L"CDR_DEBUG", nullptr, 0) > 0)
                fprintf(stderr, "cdr-bmpfill: opacity forced to 1\n");
        }
        // 填充透明度渐变（cdr:tr-start/end 是“透明度”，1 = 全透明）。
        // 注意这里不清零：这两个值是跟着样式（样式列表）走的，图元自己的
        // 属性里通常没有。真正生效范围由 DrawShapeFig 限成“渐变填充”，
        // 实心填充（工人黄帽/工装）一律不受影响。
        if (Has(p, "cdr:tr-start")) {
            float ts = (float)Num(p, "cdr:tr-start", 1.0);
            float te = (float)Num(p, "cdr:tr-end", ts);
            st.trA = 1.0f - ts;
            st.trB = 1.0f - te;
            if (st.trA < 0) st.trA = 0;
            if (st.trA > 1) st.trA = 1;
            if (st.trB < 0) st.trB = 0;
            if (st.trB > 1) st.trB = 1;
            st.opacity = 1.0f;
            if (getenv("CDR_OP_FORCE")) {
                st.trA = 1.0f;
                st.trB = 1.0f;
            }
        }
        if (Has(p, "svg:fill-rule")) st.evenOdd = (Str(p, "svg:fill-rule") != "nonzero");
        static int dbgPropsN = 0;
        if ((getenv("CDR_DUMP_TR") && Has(p, "cdr:tr-start")) ||
            (getenv("CDR_DUMP_ALL") && dbgPropsN < 10 && Has(p, "draw:fill"))) {
            if (getenv("CDR_DUMP_ALL")) ++dbgPropsN;
            RVNGPropertyList::Iter it(p);
            fprintf(stderr, "[props] ");
            for (; it.next();) {
                const char* k = it.key();
                const RVNGProperty* v = it();
                if (!k || !v) continue;
                if (strstr(k, "binary")) { fprintf(stderr, "%s=<bin> ", k); continue; }
                fprintf(stderr, "%s=%s ", k, v->getStr().cstr());
            }
            fprintf(stderr, "\n");
        }
        if (getenv("CDR_DUMP_PROPS2") && st.fill == 2) {
            RVNGPropertyList::Iter it(p);
            for (; it.next();)
                fprintf(stderr, "shprop: %s = %s\n", it.key(), it()->getStr().cstr());
            fprintf(stderr, "shprop: ----\n");
        }
    }

    // SVG 端点圆弧（A 指令）转折线：libcdr 的椭圆整条都是 A 指令发出来的，
    // 早先 BuildPath 只认 M/L/C/Z，圆弧全被丢掉，导致椭圆变成 0x0 的空图元
    // （标志logo.cdr 里「流星民宿」那颗橙点就是这么丢的）。
    void AppendArc(GraphicsPath& path, float x0, float y0, float rx, float ry, float rotDeg,
                   bool largeArc, bool sweepArc, float x1, float y1)
    {
        rx = fabsf(rx);
        ry = fabsf(ry);
        if (rx < 1e-4f || ry < 1e-4f) {
            path.AddLine(x0, y0, x1, y1);
            return;
        }
        const float kPi = 3.14159265f;
        float phi = rotDeg * kPi / 180.0f;
        float dx = (x0 - x1) * 0.5f, dy = (y0 - y1) * 0.5f;
        float xp = cosf(phi) * dx + sinf(phi) * dy;
        float yp = -sinf(phi) * dx + cosf(phi) * dy;
        float lambda = (xp * xp) / (rx * rx) + (yp * yp) / (ry * ry);
        if (lambda > 1.0f) {
            float s = sqrtf(lambda);
            rx *= s;
            ry *= s;
        }
        float num = rx * rx * ry * ry - rx * rx * yp * yp - ry * ry * xp * xp;
        float den = rx * rx * yp * yp + ry * ry * xp * xp;
        float coef = (den > 1e-9f ? sqrtf(num > 0 ? num / den : 0.0f) : 0.0f) *
                     ((largeArc != sweepArc) ? 1.0f : -1.0f);
        float cxp = coef * rx * yp / ry;
        float cyp = -coef * ry * xp / rx;
        float ccx = cosf(phi) * cxp - sinf(phi) * cyp + (x0 + x1) * 0.5f;
        float ccy = sinf(phi) * cxp + cosf(phi) * cyp + (y0 + y1) * 0.5f;
        float ux = (xp - cxp) / rx, uy = (yp - cyp) / ry;
        float vx = (-xp - cxp) / rx, vy = (-yp - cyp) / ry;
        float a1 = atan2f(uy, ux);
        float da = atan2f(ux * vy - uy * vx, ux * vx + uy * vy);
        if (!sweepArc && da > 0) da -= 2 * kPi;
        if (sweepArc && da < 0) da += 2 * kPi;
        int n = (int)ceilf(fabsf(da) / (kPi / 18.0f));  // 每段约 10°
        if (n < 4) n = 4;
        if (n > 360) n = 360;
        std::vector<PointF> pts;
        pts.reserve((size_t)n + 1);
        pts.push_back(PointF(x0, y0));
        for (int i = 1; i <= n; ++i) {
            float t = a1 + da * (float)i / (float)n;
            float px = cosf(phi) * (rx * cosf(t)) - sinf(phi) * (ry * sinf(t)) + ccx;
            float py = sinf(phi) * (rx * cosf(t)) + cosf(phi) * (ry * sinf(t)) + ccy;
            if (i == n) {
                px = x1;
                py = y1;
            }
            pts.push_back(PointF(px, py));
        }
        path.AddLines(pts.data(), (INT)pts.size());
    }

    bool BuildPath(const RVNGPropertyList& p, GraphicsPath& path)
    {
        const RVNGPropertyListVector* dv = p.child("svg:d");
        if (!dv) return false;
        bool any = false;
        float cx = 0, cy = 0, sx = 0, sy = 0;
        for (unsigned long i = 0; i < dv->count(); ++i) {
            const RVNGPropertyList& e = (*dv)[i];
            std::string act = Str(e, "librevenge:path-action");
            if (act.empty()) continue;
            char a = act[0];
            float x = (float)Len(e, "svg:x"), y = (float)Len(e, "svg:y");
            switch (a) {
                case 'M':
                    path.StartFigure();
                    path.AddLine(x, y, x, y);
                    cx = sx = x;
                    cy = sy = y;
                    any = true;
                    break;
                case 'L':
                    if (!any) {
                        path.StartFigure();
                        sx = cx;
                        sy = cy;
                        any = true;
                    }
                    path.AddLine(cx, cy, x, y);
                    cx = x;
                    cy = y;
                    break;
                case 'C': {
                    if (!any) {
                        path.StartFigure();
                        sx = cx;
                        sy = cy;
                        any = true;
                    }
                    float x1 = (float)Len(e, "svg:x1"), y1 = (float)Len(e, "svg:y1");
                    float x2 = (float)Len(e, "svg:x2"), y2 = (float)Len(e, "svg:y2");
                    path.AddBezier(cx, cy, x1, y1, x2, y2, x, y);
                    cx = x;
                    cy = y;
                    break;
                }
                case 'Q': {
                    if (!any) {
                        path.StartFigure();
                        sx = cx;
                        sy = cy;
                        any = true;
                    }
                    float qx = (float)Len(e, "svg:x1"), qy = (float)Len(e, "svg:y1");
                    // 二次贝塞尔转三次：c1 = p0 + 2/3(q-p0)，c2 = p2 + 2/3(q-p2)
                    float c1x = cx + 2.0f / 3.0f * (qx - cx), c1y = cy + 2.0f / 3.0f * (qy - cy);
                    float c2x = x + 2.0f / 3.0f * (qx - x), c2y = y + 2.0f / 3.0f * (qy - y);
                    path.AddBezier(cx, cy, c1x, c1y, c2x, c2y, x, y);
                    cx = x;
                    cy = y;
                    break;
                }
                case 'A': {
                    if (!any) {
                        path.StartFigure();
                        sx = cx;
                        sy = cy;
                        any = true;
                    }
                    float rx = (float)Len(e, "svg:rx"), ry = (float)Len(e, "svg:ry");
                    float rot = (float)Num(e, "librevenge:rotate");
                    bool largeArc = Num(e, "librevenge:large-arc") != 0.0;
                    bool sweepArc = Num(e, "librevenge:sweep") != 0.0;
                    AppendArc(path, cx, cy, rx, ry, rot, largeArc, sweepArc, x, y);
                    cx = x;
                    cy = y;
                    break;
                }
                case 'Z':
                    path.CloseFigure();
                    cx = sx;
                    cy = sy;
                    break;
                default:
                    break;
            }
        }
        return any;
    }

    void DrawPoly(const RVNGPropertyList& p, bool closed)
    {
        if (!active_) return;
        Style st = style_;
        ApplyStyle(p, st);
        const RVNGPropertyListVector* pv = p.child("svg:points");
        if (!pv || pv->count() < 2) return;
        std::vector<PointF> pts;
        pts.reserve(pv->count());
        for (unsigned long i = 0; i < pv->count(); ++i) {
            const RVNGPropertyList& e = (*pv)[i];
            pts.push_back(PointF((REAL)Len(e, "svg:x"), (REAL)Len(e, "svg:y")));
        }
        auto f = NewFig(Fig::Shape);
        f->path.AddPolygon(pts.data(), (INT)pts.size());
        if (!closed) st.fill = 0;
        f->st = st;
    }

    void FlushLine()
    {
        // 乱码修复按行做：libcdr 有时把「巴斯」这类双字节乱码拆成单字 run，
        // 单个 run 看不出成对关系。整行同样式时合并后统一修一次。
        if (cur_.runs.size() > 1) {
            std::wstring joined;
            bool same = true;
            for (auto& r : cur_.runs) joined += r.text;
            for (size_t i = 1; i < cur_.runs.size(); ++i) {
                const TextRun& a = cur_.runs[0];
                const TextRun& b = cur_.runs[i];
                if (a.font != b.font || a.size != b.size || a.bold != b.bold ||
                    a.italic != b.italic || a.color.GetA() != b.color.GetA() ||
                    a.color.GetR() != b.color.GetR() || a.color.GetG() != b.color.GetG() ||
                    a.color.GetB() != b.color.GetB()) { same = false; break; }
            }
            if (same) {
                std::wstring fixed = RepairGbkWideAsUtf16(RepairUtf16SwapMojibake(joined));
                if (fixed != joined) {
                    cur_.runs.resize(1);
                    cur_.runs[0].text = fixed;
                }
            }
        }
        if (!cur_.runs.empty()) lines_.push_back(cur_);
        cur_ = TextLine();
    }

    int maxDimUnused_ = 0;
    int target_ = 0;
    int pageIndex_ = -1;
    int pageCount_ = 0;
    double pageW_ = 612;
    double pageH_ = 792;
    std::vector<std::pair<double, double>> pageDims_;
    bool active_ = false;

    Style style_;
    std::vector<std::unique_ptr<Fig>> figs_;
    std::map<int, RectF> frameHints_;
    std::vector<RectF> clipStack_;
    struct Xf
    {
        bool has = false;
        float s = 1, dx = 0, dy = 0;
        int unit = -1;
    };
    std::vector<Xf> xfStack_;

    bool textActive_ = false;
    double boxX_ = 0, boxY_ = 0, boxW_ = 0, boxH_ = 0;
    float textRot_ = 0;
    float lastSize_ = 12;
    TextRun span_;
    TextLine cur_;
    std::vector<TextLine> lines_;
};

// ------------------------------------------------------------------ 解析缓存
// 同一文档的多次请求（主视图 + 每页缩略图 + 缩放重绘）共享一次解析结果：
// 解析大文件要 10 秒级（134MB 的稿子逐条记录 + 解压全部数据流），
// 而用现成图元列表重画一页只要几百毫秒甚至更少。
struct CdrParseCacheEntry
{
    std::wstring path;
    unsigned long long size = 0;
    unsigned long long mtime = 0;
    unsigned long long stamp = 0;
    unsigned long long bytes = 0;      // 图元里图片字节量的粗估（内存保护）
    std::shared_ptr<CdrPainter> painter;
};

class CdrParseCache
{
public:
    CdrParseCache() { InitializeCriticalSectionAndSpinCount(&cs_, 100); }
    ~CdrParseCache() { DeleteCriticalSection(&cs_); }

    std::shared_ptr<CdrPainter> Find(const std::wstring& path, unsigned long long size,
                                     unsigned long long mtime)
    {
        EnterCriticalSection(&cs_);
        std::shared_ptr<CdrPainter> p;
        for (auto& e : entries_)
            if (e.painter && e.path == path && e.size == size && e.mtime == mtime)
            {
                p = e.painter;
                e.stamp = ++stampGen_;
            }
        LeaveCriticalSection(&cs_);
        return p;
    }

    void Put(const std::wstring& path, unsigned long long size, unsigned long long mtime,
             unsigned long long bytes, std::shared_ptr<CdrPainter> p)
    {
        if (bytes > (unsigned long long)768 << 20) return; // 太大的文档不缓存，防内存失控
        EnterCriticalSection(&cs_);
        int victim = 0;
        for (int i = 1; i < 2; ++i)
            if (entries_[i].stamp < entries_[victim].stamp) victim = i;
        entries_[victim].path = path;
        entries_[victim].size = size;
        entries_[victim].mtime = mtime;
        entries_[victim].stamp = ++stampGen_;
        entries_[victim].bytes = bytes;
        entries_[victim].painter = std::move(p);
        LeaveCriticalSection(&cs_);
    }

private:
    CRITICAL_SECTION cs_;
    unsigned long long stampGen_ = 0;
    CdrParseCacheEntry entries_[2];
};

CdrParseCache& ParseCache()
{
    // 刻意泄漏、永不析构：缓存里持有 GDI+ 对象（Fig::GraphicsPath），
    // 若在 GdiplusShutdown 之后析构，GdipDeletePath 会拿到非法句柄
    //（实测 0xC0000005，与 PickFamily 的注释同理）。
    static CdrParseCache* cache = new CdrParseCache();
    return *cache;
}

// ------------------------------------------------------------------ 渲染
struct Metrics
{
    float lineH = 0;
    std::vector<std::unique_ptr<Font>> fonts;
    std::vector<float> widths;
};

void MeasureLine(Graphics& g, const TextLine& line, Metrics& m)
{
    // 文本按 pt 排版，但 GDI+ 的 MeasureString 会跟随世界变换，画布又整体缩放过，
    // 于是量出来的是设备像素。这里临时把变换还原成恒等，量到的才是「pt」。
    Matrix saved;
    g.GetTransform(&saved);
    g.ResetTransform();
    m.lineH = 0;
    for (auto& r : line.runs) {
        int style = (r.bold ? FontStyleBold : 0) | (r.italic ? FontStyleItalic : 0);
        m.fonts.emplace_back(new Font(PickFamily(r.font, TextIsLatin(r.text)), (REAL)r.size, style, UnitPixel));
        // 必须用 Typographic 格式量：默认 MeasureString 会在每段两端各留约 1/6 em
        // 的“字形外扩”余量，逐段拼接时这些余量变成字与字之间的空隙（表现为
        // 「1 、 N 款 头 …」这种散开的排版），累积起来还会把整行推出画面。
        StringFormat sf(StringFormat::GenericTypographic());
        sf.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces | StringFormatFlagsNoClip);
        RectF bb;
        g.MeasureString(r.text.c_str(), (INT)r.text.size(), m.fonts.back().get(), PointF(0, 0), &sf,
                        &bb);
        m.widths.push_back(bb.Width);
        m.lineH = std::max(m.lineH, r.size);
    }
    g.SetTransform(&saved);
}

// ---- 自动折行 -------------------------------------------------------
// libcdr 只按 CorelDRAW 文件里存的分段（段落）输出，软换行是排版引擎每帧重算的，
// 文件里没有记录。所以文本框宽度内的断行必须在这里补：CJK 逐字可断，拉丁文按
// 空格/连字符断，并做基本的避头尾处理。
static bool IsCJK(wchar_t c)
{
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) ||
           (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
           (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x3000 && c <= 0x303F);
}

// 避头：不能出现在行首的标点/符号
static bool CannotStartLine(wchar_t c)
{
    static const wchar_t* k = L"，。、；：！？）］｝》」』】〉·”’,.;:!?)]}%";
    return c && wcschr(k, c) != nullptr;
}

// 避尾：不能出现在行尾的标点
static bool CannotEndLine(wchar_t c)
{
    static const wchar_t* k = L"（［｛《「『【〈“‘([{";
    return c && wcschr(k, c) != nullptr;
}

struct Glyph
{
    int run = 0;
    size_t ch = 0;
    float w = 0;
    bool space = false;
};

// 把一段（一个段落）按 maxW 折成若干行；不超宽时原样返回，不做逐字测量。
static void LayoutParagraph(Graphics& g, const TextLine& line, float maxW,
                            std::vector<TextLine>& out)
{
    out.clear();
    if (line.runs.empty()) {
        out.push_back(line);
        return;
    }

    std::vector<std::unique_ptr<Font>> fonts;
    std::vector<std::vector<float>> pre;  // pre[i] = 前 i 个字的宽度
    float total = 0;
    Matrix saved;
    g.GetTransform(&saved);
    g.ResetTransform();  // 同上：量出来的必须是 pt，不能带画布缩放
    for (auto& r : line.runs) {
        int style = (r.bold ? FontStyleBold : 0) | (r.italic ? FontStyleItalic : 0);
        fonts.emplace_back(new Font(PickFamily(r.font, TextIsLatin(r.text)), (REAL)r.size, style, UnitPixel));
        int n = (int)r.text.size();
        std::vector<float> p((size_t)n + 1, 0);
        StringFormat sf(StringFormat::GenericTypographic());
        sf.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces | StringFormatFlagsNoClip);
        RectF bb;
        for (int i = 1; i <= n; ++i) {
            g.MeasureString(r.text.c_str(), i, fonts.back().get(), PointF(0, 0), &sf, &bb);
            p[(size_t)i] = bb.Width;
        }
        total += p[(size_t)n];
        pre.push_back(std::move(p));
    }
    g.SetTransform(&saved);

    // 1% + 0.5pt 容差：GDI+ 与 CorelDRAW 的字宽不可能完全一致，差一点点不该换行
    if (maxW <= 0 || total <= maxW * 1.01f + 0.5f) {
        if (dbgText)
            fprintf(stderr, "cdr-wrap: total=%.2f maxW=%.2f -> 1 line\n", total, maxW);
        out.push_back(line);
        return;
    }
    if (dbgText) fprintf(stderr, "cdr-wrap: total=%.2f maxW=%.2f -> wrap\n", total, maxW);

    std::vector<Glyph> gl;
    for (size_t ri = 0; ri < pre.size(); ++ri) {
        for (size_t ci = 0; ci + 1 < pre[ri].size(); ++ci) {
            Glyph x;
            x.run = (int)ri;
            x.ch = ci;
            x.w = pre[ri][ci + 1] - pre[ri][ci];
            x.space = line.runs[ri].text[ci] == L' ';
            gl.push_back(x);
        }
    }
    if (gl.empty()) {
        out.push_back(line);
        return;
    }

    auto chAt = [&](size_t i) -> wchar_t {
        return line.runs[(size_t)gl[i].run].text[gl[i].ch];
    };
    auto canBreakAt = [&](size_t i) -> bool {  // 在 i-1 与 i 之间断开
        if (i == 0 || i >= gl.size()) return false;
        const wchar_t a = chAt(i - 1), b = chAt(i);
        if (a == L' ' || a == L'-' || a == L'/') return true;
        if (CannotEndLine(a) || CannotStartLine(b) || b == L' ') return false;
        return IsCJK(a) || IsCJK(b);
    };

    auto emit = [&](size_t b, size_t e) {
        // 段首前导空格是 CorelDRAW 的首行缩进（文件里就是这么存的），必须保留；
        // 只有折行处才允许吃掉空格。
        if (b != 0)
            while (b < e && gl[b].space) ++b;
        while (e > b && gl[e - 1].space) --e;
        if (b >= e) return false;
        TextLine nl;
        nl.align = line.align;
        size_t k = b;
        while (k < e) {
            int ri = gl[k].run;
            size_t sb = gl[k].ch, se = sb;
            while (k < e && gl[k].run == ri) {
                se = gl[k].ch + 1;
                ++k;
            }
            TextRun nr = line.runs[(size_t)ri];
            nr.text = line.runs[(size_t)ri].text.substr(sb, se - sb);
            nl.runs.push_back(nr);
        }
        out.push_back(nl);
        return true;
    };

    size_t start = 0;
    while (start < gl.size()) {
        float acc = 0;
        size_t i = start, best = (size_t)-1;
        while (i < gl.size()) {
            float nw = acc + gl[i].w;
            if (nw > maxW && i > start) break;
            acc = nw;
            ++i;
            if (i < gl.size() && canBreakAt(i)) best = i;
        }
        size_t cut = (i >= gl.size()) ? gl.size() : (best != (size_t)-1 ? best : i);
        if (cut <= start) cut = start + 1;  // 防止死循环（单字超宽）
        if (!emit(start, cut)) break;
        start = cut;
    }
}

void DrawTextFig(Graphics& g, const Fig& f, float widthLimit)
{
    if (widthLimit <= 0) widthLimit = f.tw;
    if (dbgText) fprintf(stderr, "draw-text @ (%.2f,%.2f) %.1fx%.1f\n", f.tx, f.ty, f.tw, f.th);
    float maxSize = 0;
    for (auto& l : f.lines)
        for (auto& r : l.runs) maxSize = std::max(maxSize, r.size);
    if (maxSize <= 0) maxSize = 12.0f;

    // ---- 竖排文字 ----------------------------------------------------
    // CorelDRAW 的「竖排」在 libcdr 里表现为一个很窄很高的文本框（一行一个字），
    // 且不带任何旋转信息。按横排画就会整段冲出框外（流星民宿 / mingsu 那种）。
    // 判定：框明显竖长（高 > 1.6 倍宽）且横排估算宽度远超框宽。
    {
        float estW = 0;
        for (auto& l : f.lines)
            for (auto& r : l.runs) estW += r.size * (float)r.text.size();
        if (f.tw > 0 && f.th > f.tw * 1.3f && estW > f.tw * 1.5f) {
            std::vector<std::pair<std::wstring, const TextRun*>> chars;
            for (auto& l : f.lines)
                for (auto& r : l.runs)
                    for (size_t i = 0; i < r.text.size(); ++i) {
                        wchar_t ch = r.text[i];
                        if (ch == L' ' || ch == L'\t') continue;
                        chars.emplace_back(std::wstring(1, ch), &r);
                    }
            if (!chars.empty()) {
                // 汉字：一字一格往下排（竖直堆叠）；拉丁文：整串转 90°（Corel 的竖排
                // 拉丁文就是整行旋转，不是逐字旋转，逐字会挤成一坨）。
                bool allLatin = true;
                for (auto& c : chars)
                    if (IsCJK(c.first[0])) { allLatin = false; break; }
                if (allLatin) {
                    const TextRun& r = *chars.front().second;
                    std::wstring s;
                    for (auto& c : chars) s += c.first;
                    int st = (r.bold ? FontStyleBold : 0) | (r.italic ? FontStyleItalic : 0);
                    StringFormat sf(StringFormat::GenericTypographic());
                    sf.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces |
                                      StringFormatFlagsNoClip);
                    // 替换字体比原字体宽（Mistral → Arial），整串沿框长方向缩到框高内
                    float fs = r.size;
                    RectF bb;
                    {
                        Font f0(PickFamily(r.font), (REAL)fs, st, UnitPixel);
                        g.MeasureString(s.c_str(), (INT)s.size(), &f0, PointF(0, 0), &sf, &bb);
                        if (bb.Width > f.th && f.th > 0 && bb.Width > 0) {
                            fs = r.size * (float)(f.th / bb.Width);
                            Font f1(PickFamily(r.font), (REAL)fs, st, UnitPixel);
                            g.MeasureString(s.c_str(), (INT)s.size(), &f1, PointF(0, 0), &sf, &bb);
                        }
                    }
                    Font fn(PickFamily(r.font), (REAL)fs, st, UnitPixel);
                    SolidBrush br(r.color);
                    // Corel 的竖排拉丁文：整串顺时针转 90°，占住框 (tx,ty,tw,th)。
                    // 旋转前 (u,v) 画在 (x0 - v, y0 + u)：字身左缘 = x0 - bb.Y - bb.H，
                    // 串顶 = y0 + bb.X，反解出 x0/y0 让墨迹正好落进框里。
                    Matrix m;
                    m.Translate((REAL)(f.tx + f.tw + bb.Y), (REAL)(f.ty - bb.X));
                    m.Rotate(90.0f);
                    GraphicsState gs = g.Save();
                    g.MultiplyTransform(&m, MatrixOrderPrepend);
                    g.DrawString(s.c_str(), (INT)s.size(), &fn, PointF(0, 0), &sf, &br);
                    g.Restore(gs);
                    return;
                }
                float pitch = f.th / (float)chars.size();
                if (pitch < maxSize * 0.75f || pitch > maxSize * 1.9f) pitch = maxSize * 1.05f;
                double y = f.ty;
                for (auto& c : chars) {
                    const TextRun& r = *c.second;
                    int st = (r.bold ? FontStyleBold : 0) | (r.italic ? FontStyleItalic : 0);
                    // 字高超出格距会互相压字（缺字回退字体往往比原字更高），按格距收一点
                    float sz = std::min(r.size, pitch * 0.95f);
                    Font fn(PickFamily(r.font), (REAL)sz, st, UnitPixel);
                    StringFormat sf(StringFormat::GenericTypographic());
                    sf.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces |
                                      StringFormatFlagsNoClip);
                    RectF bb;
                    g.MeasureString(c.first.c_str(), 1, &fn, PointF(0, 0), &sf, &bb);
                    SolidBrush br(r.color);
                    double x = f.tx + (f.tw - bb.Width) * 0.5;
                    double dy = y + (pitch - bb.Height) * 0.5;
                    // 原字体（华康俪金黑一类）字宽不到 1em、字身收在文本框里；替换字体
                    // 是方头方脑的雅黑，比框宽一截会压到旁边的竖排英文（mingsu）。
                    // 宽了就在水平方向压回框宽，字高和格距不动。
                    if (bb.Width > f.tw * 1.02f && f.tw > 0) {
                        if (getenv("CDR_DEBUG_TEXT")) fprintf(stderr, "cdr-vert squeeze char=%s bbw=%.2f ftw=%.2f\n", std::string(c.first.begin(), c.first.end()).c_str(), bb.Width, f.tw);
                        float sc = (float)(f.tw / bb.Width);
                        Matrix m2;
                        m2.Translate((REAL)(f.tx + f.tw * 0.5), 0);
                        m2.Scale(sc, 1.0f);
                        m2.Translate((REAL)(-f.tx - f.tw * 0.5), 0);
                        GraphicsState gs = g.Save();
                        g.MultiplyTransform(&m2, MatrixOrderPrepend);
                        g.DrawString(c.first.c_str(), 1, &fn, PointF((REAL)x, (REAL)dy), &sf, &br);
                        g.Restore(gs);
                    } else
                    g.DrawString(c.first.c_str(), 1, &fn, PointF((REAL)x, (REAL)dy), &sf, &br);
                    y += pitch;
                }
                return;
            }
        }
    }

    // 先把每个段落都折行，拿到真实的视觉行数——文本框里存的段落数不等于排版行数，
    // 拿段落数反推行距会把 6 行文字挤成 1.2em（比 CorelDRAW 密一半）。
    std::vector<std::vector<TextLine>> paras;
    size_t visualLines = 0;
    // CorelDRAW 的「美术字」本来就是单行不折行的，libcdr 交过来的段落数就是 Corel
    // 的真实行数。系统缺字体时替换出来的字比原字宽（华文行楷 → 微软雅黑），
    // 按文本框宽度重新折行会把一行折成两行、整块文字比 Corel 低一个字高
    // （新北京新奥运的 BeiJing 2008）。框高不足 1.6em 的单行文本框不折行。
    bool noWrap = false;
    if (f.lines.size() <= 1 && !_wgetenv(L"CDR_WRAP_OLD") && f.th > 0 && maxSize > 0 &&
        f.th < maxSize * 1.6f)
        noWrap = true;
    for (auto& src : f.lines) {
        std::vector<TextLine> w;
        LayoutParagraph(g, src, noWrap ? 0.0f : widthLimit, w);
        visualLines += w.size();
        paras.push_back(std::move(w));
    }

    // 行距：CorelDRAW 的文本框高度存的是排版总高，用它反推比写死 1.2em 准。
    // 紧排（≤1.6em）直接除以行数；松排时框底还留有约半行的下沉余量，多除 0.5。
    float pitch = 0;
    if (f.th > 0 && visualLines > 0) {
        float p = f.th / (float)visualLines;
        if (p >= maxSize * 1.05f && p <= maxSize * 1.6f) pitch = p;
        else if (p >= maxSize * 0.85f && p < maxSize * 1.05f) {
            // 框高/行数 < 1.05em：这是 libcdr 用「字号×行数」估出来的框（展厅施工两行
            // 511.5pt 只给 972pt 高），不是 Corel 的真实行距。Corel 按字体自身行高排，
            // 这里用替换字体量出来的行框高兜底，免得两行字叠在一起。
            float h = 0;
            if (!paras.empty() && !paras[0].empty() && !paras[0][0].runs.empty()) {
                const TextRun& r = paras[0][0].runs[0];
                int st = (r.bold ? FontStyleBold : 0) | (r.italic ? FontStyleItalic : 0);
                Font fn(PickFamily(r.font), (REAL)r.size, st, UnitPixel);
                StringFormat sf(StringFormat::GenericTypographic());
                sf.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces | StringFormatFlagsNoClip);
                RectF bb;
                Matrix saved;
                g.GetTransform(&saved);
                g.ResetTransform();
                g.MeasureString(r.text.c_str(), (INT)r.text.size(), &fn, PointF(0, 0), &sf, &bb);
                g.SetTransform(&saved);
                h = bb.Height;
            }
            pitch = (h > maxSize) ? h : maxSize * 1.3f;
        } else {
            p = f.th / ((float)visualLines + 0.5f);
            if (p >= maxSize * 0.85f && p <= maxSize * 2.6f) pitch = p;
        }
    }
    if (pitch <= 0) pitch = maxSize * 1.2f;

    if (dbgText) {
        std::string t8;
        if (!f.lines.empty() && !f.lines[0].runs.empty()) {
            const std::wstring& ws = f.lines[0].runs[0].text;
            for (wchar_t ch : ws) t8 += (ch < 128 ? (char)ch : '?');
        }
        fprintf(stderr, "cdr-textfig: box=(%.1f,%.1f %.1fx%.1f) limit=%.1f lines=%zu pitch=%.2f "
                        "maxSize=%.1f txt=%s\n",
                f.tx, f.ty, f.tw, f.th, widthLimit, visualLines, pitch, maxSize, t8.c_str());
        for (size_t li = 0; li < f.lines.size(); ++li)
            for (size_t ri = 0; ri < f.lines[li].runs.size(); ++ri) {
                const TextRun& r = f.lines[li].runs[ri];
                std::string rs;
                for (wchar_t ch : r.text) rs += (ch < 128 ? (char)ch : '?');
                fprintf(stderr, "   line%zu run%zu n=%zu size=%.1f font=%ls txt=%s\n",
                        li, ri, r.text.size(), r.size, r.font.c_str(), rs.c_str());
                if (!r.text.empty()) {
                    Font fnt(PickFamily(r.font), (REAL)r.size, FontStyleRegular, UnitPixel);
                    StringFormat sf2(StringFormat::GenericTypographic());
                    sf2.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces);
                    RectF b1, b2;
                    g.MeasureString(r.text.c_str(), (INT)r.text.size(), &fnt, PointF(0, 0), &sf2, &b1);
                    std::wstring one(1, r.text[0]);
                    g.MeasureString(one.c_str(), 1, &fnt, PointF(0, 0), &sf2, &b2);
                    WCHAR famName[LF_FACESIZE] = {0};
                    FontFamily ff2;
                    fnt.GetFamily(&ff2);
                    ff2.GetFamilyName(famName);
                    fprintf(stderr, "   measure: fam=%ls str=%.2f ch1=%.2f (size=%.1f)\n",
                            famName, b1.Width, b2.Width, r.size);
                    RectF bb0;
                    g.MeasureString(r.text.c_str(), (INT)r.text.size(), &fnt, PointF(0, 0), &sf2, &bb0);
                    fprintf(stderr, "   measure2: x=%.2f y=%.2f w=%.2f h=%.2f\n",
                            bb0.X, bb0.Y, bb0.Width, bb0.Height);
                }
            }
    }

    double y = f.ty;
    for (auto& wrapped : paras) {
        for (auto& line : wrapped) {
            Metrics m;
            MeasureLine(g, line, m);
            if (m.fonts.empty()) {
                y += pitch;
                continue;
            }
            float totalW = 0;
            for (float w : m.widths) totalW += w;

            // 单行不折行的文本框：缺字体替换后字宽比 CorelDRAW 宽时，按文本框宽度
            // 横向压回去（和下面「字距撑满」是同一件事的两个方向），否则文字会
            // 横着溢出文本框（区徽的 HONG KONG / MACAU）。
            double hscale = 1.0;
            if (noWrap && totalW > widthLimit * 1.01f && widthLimit > 0)
                hscale = widthLimit / totalW;
            Matrix savedT;
            bool transformed = false;
            if (hscale < 0.999) {
                g.GetTransform(&savedT);
                Matrix hm;
                hm.Translate(f.tx, 0.0f);
                hm.Scale((REAL)hscale, 1.0f);
                hm.Translate(-f.tx, 0.0f);
                g.MultiplyTransform(&hm, MatrixOrderPrepend);
                transformed = true;
            }

            // 单行拉丁文的「字距」：CorelDRAW 的 LOGO 英文常用大字符间距把字撑满文本框，
            // 而 libcdr 不输出字距，按默认间距画就缩成一小坨（东山府 DONGSHANFU）。
            // 另外系统缺字体时排出来的字宽会比 CorelDRAW 窄 5~15%（华文细黑、方正
            // 兰亭黑这类），这里按文本框宽度补一点字距，宽度就能对上。
            float letterGap = 0;
            if (paras.size() == 1 && wrapped.size() == 1 && totalW > 0) {
                int glyphs = 0;
                bool hasCJK = false;
                for (auto& r : line.runs)
                    for (wchar_t ch : r.text) {
                        ++glyphs;
                        if (IsCJK(ch)) hasCJK = true;
                    }
                float em = maxSize > 0 ? maxSize : 12.0f;
                // 拉丁短标题/LOGO：字距 0.02~1.4em；短标题汉字：1.8~2.8em（CorelDRAW 的
                // 「灵 鲨 科 技」那种拉满框的排法）；两者都不碰正文段落（多行已排除）。
                if (!hasCJK && glyphs > 3 && widthLimit > totalW * 1.02f) {
                    float gap = (widthLimit - totalW) / (float)(std::max(1, glyphs - 1));
                    if (gap >= em * 0.02f && gap <= em * 1.4f) letterGap = gap;
                } else if (hasCJK && widthLimit > totalW * 1.8f) {
                    float gap = (widthLimit - totalW) / (float)(std::max(1, glyphs - 1));
                    if (gap >= em * 1.8f && gap <= em * 2.8f) letterGap = gap;
                }
            }

            double x = f.tx;
            if (line.align == 1) x = f.tx + (widthLimit - totalW) / 2;
            else if (line.align == 2) x = f.tx + widthLimit - totalW;
            if (x < f.tx) x = f.tx;

            for (size_t i = 0; i < line.runs.size(); ++i) {
                SolidBrush brush(line.runs[i].color);
                // 用 Typographic 格式按基线定位：量宽度时用的就是这个格式，
                // 画的时候也用它，段与段之间才不会有那半个字宽的空隙。
                FontFamily fam2;
                m.fonts[i]->GetFamily(&fam2);
                int st = line.runs[i].bold ? FontStyleBold : FontStyleRegular;
                INT emH = fam2.GetEmHeight(st);
                INT asc = fam2.GetCellAscent(st);
                float baseline = (float)(y + (emH > 0 ? (double)line.runs[i].size * asc / emH
                                                        : line.runs[i].size * 0.88));
                if (dbgText && y == f.ty && i == 0) {
                    WCHAR fn[LF_FACESIZE] = {0};
                    fam2.GetFamilyName(fn);
                    fprintf(stderr, "cdr-baseline: fam=%ls size=%.1f em=%d asc=%d "
                                    "y=%.2f pitch=%.2f base=%.2f\n",
                            fn, line.runs[i].size, (int)emH, (int)asc, y, pitch, baseline);
                }
                StringFormat tf(StringFormat::GenericTypographic());
                tf.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces | StringFormatFlagsNoClip);
                // 注意：GDI+ 的 DrawString 把传入的点当作「行框左上角」，不是基线。
                // 之前在这里额外加了 ascent 当基线，等于把字整体压低约一个字高，
                // 整段文字比 CorelDRAW 低 7~9px。直接用行框顶部对齐才和 Corel 一致。
                if (letterGap > 0) {
                    // 逐字画：本段宽度已经按整串量过，这里按单字宽度累加再加字距
                    double cx = x;
                    for (size_t k = 0; k < line.runs[i].text.size(); ++k) {
                        std::wstring one(1, line.runs[i].text[k]);
                        RectF cb;
                        g.MeasureString(one.c_str(), 1, m.fonts[i].get(), PointF(0, 0), &tf, &cb);
                        g.DrawString(one.c_str(), 1, m.fonts[i].get(), PointF((REAL)cx, (REAL)y),
                                     &tf, &brush);
                        cx += cb.Width + letterGap;
                    }
                    x = cx - letterGap;
                } else {
                    g.DrawString(line.runs[i].text.c_str(), (INT)line.runs[i].text.size(),
                                 m.fonts[i].get(), PointF((REAL)x, (REAL)y), &tf, &brush);
                    x += m.widths[i];
                }
            }
            if (transformed) g.SetTransform(&savedT);
            y += pitch;
        }
    }
}

void DrawShapeFig(Graphics& g, Fig& f)
{
    const Style& st = f.st;
    f.path.SetFillMode(st.evenOdd ? FillModeAlternate : FillModeWinding);
    // 透明度渐变：沿填充轴从 trA 线性走到 trB（展厅施工的地面椭圆就是这样
    // 一端亮黄、另一端淡出，用统一 alpha 画会变成一块死黄）。只对椭圆启用，
    // 其它图元的同类属性是 Corel 的“图元组样式”，照搬会整体洗淡。
    // 只对“渐变填充”且形状很扁的图元启用透明度渐变：Corel 里 fountain fill
    // 的透明度沿渐变轴淡出（展厅施工的地面椭圆 2666x509，宽高比 5.2）。
    // 工人、警示牌也是渐变填充，但形状紧凑，不能一起洗淡。
    RectF shapeBB;
    bool flatish = false;
    if (f.path.GetBounds(&shapeBB) == Ok && shapeBB.Height > 0)
        flatish = (shapeBB.Width / shapeBB.Height >= 3.0f);
    bool ramp = (st.trA != st.trB) && st.fill == 2 && st.stops.size() >= 2 &&
                (f.prim == 2 || flatish);
    if (getenv("CDR_DEBUG_CLIP") && (st.trA != st.trB)) {
        RectF b;
        f.path.GetBounds(&b);
        fprintf(stderr, "ramp prim=%d trA=%.3f trB=%.3f bbox=(%.0f,%.0f %.0fx%.0f) fill=%d stops=%d\n",
                f.prim, st.trA, st.trB, b.X, b.Y, b.Width, b.Height, st.fill, (int)st.stops.size());
    }
    auto rampAlpha = [&](float p) -> float {
        if (!ramp) return st.opacity;
        if (p < 0) p = 0;
        if (p > 1) p = 1;
        return st.trA + (st.trB - st.trA) * p;
    };

    // 小尺寸曲线 + 小瓦片才算「球体的红色渐变瓦片」这类伪 solid 位图填充
    bool upgradeImg = g_fillImgFill && st.fill == 1 && !st.fillImg.empty() &&
                      f.path.GetPointCount() >= 15 && shapeBB.Width <= 60 && shapeBB.Height <= 60;
    if (st.fill == 1 && !upgradeImg) {
        Color c = st.fillColor;
        float a = ramp ? rampAlpha(0.5f) : st.opacity;
        // 大块实色描边矩形被 libcdr 标成极低透明度（如名片底色 15%），
        // Corel 实际按不透明实色显示。
        if (st.fill == 1 && st.stroke != 0 && a <= 0.25f &&
            shapeBB.Width * shapeBB.Height > 5000)
            a = 1.0f;
        if (a < 1.0f)
            c = Color((BYTE)(c.GetAlpha() * a + 0.5f), c.GetRed(), c.GetGreen(), c.GetBlue());
        SolidBrush brush(c);
        g.FillPath(&brush, &f.path);
    } else if (st.fill == 2 && st.stops.size() >= 2) {
        std::vector<Color> blendCols;

        // 混合中间步：文件里每一步都是同一条渐变，Corel 实际在运行时按色相环绕插值出
        // 每步的颜色（蝴蝶.cdr 的彩虹翅膀）。这里保留这条渐变本身（步内仍是从 A 到 B 的
        // 过渡），只把整条渐变的色相按「步序号 / 链长」旋转 —— Corel 的彩虹模式是
        // 每步转 -360/n 度，n 步走完 (n-1)/n 圈。
        if (f.blendIdx >= 0 && f.blendChain > 1 && f.blendHue != 0.0 &&
            !getenv("CDR_BLEND_HUE_OFF")) {
            for (auto s : st.stops) {
                double r = s.col.GetRed() / 255.0, gg = s.col.GetGreen() / 255.0,
                       bb = s.col.GetBlue() / 255.0;
                double mx = std::max(r, std::max(gg, bb)), mn = std::min(r, std::min(gg, bb));
                double d = mx - mn;
                double h = 0.0;
                if (d > 1e-6) {
                    if (mx == r) h = 60.0 * fmod((gg - bb) / d, 6.0);
                    else if (mx == gg) h = 60.0 * ((bb - r) / d + 2.0);
                    else h = 60.0 * ((r - gg) / d + 4.0);
                    if (h < 0) h += 360.0;
                }
                double l = (mx + mn) * 0.5, sat = d <= 1e-6 ? 0.0 : d / (1.0 - fabs(2.0 * l - 1.0) + 1e-9);
                // 混合步的颜色是 Corel 在色相环里插值出来的，饱和度/明度会被拉到同一档；
                // 直接沿用源渐变的淡色会让整只蝴蝶发灰（实测 36.4 -> 35.4）。
                {
                    double a = 0.42, b = 0.73;
                    if (const char* ps = getenv("CDR_BLEND_SAT")) sscanf(ps, "%lf,%lf", &a, &b);
                    sat = a;
                    l = b;
                }
                h = fmod(h + f.blendHue + 720.0, 360.0);
                double cc = (1.0 - fabs(2.0 * l - 1.0)) * sat;
                double hp = h / 60.0, x = cc * (1.0 - fabs(fmod(hp, 2.0) - 1.0));
                double rr = 0, g2 = 0, b2 = 0;
                if (hp < 1) { rr = cc; g2 = x; } else if (hp < 2) { rr = x; g2 = cc; }
                else if (hp < 3) { g2 = cc; b2 = x; } else if (hp < 4) { g2 = x; b2 = cc; }
                else if (hp < 5) { rr = x; b2 = cc; } else { rr = cc; b2 = x; }
                double m = l - cc * 0.5;
                blendCols.push_back(Color(getenv("CDR_BLEND_OPAQUE") ? 255 : s.col.GetAlpha(), (BYTE)((rr + m) * 255 + 0.5),
                                         (BYTE)((g2 + m) * 255 + 0.5), (BYTE)((b2 + m) * 255 + 0.5)));
            }
        }
        // 不在混合链上的图元：颜色用对象实参，不用那条共用渐变列表
        // （蝴蝶身体的上下圆帽：实参 #cc6600→#ff9900，列表却是全页淡渐变）。
        if (!getenv("CDR_ATTR_OFF") && blendCols.empty() && st.hasAttrCol &&
            st.stops.size() == 2) {
            blendCols.push_back(st.attrA);
            blendCols.push_back(st.attrB);
        }
        // 试验：形状自带的实色和它拿到的渐变色标差得远，说明这条渐变不是它自己的
        // （blend 生成的步共用一条渐变），用实色兜底。
        if (getenv("CDR_STOP_FROM_COL") && st.stops.size() >= 2 && blendCols.empty()) {
            auto s0 = st.stops[0];
            auto fc = st.fillColor;
            int d = abs((int)fc.GetRed() - (int)s0.col.GetRed()) +
                    abs((int)fc.GetGreen() - (int)s0.col.GetGreen()) +
                    abs((int)fc.GetBlue() - (int)s0.col.GetBlue());
            if (d > 120) for (size_t k = 0; k < st.stops.size(); ++k) blendCols.push_back(fc);
        }
        RectF bb;
        if (f.path.GetBounds(&bb) == Ok && bb.Width > 0 && bb.Height > 0) {
            std::vector<Color> cols;
            std::vector<REAL> pos;
            for (size_t si2 = 0; si2 < st.stops.size(); ++si2) {
                const auto& s = st.stops[si2];
                Color col = (!blendCols.empty() && blendCols.size() == st.stops.size()) ? blendCols[si2] : s.col;
                float p = (s.off < 0) ? 0 : (s.off > 1 ? 1 : s.off);
                float a = ramp ? rampAlpha(p) : st.opacity;
                if (a < 1.0f)
                    col = Color((BYTE)(col.GetAlpha() * a + 0.5f),
                                col.GetRed(), col.GetGreen(), col.GetBlue());
                cols.push_back(col);
                pos.push_back((REAL)p);
            }
            for (size_t i = 1; i < pos.size(); ++i)
                if (pos[i] < pos[i - 1]) pos[i] = pos[i - 1];
            if (pos.front() > 0) {
                pos.insert(pos.begin(), 0);
                cols.insert(cols.begin(), cols.front());
            }
            if (pos.back() < 1) {
                pos.push_back(1);
                cols.push_back(cols.back());
            }
            if (st.square) {
                if (st.squareFar) {
                    // 方形喷色填充的中心点远在对象外面，对象整体落在渐变外圈，
                    // 看上去就是一块纯色（取外圈色 stops[0]）。
                    Color solid = st.stops.front().col;
                    float a = ramp ? rampAlpha(0.0f) : st.opacity;
                    if (a < 1.0f)
                        solid = Color((BYTE)(255 * a + 0.5f), solid.GetRed(), solid.GetGreen(),
                                      solid.GetBlue());
                    SolidBrush sb(solid);
                    g.FillPath(&sb, &f.path);
                    return;
                }
                // 中心在对象内的同心方形渐变：用正方形路径的 PathGradientBrush，
                // GDI+ 会沿路径边界向中心做等距收缩，正好是 Corel 的 square 喷色。
                float hx = bb.Width * 0.5f, hy = bb.Height * 0.5f;
                float ccx = bb.X + hx, ccy = bb.Y + hy;
                float rr = std::max(hx, hy);
                GraphicsPath sq;
                sq.AddRectangle(RectF(ccx - rr, ccy - rr, rr * 2, rr * 2));
                if (_wgetenv(L"CDR_SQUARE_ROT")) {
                    Matrix m;
                    m.RotateAt(st.angle, PointF(ccx, ccy));
                    sq.Transform(&m);
                }
                PathGradientBrush pgb(&sq);
                pgb.SetInterpolationColors(cols.data(), pos.data(), (INT)cols.size());
                g.FillPath(&pgb, &f.path);
                return;
            }
            if (st.radial) {
                GraphicsPath circle;
                float r = std::max(bb.Width, bb.Height) * 0.5f;
                circle.AddEllipse(bb.X + bb.Width / 2 - r, bb.Y + bb.Height / 2 - r, r * 2, r * 2);
                PathGradientBrush pgb(&circle);
                pgb.SetCenterColor(cols.front());
                INT n = (INT)cols.size() - 1;
                std::vector<Color> surround((size_t)std::max(1, (int)n), cols.back());
                pgb.SetSurroundColors(surround.data(), &n);
                g.FillPath(&pgb, &f.path);
            } else {
                // GDI+ 的 LinearGradientBrush 角度参数是「度」，不是弧度。
                // 以前按弧度传（179° 变成 3.12°），所有渐变都退化成近水平方向
                // （荷花.cdr 的蓝底天幕本该自上而下，画出来成了左右向）。
                // 另外 CDR 的角度基准与 GDI+ 差 90°：Corel 里 0° 指向正上，
                // GDI+ 里 0° 指向正右，所以要取 90 - angle（CDR_ANG_OLD=1 可回退）。
                float ang;
                if (_wgetenv(L"CDR_ANG_OLD")) {
                    ang = st.angle;
                } else {
                    double a2 = 90.0 - st.angle;
                    while (a2 < 0) a2 += 360.0;
                    while (a2 >= 360.0) a2 -= 360.0;
                    ang = (float)a2;
                }
                LinearGradientBrush lgb(bb, cols.front(), cols.back(), ang, TRUE);
                lgb.SetInterpolationColors(cols.data(), pos.data(), (INT)cols.size());
                g.FillPath(&lgb, &f.path);
            }
        }
    } else if (!st.fillImg.empty() && (st.fill == 3 || upgradeImg)) {
        if (getenv("CDR_TILE_DBG"))
            fprintf(stderr, "[fill3] bytes=%zu fill=%d up=%d\n", st.fillImg.size(), st.fill, (int)upgradeImg);
        // 位图填充。libcdr 有时只给 draw:fill=solid + 一张图（球体的红色渐变
        // 瓦片就是这样），也有只给位图不给 fill 类型的，凡是有图就按图填。
        // CDR_FILLIMG_DUMP=<目录> 时把原始字节落盘，便于查为什么解不出来
        if (const wchar_t* dd = _wgetenv(L"CDR_FILLIMG_DUMP")) {
            static int dumpN = 0;
            wchar_t dp[MAX_PATH];
            swprintf_s(dp, MAX_PATH, L"%s\\fill_%03d_%zu.bin", dd, dumpN++, st.fillImg.size());
            FILE* df = _wfopen(dp, L"wb");
            if (df) {
                fwrite(st.fillImg.data(), 1, st.fillImg.size(), df);
                fclose(df);
            }
        }
        Bitmap* bmp = DecodeCdrImage(st.fillImg);
        double tileW = 0, tileH = 0;
        if (!bmp) bmp = SvgFillToBitmap(st.fillImg, &tileW, &tileH);
        if (getenv("CDR_DEBUG_FILLIMG"))
            fprintf(stderr, "[fillimg] fill=%d bmp=%dx%d svgTile=%.2f,%.2f stTile=%.2f,%.2f off=%.3f,%.3f\n",
                    st.fill, bmp ? (int)bmp->GetWidth() : -1, bmp ? (int)bmp->GetHeight() : -1, tileW, tileH,
                    st.fillTileW, st.fillTileH, st.fillOffX, st.fillOffY);
        if (bmp) {
            RectF bb;
            if (f.path.GetBounds(&bb) == Ok && bb.Width > 0 && bb.Height > 0) {
                ImageAttributes ia;
                if (st.opacity < 1.0f) {
                    ColorMatrix cm = {{
                        {1, 0, 0, 0, 0}, {0, 1, 0, 0, 0}, {0, 0, 1, 0, 0},
                        {0, 0, 0, st.opacity, 0}, {0, 0, 0, 0, 1}}};
                    ia.SetColorMatrix(&cm);
                }
                // TextureBrush + FillPath 不接受 ImageAttributes，平铺分支必须先把
                // 瓦片位图的 alpha 乘上不透明度，否则半透明的位图填充会被画成实心
                // （户型图(简) 的地板/格纹：Corel 的 /ca .3/.5/.38 全被无视）。
                Bitmap* tileBmp = bmp;
                Bitmap* alphaTile = nullptr;
                if (st.opacity < 0.999f && st.opacity > 0.0f) {
                    alphaTile = new Bitmap(bmp->GetWidth(), bmp->GetHeight(), PixelFormat32bppARGB);
                    Graphics ag(alphaTile);
                    ag.SetCompositingMode(CompositingModeSourceCopy);
                    ImageAttributes aia;
                    ColorMatrix acm = {{
                        {1, 0, 0, 0, 0}, {0, 1, 0, 0, 0}, {0, 0, 1, 0, 0},
                        {0, 0, 0, st.opacity, 0}, {0, 0, 0, 0, 1}}};
                    aia.SetColorMatrix(&acm);
                    ag.DrawImage(bmp, RectF(0, 0, (REAL)bmp->GetWidth(), (REAL)bmp->GetHeight()),
                                 0, 0, (INT)bmp->GetWidth(), (INT)bmp->GetHeight(), UnitPixel, &aia);
                    tileBmp = alphaTile;
                }
                // Save/Restore 而不是 ResetClip：外层可能还有 PowerClip 裁剪
                GraphicsState gs = g.Save();
                g.SetClip(&f.path);
                if (st.fillTileW > 0 && st.fillTileH > 0) {
                    // libcdr 给了瓦片的实际尺寸和相位，按它平铺；缺了就退回 viewBox 尺寸
                    double ox = st.fillOffX, oy = st.fillOffY;
                    if (getenv("CDR_TILE_DBG"))
                        fprintf(stderr, "[tile] tile=%.2fx%.2f off=(%.3f,%.3f) bbox=(%.1f,%.1f)\n",
                                st.fillTileW, st.fillTileH, ox, oy, bb.X, bb.Y);
                    if (const char* px = getenv("CDR_TILE_PHX")) ox = atof(px);
                    if (const char* py = getenv("CDR_TILE_PHY")) oy = atof(py);
                    TextureBrush tb(tileBmp, WrapModeTile);
                    Matrix m((REAL)(st.fillTileW / (double)tileBmp->GetWidth()), 0, 0,
                             (REAL)(st.fillTileH / (double)tileBmp->GetHeight()),
                             (REAL)(-ox * st.fillTileW), (REAL)(-oy * st.fillTileH));
                    tb.SetTransform(&m);
                    g.FillPath(&tb, &f.path);
                } else if (tileW > 0 && tileH > 0) {
                    // 矢量图案填充：按 viewBox 尺寸当瓷砖平铺，原点对齐到形状外框
                    TextureBrush tb(tileBmp, WrapModeTile);
                    Matrix m((REAL)(tileW / (double)tileBmp->GetWidth()), 0, 0,
                             (REAL)(tileH / (double)tileBmp->GetHeight()), 0, 0);
                    tb.SetTransform(&m);
                    g.FillPath(&tb, &f.path);
                } else {
                    g.DrawImage(tileBmp, bb, 0, 0, (REAL)tileBmp->GetWidth(), (REAL)tileBmp->GetHeight(),
                                UnitPixel, &ia);
                }
                g.Restore(gs);
                if (alphaTile) delete alphaTile;
            }
            delete bmp;
        }
    }

    if (st.stroke != 0 && st.strokeW > 0) {        Color sc = st.strokeColor;
        if (st.opacity < 1.0f)
            sc = Color((BYTE)(sc.GetAlpha() * st.opacity + 0.5f), sc.GetRed(), sc.GetGreen(), sc.GetBlue());
        Pen pen(sc, st.strokeW);
        pen.SetLineCap(st.cap == 1 ? LineCapRound : st.cap == 2 ? LineCapSquare : LineCapFlat,
                       LineCapFlat, DashCapFlat);
        pen.SetLineJoin(st.join == 1 ? LineJoinRound : st.join == 2 ? LineJoinBevel : LineJoinMiter);
        if (st.dash.size() >= 2) {
            std::vector<float> dash = st.dash;
            for (auto& d : dash)
                if (d <= 0) d = 1;
            pen.SetDashPattern(dash.data(), (INT)dash.size());
        }
        g.DrawPath(&pen, &f.path);
    }
}

// 老版 CDR 里有些「位图」其实是 Corel 生成的占位图/遮罩，解出来是一整片近乎全黑
// （实测像素最大亮度只有 27）。照原样画就是一个黑方块盖在画面上，宁可空着。
static bool IsPlaceholderBlack(Bitmap* img)
{
    if (!img) return false;
    INT w = (INT)img->GetWidth(), h = (INT)img->GetHeight();
    if (w <= 0 || h <= 0) return false;
    int stepX = std::max(1, w / 24), stepY = std::max(1, h / 24);
    BYTE maxV = 0;
    int opaque = 0;
    for (INT y = 0; y < h; y += stepY) {
        for (INT x = 0; x < w; x += stepX) {
            Color c;
            if (img->GetPixel(x, y, &c) != Ok) continue;
            if (c.GetA() >= 8) ++opaque;
            BYTE v = (BYTE)std::max(c.GetR(), std::max(c.GetG(), c.GetB()));
            if (v > maxV) maxV = v;
        }
    }
    return opaque > 0 && maxV < 40;
}

// 同样的道理，还有一整片几乎纯白的「位图」：Corel 用它当照片框的底/遮罩
// （中秋赏月的月亮图组里那张 2440×2440 就是全白），照原样画会把整页刷白。
static double gCdrPageArea = 0.0;   // 当前页面可视区域面积（pt²），落框/占位图判定用

static bool IsPlaceholderWhite(Bitmap* img, float figW, float figH, int unit)
{
    if (!img) return false;
    if (getenv("CDR_WHITE_NO")) return false;
    if (unit < 0x40000000) return false;
    // 只对大块「整片白」下手：这类占位图是 Corel 给照片框铺的底（中秋赏月
    // 那张 774×774 盖满整页）。小块的白图很可能是真实内容（拼图的白底块、
    // 白边），过滤掉反而会把下面的东西露出来。
    if (gCdrPageArea > 0.0 && (double)figW * figH < gCdrPageArea * 0.30) return false;
    // 只处理「孤立内容段」（合成段号 >= 0x40000000）。拼图那种真实 PowerClip
    // 里的白色底版是画面的一部分，过滤掉反而露出下面的东西、分数变差。
    INT w = (INT)img->GetWidth(), h = (INT)img->GetHeight();
    if (w <= 0 || h <= 0) return false;
    int stepX = std::max(1, w / 24), stepY = std::max(1, h / 24);
    BYTE minV = 255;
    int opaque = 0;
    for (INT y = 0; y < h; y += stepY) {
        for (INT x = 0; x < w; x += stepX) {
            Color c;
            if (img->GetPixel(x, y, &c) != Ok) continue;
            if (c.GetA() >= 8) ++opaque;
            BYTE v = (BYTE)std::min(c.GetR(), std::min(c.GetG(), c.GetB()));
            if (v < minV) minV = v;
        }
    }
    return opaque > 0 && minV > 246;
}

static std::set<const Fig*> g_reflFadeFigs;   // 需要补"倒影淡出"的图片图元（每页重算）
static std::set<const Fig*> g_textBackdrop;  // 文字底下的纹理位图，不画
static bool g_reflOn = false;

// 倒影淡出：Corel 把物体上下翻转的位图放正下方，再压一条自上而下的透明渐变。
// 位图不带 alpha（32bpp 第 4 字节恒为 0），淡出只存在于对象效果里，libcdr 取不到，
// 我们就会把倒影画成实心的一幅。这里按几何关系认出这些倒影，用白色渐变盖上去近似。
// bb = 位图本身的矩形（渐变按它算），vis = 实际可见区域（只在这块里作画）。
static void ApplyReflFade(Graphics& g, const Fig& f, const RectF& bb, const RectF& vis)
{
    if (!g_reflOn || !g_reflFadeFigs.count(&f)) return;
    if (bb.Width <= 0 || bb.Height <= 0 || vis.Width <= 0 || vis.Height <= 0) return;
    float k = 0.45f;
    if (const char* rk = getenv("CDR_REFL_K")) k = (float)atof(rk);
    float e = 0.80f;   // 淡出到全白的高度比例
    if (const char* re = getenv("CDR_REFL_END")) e = (float)atof(re);
    e = std::min(0.95f, std::max(0.05f, e));
    // 注意 GDI+ 的 Color 构造是 (a, r, g, b)，写成 (255,255,255,0) 会得到不透明的黄色
    Color cols[5] = {Color(0, 255, 255, 255), Color((BYTE)(int)std::min(255.0f, 70 * k), 255, 255, 255),
                     Color((BYTE)(int)std::min(255.0f, 200 * k), 255, 255, 255), Color(255, 255, 255, 255),
                     Color(255, 255, 255, 255)};
    // GDI+ 要求插值色标从 0.0 排到 1.0，末位必须 1.0；之前末位写成 e 会让
    // SetInterpolationColors 直接失败、退回"透明→实白"的两点线性，参数全失效。
    REAL pos[5] = {0.0f, 0.5f * e, 0.85f * e, e, 1.0f};
    LinearGradientBrush lgb(bb, cols[0], cols[4], 90.0f, TRUE);
    lgb.SetInterpolationColors(cols, pos, 5);
    g.FillRectangle(&lgb, vis);
}

void DrawImageFig(Graphics& g, const Fig& f)
{
    Bitmap* img = DecodeCdrImage(f.img);
    if (getenv("CDR_DEBUG_IMFIG"))
        fprintf(stderr, "[imfig] bytes=%zu dec=%dx%d rect=%.1f,%.1f %.1fx%.1f unit=%d\n", f.img.size(),
                img ? (int)img->GetWidth() : -1, img ? (int)img->GetHeight() : -1, f.ix, f.iy, f.iw, f.ih,
                f.unit);
    if (!img) return;
    if (IsPlaceholderBlack(img) || IsPlaceholderWhite(img, f.iw, f.ih, f.unit)) {
        delete img;
        return;
    }
    if (g_textBackdrop.count(&f)) { delete img; return; }

    if (f.rotate != 0 || f.mirrorX || f.mirrorY) {
        float cx = f.ix + f.iw / 2.0f;
        float cy = f.iy + f.ih / 2.0f;
        Matrix m;
        m.Translate(cx, cy);
        if (f.mirrorX) m.Scale(-1.0f, 1.0f);
        if (f.mirrorY) m.Scale(1.0f, -1.0f);
        if (f.rotate != 0) m.Rotate(f.rotate);
        m.Translate(-cx, -cy);
        g.MultiplyTransform(&m, MatrixOrderPrepend);
    }
    g.DrawImage(img, RectF(f.ix, f.iy, f.iw, f.ih));
    delete img;
    ApplyReflFade(g, f, RectF(f.ix, f.iy, f.iw, f.ih), RectF(f.ix, f.iy, f.iw, f.ih));
}

// PowerClip 内的图片：libcdr 只给出图片的原始尺寸和左上角，容器框往往比它小得多。
// CorelDRAW 的显示是「按容器框铺满（cover）再居中裁切」——直接按原始尺寸画，就会
// 只在框里露出一块左上角，看着像没嵌进框。这里按 cover 规则把图片缩放并居中。
static RectF CoverIntoClip(float ix, float iy, float iw, float ih, const RectF& clip)
{
    RectF d(ix, iy, iw, ih);
    if (iw <= 0 || ih <= 0 || clip.Width <= 0 || clip.Height <= 0) return d;
    float s = std::max(clip.Width / iw, clip.Height / ih);
    d.Width = iw * s;
    d.Height = ih * s;
    d.X = clip.X + (clip.Width - d.Width) / 2.0f;
    d.Y = clip.Y + (clip.Height - d.Height) / 2.0f;
    return d;
}

// 按指定的目标矩形画图片（PowerClip 用 cover 后的矩形）
void DrawImageFigAt(Graphics& g, const Fig& f, const RectF& dest)
{
    Bitmap* img = DecodeCdrImage(f.img);
    if (!img) return;
    if (IsPlaceholderBlack(img)) {
        delete img;
        return;
    }
    if (f.rotate != 0 || f.mirrorX || f.mirrorY) {
        float cx = dest.X + dest.Width / 2.0f;
        float cy = dest.Y + dest.Height / 2.0f;
        Matrix m;
        m.Translate(cx, cy);
        if (f.mirrorX) m.Scale(-1.0f, 1.0f);
        if (f.mirrorY) m.Scale(1.0f, -1.0f);
        if (f.rotate != 0) m.Rotate(f.rotate);
        m.Translate(-cx, -cy);
        g.MultiplyTransform(&m, MatrixOrderPrepend);
    }
    g.DrawImage(img, dest);
    delete img;
}

// PowerClip 里的图片：按容器框 cover 之后，手工把超出的部分裁掉——直接依赖
// Graphics::SetClip 在这类文件上会被后面的变换带偏（照片糊出框、压到正文上），
// 所以这里只画「框与目标矩形的交集」，源图按比例取对应那一块。
void DrawImageCoverClipped(Graphics& g, const Fig& f, const RectF& clip)
{
    RectF dest = CoverIntoClip(f.ix, f.iy, f.iw, f.ih, clip);
    RectF vis(0, 0, 0, 0);
    // GDI+ 的 Intersect 在不相交时不会改动输出矩形，所以必须初始化并看返回值
    if (!RectF::Intersect(vis, dest, clip))
        return;
    if (vis.Width <= 0 || vis.Height <= 0 || dest.Width <= 0 || dest.Height <= 0)
        return;
    Bitmap* img = DecodeCdrImage(f.img);
    if (!img) return;
    if (IsPlaceholderBlack(img) || IsPlaceholderWhite(img, f.iw, f.ih, f.unit)) { delete img; return; }
    if (g_textBackdrop.count(&f)) { delete img; return; }
    const REAL iw = (REAL)img->GetWidth();
    const REAL ih = (REAL)img->GetHeight();
    if (iw <= 0 || ih <= 0) { delete img; return; }
    const REAL sx = (vis.X - dest.X) / dest.Width * iw;
    const REAL sy = (vis.Y - dest.Y) / dest.Height * ih;
    const REAL sw = vis.Width / dest.Width * iw;
    const REAL sh = vis.Height / dest.Height * ih;
    if (getenv("CDR_DEBUG_CLIP"))
        fprintf(stderr,
                "imgclip dest=(%.1f,%.1f %.1fx%.1f) clip=(%.1f,%.1f %.1fx%.1f) "
                "vis=(%.1f,%.1f %.1fx%.1f)\n",
                dest.X, dest.Y, dest.Width, dest.Height, clip.X, clip.Y, clip.Width, clip.Height,
                vis.X, vis.Y, vis.Width, vis.Height);
    g.DrawImage(img, vis, sx, sy, sw, sh, UnitPixel);
    delete img;
    ApplyReflFade(g, f, RectF(f.ix, f.iy, f.iw, f.ih), vis);
}

// 已经是目标矩形（内容已按容器框缩放/平移）的图片，再裁到容器框范围内
void DrawImageClippedAt(Graphics& g, const Fig& f, const RectF& dest, const RectF& clip)
{
    if (dest.Width <= 0 || dest.Height <= 0) return;
    RectF vis(0, 0, 0, 0);
    if (!RectF::Intersect(vis, dest, clip)) return;
    if (vis.Width <= 0 || vis.Height <= 0) return;
    Bitmap* img = DecodeCdrImage(f.img);
    if (!img) return;
    if (IsPlaceholderBlack(img) || IsPlaceholderWhite(img, f.iw, f.ih, f.unit)) { delete img; return; }
    if (g_textBackdrop.count(&f)) { delete img; return; }
    const REAL iw = (REAL)img->GetWidth();
    const REAL ih = (REAL)img->GetHeight();
    if (iw <= 0 || ih <= 0) { delete img; return; }
    const REAL sx = (vis.X - dest.X) / dest.Width * iw;
    const REAL sy = (vis.Y - dest.Y) / dest.Height * ih;
    const REAL sw = vis.Width / dest.Width * iw;
    const REAL sh = vis.Height / dest.Height * ih;
    g.DrawImage(img, vis, sx, sy, sw, sh, UnitPixel);
    delete img;
}

bool ReadAll(const std::wstring& path, std::vector<unsigned char>& out)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    // 超大的印刷稿（几百 MB 展板）不做矢量解析，调用方回退到内嵌缩略图
    if (n <= 8 || n > (long long)384 * 1024 * 1024) {
        fclose(f);
        return false;
    }
    out.resize((size_t)n);
    size_t rd = fread(out.data(), 1, out.size(), f);
    fclose(f);
    return rd == out.size();
}

// 解析（或从缓存取）一份 CDR；主视图 / 页码缩略图 / 调试导出共用
bool LoadCdrPainter(const std::wstring& path, std::shared_ptr<CdrPainter>& out)
{
    unsigned long long fsize = 0, fmtime = 0;
    {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
            fsize = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
            fmtime = ((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) |
                     fa.ftLastWriteTime.dwLowDateTime;
        }
    }
    out = ParseCache().Find(path, fsize, fmtime);
    if (out) return true;

    std::vector<unsigned char> bytes;
    if (!ReadAll(path, bytes)) return false;

    RVNGStringStream stream(bytes.data(), (unsigned)bytes.size());
    if (!libcdr::CDRDocument::isSupported(&stream)) return false;
    stream.seek(0, RVNG_SEEK_SET);

    out = std::make_shared<CdrPainter>();
    dbgText = GetEnvironmentVariableW(L"CDR_DEBUG_TEXT", nullptr, 0) > 0;
    if (!libcdr::CDRDocument::parse(&stream, out.get())) return false;

    // 解析时 Bitmaps.dat 已经解压过一次，拿过来给蒙版扫描复用，避免再次解压 300MB
    {
        std::vector<unsigned char> bitmaps;
        libcdr::CDRDocument::takeLastBitmapsData(bitmaps);
        if (!bitmaps.empty()) {
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
                g_maskCache.path = path;
                g_maskCache.fsize = fa.nFileSizeLow;
                g_maskCache.mtime = ((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
            }
            g_maskCache.bits.swap(bitmaps);
            g_maskCache.masks.clear();
        }
    }

    unsigned long long imgBytes = 0;
    for (auto& f : out->figs()) {
        imgBytes += f->img.size();
        imgBytes += f->st.fillImg.size();
    }
    ParseCache().Put(path, fsize, fmtime, imgBytes, out);
    return true;
}

} // namespace

// ============================================================ 缩略图兜底
// CDR 文件自带的 DISP 缩略图（老版是 96x96 8bpp 调色板图）。libcdr 还不支持
// 网状填充、透视立体化等效果，这类文件的矢量解析结果几乎是白纸；此时用
// 文件自带的缩略图铺满页面，至少让用户看到内容。CDR_NO_DISP_FALLBACK=1 关闭。
namespace {

struct CdrDispImg {
    int w = 0, h = 0;
    std::vector<BYTE> rgb;  // 3 字节/像素
};

bool LoadCdrDisp(const std::wstring& path, CdrDispImg& img)
{
    std::vector<unsigned char> bytes;
    if (!ReadAll(path, bytes) || bytes.size() < 64) return false;
    size_t off = 12;
    while (off + 8 <= bytes.size()) {
        const unsigned char* id = bytes.data() + off;
        unsigned size = 0;
        memcpy(&size, bytes.data() + off + 4, 4);
        if (memcmp(id, "DISP", 4) == 0 && off + 8 + 44 <= bytes.size()) {
            unsigned bpp = 0, hdr = 0, w = 0, h = 0, compSize = 0, colors = 0;
            unsigned short planes = 0, bits = 0;
            memcpy(&bpp, bytes.data() + off + 8, 4);
            memcpy(&hdr, bytes.data() + off + 12, 4);
            memcpy(&w, bytes.data() + off + 16, 4);
            memcpy(&h, bytes.data() + off + 20, 4);
            memcpy(&planes, bytes.data() + off + 24, 2);
            memcpy(&bits, bytes.data() + off + 26, 2);
            memcpy(&compSize, bytes.data() + off + 32, 4);
            memcpy(&colors, bytes.data() + off + 48, 4);
            if (getenv("CDR_DEBUG_DISP"))
                fprintf(stderr, "[disp] bpp=%u hdr=%u %ux%u planes=%u bits=%u pix=%u colors=%u\n",
                        bpp, hdr, w, h, (unsigned)planes, (unsigned)bits, compSize, colors);
            if (w < 48 || h < 48 || w > 4096 || h > 4096) return false;
            size_t pixOff = off + 8 + hdr;
            if (bits == 8 && colors > 1 && colors <= 256) {
                size_t pal = pixOff;
                size_t px = pal + (size_t)colors * 4;
                if (px + (size_t)w * h > bytes.size()) return false;
                img.rgb.resize((size_t)w * h * 3);
                const unsigned char* P = bytes.data() + pal;
                const unsigned char* S = bytes.data() + px;
                for (size_t i = 0; i < (size_t)w * h; ++i) {
                    const unsigned char* e = P + (size_t)S[i] * 4;
                    img.rgb[i * 3 + 0] = e[2];
                    img.rgb[i * 3 + 1] = e[1];
                    img.rgb[i * 3 + 2] = e[0];
                }
                img.w = (int)w;
                img.h = (int)h;
                return true;
            }
            if (bits == 24 && pixOff + (size_t)w * h * 3 <= bytes.size()) {
                img.rgb.resize((size_t)w * h * 3);
                for (unsigned y = 0; y < h; ++y) {
                    const unsigned char* S = bytes.data() + pixOff + (size_t)(h - 1 - y) * w * 3;
                    for (unsigned x = 0; x < w; ++x) {
                        img.rgb[((size_t)y * w + x) * 3 + 0] = S[x * 3 + 2];
                        img.rgb[((size_t)y * w + x) * 3 + 1] = S[x * 3 + 1];
                        img.rgb[((size_t)y * w + x) * 3 + 2] = S[x * 3 + 0];
                    }
                }
                img.w = (int)w;
                img.h = (int)h;
                return true;
            }
            return false;
        }
        off += 8 + size;
        if (size & 1) ++off;
    }
    return false;
}

// 页面墨迹比例（非白像素占比），抽样即可
double DibInkRatio(const DIB32& d, const std::vector<BYTE>* rgbOverride = nullptr, int ow = 0,
                   int oh = 0)
{
    if (!rgbOverride) {
        if (d.w <= 0 || d.h <= 0 || d.bits.empty()) return 0.0;
        long hit = 0, all = 0;
        for (int y = 0; y < d.h; y += 5) {
            const BYTE* r = d.bits.data() + (size_t)y * d.stride;
            for (int x = 0; x < d.w; x += 5) {
                const BYTE* p = r + (size_t)x * 4;
                ++all;
                if (p[3] < 250 || p[0] < 245 || p[1] < 245 || p[2] < 245) ++hit;
            }
        }
        return all ? (double)hit / (double)all : 0.0;
    }
    long hit = 0, all = 0;
    for (int y = 0; y < oh; y += 2) {
        for (int x = 0; x < ow; x += 2) {
            const BYTE* p = rgbOverride->data() + ((size_t)y * ow + x) * 3;
            ++all;
            if (p[0] < 245 || p[1] < 245 || p[2] < 245) ++hit;
        }
    }
    return all ? (double)hit / (double)all : 0.0;
}

void ApplyCdrPreviewFallback(const std::wstring& path, DIB32& out)
{
    if (getenv("CDR_NO_DISP_FALLBACK")) return;
    if (out.w <= 0 || out.h <= 0 || out.bits.empty()) return;
    double ink = DibInkRatio(out);
    const bool force = getenv("CDR_DISP_ONLY") != nullptr;
    // 只有「几乎白纸」才兜底：正常文件墨迹远高于 2%
    // 只有「几乎白纸」才兜底：正常文件墨迹远高于阈值。阈值可用 CDR_DISP_MIN 调，
    // 鸽子那种「本来就该稀疏」的细线图（我方 0.4%、Corel 1.4%）会被 2% 的阈值误判，
    // 兜底成模糊缩略图后从 2.5 掉到 35.7。
    double dispMin = 0.002;
    if (const char* s = getenv("CDR_DISP_MIN")) dispMin = atof(s);
    if (!force && ink >= dispMin) return;
    CdrDispImg pv;
    if (!LoadCdrDisp(path, pv)) return;
    double pvInk = DibInkRatio(out, &pv.rgb, pv.w, pv.h);
    if (!force && pvInk < 0.10) return;
    if (getenv("CDR_DEBUG_DISP"))
        fprintf(stderr, "[disp] fallback ink=%.3f previewInk=%.3f %dx%d -> %dx%d\n", ink, pvInk,
                pv.w, pv.h, out.w, out.h);
    // 96x96 的 8bpp 缩略图带抖动噪点，放大前先做两遍均值模糊，避免出现方格纹
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<BYTE> src = pv.rgb;
        for (int y = 0; y < pv.h; ++y)
            for (int x = 0; x < pv.w; ++x) {
                int acc[3] = {0, 0, 0}, n = 0;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        int xx = x + dx, yy = y + dy;
                        if (xx < 0 || yy < 0 || xx >= pv.w || yy >= pv.h) continue;
                        const BYTE* q = src.data() + ((size_t)yy * pv.w + xx) * 3;
                        for (int c = 0; c < 3; ++c) acc[c] += q[c];
                        ++n;
                    }
                BYTE* p = pv.rgb.data() + ((size_t)y * pv.w + x) * 3;
                for (int c = 0; c < 3; ++c) p[c] = (BYTE)(acc[c] / n);
            }
    }
    memset(out.bits.data(), 0xFF, out.bits.size());
    double s = std::min((double)out.w / pv.w, (double)out.h / pv.h);
    int dw = (int)(pv.w * s), dh = (int)(pv.h * s);
    int dx = (out.w - dw) / 2, dy = (out.h - dh) / 2;
    for (int y = 0; y < dh; ++y) {
        double sy = (y + 0.5) / s - 0.5;
        int y0 = (int)floor(sy);
        double fy = sy - y0;
        if (y0 < 0) { y0 = 0; fy = 0; }
        if (y0 >= pv.h - 1) { y0 = pv.h - 1; fy = 0; }
        int y1 = (y0 + 1 < pv.h) ? y0 + 1 : y0;
        BYTE* drow = out.bits.data() + (size_t)(dy + y) * out.stride;
        const BYTE* r0 = pv.rgb.data() + (size_t)y0 * pv.w * 3;
        const BYTE* r1 = pv.rgb.data() + (size_t)y1 * pv.w * 3;
        for (int x = 0; x < dw; ++x) {
            double sx = (x + 0.5) / s - 0.5;
            int x0 = (int)floor(sx);
            double fx = sx - x0;
            if (x0 < 0) { x0 = 0; fx = 0; }
            if (x0 >= pv.w - 1) { x0 = pv.w - 1; fx = 0; }
            int x1 = (x0 + 1 < pv.w) ? x0 + 1 : x0;
            BYTE* p = drow + (size_t)(dx + x) * 4;
            for (int c = 0; c < 3; ++c) {
                double v0 = r0[x0 * 3 + c] * (1 - fx) + r0[x1 * 3 + c] * fx;
                double v1 = r1[x0 * 3 + c] * (1 - fx) + r1[x1 * 3 + c] * fx;
                double v = v0 * (1 - fy) + v1 * fy;
                p[2 - c] = (BYTE)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
            p[3] = 255;
        }
    }
}

} // namespace

long CdrRasterCount() { return dbgGraphicImages + dbgFillImages; }

namespace { bool g_cdrContentOverflow = false; }
bool CdrLastContentOverflow() { return g_cdrContentOverflow; }

bool DecodeCdrFile(const std::wstring& path, DIB32& out, int maxDim, int pageIndex, int* pageCount)
{ // NOLINT
    out = DIB32();
    g_cdrContentOverflow = false;
    dbgGraphicImages = 0;
    dbgFillImages = 0;
    dbgFillBytes = 0;
    if (pageCount) *pageCount = 0;
    if (maxDim <= 0) maxDim = 1400;

    // ---- 解析缓存：主视图、页码缩略图、缩放重绘共享一次解析 ----
    std::shared_ptr<CdrPainter> painterS;
    if (!LoadCdrPainter(path, painterS)) return false;
    g_cdrPath = path;  // 位图蒙版要从这个 CDR 里读
    CdrPainter& painter = *painterS;
    if (GetEnvironmentVariableW(L"CDR_DEBUG", nullptr, 0) > 0)
        fprintf(stderr, "cdr-debug: graphic=%ld fill=%ld fillBytes=%lu figs=%zu\n",
                dbgGraphicImages, dbgFillImages, dbgFillBytes, painter.figs().size());
    if (pageCount) *pageCount = painter.pageCount();
    if (pageIndex < 0 || pageIndex >= painter.pageCount()) return false;

    // 调试：CDR_FIGSTAT=1 时把图元清单打到 stderr（--cdr-dump 会把它落盘，
    // 大文件二次解析偶发失败，走这条路更稳）
    if (getenv("CDR_FIGSTAT")) {
        int k = 0;
        for (auto& f : painter.figs()) {
            if (f->page != pageIndex) continue;
            RectF fb;
            if (f->kind == Fig::Shape) f->path.GetBounds(&fb);
            else if (f->kind == Fig::Image) fb = RectF(f->ix, f->iy, f->iw, f->ih);
            else fb = RectF(f->tx, f->ty, f->tw, f->th);
            fprintf(stderr, "[fig] #%d %s bbox=(%.1f,%.1f %.1fx%.1f) fill=%d fillBytes=%zu "
                    "op=%.2f clip=%d imgBytes=%zu\n",
                    k++, f->kind == Fig::Shape ? "shape" : f->kind == Fig::Image ? "image" : "text",
                    fb.X, fb.Y, fb.Width, fb.Height, f->st.fill, f->st.fillImg.size(),
                    f->st.opacity, f->hasClip ? 1 : 0, f->img.size());
        }
    }

    // ---- 取景范围：页面框优先；内容完全跑到页面外时退回内容包围盒 ----
    RectF pageR(0, 0, (REAL)painter.pageW(pageIndex), (REAL)painter.pageH(pageIndex));

    // 整页位图当背景：老版 CDR 的位图常被 libcdr 排到最后、画在最上层，把整幅
    // 设计盖掉（聆听.cdr 的水面照片盖住了大提琴与紫色底）。面积 ≥ 85% 页面的
    // 位图挪到最底层，跟 Corel 里「背景图在下、图形在上」的常规叠放一致。
    if (!getenv("CDR_NO_BG_FIRST")) {
        auto& v = painter.figs();
        const double pageArea = (double)pageR.Width * pageR.Height;
        auto pageCovering = [&](const Fig* f) {
            // 带 clip 的位图是 libcdr 正常给出的 PowerClip 内容（例如房地产喜报里
            // 铺满海报板的那张红黑旋风底图），已经摆在正确位置；把它沉底会被
            // 同框的容器底板盖掉，整版白掉。
            return f && f->page == pageIndex && f->kind == Fig::Image && f->iw > 0 && f->ih > 0 &&
                   !f->hasClip &&
                   (double)f->iw * f->ih >= pageArea * 0.85;
        };
        // 先看有没有这样的图：没有就一根手指都别动（早先直接在循环里搬，
        // 没搬成的那批图已经被 move 空，后面按图元遍历就解空指针崩掉）
        bool hasBg = false;
        for (auto& fp : v)
            if (pageCovering(fp.get())) { hasBg = true; break; }
        if (hasBg) {
            std::vector<std::unique_ptr<Fig>> bg, rest;
            for (auto& fp : v) {
                if (pageCovering(fp.get())) bg.push_back(std::move(fp));
                else rest.push_back(std::move(fp));
            }
            v.clear();
            for (auto& b : bg) v.push_back(std::move(b));
            for (auto& r : rest) v.push_back(std::move(r));
            if (getenv("CDR_DEBUG"))
                fprintf(stderr, "cdr-bg: moved %lu page-covering image(s) to back\n",
                        (unsigned long)bg.size());
        }
    }

    // ---- 位图底下压着同尺寸「容器框」，把位图挪到框之后 ----
    // 刘萍展架（以及相当一批用「矩形框 + 位图」做产品图的稿子）在 libcdr 里是这么出的：
    // 先给一张位图（fill=0 的 image 图元），后面再跟一个和它包围盒几乎完全重合的
    // 实色矩形（就是 Corel 里的 PowerClip 容器框，框本身在 Corel 里看不到填色）。
    // 我们照文件顺序画，颜色块压在照片上，整版照片就被盖成白块/黑块。
    // 处理方式：找到每个位图之后「同位置的实色无描边矩形」，把位图搬到那个框后面。
    if (!getenv("CDR_IMG_FRAME_NO")) {
        auto& v = painter.figs();
        auto boxOf = [](const std::unique_ptr<Fig>& f, RectF& b) {
            if (!f) return false;
            if (f->kind == Fig::Shape) return f->path.GetBounds(&b) == Ok && b.Width > 0 && b.Height > 0;
            if (f->kind == Fig::Image) {
                b = RectF(f->ix, f->iy, f->iw, f->ih);
                return b.Width > 0 && b.Height > 0;
            }
            return false;
        };
        // 先按图元下标算好每个位图要插到哪个框后面（同一次遍历内改容器会打乱下标）
        std::vector<std::size_t> moveAfter(v.size(), 0);   // 0 表示不动
        size_t moved = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            auto& img = v[i];
            if (!img || img->kind != Fig::Image || img->page != pageIndex) continue;
            RectF ib;
            if (!boxOf(img, ib)) continue;
            size_t last = 0;
            for (size_t j = i + 1; j < v.size(); ++j) {
                auto& s = v[j];
                if (!s || s->kind != Fig::Shape || s->page != pageIndex) continue;
                if (s->st.fill != 1 || s->st.stroke != 0) continue;   // 只要实色、无描边的框
                RectF sb;
                if (!boxOf(s, sb)) continue;
                const float tx = ib.Width * 0.02f, ty = ib.Height * 0.02f;
                if (fabsf(sb.X - ib.X) > tx || fabsf(sb.Y - ib.Y) > ty) continue;
                if (fabsf(sb.Width - ib.Width) > tx || fabsf(sb.Height - ib.Height) > ty) continue;
                last = j;
            }
            if (last) { moveAfter[i] = last; ++moved; }
        }
        if (moved) {
            std::vector<std::unique_ptr<Fig>> out;
            out.reserve(v.size());
            std::map<size_t, std::unique_ptr<Fig>> pending;   // 框下标 → 要跟在它后面的位图
            for (size_t i = 0; i < v.size(); ++i)
                if (moveAfter[i]) pending[moveAfter[i]] = std::move(v[i]);
            for (size_t i = 0; i < v.size(); ++i) {
                auto it = pending.find(i);
                if (it == pending.end()) {
                    if (moveAfter[i]) continue;   // 已被搬走
                    out.push_back(std::move(v[i]));
                    continue;
                }
                out.push_back(std::move(v[i]));         // 先画容器框
                out.push_back(std::move(it->second));   // 再把位图画上去
                pending.erase(it);
            }
            v = std::move(out);
            if (getenv("CDR_DEBUG"))
                fprintf(stderr, "cdr-framebehind: moved %zu image(s) above their frame\n", moved);
        }
    }

    // ---- 位图压在实色大块底下，把位图挪到块之后 ----
    // 刘萍展架：libcdr 先给位图、后给版面底板（2268×5102 的咖啡色块）和照片框
    // （2499×1406 的黑块），Corel 里底板/框在照片后面，照顺序画就把照片全盖住。
    // 判据（以位图为主视角，取「最后一个合格的大块」）：
    //   · 块不透明实色无描边、面积 ≥ 页面 25%（版面底板 / 照片框这类大件）
    //   · 位图整张落在块里 → 认定块在它后面；或位图与块交叠 ≥ 自身 85%
    //     且位图面积 ≤ 块面积 60%（块本身就是它的容器，只是压边了几十 pt）
    if (!getenv("CDR_IMG_WALL_NO")) {
        auto& v = painter.figs();
        auto boxOf = [](const std::unique_ptr<Fig>& f, RectF& b) {
            if (!f) return false;
            if (f->kind == Fig::Shape) return f->path.GetBounds(&b) == Ok && b.Width > 0 && b.Height > 0;
            if (f->kind == Fig::Image) {
                b = RectF(f->ix, f->iy, f->iw, f->ih);
                return b.Width > 0 && b.Height > 0;
            }
            return false;
        };
        const REAL pageArea = (REAL)painter.pageW(pageIndex) * painter.pageH(pageIndex);
        // 版面常常比页面大得多（这批稿子页面是 A4、稿面铺到上万 pt），
        // 所以「大块」的门槛还要跟整幅稿面的面积挂钩，否则 288×472 的奖杯底座
        // 也算大块（房地产喜报就是这么把海报底图塞进奖杯里的）
        REAL artArea = 0;
        {
            RectF ab{};
            bool has = false;
            for (auto& f : v) {
                if (!f || f->page != pageIndex) continue;
                RectF b{};
                if (!boxOf(f, b) || b.Width <= 0 || b.Height <= 0) continue;
                if (!has) { ab = b; has = true; }
                else {
                    const REAL x1 = std::max(ab.X + ab.Width, b.X + b.Width);
                    const REAL y1 = std::max(ab.Y + ab.Height, b.Y + b.Height);
                    ab.X = std::min(ab.X, b.X); ab.Y = std::min(ab.Y, b.Y);
                    ab.Width = x1 - ab.X; ab.Height = y1 - ab.Y;
                }
            }
            if (has) artArea = ab.Width * ab.Height;
        }
        const REAL minBlock = std::max(pageArea * 0.25f, artArea * 0.05f);
        std::map<size_t, std::vector<size_t>> after;   // 大块下标 → 要压在它上面的位图
        std::set<size_t> movedImgs;
        for (size_t i = 0; i < v.size(); ++i) {
            auto& img = v[i];
            if (!img || img->kind != Fig::Image || img->page != pageIndex) continue;
            if (img->unit >= 0) continue;      // PowerClip 内容由落框流程统一处理
            RectF ib;
            if (!boxOf(img, ib)) continue;
            const REAL imgArea = ib.Width * ib.Height;
            size_t last = SIZE_MAX;
            RectF lastBox{};
            for (size_t j = i + 1; j < v.size(); ++j) {
                auto& s = v[j];
                if (!s || s->kind != Fig::Shape || s->page != pageIndex) continue;
                if (s->st.fill != 1 || s->st.stroke != 0 || s->st.opacity < 0.9f) continue;
                if (s->unit >= 0) continue;
                RectF sb;
                if (!boxOf(s, sb)) continue;
                const REAL blockArea = sb.Width * sb.Height;
                if (blockArea < minBlock) continue;
                if (imgArea > blockArea * 0.95f) continue;
                const REAL ix1 = std::min(ib.X + ib.Width, sb.X + sb.Width);
                const REAL iy1 = std::min(ib.Y + ib.Height, sb.Y + sb.Height);
                const REAL ix0 = std::max(ib.X, sb.X);
                const REAL iy0 = std::max(ib.Y, sb.Y);
                const REAL inter = (ix1 > ix0 && iy1 > iy0) ? (ix1 - ix0) * (iy1 - iy0) : 0;
                const bool fullyInside = inter >= imgArea * 0.99f;
                if (fullyInside || (inter >= imgArea * 0.85f && imgArea <= blockArea * 0.6f)) {
                    last = j;
                    lastBox = sb;
                }
            }
            if (last == SIZE_MAX && !img->hasClip) {
                // 反向情形：位图比某个版块大得多、且把这个版块整个包住 →
                // 这张图就是该版块的内容，Corel 是把它按 cover 缩放铺进框里的。
                // 房地产喜报：#284（3401×8834）在 Corel 里被铺进 2807×5092 的海报板，
                // 我们按原坐标画就成了夹在两张海报中间的一块红板。
                size_t best = SIZE_MAX;
                RectF bestBox{};
                REAL bestArea = 0;
                for (size_t j = 0; j < v.size(); ++j) {
                    auto& s = v[j];
                    if (!s || s->kind != Fig::Shape || s->page != pageIndex) continue;
                    if (s->st.fill == 0 || s->st.opacity < 0.9f) continue;
                    if (s->unit >= 0) continue;
                    RectF sb;
                    if (!boxOf(s, sb)) continue;
                    const REAL blockArea = sb.Width * sb.Height;
                    if (blockArea < minBlock) continue;
                    if (imgArea < blockArea * 1.1f) continue;
                    // 版块整个落在位图里（四角都在）
                    if (sb.X < ib.X - 1 || sb.Y < ib.Y - 1 ||
                        sb.X + sb.Width > ib.X + ib.Width + 1 ||
                        sb.Y + sb.Height > ib.Y + ib.Height + 1) continue;
                    if (best == SIZE_MAX || blockArea < bestArea) {
                        best = j; bestBox = sb; bestArea = blockArea;
                    }
                }
                if (best != SIZE_MAX) {
                    // 同框的那个大色块是 Corel 里的容器占位（#283 与 #284 完全同框，
                    // 它带着黑色渐变，压在框上就把照片糊成黑板），一并隐藏
                    for (size_t k = i; k-- > 0 && i - k <= 3;) {
                        auto& s2 = v[k];
                        if (!s2 || s2->kind != Fig::Shape || s2->page != pageIndex) continue;
                        RectF sb2;
                        if (s2->path.GetBounds(&sb2) != Ok) continue;
                        if (fabsf(sb2.X - ib.X) > ib.Width * 0.02f ||
                            fabsf(sb2.Y - ib.Y) > ib.Height * 0.02f ||
                            fabsf(sb2.Width - ib.Width) > ib.Width * 0.02f ||
                            fabsf(sb2.Height - ib.Height) > ib.Height * 0.02f) continue;
                        s2->st.opacity = 0.f;
                        break;
                    }
                    img->ix = bestBox.X; img->iy = bestBox.Y;
                    img->iw = bestBox.Width; img->ih = bestBox.Height;
                    img->clip = bestBox;
                    img->hasClip = true;
                    after[best].push_back(i);
                    movedImgs.insert(i);
                    if (getenv("CDR_DEBUG"))
                        fprintf(stderr, "cdr-imgwall: image #%zu fitted into plate #%zu\n", i, best);
                    continue;
                }
            }
            if (last != SIZE_MAX) {
                after[last].push_back(i);
                movedImgs.insert(i);
                // 大块就是这张图的容器框：位图压到块上之后按块裁一刀，
                // 否则超出框的那部分会糊到旁边的文字上（刘萍展架的建筑照就是这样）
                RectF clipR(0, 0, 0, 0);
                if (RectF::Intersect(clipR, ib, lastBox) && clipR.Width > 0 && clipR.Height > 0) {
                    img->clip = clipR;
                    img->hasClip = true;
                }
            }
        }
        if (!after.empty()) {
            std::vector<std::unique_ptr<Fig>> out;
            out.reserve(v.size());
            for (size_t i = 0; i < v.size(); ++i) {
                auto it = after.find(i);
                if (movedImgs.count(i) && it == after.end()) continue;
                out.push_back(std::move(v[i]));
                if (it == after.end()) continue;
                for (size_t img : it->second)
                    if (img < v.size() && v[img]) out.push_back(std::move(v[img]));
            }
            v = std::move(out);
            if (getenv("CDR_DEBUG"))
                fprintf(stderr, "cdr-imgwall: %zu image(s) moved above big solid blocks\n",
                        movedImgs.size());
        }
    }

    // ---- 同一张背景位图的两个「孪生底板」 ----
    // 房地产喜报：红黑旋风底图只挂在第二张海报板上（libcdr 只吐出一份），第一张
    // 海报板同尺寸、同渐变填充却什么内容都没有；Corel 里两张板都铺了这张底图。
    // 判据：带 clip 的位图与紧邻在前、同框的实色/渐变板 P 同框；另有图形 Q 与 P
    // 同宽同高、同一填充、没有被位图压住，且不在 P 原位 → 给 Q 复制一份同款位图。
    if (!getenv("CDR_NO_TWIN_BG") && !getenv("CDR_IMG_WALL_NO")) {
        auto& v = painter.figs();
        auto shapeBox = [](const Fig* f, RectF& b) {
            return f && f->kind == Fig::Shape && f->path.GetBounds(&b) == Ok && b.Width > 0 && b.Height > 0;
        };
        auto sameBox = [](const RectF& a, const RectF& b, float tol) {
            return fabsf(a.X - b.X) <= tol && fabsf(a.Y - b.Y) <= tol &&
                   fabsf(a.Width - b.Width) <= tol && fabsf(a.Height - b.Height) <= tol;
        };
        struct Ins { size_t at; std::unique_ptr<Fig> fig; };
        std::vector<Ins> ins;
        for (size_t i = 0; i < v.size(); ++i) {
            auto* img = v[i].get();
            if (!img || img->kind != Fig::Image || img->page != pageIndex) continue;
            if (!img->hasClip || img->unit >= 0) continue;
            const RectF ib(img->ix, img->iy, img->iw, img->ih);
            if (ib.Width <= 0 || ib.Height <= 0) continue;
            size_t pIdx = SIZE_MAX;
            for (size_t k = i; k-- > 0 && i - k <= 4;) {
                RectF sb;
                if (!shapeBox(v[k].get(), sb)) continue;
                if (sameBox(sb, ib, std::max(ib.Width, ib.Height) * 0.01f) && v[k]->st.fill != 0) { pIdx = k; break; }
            }
            if (pIdx == SIZE_MAX) continue;
            const Style ps = v[pIdx]->st;
            for (size_t q = 0; q < v.size() && ins.size() < 8; ++q) {
                if (q == pIdx) continue;
                auto* s = v[q].get();
                RectF qb;
                if (!shapeBox(s, qb)) continue;
                if (s->st.fill != ps.fill || s->st.stroke != ps.stroke) continue;
                if (fabsf(qb.Width - ib.Width) > 0.5f || fabsf(qb.Height - ib.Height) > 0.5f) continue;
                if (s->st.stops.size() != ps.stops.size()) continue;
                if (!s->st.stops.empty() &&
                    (s->st.stops.front().col.GetValue() != ps.stops.front().col.GetValue() ||
                     s->st.stops.back().col.GetValue() != ps.stops.back().col.GetValue())) continue;
                bool covered = false;
                for (size_t t = 0; t < v.size(); ++t) {
                    auto* im2 = v[t].get();
                    if (!im2 || im2->kind != Fig::Image) continue;
                    RectF b2(im2->ix, im2->iy, im2->iw, im2->ih);
                    if (sameBox(b2, qb, std::max(qb.Width, qb.Height) * 0.01f)) { covered = true; break; }
                }
                for (auto& done : ins) if (done.at == q) covered = true;
                if (covered) continue;
                std::unique_ptr<Fig> cl = CloneFig(img);
                cl->ix = qb.X; cl->iy = qb.Y; cl->iw = qb.Width; cl->ih = qb.Height;
                cl->clip = qb; cl->hasClip = true;
                ins.push_back({q, std::move(cl)});
                if (getenv("CDR_DEBUG"))
                    fprintf(stderr, "cdr-twinbg: image #%zu cloned onto twin plate #%zu\n", i, q);
            }
        }
        if (!ins.empty()) {
            std::sort(ins.begin(), ins.end(), [](const Ins& a, const Ins& b) { return a.at > b.at; });
            for (auto& it : ins) v.insert(v.begin() + (long)it.at + 1, std::move(it.fig));
        }
    }

    // ---- 「水印盘」压在所有内容之上，把它沉到最底 ----
    // 铰链板.cdr 末尾的 #92：一块 351x351 的奶油色实色盘（带 M 笔画），
    // 文件里排在最后，照顺序画就盖住商品照与文字；Corel 里它是压在底下的水印。
    // 判据：不透明的实色无描边盘、面积≥页面 3%、包围盒整体落在内容框内且不贴边、
    // 与前面某张位图的交叠面积≥自身 25% → 视为水印，移到最底层。
    if (!getenv("CDR_WM_NO") && !getenv("CDR_IMG_WALL_NO")) {
        auto& v = painter.figs();
        RectF cb{};
        bool hasCb = false;
        for (auto& f : v) {
            if (!f || f->page != pageIndex) continue;
            RectF b{};
            if (f->kind == Fig::Shape) { if (f->path.GetBounds(&b) != Ok) continue; }
            else if (f->kind == Fig::Image) b = RectF(f->ix, f->iy, f->iw, f->ih);
            else b = RectF(f->tx, f->ty, f->tw, f->th);
            if (b.Width <= 0 || b.Height <= 0) continue;
            if (!hasCb) { cb = b; hasCb = true; }
            else {
                const REAL x1 = std::max(cb.X + cb.Width, b.X + b.Width);
                const REAL y1 = std::max(cb.Y + cb.Height, b.Y + b.Height);
                cb.X = std::min(cb.X, b.X); cb.Y = std::min(cb.Y, b.Y);
                cb.Width = x1 - cb.X; cb.Height = y1 - cb.Y;
            }
        }
        size_t movedWm = 0;
        if (hasCb && cb.Width > 0 && cb.Height > 0) {
            const REAL pageArea = (REAL)painter.pageW(pageIndex) * painter.pageH(pageIndex);
            auto& vv = v;
            size_t wmFrom = vv.size(), wmTo = vv.size();
            for (size_t j = 0; j < vv.size(); ++j) {
                auto& s = vv[j];
                if (!s || s->kind != Fig::Shape || s->page != pageIndex) continue;
                if (s->st.fill != 1 || s->st.stroke != 0 || s->st.opacity < 0.9f) continue;
                RectF sb;
                if (s->path.GetBounds(&sb) != Ok || sb.Width <= 0 || sb.Height <= 0) continue;
                const REAL area = sb.Width * sb.Height;
                if (area < pageArea * 0.03f) continue;
                // 必须整体在内容框里，且两个方向都明显小于内容框（贴满宽高的通常是版块色带）
                if (sb.Width > cb.Width * 0.8f || sb.Height > cb.Height * 0.8f) continue;
                if (sb.X < cb.X - 1 || sb.Y < cb.Y - 1 ||
                    sb.X + sb.Width > cb.X + cb.Width + 1 ||
                    sb.Y + sb.Height > cb.Y + cb.Height + 1) continue;
                REAL cover = 0;
                size_t firstHit = vv.size();
                for (size_t i = 0; i < j; ++i) {
                    auto& img = vv[i];
                    if (!img || img->page != pageIndex) continue;
                    if (img->kind != Fig::Image && img->kind != Fig::Text) continue;
                    RectF ib{};
                    if (img->kind == Fig::Image) ib = RectF(img->ix, img->iy, img->iw, img->ih);
                    else ib = RectF(img->tx, img->ty, img->tw, img->th);
                    if (ib.Width <= 0 || ib.Height <= 0) continue;
                    const REAL ix1 = std::min(sb.X + sb.Width, ib.X + ib.Width);
                    const REAL iy1 = std::min(sb.Y + sb.Height, ib.Y + ib.Height);
                    const REAL ix0 = std::max(sb.X, ib.X);
                    const REAL iy0 = std::max(sb.Y, ib.Y);
                    if (ix1 <= ix0 || iy1 <= iy0) continue;
                    if (img->kind == Fig::Image) cover += (ix1 - ix0) * (iy1 - iy0);
                    if (i < firstHit) firstHit = i;
                }
                if (cover < area * 0.25f) continue;
                wmFrom = j;
                break;
            }
            if (wmFrom < vv.size()) {
                vv[wmFrom]->toBack = true;
                movedWm = 1;
                // 若水印正好压在一块实色底板上（覆盖页面的深色面板），Corel 里它是
                // 底板上的半透明大字母（约 5% 奶白），不是沉到页面最底被底板盖掉：
                // 记下底板，绘制时排到底板之后、裁在底板轮廓内、给低透明度。
                {
                    auto* wf = vv[wmFrom].get();
                    RectF wb;
                    if (wf->path.GetBounds(&wb) == Ok && wb.Width > 0 && wb.Height > 0) {
                        const REAL cx = wb.X + wb.Width * 0.5f, cy = wb.Y + wb.Height * 0.5f;
                        const Fig* anchor = nullptr;
                        RectF ab{};
                        for (size_t k = wmFrom; k-- > 0;) {
                            auto& a = vv[k];
                            if (!a || a->page != pageIndex || a->kind != Fig::Shape) continue;
                            if (a->st.fill != 1 || !a->st.stops.empty() || a->st.opacity < 0.9f) continue;
                            if (a->path.GetBounds(&ab) != Ok || ab.Width <= 0 || ab.Height <= 0) continue;
                            if ((REAL)ab.Width * ab.Height < pageArea * 0.03f) continue;
                            if (cx < ab.X || cx > ab.X + ab.Width || cy < ab.Y || cy > ab.Y + ab.Height) continue;
                            anchor = a.get();
                            break;
                        }
                        if (anchor) {
                            wf->wmClip = anchor;
                            wf->st.opacity = 0.05f;
                        }
                    }
                }
                if (getenv("CDR_DEBUG"))
                    fprintf(stderr, "cdr-watermark: shape #%zu flagged to back (anchor=%d, moved=%zu)\n",
                            wmFrom, vv[wmFrom]->wmClip ? 1 : 0, movedWm);
            }
        }
    }

    // ---- 位图前面那个「无填充多边形」就是它的 PowerClip 容器 ----
    // libcdr 没把这类容器识别成 PowerClip（unit=-1、没有 cdr:unit 标记），
    // 于是照片按整块尺寸直接画出去，糊满了版面。判据：位图前面 6 个图元内有一块
    // 无填充无描边的路径，包围盒落在位图里（四周都留白 ≥4%）、面积占位图 15%～70%
    // → 认定这块路径是裁剪框，按它的包围盒裁这张图。
    if (!getenv("CDR_IMG_CLIP_NO")) {
        size_t clipped = 0;
        auto& v = painter.figs();
        for (size_t j = 0; j < v.size(); ++j) {
            auto& img = v[j];
            if (!img || img->kind != Fig::Image || img->page != pageIndex) continue;
            if (img->hasClip || img->unit >= 0) continue;
            if (img->iw <= 0 || img->ih <= 0) continue;
            const REAL ibx = img->ix, iby = img->iy, ibw = img->iw, ibh = img->ih;
            const REAL iArea = ibw * ibh;
            for (size_t k = j; k-- > 0 && j - k <= 6;) {
                auto& s = v[k];
                if (!s || s->page != pageIndex || s->kind != Fig::Shape) continue;
                if (s->st.fill != 0 || s->st.stroke != 0) continue;
                if (s->unit >= 0) continue;
                RectF sb;
                if (s->path.GetBounds(&sb) != Ok || sb.Width <= 0 || sb.Height <= 0) continue;
                const REAL m = 0.04f;
                if (sb.X < ibx + ibw * m || sb.Y < iby + ibh * m) continue;
                if (sb.X + sb.Width > ibx + ibw * (1 - m) || sb.Y + sb.Height > iby + ibh * (1 - m)) continue;
                const REAL sArea = sb.Width * sb.Height;
                if (sArea < iArea * 0.15f || sArea > iArea * 0.70f) continue;
                img->clip = sb;
                img->hasClip = true;
                ++clipped;
                break;
            }
        }
        if (clipped && getenv("CDR_DEBUG"))
            fprintf(stderr, "cdr-imgclip: %zu image(s) clipped to a bare path\n", clipped);
    }

    // 底板位图（房地产喜报两块海报板）：Corel 里红黑漩涡位图是 PowerClip 进一个
    // 比它大一圈的无填充矩形框（47.2×94.5in）的，框内再叠深灰板、标题条与格子。
    // libcdr 只把位图落成 39×70.7in 并排在深灰板之后，导致漩涡只从格缝露出、
    // 板四周没有底图。识别：位图完全落在某个更宽更高的无填充 shape 框内，就把
    // 位图铺满该框，并沉到白底之后、其余图元之前（让深灰板盖住框内中部）。
    if (!getenv("CDR_FRAMEBG_NO")) {
        auto& v = painter.figs();
        Fig* whiteBg = nullptr;
        REAL bestArea = 0;
        for (auto& f : v) {
            if (!f || f->page != pageIndex || f->kind != Fig::Shape || f->unit >= 0) continue;
            if (f->st.fill == 0) continue;
            const Color& c = f->st.fillColor;
            if (c.GetRed() < 250 || c.GetGreen() < 250 || c.GetBlue() < 250) continue;
            RectF b;
            if (f->path.GetBounds(&b) != Ok) continue;
            const REAL ar = b.Width * b.Height;
            if (ar > bestArea) { bestArea = ar; whiteBg = f.get(); }
        }
        int framed = 0;
        for (auto& img : v) {
            if (!img || img->page != pageIndex || img->kind != Fig::Image || img->unit >= 0) continue;
            if (img->iw <= 0 || img->ih <= 0) continue;
            if (img->hasClip) {
                const REAL dx = std::fabs(img->clip.X - img->ix);
                const REAL dy = std::fabs(img->clip.Y - img->iy);
                const REAL dw = std::fabs(img->clip.Width - img->iw);
                const REAL dh = std::fabs(img->clip.Height - img->ih);
                if (dx + dy + dw + dh > 2.0f) continue;
            }
            const RectF ib(img->ix, img->iy, img->iw, img->ih);
            for (auto& s : v) {
                if (!s || s == img || s->page != pageIndex || s->kind != Fig::Shape || s->unit >= 0) continue;
                if (s->st.fill != 0 || s->st.stroke != 0) continue;
                RectF sb;
                if (s->path.GetBounds(&sb) != Ok || sb.Width <= 0 || sb.Height <= 0) continue;
                if (sb.Width < ib.Width * 1.10f || sb.Height < ib.Height * 1.20f) continue;
                const REAL tol = 2.0f;
                if (sb.X > ib.X + tol || sb.Y > ib.Y + tol) continue;
                if (sb.X + sb.Width < ib.X + ib.Width - tol) continue;
                if (sb.Y + sb.Height < ib.Y + ib.Height - tol) continue;
                img->ix = sb.X; img->iy = sb.Y;
                img->iw = sb.Width; img->ih = sb.Height;
                img->clip = sb;
                img->hasClip = true;
                img->toBack = true;
                img->wmClip = whiteBg;
                ++framed;
                break;
            }
        }
        if (framed && getenv("CDR_DEBUG"))
            fprintf(stderr, "cdr-framebg: %d image(s) expanded to PowerClip frame\n", framed);
    }

    // 半截盖在柱形底板上的无裁剪位图（刘萍展架左栏顶部的场景大图：照片顶边
    // 与底板顶边齐平、左右比底板宽出一截，Corel 里是 PowerClip 进底板的）。
    // libcdr 在 direct 模式把它的落框丢了，这里按「顶边贴齐、横向溢出」认出来，
    // 裁到底板矩形里。
    for (auto& img : painter.figs()) {
        if (img->page != pageIndex || img->kind != Fig::Image) continue;
        if (img->hasClip || img->unit >= 0) continue;
        if (img->iw <= 0 || img->ih <= 0) continue;
        RectF ib(img->ix, img->iy, img->iw, img->ih);
        for (auto& s : painter.figs()) {
            if (s->page != pageIndex || s->kind != Fig::Shape || s->unit >= 0) continue;
            if (s->hasClip || s->st.fill == 0 || s->st.opacity < 0.5f) continue;
            if (s->path.GetPointCount() > 24) continue;
            RectF sb;
            if (s->path.GetBounds(&sb) != Ok) continue;
            if (sb.Width <= 0 || sb.Height <= 0) continue;
            // 底板比图窄、顶边（或底边）贴齐，图横向明显溢出底板
            if (sb.Width >= ib.Width * 0.98) continue;
            if (ib.Width - sb.Width < sb.Width * 0.10) continue;
            // 图横向跨出底板两侧，且底板明显比图高（图只是压在底板顶部一截）
            if (ib.X > sb.X + 1.0 || ib.X + ib.Width < sb.X + sb.Width - 1.0) continue;
            if (sb.Height < ib.Height * 1.5) continue;
            const double dt = std::fabs(ib.Y - sb.Y);
            const double db = std::fabs((ib.Y + ib.Height) - (sb.Y + sb.Height));
            if (dt > sb.Height * 0.02 && db > sb.Height * 0.02) continue;
            RectF ic(0, 0, 0, 0);
            if (!RectF::Intersect(ic, ib, sb)) continue;
            if ((double)ic.Width * ic.Height < (double)sb.Width * sb.Height * 0.2) continue;
            img->clip = ic;
            img->hasClip = true;
            // 这张照片在 libcdr 里排到了最后，会盖住前面已经画好的白色 logo 叠层；
            // 按 Corel 的层级沉到底板之后（wmClip 锚定底板，顺带按底板轮廓裁）。
            img->toBack = true;
            img->wmClip = s.get();
            for (auto& t : painter.figs()) {
                if (!t || t->page != pageIndex || t->kind != Fig::Shape || t->unit >= 0) continue;
                if (t->st.fill != 1 || t->st.stroke != 0 || !t->st.fillImg.empty()) continue;
                const Color& tc = t->st.fillColor;
                if (tc.GetRed() < 250 || tc.GetGreen() < 250 || tc.GetBlue() < 250) continue;
                RectF tb;
                if (t->path.GetBounds(&tb) != Ok) continue;
                if (std::fabs(tb.X - ib.X) > 2.0f || std::fabs(tb.Y - ib.Y) > 2.0f) continue;
                if (std::fabs(tb.Width - ib.Width) > 2.0f || std::fabs(tb.Height - ib.Height) > 2.0f) continue;
                t->toBack = true;
                t->wmClip = s.get();
            }
            break;
        }
    }

    // 白色底板 shape 常常和一张已裁剪的位图同框（PowerClip 的衬底），libcdr 漏掉了
    // 它的裁剪范围，未裁剪的包围盒会伸到画布白边外把取景撑宽（刘萍展架 #438）。
    // 取景时让它跟随同框位图的裁剪范围；绘制上白色落在白底上本来就不可见，不受影响。
    auto clipWhiteBacking = [&](Fig* f, RectF& b) {
        if (f->kind != Fig::Shape) return;
        if (f->st.fill != 1 || f->st.stroke != 0 || !f->st.fillImg.empty()) return;
        const Color& c = f->st.fillColor;
        if (c.GetRed() < 250 || c.GetGreen() < 250 || c.GetBlue() < 250) return;
        for (auto& g : painter.figs()) {
            if (!g || g.get() == f || g->page != pageIndex || g->kind != Fig::Image) continue;
            if (!g->hasClip || g->unit >= 0) continue;
            const REAL tol = 2.0f;
            if (std::fabs(g->ix - b.X) > tol || std::fabs(g->iy - b.Y) > tol) continue;
            if (std::fabs(g->iw - b.Width) > tol || std::fabs(g->ih - b.Height) > tol) continue;
            RectF ic(0, 0, 0, 0);
            if (RectF::Intersect(ic, b, g->clip) && ic.Width > 0 && ic.Height > 0) b = ic;
            return;
        }
    };

    // 实体内容（非文本）的包围盒。文本框 libcdr 常给得比实际文字大得多
    // （一个 553pt 的框实际文字只占面板宽），先把实体内容框出来，
    // 文本框只按它与实体内容的交集参与取景，避免空框撑宽画面。
    RectF contentB0;
    bool hasContent0 = false;
    for (auto& f : painter.figs()) {
        if (f->page != pageIndex || f->kind == Fig::Text) continue;
        if (f->unit >= 0) continue; // PowerClip 内容由落框流程统一处理
        if (f->toBack) continue;    // 沉底的水印盘不参与取景（Corel 里它被容器裁掉超出部分）
        // 近乎不可见的图元（禁用 PowerClip 占位盘等）不参与取景，
        // 否则一个 7% 透明的大圆盘会把内容包围盒撑大几百 pt
        if (f->st.opacity < 0.10f) continue;
        RectF b;
        switch (f->kind) {
            case Fig::Shape:
                // 无填充又无描边的路径本身不显形（多半是别的位图的裁剪框/容器），
                // 让它参与取景会把画面撑大到它的大小
                if (f->st.fill == 0 && f->st.stroke == 0 && f->st.fillImg.empty()) continue;
                if (f->path.GetBounds(&b) != Ok) continue;
                clipWhiteBacking(f.get(), b);
                break;
            case Fig::Image:
                b = RectF(f->ix, f->iy, f->iw, f->ih);
                break;
            default:
                continue;
        }
        if (b.Width <= 0 && b.Height <= 0) continue;
        if (f->hasClip) {
            RectF ic(0, 0, 0, 0);
            if (!RectF::Intersect(ic, b, f->clip)) continue;
            b = ic;
            if (b.Width <= 0 && b.Height <= 0) continue;
        }
        if (!hasContent0) {
            contentB0 = b;
            hasContent0 = true;
        } else {
            REAL x0 = std::min(contentB0.X, b.X), y0 = std::min(contentB0.Y, b.Y);
            REAL x1 = std::max(contentB0.X + contentB0.Width, b.X + b.Width);
            REAL y1 = std::max(contentB0.Y + contentB0.Height, b.Y + b.Height);
            contentB0 = RectF(x0, y0, x1 - x0, y1 - y0);
        }
    }

    RectF contentB;
    bool hasContent = false;
    for (auto& f : painter.figs()) {
        if (f->page != pageIndex) continue;
        if (f->unit >= 0) continue;
        if (f->toBack) continue;    // 沉底的水印盘不参与取景
        if (f->st.opacity < 0.10f) continue;
        RectF b;
        switch (f->kind) {
            case Fig::Shape:
                if (f->st.fill == 0 && f->st.stroke == 0 && f->st.fillImg.empty()) continue;
                if (f->path.GetBounds(&b) != Ok) continue;
                clipWhiteBacking(f.get(), b);
                break;
            case Fig::Image:
                b = RectF(f->ix, f->iy, f->iw, f->ih);
                break;
            case Fig::Text:
                b = RectF(f->tx, f->ty, f->tw, f->th);
                // 文本框与实体内容交集参与取景；实体内容为空时按框本身
                if (hasContent0) {
                    RectF ic(0, 0, 0, 0);
                    if (!RectF::Intersect(ic, b, contentB0)) continue;
                    if (ic.Width <= 0 && ic.Height <= 0) continue;
                    b = ic;
                }
                break;
        }
        if (b.Width <= 0 && b.Height <= 0) continue;
        // 被裁剪的图元按裁剪后的可见范围参与取景（裁剪后不可见的内容
        // 不应撑大画面，例如容器外被 CorelDRAW 裁掉的水印）
        if (f->hasClip) {
            RectF ic(0, 0, 0, 0);
            if (!RectF::Intersect(ic, b, f->clip)) continue;
            b = ic;
            if (b.Width <= 0 && b.Height <= 0) continue;
        }
        if (!hasContent) {
            contentB = b;
            hasContent = true;
        } else {
            REAL x0 = std::min(contentB.X, b.X), y0 = std::min(contentB.Y, b.Y);
            REAL x1 = std::max(contentB.X + contentB.Width, b.X + b.Width);
            REAL y1 = std::max(contentB.Y + contentB.Height, b.Y + b.Height);
            contentB = RectF(x0, y0, x1 - x0, y1 - y0);
        }
    }

    RectF view = pageR;
    // 默认按内容包围盒取景（与 CorelDRAW 实际画稿范围一致）：libcdr 对这些稿件读到的
    // 页面尺寸常是 A4 默认值，内容虽和页面有重叠、实际却铺在页面外，按 pageR 取景会把
    // 画稿裁成只剩一角（展厅施工、房地产喜报）。只有显式设 CDR_VIEW_PAGE 才按页面取景。
    if (hasContent) view = contentB;
    if (getenv("CDR_VIEW_PAGE") && pageR.Width > 0 && pageR.Height > 0) view = pageR;
    if (hasContent && pageR.Width > 0 && pageR.Height > 0 &&
        (contentB.Width > pageR.Width * 1.4f || contentB.Height > pageR.Height * 1.4f))
        g_cdrContentOverflow = true;
    if (view.Width <= 0 || view.Height <= 0) view = (hasContent ? contentB : pageR);
    if (view.Width <= 0 || view.Height <= 0) return false;

    // --------------------------------------------------- PowerClip 内容落框
    // libcdr 直绘出来的 clpt 内容可能自成一套坐标（和页面对象不在同一空间，
    // 刘萍展架就是如此）。这里在渲染侧统一“落地”：算出每段内容的包围盒，
    // 在页面上挑一个没有填充的空框（宽高比最接近、且没被别的段占用），按
    // cover 缩放进去并裁到框内。内容和框本来就在同一空间时 scale≈1。
    std::map<int, RectF> unitBox;
    std::map<int, int> unitImages;   // 段号 → 这段内容里有几张位图
    // orphan 段（合成段号 >= 0x40000000）的内容包围盒：内容本身就在页坐标里，
    // 只需要按容器框裁一刀，不走 cover 缩放那套落框流程。
    std::map<int, RectF> orphanBox;
    for (auto& f : painter.figs()) {
        if (f->page != pageIndex || f->unit < 0) continue;
        RectF b;
        if (f->kind == Fig::Shape) {
            if (f->path.GetBounds(&b) != Ok) continue;
        } else if (f->kind == Fig::Image) {
            b = RectF(f->ix, f->iy, f->iw, f->ih);
            unitImages[f->unit]++;
        } else {
            continue;
        }
        if (b.Width <= 0 || b.Height <= 0) continue;
        auto it = unitBox.find(f->unit);
        if (it == unitBox.end()) {
            unitBox[f->unit] = b;
        } else {
            REAL x0 = std::min(it->second.X, b.X), y0 = std::min(it->second.Y, b.Y);
            REAL x1 = std::max(it->second.X + it->second.Width, b.X + b.Width);
            REAL y1 = std::max(it->second.Y + it->second.Height, b.Y + b.Height);
            it->second = RectF(x0, y0, x1 - x0, y1 - y0);
        }
        if (f->unit >= 0x40000000) {
            auto oi = orphanBox.find(f->unit);
            if (oi == orphanBox.end()) {
                orphanBox[f->unit] = b;
            } else {
                REAL x0 = std::min(oi->second.X, b.X), y0 = std::min(oi->second.Y, b.Y);
                REAL x1 = std::max(oi->second.X + oi->second.Width, b.X + b.Width);
                REAL y1 = std::max(oi->second.Y + oi->second.Height, b.Y + b.Height);
                oi->second = RectF(x0, y0, x1 - x0, y1 - y0);
            }
        }
    }

    // 只有「带位图」的段才值得落框：纯矢量的孤立内容多半是矢量图案填充的瓷砖
    // （足球的六边形网格就是这样），按落框流程整块画上去会把页面糊满。
    if (!getenv("CDR_UNIT_SHAPES")) {
        for (auto it = unitBox.begin(); it != unitBox.end();) {
            if (unitImages.find(it->first) == unitImages.end()) it = unitBox.erase(it);
            else ++it;
        }
    }
    // 孤立内容段（合成段号 >= 0x40000000）里，内容严丝合缝落在页面内的，说明
    // 它本来就在页坐标里、别处已经画过一遍（拼图整幅 696.9×522.7 就是页大小），
    // 再按落框画一次就是重复上墨。只有「比页面还大一圈」的段（中秋赏月的月亮
    // 774×774 对 595×842 页）才说明坐标系不对、需要落框缩放。
    if (!getenv("CDR_UNIT_INSIDE")) {
        for (auto it = unitBox.begin(); it != unitBox.end();) {
            const RectF& b = it->second;
            const float tol = 6.0f;
            if (it->first >= 0x40000000 && b.X >= pageR.X - tol && b.Y >= pageR.Y - tol &&
                b.X + b.Width <= pageR.X + pageR.Width + tol &&
                b.Y + b.Height <= pageR.Y + pageR.Height + tol)
                it = unitBox.erase(it);
            else
                ++it;
        }
    }

    std::map<int, RectF> unitFrame;   // 段号 → 容器框（页面上真实的空框）
    std::map<int, RectF> unitSrc;     // 段号 → 内容包围盒
    std::map<int, bool> unitAsIs;     // 内容坐标本就落在页面里，按原坐标画
    std::map<int, bool> unitSkip;
    // 配到内容的容器形状本身不再绘制：Corel 里 PowerClip 的容器只显示内容，
    // 容器自己的填充（这里是一块白底）不能盖在照片上面。
    std::set<const Fig*> containerFigs;
    if (!unitBox.empty()) {
        // 页面在“内容坐标”里的范围：这个文件一页里并排放着两块展架底板，
        // 所以先把所有“页面底色块”收集起来，再按每段内容的中心判断它属于
        // 哪一块（不能用单一 pageCS，否则通栏那张会裁到另一块板上）
        std::vector<RectF> pageCsList;
        {
            double viewArea = (double)view.Width * view.Height;
            for (auto& f : painter.figs()) {
                if (f->page != pageIndex || f->unit >= 0) continue;
                if (f->kind != Fig::Shape) continue;
                RectF b;
                if (f->path.GetBounds(&b) != Ok) continue;
                if ((double)b.Width * b.Height < viewArea * 0.25) continue;
                pageCsList.push_back(b);
            }
        }
        if (pageCsList.empty()) pageCsList.push_back(pageR);
        double pageCSArea = 0.0;
        for (auto& b : pageCsList) pageCSArea = std::max(pageCSArea, (double)b.Width * b.Height);
        if (getenv("CDR_DEBUG_CLIP"))
            fprintf(stderr, "pageCs n=%d first=(%.0f,%.0f %.0fx%.0f)\n", (int)pageCsList.size(),
                    pageCsList[0].X, pageCsList[0].Y, pageCsList[0].Width, pageCsList[0].Height);
        // 候选容器：页面上没有填充、没有裁剪的“空框”（Corel 里 PowerClip 的容器）
        std::vector<const Fig*> cands;
        double minArea = (double)view.Width * view.Height * 0.012;
        for (auto& f : painter.figs()) {
            if (f->page != pageIndex || f->unit >= 0) continue;
            if (f->kind != Fig::Shape || f->hasClip) continue;
            // 容器是矩形框（Corel 的 PowerClip 框/占位框）。字形、图标这些
            // 复杂路径不是容器：这里要求顶点数很少，避免把大号数字的白色
            // 字腔当成框，把照片塞到文字区上面。圆角/带细分的矩形会有十几
            // 个顶点，所以阈值放到 24。
            if (f->path.GetPointCount() > 24) continue;
            if (f->st.stroke != 0) continue;
            if (f->st.opacity < 0.10f) continue;
            RectF b;
            if (f->path.GetBounds(&b) != Ok) continue;
            if (b.Width <= 0 || b.Height <= 0) continue;
            if ((double)b.Width * b.Height < minArea) continue;
            if (pageCSArea > 0 && (double)b.Width * b.Height > pageCSArea * 0.5) continue;
            cands.push_back(f.get());
        }
        std::vector<bool> used(cands.size(), false);
        // 内容的坐标本来就落在页面里，只需要判断它该被裁到哪个空框：
        // 按“内容落在框里的比例”从大到小全局贪心配对，一个框只用一次
        struct Pair { double r; int uid; int fi; };
        std::vector<Pair> pairs;
        for (auto& kv : unitBox) {
            const RectF& sb = kv.second;
            double sa = (double)sb.Width * sb.Height;
            if (sa <= 0) continue;
            for (size_t i = 0; i < cands.size(); ++i) {
                RectF b;
                cands[i]->path.GetBounds(&b);
                RectF ic(0, 0, 0, 0);
                if (!RectF::Intersect(ic, sb, b)) continue;
                double ia = (double)ic.Width * ic.Height;
                if (ia <= 0) continue;
                Pair pr;
                pr.r = ia / sa;
                pr.uid = kv.first;
                pr.fi = (int)i;
                pairs.push_back(pr);
            }
        }
        std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.r > b.r; });
        std::map<int, bool> doneUnit;
        for (auto& pr : pairs) {
            if (doneUnit[pr.uid] || used[pr.fi]) continue;
            if (pr.r < 0.25) continue;
            doneUnit[pr.uid] = true;
            used[pr.fi] = true;
            RectF fb;
            cands[pr.fi]->path.GetBounds(&fb);
            unitFrame[pr.uid] = fb;
            unitSrc[pr.uid] = unitBox[pr.uid];
            unitAsIs[pr.uid] = true;
            if (cands[pr.fi]->st.fill != 0)
                containerFigs.insert(cands[pr.fi]);
            if (getenv("CDR_DEBUG_CLIP"))
                fprintf(stderr, "unit %d -> frame=(%.0f,%.0f %.0fx%.0f) overlap=%.2f\n", pr.uid, fb.X,
                        fb.Y, fb.Width, fb.Height, pr.r);
        }
        // 没有空框可配的（整页通栏那张，Corel 里是直接裁到版心），
        // 退一步裁到它所在的那块展架底板，至少不糊出页面。
        // 只有“大面积内容”（通栏照片这种，占页面三成以上）才走这条兜底；
        // 小块内容找不到容器时宁可不画，也不要糊到正文上面。
        for (auto& kv : unitBox) {
            if (doneUnit[kv.first]) continue;
            RectF sb = kv.second;
            if (pageCSArea > 0 && (double)sb.Width * sb.Height < pageCSArea * 0.28) {
                if (getenv("CDR_DEBUG_CLIP"))
                    fprintf(stderr, "unit %d skipped (no container, area %.0f)\n", kv.first,
                            (double)sb.Width * sb.Height);
                continue;
            }
            // 挑包含内容中心且重叠最多的那块底板
            const RectF* bestPg = nullptr;
            double bestA = 0;
            for (auto& bg : pageCsList) {
                RectF ic(0, 0, 0, 0);
                if (!RectF::Intersect(ic, sb, bg)) continue;
                double ia = (double)ic.Width * ic.Height;
                if (ia > bestA) {
                    bestA = ia;
                    bestPg = &bg;
                }
            }
            if (!bestPg) continue;
            RectF pg(0, 0, 0, 0);
            if (!RectF::Intersect(pg, sb, *bestPg)) continue;
            if (pg.Width > 0 && pg.Height > 0) {
                unitFrame[kv.first] = pg;
                unitSrc[kv.first] = sb;
                unitAsIs[kv.first] = true;
                if (getenv("CDR_DEBUG_CLIP"))
                    fprintf(stderr, "unit %d -> page clip=(%.0f,%.0f %.0fx%.0f)\n", kv.first, pg.X,
                            pg.Y, pg.Width, pg.Height);
            }
        }
        if (getenv("CDR_DEBUG_CLIP"))
            fprintf(stderr, "units=%d decided=%d\n", (int)unitBox.size(), (int)unitFrame.size());
    }

    if (GetEnvironmentVariableW(L"CDR_DEBUG", nullptr, 0) > 0) {
        fprintf(stderr, "cdr-view: page=(%.1f,%.1f %.1fx%.1f) content=(%.1f,%.1f %.1fx%.1f) view=(%.1f,%.1f %.1fx%.1f)\n",
                pageR.X, pageR.Y, pageR.Width, pageR.Height,
                hasContent ? contentB.X : 0.f, hasContent ? contentB.Y : 0.f,
                hasContent ? contentB.Width : 0.f, hasContent ? contentB.Height : 0.f,
                view.X, view.Y, view.Width, view.Height);
        for (auto& f : painter.figs()) {
            if (f->page != pageIndex) continue;
            if (f->st.opacity < 0.999f) {
                RectF fb;
                if (f->kind == Fig::Shape) f->path.GetBounds(&fb);
                else if (f->kind == Fig::Image) fb = RectF(f->ix, f->iy, f->iw, f->ih);
                else fb = RectF(f->tx, f->ty, f->tw, f->th);
                fprintf(stderr, "cdr-lowop: kind=%c op=%.3f fill=%d bbox=(%.1f,%.1f %.1fx%.1f)\n",
                        f->kind == Fig::Shape ? 's' : f->kind == Fig::Image ? 'i' : 't',
                        f->st.opacity, f->st.fill, fb.X, fb.Y, fb.Width, fb.Height);
            }
        }
        for (auto& f : painter.figs()) {
            if (f->page != pageIndex) continue;
            RectF fb;
            if (f->kind == Fig::Shape) f->path.GetBounds(&fb);
            else if (f->kind == Fig::Image) fb = RectF(f->ix, f->iy, f->iw, f->ih);
            else fb = RectF(f->tx, f->ty, f->tw, f->th);
            if (fb.X + fb.Width > contentB.X + contentB.Width - 5)
                fprintf(stderr, "cdr-far: kind=%c op=%.3f fill=%d bbox=(%.1f,%.1f %.1fx%.1f)\n",
                        f->kind == Fig::Shape ? 's' : f->kind == Fig::Image ? 'i' : 't',
                        f->st.opacity, f->st.fill, fb.X, fb.Y, fb.Width, fb.Height);
        }
    }

    float scale = (float)((double)maxDim / std::max(view.Width, view.Height));
    int devW = (int)std::max(1.0, floor(view.Width * scale + 0.5));
    int devH = (int)std::max(1.0, floor(view.Height * scale + 0.5));

    Bitmap bmp(devW, devH, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return false;
    Graphics g(&bmp);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.Clear(Color(255, 255, 255, 255));

    Matrix m(scale, 0, 0, scale, -view.X * scale, -view.Y * scale);
    g.SetTransform(&m);

    // 容器形状裁剪：PowerClip 内容默认只按容器包围盒（矩形）裁剪；
    // 若页面上某个形状路径的包围盒与裁剪框一致（六边形、圆角等
    // 非矩形容器），改用形状路径裁剪，露出角落就没了。
    auto findClipShape = [&](const RectF& clip) -> const Fig* {
        const Fig* best = nullptr;
        for (auto& s : painter.figs()) {
            if (s->page != pageIndex || s->kind != Fig::Shape || s->hasClip) continue;
            if (s->st.opacity < 0.10f) continue;
            RectF bb;
            if (s->path.GetBounds(&bb) != Ok) continue;
            if (bb.Width <= 0 || bb.Height <= 0) continue;
            const float tol = 3.0f;
            if (fabsf(bb.X - clip.X) < tol && fabsf(bb.Y - clip.Y) < tol &&
                fabsf(bb.Width - clip.Width) < tol && fabsf(bb.Height - clip.Height) < tol) {
                if (!best || s->st.fill != 0) best = s.get(); // 优先带填充的（多为真实容器）
                if (!best) best = s.get();
            }
        }
        return best;
    };

    // orphan 段（libcdr 不认的 PowerClip）→ 容器形状。内容已在页坐标里，
    // 只需要按容器形状裁一刀。判据：libcdr 给了容器框、页面上确实有一个
    // 包围盒与之重合的形状、且内容明显溢出这个框（否则没必要裁）。
    std::map<int, const Fig*> orphanClipShape;
    if (!getenv("CDR_ORPHAN_FRAME_OFF")) {
        for (auto& kv : painter.frameHints()) {
            if (kv.first < 0x40000000) continue;
            const RectF& fr = kv.second;
            if (fr.Width <= 0 || fr.Height <= 0) continue;
            const Fig* cs = findClipShape(fr);
            if (!cs) continue;
            auto bi = orphanBox.find(kv.first);
            if (bi == orphanBox.end()) continue;
            const RectF& sb = bi->second;
            RectF ic(0, 0, 0, 0);
            if (!RectF::Intersect(ic, sb, fr)) continue;
            double fa = (double)fr.Width * fr.Height;
            double ia = (double)ic.Width * ic.Height;
            if (fa <= 0 || ia < fa * 0.5) continue;   // 内容基本不在框里 → 框认错了
            orphanClipShape[kv.first] = cs;
            if (getenv("CDR_DEBUG_CLIP"))
                fprintf(stderr, "orphan unit %d -> frame=(%.0f,%.0f %.0fx%.0f) content=(%.0f,%.0f %.0fx%.0f)\n",
                        kv.first, fr.X, fr.Y, fr.Width, fr.Height, sb.X, sb.Y, sb.Width, sb.Height);
        }
        // libcdr 没给容器框（v1100 里容器对象的 bbox 记录排在 vect 列表后面，
        // collectVect 时刻拿不到）：在页面上找一个「整个落在内容包围盒里、且比
        // 内容小得多」的形状当容器。足球的六边形网格铺满整页、容器是那个球，
        // 扇子的荷花也是同一路数。判据收紧到「框完全在内容里 + 内容至少大 4 倍」，
        // 免得把随便一个零件当成容器把内容裁光。
        double viewArea = (double)view.Width * (double)view.Height;
        for (auto& kv : orphanBox) {
            if (kv.first < 0x40000000 || orphanClipShape.count(kv.first)) continue;
            // 已经被落框流程认领的段（带位图、配到了容器框）不要插手
            if (unitFrame.count(kv.first)) continue;
            const RectF& sb = kv.second;
            double sa = (double)sb.Width * sb.Height;
            if (sa <= 0) continue;
            // 内容包围盒整个落在页面里（拼图整幅 697×523 就是页大小、中国风饮茶
            // 的小块内容也在版心内）：这不是「内容裁进容器」，别乱认容器把内容裁掉。
            {
                const float ptol = 6.0f;
                if (sb.X >= pageR.X - ptol && sb.Y >= pageR.Y - ptol &&
                    sb.X + sb.Width <= pageR.X + pageR.Width + ptol &&
                    sb.Y + sb.Height <= pageR.Y + pageR.Height + ptol)
                    continue;
            }
            const Fig* best = nullptr;
            double bestA = 0;
            for (auto& s : painter.figs()) {
                if (s->page != pageIndex || s->unit >= 0) continue;
                if (s->kind != Fig::Shape || s->hasClip) continue;
                if (s->st.opacity < 0.10f) continue;
                RectF bb;
                if (s->path.GetBounds(&bb) != Ok) continue;
                if (bb.Width <= 0 || bb.Height <= 0) continue;
                const float tol = 2.0f;
                if (bb.X < sb.X - tol || bb.Y < sb.Y - tol ||
                    bb.X + bb.Width > sb.X + sb.Width + tol ||
                    bb.Y + bb.Height > sb.Y + sb.Height + tol)
                    continue;   // 框必须整个落在内容里
                double fa = (double)bb.Width * bb.Height;
                if (fa < viewArea * 0.08) continue;   // 太小的零件不是容器
                if (fa > sa * 0.25) continue;   // 内容至少比框大 4 倍
                if (fa > bestA) { bestA = fa; best = s.get(); }
            }
            if (best) {
                orphanClipShape[kv.first] = best;
                if (getenv("CDR_DEBUG_CLIP"))
                    fprintf(stderr, "orphan unit %d -> guessed container area=%.0f content=(%.0f,%.0f %.0fx%.0f)\n",
                            kv.first, bestA, sb.X, sb.Y, sb.Width, sb.Height);
            }
        }
    }

    // 纯矢量重复图案填充（底纹）：libcdr 把花纹平铺单元吐成一个 orphan 段，
    // 但没有把它挂到任何容器的 PowerClip 上（容器只剩一块纯色底）。这里识别
    // 这种「大幅、单色、由重复小图元铺成」的 orphan 瓷砖，求出它的二维平移
    // 周期，再把瓷砖按周期复制到页面上的纯色大矩形里并按容器轮廓裁剪。
    if (!getenv("CDR_PATTERN_OFF")) {
        const double vArea = (double)view.Width * (double)view.Height;
        for (auto& kv : orphanBox) {
            const int unit = kv.first;
            if (unit < 0x40000000 || orphanClipShape.count(unit)) continue;
            if (unitImages.find(unit) != unitImages.end()) continue;
            std::vector<const Fig*> tile;
            for (auto& f : painter.figs()) {
                if (f->page == pageIndex && f->unit == unit && f->kind == Fig::Shape &&
                    !f->hasClip && f->st.fill == 1 && f->st.fillImg.empty() && f->st.stops.empty())
                    tile.push_back(f.get());
            }
            if (tile.size() < 500) continue;
            const RectF& sb = kv.second;
            if (sb.Width <= 0 || sb.Height <= 0) continue;
            if ((double)sb.Width * sb.Height < vArea * 0.08) continue;
            const Color tc = tile[0]->st.fillColor;
            bool sameColor = true;
            for (const Fig* f : tile)
                if (f->st.fillColor.GetRed() != tc.GetRed() ||
                    f->st.fillColor.GetGreen() != tc.GetGreen() ||
                    f->st.fillColor.GetBlue() != tc.GetBlue()) { sameColor = false; break; }
            if (!sameColor) continue;

            // 取尺寸较大的图元（文字/logo 标记）中心，拟合重复格点的基向量
            std::vector<PointF> marks;
            for (const Fig* f : tile) {
                RectF b;
                if (f->path.GetBounds(&b) != Ok) continue;
                if (b.Width > sb.Width * 0.008f && b.Width < sb.Width * 0.1f)
                    marks.push_back(PointF(b.X + b.Width * 0.5f, b.Y + b.Height * 0.5f));
            }
            if (marks.size() < 16) continue;
            PointF v1(0, 0), v2(0, 0);
            double d1 = 1e30, d2 = 1e30;
            for (size_t i = 1; i < marks.size(); ++i) {
                const double dx = marks[i].X - marks[0].X, dy = marks[i].Y - marks[0].Y;
                const double dd = dx * dx + dy * dy;
                if (dd > 16.0 && dd < d1) { d1 = dd; v1 = PointF((REAL)dx, (REAL)dy); }
            }
            if (d1 > 1e29) continue;
            for (size_t i = 1; i < marks.size(); ++i) {
                const double dx = marks[i].X - marks[0].X, dy = marks[i].Y - marks[0].Y;
                const double dd = dx * dx + dy * dy;
                const double cross = fabs((double)v1.X * dy - (double)v1.Y * dx);
                if (dd > 16.0 && dd < d2 && cross > sqrt(d1 * dd) * 0.2) {
                    d2 = dd; v2 = PointF((REAL)dx, (REAL)dy);
                }
            }
            if (d2 > 1e29) continue;
            auto gridSpan = [&](const PointF& v) -> int {
                const double vv = (double)v.X * v.X + (double)v.Y * v.Y;
                if (vv < 1e-6) return 0;
                double lo = 1e30, hi = -1e30;
                for (const PointF& p : marks) {
                    const double u = ((p.X - marks[0].X) * v.X + (p.Y - marks[0].Y) * v.Y) / vv;
                    lo = std::min(lo, u);
                    hi = std::max(hi, u);
                }
                int n = (int)floor(hi - lo + 0.5) + 1;
                if (n < 2) n = 2;
                if (n > 64) n = 64;
                return n;
            };
            const int n1 = gridSpan(v1), n2 = gridSpan(v2);
            const PointF P1(v1.X * n1, v1.Y * n1), P2(v2.X * n2, v2.Y * n2);

            // 容器：大块的纯色实心矩形（无描边、无渐变/图片填充）
            std::vector<const Fig*> containers;
            for (auto& s : painter.figs()) {
                if (s->page != pageIndex || s->unit >= 0) continue;
                if (s->kind != Fig::Shape || s->hasClip || s->toBack) continue;
                if (s->st.fill != 1 || s->st.stroke != 0 || !s->st.fillImg.empty() || !s->st.stops.empty())
                    continue;
                if (s->st.opacity < 0.9f) continue;
                INT pc = s->path.GetPointCount();
                if (pc < 3 || pc > 16) continue;
                RectF b;
                if (s->path.GetBounds(&b) != Ok) continue;
                const double ba = (double)b.Width * b.Height;
                if (ba < vArea * 0.03) continue;
                containers.push_back(s.get());
            }
            if (containers.empty() || containers.size() > 12) continue;

            std::vector<std::vector<std::unique_ptr<Fig>>> adds(containers.size());
            size_t totalAdds = 0;
            unsigned synthId = 0x50000000u;
            const float tcx = (sb.X + sb.X + sb.Width) * 0.5f;
            const float tcy = (sb.Y + sb.Y + sb.Height) * 0.5f;
            for (size_t ci = 0; ci < containers.size(); ++ci) {
                const Fig* cont = containers[ci];
                RectF cb;
                if (cont->path.GetBounds(&cb) != Ok) continue;
                // 让一块瓷砖的中心对准容器中心，再向四周按周期铺满
                const float baseTx = (cb.X + cb.Width * 0.5f) - tcx;
                const float baseTy = (cb.Y + cb.Height * 0.5f) - tcy;
                for (int ii = -2; ii <= 2; ++ii) {
                    for (int jj = -2; jj <= 2; ++jj) {
                        const float tx = baseTx + ii * P1.X + jj * P2.X;
                        const float ty = baseTy + ii * P1.Y + jj * P2.Y;
                        RectF tb(sb.X + tx, sb.Y + ty, sb.Width, sb.Height);
                        RectF hit(0, 0, 0, 0);
                        if (!RectF::Intersect(hit, tb, cb) || hit.Width <= 0 || hit.Height <= 0)
                            continue;
                        for (const Fig* tf : tile) {
                            RectF fb;
                            if (tf->path.GetBounds(&fb) != Ok) continue;
                            fb.X += tx; fb.Y += ty;
                            if (fb.X >= cb.X + cb.Width || fb.X + fb.Width <= cb.X ||
                                fb.Y >= cb.Y + cb.Height || fb.Y + fb.Height <= cb.Y)
                                continue;
                            std::unique_ptr<Fig> c = CloneFig(tf);
                            Matrix xm(1, 0, 0, 1, tx, ty);
                            c->path.Transform(&xm);
                            c->unit = (int)++synthId;
                            c->page = pageIndex;
                            c->hasXf = false;
                            c->hasClip = false;
                            c->toBack = false;
                            c->wmClip = nullptr;
                            c->blendIdx = -1;
                            orphanClipShape[c->unit] = cont;
                            adds[ci].push_back(std::move(c));
                            ++totalAdds;
                        }
                    }
                }
            }
            if (totalAdds == 0) continue;
            if (getenv("CDR_DEBUG_CLIP"))
                fprintf(stderr, "[pattern] unit=%d tile=%zu marks=%zu n=%dx%d period=(%.1f,%.1f)/(%.1f,%.1f) containers=%zu copies=%zu\n",
                        unit, tile.size(), marks.size(), n1, n2, P1.X, P1.Y, P2.X, P2.Y,
                        containers.size(), totalAdds);
            // 把克隆的图案图元插到各自容器图元后面，保持原有 z 序
            auto& figs = painter.figs();
            std::vector<std::unique_ptr<Fig>> rebuilt;
            rebuilt.reserve(figs.size() + totalAdds);
            for (auto& up : figs) {
                const Fig* raw = up.get();
                rebuilt.push_back(std::move(up));
                for (size_t ci = 0; ci < containers.size(); ++ci) {
                    if (containers[ci] != raw) continue;
                    for (auto& add : adds[ci]) rebuilt.push_back(std::move(add));
                    break;
                }
            }
            figs.swap(rebuilt);
        }
    }

    // 文字排版宽度：libcdr 给的文本框常常比它所在的版块宽得多（例如 553pt 的框
    // 实际排在 340pt 的海报里），按框宽排就整行冲出画面。这里找“包含文字起点、
    // 比文本框窄、且够高”的填充形状当作版块，把排版宽度收到版块右边。
    auto textWidthLimit = [&](const Fig& t) -> float {
        float w = t.tw;
        if (w <= 0) return w;
        for (auto& s : painter.figs()) {
            if (s->page != pageIndex || s->kind != Fig::Shape || s->st.fill == 0) continue;
            if (s->st.opacity < 0.10f) continue;
            RectF bb;
            if (s->path.GetBounds(&bb) != Ok) continue;
            if (bb.Width <= 0 || bb.Height <= 0) continue;
            if (bb.X > t.tx || bb.Y > t.ty) continue;
            if (bb.X + bb.Width <= t.tx || bb.Y + bb.Height <= t.ty) continue;
            if (bb.Width >= w) continue;
            if (bb.Height < t.th * 0.7f) continue;
            float cand = bb.X + bb.Width - t.tx;
            if (cand > w * 0.35f && cand < w) w = cand;
        }
        return w;
    };

    // 调试用：CDR_ONLY="9,10,11" 只画这几个图元；CDR_HIDE="12,13" 跳过这几个。
    // 排查“某个形状到底是没画、还是被盖住”时很省事。
    std::string onlyList = getenv("CDR_ONLY") ? getenv("CDR_ONLY") : "";
    std::string hideList = getenv("CDR_HIDE") ? getenv("CDR_HIDE") : "";
    auto idxInList = [](const std::string& list, int idx) {
        if (list.empty()) return false;
        size_t p = 0;
        while (p < list.size()) {
            size_t q = list.find(',', p);
            if (q == std::string::npos) q = list.size();
            std::string tok = list.substr(p, q - p);
            if (!tok.empty() && atoi(tok.c_str()) == idx) return true;
            p = q + 1;
        }
        return false;
    };
    // 绘制次序：Corel 里 PowerClip 的照片贴在展架底板上、而 logo/文字又压在
    // 照片之上。所以一旦这张页面有落框的 PowerClip 内容，就按「底板 → 内容
    // → 其余图元」三遍画，否则保持文件里的原始次序。
    gCdrPageArea = (double)view.Width * (double)view.Height;
    // 白色相框（PowerClip 容器）：一页上有 ≥4 个尺寸完全相同、纯白带描边、没有
    // 图案填充的矩形，且它们的并集覆盖页面一半以上——Corel 里这些是「把同一幅画
    // 裁进每个格子」的容器，libcdr 把它们当成实体白块画，把底下的矢量内容全盖住
    // （暗恋天使的 12 个 92×131 白框就是这样）。这里按容器处理：不画它们本身。
    std::set<const Fig*> whiteFrames;
    {
        struct WBox { const Fig* f; RectF b; };
        std::vector<WBox> whites;
        for (auto& f : painter.figs()) {
            if (f->page != pageIndex || f->unit >= 0 || f->kind != Fig::Shape) continue;
            if (f->st.fill != 1) continue;
            if (!f->st.fillImg.empty()) continue;
            Color c = f->st.fillColor;
            if (c.GetR() < 246 || c.GetG() < 246 || c.GetB() < 246) continue;
            if (f->st.opacity < 0.9f) continue;
            RectF b;
            if (f->path.GetBounds(&b) != Ok) continue;
            if (b.Width <= 0 || b.Height <= 0) continue;
            whites.push_back(WBox{f.get(), b});
        }
        if (whites.size() >= 4) {
            // 按尺寸分组，取最大的一组
            std::map<std::pair<int, int>, std::vector<WBox> > groups;
            for (auto& w : whites) {
                int gw = (int)floor(w.b.Width + 0.5), gh = (int)floor(w.b.Height + 0.5);
                if (gw <= 0 || gh <= 0) continue;
                groups[std::make_pair(gw, gh)].push_back(w);
            }
            const std::vector<WBox>* best = nullptr;
            double unionArea = 0;
            for (auto& g : groups) {
                if (g.second.size() < 4) continue;
                // 并集面积用「按行/列去重的网格」估算：直接算外接框面积
                double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
                for (auto& w : g.second) {
                    x0 = std::min(x0, (double)w.b.X);
                    y0 = std::min(y0, (double)w.b.Y);
                    x1 = std::max(x1, (double)(w.b.X + w.b.Width));
                    y1 = std::max(y1, (double)(w.b.Y + w.b.Height));
                }
                double ua = (x1 - x0) * (y1 - y0);
                if (ua > unionArea && g.second.size() > (best ? best->size() : 0)) {
                    unionArea = ua;
                    best = &g.second;
                }
            }
            if (best && gCdrPageArea > 0 && unionArea >= gCdrPageArea * 0.50 &&
                !getenv("CDR_WHITEBOX_ON")) {
                for (auto& w : *best) whiteFrames.insert(w.f);
                if (getenv("CDR_DEBUG_CLIP"))
                    fprintf(stderr, "whitebox n=%d size=%dx%d union=%.0f\n", (int)best->size(),
                            (int)floor(best->front().b.Width + 0.5),
                            (int)floor(best->front().b.Height + 0.5), unionArea);
            }
        }
    }
    struct DFig { const Fig* f; int idx; };
    std::vector<DFig> order;
    // 混合步补全用的克隆体：生命周期要覆盖整个绘制循环
    std::vector<std::unique_ptr<Fig>> blendExtra;
    auto extraFigs = &blendExtra;
    // ---------------------------------------------------------------- 倒影淡出
    // Corel 的倒影做法：把物体上下翻转的位图放在正下方，再压一条自上而下的透明渐变。
    // 位图里没有 alpha（32bpp 第 4 字节恒为 0），淡出只存在于对象效果，libcdr 取不到，
    // 于是我们把这些倒影画成了实心第四幅。这里按几何关系识别它们并补一条白色渐变。
    g_reflFadeFigs.clear();
    g_reflOn = false;
    if (!getenv("CDR_REFL_OFF")) {
        std::vector<const Fig*> imgs;
        for (auto& f : painter.figs()) {
            if (f->page != pageIndex || f->kind != Fig::Image) continue;
            if (f->iw <= 0 || f->ih <= 0) continue;
            imgs.push_back(f.get());
        }
        for (const Fig* r : imgs) {
            for (const Fig* p : imgs) {
                if (p == r || p->ih <= 0) continue;
                if (r->ih <= p->ih * 1.2) continue;                    // 倒影比面板更高
                if (fabs(p->iw - r->iw) > p->iw * 0.35) continue;      // 宽度接近
                REAL dcx = fabs((p->ix + p->iw / 2) - (r->ix + r->iw / 2));
                if (dcx > p->iw * 0.20) continue;                      // 同一条竖线上
                REAL pbot = p->iy + p->ih;
                if (r->iy < pbot - 25 || r->iy > pbot + 150) continue;  // 紧接在面板下方
                g_reflFadeFigs.insert(r);
                break;
            }
        }
        if (getenv("CDR_DEBUG_REFL"))
            fprintf(stderr, "[refl] page=%d imgs=%zu refl=%zu\n", pageIndex, imgs.size(),
                    g_reflFadeFigs.size());
        g_reflOn = !g_reflFadeFigs.empty();
    }
    // ---------------------------------------------------------------- 文字底图
    // 有些文件里，一块文字对象底下还压着一张同位图的位图（Corel 里是"文字的纹理填充"，
    // 导出 PDF 时只出字形、不出这张图）。我们照打就会把整片字区盖成米色
    // （茶叶包装的右面板整块被覆盖）。凡是位图被文本对象框住 ≥85% 的，按底图处理不画。
    g_textBackdrop.clear();
    if (!getenv("CDR_TEXBACK_OFF")) {
        // 判据：位图区域里压着 ≥8 条更小的路径图元（Corel 把文字转成了曲线），
        // 且这些图元都排在位图之后 —— 典型"文字纹理底图"，Corel 导出 PDF 时只出字形。
        auto& figsAll = painter.figs();
        const int minShapes = getenv("CDR_TEXBACK_N") ? atoi(getenv("CDR_TEXBACK_N")) : 8;
        for (size_t i = 0; i < figsAll.size(); ++i) {
            auto& f = figsAll[i];
            if (f->page != pageIndex || f->kind != Fig::Image) continue;
            if (f->iw <= 0 || f->ih <= 0) continue;
            int inside = 0;
            double areaSum = 0, maxW = 0; int ptsSum = 0;
            for (size_t j = i + 1; j < figsAll.size(); ++j) {
                auto& g = figsAll[j];
                if (g->page != pageIndex || g->kind != Fig::Shape) continue;
                RectF gb(0, 0, 0, 0);
                if (g->path.GetPointCount() < 2) continue;
                g->path.GetBounds(&gb);
                if (gb.Width <= 0 || gb.Height <= 0) continue;
                if (gb.Width > f->iw * 0.6 || gb.Height > f->ih * 0.6) continue;
                REAL cx = gb.X + gb.Width * 0.5f, cy = gb.Y + gb.Height * 0.5f;
                if (cx >= f->ix && cx <= f->ix + f->iw && cy >= f->iy && cy <= f->iy + f->ih) {
                    ++inside;
                    areaSum += (double)gb.Width * gb.Height;
                    ptsSum += g->path.GetPointCount();
                    if (gb.Width > maxW) maxW = gb.Width;
                }
            }
            double cov = areaSum / ((double)f->iw * f->ih);
            if (getenv("CDR_DEBUG_REFL"))
                fprintf(stderr, "[texback-img] idx=%zu bbox=(%.1f,%.1f %.1fx%.1f) inside=%d cov=%.2f maxW=%.2f pts=%d\n",
                        i, f->ix, f->iy, f->iw, f->ih, inside, cov, maxW, ptsSum);
            const double covMin = getenv("CDR_TEXBACK_COV") ? atof(getenv("CDR_TEXBACK_COV")) : 0.18;
            // 还要紧跟一块"同尺寸的空框"（PowerClip 空容器），这是文字纹理底图的固定结构
            bool framed = false;
            for (size_t k = i; k > 0 && k + 4 > i; --k) {
                auto& h = figsAll[k - 1];
                if (h->page != pageIndex || h->kind != Fig::Shape) continue;
                if (!(h->st.fill == 0 && !h->st.stroke)) continue;
                RectF hb(0, 0, 0, 0);
                if (h->path.GetPointCount() < 2) continue;
                h->path.GetBounds(&hb);
                if (fabs(hb.X - f->ix) <= 1.0 && fabs(hb.Y - f->iy) <= 1.0 &&
                    fabs(hb.Width - f->iw) <= 1.5 && fabs(hb.Height - f->ih) <= 1.5) { framed = true; break; }
            }
            if (!framed && !getenv("CDR_TEXBACK_FRAME_OFF")) continue;
            if (inside >= minShapes && cov >= covMin && cov <= 0.9) {
                g_textBackdrop.insert(f.get());
                if (getenv("CDR_DEBUG_REFL"))
                    fprintf(stderr, "[texback-hit] idx=%zu bbox=(%.1f,%.1f %.1fx%.1f) inside=%d\n",
                            i, f->ix, f->iy, f->iw, f->ih, inside);
            }
        }
        if (getenv("CDR_DEBUG_REFL"))
            fprintf(stderr, "[texback] page=%d skip=%zu\n", pageIndex, g_textBackdrop.size());
    }
    int drawIdx = 0;
    // Corel 的投影/羽化在文件里是一叠「同一张位图填充、位置差 0.1pt」的副本
    // （软盘.cdr：190 + 95 + 95 张 286x286 几乎重合）。Corel 按 alpha 叠加成柔边，
    // 我们逐张不透明地画完就是一坨黑。同图 + 尺寸差 2pt 以内、且这一组确实有
    // ≥8 张几乎重合时，只保留第一张（数量少的重复图形是图稿本身的内容，不能删）。
    auto stackKey = [](const Fig* f) -> std::string {
        RectF b;
        // 默认只认「位图填充」的叠；CDR_STACK_SOLID 打开后，同色纯色填充的叠
        // （Corel 的立体化/斜角会把一个方块复制成上百份微微错位的同色副本）也算
        if (f->st.fillImg.empty()) {
            if (!getenv("CDR_STACK_SOLID")) return std::string();
            if (f->st.fill != 1 || !f->st.stops.empty()) return std::string();
        }
        if (f->path.GetBounds(&b) != Ok || b.Width <= 0 || b.Height <= 0) return std::string();
        char key[128];
        if (!getenv("CDR_STACK_TIGHT")) {
            // 投影/羽化那一叠的尺寸会从 286 连续漂到 234，2pt 量化会把它拆成几十个小桶，
            // 去重逻辑就等于没生效。放宽到「同一张位图 + 中心 20pt / 尺寸 60pt 以内」算一叠。
            const double cx = b.X + b.Width / 2.0, cy = b.Y + b.Height / 2.0;
            if (f->st.fillImg.empty())
                snprintf(key, sizeof(key), "solid|%d,%d,%d|%.0f|%.0f|%.0f", (int)f->st.fillColor.GetR(),
                         (int)f->st.fillColor.GetG(), (int)f->st.fillColor.GetB(), cx / 20.0, cy / 20.0,
                         (b.Width + b.Height) / 2.0 / 60.0);
            else
                snprintf(key, sizeof(key), "%zu|%.0f|%.0f|%.0f", f->st.fillImg.size(), cx / 20.0, cy / 20.0,
                         (b.Width + b.Height) / 2.0 / 60.0);
            return std::string(key);
        }
        snprintf(key, sizeof(key), "%zu|%.0f|%.0f|%.0f|%.0f", f->st.fillImg.size(), b.X / 2.0,
                 b.Y / 2.0, b.Width / 2.0, b.Height / 2.0);
        return std::string(key);
    };
    std::map<std::string, int> stackCount;
    std::map<std::string, double> stackMin;
    if (!getenv("CDR_STACK_OFF"))
        for (auto& f : painter.figs()) {
            if (f->page != pageIndex) continue;
            std::string k = stackKey(f.get());
            if (k.empty()) continue;
            ++stackCount[k];
            RectF b;
            if (f->path.GetBounds(&b) == Ok) {
                double d = (double)b.Width + b.Height;
                auto it = stackMin.find(k);
                if (it == stackMin.end() || d < it->second) stackMin[k] = d;
            }
        }
    std::set<std::string> seenStack;
    for (auto& f : painter.figs()) {
        if (f->page != pageIndex) continue;
        if (!getenv("CDR_STACK_OFF") && f->kind == Fig::Shape &&
            (!f->st.fillImg.empty() || getenv("CDR_STACK_SOLID"))) {
            std::string k = stackKey(f.get());
            if (!k.empty() && stackCount[k] >= 8) {
                if (getenv("CDR_STACK_DEBUG"))
                    fprintf(stderr, "[stack] key=%s n=%d dup=%d\n", k.c_str(), stackCount[k],
                            (int)seenStack.count(k));
                // 试验：整叠都不画（验证这一叠到底是柔边还是实体内容）
                if (getenv("CDR_STACK_DROP")) continue;
                const char* mode = getenv("CDR_STACK_MODE");
                if (mode && strcmp(mode, "last") == 0) {
                    // 只留这一叠里最后画的那张（最上层、最可能是真正的对象本体）
                    int seen = (int)seenStack.count(k);
                    if (stackCount[k] > 1 && seen >= stackCount[k] - 1) {
                        order.push_back(DFig{f.get(), drawIdx++});
                        continue;
                    }
                    continue;
                }
                if (mode && strcmp(mode, "min") == 0) {
                    // 只留尺寸最小的一张（投影/羽化叠从大到小漂，最小那张才是本体）
                    RectF b;
                    if (f->path.GetBounds(&b) != Ok) continue;
                    double d = (double)b.Width + b.Height;
                    auto it = stackMin.find(k);
                    if (it != stackMin.end() && fabs(d - it->second) > 0.5) continue;
                    if (!seenStack.insert(k).second) continue;
                    order.push_back(DFig{f.get(), drawIdx++});
                    continue;
                }
                if (getenv("CDR_STACK_TIGHT")) {
                    if (seenStack.count(k)) continue;
                    seenStack.insert(k);
                    order.push_back(DFig{f.get(), drawIdx++});
                    continue;
                }
                {
                    // 按 1/n 的透明度把整叠叠上去：Corel 用 alpha 累积成柔边，我们这样近似
                    const int n = stackCount[k];
                    float kk = 0.45f;
                    if (const char* a = getenv("CDR_STACK_ALPHA")) kk = (float)atof(a);
                    if (n > 1) f->st.opacity *= (kk / (float)n);
                    order.push_back(DFig{f.get(), drawIdx++});
                    continue;
                }
                if (seenStack.count(k)) continue;
                seenStack.insert(k);
            }
        }
        order.push_back(DFig{f.get(), drawIdx++});
    }
    // 实验：CDR 的 z 序是否与记录顺序相反（重叠图案填充时影响极大）
    if (getenv("CDR_ORDER_REV")) std::reverse(order.begin(), order.end());
    // 水印盘（文件里排在最后、实际在底层的大色块）先画
    {
        std::vector<DFig> back;
        for (auto& d : order) if (d.f && d.f->toBack) back.push_back(d);
        if (!back.empty()) {
            std::vector<DFig> rest;
            rest.reserve(order.size());
            std::vector<DFig> front, anchored;
            for (auto& d : back) {
                if (d.f && d.f->wmClip) anchored.push_back(d);
                else front.push_back(d);
            }
            for (auto& d : order) if (!(d.f && d.f->toBack)) rest.push_back(d);
            order.clear();
            order.insert(order.end(), front.begin(), front.end());
            order.insert(order.end(), rest.begin(), rest.end());
            // 压在底板上的水印：紧跟在它的底板后面（底板 → 水印 → 其余内容）
            // 同底板的「白衬底 + 位图」要把位图放在外层（插桩后白衬底更贴近底板）
            std::stable_partition(anchored.begin(), anchored.end(), [](const DFig& d) {
                return d.f && d.f->kind == Fig::Image;
            });
            for (auto& d : anchored) {
                size_t pos = order.size();
                for (size_t i = 0; i < order.size(); ++i)
                    if (order[i].f == d.f->wmClip) { pos = i + 1; break; }
                if (pos == order.size()) pos = 0;
                order.insert(order.begin() + pos, d);
            }
            int base = 0;
            for (auto& d : order) d.idx = base++;
        }
    }
    // ---------------------------------------------------------------- 拼块占位灰
    // 一堆（≥8 个）178,178,178 的拼块 + 文件里有整张 DIB：Corel 是把照片裁进这些
    // 拼块里显示的，libcdr 只拿到占位色。这里按并集把照片贴一次、裁到拼块形状，
    // 占位灰本身不画（块与块之间的白缝就是没被裁进去的部分）。
    std::set<const Fig*> mosaicFigs;
    GraphicsPath mosaicPath;
    RectF mosaicBox;
    Bitmap* mosaicPhoto = nullptr;
    bool mosaicDrawn = false;
    if (!getenv("CDR_MOSAIC_NO")) {
        std::vector<const Fig*> grays;
        float mx0 = 1e9f, my0 = 1e9f, mx1 = -1e9f, my1 = -1e9f;
        for (auto& d : order) {
            const Fig* f = d.f;
            if (f->kind != Fig::Shape || f->st.fill != 1 || !f->st.stops.empty()) continue;
            const Color c = f->st.fillColor;
            if (c.GetRed() != 178 || c.GetGreen() != 178 || c.GetBlue() != 178) continue;
            if (f->path.GetPointCount() < 5) continue;
            RectF b;
            if (f->path.GetBounds(&b) != Ok) continue;
            grays.push_back(f);
            mx0 = std::min(mx0, b.X);
            my0 = std::min(my0, b.Y);
            mx1 = std::max(mx1, b.X + b.Width);
            my1 = std::max(my1, b.Y + b.Height);
        }
        if (grays.size() >= 8) {
            mosaicPhoto = RiffPhoto();
            if (mosaicPhoto) {
                mosaicPath.Reset();
                for (auto* f : grays) {
                    mosaicPath.AddPath(const_cast<GraphicsPath*>(&f->path), false);
                    mosaicFigs.insert(f);
                }
                mosaicBox = RectF(mx0, my0, mx1 - mx0, my1 - my0);
                if (getenv("CDR_DEBUG_CLIP"))
                    fprintf(stderr, "[mosaic] n=%zu box=(%.1f,%.1f %.1fx%.1f)\n", grays.size(),
                            mx0, my0, mx1 - mx0, my1 - my0);
            }
        }
    }
    // 实验：同色多副本的「淡色叠印」。小蚁雄兵 14 个六边形、北国雪花这类，
    // 文件里每个副本都是同一个饱和实色，Corel 显示的是大面积淡色（对象级透明度
    // 不存在于 v1100 记录里）。判据收紧：同页 ≥N 个形状用完全相同的实色填充，
    // 且它们不是渐变/图片填充，就给这组一个统一低 alpha。
    if (!getenv("CDR_PALE_OFF")) {
        double pa = 0.15;
        if (getenv("CDR_PALE_TINT")) {
            double v = atof(getenv("CDR_PALE_TINT"));
            if (v > 0 && v <= 1) pa = v;
        }
        int pmin = getenv("CDR_PALE_MIN") ? atoi(getenv("CDR_PALE_MIN")) : 10;
        std::map<unsigned long, std::vector<Fig*>> groups;
        for (auto& d : order) {
            Fig* f = const_cast<Fig*>(d.f);
            if (f->kind != Fig::Shape || f->st.fill != 1) continue;
            RectF b;
            if (f->path.GetBounds(&b) != Ok) continue;
            // 判据收紧：同色 + 同尺寸 + 单个面积够大，才当成「一大片淡色底纹」的副本组。
            // 北国风情的雪花/花瓣是同色但尺寸各异、单块很小，误命中会把整页涂淡。
            unsigned long key = ((unsigned long)f->st.fillColor.GetRed() << 24) |
                                ((unsigned long)f->st.fillColor.GetGreen() << 16) |
                                ((unsigned long)f->st.fillColor.GetBlue() << 8) |
                                (unsigned long)(((int)(b.Width * 2 + 0.5) * 131 +
                                                 (int)(b.Height * 2 + 0.5)) % 251);
            groups[key].push_back(f);
        }
        for (auto& kv : groups) {
            if ((int)kv.second.size() < pmin) continue;
            RectF b0;
            if (kv.second.front()->path.GetBounds(&b0) != Ok) continue;
            if (gCdrPageArea > 0 && b0.Width * b0.Height < gCdrPageArea * 0.02) continue;
            // 再收紧一层：整组总面积落在 30%~80% 页面、个数 12~20，才像「一大片淡色底纹」。
            // 户型图(简)/拼图 这类铺满页面或几十块拼块的组会被排除（实测它们涂淡后
            // MAD 分别从 40.2→69.5、39.9→98.8）。
            double sumA = 0;
            for (Fig* f : kv.second) {
                RectF b;
                if (f->path.GetBounds(&b) == Ok) sumA += b.Width * b.Height;
            }
            if (gCdrPageArea > 0 &&
                (sumA < gCdrPageArea * 0.30 || sumA > gCdrPageArea * 0.80)) continue;
            if ((int)kv.second.size() > 20) continue;
            for (Fig* f : kv.second) f->st.opacity = (float)pa;
            if (getenv("CDR_DEBUG_PALE"))
                fprintf(stderr, "pale rgb=0x%06lx n=%d a=%.2f size=%.1fx%.1f\n",
                        kv.first >> 8, (int)kv.second.size(), pa, b0.Width, b0.Height);
        }
    }
    // 混合步色相插值（实验）：Corel 的 Blend「颜色过渡方向=彩虹」在文件里不存每步颜色，
    // 36 个步全指向同一条 #ccffff→#ffcc99 样式，而 Corel 导出的是整圈色相。
    // 判据刻意收紧：同页内样式签名完全相同的形状 ≥8 个，才当成一组混合步。
    if (!getenv("CDR_BLEND_OFF")) {
        std::map<std::string, std::vector<Fig*>> groups;
        for (auto& d : order) {
            Fig* f = const_cast<Fig*>(d.f);
            if (f->kind != Fig::Shape) continue;
            if (f->st.stops.size() != 2) continue;
            if (!(f->st.fill == 2 || f->st.fill == 3)) continue;
            char key[128];
            snprintf(key, sizeof(key), "%lu,%lu,%lu|%lu,%lu,%lu|%.2f|%d",
                     (unsigned long)f->st.stops[0].col.GetRed(), (unsigned long)f->st.stops[0].col.GetGreen(),
                     (unsigned long)f->st.stops[0].col.GetBlue(), (unsigned long)f->st.stops[1].col.GetRed(),
                     (unsigned long)f->st.stops[1].col.GetGreen(), (unsigned long)f->st.stops[1].col.GetBlue(),
                     f->st.angle, f->st.radial ? 1 : 0);
            groups[key].push_back(f);
        }
        for (auto& kv : groups) {
            std::vector<Fig*>& v = kv.second;
            if (v.size() < 8) continue;
            // 先把同尺寸同渐变的步按「最近邻成链」串起来：蝴蝶的 4 条翅各是一串，
            // 按离中心的距离排序会把 4 串交叠在一起，色相就散了。
            struct StepInfo { Fig* f; double x, y, sx, sy; bool used; };
            std::vector<StepInfo> si;
            for (auto* f : v) {
                RectF b;
                if (f->path.GetBounds(&b) != Ok || b.Width <= 0 || b.Height <= 0) continue;
                si.push_back({f, b.X + b.Width / 2.0, b.Y + b.Height / 2.0,
                              (double)b.Width, (double)b.Height, false});
            }
            if (si.size() < 8) continue;
            double gcx = 0, gcy = 0;
            for (auto& e : si) { gcx += e.x; gcy += e.y; }
            gcx /= (double)si.size(); gcy /= (double)si.size();
            int totalAssigned = 0;
            for (size_t s = 0; s < si.size(); ++s) {
                if (si[s].used) continue;
                // 起点优先取「邻居最少」的那个（链的端头），这样链方向稳定
                size_t start = s;
                int bestDeg = 1 << 30;
                for (int pass = 0; pass < 2 && pass >= 0; ++pass) {
                    double lim = 1.9 * std::max(si[s].sx, si[s].sy);
                    for (size_t i = 0; i < si.size(); ++i) {
                        if (si[i].used) continue;
                        if (std::fabs(si[i].sx - si[s].sx) > 0.6 || std::fabs(si[i].sy - si[s].sy) > 0.6)
                            continue;
                        int deg = 0;
                        for (size_t j = 0; j < si.size(); ++j) {
                            if (j == i || si[j].used) continue;
                            double dx = si[i].x - si[j].x, dy = si[i].y - si[j].y;
                            if (dx * dx + dy * dy <= lim * lim) ++deg;
                        }
                        if (deg < bestDeg) { bestDeg = deg; start = i; }
                        if (pass == 1) break;
                    }
                    if (pass == 0) break;
                }
                std::vector<StepInfo*> chain;
                StepInfo* cur = &si[start];
                std::vector<bool> taken(si.size(), false);
                (void)taken;
                std::vector<int> inChain;
                inChain.push_back((int)(cur - &si[0]));
                si[start].used = true;
                chain.push_back(cur);
                while (true) {
                    double lim = 1.9 * std::max(cur->sx, cur->sy);
                    int ni = -1;
                    double nd = 1e18;
                    for (size_t j = 0; j < si.size(); ++j) {
                        if (si[j].used) continue;
                        if (std::fabs(si[j].sx - cur->sx) > 0.6 || std::fabs(si[j].sy - cur->sy) > 0.6)
                            continue;
                        double dx = si[j].x - cur->x, dy = si[j].y - cur->y;
                        double dd = dx * dx + dy * dy;
                        if (dd <= lim * lim && dd < nd) { nd = dd; ni = (int)j; }
                    }
                    if (ni < 0) break;
                    si[ni].used = true;
                    chain.push_back(&si[ni]);
                    cur = &si[ni];
                }
                int n = (int)chain.size();
                int minn = 3;
                if (const char* pm = getenv("CDR_BLEND_MINN")) minn = atoi(pm);
                if (n < minn) continue;
                for (int i = 0; i < n; ++i) {
                    Fig* f = chain[i]->f;
                    f->blendIdx = i;
                    f->blendN = n;
                    f->blendSeq = i;
                    f->blendChain = n;
                    // Corel 的彩虹混合：n 步覆盖 (n-1)/n 圈，步进 = -360/n 度
                    f->blendHue = -360.0 * (double)i / (double)n;
                    ++totalAssigned;
                }
                // 步数补全（试验）：文件里每条链只存了靠近翅尖的一段，Corel 是从翅根
                // 一路加密铺到翅尖的。这里用链自身 8 个点拟合圆，沿圆弧往外推（比直线
                // 外推更接近 Corel 的「沿路径混合」），并让每个补出来的步跟着切线转向。
                int extra = 10;
                if (const char* pe = getenv("CDR_BLEND_EXTRA")) extra = atoi(pe);
                if (extra > 0 && n >= 4 && extraFigs) {
                    std::vector<std::pair<double, double>> pts;
                    for (auto* c : chain) pts.push_back({c->x, c->y});
                    double d0 = (pts[0].first - gcx) * (pts[0].first - gcx) + (pts[0].second - gcy) * (pts[0].second - gcy);
                    double dN = (pts[n - 1].first - gcx) * (pts[n - 1].first - gcx) + (pts[n - 1].second - gcy) * (pts[n - 1].second - gcy);
                    // 离组心近的那头是翅根；把链统一成「翅根在前」
                    if (d0 > dN) std::reverse(pts.begin(), pts.end());
                    // Kasa 圆拟合：x²+y² + D x + E y + F = 0
                    double Sx = 0, Sy = 0, Sxx = 0, Syy = 0, Sxy = 0, Sxz = 0, Syz = 0, Sz = 0;
                    for (auto& q : pts) {
                        double x = q.first, y = q.second, z = x * x + y * y;
                        Sx += x; Sy += y; Sxx += x * x; Syy += y * y; Sxy += x * y;
                        Sxz += x * z; Syz += y * z; Sz += z;
                    }
                    double m2 = (double)pts.size();
                    double det = Sxx * (Syy * m2 - Sy * Sy) - Sxy * (Sxy * m2 - Sy * Sx) + Sx * (Sxy * Sy - Syy * Sx);
                    double Oc = 0, Ocy = 0, Rr = 0;
                    bool arc = false;
                    if (std::fabs(det) > 1e-9) {
                        double a1 = Sxz, b1 = Syz, c1 = Sz;
                        // 解 [Sxx Sxy Sx; Sxy Syy Sy; Sx Sy m] [A B C]' = [-a1 -b1 -c1]'
                        double AA[3][4] = {{Sxx, Sxy, Sx, -a1}, {Sxy, Syy, Sy, -b1}, {Sx, Sy, m2, -c1}};
                        for (int i = 0; i < 3; ++i) {
                            int piv = i;
                            for (int k = i + 1; k < 3; ++k)
                                if (std::fabs(AA[k][i]) > std::fabs(AA[piv][i])) piv = k;
                            if (std::fabs(AA[piv][i]) < 1e-12) { arc = false; break; }
                            if (piv != i) for (int j = 0; j < 4; ++j) std::swap(AA[i][j], AA[piv][j]);
                            for (int k = 0; k < 3; ++k) {
                                if (k == i) continue;
                                double f = AA[k][i] / AA[i][i];
                                for (int j = i; j < 4; ++j) AA[k][j] -= f * AA[i][j];
                            }
                        }
                        double A = AA[0][3] / AA[0][0], B = AA[1][3] / AA[1][1], C = AA[2][3] / AA[2][2];
                        Oc = -A * 0.5; Ocy = -B * 0.5;
                        double r2 = Oc * Oc + Ocy * Ocy - C;
                        if (r2 > 0) { Rr = sqrt(r2); arc = Rr < 1e5; }
                    }
                    // 补完之后的整条链才是 Corel 眼里的 n 步：色相要按总步数重排，
                    // 否则 4 步的链每步会转 90°，彩虹直接打乱。
                    for (int i = 0; i < n; ++i)
                        chain[i]->f->blendHue = -360.0 * (double)(i + extra) / (double)(n + extra);
                    double th0 = arc ? atan2(pts[0].second - Ocy, pts[0].first - Oc) : 0.0;
                    double th1 = arc ? atan2(pts[1].second - Ocy, pts[1].first - Oc) : 0.0;
                    double dth = arc ? (th1 - th0) : 0.0;
                    while (dth > 3.141592653589793) dth -= 2 * 3.141592653589793;
                    while (dth < -3.141592653589793) dth += 2 * 3.141592653589793;
                    if (getenv("CDR_DEBUG_BLEND"))
                        fprintf(stderr, "[blend-extra] n=%d R=%.1f O=(%.1f,%.1f) dth=%.3f arc=%d extra=%d\n",
                                n, Rr, Oc, Ocy, dth, arc ? 1 : 0, extra);
                    for (int j = 1; j <= extra; ++j) {
                        double tx, ty;
                        if (arc) {
                            double th = th0 - dth * j;
                            tx = Oc + Rr * cos(th);
                            ty = Ocy + Rr * sin(th);
                        } else {
                            tx = pts[0].first + (pts[0].first - pts[1].first) * j;
                            ty = pts[0].second + (pts[0].second - pts[1].second) * j;
                        }
                        std::unique_ptr<Fig> cl = CloneFig(chain[0]->f);
                        Matrix mm;
                        mm.Translate((REAL)(tx - pts[0].first), (REAL)(ty - pts[0].second));
                        cl->path.Transform(&mm);
                        if (arc) {
                            Matrix rm;
                            rm.RotateAt((REAL)(-dth * j * 180.0 / 3.141592653589793), PointF((REAL)tx, (REAL)ty));
                            cl->path.Transform(&rm);
                        }
                        cl->blendIdx = j;
                        cl->blendChain = n;
                        cl->blendHue = -360.0 * (double)(extra - j) / (double)(n + extra);
                        extraFigs->push_back(std::move(cl));
                    }
                    // 试验：把这条弧按垂直方向复制成若干排（Corel 的翅膀是几排扇贝叠出来的，
                    // 文件里只存一排）。行距取链自身步距的 0.9 倍，色相跟随原步。
                    int rows = 1; double rowK = 0.40;
                    if (const char* pr = getenv("CDR_BLEND_ROWS")) rows = atoi(pr);
                    if (const char* pk2 = getenv("CDR_BLEND_ROWK")) rowK = atof(pk2);
                    if (rows > 0) {
                        double ddx = pts[1].first - pts[0].first, ddy = pts[1].second - pts[0].second;
                        double len = sqrt(ddx * ddx + ddy * ddy);
                        if (len > 1e-6) {
                            double ux = -ddy / len, uy = ddx / len; // 法向
                            for (int rr = 1; rr <= rows; ++rr) {
                                for (int i = 0; i < n; ++i) {
                                    std::unique_ptr<Fig> cl = CloneFig(chain[i]->f);
                                    Matrix mm;
                                    mm.Translate((REAL)(ux * len * rowK * rr), (REAL)(uy * len * rowK * rr));
                                    cl->path.Transform(&mm);
                                    cl->blendIdx = 0;
                                    cl->blendChain = n;
                                    cl->blendHue = chain[i]->f->blendHue;
                                    extraFigs->push_back(std::move(cl));
                                }
                            }
                        }
                    }
                }
            }
            if (getenv("CDR_DEBUG_BLEND"))
                fprintf(stderr, "[blend] group=%s n=%d assigned=%d\n", kv.first.c_str(),
                        (int)si.size(), totalAssigned);
            // 试验：把整组混合步朝组心收拢（Corel 的步是沿混合路径排布的，文件里存的是
            // 「还没被收进路径」的原始位置，表现为几条带子甩到画面四角）。
            if (const char* pk = getenv("CDR_BLEND_K")) {
                double k2 = atof(pk);
                double gx = 0, gy = 0;
                int cnt = 0;
                for (auto& e : si) { gx += e.x; gy += e.y; ++cnt; }
                if (cnt) { gx /= cnt; gy /= cnt; }
                for (auto& e : si) {
                    if (e.f->blendIdx < 0) continue;
                    Matrix mm;
                    mm.Translate((REAL)((gx - e.x) * (1.0 - k2)), (REAL)((gy - e.y) * (1.0 - k2)));
                    e.f->path.Transform(&mm);
                }
            }
        }
    }
    // 补出来的混合步先画（压在原步下面，翅根那段本来就在里面）
    for (auto& e : blendExtra) order.push_back(DFig{e.get(), -1});
    // 端点对混合展开（Blend「两个同形对象之间」）：Corel 只存首尾两步，中间步是运行时按
    // 步数等分生成的，文件里没有。这里对「同点序 + 同尺寸 + 两色不同 + 无对象变换」的一对
    // 形状做等距展开，步数按「间隙 / 自身厚度」推算（相邻步贴边，这正是条纹类底纹的做法）。
    if (!getenv("CDR_BLEND_PAIR_OFF")) {
        std::map<std::string, std::vector<Fig*>> pg;
        for (auto& d : order) {
            const Fig* fc = d.f;
            if (fc->kind != Fig::Shape) continue;
            if (fc->hasXf) continue;
            INT pc0 = fc->path.GetPointCount();
            if (pc0 < 3) continue;
            RectF b;
            if (fc->path.GetBounds(&b) != Ok) continue;
            if (b.Width < 1.0 || b.Height < 1.0) continue;
            char key[96];
            snprintf(key, sizeof(key), "%d|%.1f|%.1f", (int)pc0, b.Width, b.Height);
            pg[key].push_back(const_cast<Fig*>(fc));
        }
        std::map<const Fig*, std::vector<Fig*>> extras;
        for (auto& kv : pg) {
            auto& v = kv.second;
            if (v.size() != 2) continue;
            Fig* A = v[0];
            Fig* B = v[1];
            RectF ba, bb;
            A->path.GetBounds(&ba);
            B->path.GetBounds(&bb);
            double dx = bb.X - ba.X, dy = bb.Y - ba.Y;
            double dist = std::max(fabs(dx), fabs(dy));
            double pitch = fabs(dx) >= fabs(dy) ? ba.Width : ba.Height;
            if (pitch < 1.0 || dist < pitch * 1.2) continue;
            // 收紧判据：这条规则真正的用武之地是「整页条纹底纹」——两个视同页面宽/高的同形块。
            // 否则很容易把图稿里两个同尺寸的重复图形误当成混合首尾步（妈妈说 10.9→30.4 就是误触发）。
            double spanW = (double)view.Width, spanH = (double)view.Height;
            bool pageWide = ba.Width >= spanW * 0.7 || ba.Height >= spanH * 0.7;
            double axisLen = fabs(dx) >= fabs(dy) ? spanW : spanH;
            if (!pageWide || dist < axisLen * 0.5) continue;
            double gapK = 1.5;
            if (const char* gk = getenv("CDR_BLEND_PAIR_GAP")) gapK = atof(gk);
            if (gapK < 0.5) gapK = 0.5;
            int N = (int)(dist / (pitch * gapK) + 0.5) + 1;
            if (N < 3) continue;
            if (N > 400) continue;
            auto colOf = [](const Fig* f) -> Color {
                // 有对象自带色参时优先用它：挂在 props 上的渐变列表是全页共享的，
                // 不能代表这一对端点对象真正该用的颜色。
                if (f->st.hasAttrCol) return f->st.attrA;
                if (!f->st.stops.empty()) return f->st.stops.front().col;
                return f->st.fillColor;
            };
            Color ca = colOf(A), cb = colOf(B);
            if (ca.GetRed() == cb.GetRed() && ca.GetGreen() == cb.GetGreen() && ca.GetBlue() == cb.GetBlue())
                continue;
            INT pc = A->path.GetPointCount();
            std::vector<PointF> pa((size_t)pc);
            A->path.GetPathPoints(pa.data(), pc);
            std::vector<Fig*> made;
            for (int k = 1; k <= N - 2; ++k) {
                double t = (double)k / (double)(N - 1);
                Fig* e = new Fig();
                e->kind = Fig::Shape;
                e->page = pageIndex;
                e->st = A->st;
                e->st.fill = 1;
                e->st.stops.clear();
                e->st.fillColor = Color(255,
                                        (BYTE)(ca.GetRed() + (cb.GetRed() - ca.GetRed()) * t + 0.5),
                                        (BYTE)(ca.GetGreen() + (cb.GetGreen() - ca.GetGreen()) * t + 0.5),
                                        (BYTE)(ca.GetBlue() + (cb.GetBlue() - ca.GetBlue()) * t + 0.5));
                e->unit = A->unit;
                e->path.StartFigure();
                for (INT i = 0; i + 1 < pc; ++i) {
                    e->path.AddLine((float)(pa[(size_t)i].X + dx * t), (float)(pa[(size_t)i].Y + dy * t),
                                    (float)(pa[(size_t)i + 1].X + dx * t), (float)(pa[(size_t)i + 1].Y + dy * t));
                }
                made.push_back(e);
                painter.figs().emplace_back(e);
            }
            if (!made.empty()) extras[A] = made;
            if (getenv("CDR_DEBUG_BLEND"))
                fprintf(stderr, "[blend-pair] n=%d dx=%.1f dy=%.1f pitch=%.1f\n", N, dx, dy, pitch);
        }
        if (!extras.empty()) {
            std::vector<DFig> o2;
            for (auto& d : order) {
                o2.push_back(d);
                auto it = extras.find(d.f);
                if (it != extras.end())
                    for (auto* e : it->second) o2.push_back(DFig{e, -1});
            }
            order.swap(o2);
        }
    }
    if (!unitFrame.empty()) {
        std::vector<DFig> A, B, C;
        double viewArea = (double)view.Width * (double)view.Height;
        for (auto& d : order) {
            if (d.f->unit >= 0) {
                B.push_back(d);
                continue;
            }
            RectF b;
            double a = 0;
            if (d.f->kind == Fig::Shape && d.f->path.GetBounds(&b) == Ok)
                a = (double)b.Width * b.Height;
            if (a >= viewArea * 0.25) A.push_back(d);
            else C.push_back(d);
        }
        order.clear();
        order.insert(order.end(), A.begin(), A.end());
        order.insert(order.end(), B.begin(), B.end());
        order.insert(order.end(), C.begin(), C.end());
    }

    // 照片槽：Corel 把照片放进的无填充/白底相框形状（圆角矩形等），包围盒整个
    // 落在照片框内、比方框小一截（20%~95% 面积），记录色是白色系。
    // 排除深色/杂色形状，免得把旁边的底板或装饰块当成槽。
    auto findWhiteSlot = [&](const RectF& box, const Fig* self, RectF& outBox) -> const Fig* {
        if (box.Width <= 0 || box.Height <= 0) return nullptr;
        const double boxArea = (double)box.Width * (double)box.Height;
        const Fig* best = nullptr;
        double bestA = 0;
        for (auto& s : painter.figs()) {
            if (s->page != pageIndex || s->kind != Fig::Shape || s->hasClip || s->unit >= 0) continue;
            if (s->st.stroke != 0 || s->st.opacity < 0.9f || !s->st.stops.empty()) continue;
            if (s->st.fill != 0 && s->st.fill != 1) continue;
            const Color sc = s->st.fillColor;
            if (sc.GetRed() < 240 || sc.GetGreen() < 240 || sc.GetBlue() < 240) continue;
            RectF bb;
            if (s->path.GetBounds(&bb) != Ok || bb.Width <= 0 || bb.Height <= 0) continue;
            const float tol = 2.0f;
            if (bb.X < box.X - tol || bb.Y < box.Y - tol ||
                bb.X + bb.Width > box.X + box.Width + tol ||
                bb.Y + bb.Height > box.Y + box.Height + tol) continue;
            const double ba = (double)bb.Width * (double)bb.Height;
            if (ba < boxArea * 0.2 || ba > boxArea * 0.95) continue;
            // 已属于别的照片（包围盒与另一张图的框重合）的槽不算
            bool taken = false;
            for (auto& o : painter.figs()) {
                if (o.get() == self || o->page != pageIndex || o->kind != Fig::Image) continue;
                RectF ob;
                if (o->hasClip && o->clip.Width > 0 && o->clip.Height > 0) ob = o->clip;
                else if (o->iw > 0 && o->ih > 0) ob = RectF(o->ix, o->iy, o->iw, o->ih);
                else continue;
                if (fabsf(ob.X - bb.X) < tol && fabsf(ob.Y - bb.Y) < tol &&
                    fabsf(ob.Width - bb.Width) < tol && fabsf(ob.Height - bb.Height) < tol) { taken = true; break; }
            }
            if (taken) continue;
            if (ba > bestA) { bestA = ba; best = s.get(); outBox = bb; }
        }
        return best;
    };

    // 真实 PowerClip 嵌入框：libcdr 把「图片 + 圆角框」拆成同一位置的一对图元（unit=-1、
    // 没有 clip），图片按自身原始落位画得比框大，Corel 里则是把图片裁进嵌入框（只露框内
    // 那一块，不缩放）。例：同一页的圆角白框/蓝底圆角横幅里嵌着产品场景大图。
    // 判据：框是无描边的圆角矩形、和图片大小同一量级、图片中心落在框内、至少有 45% 面积
    // 在框内，且图片至少有一边溢出到框外；同包围盒的那个拆出来的“假框”跳过不认。
    std::map<const Fig*, const Fig*> embedFrame;
    std::set<const Fig*> embedArtifacts;
    if (!getenv("CDR_EMBED_FRAME_OFF")) {
        const float etol = 2.0f;
        auto sameRect = [&](const RectF& a, const RectF& b) {
            return fabsf(a.X - b.X) < etol && fabsf(a.Y - b.Y) < etol &&
                   fabsf(a.Width - b.Width) < etol && fabsf(a.Height - b.Height) < etol;
        };
        for (auto& f : painter.figs()) {
            if (!f || f->page != pageIndex || f->kind != Fig::Image || f->unit >= 0) continue;
            if (f->img.empty() || f->iw <= 0 || f->ih <= 0) continue;
            // 已经有 libcdr 裁剪框的（含刘萍展架/铰链板等已验证过的 cover 落框）不动；
            // 有独立白底相框槽的走原来的槽重定向逻辑。
            if (f->hasClip) continue;
            const RectF ib(f->ix, f->iy, f->iw, f->ih);
            const double ia = (double)ib.Width * ib.Height;
            if (ia <= 0) continue;
            RectF probeSlot{};
            if (findWhiteSlot(ib, f.get(), probeSlot)) continue;
            const Fig* sameBoxShape = findClipShape(ib);
            // 与图同框的实心形状是图自己的背景卡片（比如二维码的白色底板），
            // 候选框若整个落在它里面，就只是卡片上的装饰/占位，不是嵌入裁剪框。
            RectF cardBg{};
            const bool hasCardBg = sameBoxShape && sameBoxShape->st.fill != 0 &&
                                   sameBoxShape->path.GetBounds(&cardBg) == Ok &&
                                   cardBg.Width > 0 && cardBg.Height > 0;
            const float icx = ib.X + ib.Width * 0.5f;
            const float icy = ib.Y + ib.Height * 0.5f;
            const Fig* bestFrame = nullptr;
            RectF bestBb{};
            double bestScore = -1.0;
            for (auto& s : painter.figs()) {
                if (s.get() == f.get() || s->page != pageIndex || s->kind != Fig::Shape ||
                    s->unit >= 0 || s->hasClip)
                    continue;
                if (s->st.stroke != 0 || s->st.opacity < 0.9f || !s->st.stops.empty()) continue;
                if (s->path.GetPointCount() > 24) continue;   // 圆角框，不是复杂装饰/文字
                RectF bb;
                if (s->path.GetBounds(&bb) != Ok || bb.Width <= 0 || bb.Height <= 0) continue;
                if (sameRect(bb, ib)) continue;               // 与图同框的 libcdr 拆件，不是真框
                if (hasCardBg && bb.X >= cardBg.X - etol && bb.Y >= cardBg.Y - etol &&
                    bb.X + bb.Width <= cardBg.X + cardBg.Width + etol &&
                    bb.Y + bb.Height <= cardBg.Y + cardBg.Height + etol)
                    continue;                                 // 落在图自带背景卡片里，不是裁剪框
                const double fa = (double)bb.Width * bb.Height;
                if (fa < ia * 0.15 || fa > ia * 2.5) continue; // 太大是底板/卡片，太小是零件
                if (icx < bb.X - etol || icx > bb.X + bb.Width + etol ||
                    icy < bb.Y - etol || icy > bb.Y + bb.Height + etol)
                    continue;                                 // 图中心不在框里
                RectF ov(0, 0, 0, 0);
                if (!RectF::Intersect(ov, ib, bb)) continue;
                const double oa = (double)ov.Width * ov.Height;
                if (oa < ia * 0.45) continue;                 // 至少 45% 面积落在框里
                const bool extends = ib.X < bb.X - etol || ib.Y < bb.Y - etol ||
                                     ib.X + ib.Width > bb.X + bb.Width + etol ||
                                     ib.Y + ib.Height > bb.Y + bb.Height + etol;
                if (!extends) continue;                       // 图整个已在框内，不用裁
                if (oa > bestScore) {
                    bestScore = oa;
                    bestFrame = s.get();
                    bestBb = bb;
                }
            }
            if (!bestFrame) continue;
            embedFrame[f.get()] = bestFrame;
            if (sameBoxShape && sameBoxShape != bestFrame) {
                if (sameBoxShape->st.fill != 0) embedArtifacts.insert(sameBoxShape);
                // 与图同框的透明圆角拆件也不画
                if (sameBoxShape->st.fill == 0 && sameBoxShape->st.stroke == 0)
                    embedArtifacts.insert(sameBoxShape);
            }
            if (getenv("CDR_DEBUG_CLIP"))
                fprintf(stderr, "embed-frame: img=(%.1f,%.1f %.1fx%.1f) -> frame=(%.1f,%.1f %.1fx%.1f) overlap=%.2f\n",
                        ib.X, ib.Y, ib.Width, ib.Height, bestBb.X, bestBb.Y, bestBb.Width,
                        bestBb.Height, bestScore / ia);
        }
        for (const Fig* a : embedArtifacts) containerFigs.insert(a);
    }

    // 预扫：被 libcdr 错配成「黑/白外框」的裁剪图，若框内有独立的白底相框槽，外框只是
    // 容器，不参与绘制（外框排在图片前面，必须画之前就认出来）
    for (auto& d : order) {
        const Fig* f = d.f;
        if (!f || f->page != pageIndex || f->kind != Fig::Image || f->img.empty()) continue;
        RectF box;
        if (f->hasClip && f->clip.Width > 0 && f->clip.Height > 0) box = f->clip;
        else if (f->iw > 0 && f->ih > 0) box = RectF(f->ix, f->iy, f->iw, f->ih);
        else continue;
        RectF sb{};
        if (!findWhiteSlot(box, f, sb)) continue;
        if (const Fig* cs = findClipShape(box)) containerFigs.insert(cs);
    }

    for (auto& d : order) {
        const Fig* f = d.f;
        if (f->page != pageIndex) continue;
        int myIdx = d.idx;
        if (!onlyList.empty() && !idxInList(onlyList, myIdx)) continue;
        if (idxInList(hideList, myIdx)) continue;
        if (containerFigs.count(f)) continue; // 容器形状让位给照片
        if (whiteFrames.count(f)) continue;   // 白色 PowerClip 相框：露出底下的内容
        if (!mosaicFigs.empty() && mosaicFigs.count(f)) {
            if (mosaicPhoto && !mosaicDrawn) {
                mosaicDrawn = true;
                GraphicsState gsm = g.Save();
                g.SetClip(&mosaicPath, CombineModeReplace);
                g.DrawImage(mosaicPhoto, mosaicBox);
                g.Restore(gsm);
            }
            continue;   // 占位灰不画
        }
        // 图片没带裁剪框、但页面上有与之完全重合的容器形状（CorelDRAW 里
        // “把图片放进框”的老做法），按容器形状裁一刀，否则图片四角会糊出框外
        RectF effectiveClip;
        const Fig* clipShape = nullptr;
        bool slotRedirect = false;
        bool embedClipped = false;
        RectF slotDest{};
        auto efi = embedFrame.find(f);
        if (efi != embedFrame.end()) {
            // 图片裁进真实嵌入框：保持原始落位，只按框（含圆角路径）裁，不缩放
            clipShape = efi->second;
            if (clipShape->path.GetBounds(&effectiveClip) != Ok) {
                clipShape = nullptr;
            } else {
                embedClipped = true;
            }
        }
        if (!embedClipped) {
            if (f->hasClip) {
                effectiveClip = f->clip;
                clipShape = findClipShape(f->clip);
            } else if (f->kind == Fig::Image && f->iw > 0 && f->ih > 0) {
                RectF ib(f->ix, f->iy, f->iw, f->ih);
                clipShape = findClipShape(ib);
                if (clipShape) effectiveClip = ib;
            }
        }
        // libcdr 有时把「PowerClip 外框」（黑底/白底大矩形）当裁剪框或图元框，而 Corel
        // 真正把照片 cover 铺进页面上那个独立的相框槽（家具协会楼体照、刘萍展架的
        // 冰箱图和楼体图）。找到槽就改按槽落框、按原图比例裁切，旧外框形状隐藏。
        if (!embedClipped && f->kind == Fig::Image && !f->img.empty()) {
            RectF box;
            bool haveBox = false;
            if (f->hasClip && f->clip.Width > 0 && f->clip.Height > 0) { box = f->clip; haveBox = true; }
            else if (f->iw > 0 && f->ih > 0) { box = RectF(f->ix, f->iy, f->iw, f->ih); haveBox = true; }
            RectF slotBox{};
            const Fig* slot = haveBox ? findWhiteSlot(box, f, slotBox) : nullptr;
            if (slot) {
                const Fig* oldClipShape = f->hasClip ? clipShape : findClipShape(box);
                effectiveClip = slotBox;
                clipShape = slot;
                if (oldClipShape) containerFigs.insert(oldClipShape);   // 旧外框是容器，不画
                if (Bitmap* nb = DecodeCdrImage(f->img)) {
                    const double nw = (double)nb->GetWidth(), nh = (double)nb->GetHeight();
                    delete nb;
                    if (f->iw > slotBox.Width * 1.05f && f->ih > slotBox.Height * 1.05f) {
                        // 原图落位本身就比槽大（PowerClip 内容不缩放，只露槽内一块），
                        // 按原落位裁切，不要重新 cover 缩放（刘萍展架楼体/冰箱照）
                        slotDest = RectF(f->ix, f->iy, f->iw, f->ih);
                        slotRedirect = true;
                    } else if (nw > 0 && nh > 0) {
                        const double sc = std::max((double)slotBox.Width / nw, (double)slotBox.Height / nh);
                        const double dw = nw * sc, dh = nh * sc;
                        slotDest = RectF((float)(slotBox.X + (slotBox.Width - dw) * 0.5),
                                         (float)(slotBox.Y + (slotBox.Height - dh) * 0.5),
                                         (float)dw, (float)dh);
                        slotRedirect = true;
                    }
                }
                if (getenv("CDR_DEBUG_CLIP"))
                    fprintf(stderr, "img-slot: image bbox=(%.1f,%.1f %.1fx%.1f) -> slot=(%.1f,%.1f %.1fx%.1f) dest=(%.1f,%.1f %.1fx%.1f)\n",
                            f->ix, f->iy, f->iw, f->ih, slotBox.X, slotBox.Y, slotBox.Width, slotBox.Height,
                            slotDest.X, slotDest.Y, slotDest.Width, slotDest.Height);
            }
        }
        bool clipped = f->hasClip || clipShape != nullptr;
        // orphan 段：内容已在页坐标里，只按容器形状裁，不走 cover 落框
        bool orphanClip = false;
        if (f->unit >= 0x40000000) {
            auto oi = orphanClipShape.find(f->unit);
            if (oi != orphanClipShape.end()) {
                clipShape = oi->second;
                oi->second->path.GetBounds(&effectiveClip);
                clipped = true;
                orphanClip = true;
            }
        }
        // PowerClip 内容：按落框结果先裁后缩放
        bool inUnit = false;
        RectF unitR;
        float unitS = 1, unitDx = 0, unitDy = 0;
        if (f->unit >= 0 && !orphanClip) {
            // PowerClip 内容：一律按容器框「cover 缩放 + 裁到框内」来画。
            // 框优先用 libcdr 给的裁剪框；没有就用渲染侧配出来的容器框。
            RectF fb;
            bool haveFb = false;
            auto fi = unitFrame.find(f->unit);
            if (fi != unitFrame.end() && fi->second.Width > 0 && fi->second.Height > 0) {
                fb = fi->second;
                haveFb = true;
            }
            // 渲染侧没配到框时，才用 libcdr 给的裁剪框；而且要求它不比这段
            // 内容大太多——这个文件里 libcdr 会把上一段内容的画布当成下一段
            // 的容器框，直接信它会把小图放大到正文上。
            if (!haveFb && f->hasClip && f->clip.Width > 0 && f->clip.Height > 0) {
                auto si0 = unitBox.find(f->unit);
                const double ca = si0 != unitBox.end()
                                      ? (double)si0->second.Width * si0->second.Height : 0.0;
                const double fa = (double)f->clip.Width * f->clip.Height;
                if (ca <= 0.0 || fa <= ca * 3.0) {
                    fb = f->clip;
                    haveFb = true;
                }
            }
            if (!haveFb) continue;   // 没框不画，免得更乱
            auto si = unitBox.find(f->unit);
            if (si != unitBox.end() && si->second.Width > 0 && si->second.Height > 0) {
                // 默认 cover（缩到填满容器框再裁）；CDR_UNIT_FIT 时改为 fit（整段内容
                // 完整落进框内、居中留白），用来核对 Corel 的图块是铺满还是整图缩放
                if (getenv("CDR_UNIT_FIT")) {
                    unitS = std::min((float)fb.Width / si->second.Width,
                                     (float)fb.Height / si->second.Height);
                    unitDx = (float)(fb.X + fb.Width / 2 - si->second.Width * unitS / 2) -
                             (float)si->second.X * unitS;
                    unitDy = (float)(fb.Y + fb.Height / 2 - si->second.Height * unitS / 2) -
                             (float)si->second.Y * unitS;
                } else if (getenv("CDR_UNIT_RAW") ||
                           (si->second.Width > fb.Width + 0.5 && si->second.Height > fb.Height + 0.5)) {
                    // 内容既比容器宽又比容器高：这是「大图裁进小窗」，CorelDRAW 里内容
                    // 不缩放、只让容器框当窗口露一块（安徽省家具协会第 1 页那张玻璃楼
                    // 就是 477x413 裁进 397x187，套 cover 会把楼放大到 M 占满画面）。
                    unitS = 1.0f;
                    unitDx = 0;
                    unitDy = 0;
                } else {
                    unitS = std::max((float)fb.Width / si->second.Width,
                                     (float)fb.Height / si->second.Height);
                    unitDx = (float)fb.X - (float)si->second.X * unitS;
                    unitDy = (float)fb.Y - (float)si->second.Y * unitS;
                }
            }
            unitR = fb;
            inUnit = true;
            clipped = false;   // 内容用 DrawImageClippedAt/变换自己裁
        }
        // PowerClip 裁剪：内容只在容器框内可见（SetClip 按当前世界变换
        // 记录区域，Save/Restore 保证不影响后续图元）
        if (getenv("CDR_DEBUG_CLIP") && f->unit >= 0)
            fprintf(stderr, "draw unit=%d kind=%c hasClip=%d asIs=%d inUnit=%d clip=(%.1f,%.1f %.1fx%.1f)\n",
                    f->unit, f->kind == Fig::Shape ? 's' : f->kind == Fig::Image ? 'i' : 't',
                    f->hasClip ? 1 : 0, unitAsIs[f->unit] ? 1 : 0, inUnit ? 1 : 0,
                    unitR.X, unitR.Y, unitR.Width, unitR.Height);
        GraphicsState gs = (clipped || f->hasXf || inUnit || f->wmClip) ? g.Save() : GraphicsState();
        const bool unitImage = (inUnit && f->kind == Fig::Image);
        if (f->wmClip) {
            // 半透明大水印裁在底板轮廓内（Corel 里它不出底板边）
            GraphicsPath* wp = const_cast<Fig*>(f->wmClip)->path.Clone();
            if (wp) {
                wp->SetFillMode(FillModeWinding);
                g.SetClip(wp, CombineModeIntersect);
                delete wp;
            }
        }
        if (inUnit && !unitImage) {
            g.SetClip(unitR, CombineModeIntersect);
        } else if (!inUnit && clipped) {
            if (clipShape) {
                GraphicsPath* cp = clipShape->path.Clone();
                if (cp) {
                    cp->SetFillMode(FillModeWinding);
                    g.SetClip(cp, CombineModeIntersect);
                    delete cp;
                } else {
                    g.SetClip(effectiveClip, CombineModeIntersect);
                }
            } else {
                g.SetClip(effectiveClip, CombineModeIntersect);
            }
        }
        // PowerClip 内容自成坐标时，把内容整体缩放/平移铺进容器框。图片不参与
        // 这一步（它自己按目标矩形画），形状和文字则靠变换 + 上面的裁剪落位。
        if (inUnit && !unitImage) {
            Matrix xm(unitS, 0, 0, unitS, unitDx, unitDy);
            g.MultiplyTransform(&xm);
        } else if (!inUnit && f->hasXf) {
            Matrix xm(f->xfS, 0, 0, f->xfS, f->xfDx, f->xfDy);
            g.MultiplyTransform(&xm);
        }
        const Fig& fref = *f;
        switch (f->kind) {
            case Fig::Shape: DrawShapeFig(g, const_cast<Fig&>(fref)); break;
            case Fig::Image:
                if (getenv("CDR_DEBUG_CLIP"))
                    fprintf(stderr, "img-choose unitImage=%d slot=%d hero=%.2f clipped=%d clipw=%.1f iw=%.1f\n",
                            unitImage ? 1 : 0, slotRedirect ? 1 : 0, f->heroDim, clipped ? 1 : 0,
                            effectiveClip.Width, f->iw);
                // PowerClip 容器内的图片按容器框 cover 居中显示（否则只有原始尺寸
                // 的左上角露在框里，看起来像没嵌入）
                if (unitImage) {
                    RectF dest((float)f->ix * unitS + unitDx, (float)f->iy * unitS + unitDy,
                               (float)f->iw * unitS, (float)f->ih * unitS);
                    if (getenv("CDR_DEBUG_CLIP"))
                        fprintf(stderr,
                                "unitimg unit=%d box=(%.1f,%.1f %.1fx%.1f) S=%.3f dest=(%.1f,%.1f %.1fx%.1f) clip=(%.1f,%.1f %.1fx%.1f)\n",
                                f->unit, f->ix, f->iy, f->iw, f->ih, unitS, dest.X, dest.Y,
                                dest.Width, dest.Height, unitR.X, unitR.Y, unitR.Width, unitR.Height);
                    DrawImageClippedAt(g, *f, dest, unitR);
                } else if (slotRedirect)
                    DrawImageClippedAt(g, *f, slotDest, effectiveClip);
                else if (embedClipped)
                    DrawImageClippedAt(g, *f, RectF(f->ix, f->iy, f->iw, f->ih), effectiveClip);
                else if (f->heroAnchor && effectiveClip.Width > 0 && effectiveClip.Height > 0)
                {
                    // 左对齐铺满裁剪窗（Corel 里 PowerClip 内容是左上对齐裁切）
                    const float hs = std::max(effectiveClip.Width / f->iw, effectiveClip.Height / f->ih);
                    RectF hd(effectiveClip.X, effectiveClip.Y + (effectiveClip.Height - f->ih * hs) * 0.5f,
                             f->iw * hs, f->ih * hs);
                    if (getenv("CDR_DEBUG_CLIP")) fprintf(stderr, "img-branch heroLeft\n");
                    DrawImageClippedAt(g, *f, hd, effectiveClip);
                }
                else if (f->heroDim > 0.0f)
                    DrawImageClippedAt(g, *f, RectF(f->ix, f->iy, f->iw, f->ih), effectiveClip);
                else if (clipped && effectiveClip.Width > 0 && effectiveClip.Height > 0 &&
                         (effectiveClip.Width < f->iw * 0.95f || effectiveClip.Height < f->ih * 0.95f ||
                          std::fabs(effectiveClip.X - f->ix) > 2.0f || std::fabs(effectiveClip.Y - f->iy) > 2.0f))
                {
                    // 裁剪窗只是位图落位的一部分（偏心裁切）：按 Corel 原落位裁，
                    // 不要居中 cover（刘萍展架顶部场景照左侧被裁掉一截）
                    if (getenv("CDR_DEBUG_CLIP")) fprintf(stderr, "img-branch partial\n");
                    DrawImageClippedAt(g, *f, RectF(f->ix, f->iy, f->iw, f->ih), effectiveClip);
                }
                else if (clipped && effectiveClip.Width > 0 && effectiveClip.Height > 0)
                {
                    if (getenv("CDR_DEBUG_CLIP")) fprintf(stderr, "img-branch cover\n");
                    DrawImageCoverClipped(g, *f, effectiveClip);
                }
                else
                {
                    if (getenv("CDR_DEBUG_CLIP")) fprintf(stderr, "img-branch fig\n");
                    DrawImageFig(g, *f);
                }
                if (f->heroDim > 0.0f && effectiveClip.Width > 0 && effectiveClip.Height > 0) {
                    SolidBrush dim(Color((BYTE)(255 * f->heroDim), (BYTE)f->heroCr,
                                         (BYTE)f->heroCg, (BYTE)f->heroCb));
                    g.FillRectangle(&dim, effectiveClip);
                }
                if (getenv("CDR_DEBUG_CLIP")) {
                    RectF d = CoverIntoClip(f->ix, f->iy, f->iw, f->ih, effectiveClip);
                    fprintf(stderr,
                            "clip-img rect=(%.1f,%.1f %.1fx%.1f) clip=(%.1f,%.1f %.1fx%.1f) "
                            "hasClip=%d shape=%d dest=(%.1f,%.1f %.1fx%.1f)\n",
                            f->ix, f->iy, f->iw, f->ih, effectiveClip.X, effectiveClip.Y,
                            effectiveClip.Width, effectiveClip.Height, f->hasClip ? 1 : 0,
                            clipShape ? 1 : 0, d.X, d.Y, d.Width, d.Height);
                }
                break;
            case Fig::Text: DrawTextFig(g, *f, textWidthLimit(*f)); break;
        }
        if (clipped || f->hasXf || inUnit || f->wmClip) g.Restore(gs);
    }
    // 白色相框「整页快照逐框贴」试过：Corel 的每个格子是同一幅画的不同取景/缩放，
    // 逐框贴同一张整页快照会把 16 格贴成一模一样的小图（暗恋天使 26.5 -> 32.4），
    // 而每格的取景参数 libcdr 并不导出。所以这里不做复制，只保留上面「不画框」的处理。
    g.ResetTransform();

    out.w = devW;
    out.h = devH;
    out.stride = devW * 4;
    out.bits.assign((size_t)out.stride * devH, 0);

    Rect lock(0, 0, devW, devH);
    BitmapData bd;
    bool ok = false;
    if (bmp.LockBits(&lock, ImageLockModeRead, PixelFormat32bppPARGB, &bd) == Ok) {
        for (int y = 0; y < devH; ++y) {
            const BYTE* src = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
            memcpy(out.bits.data() + (size_t)y * out.stride, src, (size_t)devW * 4);
        }
        bmp.UnlockBits(&bd);
        ok = true;
    }
    if (ok) ApplyCdrPreviewFallback(path, out);
    return ok;
}

// 调试：把一页的图元清单（类型/包围盒/裁剪框/图片尺寸/文本）追加到文本文件
bool CdrDumpFigures(const std::wstring& path, int pageIndex, const std::wstring& outTxt)
{
    std::shared_ptr<CdrPainter> p;
    if (!LoadCdrPainter(path, p)) return false;
    if (!p || pageIndex < 0 || pageIndex >= p->pageCount()) return false;
    FILE* df = _wfopen(outTxt.c_str(), L"ab");
    if (!df) return false;
    fprintf(df, "\n==== page %d  %.1fx%.1f pt\n", pageIndex + 1, p->pageW(pageIndex),
            p->pageH(pageIndex));
    int idx = 0;
    for (auto& f : p->figs()) {
        if (f->page != pageIndex) continue;
        RectF fb;
        if (f->kind == Fig::Shape) f->path.GetBounds(&fb);
        else if (f->kind == Fig::Image) fb = RectF(f->ix, f->iy, f->iw, f->ih);
        else fb = RectF(f->tx, f->ty, f->tw, f->th);
        fprintf(df, "#%d %s bbox=(%.1f,%.1f %.1fx%.1f) fill=%d imgfill=%zu stroke=%d op=%.2f",
                idx++, f->kind == Fig::Shape ? "shape" : f->kind == Fig::Image ? "image" : "text",
                fb.X, fb.Y, fb.Width, fb.Height, f->st.fill, f->st.fillImg.size(), f->st.stroke,
                f->st.opacity);
        fprintf(df, " xf=%d s=%.4f dx=%.1f dy=%.1f unit=%d", f->hasXf ? 1 : 0, f->xfS, f->xfDx,
                f->xfDy, f->unit);
        if (f->kind == Fig::Image)
            fprintf(df, " rot=%.1f mx=%d my=%d bytes=%zu", f->rotate, f->mirrorX ? 1 : 0,
                    f->mirrorY ? 1 : 0, f->img.size());
        if (f->kind == Fig::Shape)
            fprintf(df, " pts=%d", f->path.GetPointCount());
        if (f->kind == Fig::Shape && f->path.GetPointCount() > 1 && getenv("CDR_DUMP_PATH")) {
            // 混合步排查：打出前两个点和最后一个点，用来算每个图元的朝向
            INT pc = f->path.GetPointCount();
            std::vector<PointF> pp((size_t)pc);
            f->path.GetPathPoints(pp.data(), pc);
            fprintf(df, " p0=(%.1f,%.1f) p1=(%.1f,%.1f) pN=(%.1f,%.1f)", pp[0].X, pp[0].Y,
                    pp[1].X, pp[1].Y, pp[(size_t)pc - 1].X, pp[(size_t)pc - 1].Y);
        }
        if (f->kind == Fig::Shape)
            fprintf(df, " col=%lu,%lu,%lu stops=%zu",
                    (unsigned long)f->st.fillColor.GetRed(),
                    (unsigned long)f->st.fillColor.GetGreen(),
                    (unsigned long)f->st.fillColor.GetBlue(), f->st.stops.size());
        if (f->kind == Fig::Shape && !f->st.stops.empty()) {
            fprintf(df, " ang=%.0f rad=%d g=", f->st.angle, f->st.radial ? 1 : 0);
            for (auto& gs : f->st.stops)
                fprintf(df, "(%.2f,%lu,%lu,%lu)", gs.off, (unsigned long)gs.col.GetRed(),
                        (unsigned long)gs.col.GetGreen(), (unsigned long)gs.col.GetBlue());
        }
        if (f->hasClip)
            fprintf(df, " clip=(%.1f,%.1f %.1fx%.1f)", f->clip.X, f->clip.Y, f->clip.Width,
                    f->clip.Height);
        if (f->kind == Fig::Text) {
            fprintf(df, " lines=%zu align=%d runs=%zu rot=%.1f", f->lines.size(),
                    f->lines.empty() ? 0 : f->lines[0].align,
                    f->lines.empty() ? 0 : f->lines[0].runs.size(), f->trot);
            std::wstring head;
            if (!f->lines.empty())
                for (auto& r : f->lines[0].runs) {
                    head += r.text;
                    if (head.size() > 24) break;
                }
            if (!f->lines.empty())
                for (auto& r : f->lines[0].runs)
                    fprintf(df, " [%.1fpt %s]", r.size, WideToUtf8(r.font).c_str());
            fprintf(df, " text=\"%s\"", WideToUtf8(head).c_str());
        }
        fprintf(df, "\n");
    }
    fclose(df);
    return true;
}


