// cdr_preview.cpp —— CDR 的「快速缩略图」通道
//
// 完整矢量渲染要解析整份文档（几百毫秒到几秒），列表滚动时逐个解码会卡。
// 好在新版 CDR（ZIP 容器）里 CorelDRAW 自己存了预览图：previews/thumbnail.png、
// previews/page1.png。这里用 zlib 直接解出这个条目当缩略图，几十毫秒即可。
//
// 只有列表缩略图（小尺寸）会走这里；主图仍然走 cdr_renderer 的完整矢量渲染。
#include "cdr_preview.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <zlib.h>

#include "embedded_preview.h"

namespace {

uint32_t Rd32(const unsigned char* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint16_t Rd16(const unsigned char* p) { return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8)); }

bool IsZip(const std::vector<unsigned char>& b)
{
    return b.size() > 4 && b[0] == 'P' && b[1] == 'K' && b[2] == 0x03 && b[3] == 0x04;
}

// 在 ZIP 里找指定名字的条目，成功时把解压后的字节放进 out
bool ExtractZipEntry(const std::vector<unsigned char>& b, const char* want,
                     std::vector<unsigned char>& out)
{
    const size_t n = b.size();
    size_t pos = 0;
    while (pos + 30 <= n) {
        if (!(b[pos] == 'P' && b[pos + 1] == 'K' && b[pos + 2] == 0x03 && b[pos + 3] == 0x04)) {
            ++pos;
            continue;
        }
        uint16_t method = Rd16(&b[pos + 8]);
        uint32_t compSize = Rd32(&b[pos + 18]);
        uint32_t uncompSize = Rd32(&b[pos + 22]);
        uint16_t nameLen = Rd16(&b[pos + 26]);
        uint16_t extraLen = Rd16(&b[pos + 28]);
        size_t dataOff = pos + 30 + nameLen + extraLen;
        if (dataOff > n) break;
        std::string name((const char*)&b[pos + 30], nameLen);
        // 有些条目大小写在数据描述符里（compSize=0），跳过
        if (compSize == 0 || dataOff + compSize > n) {
            pos = dataOff;
            continue;
        }
        if (name == want) {
            out.resize(uncompSize ? uncompSize : compSize);
            if (method == 0) {
                if (out.size() < compSize) return false;
                memcpy(out.data(), &b[dataOff], compSize);
                out.resize(compSize);
                return true;
            }
            if (method == 8) {
                // ZIP 里是裸 deflate 流（无 zlib 头），用 inflateInit2 的 -15 窗口
                z_stream zs;
                memset(&zs, 0, sizeof(zs));
                if (inflateInit2(&zs, -15) != Z_OK) return false;
                zs.next_in = (Bytef*)&b[dataOff];
                zs.avail_in = compSize;
                zs.next_out = out.data();
                zs.avail_out = (uInt)out.size();
                int rc = inflate(&zs, Z_FINISH);
                size_t produced = out.size() - zs.avail_out;
                inflateEnd(&zs);
                if (rc != Z_STREAM_END && produced == 0) return false;
                out.resize(produced);
                return true;
            }
            return false;
        }
        pos = dataOff + compSize;
    }
    return false;
}

// 预览图是不是「空白页」：有内容的预览才算数（CorelDRAW 会为空白页也塞一张纯白图）
bool LooksBlank(const DIB32& d)
{
    if (d.w <= 0 || d.h <= 0) return true;
    const BYTE* base = d.bits.data();
    int br = base[2], bg = base[1], bb = base[0];  // BGRA
    long long diff = 0;
    for (int y = 0; y < d.h; ++y) {
        const BYTE* p = base + (size_t)y * d.stride;
        for (int x = 0; x < d.w; ++x) {
            const BYTE* q = p + (size_t)x * 4;
            int dr = q[2] - br, dg = q[1] - bg, db = q[0] - bb;
            if (dr * dr + dg * dg + db * db > 400) ++diff;  // 约 20 级灰度差
        }
    }
    return diff * 200 < (long long)d.w * d.h;  // 非背景像素不足 0.5%
}

}  // namespace

bool CdrHasEmbeddedBitmaps(const std::wstring& path)
{
    std::vector<unsigned char> buf;
    if (!ReadWholeFile(path, buf)) return false;
    if (!IsZip(buf)) return false;

    // 只扫本地文件头找名字，不解压：Bitmaps.dat 就是 CorelDRAW 存的整份位图仓库
    const size_t n = buf.size();
    for (size_t pos = 0; pos + 30 <= n; ++pos) {
        if (!(buf[pos] == 'P' && buf[pos + 1] == 'K' && buf[pos + 2] == 0x03 && buf[pos + 3] == 0x04))
            continue;
        uint32_t compSize = Rd32(&buf[pos + 18]);
        uint32_t uncompSize = Rd32(&buf[pos + 22]);
        uint16_t nameLen = Rd16(&buf[pos + 26]);
        uint16_t extraLen = Rd16(&buf[pos + 28]);
        if (nameLen == 0 || nameLen > 200 || pos + 30 + nameLen > n) continue;
        std::string name((const char*)&buf[pos + 30], nameLen);
        if (name == "content/data/Bitmaps.dat") {
            // 小于 100KB 的通常只有一个图标，算不上「文件里有一堆照片没解出来」
            return compSize > 100000 || uncompSize > 100000;
        }
        pos = pos + 30 + nameLen + extraLen - 1;
    }
    return false;
}

bool DecodeCdrFastPreview(const std::wstring& path, DIB32& out, int maxDim){
    out = DIB32();
    std::vector<unsigned char> buf;
    if (!ReadWholeFile(path, buf)) return false;

    if (IsZip(buf)) {
        // 注意顺序：新版 CDR 的 previews/page1.png 常常只是 181×256 的空白占位，
        // 真正带内容的是 previews/thumbnail.png。
        static const char* kNames[] = {"previews/thumbnail.png", "previews/page1.png"};
        wchar_t tempDir[MAX_PATH] = L"";
        GetTempPathW(MAX_PATH, tempDir);
        for (auto want : kNames) {
            std::vector<unsigned char> png;
            if (!ExtractZipEntry(buf, want, png) || png.size() < 64) continue;
            std::wstring tmp = std::wstring(tempDir) + L"viewer_cdrprev_" +
                               std::to_wstring((unsigned long long)GetTickCount64()) + L".png";
            FILE* f = _wfopen(tmp.c_str(), L"wb");
            if (!f) continue;
            fwrite(png.data(), 1, png.size(), f);
            fclose(f);
            DIB32 d;
            bool ok = DecodeWicFile(tmp, d, maxDim);
            DeleteFileW(tmp.c_str());
            if (ok && d.w > 0 && d.h > 0 && !LooksBlank(d)) {
                out = std::move(d);
                return true;
            }
        }
    }

    // 老式 RIFF 容器（或上面没命中）：退回通用的「扫内嵌位图」逻辑
    return DecodeEmbeddedPreview(path, out, maxDim);
}
