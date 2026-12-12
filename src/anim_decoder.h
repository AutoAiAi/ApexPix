#pragma once

#include <windows.h>
#include <wincodec.h>
#include <string>
#include <vector>

#include "image_doc.h"

// 动图解码器：GIF / 动画 WebP / APNG 等多帧图像。
// 只在帧数 > 1 时视为「动图」，否则打开失败让上层走静态路径。
class AnimDecoder {
public:
    AnimDecoder() = default;
    ~AnimDecoder() { Close(); }
    AnimDecoder(const AnimDecoder&) = delete;
    AnimDecoder& operator=(const AnimDecoder&) = delete;

    bool Open(const std::wstring& path);
    void Close();
    bool IsOpen() const { return dec_ != nullptr; }

    int FrameCount() const { return (int)delays_.size(); }
    int DelayMs(int index) const;

    // 解码指定帧到预乘 BGRA
    bool Decode(int index, DIB32& out);

private:
    IWICBitmapDecoder* dec_ = nullptr;
    std::vector<int> delays_;
    int w_ = 0;
    int h_ = 0;
    bool gif_ = false;  // 透明区域按白色合成
};