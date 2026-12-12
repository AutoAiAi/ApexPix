#pragma once

#include <string>

#include "image_doc.h"

// CDR 的快速缩略图通道：直接从 ZIP 容器里取 CorelDRAW 自带的页面预览图
// （previews/page1.png / previews/thumbnail.png），老式 RIFF 容器则退回内嵌位图扫描。
// 只用于列表缩略图这类小尺寸请求；主图请用 DecodeCdrFile 做完整矢量渲染。
bool DecodeCdrFastPreview(const std::wstring& path, DIB32& out, int maxDim);

// 文件里是否存着一份像样的位图仓库（content/data/Bitmaps.dat）。
// libcdr 解不出这些照片时，用它判断「是文件本来没图，还是有图没读出来」。
bool CdrHasEmbeddedBitmaps(const std::wstring& path);
