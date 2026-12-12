#pragma once
#include <string>
#include "image_doc.h"

// PDF / AI / EPS / CDR 这类「容器型」格式没有可用的完整渲染库，
// 这里做有限预览：在文件字节流里找出体积最大的一张内嵌位图（JPEG / PNG / TIFF），
// 借系统 WIC 解码出来显示。
bool DecodeEmbeddedPreview(const std::wstring& path, DIB32& out, int maxDim);
