#pragma once
#include <string>
#include <memory>
#include <atomic>
#include <set>
#include <vector>
#include "image_doc.h"

namespace Gdiplus { class Graphics; }

// 打印/预览用矢量渲染选项：白纸配色、黑白、线宽缩放、图层隐藏、当前视口裁剪
struct CadPrintOptions {
    bool whitePaper = true;
    bool monochrome = false;
    bool useLineWeight = true;
    float lineWeightScale = 1.0f;
    float baseLinePx = 1.35f;
    const std::set<std::string>* hiddenLayers = nullptr;
    bool hasCull = false;
    double cullX0 = 0, cullY0 = 0, cullX1 = 0, cullY1 = 0;
};

struct CadLayerInfo {
    std::string key;       // 小写图层名（用于隐藏集合）
    std::wstring name;     // 显示名
    bool visible = true;
};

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
// 场景内容包围盒（世界坐标）
void CadSceneBounds(const CadScene& scene, double* x0, double* y0, double* x1, double* y1);
// 打印：白纸背景矢量渲染（不铺黑底；调用前把 Graphics 原点/变换设为页面绘制原点）
void PaintCadScenePrint(Gdiplus::Graphics& g, const CadScene& scene, float zoom,
                        const CadPrintOptions& opt);
// 打印图层面板：列出可见图层（已关闭图层不在列表中）
void CadSceneLayers(const CadScene& scene, std::vector<CadLayerInfo>& out);
// DWG 保存的初始视口（VPORT *Active）；没有时返回 false
bool CadSceneSavedView(const CadScene& scene, double* cx, double* cy, double* w, double* h);

// 测量吸附：在 tolWorld 世界坐标容差内找最近的边/端点，返回是否吸附
bool CadSceneSnap(const CadScene& scene, double wx, double wy, double tolWorld, double* outX, double* outY);

// 把场景渲染成位图（缩略图 / 非矢量查看）
bool RenderCadSceneToDib(const std::shared_ptr<CadScene>& scene, DIB32& out);

// DXF 解码入口（列表缩略图 / 非矢量查看）
bool DecodeDxfFile(const std::wstring& path, DIB32& out, int maxDim);