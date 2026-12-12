#pragma once

#include <string>

#include "image_doc.h"

// CorelDRAW 解析：libcdr 读私有格式，librevenge 生成 SVG，再交给 svg_renderer 渲染
// （与 XNoda 矢量工程同一套做法，全程在进程内，不需要装 CorelDRAW）
//
// pageCount 返回文档页数；sawImages 返回这一页里是否含位图对象，
// 调用方可据此判断「文件里的照片是不是根本没被解出来」。

bool CdrSvgPageCount(const std::wstring& path, int* pageCount);

bool DecodeCdrSvgFile(const std::wstring& path, DIB32& out, int maxDim, int pageIndex,
                      int* pageCount, bool* sawImages);
