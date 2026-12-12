#include "anim_decoder.h"

#include <wincodec.h>
#include <propvarutil.h>
#include <algorithm>
#include <cstring>

namespace {

IWICImagingFactory* WicFactory() {
    static IWICImagingFactory* factory = nullptr;
    if (!factory) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory))))
            factory = nullptr;
    }
    return factory;
}

int FrameDelayFromMeta(IWICBitmapFrameDecode* frame) {
    IWICMetadataQueryReader* reader = nullptr;
    int ms = 0;
    if (SUCCEEDED(frame->GetMetadataQueryReader(&reader)) && reader) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(reader->GetMetadataByName(L"/grctlext/Delay", &v))) {
            int d = 0;
            if (v.vt == VT_UI2) d = (int)v.uiVal;
            else if (v.vt == VT_UI4) d = (int)v.ulVal;
            else if (v.vt == VT_I2) d = (int)v.iVal;
            if (d > 0) ms = d * 10;
        }
        PropVariantClear(&v);
        reader->Release();
    }
    return ms;
}

}  // namespace

void AnimDecoder::Close() {
    if (dec_) {
        dec_->Release();
        dec_ = nullptr;
    }
    delays_.clear();
    w_ = h_ = 0;
}

bool AnimDecoder::Open(const std::wstring& path) {
    Close();
    IWICImagingFactory* f = WicFactory();
    if (!f) return false;

    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, &dec)))
        return false;

    UINT count = 0;
    if (FAILED(dec->GetFrameCount(&count)) || count < 2) {
        dec->Release();
        return false;
    }

    // 首帧尺寸作为画布尺寸
    IWICBitmapFrameDecode* first = nullptr;
    if (FAILED(dec->GetFrame(0, &first)) || !first) {
        dec->Release();
        return false;
    }
    UINT fw = 0, fh = 0;
    first->GetSize(&fw, &fh);
    first->Release();
    if (fw == 0 || fh == 0 || fw > 20000 || fh > 20000) {
        dec->Release();
        return false;
    }
    w_ = (int)fw;
    h_ = (int)fh;

    // 透明 GIF 按要求合成到白底（不要透出窗口底色）
    {
        GUID fmt{};
        gif_ = SUCCEEDED(dec->GetContainerFormat(&fmt)) &&
               IsEqualGUID(fmt, GUID_ContainerFormatGif);
    }

    delays_.assign(count, 100);
    for (UINT i = 0; i < count; ++i) {
        IWICBitmapFrameDecode* fr = nullptr;
        if (FAILED(dec->GetFrame(i, &fr)) || !fr) continue;
        int ms = FrameDelayFromMeta(fr);
        if (ms > 0) delays_[i] = ms;
        fr->Release();
    }

    dec_ = dec;
    return true;
}

int AnimDecoder::DelayMs(int index) const {
    if (index < 0 || index >= (int)delays_.size()) return 100;
    int ms = delays_[index];
    // 与浏览器一致：<=10ms 视为 100ms，上限 10s
    if (ms <= 10) ms = 100;
    if (ms > 10000) ms = 10000;
    return ms;
}

bool AnimDecoder::Decode(int index, DIB32& out) {
    if (!dec_ || index < 0) return false;
    IWICBitmapFrameDecode* frame = nullptr;
    if (FAILED(dec_->GetFrame((UINT)index, &frame)) || !frame) return false;

    UINT fw = 0, fh = 0;
    frame->GetSize(&fw, &fh);
    if (fw == 0 || fh == 0) {
        frame->Release();
        return false;
    }

    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    if (SUCCEEDED(WicFactory()->CreateFormatConverter(&conv)) && conv) {
        if (SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom))) {
            out.w = (int)fw;
            out.h = (int)fh;
            out.stride = out.w * 4;
            out.bits.assign((size_t)out.stride * out.h, 0);
            if (SUCCEEDED(conv->CopyPixels(nullptr, (UINT)out.stride,
                                           (UINT)out.bits.size(), out.bits.data())))
                ok = true;
        }
        conv->Release();
    }
    frame->Release();

    if (!ok) {
        out.bits.clear();
        return false;
    }

    // 帧比画布小时（部分 GIF），补到画布尺寸，避免缩放跳变
    if (out.w != w_ || out.h != h_) {
        DIB32 full;
        full.w = w_;
        full.h = h_;
        full.stride = w_ * 4;
        full.bits.assign((size_t)full.stride * h_, 0);
        int cw = std::min(out.w, w_);
        int ch = std::min(out.h, h_);
        for (int y = 0; y < ch; ++y) {
            memcpy(full.bits.data() + (size_t)y * full.stride, out.bits.data() + (size_t)y * out.stride,
                   (size_t)cw * 4);
        }
        out = std::move(full);
    }
    // 透明 GIF：透明部分显示成白色，而不是透出看图窗口的底色
    if (gif_) DibCompositeOverWhite(out);
    return true;
}
