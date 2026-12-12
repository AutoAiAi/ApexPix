#include "embedded_preview.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

namespace {

struct Block {
    size_t off = 0;
    size_t len = 0;
    const wchar_t* ext = L"bin";
    long long score = 0;
};

// 按 JPEG 标记结构往后走，正确跳过 APP1 里的 EXIF 缩略图等嵌套段
size_t WalkJpeg(const std::vector<BYTE>& b, size_t start) {
    const size_t n = b.size();
    size_t i = start + 2;
    while (i + 3 < n) {
        if (b[i] != 0xFF) {
            ++i;
            continue;
        }
        uint8_t m = b[i + 1];
        if (m == 0xD9) return i + 2;                       // EOI
        if (m == 0x00 || (m >= 0xD0 && m <= 0xD7)) {        // 填充 / RST
            i += 2;
            continue;
        }
        if (m == 0x01) {                                   // TEM，无长度
            i += 2;
            continue;
        }
        size_t segLen = ((size_t)b[i + 2] << 8) | b[i + 3];
        if (segLen < 2 || i + 2 + segLen > n) return 0;
        i += 2 + segLen;
        if (m == 0xDA) {
            // 熵编码数据，直到下一个非 0xFF00 / 非 RST 的标记
            while (i + 1 < n) {
                if (b[i] == 0xFF && b[i + 1] != 0x00 && !(b[i + 1] >= 0xD0 && b[i + 1] <= 0xD7)) break;
                ++i;
            }
        }
    }
    return 0;
}

// 找 JPEG：SOI ... EOI
void ScanJpeg(const std::vector<BYTE>& b, std::vector<Block>& out) {
    const size_t n = b.size();
    for (size_t i = 0; i + 3 < n; ++i) {
        if (b[i] != 0xFF || b[i + 1] != 0xD8 || b[i + 2] != 0xFF) continue;
        size_t end = WalkJpeg(b, i);
        if (end == 0) continue;
        size_t len = end - i;
        if (len < 2048) {
            i = end - 1;
            continue;
        }
        Block blk;
        blk.off = i;
        blk.len = len;
        blk.ext = L"jpg";
        blk.score = (long long)len;
        out.push_back(blk);
        i = end - 1;
    }
}

// 找 PNG：签名 ... IEND
void ScanPng(const std::vector<BYTE>& b, std::vector<Block>& out) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const size_t n = b.size();
    for (size_t i = 0; i + 8 + 12 < n; ++i) {
        if (memcmp(b.data() + i, sig, 8) != 0) continue;
        size_t end = 0;
        for (size_t k = i + 8; k + 12 <= n; ++k) {
            uint32_t len = ((uint32_t)b[k] << 24) | ((uint32_t)b[k + 1] << 16) |
                           ((uint32_t)b[k + 2] << 8) | (uint32_t)b[k + 3];
            if (len > 0x1000000) break;
            if (k + 12 + len > n) break;
            bool isEnd = b[k + 4] == 'I' && b[k + 5] == 'E' && b[k + 6] == 'N' && b[k + 7] == 'D';
            if (isEnd) {
                end = k + 12 + len;
                break;
            }
            k += 11 + len;
        }
        if (end == 0) continue;
        Block blk;
        blk.off = i;
        blk.len = end - i;
        blk.ext = L"png";
        blk.score = (long long)blk.len * 2;  // PNG 无损，同等体积信息量更大，优先一点
        out.push_back(blk);
        i = end - 1;
    }
}

// 找 TIFF：II*\0 或 MM\0*
void ScanTiff(const std::vector<BYTE>& b, std::vector<Block>& out) {
    const size_t n = b.size();
    for (size_t i = 0; i + 8 < n; ++i) {
        bool le = b[i] == 'I' && b[i + 1] == 'I' && b[i + 2] == 0x2A && b[i + 3] == 0x00;
        bool be = b[i] == 'M' && b[i + 1] == 'M' && b[i + 2] == 0x00 && b[i + 3] == 0x2A;
        if (!le && !be) continue;
        // 不做完整校验，粗略取到文件末尾前 4MB 上限
        size_t len = std::min<size_t>(n - i, 32u * 1024u * 1024u);
        Block blk;
        blk.off = i;
        blk.len = len;
        blk.ext = L"tif";
        blk.score = (long long)len / 2;
        out.push_back(blk);
        break;
    }
}

}  // namespace

bool DecodeEmbeddedPreview(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();

    std::vector<BYTE> buf;
    if (!ReadWholeFile(path, buf)) return false;
    if (buf.size() < 512) return false;

    std::vector<Block> blocks;
    ScanJpeg(buf, blocks);
    ScanPng(buf, blocks);
    if (blocks.empty()) ScanTiff(buf, blocks);
    if (blocks.empty()) return false;

    std::stable_sort(blocks.begin(), blocks.end(),
                     [](const Block& x, const Block& y) { return x.score > y.score; });

    wchar_t tempDir[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, tempDir);

    int tries = 0;
    for (auto& blk : blocks) {
        if (tries++ >= 4) break;
        if (blk.len < 1024) break;

        wchar_t tempFile[MAX_PATH] = L"";
        std::wstring name = std::wstring(tempDir) + L"viewer_embed_" +
                            std::to_wstring((unsigned long long)GetTickCount64()) + L"_" +
                            std::to_wstring((int)blk.len) + L"." + blk.ext;
        wcsncpy(tempFile, name.c_str(), MAX_PATH - 1);

        FILE* f = _wfopen(tempFile, L"wb");
        if (!f) continue;
        fwrite(buf.data() + blk.off, 1, blk.len, f);
        fclose(f);

        DIB32 d;
        bool ok = DecodeWicFile(tempFile, d, maxDim);
        DeleteFileW(tempFile);
        if (ok && d.w > 0 && d.h > 0) {
            out = std::move(d);
            return true;
        }
    }
    return false;
}
