#pragma once
#include <string>
#include <memory>
#include <atomic>
#include "image_doc.h"

namespace Gdiplus { class Graphics; }

// CAD 矢量场景：解析一次，绘制时直接按当前缩放做矢量渲染（放大不发虚）
struct CadScene;

// 从 DXF / DWG（通过 DWG 插件转 DXF）加载矢量场景；maxDim=0 表示默认基准尺寸
std::shared_ptr<CadScene> LoadCadScene(const std::wstring& path, int maxDim = 0);
// 从已经转换好的 DXF 加载
std::shared_ptr<CadScene> LoadCadSceneFromDxf(const std::wstring& dxfPath, int maxDim = 0);

// 在 Graphics 上按矢量方式绘制场景：调用前把原点放到画面中心即可，
// zoom 为基准像素到屏幕像素的倍率（与文档 zoom_ 一致）。
void PaintCadScene(Gdiplus::Graphics& g, const CadScene& scene, float zoom);

// 高倍视口快照渲染：只绘制落在当前屏幕视口（世界坐标矩形）内的图元 / 块，
// 并可在 cancel 置位时中途放弃，避免快速缩放时堆积旧帧。
// 视口矩形应已包含少量像素留边。
void PaintCadSceneView(Gdiplus::Graphics& g, const CadScene& scene, float zoom, double wx0,
                       double wy0, double wx1, double wy1, const std::atomic<bool>* cancel = nullptr);

// 场景基准信息（用于坐标显示 / 测量）
void CadSceneInfo(const CadScene& scene, double* cx, double* cy, double* scale, int* w, int* h);
// DWG 保存的初始视口（VPORT *Active）；没有时返回 false
bool CadSceneSavedView(const CadScene& scene, double* cx, double* cy, double* w, double* h);

// 测量吸附：在 tolWorld 世界坐标容差内找最近的边/端点，返回是否吸附
bool CadSceneSnap(const CadScene& scene, double wx, double wy, double tolWorld, double* outX, double* outY);

// 把场景渲染成位图（缩略图 / 非矢量查看）
bool RenderCadSceneToDib(const std::shared_ptr<CadScene>& scene, DIB32& out);

// DXF 解码入口（列表缩略图 / 非矢量查看）
bool DecodeDxfFile(const std::wstring& path, DIB32& out, int maxDim);