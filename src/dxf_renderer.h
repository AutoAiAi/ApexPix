#pragma once
#include <string>
#include "image_doc.h"

// DXF 简易渲染：LINE / CIRCLE / ARC / LWPOLYLINE / POLYLINE / ELLIPSE / TEXT，按 ACI 索引色上色
bool DecodeDxfFile(const std::wstring& path, DIB32& out, int maxDim);
