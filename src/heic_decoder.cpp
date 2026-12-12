#include "heic_decoder.h"

#include <libheif/heif.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

bool ReadAllBytes(const std::wstring& p, std::vector<uint8_t>& out) {
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long n = ftell(f);
    if (n <= 0 || n > 1024L * 1024 * 1024) {
        fclose(f);
        return false;
    }
    rewind(f);
    out.resize((size_t)n);
    bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

// RGBA（libheif 输出，行间距 srcStride）→ 预乘 BGRA，按面积平均缩放
void BlitScaled(const uint8_t* src, int sw, int sh, int srcStride, DIB32& out, int dw, int dh) {
    out.w = dw;
    out.h = dh;
    out.stride = dw * 4;
    out.bits.assign((size_t)dw * (size_t)dh * 4, 0);
    for (int y = 0; y < dh; ++y) {
        int y0 = (int)((long long)y * sh / dh);
        int y1 = (int)((((long long)y + 1) * sh + dh - 1) / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        BYTE* dstRow = out.bits.data() + (size_t)y * (size_t)out.stride;
        for (int x = 0; x < dw; ++x) {
            int x0 = (int)((long long)x * sw / dw);
            int x1 = (int)((((long long)x + 1) * sw + dw - 1) / dw);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            unsigned acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0, cnt = 0;
            for (int yy = y0; yy < y1; ++yy) {
                const uint8_t* row = src + (size_t)yy * (size_t)srcStride;
                for (int xx = x0; xx < x1; ++xx) {
                    const uint8_t* p = row + (size_t)xx * 4;
                    acc0 += p[0];
                    acc1 += p[1];
                    acc2 += p[2];
                    acc3 += p[3];
                    ++cnt;
                }
            }
            if (!cnt) cnt = 1;
            const BYTE r = (BYTE)(acc0 / cnt);
            const BYTE g = (BYTE)(acc1 / cnt);
            const BYTE b = (BYTE)(acc2 / cnt);
            const BYTE a = (BYTE)(acc3 / cnt);
            // 预乘：DIB32 里存的是 alpha 已乘过的 BGRA
            BYTE* o = dstRow + (size_t)x * 4;
            o[0] = (BYTE)((b * a + 127) / 255);
            o[1] = (BYTE)((g * a + 127) / 255);
            o[2] = (BYTE)((r * a + 127) / 255);
            o[3] = a;
        }
    }
}

}  // namespace

bool DecodeHeifFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();
    const bool dbg = getenv("HEIC_DEBUG") != nullptr;
    std::vector<uint8_t> bytes;
    if (!ReadAllBytes(path, bytes) || bytes.size() < 16) {
        if (dbg) fprintf(stderr, "[heic] 读文件失败\n");
        return false;
    }

    heif_context* ctx = heif_context_alloc();
    if (!ctx) return false;

    bool ok = false;
    heif_image_handle* handle = nullptr;
    heif_image* img = nullptr;
    do {
        // 内存里已有整份数据，走 without_copy 省一次 50MB 级的内存拷贝
        heif_error err = heif_context_read_from_memory_without_copy(ctx, bytes.data(),
                                                                   bytes.size(), nullptr);
        if (dbg) fprintf(stderr, "[heic] read=%d %s\n", (int)err.code, err.message ? err.message : "");
        if (err.code != heif_error_Ok) break;

        // 手机连拍/多图 HEIC：主图永远是第一张
        err = heif_context_get_primary_image_handle(ctx, &handle);
        if (dbg)
            fprintf(stderr, "[heic] handle=%d %s\n", (int)err.code, err.message ? err.message : "");
        if (err.code != heif_error_Ok || !handle) break;

        err = heif_decode_image(handle, &img, heif_colorspace_RGB, heif_chroma_interleaved_RGBA,
                                nullptr);
        if (dbg) fprintf(stderr, "[heic] decode=%d %s\n", (int)err.code, err.message ? err.message : "");
        if (err.code != heif_error_Ok || !img) break;

        int sw = heif_image_get_width(img, heif_channel_interleaved);
        int sh = heif_image_get_height(img, heif_channel_interleaved);
        if (sw <= 0 || sh <= 0) {
            sw = heif_image_get_width(img, heif_channel_R);
            sh = heif_image_get_height(img, heif_channel_R);
        }
        int srcStride = 0;
        const uint8_t* plane = heif_image_get_plane_readonly(img, heif_channel_interleaved, &srcStride);
        if (!plane || sw <= 0 || sh <= 0) break;

        int dw = sw, dh = sh;
        if (maxDim > 0) {
            double s = (double)maxDim / (double)(sw > sh ? sw : sh);
            if (s < 1.0) {
                dw = (int)(sw * s + 0.5);
                dh = (int)(sh * s + 0.5);
            }
        }
        // 超大图（一亿像素级）也先在解码端兜一下，避免 2000 线以上白白占内存
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        BlitScaled(plane, sw, sh, srcStride, out, dw, dh);
        ok = out.w > 0 && out.h > 0;
    } while (false);

    if (img) heif_image_release(img);
    if (handle) heif_image_handle_release(handle);
    heif_context_free(ctx);
    if (!ok) out = DIB32();
    return ok;
}
