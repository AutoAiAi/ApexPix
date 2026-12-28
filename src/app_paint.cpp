#include "viewer_app.h"
#include "i18n.h"
#include "updater.h"
#include "dxf_renderer.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace {

using namespace Gdiplus;

GraphicsPath* MakeRR(const RectF& r, float rad) {
    auto* p = new GraphicsPath();
    float d = rad * 2.0f;
    if (d > r.Width) d = r.Width;
    if (d > r.Height) d = r.Height;
    if (d <= 0.5f) {
        p->AddRectangle(r);
        return p;
    }
    p->AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    p->AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    p->AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    p->AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    p->CloseFigure();
    return p;
}

void FillRR(Graphics& g, const RectF& r, float rad, const Color& c) {
    if (c.GetA() == 0) return;
    GraphicsPath* p = MakeRR(r, rad);
    SolidBrush b(c);
    g.FillPath(&b, p);
    delete p;
}

void StrokeRR(Graphics& g, const RectF& r, float rad, const Color& c, float width) {
    GraphicsPath* p = MakeRR(r, rad);
    Pen pen(c, width);
    g.DrawPath(&pen, p);
    delete p;
}

// 带透明像素的图（PNG 等）的底：浅灰棋盘格。Corel/PS 用户一眼就能看出是透明，
// 而不是被软件强行铺了一层白底。
void FillChecker(Graphics& g, const RectF& r, float cell) {
    if (r.Width <= 0 || r.Height <= 0 || cell <= 0) return;
    static Bitmap* tile = nullptr;  // 刻意泄漏：GdiplusShutdown 后不再析构
    if (!tile) {
        tile = new Bitmap(32, 32, PixelFormat32bppPARGB);
        Graphics tg(tile);
        tg.Clear(Color(255, 234, 236, 240));
        SolidBrush sq(Color(255, 199, 202, 208));
        tg.FillRectangle(&sq, 0, 0, 16, 16);
        tg.FillRectangle(&sq, 16, 16, 16, 16);
        tg.Flush();
    }
    TextureBrush tb(tile, WrapModeTile);
    float k = cell / 16.0f;
    tb.ScaleTransform(k, k);
    g.FillRectangle(&tb, r);
}

void Text(Graphics& g, const std::wstring& s, Font* f, const RectF& r, const Color& c, int align,
          bool ellipsis = true) {
    if (!f || s.empty()) return;
    StringFormat sf;
    sf.SetAlignment(align == 1 ? StringAlignmentCenter
                               : (align == 2 ? StringAlignmentFar : StringAlignmentNear));
    sf.SetLineAlignment(StringAlignmentCenter);
    sf.SetFormatFlags(StringFormatFlagsNoWrap);
    sf.SetTrimming(ellipsis ? StringTrimmingEllipsisCharacter : StringTrimmingNone);
    SolidBrush b(c);
    g.DrawString(s.c_str(), (INT)s.size(), f, r, &sf, &b);
}

std::wstring BaseNameOf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

SizeF MeasureText(Graphics& g, const std::wstring& s, Font* f) {
    if (!f || s.empty()) return SizeF(0.0f, 0.0f);
    StringFormat sf;
    sf.SetFormatFlags(StringFormatFlagsNoWrap);
    sf.SetTrimming(StringTrimmingNone);
    RectF layout(0.0f, 0.0f, 8000.0f, 200.0f);
    RectF box(0.0f, 0.0f, 0.0f, 0.0f);
    g.MeasureString(s.c_str(), (INT)s.size(), f, layout, &sf, &box, nullptr, nullptr);
    return SizeF(box.Width, box.Height);
}

TextureBrush* Checker() {
    static TextureBrush* brush = nullptr;
    if (!brush) {
        auto* bmp = new Bitmap(16, 16, PixelFormat32bppPARGB);
        {
            Graphics g(bmp);
            SolidBrush a(UI::Col(UI::kCheckA));
            SolidBrush c(UI::Col(UI::kCheckB));
            g.FillRectangle(&a, 0, 0, 16, 16);
            g.FillRectangle(&c, 0, 0, 8, 8);
            g.FillRectangle(&c, 8, 8, 8, 8);
        }
        brush = new TextureBrush(bmp, WrapModeTile);
    }
    return brush;
}

}  // namespace

void ViewerApp::DrawIcon(Graphics& g, int icon, const RectF& r, Color col, float sw) {
    Pen pen(col, sw);
    pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
    pen.SetLineJoin(LineJoinRound);
    SolidBrush brush(col);

    auto X = [&](float t) { return r.X + r.Width * t; };
    auto Y = [&](float t) { return r.Y + r.Height * t; };
    auto poly = [&](std::initializer_list<PointF> pts) {
        std::vector<PointF> v(pts);
        g.DrawLines(&pen, v.data(), (INT)v.size());
    };

    switch (icon) {
        case IC_IMAGE: {
            GraphicsPath* p = MakeRR(RectF(X(0.07f), Y(0.13f), r.Width * 0.86f, r.Height * 0.74f),
                                     r.Width * 0.13f);
            g.DrawPath(&pen, p);
            delete p;
            g.FillEllipse(&brush, X(0.24f), Y(0.28f), r.Width * 0.12f, r.Width * 0.12f);
            poly({PointF(X(0.17f), Y(0.73f)), PointF(X(0.38f), Y(0.50f)), PointF(X(0.53f), Y(0.64f)),
                  PointF(X(0.66f), Y(0.52f)), PointF(X(0.85f), Y(0.73f))});
            break;
        }
        case IC_FOLDER: {
            poly({PointF(X(0.10f), Y(0.32f)), PointF(X(0.10f), Y(0.20f)), PointF(X(0.42f), Y(0.20f)),
                  PointF(X(0.53f), Y(0.32f))});
            GraphicsPath* p = MakeRR(RectF(X(0.10f), Y(0.32f), r.Width * 0.80f, r.Height * 0.50f),
                                     r.Width * 0.09f);
            g.DrawPath(&pen, p);
            delete p;
            break;
        }
        case IC_CHEV_LEFT:
            poly({PointF(X(0.62f), Y(0.20f)), PointF(X(0.34f), Y(0.50f)), PointF(X(0.62f), Y(0.80f))});
            break;
        case IC_CHEV_RIGHT:
            poly({PointF(X(0.38f), Y(0.20f)), PointF(X(0.66f), Y(0.50f)), PointF(X(0.38f), Y(0.80f))});
            break;
        case IC_PLUS:
            g.DrawLine(&pen, X(0.20f), Y(0.50f), X(0.80f), Y(0.50f));
            g.DrawLine(&pen, X(0.50f), Y(0.20f), X(0.50f), Y(0.80f));
            break;
        case IC_MINUS:
            g.DrawLine(&pen, X(0.20f), Y(0.50f), X(0.80f), Y(0.50f));
            break;
        case IC_FIT:
            poly({PointF(X(0.36f), Y(0.12f)), PointF(X(0.12f), Y(0.12f)), PointF(X(0.12f), Y(0.36f))});
            poly({PointF(X(0.64f), Y(0.12f)), PointF(X(0.88f), Y(0.12f)), PointF(X(0.88f), Y(0.36f))});
            poly({PointF(X(0.88f), Y(0.64f)), PointF(X(0.88f), Y(0.88f)), PointF(X(0.64f), Y(0.88f))});
            poly({PointF(X(0.12f), Y(0.64f)), PointF(X(0.12f), Y(0.88f)), PointF(X(0.36f), Y(0.88f))});
            break;
        case IC_ROTATE: {
            float cx = X(0.5f), cy = Y(0.5f);
            float rad = r.Width * 0.34f;
            g.DrawArc(&pen, cx - rad, cy - rad, rad * 2.0f, rad * 2.0f, -50.0f, 290.0f);
            float a = -50.0f * 3.14159265f / 180.0f;
            float px = cx + rad * cosf(a), py = cy + rad * sinf(a);
            poly({PointF(px - r.Width * 0.14f, py - r.Height * 0.02f), PointF(px, py),
                  PointF(px + r.Width * 0.02f, py - r.Height * 0.15f)});
            break;
        }
        case IC_PANEL: {
            GraphicsPath* p = MakeRR(RectF(X(0.10f), Y(0.16f), r.Width * 0.80f, r.Height * 0.68f),
                                     r.Width * 0.12f);
            g.DrawPath(&pen, p);
            delete p;
            g.DrawLine(&pen, X(0.39f), Y(0.16f), X(0.39f), Y(0.84f));
            break;
        }
        case IC_EXPAND: {
            GraphicsPath* p = MakeRR(RectF(X(0.10f), Y(0.16f), r.Width * 0.80f, r.Height * 0.68f),
                                     r.Width * 0.12f);
            g.DrawPath(&pen, p);
            delete p;
            g.DrawLine(&pen, X(0.44f), Y(0.62f), X(0.74f), Y(0.36f));
            poly({PointF(X(0.52f), Y(0.36f)), PointF(X(0.74f), Y(0.36f)), PointF(X(0.74f), Y(0.58f))});
            break;
        }
        case IC_PLAY: {
            GraphicsPath p;
            p.AddPolygon(std::vector<PointF>{PointF(X(0.30f), Y(0.18f)), PointF(X(0.80f), Y(0.50f)),
                                             PointF(X(0.30f), Y(0.82f))}
                             .data(),
                         3);
            g.FillPath(&brush, &p);
            break;
        }
        case IC_PAUSE: {
            GraphicsPath a, bb;
            a.AddRectangle(RectF(X(0.28f), Y(0.18f), r.Width * 0.16f, r.Height * 0.64f));
            bb.AddRectangle(RectF(X(0.56f), Y(0.18f), r.Width * 0.16f, r.Height * 0.64f));
            g.FillPath(&brush, &a);
            g.FillPath(&brush, &bb);
            break;
        }
        case IC_INFO: {
            g.DrawEllipse(&pen, X(0.12f), Y(0.12f), r.Width * 0.76f, r.Height * 0.76f);
            g.DrawLine(&pen, X(0.50f), Y(0.44f), X(0.50f), Y(0.72f));
            g.FillEllipse(&brush, X(0.46f), Y(0.28f), r.Width * 0.09f, r.Width * 0.09f);
            break;
        }
        case IC_CROP: {
            poly({PointF(X(0.22f), Y(0.08f)), PointF(X(0.22f), Y(0.78f)), PointF(X(0.92f), Y(0.78f))});
            poly({PointF(X(0.08f), Y(0.22f)), PointF(X(0.78f), Y(0.22f)), PointF(X(0.78f), Y(0.92f))});
            break;
        }
        case IC_SAVE: {
            poly({PointF(X(0.50f), Y(0.10f)), PointF(X(0.50f), Y(0.62f))});
            poly({PointF(X(0.30f), Y(0.44f)), PointF(X(0.50f), Y(0.64f)), PointF(X(0.70f), Y(0.44f))});
            poly({PointF(X(0.16f), Y(0.78f)), PointF(X(0.16f), Y(0.90f)), PointF(X(0.84f), Y(0.90f)),
                  PointF(X(0.84f), Y(0.78f))});
            break;
        }
        case IC_SORT: {
            g.DrawLine(&pen, X(0.10f), Y(0.24f), X(0.62f), Y(0.24f));
            g.DrawLine(&pen, X(0.10f), Y(0.50f), X(0.46f), Y(0.50f));
            g.DrawLine(&pen, X(0.10f), Y(0.76f), X(0.30f), Y(0.76f));
            poly({PointF(X(0.78f), Y(0.18f)), PointF(X(0.78f), Y(0.80f))});
            poly({PointF(X(0.66f), Y(0.66f)), PointF(X(0.78f), Y(0.82f)), PointF(X(0.90f), Y(0.66f))});
            break;
        }
        case IC_MORE: {
            for (int i = 0; i < 3; ++i)
                g.FillEllipse(&brush, X(0.40f), Y(0.18f + i * 0.30f), r.Width * 0.14f,
                              r.Width * 0.14f);
            break;
        }
        case IC_CHECK: {
            poly({PointF(X(0.16f), Y(0.52f)), PointF(X(0.40f), Y(0.76f)), PointF(X(0.84f), Y(0.26f))});
            break;
        }
        case IC_ZOOM_IN:
        case IC_ZOOM_OUT: {
            float cx = X(0.40f), cy = Y(0.38f), rad = r.Width * 0.23f;
            g.DrawEllipse(&pen, cx - rad, cy - rad, rad * 2.0f, rad * 2.0f);
            g.DrawLine(&pen, cx + rad * 0.72f, cy + rad * 0.72f, X(0.88f), Y(0.86f));
            g.DrawLine(&pen, cx - rad * 0.48f, cy, cx + rad * 0.48f, cy);
            if (icon == IC_ZOOM_IN) g.DrawLine(&pen, cx, cy - rad * 0.48f, cx, cy + rad * 0.48f);
            break;
        }
        case IC_PREV_CIRCLE: {
            g.DrawEllipse(&pen, X(0.10f), Y(0.10f), r.Width * 0.80f, r.Height * 0.80f);
            poly({PointF(X(0.56f), Y(0.30f)), PointF(X(0.40f), Y(0.50f)), PointF(X(0.56f), Y(0.70f))});
            break;
        }
        case IC_NEXT_CIRCLE: {
            g.DrawEllipse(&pen, X(0.10f), Y(0.10f), r.Width * 0.80f, r.Height * 0.80f);
            poly({PointF(X(0.44f), Y(0.30f)), PointF(X(0.60f), Y(0.50f)), PointF(X(0.44f), Y(0.70f))});
            break;
        }
        case IC_ROT_LEFT: {
            // 与顺时针图标镜像
            float cx = X(0.5f), cy = Y(0.5f);
            float rad = r.Width * 0.34f;
            GraphicsState st = g.Save();
            g.TranslateTransform(cx, cy);
            g.ScaleTransform(-1.0f, 1.0f);
            g.TranslateTransform(-cx, -cy);
            g.DrawArc(&pen, cx - rad, cy - rad, rad * 2.0f, rad * 2.0f, -50.0f, 290.0f);
            float a = -50.0f * 3.14159265f / 180.0f;
            float px = cx + rad * cosf(a), py = cy + rad * sinf(a);
            poly({PointF(px - r.Width * 0.14f, py - r.Height * 0.02f), PointF(px, py),
                  PointF(px + r.Width * 0.02f, py - r.Height * 0.15f)});
            g.Restore(st);
            break;
        }
        case IC_TRASH: {
            g.DrawLine(&pen, X(0.20f), Y(0.30f), X(0.80f), Y(0.30f));
            poly({PointF(X(0.38f), Y(0.30f)), PointF(X(0.40f), Y(0.17f)), PointF(X(0.60f), Y(0.17f)),
                  PointF(X(0.62f), Y(0.30f))});
            poly({PointF(X(0.28f), Y(0.30f)), PointF(X(0.32f), Y(0.86f)), PointF(X(0.68f), Y(0.86f)),
                  PointF(X(0.72f), Y(0.30f))});
            g.DrawLine(&pen, X(0.44f), Y(0.42f), X(0.45f), Y(0.74f));
            g.DrawLine(&pen, X(0.56f), Y(0.42f), X(0.55f), Y(0.74f));
            break;
        }
        case IC_COLLAPSE: {
            g.DrawEllipse(&pen, X(0.10f), Y(0.10f), r.Width * 0.80f, r.Height * 0.80f);
            poly({PointF(X(0.32f), Y(0.58f)), PointF(X(0.50f), Y(0.40f)), PointF(X(0.68f), Y(0.58f))});
            break;
        }
        case IC_GEAR: {
            // 外圈齿 + 内圆：8 个齿用短线段表现
            float cx = X(0.5f), cy = Y(0.5f);
            float r1 = r.Width * 0.30f, r2 = r.Width * 0.40f;
            for (int i = 0; i < 8; ++i) {
                float a = (float)i * 3.14159265f / 4.0f;
                g.DrawLine(&pen, cx + r1 * cosf(a), cy + r1 * sinf(a), cx + r2 * cosf(a),
                           cy + r2 * sinf(a));
            }
            g.DrawEllipse(&pen, cx - r1 * 0.86f, cy - r1 * 0.86f, r1 * 1.72f, r1 * 1.72f);
            g.DrawEllipse(&pen, cx - r1 * 0.34f, cy - r1 * 0.34f, r1 * 0.68f, r1 * 0.68f);
            break;
        }
        case IC_PIN: {
            // 图钉
            g.DrawLine(&pen, X(0.30f), Y(0.42f), X(0.70f), Y(0.42f));
            poly({PointF(X(0.38f), Y(0.42f)), PointF(X(0.42f), Y(0.16f)), PointF(X(0.58f), Y(0.16f)),
                  PointF(X(0.62f), Y(0.42f))});
            g.DrawLine(&pen, X(0.50f), Y(0.42f), X(0.50f), Y(0.86f));
            break;
        }
        case IC_HAMBURGER: {
            for (int i = 0; i < 3; ++i)
                g.DrawLine(&pen, X(0.14f), Y(0.26f + i * 0.24f), X(0.86f), Y(0.26f + i * 0.24f));
            break;
        }
        case IC_SHARE: {
            // 分享：方框 + 右上箭头
            poly({PointF(X(0.56f), Y(0.14f)), PointF(X(0.56f), Y(0.56f))});
            poly({PointF(X(0.36f), Y(0.34f)), PointF(X(0.56f), Y(0.14f)), PointF(X(0.76f), Y(0.34f))});
            poly({PointF(X(0.20f), Y(0.36f)), PointF(X(0.20f), Y(0.86f)), PointF(X(0.80f), Y(0.86f)),
                  PointF(X(0.80f), Y(0.36f))});
            break;
        }
        case IC_CLOSE: {
            g.DrawLine(&pen, X(0.22f), Y(0.22f), X(0.78f), Y(0.78f));
            g.DrawLine(&pen, X(0.78f), Y(0.22f), X(0.22f), Y(0.78f));
            break;
        }
        case IC_MAXIMIZE: {
            g.DrawRectangle(&pen, X(0.22f), Y(0.22f), r.Width * 0.56f, r.Height * 0.56f);
            break;
        }
        case IC_RESTORE: {
            g.DrawRectangle(&pen, X(0.18f), Y(0.30f), r.Width * 0.50f, r.Height * 0.50f);
            poly({PointF(X(0.34f), Y(0.30f)), PointF(X(0.34f), Y(0.18f)), PointF(X(0.82f), Y(0.18f)),
                  PointF(X(0.82f), Y(0.66f)), PointF(X(0.68f), Y(0.66f))});
            break;
        }
        case IC_HEART:
        case IC_HEART_ON: {
            GraphicsPath hp;
            hp.AddBezier(X(0.50f), Y(0.84f), X(0.06f), Y(0.56f), X(0.10f), Y(0.20f), X(0.32f), Y(0.20f));
            hp.AddBezier(X(0.32f), Y(0.20f), X(0.44f), Y(0.20f), X(0.50f), Y(0.32f), X(0.50f), Y(0.32f));
            hp.AddBezier(X(0.50f), Y(0.32f), X(0.56f), Y(0.20f), X(0.68f), Y(0.20f), X(0.68f), Y(0.20f));
            hp.AddBezier(X(0.68f), Y(0.20f), X(0.90f), Y(0.20f), X(0.94f), Y(0.56f), X(0.50f), Y(0.84f));
            if (icon == IC_HEART_ON) {
                g.FillPath(&brush, &hp);
            } else {
                g.DrawPath(&pen, &hp);
            }
            break;
        }
        case IC_PRINT: {
            poly({PointF(X(0.30f), Y(0.30f)), PointF(X(0.30f), Y(0.12f)), PointF(X(0.70f), Y(0.12f)),
                  PointF(X(0.70f), Y(0.30f))});
            GraphicsPath* p = MakeRR(RectF(X(0.14f), Y(0.30f), r.Width * 0.72f, r.Height * 0.38f),
                                     r.Width * 0.07f);
            g.DrawPath(&pen, p);
            delete p;
            poly({PointF(X(0.30f), Y(0.66f)), PointF(X(0.30f), Y(0.88f)), PointF(X(0.70f), Y(0.88f)),
                  PointF(X(0.70f), Y(0.66f))});
            break;
        }
        case IC_SKIN: {
            // 皮肤：T 恤轮廓（领口 + 两袖 + 衣身）
            poly({PointF(X(0.36f), Y(0.16f)), PointF(X(0.64f), Y(0.16f)), PointF(X(0.80f), Y(0.28f)),
                  PointF(X(0.68f), Y(0.44f)), PointF(X(0.68f), Y(0.86f)), PointF(X(0.32f), Y(0.86f)),
                  PointF(X(0.32f), Y(0.44f)), PointF(X(0.20f), Y(0.28f))});
            // 领口：一小段下凹的弧
            GraphicsPath neck;
            neck.AddBezier(X(0.36f), Y(0.16f), X(0.42f), Y(0.30f), X(0.58f), Y(0.30f), X(0.64f), Y(0.16f));
            g.DrawPath(&pen, &neck);
            break;
        }
        case IC_EDIT: {
            // 铅笔：斜笔杆（描边）+ 实心笔尖（左下），笔尖小、笔杆长，15px 下也能认出来
            poly({PointF(X(0.40f), Y(0.62f)), PointF(X(0.74f), Y(0.22f)), PointF(X(0.84f), Y(0.32f)),
                  PointF(X(0.50f), Y(0.72f))});
            g.DrawLine(&pen, X(0.40f), Y(0.62f), X(0.50f), Y(0.72f));  // 笔杆收口
            GraphicsPath nib;
            nib.AddPolygon(std::vector<PointF>{PointF(X(0.40f), Y(0.62f)), PointF(X(0.50f), Y(0.72f)),
                                              PointF(X(0.13f), Y(0.87f))}
                               .data(),
                           3);
            g.FillPath(&brush, &nib);
            g.DrawLine(&pen, X(0.68f), Y(0.28f), X(0.78f), Y(0.38f));  // 笔杆接缝
            break;
        }
        case IC_WALLMOTION: {
            // 动态桌面：显示器里一条动态波纹 + 播放三角
            GraphicsPath* scr = MakeRR(RectF(X(0.12f), Y(0.18f), r.Width * 0.76f, r.Height * 0.52f),
                                       r.Width * 0.08f);
            g.DrawPath(&pen, scr);
            delete scr;
            g.DrawLine(&pen, X(0.50f), Y(0.70f), X(0.50f), Y(0.84f));
            g.DrawLine(&pen, X(0.34f), Y(0.84f), X(0.66f), Y(0.84f));
            GraphicsPath tri;
            tri.AddPolygon(std::vector<PointF>{PointF(X(0.42f), Y(0.32f)),
                                               PointF(X(0.42f), Y(0.56f)),
                                               PointF(X(0.64f), Y(0.44f))}
                               .data(),
                           3);
            g.FillPath(&brush, &tri);
            break;
        }
        default:
            break;
    }
}

void ViewerApp::PaintButton(Graphics& g, const Button& b) {
    RectF r((REAL)b.rc.left, (REAL)b.rc.top, (REAL)(b.rc.right - b.rc.left),
            (REAL)(b.rc.bottom - b.rc.top));
    bool hov = (b.id == hover_) && b.enabled;
    bool prs = (b.id == press_) && b.enabled;

    const bool isTitleBtn = (b.id == B_CLOSE || b.id == B_MIN || b.id == B_MAX ||
                             b.id == B_SHARE || b.id == B_MENU || b.id == B_TOPMOST ||
                             b.id == B_WALLMOTION || b.id == B_SKIN || b.id == B_EDIT || b.id == B_DWGPLUG);
    const bool isClose = (b.id == B_CLOSE);

    // 标题栏按钮：扁平，悬停浅灰底（关闭按钮悬停红底）
    if (isTitleBtn) {
        if (hov || prs) {
            Color bg = isClose ? Color(255, 232, 66, 66) : UI::Col(prs ? UI::kPressed : UI::kHover);
            SolidBrush hb(bg);
            g.FillRectangle(&hb, r);
        }
        Color fg = isClose && hov ? Color(255, 255, 255, 255)
                                  : (b.active ? UI::Col(UI::kAccent) : UI::Col(UI::kTextBtn));
        if (!b.enabled) fg = UI::Col(UI::kTextFaint);
        if (!b.text.empty()) {  // 图标 + 文字（如「编辑」）
            float s = SF(15);
            DrawIcon(g, b.icon, RectF(r.X + SF(11), r.Y + (r.Height - s) / 2.0f, s, s), fg, SF(1.4f));
            Text(g, b.text, fSmall_, RectF(r.X + SF(31), r.Y, r.Width - SF(34), r.Height), fg, 0);
            return;
        }
        float s = SF(15);
        DrawIcon(g, b.icon, RectF(r.X + (r.Width - s) / 2.0f, r.Y + (r.Height - s) / 2.0f, s, s), fg,
                 SF(1.4f));
        return;
    }

    Color bg(0, 0, 0, 0);
    if (b.primary) {
        bg = prs ? UI::Col(UI::kAccentPress) : (hov ? UI::Col(UI::kAccentHover) : UI::Col(UI::kAccent));
    } else if (!b.enabled) {
        bg = Color(0, 0, 0, 0);
    } else if (b.id == B_MORE) {
        bg = prs ? UI::Col(UI::kAccentPress) : (hov ? UI::Col(UI::kAccentHover) : UI::Col(UI::kAccent));
    } else if (prs) {
        bg = UI::Col(UI::kPressed);
    } else if (hov) {
        bg = UI::Col(UI::kHover);
    } else if (b.active) {
        bg = UI::Col(UI::kActive);
    }

    float rad = b.round ? r.Height / 2.0f : SF(8);
    FillRR(g, r, rad, bg);

    if (!b.primary && b.active && !hov && b.id != B_MORE) {
        StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), rad,
                 UI::Col(UI::kAccent, 90), 1.0f);
    }

    Color fg;
    if (b.primary || b.id == B_MORE)
        fg = Color(255, 255, 255, 255);
    else if (!b.enabled)
        fg = UI::Col(UI::kTextFaint);
    else if (b.active)
        fg = UI::Col(UI::kAccent);
    else
        fg = hov ? UI::Col(UI::kText) : UI::Col(UI::kTextBtn);

    bool hasText = !b.text.empty();
    bool hasIcon = b.icon != IC_NONE;
    float pad = SF(11);
    float iconSize = SF(16);

    if (hasIcon && hasText) {
        RectF ir(r.X + pad, r.Y + (r.Height - iconSize) / 2.0f, iconSize, iconSize);
        DrawIcon(g, b.icon, ir, fg, SF(1.5f));
        RectF tr(ir.X + iconSize + SF(7), r.Y, r.X + r.Width - pad - (ir.X + iconSize + SF(7)),
                 r.Height);
        Text(g, b.text, fBody_, tr, fg, 0);
    } else if (hasIcon) {
        float s = SF(20);
        RectF ir(r.X + (r.Width - s) / 2.0f, r.Y + (r.Height - s) / 2.0f, s, s);
        DrawIcon(g, b.icon, ir, fg, SF(1.6f));
    } else if (hasText) {
        Text(g, b.text, fBody_, RectF(r.X, r.Y, r.Width, r.Height), fg, 1, false);
    }
}

void ViewerApp::PaintToolbar(Graphics& g) {
    if (fullscreen_) return;

    // ---- 底色：标题栏 + 底部工具条（纯白，参照 2345 看图王） ----
    SolidBrush white(UI::Col(UI::kBar));
    g.FillRectangle(&white, 0.0f, 0.0f, (REAL)W_, (REAL)rcToolbar_.bottom);
    g.FillRectangle(&white, 0.0f, (REAL)rcBar_.top, (REAL)W_, (REAL)(H_ - rcBar_.top));

    SolidBrush line(UI::Col(UI::kBorder));
    g.FillRectangle(&line, 0.0f, (REAL)(rcToolbar_.bottom - 1), (REAL)W_, 1.0f);
    g.FillRectangle(&line, 0.0f, (REAL)rcBar_.top, (REAL)W_, 1.0f);

    // ---- 标题栏左侧：应用图标 + 文件名 + 尺寸/大小 - 3A 全能看图王 - 页码 缩放 ----
    float cy = (float)rcToolbar_.bottom / 2.0f;
    float ix = SF(14);
    float is = SF(17);
    DrawIcon(g, IC_IMAGE, RectF(ix, cy - is / 2.0f, is, is), UI::Col(UI::kAccent), SF(1.5f));
    float x = ix + is + SF(9);

    // 右侧按钮最左边界
    float rightLimit = (float)W_ - SF(8);
    for (const auto& b : buttons_) {
        if (b.rc.top == 0 && b.rc.bottom <= rcToolbar_.bottom && (float)b.rc.left < rightLimit)
            rightLimit = (float)b.rc.left;
    }
    rightLimit -= SF(12);
    if (cont_ && rcPdfPill_.right > rcPdfPill_.left)
        rightLimit = std::min(rightLimit, (float)rcPdfPill_.left - SF(12));

    std::wstring name = doc_.Valid() ? BaseNameOf(doc_.path) : Tr(L"3A 全能看图王");
    std::wstring meta;
    if (doc_.Valid()) {
        if (cad_) {
            meta = Tr(L" (CAD 矢量, ") + FormatSize(doc_.bytes) + Tr(L") - 3A 全能看图王");
        } else {
            wchar_t mb[96];
            swprintf(mb, 96, Tr(L" (%d×%d像素, "), doc_.w, doc_.h);
            meta = mb + FormatSize(doc_.bytes) + Tr(L") - 3A 全能看图王");
        }
    }
    std::wstring tail;
    if (doc_.Valid()) {
        if (doc_.pageCount > 1) {
            tail = Tr(L" - 第") + std::to_wstring(doc_.pageIndex + 1) + L"/" +
                   std::to_wstring(doc_.pageCount) + Tr(L"页");
        } else if (files_.size() > 1 && sel_ >= 0) {
            tail = Tr(L" - 第") + std::to_wstring(sel_ + 1) + L"/" +
                   std::to_wstring((int)files_.size()) + Tr(L"张");
        }
        wchar_t zb[24];
        swprintf(zb, 24, L" %d%%", (int)(zoom_ * 100.0f + 0.5f));
        tail += zb;
    }

    float h = (float)rcToolbar_.bottom;
    SizeF ns = MeasureText(g, name, fBody_);
    float nameW = ns.Width;
    float metaW = MeasureText(g, meta, fSmall_).Width;
    float tailW = MeasureText(g, tail, fSmall_).Width;
    float avail = rightLimit - x;
    if (nameW + metaW + tailW > avail) {
        // 先压缩文件名，保留右侧关键信息
        float keep = std::max(SF(80), avail - metaW - tailW);
        nameW = std::min(nameW, keep);
    }
    if (nameW > 0) {
        Text(g, name, fBody_, RectF(x, 0, nameW, h), UI::Col(UI::kText), 0);
        x += nameW;
    }
    if (x < rightLimit) {
        float mw = std::min(metaW, rightLimit - x);
        Text(g, meta, fSmall_, RectF(x, 0, mw, h), UI::Col(UI::kTextDim), 0);
        x += mw;
    }
    if (x < rightLimit && !tail.empty()) {
        Text(g, tail, fSmall_, RectF(x, 0, rightLimit - x, h), UI::Col(UI::kTextDim), 0);
    }

    // ---- 底部左侧：素材说明（原来状态栏里的提示） ----
    if (!doc_.note.empty()) {
        float nx = SF(18);
        float nw = (float)rcBar_.left - nx - SF(16);
        if (nw > SF(60))
            Text(g, doc_.note, fTiny_, RectF(nx, (float)rcBar_.top, nw, (float)(H_ - rcBar_.top)),
                 UI::Col(UI::kTextDim), 0);
    }

    for (const auto& b : buttons_) PaintButton(g, b);

    // ---- 多页 PDF：标题栏中间「− 1 / 17 +」（参考 PDF 阅读器的顶部控件）----
    if (cont_ && rcPdfPill_.right > rcPdfPill_.left) {
        RectF pill((REAL)rcPdfPill_.left, (REAL)rcPdfPill_.top,
                   (REAL)(rcPdfPill_.right - rcPdfPill_.left),
                   (REAL)(rcPdfPill_.bottom - rcPdfPill_.top));
        FillRR(g, pill, pill.Height / 2.0f, UI::Col(UI::kThumbBg));
        StrokeRR(g, RectF(pill.X + 0.5f, pill.Y + 0.5f, pill.Width - 1.0f, pill.Height - 1.0f),
                 pill.Height / 2.0f, UI::Col(UI::kBorder), 1.0f);
        auto zone = [&](const RECT& rr) {
            RectF z((REAL)rr.left, (REAL)rr.top, (REAL)(rr.right - rr.left),
                    (REAL)(rr.bottom - rr.top));
            FillRR(g, z, z.Height / 2.0f, UI::Col(UI::kHover));
        };
        if (hoverPdf_ == 1) zone(rcPdfMinus_);
        if (hoverPdf_ == 2) zone(rcPdfPlus_);

        float is = SF(13);
        DrawIcon(g, IC_MINUS,
                 RectF((REAL)rcPdfMinus_.left + ((REAL)(rcPdfMinus_.right - rcPdfMinus_.left) - is) / 2.0f,
                       pill.Y + (pill.Height - is) / 2.0f, is, is),
                 UI::Col(hoverPdf_ == 1 ? UI::kText : UI::kTextBtn), SF(1.6f));
        DrawIcon(g, IC_PLUS,
                 RectF((REAL)rcPdfPlus_.left + ((REAL)(rcPdfPlus_.right - rcPdfPlus_.left) - is) / 2.0f,
                       pill.Y + (pill.Height - is) / 2.0f, is, is),
                 UI::Col(hoverPdf_ == 2 ? UI::kText : UI::kTextBtn), SF(1.6f));

        std::wstring pg = std::to_wstring(doc_.pageIndex + 1) + L" / " + std::to_wstring(doc_.pageCount);
        Text(g, pg, fSmall_,
             RectF((REAL)rcPdfMinus_.right, pill.Y, (REAL)(rcPdfPlus_.left - rcPdfMinus_.right),
                   pill.Height),
             UI::Col(UI::kText), 1, false);
    }
}

void ViewerApp::PaintSidebar(Graphics& g) {
    if (!sidebar_ || fullscreen_ || rcSide_.right <= 0) return;

    SolidBrush panel(UI::Col(UI::kPanel));
    g.FillRectangle(&panel, (REAL)rcSide_.left, (REAL)rcSide_.top, (REAL)(rcSide_.right - rcSide_.left),
                    (REAL)(rcSide_.bottom - rcSide_.top));

    SolidBrush line(UI::Col(UI::kBorder));
    g.FillRectangle(&line, (REAL)(rcSide_.right - 1), (REAL)rcSide_.top, 1.0f,
                    (REAL)(rcSide_.bottom - rcSide_.top));

    // ---- 头部 ----
    int headH = SideHeadH();
    const bool pages = PagesMode();
    const bool marks = MarksTab();
    const int count = ListCount();
    std::wstring title;
    if (!pages && files_.size() > 1) {
        title = folder_.empty() ? Tr(L"未打开文件夹") : BaseNameOf(folder_);
    } else if (!files_.empty()) {
        int i = (sel_ >= 0 && sel_ < (int)files_.size()) ? sel_ : 0;
        title = files_[i].name;
    } else {
        title = Tr(L"未打开文件");
    }
    float titleW = (float)(rcSide_.right - rcSide_.left) - SF(16) - SF(44);
    RectF titleR((REAL)rcSide_.left + SF(16), (REAL)rcSide_.top + SF(10), titleW, SF(22));
    Text(g, title, fBold_, titleR, UI::Col(UI::kText), 0, true);

    std::wstring sub;
    if (marks) {
        sub = Tr(L"共 ") + std::to_wstring(count) + Tr(L" 条书签");
    } else if (pages) {
        sub = Tr(L"共 ") + std::to_wstring(count) + Tr(L" 页");
    } else if (files_.size() > 1) {
        sub = Tr(L"共 ") + std::to_wstring(count) + Tr(L" 张图片");
    } else if (!files_.empty()) {
        sub = FormatSize(files_[0].size);
    }
    RectF subR((REAL)rcSide_.left + SF(16), (REAL)rcSide_.top + SF(30),
               (REAL)(rcSide_.right - rcSide_.left) - SF(32), SF(18));
    Text(g, sub, fSmall_, subR, UI::Col(UI::kTextDim), 0);

    // 关闭按钮
    if (rcSideClose_.right > rcSideClose_.left) {
        RectF cb((REAL)rcSideClose_.left, (REAL)rcSideClose_.top,
                 (REAL)(rcSideClose_.right - rcSideClose_.left),
                 (REAL)(rcSideClose_.bottom - rcSideClose_.top));
        bool hov = (sideHover_ == 1);
        if (hov) FillRR(g, cb, SF(6), UI::Col(UI::kHover));
        Pen pen(UI::Col(hov ? UI::kText : UI::kTextDim), SF(1.5f));
        float m = SF(7);
        g.DrawLine(&pen, cb.X + m, cb.Y + m, cb.X + cb.Width - m, cb.Y + cb.Height - m);
        g.DrawLine(&pen, cb.X + cb.Width - m, cb.Y + m, cb.X + m, cb.Y + cb.Height - m);
    }

    // 页面 / 书签 页签
    if (!bookmarks_.empty() && rcSideTabA_.right > rcSideTabA_.left) {
        auto tab = [&](const RECT& r, const wchar_t* label, int tabId, int hoverId) {
            RectF tr((REAL)r.left, (REAL)r.top, (REAL)(r.right - r.left), (REAL)(r.bottom - r.top));
            bool on = (sideTab_ == tabId);
            bool hov = (sideHover_ == hoverId);
            FillRR(g, tr, SF(6), UI::Col(on ? UI::kActive : (hov ? UI::kHover : UI::kThumbBg)));
            if (on) StrokeRR(g, RectF(tr.X + 0.5f, tr.Y + 0.5f, tr.Width - 1, tr.Height - 1), SF(6),
                             UI::Col(UI::kAccent, 150), SF(1.0f));
            Text(g, label, on ? fBold_ : fSmall_, tr,
                 UI::Col(on ? UI::kAccentHover : UI::kTextDim), 1, false);
        };
        tab(rcSideTabA_, Tr(L"页面"), 0, 2);
        tab(rcSideTabB_, Tr(L"书签"), 1, 3);
    }

    // 排序按钮（只有文件列表才有）
    if (rcSortBtn_.right > rcSortBtn_.left) {
        RectF sb((REAL)rcSortBtn_.left, (REAL)rcSortBtn_.top, (REAL)(rcSortBtn_.right - rcSortBtn_.left),
                 (REAL)(rcSortBtn_.bottom - rcSortBtn_.top));
        bool hov = hoverSort_;
        FillRR(g, sb, SF(6), UI::Col(hov ? UI::kHover : UI::kThumbBg));
        DrawIcon(g, IC_SORT, RectF(sb.X + SF(7), sb.Y + SF(4), SF(12), SF(12)),
                 UI::Col(hov ? UI::kText : UI::kTextDim), SF(1.3f));
        RectF tr(sb.X + SF(23), sb.Y, sb.Width - SF(26), sb.Height);
        const wchar_t* modeName = sortMode_ == 1 ? Tr(L"大小") : (sortMode_ == 2 ? Tr(L"时间") : Tr(L"名称"));
        Text(g, modeName, fSmall_, tr, UI::Col(hov ? UI::kText : UI::kTextDim), 0);
    }

    // ---- 列表 ----
    int listTop = rcSide_.top + headH;
    int listH = rcSide_.bottom - listTop;
    if (listH <= 0) return;

    GraphicsState st = g.Save();
    g.SetClip(RectF((REAL)rcSide_.left, (REAL)listTop, (REAL)(rcSide_.right - rcSide_.left),
                    (REAL)listH));

    int rh = RowH();
    int first = scroll_ / rh;
    int visible = listH / rh + 2;
    int last = std::min(count, first + visible);

    for (int i = first; i < last; ++i) {
        int top = listTop + i * rh - scroll_;
        bool selected = marks ? (i < (int)bookmarks_.size() && bookmarks_[i].page == doc_.pageIndex)
                              : (pages ? (i == doc_.pageIndex) : (i == sel_));
        bool hovered = (i == hoverRow_) && !selected;

        // ---- 书签：缩进文字行 ----
        if (marks) {
            RectF row((REAL)rcSide_.left + SF(8), (REAL)top + SF(2),
                      (REAL)(rcSide_.right - rcSide_.left) - SF(18), (REAL)rh - SF(4));
            if (selected) FillRR(g, row, SF(7), UI::Col(UI::kSelected));
            else if (hovered) FillRR(g, row, SF(7), UI::Col(UI::kRowHover));
            if (selected)
                FillRR(g, RectF(row.X + SF(1), row.Y + SF(8), SF(3), row.Height - SF(16)), SF(1.5f),
                       UI::Col(UI::kAccent));

            float ind = SF(12) + bookmarks_[i].level * SF(14);
            float lim = row.Width * 0.55f;
            if (ind > lim) ind = lim;
            Text(g, bookmarks_[i].title, selected ? fBold_ : fBody_,
                 RectF(row.X + ind, row.Y, row.Width - ind - SF(10), row.Height),
                 selected ? UI::Col(UI::kAccentHover) : UI::Col(UI::kTextBtn), 0);
            continue;
        }

        // ---- 页码卡片：大缩略图 + 下方页码 ----
        if (pages) {
            if (!cfg_.pageCards) {
                // 紧凑列表：小缩略图 + 第 n 页
                RectF row((REAL)rcSide_.left + SF(8), (REAL)top + SF(2),
                          (REAL)(rcSide_.right - rcSide_.left) - SF(18), (REAL)rh - SF(4));
                if (selected) FillRR(g, row, SF(7), UI::Col(UI::kSelected));
                else if (hovered) FillRR(g, row, SF(7), UI::Col(UI::kRowHover));
                if (selected)
                    FillRR(g, RectF(row.X + SF(1), row.Y + SF(8), SF(3), row.Height - SF(16)),
                           SF(1.5f), UI::Col(UI::kAccent));

                float bs = row.Height - SF(10);
                RectF box(row.X + SF(8), row.Y + SF(5), bs, bs);
                FillRR(g, box, SF(4), UI::Col(UI::kThumbBg));
                ThumbInfo* t = GetPageThumb(i);
                if (t && t->bmp) {
                    float scale = std::min(box.Width / (float)t->w, box.Height / (float)t->h);
                    float dw = t->w * scale, dh = t->h * scale;
                    GraphicsState st2 = g.Save();
                    GraphicsPath* clip = MakeRR(box, SF(4));
                    g.SetClip(clip, CombineModeIntersect);
                    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
                    g.DrawImage(t->bmp,
                                RectF(box.X + (box.Width - dw) / 2.0f,
                                      box.Y + (box.Height - dh) / 2.0f, dw, dh));
                    g.Restore(st2);
                    delete clip;
                } else {
                    RequestPageThumb(i);
                }
                wchar_t num[32];
                swprintf(num, 32, Tr(L"第 %d 页"), i + 1);
                Text(g, num, selected ? fBold_ : fBody_,
                     RectF(box.X + box.Width + SF(10), row.Y, row.Width - bs - SF(24),
                           row.Height),
                     selected ? UI::Col(UI::kAccentHover) : UI::Col(UI::kTextBtn), 0);
                continue;
            }
            float cw2 = (float)(rcSide_.right - rcSide_.left) - SF(24);
            RectF card((REAL)rcSide_.left + SF(12), (REAL)top + SF(5), cw2, (REAL)rh - SF(10));
            if (selected) FillRR(g, card, SF(10), UI::Col(UI::kSelected));
            else if (hovered) FillRR(g, card, SF(10), UI::Col(UI::kRowHover));
            if (selected)
                StrokeRR(g,
                         RectF(card.X + 0.5f, card.Y + 0.5f, card.Width - 1.0f, card.Height - 1.0f),
                         SF(10), UI::Col(UI::kAccent, 170), SF(1.3f));

            float labelH = SF(24);
            RectF box(card.X + SF(9), card.Y + SF(8), card.Width - SF(18),
                      card.Height - SF(8) - labelH - SF(6));
            FillRR(g, box, SF(6), UI::Col(UI::kThumbBg));

            ThumbInfo* t = GetPageThumb(i);
            if (t && t->bmp) {
                float pad = SF(3);
                float bw = box.Width - pad * 2.0f, bh = box.Height - pad * 2.0f;
                float scale = std::min(bw / (float)t->w, bh / (float)t->h);
                float dw = t->w * scale, dh = t->h * scale;
                GraphicsState st2 = g.Save();
                GraphicsPath* clip = MakeRR(box, SF(6));
                g.SetClip(clip, CombineModeIntersect);
                g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
                g.DrawImage(t->bmp,
                            RectF(box.X + (box.Width - dw) / 2.0f, box.Y + (box.Height - dh) / 2.0f,
                                  dw, dh));
                g.Restore(st2);
                delete clip;
            } else {
                RequestPageThumb(i);
                float is = SF(22);
                DrawIcon(g, IC_IMAGE,
                         RectF(box.X + (box.Width - is) / 2.0f, box.Y + (box.Height - is) / 2.0f, is, is),
                         UI::Col(UI::kTextFaint), SF(1.6f));
            }

            wchar_t num[16];
            swprintf(num, 16, L"%d", i + 1);
            RectF lab(card.X, card.Y + card.Height - labelH - SF(1), card.Width, labelH);
            Text(g, num, selected ? fBold_ : fSmall_, lab,
                 selected ? UI::Col(UI::kText) : UI::Col(UI::kTextDim), 1, false);
            continue;
        }

        RectF row((REAL)rcSide_.left + SF(8), (REAL)top + SF(2),
                  (REAL)(rcSide_.right - rcSide_.left) - SF(18), (REAL)rh - SF(4));

        if (selected) FillRR(g, row, SF(9), UI::Col(UI::kSelected));
        else if (hovered) FillRR(g, row, SF(9), UI::Col(UI::kRowHover));

        if (selected) {
            FillRR(g, RectF(row.X + SF(1), row.Y + SF(11), SF(3), row.Height - SF(22)), SF(1.5f),
                   UI::Col(UI::kAccent));
        }

        // 缩略图
        float ts = SF(38);
        RectF thumb(row.X + SF(11), row.Y + (row.Height - ts) / 2.0f, ts, ts);
        FillRR(g, thumb, SF(7), UI::Col(UI::kThumbBg));

        ThumbInfo* t = GetThumb(i);
        if (t && t->bmp) {
            GraphicsState st2 = g.Save();
            GraphicsPath* clip = MakeRR(thumb, SF(7));
            g.SetClip(clip, CombineModeIntersect);
            float scale = std::min(ts / (float)t->w, ts / (float)t->h);
            float dw = t->w * scale, dh = t->h * scale;
            g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            g.DrawImage(t->bmp, RectF(thumb.X + (ts - dw) / 2.0f, thumb.Y + (ts - dh) / 2.0f, dw, dh));
            g.Restore(st2);
            delete clip;
            // 缩略图格式角标
            if (cfg_.badge) {
                size_t d2 = files_[i].name.find_last_of(L'.');
                if (d2 != std::wstring::npos) {
                    std::wstring ext = files_[i].name.substr(d2 + 1);
                    for (auto& c : ext) c = (wchar_t)towupper(c);
                    if (ext.size() > 4) ext = ext.substr(0, 4);
                    float bw2 = SF(24), bh2 = SF(13);
                    RectF bad(thumb.X + thumb.Width - bw2 - SF(1), thumb.Y + thumb.Height - bh2 - SF(1),
                              bw2, bh2);
                    FillRR(g, bad, SF(3), Color(210, 10, 12, 16));
                    Text(g, ext, fTiny_, bad, Color(235, 236, 242, 248), 1, false);
                }
            }
        } else {
            RequestThumb(i);
            float is = SF(18);
            DrawIcon(g, IC_IMAGE,
                     RectF(thumb.X + (ts - is) / 2.0f, thumb.Y + (ts - is) / 2.0f, is, is),
                     UI::Col(UI::kTextFaint), SF(1.4f));
        }

        // 文本
        float tx = thumb.X + ts + SF(11);
        float tw = row.X + row.Width - tx - SF(10);
        Color nameCol = selected ? UI::Col(UI::kText) : UI::Col(RGB(210, 216, 226));
        if (!selected && !hovered) nameCol = UI::Col(UI::kTextBtn);
        Text(g, files_[i].name, fBody_, RectF(tx, row.Y + SF(9), tw, SF(19)), nameCol, 0);

        std::wstring meta = FormatSize(files_[i].size);
        Text(g, meta, fSmall_, RectF(tx, row.Y + SF(29), tw, SF(17)), UI::Col(UI::kTextFaint), 0);
    }

    g.Restore(st);

    // ---- 滚动条 ----
    int total = count * rh;
    if (total > listH) {
        float trackH = (float)listH - SF(8);
        float thumbH = trackH * (float)listH / (float)total;
        if (thumbH < SF(28)) thumbH = SF(28);
        int maxScroll = total - listH;
        float pos = maxScroll > 0 ? (float)scroll_ / (float)maxScroll : 0.0f;
        float y = (float)listTop + SF(4) + pos * (trackH - thumbH);
        FillRR(g,
               RectF((REAL)(rcSide_.right - S(8)), y, SF(3), thumbH), SF(1.5f),
               UI::Col(UI::kTextFaint, 150));
    }

    // 让主线程分帧解码可见缩略图
    if ((!pendingThumbs_.empty() || !pendingPages_.empty()) && !thumbPosted_) {
        thumbPosted_ = true;
        PostMessageW(hwnd_, WM_APP_THUMB, 0, 0);
    }
}

void ViewerApp::PaintEmptyState(Graphics& g) {
    float cw = (float)(rcCanvas_.right - rcCanvas_.left);
    float ch = (float)(rcCanvas_.bottom - rcCanvas_.top);
    float boxW = SF(470), boxH = SF(312);
    if (boxW > cw - SF(40)) boxW = cw - SF(40);
    RectF box((float)rcCanvas_.left + (cw - boxW) / 2.0f, (float)rcCanvas_.top + (ch - boxH) / 2.0f,
              boxW, boxH);

    FillRR(g, box, SF(18), UI::Col(UI::kPanel));

    // 虚线边框
    {
        GraphicsPath* p = MakeRR(box, SF(18));
        Pen pen(UI::Col(UI::kBorder), SF(1.4f));
        pen.SetDashStyle(DashStyleDash);
        pen.SetDashPattern(std::vector<REAL>{4.0f, 4.0f}.data(), 2);
        g.DrawPath(&pen, p);
        delete p;
    }

    float iconS = SF(56);
    DrawIcon(g, IC_IMAGE, RectF(box.X + (boxW - iconS) / 2.0f, box.Y + SF(52), iconS, iconS),
             UI::Col(UI::kTextFaint, 220), SF(2.4f));

    std::wstring line1 = errMsg_.empty() ? Tr(L"把图片拖到这里") : errMsg_;
    Text(g, line1, fTitle_, RectF(box.X, box.Y + SF(120), boxW, SF(26)), UI::Col(UI::kText), 1);

    std::wstring line2 = folder_.empty() ? Tr(L"按 Ctrl+O 打开、拖进来，或双击这里打开图片")
                                         : Tr(L"也可以点击左侧列表切换图片");
    Text(g, line2, fBody_, RectF(box.X, box.Y + SF(152), boxW, SF(22)), UI::Col(UI::kTextDim), 1);

    // 支持的全部格式：四行排开
    static const wchar_t* kFmtLines[] = {
        L"JPG · JPEG · PNG · BMP · GIF · WebP · TIFF · TIF · ICO · CUR",
        L"HEIC · HEIF · AVIF · JXR · QOI · DDS · EXR · PSD · PSB",
        L"PDF · AI · EPS · PS · SVG · CDR · DXF · DWG · EMF · WMF",
        L"RAW：CR2 · CR3 · NEF · ARW · DNG · RAF · ORF · RW2"};
    for (int i = 0; i < 4; ++i) {
        Text(g, kFmtLines[i], fSmall_, RectF(box.X + SF(20), box.Y + SF(188) + i * SF(20),
                                            boxW - SF(40), SF(18)),
             UI::Col(UI::kTextFaint), 1);
    }
}

// 多页 PDF：整本竖排，按滚动位置只画可见页
void ViewerApp::ContPaint(Graphics& g) {
    if (!doc_.Valid() || doc_.pageCount <= 0) return;
    int targetW = (int)ContPageW();
    if (targetW < 120) targetW = 120;
    if (targetW > 10000) targetW = 10000;
    if (contRenderW_ != 0 && std::abs(contRenderW_ - targetW) > targetW / 12) ContClear();

    float pw = ContPageW();
    float ph = ContPageH();
    float cx = (float)rcCanvas_.left + ((float)(rcCanvas_.right - rcCanvas_.left) - pw) / 2.0f +
               contPanX_;

    GraphicsState st = g.Save();
    {
        GraphicsPath clip;
        clip.AddRectangle(RectF((REAL)rcCanvas_.left, (REAL)rcCanvas_.top,
                                (REAL)(rcCanvas_.right - rcCanvas_.left),
                                (REAL)(rcCanvas_.bottom - rcCanvas_.top)));
        g.SetClip(&clip);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

        for (int i = 0; i < doc_.pageCount; ++i) {
            float y = (float)rcCanvas_.top + ContPageY(i);
            if (y > (float)rcCanvas_.bottom) break;
            if (y + ph < (float)rcCanvas_.top) continue;
            RectF r(cx, y, pw, ph);

            SolidBrush shadow(Color(26, 0, 0, 0));
            g.FillRectangle(&shadow, RectF(r.X + SF(2), r.Y + SF(3), r.Width, r.Height));
            SolidBrush paper(Color(255, 255, 255, 255));
            g.FillRectangle(&paper, r);

            auto it = contPages_.find(i);
            if (it != contPages_.end() && it->second->bmp) {
                g.DrawImage(it->second->bmp, r, 0.0f, 0.0f, (REAL)it->second->bmp->GetWidth(),
                            (REAL)it->second->bmp->GetHeight(), UnitPixel);
            } else {
                ContRequest(i);
                wchar_t buf[64];
                swprintf(buf, 64, Tr(L"正在渲染第 %d / %d 页…"), i + 1, doc_.pageCount);
                Text(g, buf, fSmall_, RectF(r.X, r.Y + ph / 2.0f - SF(10), r.Width, SF(20)),
                     UI::Col(UI::kTextDim), 1, false);
            }

            Pen edge(Color(24, 0, 0, 0), 1.0f);
            g.DrawRectangle(&edge, r);

            wchar_t tag[16];
            swprintf(tag, 16, L"%d", i + 1);
            Text(g, tag, fTiny_, RectF(r.X + SF(7), r.Y + SF(5), SF(46), SF(16)),
                 UI::Col(UI::kTextDim), 0, false);
        }
    }
    g.Restore(st);

    // 右侧细滚动条：整本位置一览
    float view = (float)(rcCanvas_.bottom - rcCanvas_.top);
    float total = ContContentH();
    if (total > view + 1.0f) {
        float trackX = (float)rcCanvas_.right - SF(9);
        float trackY = (float)rcCanvas_.top + SF(4);
        float trackH = view - SF(8);
        float thumbH = std::max(SF(30), trackH * view / total);
        if (thumbH > trackH) thumbH = trackH;
        float thumbY = trackY + (trackH - thumbH) * (contScroll_ / (total - view));
        FillRR(g, RectF(trackX, trackY, SF(4), trackH), SF(2), Color(20, 0, 0, 0));
        FillRR(g, RectF(trackX, thumbY, SF(4), thumbH), SF(2), Color(105, 108, 112, 118));
    }
}

void ViewerApp::PaintCanvas(Graphics& g) {
    // 全屏时按设置取底色：透明=显示桌面壁纸；不透明=纯黑
    Color canvasCol = UI::Col(UI::kCanvas);
    if (fullscreen_) {
        if (slideOn_) {
            canvasCol = (cfg_.slideBg == 1) ? Color(255, 40, 43, 48)
                                            : (cfg_.slideBg == 2 ? Color(255, 246, 246, 248) : Color(255, 0, 0, 0));
        } else {
            canvasCol = (cfg_.fsBg == 1) ? Color(255, 0, 0, 0) : Color(255, 18, 20, 24);
        }
    }
    SolidBrush bg(canvasCol);
    g.FillRectangle(&bg, (REAL)rcCanvas_.left, (REAL)rcCanvas_.top,
                    (REAL)(rcCanvas_.right - rcCanvas_.left),
                    (REAL)(rcCanvas_.bottom - rcCanvas_.top));
    if (cad_) {  // CAD 图纸：整个画布用纯黑底
        SolidBrush cadBg(Color(255, 0, 0, 0));
        g.FillRectangle(&cadBg, (REAL)rcCanvas_.left, (REAL)rcCanvas_.top,
                        (REAL)(rcCanvas_.right - rcCanvas_.left),
                        (REAL)(rcCanvas_.bottom - rcCanvas_.top));
    }
    if (fullscreen_ && !slideOn_ && cfg_.fsBg == 0) {
        Gdiplus::Bitmap* wp = Wallpaper();
        if (wp) {
            g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            g.DrawImage(wp, RectF((REAL)rcCanvas_.left, (REAL)rcCanvas_.top,
                                  (REAL)(rcCanvas_.right - rcCanvas_.left),
                                  (REAL)(rcCanvas_.bottom - rcCanvas_.top)));
        }
    }

    if (!doc_.Valid()) {
        PaintEmptyState(g);
        return;
    }

    if (cont_) {  // 多页 PDF：整本竖排连续阅读
        ContPaint(g);
        return;
    }

    RectF r = ImageRect();

    GraphicsState st = g.Save();
    {
        GraphicsPath clip;
        clip.AddRectangle(RectF((REAL)rcCanvas_.left, (REAL)rcCanvas_.top,
                                (REAL)(rcCanvas_.right - rcCanvas_.left),
                                (REAL)(rcCanvas_.bottom - rcCanvas_.top)));
        g.SetClip(&clip);

        // 白底只给真正不透明的图（扫描稿、照片）；带 alpha 的 PNG 铺棋盘格，
        // 透明区域如实透出，不再被白底“洗”掉。
        if (!cad_) {
            if (doc_.hasAlpha) {
                FillChecker(g, r, SF(10));
            } else {
                SolidBrush whiteBg(Color(255, 255, 255, 255));
                g.FillRectangle(&whiteBg, r);
            }
        }

        if (cad_) {
            // CAD 用双精度计算视图中心，深度放大/平移时不因大数相减丢精度
            double ccx = (double)rcCanvas_.left + (double)(rcCanvas_.right - rcCanvas_.left) / 2.0 + panX_;
            double ccy = (double)rcCanvas_.top + (double)(rcCanvas_.bottom - rcCanvas_.top) / 2.0 + panY_;
            g.TranslateTransform((REAL)ccx, (REAL)ccy);
        } else {
            g.TranslateTransform(r.X + r.Width / 2.0f, r.Y + r.Height / 2.0f);
        }
        if (doc_.rotation) g.RotateTransform((REAL)doc_.rotation);

        if (cad_) {
            // CAD 大图重绘/平移/悬停时始终贴离屏缓存；缩放变化时先拉伸旧缓存保证跟手，
            // 停止操作后由后台线程按新缩放重建清晰缓存再替换
            bool hasCache = cadCache_ && cadCacheScene_ == cad_.get() && cadCacheW_ > 0 &&
                            cadCacheH_ > 0;
            if (hasCache) {
                bool exact = std::fabs((double)cadCacheZoom_ - (double)zoom_) <=
                             1e-6 * std::max(1.0, (double)zoom_);
                g.SetInterpolationMode(exact ? InterpolationModeNearestNeighbor
                                             : InterpolationModeBilinear);
                g.SetPixelOffsetMode(PixelOffsetModeHalf);
                if (cadCacheView_) {
                    // 高倍视口快照：与屏幕 1:1，按缓存时的 pan 锚定场景原点；
                    // 缩放已变化（等待后台重建）时才临时按比例拉伸
                    float k = exact ? 1.0f : (float)(zoom_ / cadCacheZoom_);
                    float ox = -((float)cadCacheW_ / 2.0f + cadCachePanX_);
                    float oy = -((float)cadCacheH_ / 2.0f + cadCachePanY_);
                    g.DrawImage(cadCache_,
                                RectF(ox * k, oy * k, (float)cadCacheW_ * k,
                                      (float)cadCacheH_ * k),
                                0.0f, 0.0f, (REAL)cadCacheW_, (REAL)cadCacheH_, UnitPixel);
                } else {
                    float dw = (float)doc_.w * zoom_;
                    float dh = (float)doc_.h * zoom_;
                    g.DrawImage(cadCache_, RectF(-dw / 2.0f, -dh / 2.0f, dw, dh), 0.0f, 0.0f,
                                (REAL)cadCacheW_, (REAL)cadCacheH_, UnitPixel);
                }
            } else {
                // 首次打开尚无缓存时才走矢量直接绘制
                PaintCadScene(g, *cad_, zoom_);
            }
        } else {
            float dw = (float)doc_.w * zoom_;
            float dh = (float)doc_.h * zoom_;
            bool useCache = dispCache_ && dispCacheGen_ == doc_.generation && dispCacheW_ > 0 &&
                            dispCacheH_ > 0 && cfg_.zoomHq && zoom_ <= 2.0f;
            if (useCache) {
                // 大图重绘/拖动时直接用按当前缩放预算好的显示位图，避免每帧对原图做双三次重采样
                g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
                g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
                g.DrawImage(dispCache_, RectF(-dw / 2.0f, -dh / 2.0f, dw, dh), 0.0f, 0.0f,
                            (REAL)dispCacheW_, (REAL)dispCacheH_, UnitPixel);
            } else {
                g.SetInterpolationMode((!cfg_.zoomHq || zoom_ > 2.0f) ? InterpolationModeNearestNeighbor
                                                                      : InterpolationModeHighQualityBicubic);
                g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
                g.DrawImage(doc_.bmp, RectF(-dw / 2.0f, -dh / 2.0f, dw, dh), 0.0f, 0.0f, (REAL)doc_.w,
                            (REAL)doc_.h, UnitPixel);
            }
        }
    }
    g.Restore(st);

    // 画布边框一两像素的描边，让图片与背景分界更清楚
    Pen edge(Color(26, 0, 0, 0), 1.0f);
    g.DrawRectangle(&edge, r.X, r.Y, r.Width, r.Height);

    if (cad_) PaintCadOverlay(g);

    // 幻灯片淡入淡出：上一张压在当前张上逐渐消失
    if (slidePrev_ && slideFade_ < 100) {
        BYTE a = (BYTE)(255 * (100 - slideFade_) / 100);
        Gdiplus::ImageAttributes ia;
        Gdiplus::ColorMatrix cm = {};
        cm.m[0][0] = 1; cm.m[1][1] = 1; cm.m[2][2] = 1; cm.m[3][3] = 1;
        cm.m[3][0] = 0; cm.m[3][1] = 0; cm.m[3][2] = 0;
        float al = a / 255.0f;
        cm.m[3][3] = al;
        ia.SetColorMatrix(&cm);
        GraphicsState st2 = g.Save();
        GraphicsPath clip;
        clip.AddRectangle(RectF((REAL)rcCanvas_.left, (REAL)rcCanvas_.top,
                                (REAL)(rcCanvas_.right - rcCanvas_.left),
                                (REAL)(rcCanvas_.bottom - rcCanvas_.top)));
        g.SetClip(&clip);
        g.DrawImage(slidePrev_, RectF(r.X, r.Y, r.Width, r.Height), 0.0f, 0.0f,
                    (REAL)slidePrev_->GetWidth(), (REAL)slidePrev_->GetHeight(), UnitPixel, &ia);
        g.Restore(st2);
    }

    // ---- 左右悬浮翻页箭头（参照 2345 看图王：半透明白圆 + 灰色箭头） ----
    if (!cropOn_ && (files_.size() > 1 || PagesMode())) {
        auto arrow = [&](const RECT& rr, bool left, bool hov) {
            RectF a((REAL)rr.left, (REAL)rr.top, (REAL)(rr.right - rr.left),
                    (REAL)(rr.bottom - rr.top));
            float rad = a.Height / 2.0f;
            FillRR(g, RectF(a.X + SF(0.5f), a.Y + SF(2.0f), a.Width, a.Height), rad,
                   Color(16, 0, 0, 0));
            FillRR(g, a, rad, Color(hov ? 240 : 210, 255, 255, 255));
            StrokeRR(g, RectF(a.X + 0.5f, a.Y + 0.5f, a.Width - 1.0f, a.Height - 1.0f), rad,
                     Color(hov ? 190 : 105, 150, 155, 162), 1.0f);
            float s = a.Width * 0.32f;
            DrawIcon(g, left ? IC_CHEV_LEFT : IC_CHEV_RIGHT,
                     RectF(a.X + (a.Width - s) / 2.0f, a.Y + (a.Height - s) / 2.0f, s, s),
                     hov ? UI::Col(UI::kAccent) : Color(255, 122, 126, 134), SF(2.0f));
        };
        // 窗口模式与全屏一致：平时隐藏，鼠标靠到画面左侧/右侧或压在箭头上才浮出
        bool showL = fsNearL_ || hover_ == B_PREV;
        bool showR = fsNearR_ || hover_ == B_NEXT;
        if (showL) arrow(rcArrowL_, true, hover_ == B_PREV);
        if (showR) arrow(rcArrowR_, false, hover_ == B_NEXT);
    }
}

void ViewerApp::PaintCadOverlay(Graphics& g) {
    if (!cad_) return;

    // ---- 测量线与距离标注 ----
    if (!cadMeasure_.empty()) {
        auto P = [&](double wx, double wy) -> PointF {
            float sx = 0, sy = 0;
            CadWorldToScreen(wx, wy, sx, sy);
            return PointF(sx, sy);
        };
        PointF a = P(cadMeasure_[0].first, cadMeasure_[0].second);
        bool hasB = cadMeasure_.size() >= 2;
        PointF b = hasB ? P(cadMeasure_[1].first, cadMeasure_[1].second)
                        : (cadHasCur_ ? P(cadCurX_, cadCurY_) : a);
        Pen mp(Color(255, 255, 86, 86), 1.6f);
        mp.SetDashStyle(hasB ? DashStyleSolid : DashStyleDash);
        if (hasB || cadHasCur_) g.DrawLine(&mp, a.X, a.Y, b.X, b.Y);
        auto dot = [&](PointF p) {
            SolidBrush br(Color(255, 255, 86, 86));
            g.FillEllipse(&br, p.X - SF(3.5f), p.Y - SF(3.5f), SF(7), SF(7));
        };
        dot(a);
        if (hasB || cadHasCur_) dot(b);
        if (hasB) {
            double dx = cadMeasure_[1].first - cadMeasure_[0].first;
            double dy = cadMeasure_[1].second - cadMeasure_[0].second;
            double dist = std::sqrt(dx * dx + dy * dy);
            wchar_t db[96];
            if (dist >= 1000.0)
                swprintf(db, 96, L"距离 %.2f  (%.3f m)", dist, dist / 1000.0);
            else
                swprintf(db, 96, L"距离 %.2f", dist);
            float mx = (a.X + b.X) / 2.0f, my = (a.Y + b.Y) / 2.0f;
            SizeF ts = MeasureText(g, db, fSmall_);
            RectF lr(mx - ts.Width / 2.0f - SF(8), my - ts.Height - SF(12),
                     ts.Width + SF(16), ts.Height + SF(8));
            FillRR(g, lr, SF(5), Color(230, 28, 30, 34));
            Text(g, db, fSmall_, lr, Color(255, 255, 220, 120), 1, false);
        }
    }

    // 测量吸附点标记（吸附到边/端点时显示绿色方框 + 十字）
    if (cadMeasureOn_ && cadSnapActive_) {
        float sx = 0, sy = 0;
        if (CadWorldToScreen(cadSnapX_, cadSnapY_, sx, sy)) {
            float s = SF(5.0f);
            Pen sp(Color(255, 90, 235, 130), 1.5f);
            g.DrawRectangle(&sp, sx - s, sy - s, s * 2, s * 2);
            g.DrawLine(&sp, sx - s * 1.8f, sy, sx + s * 1.8f, sy);
            g.DrawLine(&sp, sx, sy - s * 1.8f, sx, sy + s * 1.8f);
        }
    }

    if (rcCadBar_.right <= rcCadBar_.left) return;
    static const wchar_t* labels[6] = {L"放大", L"缩小", L"适应", L"1:1", L"测量", L"清除"};
    RectF bar((REAL)rcCadBar_.left, (REAL)rcCadBar_.top, (REAL)(rcCadBar_.right - rcCadBar_.left),
              (REAL)(rcCadBar_.bottom - rcCadBar_.top));
    FillRR(g, bar, SF(10), Color(225, 28, 30, 34));
    StrokeRR(g, RectF(bar.X + 0.5f, bar.Y + 0.5f, bar.Width - 1.0f, bar.Height - 1.0f), SF(10),
             Color(70, 255, 255, 255), 1.0f);
    for (int i = 0; i < 6; ++i) {
        if (rcCadBtn_[i].right <= rcCadBtn_[i].left) continue;
        RectF br((REAL)rcCadBtn_[i].left, (REAL)rcCadBtn_[i].top,
                 (REAL)(rcCadBtn_[i].right - rcCadBtn_[i].left),
                 (REAL)(rcCadBtn_[i].bottom - rcCadBtn_[i].top));
        bool active = (i == 4 && cadMeasureOn_);
        bool hov = (cadHover_ == i + 1);
        if (active)
            FillRR(g, br, SF(6), Color(255, 64, 132, 255));
        else if (hov)
            FillRR(g, br, SF(6), Color(60, 255, 255, 255));
        Color fg = active ? Color(255, 255, 255, 255) : Color(235, 235, 238, 242);
        Text(g, labels[i], fSmall_, br, fg, 1, false);
    }

    // 坐标读数（显示在工具条右侧）
    if (cadHasCur_) {
        wchar_t cb[96];
        swprintf(cb, 96, L"X %.2f  Y %.2f", cadCurX_, cadCurY_);
        SizeF ts = MeasureText(g, cb, fSmall_);
        RectF cr(bar.X + bar.Width + SF(8), bar.Y + SF(3), ts.Width + SF(18), bar.Height - SF(6));
        FillRR(g, cr, SF(8), Color(205, 28, 30, 34));
        Text(g, cb, fSmall_, cr, Color(235, 220, 224, 230), 1, false);
    }
}

Gdiplus::Bitmap* ViewerApp::Wallpaper() {
    wchar_t path[MAX_PATH]{};
    if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0)) return nullptr;
    if (!path[0]) return nullptr;
    if (wallpaper_ && wallpaperPath_ == path) return wallpaper_;
    delete wallpaper_;
    wallpaper_ = nullptr;
    wallpaperPath_ = path;
    Gdiplus::Bitmap* b = Gdiplus::Bitmap::FromFile(path);
    if (b && b->GetLastStatus() == Gdiplus::Ok) {
        wallpaper_ = b;
    } else {
        delete b;
    }
    return wallpaper_;
}

void ViewerApp::PaintStatus(Graphics& g) {
    // 状态栏信息已并入标题栏（文件名 / 尺寸 / 大小 / 页码 / 缩放），这里不再单独绘制
    (void)g;
}

void ViewerApp::PaintFrame(Graphics& g, int w, int h) {
    SolidBrush bg(UI::Col(UI::kBg));
    g.FillRectangle(&bg, 0.0f, 0.0f, (REAL)w, (REAL)h);
    PaintCanvas(g);
    PaintCropOverlay(g);
    PaintInfoPanel(g);
    PaintSidebar(g);
    PaintToolbar(g);
    PaintStatus(g);
    PaintFsBar(g);
    PaintSettings(g);
    PaintUpdateCard(g);
    PaintPrintPreview(g);
    PaintCadPrint(g);
    PaintPdfPrint(g);
    PaintAbout(g);
}

void ViewerApp::PaintFsBar(Graphics& g) {
    if (!fullscreen_ || !fsShow_ || fsButtons_.empty()) return;

    RectF bar((REAL)rcFsBar_.left, (REAL)rcFsBar_.top, (REAL)(rcFsBar_.right - rcFsBar_.left),
              (REAL)(rcFsBar_.bottom - rcFsBar_.top));

    // 投影
    for (int i = 4; i >= 1; --i)
        FillRR(g, RectF(bar.X - i * 2.0f, bar.Y - i * 2.0f + SF(4), bar.Width + i * 4.0f,
                        bar.Height + i * 4.0f),
               SF(14), Color((BYTE)(10 + i * 5), 0, 0, 0));

    FillRR(g, bar, SF(14), Color(238, 20, 22, 28));
    StrokeRR(g, RectF(bar.X + 0.5f, bar.Y + 0.5f, bar.Width - 1.0f, bar.Height - 1.0f), SF(14),
             Color(52, 255, 255, 255), 1.0f);

    for (const auto& b : fsButtons_) {
        RectF r((REAL)b.rc.left, (REAL)b.rc.top, (REAL)(b.rc.right - b.rc.left),
                (REAL)(b.rc.bottom - b.rc.top));
        if (b.id == B_NONE) {
            // 分隔线
            SolidBrush ln(Color(38, 255, 255, 255));
            g.FillRectangle(&ln, r.X + r.Width / 2.0f - 0.5f, r.Y + SF(4), 1.0f, r.Height - SF(8));
            continue;
        }
        bool hov = (b.id == hover_) && b.enabled;
        if (hov) FillRR(g, r, SF(20), Color(38, 255, 255, 255));

        Color fg = !b.enabled ? Color(90, 255, 255, 255)
                              : (hov ? Color(255, 255, 255, 255) : Color(206, 255, 255, 255));
        if (b.active && !hov) fg = UI::Col(UI::kAccent);

        if (!b.text.empty()) {
            Text(g, b.text, fSmall_, r, fg, 1, false);
        } else {
            float s = SF(19);
            RectF ir(r.X + (r.Width - s) / 2.0f, r.Y + (r.Height - s) / 2.0f, s, s);
            DrawIcon(g, b.icon, ir, fg, SF(1.5f));
        }
    }
}

void ViewerApp::PaintCropOverlay(Graphics& g) {
    if (!cropOn_ || !doc_.Valid()) return;
    RECT c = rcCanvas_;
    {
        GraphicsPath clip;
        clip.AddRectangle(RectF((REAL)c.left, (REAL)c.top, (REAL)(c.right - c.left),
                                (REAL)(c.bottom - c.top)));
        GraphicsState st = g.Save();
        g.SetClip(&clip);
        g.Restore(st);
    }

    if (!cropHasSel_) {
        // 顶部提示条
        std::wstring hint = Tr(L"拖动鼠标框选裁剪区域 · Enter 保存 · Esc 取消");
        RectF box((REAL)c.left + SF(16), (REAL)c.top + SF(14), SF(400), SF(34));
        FillRR(g, box, SF(8), Color(190, 20, 23, 30));
        Text(g, hint, fSmall_, RectF(box.X + SF(12), box.Y, box.Width - SF(24), box.Height),
             UI::Col(UI::kTextDim), 0);
        return;
    }

    RECT s = CropSelClient();
    RectF r((REAL)s.left, (REAL)s.top, (REAL)(s.right - s.left), (REAL)(s.bottom - s.top));

    // 选区外压暗
    SolidBrush dim(Color(150, 0, 0, 0));
    g.FillRectangle(&dim, (REAL)c.left, (REAL)c.top, (REAL)(c.right - c.left), (REAL)(s.top - c.top));
    g.FillRectangle(&dim, (REAL)c.left, (REAL)s.bottom, (REAL)(c.right - c.left),
                    (REAL)(c.bottom - s.bottom));
    g.FillRectangle(&dim, (REAL)c.left, (REAL)s.top, (REAL)(s.left - c.left), (REAL)(s.bottom - s.top));
    g.FillRectangle(&dim, (REAL)s.right, (REAL)s.top, (REAL)(c.right - s.right),
                    (REAL)(s.bottom - s.top));

    Pen border(UI::Col(UI::kAccent), SF(1.6f));
    g.DrawRectangle(&border, r.X, r.Y, r.Width, r.Height);

    // 三分构图线
    Pen thin(Color(90, 255, 255, 255), 1.0f);
    for (int i = 1; i <= 2; ++i) {
        float x = r.X + r.Width * i / 3.0f;
        float y = r.Y + r.Height * i / 3.0f;
        g.DrawLine(&thin, x, r.Y, x, r.Y + r.Height);
        g.DrawLine(&thin, r.X, y, r.X + r.Width, y);
    }

    // 四角手柄
    float hs = SF(8), seg = SF(16);
    Pen hp(UI::Col(UI::kAccent), SF(2.4f));
    auto corner = [&](float x, float y, float dx, float dy) {
        g.DrawLine(&hp, x, y, x + dx, y);
        g.DrawLine(&hp, x, y, x, y + dy);
    };
    corner(r.X, r.Y, seg, seg);
    corner(r.X + r.Width, r.Y, -seg, seg);
    corner(r.X, r.Y + r.Height, seg, -seg);
    corner(r.X + r.Width, r.Y + r.Height, -seg, -seg);
    (void)hs;

    // 尺寸标签（按与图片实际相交的区域换算）
    Gdiplus::RectF ir = ImageRect();
    float il = std::max(r.X, ir.X);
    float it = std::max(r.Y, ir.Y);
    float irr = std::min(r.X + r.Width, ir.X + ir.Width);
    float ibb = std::min(r.Y + r.Height, ir.Y + ir.Height);
    int pw = irr > il ? (int)((irr - il) / ir.Width * doc_.w + 0.5f) : 0;
    int ph = ibb > it ? (int)((ibb - it) / ir.Height * doc_.h + 0.5f) : 0;
    std::wstring size = std::to_wstring(pw) + L" × " + std::to_wstring(ph);
    float tw = SF(96), th = SF(22);
    float tx = r.X;
    float ty = (r.Y - th - SF(6) < (float)c.top) ? r.Y + SF(6) : r.Y - th - SF(6);
    FillRR(g, RectF(tx, ty, tw, th), SF(5), Color(220, 15, 17, 22));
    Text(g, size, fTiny_, RectF(tx, ty, tw, th), UI::Col(UI::kText), 1);
}

void ViewerApp::PaintInfoPanel(Graphics& g) {
    if (!infoOn_ || !doc_.Valid() || fullscreen_) return;
    if (rcInfo_.right - rcInfo_.left < S(120)) return;

    float x = (float)rcInfo_.left;
    float y = (float)rcInfo_.top;
    float w = (float)(rcInfo_.right - rcInfo_.left);
    float maxH = (float)(rcInfo_.bottom - rcInfo_.top);

    // 组装行：基础信息 + EXIF
    struct Row {
        std::wstring k, v;
    };
    std::vector<Row> rows;
    rows.push_back({Tr(L"尺寸"), std::to_wstring(doc_.w) + L" × " + std::to_wstring(doc_.h)});
    rows.push_back({Tr(L"格式"), doc_.format});
    rows.push_back({Tr(L"体积"), FormatSize(doc_.bytes)});
    if (isAnim_)
        rows.push_back({Tr(L"帧数"), std::to_wstring(anim_.FrameCount()) + Tr(L" 帧")});
    if (doc_.rotation != 0)
        rows.push_back({Tr(L"方向"), Tr(L"旋转 ") + std::to_wstring(doc_.rotation) + L"°"});
    bool hasExif = !exif_.empty();
    for (auto& e : exif_) rows.push_back({e.label, e.value});

    float headerH = SF(52);
    float rowH = SF(27);
    float footerH = hasExif ? 0.0f : SF(46);
    float h = headerH + rowH * rows.size() + footerH + SF(12);
    if (h > maxH) h = maxH;

    RectF card(x, y, w, h);
    // 阴影 + 卡片
    for (int i = 3; i >= 1; --i)
        FillRR(g, RectF(card.X - i * 2.0f, card.Y - i * 2.0f + SF(3), card.Width + i * 4.0f,
                        card.Height + i * 4.0f),
               SF(14), Color((BYTE)(10 + i * 6), 0, 0, 0));
    FillRR(g, card, SF(14), UI::Col(UI::kPanel));
    StrokeRR(g, RectF(card.X + 0.5f, card.Y + 0.5f, card.Width - 1.0f, card.Height - 1.0f), SF(14),
             UI::Col(UI::kBorder), 1.0f);

    GraphicsState st = g.Save();
    GraphicsPath* clip = MakeRR(card, SF(14));
    g.SetClip(clip, CombineModeIntersect);
    delete clip;

    // 标题
    Text(g, Tr(L"图像信息"), fBold_, RectF(card.X + SF(16), card.Y + SF(10), card.Width - SF(32), SF(22)),
         UI::Col(UI::kText), 0);
    Text(g, BaseNameOf(doc_.path), fTiny_,
         RectF(card.X + SF(16), card.Y + SF(31), card.Width - SF(32), SF(16)),
         UI::Col(UI::kTextFaint), 0);

    float ry = card.Y + headerH;
    float labelW = SF(80);
    float valX = card.X + SF(16) + labelW;
    float valW = card.Width - (valX - card.X) - SF(16);
    for (auto& row : rows) {
        if (ry + rowH > card.Y + card.Height) break;
        Text(g, row.k, fSmall_, RectF(card.X + SF(16), ry, labelW - SF(6), rowH),
             UI::Col(UI::kTextFaint), 0);
        Text(g, row.v, fSmall_, RectF(valX, ry, valW, rowH), UI::Col(UI::kText), 0);
        ry += rowH;
    }

    if (!hasExif)
        Text(g, Tr(L"该文件不含拍摄元数据（EXIF）"), fTiny_,
             RectF(card.X + SF(16), ry + SF(4), card.Width - SF(32), SF(34)),
             UI::Col(UI::kTextDim), 0, false);

    g.Restore(st);
}

// ---------------- 关于小窗（深色样式参考 3A 桌面整理） ----------------

void ViewerApp::PaintAbout(Graphics& g) {
    if (!aboutOpen_) return;

    SolidBrush dim(Color(148, 6, 8, 11));
    g.FillRectangle(&dim, 0.0f, 0.0f, (REAL)W_, (REAL)H_);

    RectF card((REAL)rcAboutCard_.left, (REAL)rcAboutCard_.top,
               (REAL)(rcAboutCard_.right - rcAboutCard_.left),
               (REAL)(rcAboutCard_.bottom - rcAboutCard_.top));
    for (int i = 6; i >= 1; --i)
        FillRR(g, RectF(card.X - i * 2.0f, card.Y - i * 2.0f + SF(6), card.Width + i * 4.0f,
                        card.Height + i * 4.0f),
               SF(14), Color((BYTE)(10 + i * 6), 0, 0, 0));
    FillRR(g, card, SF(12), UI::Col(UI::kPanel));
    StrokeRR(g, RectF(card.X + 0.5f, card.Y + 0.5f, card.Width - 1.0f, card.Height - 1.0f), SF(12),
             UI::Col(UI::kBorder), 1.0f);

    Gdiplus::Font fTitle(family_, 25.0f * ui_, FontStyleBold, UnitPixel);
    Gdiplus::Font fSub(family_, 12.5f * ui_, FontStyleRegular, UnitPixel);
    Gdiplus::Font fSect(family_, 13.5f * ui_, FontStyleBold, UnitPixel);
    Gdiplus::Font fText(family_, 13.5f * ui_, FontStyleRegular, UnitPixel);
    Gdiplus::Font fSmall(family_, 11.5f * ui_, FontStyleRegular, UnitPixel);
    Gdiplus::Font fBtn(family_, 12.5f * ui_, FontStyleRegular, UnitPixel);

    const Color kAccent = UI::Col(UI::kAccent);
    const Color kText = UI::Col(UI::kText);
    const Color kDim = UI::Col(UI::kTextDim);
    const float x = card.X + SF(24);
    const float right = card.X + card.Width - SF(24);
    const float y = card.Y;

    // 标题与副标题
    Text(g, Tr(L"3A 全能看图王"), &fTitle, RectF(x, y + SF(16), right - x, SF(38)),
         UI::Col(UI::kText), 0, false);
    Text(g, std::wstring(L"ApexPix · v") + Upd::CurrentVersion() + Tr(L" · 图片 · CDR · AI · PDF"),
         &fSub, RectF(x, y + SF(55), right - x, SF(23)), kDim, 0, false);
    Pen line(UI::Col(UI::kBorder), 1.0f);
    g.DrawLine(&line, x, y + SF(88), right, y + SF(88));

    // 软件更新
    Text(g, Tr(L"软件更新"), &fSect, RectF(x, y + SF(101), right - x, SF(21)), kAccent, 0, false);
    std::wstring ver = std::wstring(Tr(L"当前版本  v")) + Upd::CurrentVersion();
    if (!aboutBuildDate_.empty()) ver += Tr(L"  ·  构建于 ") + aboutBuildDate_;
    Text(g, ver, &fText, RectF(x, y + SF(126), right - x, SF(21)), kText, 0, false);

    // 官网
    Text(g, Tr(L"官网"), &fSect, RectF(x, y + SF(222), right - x, SF(20)), kAccent, 0, false);
    Text(g, L"https://autoaiai.com/apexpix/", &fText, RectF(x, y + SF(246), right - x, SF(20)),
         kText, 0, false);

    // 交流群
    Text(g, Tr(L"交流群"), &fSect, RectF(x, y + SF(320), right - x, SF(20)), kAccent, 0, false);
    Text(g, Tr(L"问题反馈与功能建议（GitHub Issues）"), &fText,
         RectF(x, y + SF(344), right - x, SF(18)), kText, 0, false);
    Text(g, L"https://github.com/AutoAiAi/ApexPix/issues", &fSmall,
         RectF(x, y + SF(362), right - x, SF(18)), kDim, 0, false);

    auto button = [&](const RECT& rr, const wchar_t* label, int id) {
        RectF r((REAL)rr.left, (REAL)rr.top, (REAL)(rr.right - rr.left), (REAL)(rr.bottom - rr.top));
        bool hov = aboutHover_ == id;
        bool press = aboutPress_ == id;
        FillRR(g, r, SF(5), press ? UI::Col(UI::kAccent)
                                  : (hov ? UI::Col(UI::kPressed) : UI::Col(UI::kHover)));
        StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(5),
                 press ? UI::Col(UI::kAccent) : UI::Col(UI::kBorder), 1.0f);
        Text(g, label, &fBtn, r, press ? Color(255, 255, 255, 255) : UI::Col(UI::kText), 1);
    };
    button(rcAboutCheck_, Tr(L"检查更新"), 2);
    button(rcAboutSite_, Tr(L"访问官网"), 3);
    button(rcAboutGroup_, Tr(L"加入交流群"), 4);
    button(rcAboutClose_, Tr(L"关闭"), 1);
    Text(g, Tr(L"AGPLv3 开源 · 无担保 · 许可协议见 LICENSE"), &fSmall,
         RectF(x, y + SF(444), (REAL)rcAboutClose_.left - x - SF(12), SF(18)), kDim, 0, false);
}

// ---------------- 设置面板（模态，参照 2345 看图王的设置窗口） ----------------

void ViewerApp::PaintSettings(Graphics& g) {
    if (!setOpen_) return;

    // 背景压暗
    SolidBrush dim(Color(148, 6, 8, 11));
    g.FillRectangle(&dim, 0.0f, 0.0f, (REAL)W_, (REAL)H_);

    RectF card((REAL)rcSetCard_.left, (REAL)rcSetCard_.top, (REAL)(rcSetCard_.right - rcSetCard_.left),
               (REAL)(rcSetCard_.bottom - rcSetCard_.top));
    for (int i = 6; i >= 1; --i)
        FillRR(g, RectF(card.X - i * 2.0f, card.Y - i * 2.0f + SF(6), card.Width + i * 4.0f,
                        card.Height + i * 4.0f),
               SF(12), Color((BYTE)(8 + i * 6), 0, 0, 0));
    FillRR(g, card, SF(10), UI::Col(UI::kPanel));
    StrokeRR(g, RectF(card.X + 0.5f, card.Y + 0.5f, card.Width - 1.0f, card.Height - 1.0f), SF(10),
             UI::Col(UI::kBorder), 1.0f);

    // 标题栏
    SolidBrush tb(UI::Col(UI::kBar));
    g.FillRectangle(&tb, card.X, card.Y, card.Width, (REAL)S(40));
    Pen titleLine(UI::Col(UI::kBorder), 1.0f);
    g.DrawLine(&titleLine, card.X, card.Y + S(40), card.X + card.Width, card.Y + S(40));
    std::wstring settingsTitle = Tr(L"设置");
    Text(g, settingsTitle, fBold_, RectF(card.X + SF(18), card.Y, SF(120), (REAL)S(40)),
         UI::Col(UI::kText), 0);
    SizeF stSize = MeasureText(g, settingsTitle, fBold_);
    Text(g, Tr(L"3A 全能看图王"), fSmall_,
         RectF(card.X + SF(18) + stSize.Width + SF(14), card.Y, SF(240), (REAL)S(40)),
         UI::Col(UI::kTextFaint), 0);

    // 关闭按钮
    bool closeHover = setHover_ == SETID_CLOSE;
    RectF cr((REAL)rcSetClose_.left, (REAL)rcSetClose_.top,
             (REAL)(rcSetClose_.right - rcSetClose_.left),
             (REAL)(rcSetClose_.bottom - rcSetClose_.top));
    if (closeHover) FillRR(g, cr, SF(6), Color(70, 255, 90, 90));
    Pen xp(closeHover ? Color(255, 255, 255, 255) : UI::Col(UI::kTextDim), SF(1.4f));
    xp.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
    g.DrawLine(&xp, cr.X + cr.Width * 0.32f, cr.Y + cr.Height * 0.32f, cr.X + cr.Width * 0.68f,
               cr.Y + cr.Height * 0.68f);
    g.DrawLine(&xp, cr.X + cr.Width * 0.68f, cr.Y + cr.Height * 0.32f, cr.X + cr.Width * 0.32f,
               cr.Y + cr.Height * 0.68f);

    // 左侧分类栏
    RectF nav((REAL)rcSetNav_[0].left - SF(6), (REAL)rcSetNav_[0].top - SF(4),
              (REAL)(rcSetNav_[0].right - rcSetNav_[0].left) + SF(12),
              (REAL)(rcSetNav_[4].bottom - rcSetNav_[0].top) + SF(8));
    FillRR(g, nav, SF(8), UI::Col(UI::kThumbBg));
    const wchar_t* navText[5] = {Tr(L"常规设置"), Tr(L"习惯设置"), Tr(L"文件关联"), Tr(L"幻灯片"), Tr(L"关于")};
    for (int i = 0; i < 5; ++i) {
        RectF r((REAL)rcSetNav_[i].left, (REAL)rcSetNav_[i].top,
                (REAL)(rcSetNav_[i].right - rcSetNav_[i].left),
                (REAL)(rcSetNav_[i].bottom - rcSetNav_[i].top));
        bool sel = (setTab_ == i);
        bool hov = (setHover_ == SETID_TAB0 + i);
        if (sel) FillRR(g, r, SF(6), UI::Col(UI::kActive));
        else if (hov) FillRR(g, r, SF(6), UI::Col(UI::kHover));
        if (sel) FillRR(g, RectF(r.X, r.Y + SF(9), SF(3), r.Height - SF(18)), SF(1.5f),
                        UI::Col(UI::kAccent));
        Text(g, navText[i], sel ? fBold_ : fBody_,
             RectF(r.X + SF(14), r.Y, r.Width - SF(20), r.Height),
             sel ? UI::Col(UI::kText) : UI::Col(UI::kTextDim), 0);
    }

    // 选项状态
    auto onOf = [&](int opt) -> bool {
        switch (opt) {
            case OPT_SIDEBAR_AUTO: return cfg_.sidebarAuto;
            case OPT_PAGE_CARDS: return cfg_.pageCards;
            case OPT_MULTIFRAME: return cfg_.multiframe;
            case OPT_POINTER_PAGE: return cfg_.pointerPaging;
            case OPT_RAW_FULL: return cfg_.rawFull;
            case OPT_SMART_ROTATE: return cfg_.smartRotate;
            case OPT_FS_TRANS: return cfg_.fsBg == 0;
            case OPT_FS_OPAQUE: return cfg_.fsBg == 1;
            case OPT_SCALE_FIT: return cfg_.imageScale == 0;
            case OPT_SCALE_FULL: return cfg_.imageScale == 1;
            case OPT_FOLDER_REMEMBER: return cfg_.folderRemember;
            case OPT_FOLDER_NEXT: return cfg_.folderFlow == 1;
            case OPT_FOLDER_LOOP: return cfg_.folderFlow == 2;
            case OPT_TOPMOST: return cfg_.alwaysOnTop;
            case OPT_MULTI_WINDOW: return cfg_.multiWindow;
            case OPT_ROT_ORIGINAL: return cfg_.rotateMode == 0;
            case OPT_ROT_VIEW: return cfg_.rotateMode == 1;
            case OPT_PSD_DEFAULT: return cfg_.psdMode == 0;
            case OPT_PSD_FAST: return cfg_.psdMode == 1;
            case OPT_PSD_COMPAT: return cfg_.psdMode == 2;
            case OPT_AUTO_RENAME: return cfg_.autoRename;
            case OPT_DBL_FULL: return cfg_.dblAction == 0;
            case OPT_DBL_MANAGE: return cfg_.dblAction == 1;
            case OPT_WHEEL_ON: return cfg_.wheelOn;
            case OPT_WHEEL_PAGE: return cfg_.wheelMode == 1;
            case OPT_WHEEL_ZOOM: return cfg_.wheelMode == 0;
            case OPT_WHEEL_MOVE: return cfg_.wheelMode == 2;
            case OPT_SHOT_KEY: return cfg_.shotKey;
            case OPT_ASSOC_HINT: return cfg_.assocHint;
            case OPT_ASSOC_PROTECT: return cfg_.assocProtect;
            case OPT_ASSOC_REMEMBER: return cfg_.assocRemember;
            case OPT_BADGE: return cfg_.badge;
            case OPT_SLIDE_SEQ: return cfg_.slideOrder == 0;
            case OPT_SLIDE_RAND: return cfg_.slideOrder == 1;
            case OPT_SLIDE_LOOP: return cfg_.slideLoop;
            case OPT_SLIDE_REVERSE: return cfg_.slideReverse;
            default: break;
        }
        if (opt >= OPT_ASSOC_ROW0 && opt < OPT_ASSOC_ROW0 + kAssocCount) return cfg_.assocPick[opt - OPT_ASSOC_ROW0];
        if (opt >= OPT_THUMB_PREV0 && opt < OPT_THUMB_PREV0 + 8) return cfg_.thumbPrev[opt - OPT_THUMB_PREV0];
        return false;
    };

    auto box = [&](RectF r, bool on, bool radio) {
        float bs = SF(16);
        float bx = r.X + SF(4);
        float by = r.Y + (r.Height - bs) / 2.0f;
        if (!radio) {
            RectF b(bx, by, bs, bs);
            FillRR(g, b, SF(3), on ? UI::Col(UI::kAccent) : UI::Col(UI::kBg));
            StrokeRR(g, RectF(b.X + 0.5f, b.Y + 0.5f, b.Width - 1.0f, b.Height - 1.0f), SF(3),
                     on ? UI::Col(UI::kAccent) : UI::Col(UI::kBorder), 1.0f);
            if (on) {
                Pen cp(Color(255, 255, 255, 255), SF(1.8f));
                cp.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
                g.DrawLine(&cp, b.X + b.Width * 0.24f, b.Y + b.Height * 0.52f,
                           b.X + b.Width * 0.44f, b.Y + b.Height * 0.72f);
                g.DrawLine(&cp, b.X + b.Width * 0.44f, b.Y + b.Height * 0.72f,
                           b.X + b.Width * 0.78f, b.Y + b.Height * 0.30f);
            }
        } else {
            float cx = bx + bs / 2.0f, cy = by + bs / 2.0f;
            Pen ring(on ? UI::Col(UI::kAccent) : UI::Col(UI::kTextDim), SF(1.4f));
            g.DrawEllipse(&ring, cx - bs / 2.0f, cy - bs / 2.0f, bs, bs);
            if (on) {
                SolidBrush dot(UI::Col(UI::kAccent));
                float d2 = bs * 0.44f;
                g.FillEllipse(&dot, cx - d2 / 2.0f, cy - d2 / 2.0f, d2, d2);
            }
        }
    };

    const wchar_t* kThumbNamesPaint[8] = {L"AI", L"PSD", L"PSB", L"PDF",
                                          L"TBI", L"TIF", L"RAW", L"WEBP"};
    GraphicsState stSet = g.Save();
    {
        GraphicsPath bodyPath;
        bodyPath.AddRectangle(RectF((REAL)rcSetBody_.left, (REAL)rcSetBody_.top,
                                    (REAL)(rcSetBody_.right - rcSetBody_.left),
                                    (REAL)(rcSetBody_.bottom - rcSetBody_.top)));
        g.SetClip(&bodyPath);
    }
    for (const auto& it : setItems_) {
        if (it.rc.top >= rcSetBody_.bottom) continue;  // 底部按钮单独画，不随内容滚动
        if (it.rc.bottom <= rcSetBody_.top) continue;  // 滚出可视区
        RectF r((REAL)it.rc.left, (REAL)it.rc.top, (REAL)(it.rc.right - it.rc.left),
                (REAL)(it.rc.bottom - it.rc.top));
        int opt = it.id - SETID_OPT_BASE;
        bool hov = (setHover_ == it.id);

        if (it.kind == 1) {
            Text(g, it.text, fBold_, RectF(r.X, r.Y, r.Width, r.Height - SF(4)),
                 UI::Col(UI::kTextBtn), 0, false);
            Pen secLine(UI::Col(UI::kBorder), 1.0f);
            g.DrawLine(&secLine, r.X, r.Y + r.Height - 1.0f, r.X + r.Width, r.Y + r.Height - 1.0f);
            continue;
        }
        if (it.kind == 5) {
            Text(g, it.text, fTiny_, RectF(r.X + SF(4), r.Y, r.Width - SF(8), r.Height),
                 UI::Col(UI::kTextFaint), 0, false);
            continue;
        }
        if (it.kind == 0) {
            Text(g, it.text, fSmall_, RectF(r.X + SF(2), r.Y, r.Width - SF(4), r.Height),
                 UI::Col(UI::kTextFaint), 0, false);
            continue;
        }
        if (it.kind == 2 || it.kind == 3) {
            if (hov) FillRR(g, r, SF(5), UI::Col(UI::kHover));
            box(r, onOf(opt), it.kind == 3);
            Text(g, it.text, fBody_, RectF(r.X + SF(28), r.Y, r.Width - SF(32), r.Height),
                 hov ? UI::Col(UI::kText) : UI::Col(UI::kTextBtn), 0);
            continue;
        }
        if (it.kind == 15) {  // 小下拉（快捷键字母）
            FillRR(g, r, SF(4), UI::Col(UI::kBg));
            StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(4),
                     UI::Col(UI::kBorder), 1.0f);
            Text(g, it.text2, fSmall_, RectF(r.X + SF(8), r.Y, r.Width - SF(22), r.Height),
                 UI::Col(UI::kText), 0);
            Pen ch(Color(255, 130, 135, 142), SF(1.4f));
            ch.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
            float cx = r.X + r.Width - SF(12), cy = r.Y + r.Height / 2.0f;
            g.DrawLine(&ch, cx - SF(3), cy - SF(2), cx, cy + SF(2));
            g.DrawLine(&ch, cx, cy + SF(2), cx + SF(3), cy - SF(2));
            continue;
        }
        if (it.kind == 4) {
            bool primary = (it.id == SETID_OK);
            bool pressed = setPress_ == it.id;
            Color fillC;
            if (it.id == SETID_APPLY) fillC = UI::Col(UI::kPanel);
            else fillC = UI::Col(UI::kHover);
            if (primary) fillC = pressed ? UI::Col(UI::kAccentPress)
                                         : (hov ? UI::Col(UI::kAccentHover) : UI::Col(UI::kAccent));
            else if (hov) fillC = UI::Col(UI::kPressed);
            FillRR(g, r, SF(6), fillC);
            if (!primary)
                StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f),
                         SF(6), UI::Col(UI::kBorder), 1.0f);
            Text(g, it.text, fSmall_, r,
                 primary ? Color(255, 255, 255, 255) : UI::Col(UI::kText), 1);
            continue;
        }
        if (it.kind == 9) {  // 下拉：标签 + 右侧下拉框
            Text(g, it.text, fBody_, RectF(r.X, r.Y, r.Width - SF(160), r.Height),
                 UI::Col(UI::kTextBtn), 0);
            RectF dd(r.X + r.Width - SF(150), r.Y + SF(2), SF(150), r.Height - SF(4));
            FillRR(g, dd, SF(4), UI::Col(UI::kBg));
            StrokeRR(g, RectF(dd.X + 0.5f, dd.Y + 0.5f, dd.Width - 1.0f, dd.Height - 1.0f), SF(4),
                     UI::Col(UI::kBorder), 1.0f);
            Text(g, it.text2, fSmall_, RectF(dd.X + SF(10), dd.Y, dd.Width - SF(28), dd.Height),
                 UI::Col(UI::kText), 0);
            Pen ch(Color(255, 130, 135, 142), SF(1.4f));
            ch.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
            float cx = dd.X + dd.Width - SF(15), cy = dd.Y + dd.Height / 2.0f;
            g.DrawLine(&ch, cx - SF(4), cy - SF(2), cx, cy + SF(2));
            g.DrawLine(&ch, cx, cy + SF(2), cx + SF(4), cy - SF(2));
            continue;
        }
        if (it.kind == 10) {  // 关联表格行：勾选 + 类型 + 默认应用
            bool on = onOf(opt);
            box(RectF(r.X, r.Y, r.Width, r.Height), on, false);
            Text(g, it.text, fSmall_, RectF(r.X + SF(28), r.Y, SF(150), r.Height),
                 UI::Col(UI::kTextBtn), 0);
            Text(g, it.text2, fTiny_, RectF(r.X + SF(150), r.Y, SF(60), r.Height),
                 UI::Col(UI::kTextFaint), 0);
            std::wstring app = DefaultAppForExt(it.text2.c_str());
            Text(g, app, fTiny_, RectF(r.X + SF(210), r.Y, r.Width - SF(214), r.Height),
                 UI::Col(UI::kAccent), 2);
            continue;
        }
        if (it.kind == 12) {  // 表头
            bool all = true;
            for (int i = 0; i < kAssocCount; i++) all = all && cfg_.assocPick[i];
            box(RectF(r.X, r.Y, r.Width, r.Height), all, false);
            Text(g, Tr(L"全选"), fSmall_, RectF(r.X + SF(28), r.Y, SF(80), r.Height),
                 UI::Col(UI::kText), 0);
            Text(g, Tr(L"格式"), fTiny_, RectF(r.X + SF(150), r.Y, SF(80), r.Height),
                 UI::Col(UI::kTextFaint), 0);
            Text(g, Tr(L"默认应用"), fTiny_, RectF(r.X + SF(210), r.Y, SF(120), r.Height),
                 UI::Col(UI::kTextFaint), 0);
            Pen l(UI::Col(UI::kBorder), 1.0f);
            g.DrawLine(&l, r.X, r.Y + r.Height - 1.0f, r.X + r.Width, r.Y + r.Height - 1.0f);
            continue;
        }
        if (it.kind == 13) {  // 缩略图预览 8 个格式
            float cw = (r.Width - SF(8)) / 8.0f;
            for (int i = 0; i < 8; i++) {
                RectF cell(r.X + i * cw, r.Y, cw, r.Height);
                box(RectF(cell.X, cell.Y, cell.Width, cell.Height), cfg_.thumbPrev[i], false);
                Text(g, kThumbNamesPaint[i], fTiny_,
                     RectF(cell.X + SF(24), cell.Y, cell.Width - SF(24), cell.Height),
                     UI::Col(UI::kTextBtn), 0);
            }
            continue;
        }
        if (it.kind == 14) {  // 间隔秒数
            Text(g, it.text, fBody_, RectF(r.X, r.Y, SF(60), r.Height), UI::Col(UI::kTextBtn), 0);
            wchar_t buf[32];
            wsprintfW(buf, Tr(L"%d 秒"), cfg_.slideInterval);
            Text(g, buf, fBody_, RectF(r.X + SF(64), r.Y, SF(70), r.Height),
                 UI::Col(UI::kText), 0);
            // − / +
            RectF minus(r.X + SF(150), r.Y + SF(4), SF(22), SF(22));
            RectF plus(r.X + SF(178), r.Y + SF(4), SF(22), SF(22));
            FillRR(g, minus, SF(4), UI::Col(UI::kPanel));
            FillRR(g, plus, SF(4), UI::Col(UI::kPanel));
            Pen pm(UI::Col(UI::kTextBtn), SF(1.4f));
            g.DrawLine(&pm, minus.X + SF(6), minus.Y + SF(11), minus.X + SF(16), minus.Y + SF(11));
            g.DrawLine(&pm, plus.X + SF(6), plus.Y + SF(11), plus.X + SF(16), plus.Y + SF(11));
            g.DrawLine(&pm, plus.X + SF(11), plus.Y + SF(6), plus.X + SF(11), plus.Y + SF(16));
            continue;
        }
        if (it.kind == 11 && !it.text.empty()) {  // “预览：”标签
            Text(g, it.text, fSmall_, RectF(r.X, r.Y, r.Width, r.Height),
                 UI::Col(UI::kTextDim), 0, false);
            continue;
        }
    }

    g.Restore(stSet);

    // 预览框（黑底 + 图片占位）
    if (setTab_ == 3) {
        RectF pv((REAL)rcSetPreview_.left, (REAL)rcSetPreview_.top,
                 (REAL)(rcSetPreview_.right - rcSetPreview_.left),
                 (REAL)(rcSetPreview_.bottom - rcSetPreview_.top));
        Color bgc = (cfg_.slideBg == 1) ? Color(255, 40, 43, 48)
                                        : (cfg_.slideBg == 2 ? Color(255, 246, 246, 248) : Color(255, 6, 6, 8));
        FillRR(g, pv, SF(4), bgc);
        StrokeRR(g, RectF(pv.X + 0.5f, pv.Y + 0.5f, pv.Width - 1.0f, pv.Height - 1.0f), SF(4),
                 Color(255, 208, 211, 216), 1.0f);
        // 中间画一张“图片”的示意图
        RectF ph(pv.X + pv.Width / 2 - SF(38), pv.Y + pv.Height / 2 - SF(28), SF(76), SF(56));
        FillRR(g, ph, SF(3), Color(255, 30, 60, 96));
        Pen sun(Color(255, 240, 200, 90), SF(1.6f));
        g.DrawEllipse(&sun, ph.X + SF(12), ph.Y + SF(8), SF(12), SF(12));
        Pen hill(Color(255, 120, 190, 160), SF(1.6f));
        hill.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
        g.DrawLine(&hill, ph.X + SF(8), ph.Y + ph.Height - SF(10), ph.X + SF(30), ph.Y + SF(24));
        g.DrawLine(&hill, ph.X + SF(30), ph.Y + SF(24), ph.X + SF(50), ph.Y + ph.Height - SF(10));
        g.DrawLine(&hill, ph.X + SF(50), ph.Y + ph.Height - SF(10), ph.X + SF(62), ph.Y + SF(30));
        g.DrawLine(&hill, ph.X + SF(62), ph.Y + SF(30), ph.X + SF(70), ph.Y + ph.Height - SF(10));
    }

    // 正文滚动条
    int bodyH = rcSetBody_.bottom - rcSetBody_.top;
    if (setContentH_ > bodyH) {
        float trackH = (float)bodyH - SF(8);
        float thumbH = trackH * (float)bodyH / (float)setContentH_;
        if (thumbH < SF(30)) thumbH = SF(30);
        int maxS = setContentH_ - bodyH;
        float pos = maxS > 0 ? (float)setScroll_ / (float)maxS : 0.0f;
        float y = (float)rcSetBody_.top + SF(4) + pos * (trackH - thumbH);
        FillRR(g, RectF((REAL)(rcSetBody_.right - SF(6)), y, SF(4), thumbH), SF(2),
               UI::Col(UI::kTextFaint, 150));
    }

    // 底部按钮（固定，不随内容滚动）
    for (const auto& it : setItems_) {
        if (it.kind != 4 || it.rc.top < rcSetBody_.bottom) continue;  // 只画卡片底部的按钮
        RectF r((REAL)it.rc.left, (REAL)it.rc.top, (REAL)(it.rc.right - it.rc.left),
                (REAL)(it.rc.bottom - it.rc.top));
        bool hov = (setHover_ == it.id);
        bool primary = (it.id == SETID_OK);
        bool pressed = setPress_ == it.id;
        Color fillC;
        if (it.id == SETID_APPLY) fillC = UI::Col(UI::kPanel);
        else fillC = UI::Col(UI::kHover);
        if (primary) fillC = pressed ? UI::Col(UI::kAccentPress)
                                     : (hov ? UI::Col(UI::kAccentHover) : UI::Col(UI::kAccent));
        else if (hov) fillC = UI::Col(UI::kPressed);
        FillRR(g, r, SF(6), fillC);
        if (!primary)
            StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(6),
                     UI::Col(UI::kBorder), 1.0f);
        Text(g, it.text, fSmall_, r, primary ? Color(255, 255, 255, 255) : UI::Col(UI::kText), 1);
    }
}


// ---------------- 自动更新提示卡片 ----------------
// 底部居中的小浮层：检查中 / 发现新版本 / 下载进度 / 已就绪 / 已是最新 / 出错
void ViewerApp::PaintUpdateCard(Graphics& g) {
    UpdLayout();  // 按当前窗口尺寸重算，缩放窗口后点击区域才和画面一致
    if (updState_ == 0 || rcUpdCard_.right <= rcUpdCard_.left) return;

    RectF card((REAL)rcUpdCard_.left, (REAL)rcUpdCard_.top,
               (REAL)(rcUpdCard_.right - rcUpdCard_.left),
               (REAL)(rcUpdCard_.bottom - rcUpdCard_.top));

    // 投影
    for (int i = 6; i >= 1; --i)
        FillRR(g, RectF(card.X - i * 1.5f, card.Y - i * 1.5f + SF(6), card.Width + i * 3.0f,
                        card.Height + i * 3.0f),
               SF(14), Color((BYTE)(6 + i * 4), 0, 0, 0));
    FillRR(g, card, SF(12), UI::Col(UI::kBar));
    StrokeRR(g, RectF(card.X + 0.5f, card.Y + 0.5f, card.Width - 1.0f, card.Height - 1.0f), SF(12),
             UI::Col(UI::kBorder), 1.0f);

    // 左侧图标：圆圈 + 上箭头（下载/更新）
    float ic = SF(38);
    RectF icr(card.X + SF(16), card.Y + SF(18), ic, ic);
    Color accent = UI::Col(UI::kAccent);
    {
        SolidBrush bgc(Color(30, accent.GetR(), accent.GetG(), accent.GetB()));
        g.FillEllipse(&bgc, icr);
        Pen pen(accent, SF(2.0f));
        pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
        float cx = icr.X + icr.Width / 2.0f, cy = icr.Y + icr.Height / 2.0f;
        if (updState_ == 5) {  // 对勾
            g.DrawLine(&pen, cx - SF(7), cy, cx - SF(2), cy + SF(5));
            g.DrawLine(&pen, cx - SF(2), cy + SF(5), cx + SF(8), cy - SF(6));
        } else if (updState_ == 6) {  // 感叹号
            g.DrawLine(&pen, cx, cy - SF(8), cx, cy + SF(1));
            SolidBrush dot(accent);
            g.FillEllipse(&dot, cx - SF(1.4f), cy + SF(5), SF(2.8f), SF(2.8f));
        } else {  // 上箭头 + 底座
            g.DrawLine(&pen, cx, cy + SF(8), cx, cy - SF(7));
            g.DrawLine(&pen, cx - SF(6), cy - SF(2), cx, cy - SF(8));
            g.DrawLine(&pen, cx + SF(6), cy - SF(2), cx, cy - SF(8));
        }
    }

    // 标题 / 说明
    std::wstring title, sub;
    switch (updState_) {
        case 1:
            title = Tr(L"正在检查更新…");
            sub = std::wstring(Tr(L"当前版本 v")) + XPIC_VERSION;
            break;
        case 2:
            title = Tr(L"发现新版本 v") + updVersion_;
            sub = updNotes_.empty() ? (std::wstring(Tr(L"当前版本 v")) + XPIC_VERSION +
                                       Tr(L"，更新后自动重启"))
                                    : updNotes_;
            break;
        case 3: {
            wchar_t b[96];
            wsprintfW(b, Tr(L"正在下载 v%ls … %d%%"), updVersion_.c_str(), (int)updPct_);
            title = b;
            sub = Tr(L"下载完成后会自动安装并重启到新版本");
            break;
        }
        case 4:
            title = Tr(L"新版本 v") + updVersion_ + Tr(L" 已就绪");
            sub = Tr(L"点击「立即重启」完成更新，下次启动也会自动装");
            break;
        case 5:
            title = Tr(L"已是最新版本");
            sub = std::wstring(Tr(L"当前 v")) + XPIC_VERSION;
            break;
        default:
            title = Tr(L"更新失败");
            sub = updError_;
            break;
    }

    float tx = card.X + SF(66);
    float tw = card.Width - SF(66) - SF(16);
    float ty = card.Y + SF(16);
    float subY = (updState_ == 2 && !updNotes_.empty()) ? card.Y + SF(40) : card.Y + SF(40);

    if (updState_ == 2 && !updNotes_.empty()) {
        // 说明文字两行
        StringFormat sf2;
        sf2.SetFormatFlags(StringFormatFlagsLineLimit);
        sf2.SetTrimming(StringTrimmingEllipsisCharacter);
        SolidBrush dim(UI::Col(UI::kTextDim));
        RectF box(tx, subY, tw, SF(34));
        g.DrawString(sub.c_str(), (INT)sub.size(), fSmall_, box, &sf2, &dim);
    } else {
        Text(g, sub, fSmall_, RectF(tx, subY, tw, SF(18)), UI::Col(UI::kTextDim), 0);
    }
    Text(g, title, fBold_, RectF(tx, ty, tw, SF(22)), UI::Col(UI::kText), 0, false);

    // 下载进度条
    if (updState_ == 3) {
        RectF bar(card.X + SF(66), card.Y + SF(66), card.Width - SF(66) - SF(16), SF(6));
        FillRR(g, bar, SF(3), UI::Col(UI::kHover));
        int pct = (int)updPct_;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        if (pct > 0) FillRR(g, RectF(bar.X, bar.Y, bar.Width * pct / 100.0f, bar.Height), SF(3), accent);
    }

    // 按钮
    auto paintBtn = [&](const RECT& rc, const wchar_t* label, bool primary, bool hot) {
        if (rc.right <= rc.left) return;
        RectF r((REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left), (REAL)(rc.bottom - rc.top));
        Color fill = primary ? (hot ? UI::Col(UI::kAccentHover) : accent) : UI::Col(UI::kHover);
        if (!primary && hot) fill = UI::Col(UI::kPressed);
        FillRR(g, r, SF(6), fill);
        if (!primary)
            StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(6),
                     UI::Col(UI::kBorder), 1.0f);
        Text(g, label, fSmall_, r, primary ? Color(255, 255, 255, 255) : UI::Col(UI::kText), 1);
    };

    const wchar_t* b1 = Tr(L"确定");
    if (updState_ == 2) b1 = Tr(L"立即更新");
    else if (updState_ == 3) b1 = Tr(L"后台下载");
    else if (updState_ == 4) b1 = Tr(L"立即重启");
    else if (updState_ == 5) b1 = Tr(L"好");
    else if (updState_ == 6) b1 = Tr(L"重试");
    paintBtn(rcUpdB1_, b1, true, updHover_ == 1);
    if (rcUpdB2_.right > rcUpdB2_.left)
        paintBtn(rcUpdB2_, updState_ == 6 ? Tr(L"关闭") : Tr(L"稍后"), false, updHover_ == 2);
}

int ViewerApp::PrintHitTest(int x, int y) const {
    if (!printOpen_) return 0;
    POINT p{x, y};
    if (printDrop_ >= 0 && printDrop_ < 7) {
        int item = PrintDropItemAt(x, y, printDrop_);
        if (item >= 0) return 100 + printDrop_ * 8 + item;
        // 下拉展开时仍允许点击其它选项标题切换菜单
        for (int i = 0; i < 7; ++i) {
            if (rcPrintOpt_[i].right > rcPrintOpt_[i].left && PtInRect(&rcPrintOpt_[i], p))
                return 10 + i;
        }
        return 0;
    }
    if (PtInRect(&rcPrintB1_, p)) return 1;
    if (PtInRect(&rcPrintB2_, p)) return 2;
    if (rcPrintPrev_.right > rcPrintPrev_.left) {
        if (PtInRect(&rcPrintPrev_, p)) return 3;
        if (PtInRect(&rcPrintNext_, p)) return 4;
    }
    for (int i = 0; i < 7; ++i) {
        if (rcPrintOpt_[i].right > rcPrintOpt_[i].left && PtInRect(&rcPrintOpt_[i], p))
            return 10 + i;
    }
    return 0;
}

void ViewerApp::PaintPrintPreview(Graphics& g) {
    if (!printOpen_) return;
    PrintPreviewLayout();  // 窗口尺寸变了也重新对位

    // 背景压暗
    SolidBrush dim(Color(246, 10, 12, 16));
    g.FillRectangle(&dim, 0.0f, 0.0f, (REAL)W_, (REAL)H_);

    const Color cTitle(255, 244, 246, 250);
    const Color cLabel(255, 156, 164, 178);
    const Color cValue(255, 236, 240, 246);
    const Color cMuted(255, 124, 132, 148);

    // 顶部标题
    Text(g, Tr(L"打印预览"), fBold_, RectF(SF(24), SF(16), SF(150), SF(30)), cTitle, 0);
    std::wstring fname = BaseNameOf(doc_.path);
    if (!fname.empty()) {
        Text(g, fname, fSmall_, RectF(SF(132), SF(18), (REAL)W_ - SF(340), SF(26)), cMuted, 0);
    }
    if (printPages_ > 1) {
        wchar_t pg[64];
        if (PrintNup() > 1)
            wsprintfW(pg, Tr(L"第 %d / %d 张"), printPage_ + 1, printPages_);
        else
            wsprintfW(pg, Tr(L"第 %d / %d 页"), printPage_ + 1, printPages_);
        Text(g, pg, fSmall_, RectF((REAL)W_ - SF(220), SF(18), SF(196), SF(26)), cMuted, 2);
    }

    // 左侧设置面板
    if (rcPrintPanel_.right > rcPrintPanel_.left) {
        RectF panel((REAL)rcPrintPanel_.left, (REAL)rcPrintPanel_.top,
                    (REAL)(rcPrintPanel_.right - rcPrintPanel_.left),
                    (REAL)(rcPrintPanel_.bottom - rcPrintPanel_.top));
        FillRR(g, panel, SF(12), Color(255, 24, 27, 33));
        StrokeRR(g, RectF(panel.X + 0.5f, panel.Y + 0.5f, panel.Width - 1.0f, panel.Height - 1.0f),
                 SF(12), Color(255, 48, 53, 63), 1.0f);
        Text(g, Tr(L"打印设置"), fBold_,
             RectF(panel.X + SF(14), panel.Y + SF(10), panel.Width - SF(28), SF(28)),
             cTitle, 0);

        const wchar_t* labels[7] = {Tr(L"纸张"), Tr(L"方向"), Tr(L"页边距"), Tr(L"缩放"), Tr(L"每张纸"), Tr(L"颜色"), Tr(L"页面范围")};
        for (int i = 0; i < 7; ++i) {
            const RECT& rc = rcPrintOpt_[i];
            if (rc.right <= rc.left) continue;
            RectF r((REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left),
                    (REAL)(rc.bottom - rc.top));
            const bool hot = (printHover_ == 10 + i);
            const bool down = (printPress_ == 10 + i);
            const bool open = (printDrop_ == i);
            Color bg = down ? Color(255, 52, 59, 74)
                            : ((hot || open) ? Color(255, 42, 47, 59) : Color(255, 33, 37, 46));
            FillRR(g, r, SF(8), bg);
            if (hot || open)
                StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f),
                         SF(8), open ? Color(210, 96, 156, 255) : Color(110, 96, 156, 255), 1.0f);
            Text(g, labels[i], fSmall_,
                 RectF(r.X + SF(12), r.Y, r.Width * 0.44f - SF(12), r.Height), cLabel, 0);
            Text(g, PrintOptionLabel(i, PrintOptionCurrent(i)), fSmall_,
                 RectF(r.X + r.Width * 0.42f, r.Y, r.Width * 0.58f - SF(26), r.Height), cValue, 2);
            Text(g, L"▾", fSmall_,
                 RectF(r.X + r.Width - SF(22), r.Y, SF(14), r.Height),
                 open ? Color(255, 96, 156, 255) : cMuted, 1, false);
        }

        // 汇总信息 + 操作提示
        wchar_t sum1[128] = L"", sum2[128] = L"";
        if (PrintNup() > 1) {
            wsprintfW(sum1, Tr(L"共 %d 页 · 每张 %d 页"), printSrcPages_, PrintNup());
            wsprintfW(sum2, Tr(L"输出 %d 张 · 从下拉菜单选择"), printPages_);
        } else {
            wsprintfW(sum1, Tr(L"共 %d 页 · 每次打印 1 页"), printSrcPages_);
            wsprintfW(sum2, Tr(L"点击选项打开下拉菜单"));
        }
        float sy = (REAL)rcPrintOpt_[6].bottom + SF(16);
        float maxY = (REAL)rcPrintPanel_.bottom - SF(54);
        if (sy + SF(40) > maxY && maxY > (REAL)rcPrintPanel_.top + SF(60)) sy = maxY - SF(40);
        Text(g, sum1, fSmall_,
             RectF(panel.X + SF(14), sy, panel.Width - SF(28), SF(20)), cLabel, 0);
        Text(g, sum2, fSmall_,
             RectF(panel.X + SF(14), sy + SF(20), panel.Width - SF(28), SF(20)), cMuted, 0);
        Text(g, Tr(L"打印时将打开系统打印对话框"), fSmall_,
             RectF(panel.X + SF(14), panel.Y + panel.Height - SF(32), panel.Width - SF(28), SF(20)),
             cMuted, 0);
    }

    RectF paper((REAL)rcPrintPaper_.left, (REAL)rcPrintPaper_.top,
                (REAL)(rcPrintPaper_.right - rcPrintPaper_.left),
                (REAL)(rcPrintPaper_.bottom - rcPrintPaper_.top));

    // 投影
    for (int i = 10; i >= 1; --i) {
        SolidBrush sh(Color((BYTE)(8 + i * 5), 0, 0, 0));
        g.FillRectangle(&sh, paper.X - i * 1.6f, paper.Y - i * 1.6f + SF(10),
                        paper.Width + i * 3.2f, paper.Height + i * 3.2f);
    }

    // 纸面（白纸 + 按当前设置排版好的内容）
    if (printSheet_) {
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.DrawImage(printSheet_, paper,
                    0.0f, 0.0f, (REAL)printSheet_->GetWidth(), (REAL)printSheet_->GetHeight(),
                    UnitPixel);
    } else {
        SolidBrush white(Color(255, 255, 255, 255));
        g.FillRectangle(&white, paper);
    }
    Pen edge(Color(255, 72, 78, 92), 1.0f);
    g.DrawRectangle(&edge, paper.X, paper.Y, paper.Width, paper.Height);

    auto paintBtn = [&](const RECT& rc, const std::wstring& label, bool primary, bool hot,
                        bool enabled) {
        if (rc.right <= rc.left) return;
        RectF r((REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left),
                (REAL)(rc.bottom - rc.top));
        Color fill;
        if (primary) {
            fill = hot ? Color(255, 92, 152, 255) : Color(255, 59, 130, 246);
            if (!enabled) fill = Color(120, 59, 130, 246);
        } else {
            fill = hot ? Color(255, 58, 64, 78) : Color(255, 40, 44, 55);
        }
        FillRR(g, r, SF(8), fill);
        if (!primary)
            StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f),
                     SF(8), Color(255, 64, 70, 84), 1.0f);
        Color fg = primary ? Color(255, 255, 255, 255)
                           : (enabled ? cValue : Color(120, 200, 205, 215));
        Text(g, label, fSmall_, r, fg, 1);
    };

    if (rcPrintPrev_.right > rcPrintPrev_.left) {
        // 上一页 / 当前页 / 下一页
        auto paintNav = [&](const RECT& rc, const wchar_t* glyph, bool hot, bool enabled) {
            RectF r((REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left),
                    (REAL)(rc.bottom - rc.top));
            if (hot && enabled) FillRR(g, r, SF(8), Color(255, 44, 49, 61));
            Color c = enabled ? Color(255, 232, 236, 244) : Color(255, 96, 102, 116);
            Text(g, glyph, fBody_, r, c, 1, false);
        };
        paintNav(rcPrintPrev_, L"‹", printHover_ == 3, printPage_ > 0);
        paintNav(rcPrintNext_, L"›", printHover_ == 4, printPage_ < printPages_ - 1);
        RectF mid((REAL)(rcPrintPrev_.right), (REAL)rcPrintPrev_.top,
                  (REAL)(rcPrintNext_.left - rcPrintPrev_.right),
                  (REAL)(rcPrintPrev_.bottom - rcPrintPrev_.top));
        wchar_t pg[64];
        wsprintfW(pg, L"%d / %d", printPage_ + 1, printPages_);
        Text(g, pg, fSmall_, mid, cValue, 1);
    }

    paintBtn(rcPrintB1_, Tr(L"打印…"), true, printHover_ == 1, true);
    paintBtn(rcPrintB2_, Tr(L"关闭"), false, printHover_ == 2, true);

    // 展开的下拉列表（放在最上层）
    if (printDrop_ >= 0 && printDrop_ < 7) {
        RECT dr = PrintDropRect(printDrop_);
        RectF r((REAL)dr.left, (REAL)dr.top, (REAL)(dr.right - dr.left),
                (REAL)(dr.bottom - dr.top));
        for (int i = 4; i >= 1; --i)
            FillRR(g, RectF(r.X - i * 1.5f, r.Y - i * 1.5f + SF(5), r.Width + i * 3.0f,
                            r.Height + i * 3.0f),
                   SF(9), Color((BYTE)(10 + i * 7), 0, 0, 0));
        FillRR(g, r, SF(8), Color(255, 32, 36, 45));
        StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(8),
                 Color(255, 80, 88, 106), 1.0f);
        const int count = PrintOptionCount(printDrop_);
        const int cur = PrintOptionCurrent(printDrop_);
        const int ih = S(34), pad = S(4);
        for (int i = 0; i < count; ++i) {
            RectF ir(r.X + SF(4), r.Y + pad + i * ih, r.Width - SF(8), (REAL)ih);
            const int id = 100 + printDrop_ * 8 + i;
            const bool hot = (printHover_ == id);
            const bool selected = (i == cur);
            if (hot) FillRR(g, ir, SF(6), Color(255, 52, 59, 74));
            Color fg = selected ? Color(255, 96, 156, 255) : cValue;
            Text(g, PrintOptionLabel(printDrop_, i), fSmall_,
                 RectF(ir.X + SF(12), ir.Y, ir.Width - SF(36), ir.Height), fg, 0);
            if (selected)
                Text(g, L"✓", fSmall_, RectF(ir.X + ir.Width - SF(28), ir.Y, SF(20), ir.Height),
                     Color(255, 96, 156, 255), 1, false);
        }
    }
}

namespace {

// CAD「打印图纸」工具条小图标（16px 线性风格）
void DrawCadPrintIcon(Graphics& g, int id, const RectF& r, const Color& c) {
    float s = r.Width;
    if (s <= 1.0f) return;
    Pen p(c, std::max(1.0f, s * 0.085f));
    p.SetLineJoin(LineJoinRound);
    p.SetStartCap(LineCapRound);
    p.SetEndCap(LineCapRound);
    auto L = [&](float x1, float y1, float x2, float y2) {
        g.DrawLine(&p, r.X + x1 * s, r.Y + y1 * s, r.X + x2 * s, r.Y + y2 * s);
    };
    auto R = [&](float x, float y, float w, float h) {
        g.DrawRectangle(&p, r.X + x * s, r.Y + y * s, w * s, h * s);
    };
    auto Printer = [&]() {
        R(0.15f, 0.36f, 0.70f, 0.40f);
        R(0.30f, 0.14f, 0.40f, 0.22f);
        R(0.28f, 0.62f, 0.44f, 0.22f);
        SolidBrush dot(c);
        g.FillEllipse(&dot, r.X + 0.68f * s, r.Y + 0.46f * s, 0.08f * s, 0.08f * s);
    };
    switch (id) {
        case 1:  // 打印设置
            Printer();
            g.DrawEllipse(&p, r.X + 0.58f * s, r.Y + 0.10f * s, 0.32f * s, 0.32f * s);
            L(0.74f, 0.17f, 0.74f, 0.35f);
            L(0.65f, 0.26f, 0.83f, 0.26f);
            break;
        case 2:  // 份数设置
            R(0.18f, 0.26f, 0.46f, 0.58f);
            R(0.36f, 0.14f, 0.46f, 0.58f);
            L(0.46f, 0.36f, 0.68f, 0.36f);
            L(0.46f, 0.48f, 0.68f, 0.48f);
            break;
        case 3:  // 页面设置
            R(0.24f, 0.14f, 0.52f, 0.72f);
            L(0.36f, 0.34f, 0.64f, 0.34f);
            L(0.36f, 0.50f, 0.64f, 0.50f);
            L(0.36f, 0.66f, 0.54f, 0.66f);
            break;
        case 4:  // 批量打印
            R(0.12f, 0.40f, 0.58f, 0.34f);
            R(0.22f, 0.22f, 0.32f, 0.18f);
            R(0.22f, 0.64f, 0.36f, 0.18f);
            R(0.68f, 0.18f, 0.22f, 0.42f);
            break;
        case 5:  // 确认打印
            Printer();
            L(0.54f, 0.56f, 0.68f, 0.70f);
            L(0.68f, 0.70f, 0.94f, 0.42f);
            break;
        case 6:  // 平移
            L(0.50f, 0.12f, 0.50f, 0.88f);
            L(0.12f, 0.50f, 0.88f, 0.50f);
            L(0.50f, 0.12f, 0.38f, 0.24f); L(0.50f, 0.12f, 0.62f, 0.24f);
            L(0.50f, 0.88f, 0.38f, 0.76f); L(0.50f, 0.88f, 0.62f, 0.76f);
            L(0.12f, 0.50f, 0.24f, 0.38f); L(0.12f, 0.50f, 0.24f, 0.62f);
            L(0.88f, 0.50f, 0.76f, 0.38f); L(0.88f, 0.50f, 0.76f, 0.62f);
            break;
        case 7:  // 缩放 / 放大镜
            g.DrawEllipse(&p, r.X + 0.14f * s, r.Y + 0.12f * s, 0.48f * s, 0.48f * s);
            L(0.58f, 0.58f, 0.88f, 0.88f);
            L(0.28f, 0.36f, 0.48f, 0.36f);
            L(0.38f, 0.26f, 0.38f, 0.46f);
            break;
        case 8: {  // 框选
            Pen dp(c, std::max(1.0f, s * 0.075f));
            dp.SetDashStyle(DashStyleDash);
            g.DrawRectangle(&dp, r.X + 0.14f * s, r.Y + 0.16f * s, 0.58f * s, 0.52f * s);
            L(0.64f, 0.64f, 0.88f, 0.88f);
            L(0.64f, 0.52f, 0.64f, 0.64f);
            L(0.52f, 0.64f, 0.64f, 0.64f);
            break;
        }
        case 9:  // 全图（四角展开）
            L(0.14f, 0.34f, 0.14f, 0.14f); L(0.14f, 0.14f, 0.34f, 0.14f);
            L(0.66f, 0.14f, 0.86f, 0.14f); L(0.86f, 0.14f, 0.86f, 0.34f);
            L(0.86f, 0.66f, 0.86f, 0.86f); L(0.86f, 0.86f, 0.66f, 0.86f);
            L(0.34f, 0.86f, 0.14f, 0.86f); L(0.14f, 0.86f, 0.14f, 0.66f);
            break;
        case 10: {  // 图层
            auto Dia = [&](float cy) {
                L(0.50f, cy - 0.15f, 0.86f, cy);
                L(0.86f, cy, 0.50f, cy + 0.15f);
                L(0.50f, cy + 0.15f, 0.14f, cy);
                L(0.14f, cy, 0.50f, cy - 0.15f);
            };
            Dia(0.32f); Dia(0.55f); Dia(0.78f);
            break;
        }
        case 11: {  // 线宽
            Pen p1(c, std::max(1.0f, s * 0.055f));
            Pen p2(c, std::max(1.5f, s * 0.11f));
            Pen p3(c, std::max(2.0f, s * 0.17f));
            g.DrawLine(&p1, r.X + 0.14f * s, r.Y + 0.26f * s, r.X + 0.86f * s, r.Y + 0.26f * s);
            g.DrawLine(&p2, r.X + 0.14f * s, r.Y + 0.52f * s, r.X + 0.86f * s, r.Y + 0.52f * s);
            g.DrawLine(&p3, r.X + 0.14f * s, r.Y + 0.78f * s, r.X + 0.86f * s, r.Y + 0.78f * s);
            break;
        }
        case 12:  // 线宽设置
            L(0.14f, 0.28f, 0.66f, 0.28f);
            L(0.14f, 0.50f, 0.56f, 0.50f);
            L(0.14f, 0.72f, 0.46f, 0.72f);
            g.DrawEllipse(&p, r.X + 0.58f * s, r.Y + 0.52f * s, 0.30f * s, 0.30f * s);
            L(0.73f, 0.46f, 0.73f, 0.56f);
            L(0.73f, 0.78f, 0.73f, 0.88f);
            break;
        case 13: {  // 黑白
            g.DrawEllipse(&p, r.X + 0.14f * s, r.Y + 0.14f * s, 0.72f * s, 0.72f * s);
            SolidBrush b(c);
            g.FillPie(&b, r.X + 0.14f * s, r.Y + 0.14f * s, 0.72f * s, 0.72f * s, 90.0f, 180.0f);
            break;
        }
        case 14: {  // 彩色
            SolidBrush r1(Color(255, 224, 72, 72));
            SolidBrush r2(Color(255, 62, 176, 104));
            SolidBrush r3(Color(255, 62, 124, 224));
            g.FillEllipse(&r1, r.X + 0.14f * s, r.Y + 0.18f * s, 0.34f * s, 0.34f * s);
            g.FillEllipse(&r2, r.X + 0.50f, r.Y + 0.24f * s, 0.34f * s, 0.34f * s);
            g.FillEllipse(&r3, r.X + 0.32f * s, r.Y + 0.50f * s, 0.34f * s, 0.34f * s);
            break;
        }
        default:
            L(0.26f, 0.26f, 0.74f, 0.74f);
            L(0.74f, 0.26f, 0.26f, 0.74f);
            break;
    }
}

}  // namespace

void ViewerApp::PaintCadPrint(Graphics& g) {
    if (!cadPrintOpen_ || !cad_) return;
    CadPrintLayout();

    const Color cBg(255, 241, 243, 247);
    const Color cWhite(255, 255, 255, 255);
    const Color cBorder(255, 219, 224, 232);
    const Color cText(255, 38, 54, 70);
    const Color cMuted(255, 122, 133, 148);
    const Color cAccent(255, 42, 122, 196);
    const Color cAccentBg(255, 226, 240, 252);
    const Color cHover(255, 235, 243, 250);
    const Color cPressed(255, 216, 234, 249);

    Font fTitle(family_, SF(17.0f), FontStyleBold, UnitPixel);
    Font fBody(family_, SF(12.8f), FontStyleRegular, UnitPixel);
    Font fBodyBold(family_, SF(12.8f), FontStyleBold, UnitPixel);
    Font fSmall(family_, SF(11.2f), FontStyleRegular, UnitPixel);

    // 整窗浅色背景（覆盖主界面）
    SolidBrush bg(cBg);
    g.FillRectangle(&bg, 0.0f, 0.0f, (REAL)W_, (REAL)H_);

    // 标题栏
    SolidBrush headerBg(cWhite);
    g.FillRectangle(&headerBg, 0.0f, 0.0f, (REAL)W_, (REAL)cadPrintHeaderH_);
    Text(g, Tr(L"打印图纸"), &fTitle,
         RectF(SF(18), 0.0f, SF(140), (REAL)cadPrintHeaderH_), cText, 0);
    if (!doc_.path.empty()) {
        std::wstring fname = BaseNameOf(doc_.path);
        Text(g, fname, &fSmall,
             RectF(SF(112), 0.0f, (REAL)W_ - SF(170), (REAL)cadPrintHeaderH_), cMuted, 0);
    }
    {
        RECT cr = cadPrintBtnRc_[15];
        RectF crf((REAL)cr.left, (REAL)cr.top, (REAL)(cr.right - cr.left), (REAL)(cr.bottom - cr.top));
        if (cadPrintHover_ == 15 || cadPrintPress_ == 15)
            FillRR(g, crf, SF(5), cadPrintPress_ == 15 ? cPressed : cHover);
        DrawCadPrintIcon(g, 15, RectF(crf.X + crf.Width * 0.25f, crf.Y + crf.Height * 0.25f,
                                      crf.Width * 0.5f, crf.Height * 0.5f), cMuted);
    }

    // 工具条
    g.FillRectangle(&headerBg, 0.0f, (REAL)cadPrintHeaderH_, (REAL)W_, (REAL)cadPrintToolbarH_);
    Pen linePen(cBorder, 1.0f);
    g.DrawLine(&linePen, 0.0f, (REAL)(cadPrintHeaderH_ - 1), (REAL)W_, (REAL)(cadPrintHeaderH_ - 1));
    g.DrawLine(&linePen, 0.0f, (REAL)(cadPrintWsTop_ - 1), (REAL)W_, (REAL)(cadPrintWsTop_ - 1));

    static const wchar_t* kLabels[16] = {
        L"", L"打印设置", L"份数设置", L"页面设置", L"批量打印", L"确认打印",
        L"平移", L"缩放", L"框选", L"全图", L"图层", L"线宽", L"线宽设置", L"黑白", L"彩色", L""};
    for (int id = 1; id <= 14; ++id) {
        RECT rc = cadPrintBtnRc_[id];
        if (rc.right <= rc.left) continue;
        RectF r((REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left), (REAL)(rc.bottom - rc.top));
        bool active = false;
        if (id >= 1 && id <= 4) active = (cadPrintPop_ == id - 1);
        else if (id == 6) active = (cadPrintTool_ == 0);
        else if (id == 7) active = (cadPrintTool_ == 1);
        else if (id == 8) active = (cadPrintTool_ == 2);
        else if (id == 10) active = (cadPrintPop_ == 4);
        else if (id == 11) active = cadPrintLwOn_;
        else if (id == 12) active = cadPrintLwPanel_;
        else if (id == 13) active = cadPrintMono_;
        else if (id == 14) active = !cadPrintMono_;
        bool hot = (cadPrintHover_ == id || cadPrintPress_ == id);
        if (active) {
            FillRR(g, r, SF(5), cAccentBg);
            StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(5),
                     Color(255, 168, 210, 245), 1.0f);
        } else if (hot) {
            FillRR(g, r, SF(5), cadPrintPress_ == id ? cPressed : cHover);
        }
        Color fg = active ? cAccent : cText;
        float iconS = SF(17.0f);
        float iconY = r.Y + (r.Height - iconS) * 0.5f;
        // 图标 + 文字整体居中
        const wchar_t* label = Tr(kLabels[id]);
        SizeF ts = MeasureText(g, label, &fBody);
        float total = iconS + SF(4.0f) + ts.Width;
        float startX = r.X + std::max(SF(4.0f), (r.Width - total) * 0.5f);
        DrawCadPrintIcon(g, id, RectF(startX, iconY, iconS, iconS), fg);
        Text(g, label, &fBody,
             RectF(startX + iconS + SF(4.0f), r.Y, r.Width - (startX - r.X) - iconS - SF(6.0f), r.Height),
             fg, 0, false);
    }

    // ---- 工作区：白纸预览 ----
    int wsY = cadPrintWsTop_;
    int wsH = H_ - cadPrintWsTop_;
    g.SetClip(RectF(0.0f, (REAL)wsY, (REAL)W_, (REAL)wsH));

    RectF pr((REAL)cadPrintPaperRc_.left, (REAL)cadPrintPaperRc_.top,
             (REAL)(cadPrintPaperRc_.right - cadPrintPaperRc_.left),
             (REAL)(cadPrintPaperRc_.bottom - cadPrintPaperRc_.top));
    if (pr.Width > 2.0f && pr.Height > 2.0f) {
        // 纸张投影
        for (int i = 4; i >= 1; --i) {
            SolidBrush sh(Color((BYTE)(8 + i * 4), 20, 30, 45));
            g.FillRectangle(&sh, pr.X - i * 1.5f, pr.Y - i * 1.0f + SF(3), pr.Width + i * 3.0f,
                            pr.Height + i * 3.0f);
        }
        SolidBrush paperBg(cWhite);
        g.FillRectangle(&paperBg, pr);
        // 纸面内容：按当前可视区缓存位图（悬停/弹层不重绘矢量；缩放后只绘制视野内图元）
        bool selecting = (cadPrintTool_ == 2);
        bool useClip = (!selecting && cadPrintClipValid_);
        RECT prR = cadPrintPaperRc_;
        RECT vis{std::max((int)prR.left, 0), std::max((int)prR.top, wsY),
                 std::min((int)prR.right, (int)W_), std::min((int)prR.bottom, (int)H_)};
        Gdiplus::Bitmap* viewBmp = nullptr;
        if (vis.right > vis.left && vis.bottom > vis.top) {
            unsigned long long vkey = CadPrintViewCacheKey(vis);
            viewBmp = CadPrintEnsureViewBitmap(vis, vkey);
        }
        if (viewBmp) {
            g.DrawImage(viewBmp, (INT)vis.left, (INT)vis.top,
                        (INT)(vis.right - vis.left), (INT)(vis.bottom - vis.top));
        } else {
            // 回退：直接矢量绘制（裁在页面内）
            GraphicsState pageState = g.Save();
            g.SetClip(pr, CombineModeIntersect);
            g.TranslateTransform(pr.X, pr.Y);
            std::set<std::string> hidden;
            for (const auto& li : cadPrintLayers_)
                if (!li.visible) hidden.insert(li.key);
            CadPrintDrawSheet(g, *cad_, pr.Width, pr.Height, hidden, useClip);
            g.Restore(pageState);
        }

        // 可打印区域虚线框
        RectF ar((REAL)cadPrintPrintableRc_.left, (REAL)cadPrintPrintableRc_.top,
                 (REAL)(cadPrintPrintableRc_.right - cadPrintPrintableRc_.left),
                 (REAL)(cadPrintPrintableRc_.bottom - cadPrintPrintableRc_.top));
        Pen dash(Color(255, 148, 157, 170), std::max(1.0f, SF(1.0f)));
        dash.SetDashStyle(DashStyleDash);
        if (ar.Width > 4.0f && ar.Height > 4.0f) g.DrawRectangle(&dash, ar);
        // 页面边框
        Pen pageBorder(Color(255, 198, 205, 215), 1.0f);
        g.DrawRectangle(&pageBorder, pr);
        // 框选工具下：完整图纸上叠加当前已框选区域，便于缩放后继续调整位置
        if (selecting && cadPrintClipValid_ && cad_) {
            double rx0 = 0, ry0 = 0, rx1 = 1, ry1 = 1;
            CadSceneBounds(*cad_, &rx0, &ry0, &rx1, &ry1);
            double rw = std::max(1e-9, rx1 - rx0), rh = std::max(1e-9, ry1 - ry0);
            double aw = (double)(cadPrintPrintableRc_.right - cadPrintPrintableRc_.left);
            double ah = (double)(cadPrintPrintableRc_.bottom - cadPrintPrintableRc_.top);
            double s = std::min(aw / rw, ah / rh);
            double pcx = ((double)cadPrintPrintableRc_.left + (double)cadPrintPrintableRc_.right) * 0.5;
            double pcy = ((double)cadPrintPrintableRc_.top + (double)cadPrintPrintableRc_.bottom) * 0.5;
            double rcx = (rx0 + rx1) * 0.5, rcy = (ry0 + ry1) * 0.5;
            double wx0 = std::min(cadPrintClipX0_, cadPrintClipX1_);
            double wx1 = std::max(cadPrintClipX0_, cadPrintClipX1_);
            double wy0 = std::min(cadPrintClipY0_, cadPrintClipY1_);
            double wy1 = std::max(cadPrintClipY0_, cadPrintClipY1_);
            RectF cr((REAL)(pcx + (wx0 - rcx) * s), (REAL)(pcy - (wy1 - rcy) * s),
                     (REAL)((wx1 - wx0) * s), (REAL)((wy1 - wy0) * s));
            if (cr.Width > 2.0f && cr.Height > 2.0f) {
                SolidBrush sb(Color(34, 42, 122, 196));
                g.FillRectangle(&sb, cr);
                Pen sp(cAccent, std::max(1.2f, SF(1.5f)));
                sp.SetDashStyle(DashStyleDash);
                g.DrawRectangle(&sp, cr);
            }
        }
        if (cadPrintClipValid_ || selecting) {
            if (!selecting && ar.Width > 4.0f && ar.Height > 4.0f) {
                Pen sPen(cAccent, std::max(1.0f, SF(1.2f)));
                sPen.SetDashStyle(DashStyleDash);
                g.DrawRectangle(&sPen, ar);
            }
            std::wstring tip = selecting
                                   ? (cadPrintClipValid_
                                          ? Tr(L"拖动重新框选打印区域 · 滚轮缩放后继续框选")
                                          : Tr(L"拖动框选打印区域 · 滚轮缩放可调整位置"))
                                   : Tr(L"已框选打印区域（点击「全图」恢复整图）");
            SizeF tsz = MeasureText(g, tip, &fSmall);
            RectF tag(pr.X + SF(8), pr.Y - SF(24), tsz.Width + SF(14), SF(20));
            if (cadPrintLwPanel_ && cadPrintLwRc_.right > tag.X && tag.Y < cadPrintLwRc_.bottom + SF(6))
                tag.X = (REAL)cadPrintLwRc_.right + SF(8);
            if (tag.Y > wsY) {
                FillRR(g, tag, SF(4), Color(235, 42, 122, 196));
                Text(g, tip, &fSmall, tag, cWhite, 1, false);
            }
        }
    }

    // 框选中的蓝色选框
    if (cadPrintDragging_ && cadPrintDragMode_ == 3) {
        int bx0 = std::min(cadPrintDragStart_.x, cadPrintBoxEnd_.x);
        int bx1 = std::max(cadPrintDragStart_.x, cadPrintBoxEnd_.x);
        int by0 = std::min(cadPrintDragStart_.y, cadPrintBoxEnd_.y);
        int by1 = std::max(cadPrintDragStart_.y, cadPrintBoxEnd_.y);
        if (bx1 > bx0 && by1 > by0) {
            SolidBrush sb(Color(40, 42, 122, 196));
            g.FillRectangle(&sb, (REAL)bx0, (REAL)by0, (REAL)(bx1 - bx0), (REAL)(by1 - by0));
            Pen bp(cAccent, std::max(1.0f, SF(1.2f)));
            bp.SetDashStyle(DashStyleDash);
            g.DrawRectangle(&bp, (REAL)bx0, (REAL)by0, (REAL)(bx1 - bx0), (REAL)(by1 - by0));
        }
    }

    // 底部状态提示
    {
        static const wchar_t* kPaper[4] = {L"A4", L"A3", L"A5", L"Letter"};
        int pi = (printPaper_ >= 0 && printPaper_ < 4) ? printPaper_ : 0;
        wchar_t status[160]{};
        swprintf_s(status, L"%s %s · %d 份 · %s · 线宽 %.1f× · %s", kPaper[pi],
                   printOrient_ ? L"横向" : L"纵向", printCopies_, cadPrintMono_ ? L"黑白" : L"彩色",
                   cadPrintLwScale_, cadPrintClipValid_ ? L"框选区域" : L"全图");
        Text(g, status, &fSmall,
             RectF(SF(14), (REAL)(H_ - S(26)), (REAL)(W_ - S(28)), SF(20)), cMuted, 2, false);
    }

    // 线宽设置浮动面板
    if (cadPrintLwPanel_ && cadPrintLwRc_.right > cadPrintLwRc_.left) {
        RectF r((REAL)cadPrintLwRc_.left, (REAL)cadPrintLwRc_.top,
                (REAL)(cadPrintLwRc_.right - cadPrintLwRc_.left),
                (REAL)(cadPrintLwRc_.bottom - cadPrintLwRc_.top));
        for (int i = 3; i >= 1; --i) {
            Color sc((BYTE)(10 + i * 6), 20, 30, 45);
            SolidBrush sh(sc);
            FillRR(g, RectF(r.X - i * 1.2f, r.Y - i * 1.2f + SF(3), r.Width + i * 2.4f,
                            r.Height + i * 2.4f), SF(7), sc);
        }
        FillRR(g, r, SF(7), cWhite);
        StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(7),
                 Color(255, 192, 201, 214), 1.0f);
        Text(g, Tr(L"线宽设置"), &fBodyBold,
             RectF(r.X + SF(12), r.Y + SF(6), r.Width - SF(44), SF(24)), cText, 0);
        {
            RECT cr = cadPrintLwCloseRc_;
            RectF crf((REAL)cr.left, (REAL)cr.top, (REAL)(cr.right - cr.left), (REAL)(cr.bottom - cr.top));
            if (cadPrintHover_ == 23) FillRR(g, crf, SF(4), cHover);
            DrawCadPrintIcon(g, 0, RectF(crf.X + crf.Width * 0.27f, crf.Y + crf.Height * 0.27f,
                                         crf.Width * 0.46f, crf.Height * 0.46f), cMuted);
        }
        Text(g, Tr(L"当前宽度:"), &fBody,
             RectF(r.X + SF(14), r.Y + SF(43), SF(68), SF(30)), cText, 0, false);
        auto drawStepBtn = [&](const RECT& brc, const wchar_t* sym, int hid) {
            RectF b((REAL)brc.left, (REAL)brc.top, (REAL)(brc.right - brc.left), (REAL)(brc.bottom - brc.top));
            FillRR(g, b, SF(4), cadPrintHover_ == hid ? cAccentBg : Color(255, 245, 247, 250));
            StrokeRR(g, RectF(b.X + 0.5f, b.Y + 0.5f, b.Width - 1.0f, b.Height - 1.0f), SF(4),
                     Color(255, 198, 207, 220), 1.0f);
            Text(g, sym, &fBodyBold, b, cadPrintHover_ == hid ? cAccent : cText, 1, false);
        };
        drawStepBtn(cadPrintLwMinusRc_, L"−", 21);
        drawStepBtn(cadPrintLwPlusRc_, L"+", 22);
        wchar_t val[32]{};
        swprintf_s(val, L"%.1f 倍", cadPrintLwScale_);
        Text(g, val, &fBody,
             RectF(r.X + SF(54), r.Y + SF(43), r.Width - SF(108), SF(30)), cText, 1, false);
        Text(g, Tr(L"注：宽度可缩放范围 0.1~4 倍"), &fSmall,
             RectF(r.X + SF(12), r.Y + SF(86), r.Width - SF(24), SF(20)), cMuted, 0, false);
    }

    // ---- 弹出设置面板 ----
    if (cadPrintPop_ >= 0 && cadPrintPopRc_.right > cadPrintPopRc_.left) {
        RectF r((REAL)cadPrintPopRc_.left, (REAL)cadPrintPopRc_.top,
                (REAL)(cadPrintPopRc_.right - cadPrintPopRc_.left),
                (REAL)(cadPrintPopRc_.bottom - cadPrintPopRc_.top));
        for (int i = 4; i >= 1; --i) {
            Color sc((BYTE)(8 + i * 4), 20, 30, 45);
            SolidBrush sh(sc);
            FillRR(g, RectF(r.X - i * 1.4f, r.Y - i * 1.2f + SF(4), r.Width + i * 2.8f,
                            r.Height + i * 2.8f), SF(8), sc);
        }
        FillRR(g, r, SF(8), cWhite);
        StrokeRR(g, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f), SF(8),
                 Color(255, 196, 205, 218), 1.0f);

        auto drawItemBtn = [&](int idx, const wchar_t* label, bool selected, bool bold) {
            RECT rc = cadPrintPopItemRc_[idx];
            if (rc.right <= rc.left) return;
            RectF br((REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left), (REAL)(rc.bottom - rc.top));
            bool hot = (cadPrintHover_ == 30 + idx);
            if (selected) {
                FillRR(g, br, SF(4), cAccentBg);
                StrokeRR(g, RectF(br.X + 0.5f, br.Y + 0.5f, br.Width - 1.0f, br.Height - 1.0f), SF(4),
                         cAccent, 1.0f);
            } else if (hot) {
                FillRR(g, br, SF(4), cHover);
            } else if (!bold) {
                FillRR(g, br, SF(4), Color(255, 246, 248, 251));
                StrokeRR(g, RectF(br.X + 0.5f, br.Y + 0.5f, br.Width - 1.0f, br.Height - 1.0f), SF(4),
                         Color(255, 205, 213, 224), 1.0f);
            }
            Text(g, label, bold ? &fBodyBold : &fBody, br, selected ? cAccent : cText, 1, false);
        };

        if (cadPrintPop_ == 0) {
            Text(g, Tr(L"打印设置"), &fBodyBold,
                 RectF(r.X + SF(16), r.Y + SF(8), r.Width - SF(32), SF(24)), cText, 0);
            std::wstring pn = cadPrintPrinter_.empty() ? L"默认打印机" : cadPrintPrinter_;
            Text(g, Tr(L"打印机：") + pn, &fBody,
                 RectF(r.X + SF(16), r.Y + SF(36), r.Width - SF(32), SF(22)), cText, 0, true);
            static const wchar_t* kPaper[4] = {L"A4", L"A3", L"A5", L"Letter"};
            int pi = (printPaper_ >= 0 && printPaper_ < 4) ? printPaper_ : 0;
            wchar_t sub[128]{};
            swprintf_s(sub, L"%s %s · 页边距：%s", kPaper[pi], printOrient_ ? L"横向" : L"纵向",
                       printMargin_ == 0 ? L"无" : (printMargin_ == 1 ? L"窄" : (printMargin_ == 2 ? L"标准" : L"宽")));
            Text(g, sub, &fSmall,
                 RectF(r.X + SF(16), r.Y + SF(60), r.Width - SF(32), SF(20)), cMuted, 0, false);
            drawItemBtn(0, Tr(L"选择打印机 / 属性…"), false, true);
        } else if (cadPrintPop_ == 1) {
            Text(g, Tr(L"份数设置"), &fBodyBold,
                 RectF(r.X + SF(16), r.Y + SF(8), r.Width - SF(32), SF(24)), cText, 0);
            Text(g, Tr(L"打印份数"), &fBody,
                 RectF(r.X + SF(20), r.Y + SF(38), r.Width - SF(40), SF(18)), cMuted, 0, false);
            drawItemBtn(0, L"−", false, true);
            drawItemBtn(1, L"+", false, true);
            wchar_t val[32]{};
            swprintf_s(val, L"%d 份", printCopies_);
            Text(g, val, &fBodyBold,
                 RectF(r.X + SF(72), r.Y + SF(54), r.Width - SF(144), SF(28)), cText, 1, false);
            Text(g, Tr(L"范围 1~99 份"), &fSmall,
                 RectF(r.X + SF(16), r.Y + SF(94), r.Width - SF(32), SF(20)), cMuted, 0, false);
        } else if (cadPrintPop_ == 2) {
            static const wchar_t* kPaper[4] = {L"A4", L"A3", L"A5", L"Letter"};
            static const wchar_t* kMargin[4] = {L"无", L"窄", L"标准", L"宽"};
            Text(g, Tr(L"页面设置"), &fBodyBold,
                 RectF(r.X + SF(16), r.Y + SF(8), r.Width - SF(32), SF(24)), cText, 0);
            Text(g, Tr(L"纸张"), &fSmall,
                 RectF(r.X + SF(16), r.Y + SF(36), SF(80), SF(18)), cMuted, 0, false);
            for (int i = 0; i < 4; ++i) drawItemBtn(i, kPaper[i], printPaper_ == i, false);
            Text(g, Tr(L"方向"), &fSmall,
                 RectF(r.X + SF(16), r.Y + SF(90), SF(80), SF(18)), cMuted, 0, false);
            drawItemBtn(4, Tr(L"纵向"), printOrient_ == 0, false);
            drawItemBtn(5, Tr(L"横向"), printOrient_ == 1, false);
            Text(g, Tr(L"页边距"), &fSmall,
                 RectF(r.X + SF(16), r.Y + SF(144), SF(80), SF(18)), cMuted, 0, false);
            for (int i = 0; i < 4; ++i) drawItemBtn(6 + i, kMargin[i], printMargin_ == i, false);
        } else if (cadPrintPop_ == 3) {
            int n = 0;
            for (const auto& f : files_) {
                size_t dot = f.path.find_last_of(L'.');
                if (dot == std::wstring::npos) continue;
                std::wstring ext = f.path.substr(dot);
                for (auto& ch : ext) ch = (wchar_t)towlower(ch);
                if (ext == L".dwg" || ext == L".dxf") ++n;
            }
            if (n <= 0) n = 1;
            Text(g, Tr(L"批量打印"), &fBodyBold,
                 RectF(r.X + SF(16), r.Y + SF(8), r.Width - SF(32), SF(24)), cText, 0);
            wchar_t sub[128]{};
            swprintf_s(sub, Tr(L"将按当前设置打印当前文件夹内 %d 个 CAD 图纸（自动适配每张图纸）。"), n);
            Text(g, sub, &fSmall,
                 RectF(r.X + SF(16), r.Y + SF(36), r.Width - SF(32), SF(34)), cMuted, 0, false);
            drawItemBtn(0, Tr(L"开始批量打印"), false, true);
        } else if (cadPrintPop_ == 4) {
            Text(g, Tr(L"图层"), &fBodyBold,
                 RectF(r.X + SF(16), r.Y + SF(8), r.Width - SF(32), SF(24)), cText, 0);
            int rows = std::min((int)cadPrintLayers_.size(), cadPrintPopItemCount_);
            for (int i = 0; i < rows; ++i) {
                int idx = cadPrintLayerScroll_ + i;
                if (idx >= (int)cadPrintLayers_.size()) break;
                RECT rc = cadPrintPopItemRc_[i];
                RectF rr((REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left), (REAL)(rc.bottom - rc.top));
                if (cadPrintHover_ == 30 + i) FillRR(g, rr, SF(4), cHover);
                bool vis = cadPrintLayers_[idx].visible;
                RectF cb(rr.X + SF(6), rr.Y + (rr.Height - SF(14)) * 0.5f, SF(14), SF(14));
                FillRR(g, cb, SF(3), vis ? cAccent : cWhite);
                StrokeRR(g, RectF(cb.X + 0.5f, cb.Y + 0.5f, cb.Width - 1.0f, cb.Height - 1.0f), SF(3),
                         vis ? cAccent : Color(255, 180, 190, 204), 1.0f);
                if (vis) {
                    Pen ck(cWhite, std::max(1.2f, SF(1.4f)));
                    g.DrawLine(&ck, cb.X + SF(3), cb.Y + SF(7), cb.X + SF(6), cb.Y + SF(10));
                    g.DrawLine(&ck, cb.X + SF(6), cb.Y + SF(10), cb.X + SF(11), cb.Y + SF(4));
                }
                Text(g, cadPrintLayers_[idx].name, &fBody,
                     RectF(cb.X + cb.Width + SF(8), rr.Y, rr.Width - cb.Width - SF(18), rr.Height),
                     cText, 0, true);
            }
            if ((int)cadPrintLayers_.size() > rows) {
                Text(g, Tr(L"滚轮查看更多图层"), &fSmall,
                     RectF(r.X + SF(12), r.Y + r.Height - SF(18), r.Width - SF(24), SF(16)), cMuted, 1, false);
            }
        }
    }

    g.ResetClip();
}

void ViewerApp::PaintPdfPrint(Graphics& g) {
    if (!pdfPrintOpen_) return;
    PdfPrintLayout();
    PdfPrintEnsurePreview();

    const Color kBg(255, 240, 240, 240);
    const Color kWhite(255, 255, 255, 255);
    const Color kText(255, 27, 27, 27);
    const Color kMuted(255, 105, 105, 105);
    const Color kDisabled(255, 145, 145, 145);
    const Color kAccent(255, 0, 103, 192);
    const Color kBorder(255, 122, 122, 122);
    const Color kBorderLight(255, 208, 208, 208);
    const Color kHover(255, 229, 241, 251);
    const Color kSelFill(255, 204, 232, 255);
    const Color kErr(255, 196, 43, 28);
    const int pad = S(14);
    const int dw = pdfPrintDlgW_, dh = pdfPrintDlgH_;
    const int dx = pdfPrintDlgX_, dy = pdfPrintDlgY_;

    // 模态遮罩 + 弹窗投影
    {
        SolidBrush dim(Color(105, 20, 26, 36));
        g.FillRectangle(&dim, 0.0f, 0.0f, (REAL)W_, (REAL)H_);
    }
    for (int i = 10; i >= 1; --i) {
        SolidBrush sh(Color((BYTE)(5 + i * 2), 8, 12, 20));
        g.FillRectangle(&sh, (REAL)dx - i * 1.4f + SF(2.0f), (REAL)dy - i * 1.4f + SF(6.0f),
                        (REAL)dw + i * 2.8f, (REAL)dh + i * 2.8f);
    }
    GraphicsState outerGs = g.Save();
    g.TranslateTransform((REAL)dx, (REAL)dy);
    g.SetClip(RectF(0.0f, 0.0f, (REAL)dw, (REAL)dh), CombineModeIntersect);

    SolidBrush bg(kBg);
    g.FillRectangle(&bg, 0.0f, 0.0f, (REAL)dw, (REAL)dh);

    auto fillRect = [&](const RECT& rc, const Color& c) {
        if (rc.right <= rc.left || rc.bottom <= rc.top) return;
        SolidBrush b(c);
        g.FillRectangle(&b, (REAL)rc.left, (REAL)rc.top, (REAL)(rc.right - rc.left),
                        (REAL)(rc.bottom - rc.top));
    };
    auto strokeRect = [&](const RECT& rc, const Color& c, float w) {
        if (rc.right <= rc.left || rc.bottom <= rc.top) return;
        Pen p(c, w);
        g.DrawRectangle(&p, (REAL)rc.left + w * 0.5f, (REAL)rc.top + w * 0.5f,
                        (REAL)(rc.right - rc.left) - w, (REAL)(rc.bottom - rc.top) - w);
    };
    auto rct = [](const RECT& r) {
        return RectF((REAL)r.left, (REAL)r.top, (REAL)(r.right - r.left), (REAL)(r.bottom - r.top));
    };

    auto drawButton = [&](const RECT& rc, const std::wstring& label, bool primary, bool hot) {
        if (rc.right <= rc.left) return;
        fillRect(rc, hot ? kHover : kWhite);
        strokeRect(rc, primary ? kAccent : (hot ? kAccent : kBorder), primary ? SF(2.0f) : 1.0f);
        Text(g, label, primary ? fBold_ : fBody_, rct(rc), kText, 1);
    };
    auto drawCheckbox = [&](const RECT& rc, bool checked, const std::wstring& label) {
        if (rc.right <= rc.left) return;
        const float bs = SF(16.0f);
        const float bx = (REAL)rc.left + SF(1.0f);
        const float by = (REAL)rc.top + ((REAL)(rc.bottom - rc.top) - bs) * 0.5f;
        RectF box(bx, by, bs, bs);
        SolidBrush wb(kWhite);
        g.FillRectangle(&wb, box);
        Pen bp(kBorder, 1.0f);
        g.DrawRectangle(&bp, bx + 0.5f, by + 0.5f, bs - 1.0f, bs - 1.0f);
        if (checked) {
            Pen cp(kAccent, std::max(1.6f, SF(1.8f)));
            cp.SetStartCap(LineCapRound);
            cp.SetEndCap(LineCapRound);
            g.DrawLine(&cp, bx + bs * 0.22f, by + bs * 0.52f, bx + bs * 0.44f, by + bs * 0.74f);
            g.DrawLine(&cp, bx + bs * 0.44f, by + bs * 0.74f, bx + bs * 0.80f, by + bs * 0.28f);
        }
        Text(g, label, fBody_,
             RectF(bx + bs + SF(6.0f), (REAL)rc.top, (REAL)(rc.right - rc.left) - bs - SF(8.0f),
                   (REAL)(rc.bottom - rc.top)),
             kText, 0);
    };
    auto drawRadio = [&](const RECT& rc, bool selected, const std::wstring& label, bool enabled = true) {
        if (rc.right <= rc.left) return;
        const float d = SF(16.0f);
        const float cx = (REAL)rc.left + SF(1.0f);
        const float cy = (REAL)rc.top + ((REAL)(rc.bottom - rc.top) - d) * 0.5f;
        SolidBrush wb(kWhite);
        g.FillEllipse(&wb, cx, cy, d, d);
        Pen bp(enabled ? kBorder : kBorderLight, 1.0f);
        g.DrawEllipse(&bp, cx + 0.5f, cy + 0.5f, d - 1.0f, d - 1.0f);
        if (selected) {
            SolidBrush dot(kAccent);
            float id = d * 0.46f;
            g.FillEllipse(&dot, cx + (d - id) * 0.5f, cy + (d - id) * 0.5f, id, id);
        }
        Text(g, label, fBody_,
             RectF(cx + d + SF(7.0f), (REAL)rc.top, (REAL)(rc.right - rc.left) - d - SF(9.0f),
                   (REAL)(rc.bottom - rc.top)),
             enabled ? kText : kDisabled, 0);
    };
    auto drawEdit = [&](const RECT& rc, const std::wstring& text, bool focused,
                        bool enabled = true, const Color& fg = Color(255, 27, 27, 27),
                        bool selectAll = false) {
        if (rc.right <= rc.left) return;
        fillRect(rc, enabled ? kWhite : Color(255, 230, 230, 230));
        strokeRect(rc, focused ? kAccent : kBorder, focused ? SF(2.0f) : 1.0f);
        const float tx = (REAL)rc.left + SF(6.0f);
        const float tw = (REAL)(rc.right - rc.left) - SF(12.0f);
        if (focused && selectAll && !text.empty()) {
            SizeF sz = MeasureText(g, text, fBody_);
            SolidBrush sb(kSelFill);
            g.FillRectangle(&sb, tx - SF(1.0f), (REAL)rc.top + SF(4.0f),
                            std::min(sz.Width, tw) + SF(2.0f),
                            (REAL)(rc.bottom - rc.top) - SF(8.0f));
        }
        Text(g, text, fBody_, RectF(tx, (REAL)rc.top, tw, (REAL)(rc.bottom - rc.top)),
             enabled ? fg : kDisabled, 0);
        if (focused) {
            SizeF sz = MeasureText(g, text, fBody_);
            float cx = (selectAll && !text.empty())
                           ? tx + std::min(sz.Width, tw) + SF(2.0f)
                           : std::min(tx + sz.Width, (REAL)rc.right - SF(6.0f));
            Pen cp(kText, std::max(1.0f, SF(1.0f)));
            g.DrawLine(&cp, cx + SF(1.0f), (REAL)rc.top + SF(5.0f), cx + SF(1.0f),
                       (REAL)rc.bottom - SF(5.0f));
        }
    };
    auto drawCombo = [&](const RECT& rc, const std::wstring& text, bool open, bool enabled = true) {
        if (rc.right <= rc.left) return;
        fillRect(rc, enabled ? kWhite : Color(255, 230, 230, 230));
        strokeRect(rc, open ? kAccent : kBorder, open ? SF(2.0f) : 1.0f);
        const float arrowW = SF(24.0f);
        const float ax = (REAL)rc.right - arrowW;
        Pen sep(kBorderLight, 1.0f);
        g.DrawLine(&sep, ax, (REAL)rc.top + 1.0f, ax, (REAL)rc.bottom - 1.0f);
        Text(g, text, fBody_, RectF((REAL)rc.left + SF(8.0f), (REAL)rc.top,
                                     (REAL)(rc.right - rc.left) - arrowW - SF(10.0f),
                                     (REAL)(rc.bottom - rc.top)),
             enabled ? kText : kDisabled, 0);
        float cx = ax + arrowW * 0.5f, cy = ((REAL)rc.top + (REAL)rc.bottom) * 0.5f;
        Pen ap(kText, std::max(1.2f, SF(1.3f)));
        g.DrawLine(&ap, cx - SF(4.5f), cy - SF(2.0f), cx, cy + SF(2.5f));
        g.DrawLine(&ap, cx, cy + SF(2.5f), cx + SF(4.5f), cy - SF(2.0f));
    };
    auto drawSep = [&](float y, float x0, float x1) {
        Pen p(kBorderLight, 1.0f);
        g.DrawLine(&p, x0, y, x1, y);
    };

    // 弹窗标题栏（可拖动，右上角关闭）
    fillRect(pdfPrintRcTitle_, kWhite);
    fillRect(RECT{0, pdfPrintTitleH_ - 1, dw, pdfPrintTitleH_}, kBorderLight);
    Text(g, Tr(L"打印"), fBold_, RectF(S(14), 0, (REAL)(dw - S(60)), (REAL)pdfPrintTitleH_),
         kText, 0);
    if (pdfPrintHover_ == 60) fillRect(pdfPrintRcClose_, Color(255, 232, 232, 232));
    {
        const RECT& cr = pdfPrintRcClose_;
        float cx = ((REAL)cr.left + (REAL)cr.right) * 0.5f;
        float cy = ((REAL)cr.top + (REAL)cr.bottom) * 0.5f;
        float r = SF(4.8f);
        Pen xp(pdfPrintHover_ == 60 ? kText : kMuted, std::max(1.2f, SF(1.4f)));
        xp.SetStartCap(LineCapRound);
        xp.SetEndCap(LineCapRound);
        g.DrawLine(&xp, cx - r, cy - r, cx + r, cy + r);
        g.DrawLine(&xp, cx + r, cy - r, cx - r, cy + r);
    }

    const REAL leftX = (REAL)pad;
    const REAL leftR = (REAL)(pdfPrintLeftW_ - pad);
    const REAL rx = (REAL)pdfPrintRightX_;
    const REAL rw = (REAL)pdfPrintRightW_;

    // ===== 顶部：打印机、份数、灰度、节省墨水 =====
    {
        const RECT& rc = pdfPrintRcPrinter_;
        Text(g, Tr(L"打印机(N):"), fBody_,
             RectF(leftX, (REAL)rc.top - SF(1.0f), SF(72.0f), (REAL)(rc.bottom - rc.top) + SF(2.0f)),
             kText, 0);
        std::wstring pn = pdfPrintPrinter_;
        if (pn.empty()) pn = Tr(L"未检测到打印机");
        drawCombo(rc, pn, pdfPrintComboDrop_ == 1, !pn.empty());
        drawButton(pdfPrintRcProp_, Tr(L"属性(P)"), false, pdfPrintHover_ == 2);
        drawButton(pdfPrintRcAdv_, Tr(L"高级(D)"), false, pdfPrintHover_ == 3);
        const std::wstring hl = Tr(L"帮助(H)");
        SizeF hsz = MeasureText(g, hl, fBody_);
        RectF hr = rct(pdfPrintRcHelp_);
        Text(g, hl, fBody_, hr, kAccent, 2);
        Pen up(kAccent, 1.0f);
        g.DrawLine(&up, hr.X + hr.Width - hsz.Width, hr.Y + hr.Height * 0.5f + SF(8.0f),
                   hr.X + hr.Width, hr.Y + hr.Height * 0.5f + SF(8.0f));

        Text(g, Tr(L"份数(C):"), fBody_,
             RectF(leftX, (REAL)pdfPrintRcCopies_.top, SF(64.0f),
                   (REAL)(pdfPrintRcCopies_.bottom - pdfPrintRcCopies_.top)),
             kText, 0);
        std::wstring cp = (pdfPrintFocus_ == 1) ? pdfPrintEdit_ : std::to_wstring(pdfPrintCopies_);
        drawEdit(pdfPrintRcCopies_, cp, pdfPrintFocus_ == 1, true,
                 pdfPrintFocus_ == 1 ? kText : Color(255, 27, 27, 27),
                 pdfPrintFocus_ == 1 && pdfPrintEditAll_);
        fillRect(pdfPrintRcCopiesUp_, kWhite);
        fillRect(pdfPrintRcCopiesDown_, kWhite);
        strokeRect(pdfPrintRcCopiesUp_, kBorder, 1.0f);
        strokeRect(pdfPrintRcCopiesDown_, kBorder, 1.0f);
        {
            float mx = ((REAL)pdfPrintRcCopiesUp_.left + (REAL)pdfPrintRcCopiesUp_.right) * 0.5f;
            float my = ((REAL)pdfPrintRcCopiesUp_.top + (REAL)pdfPrintRcCopiesUp_.bottom) * 0.5f;
            Pen ap(kText, std::max(1.0f, SF(1.1f)));
            g.DrawLine(&ap, mx - SF(4.0f), my + SF(2.0f), mx, my - SF(2.0f));
            g.DrawLine(&ap, mx, my - SF(2.0f), mx + SF(4.0f), my + SF(2.0f));
            my = ((REAL)pdfPrintRcCopiesDown_.top + (REAL)pdfPrintRcCopiesDown_.bottom) * 0.5f;
            g.DrawLine(&ap, mx - SF(4.0f), my - SF(2.0f), mx, my + SF(2.0f));
            g.DrawLine(&ap, mx, my + SF(2.0f), mx + SF(4.0f), my - SF(2.0f));
        }
        drawCheckbox(pdfPrintRcGray_, pdfPrintGray_, Tr(L"灰度(黑白色)打印(Y)"));
        drawCheckbox(pdfPrintRcSaver_, pdfPrintSaver_, Tr(L"节省墨水/墨粉"));
        drawSep((REAL)(pdfPrintYPages_ - S(8)), leftX, leftR);
    }

    // ===== 要打印的页面 =====
    {
        Text(g, Tr(L"要打印的页面"), fBold_,
             RectF(leftX, (REAL)pdfPrintYPages_, SF(240.0f), SF(22.0f)), kText, 0);
        drawRadio(pdfPrintRcRangeAll_, pdfPrintRange_ == 0, Tr(L"所有页面(A)"));
        drawRadio(pdfPrintRcRangeCur_, pdfPrintRange_ == 1, Tr(L"当前页面(U)"),
                  doc_.pageCount > 1);
        drawRadio(pdfPrintRcRangeCustom_, pdfPrintRange_ == 2, Tr(L"页面(G)"));
        std::wstring pt = (pdfPrintFocus_ == 2) ? pdfPrintEdit_ : pdfPrintPagesText_;
        drawEdit(pdfPrintRcPagesEdit_, pt, pdfPrintFocus_ == 2, pdfPrintRange_ == 2, kText,
                 pdfPrintFocus_ == 2 && pdfPrintEditAll_);
        if (pdfPrintRange_ == 2 && !pdfPrintRangeValid_) {
            Text(g, Tr(L"页码格式无效"), fSmall_,
                 RectF((REAL)pdfPrintRcPagesEdit_.right + SF(8.0f),
                       (REAL)pdfPrintRcPagesEdit_.top, SF(150.0f),
                       (REAL)(pdfPrintRcPagesEdit_.bottom - pdfPrintRcPagesEdit_.top)),
                 kErr, 0);
        }
        // 更多选项
        Text(g, pdfPrintMore_ ? L"▾" : L"▸", fSmall_,
             RectF(leftX + SF(2.0f), (REAL)pdfPrintRcMore_.top, SF(16.0f),
                   (REAL)(pdfPrintRcMore_.bottom - pdfPrintRcMore_.top)),
             kText, 1, false);
        Text(g, Tr(L"更多选项"), fBody_,
             RectF(leftX + SF(20.0f), (REAL)pdfPrintRcMore_.top,
                   (REAL)(pdfPrintRcMore_.right - pdfPrintRcMore_.left) - SF(20.0f),
                   (REAL)(pdfPrintRcMore_.bottom - pdfPrintRcMore_.top)),
             kText, 0);
        drawSep((REAL)(pdfPrintYSize_ - S(8)), leftX, leftR);
    }

    // ===== 调整页面大小和处理页面 =====
    {
        Text(g, Tr(L"调整页面大小和处理页面"), fBold_,
             RectF(leftX, (REAL)pdfPrintYSize_, SF(280.0f), SF(22.0f)), kText, 0);
        // 小信息图标
        float ix = leftX + SF(214.0f), iy = (REAL)pdfPrintYSize_ + SF(11.0f);
        Pen ip(kMuted, 1.0f);
        g.DrawEllipse(&ip, ix - SF(7.0f), iy - SF(7.0f), SF(14.0f), SF(14.0f));
        Text(g, L"i", fTiny_, RectF(ix - SF(7.0f), iy - SF(8.0f), SF(14.0f), SF(16.0f)), kMuted, 1);

        const wchar_t* modes[4] = {Tr(L"大小"), Tr(L"海报"), Tr(L"多页"), Tr(L"小册子")};
        for (int i = 0; i < 4; ++i) {
            const RECT& rc = pdfPrintRcMode_[i];
            if (rc.right <= rc.left) continue;
            const bool sel = pdfPrintSizeMode_ == i;
            const bool hot = pdfPrintHover_ == 18 + i;
            fillRect(rc, sel ? kWhite : (hot ? kHover : kWhite));
            strokeRect(rc, sel ? kAccent : (hot ? kAccent : kBorder), sel ? SF(2.0f) : 1.0f);
            Text(g, modes[i], sel ? fBold_ : fBody_, rct(rc), kText, 1);
        }

        const float sx0 = leftX;
        if (pdfPrintSizeMode_ == 0) {
            drawRadio(pdfPrintRcFit_, pdfPrintScaleMode_ == 0, Tr(L"适合"));
            drawRadio(pdfPrintRcActual_, pdfPrintScaleMode_ == 1, Tr(L"实际大小"));
            drawRadio(pdfPrintRcShrink_, pdfPrintScaleMode_ == 2, Tr(L"缩小过大的页面"));
            drawRadio(pdfPrintRcCustom_, pdfPrintScaleMode_ == 3, Tr(L"自定义比例"));
            wchar_t sbuf[32];
            if (std::fabs(pdfPrintScalePct_ - floor(pdfPrintScalePct_ + 0.5)) < 0.05)
                swprintf(sbuf, 32, L"%d", (int)floor(pdfPrintScalePct_ + 0.5));
            else
                swprintf(sbuf, 32, L"%.1f", pdfPrintScalePct_);
            std::wstring st = (pdfPrintFocus_ == 3) ? pdfPrintEdit_ : sbuf;
            drawEdit(pdfPrintRcScaleEdit_, st, pdfPrintFocus_ == 3, pdfPrintScaleMode_ == 3, kText,
                     pdfPrintFocus_ == 3 && pdfPrintEditAll_);
            Text(g, L"%", fBody_,
                 RectF((REAL)pdfPrintRcScaleEdit_.right + SF(6.0f),
                       (REAL)pdfPrintRcScaleEdit_.top, SF(24.0f),
                       (REAL)(pdfPrintRcScaleEdit_.bottom - pdfPrintRcScaleEdit_.top)),
                 kText, 0);
            drawCheckbox(pdfPrintRcPaperByPdf_, pdfPrintPaperByPdf_,
                         Tr(L"按照 PDF 页面大小选择纸张来源(Z)"));
        } else if (pdfPrintSizeMode_ == 1) {
            const int sy = pdfPrintRcPoster_[0].top - S(32);
            Text(g, Tr(L"平铺打印：每页放大后拆分到多张纸上"), fBody_,
                 RectF(sx0, (REAL)sy, leftR - sx0, SF(22.0f)), kMuted, 0);
            static const wchar_t* kG[3] = {L"2 x 2", L"3 x 3", L"4 x 4"};
            for (int i = 0; i < 3; ++i) {
                const RECT& rc = pdfPrintRcPoster_[i];
                bool sel = pdfPrintPosterGrid_ == i + 2;
                fillRect(rc, kWhite);
                strokeRect(rc, sel ? kAccent : kBorder, sel ? SF(2.0f) : 1.0f);
                Text(g, kG[i], sel ? fBold_ : fBody_, rct(rc), kText, 1);
            }
            drawCheckbox(pdfPrintRcPosterCut_, pdfPrintPosterCut_, Tr(L"打印裁剪标记"));
        } else if (pdfPrintSizeMode_ == 2) {
            const int sy = pdfPrintRcNup_[0].top - S(30);
            Text(g, Tr(L"每张纸的页数"), fBody_,
                 RectF(sx0, (REAL)sy, leftR - sx0, SF(22.0f)), kText, 0);
            static const int kN[6] = {1, 2, 4, 6, 9, 16};
            wchar_t lb[32];
            for (int i = 0; i < 6; ++i) {
                swprintf(lb, 32, L"%d 页", kN[i]);
                const RECT& rc = pdfPrintRcNup_[i];
                bool sel = pdfPrintNup_ == kN[i];
                fillRect(rc, sel ? kWhite : kWhite);
                strokeRect(rc, sel ? kAccent : kBorder, sel ? SF(2.0f) : 1.0f);
                Text(g, lb, sel ? fBold_ : fBody_, rct(rc), kText, 1);
            }
            wchar_t sum[128];
            swprintf(sum, 128, Tr(L"每张纸按从左到右、从上到下排列 %d 页"), pdfPrintNup_);
            Text(g, sum, fSmall_,
                 RectF(sx0, (REAL)(pdfPrintRcNup_[0].bottom + S(10)), leftR - sx0, SF(20.0f)),
                 kMuted, 0);
        } else {
            const int sy = pdfPrintRcMode_[0].bottom + S(14);
            Text(g, Tr(L"每张纸打印 2 页，按对折装订顺序重新排列页面。"), fBody_,
                 RectF(sx0, (REAL)sy, leftR - sx0, SF(22.0f)), kText, 0);
            Text(g, Tr(L"打印后从中间对折，即可按页码顺序装订成册（建议双面打印）。"), fBody_,
                 RectF(sx0, (REAL)(sy + S(26)), leftR - sx0, SF(22.0f)), kMuted, 0);
        }
        drawSep((REAL)(pdfPrintYOrient_ - S(12)), leftX, leftR);
    }

    // ===== 方向 =====
    {
        Text(g, Tr(L"方向:"), fBold_,
             RectF(leftX, (REAL)pdfPrintYOrient_, SF(120.0f), SF(22.0f)), kText, 0);
        drawRadio(pdfPrintRcOrient_[0], pdfPrintOrientMode_ == 0, Tr(L"自动纵向/横向(B)"));
        drawRadio(pdfPrintRcOrient_[1], pdfPrintOrientMode_ == 1, Tr(L"纵向"));
        drawRadio(pdfPrintRcOrient_[2], pdfPrintOrientMode_ == 2, Tr(L"横向"));
    }

    // ===== 右侧：注释和表单 + 预览 =====
    {
        Pen vp(kBorderLight, 1.0f);
        g.DrawLine(&vp, rx - SF(9.0f), (REAL)pdfPrintYPages_, rx - SF(9.0f),
                   (REAL)(H_ - S(60)));

        const REAL ry = (REAL)pdfPrintRcAnnot_.top - SF(26.0f);
        Text(g, Tr(L"注释和表单(M)"), fBold_, RectF(rx, ry, rw, SF(22.0f)), kText, 0);
        static const wchar_t* kAnnot[3] = {Tr(L"文档和标记"), Tr(L"文档"), Tr(L"仅标记")};
        int ai = std::max(0, std::min(2, pdfPrintAnnot_));
        drawCombo(pdfPrintRcAnnot_, kAnnot[ai], pdfPrintComboDrop_ == 2, true);
        drawButton(pdfPrintRcAnnotBtn_, Tr(L"小结注释(T)"), false, pdfPrintHover_ == 42);
        if (!pdfPrintHint_.empty()) {
            Text(g, pdfPrintHint_, fSmall_,
                 RectF(rx, (REAL)pdfPrintRcAnnotBtn_.bottom + SF(5.0f), rw, SF(18.0f)),
                 kMuted, 0);
        }

        // 比例与纸张尺寸
        double shownPct = 100.0;
        float wmm = 210.0f, hmm = 297.0f;
        if (!pdfPrintJobs_.empty() && pdfPrintPreviewPage_ >= 0 &&
            pdfPrintPreviewPage_ < (int)pdfPrintJobs_.size()) {
            const PdfPrintJob& job = pdfPrintJobs_[(size_t)pdfPrintPreviewPage_];
            shownPct = (double)PdfPrintScaleForJob(job) * 100.0;
            PdfPrintJobPaperMm(job, &wmm, &hmm);
        }
        const REAL scaleY = (REAL)pdfPrintRcAnnotBtn_.bottom + SF(34.0f);
        wchar_t pctBuf[64];
        if (std::fabs(shownPct - floor(shownPct + 0.5)) < 0.05)
            swprintf(pctBuf, 64, Tr(L"比例: %d%%"), (int)floor(shownPct + 0.5));
        else
            swprintf(pctBuf, 64, Tr(L"比例: %.1f%%"), shownPct);
        Text(g, pctBuf, fBold_, RectF(rx, scaleY, rw, SF(22.0f)), kText, 0);
        auto cmNum = [](float mm) -> std::wstring {
            float cm = mm / 10.0f;
            wchar_t b[32];
            if (std::fabs(cm - (float)floor(cm + 0.5f)) < 0.05f)
                swprintf(b, 32, L"%d", (int)floor(cm + 0.5f));
            else
                swprintf(b, 32, L"%.1f", cm);
            return b;
        };
        std::wstring dims = cmNum(wmm) + L" x " + cmNum(hmm) + L" " + Tr(L"厘米");
        Text(g, dims, fSmall_, RectF(rx, scaleY + SF(26.0f), rw, SF(20.0f)), kMuted, 0);

        // 白纸预览 + 投影
        const RectF paper = rct(pdfPrintRcPaper_);
        for (int i = 6; i >= 1; --i)
            FillRR(g, RectF(paper.X - i * 1.2f, paper.Y - i * 1.2f + SF(4.0f),
                            paper.Width + i * 2.4f, paper.Height + i * 2.4f),
                   SF(1.5f), Color((BYTE)(8 + i * 6), 0, 0, 0));
        SolidBrush wp(kWhite);
        g.FillRectangle(&wp, paper);
        if (pdfPrintSheet_) {
            g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
            g.DrawImage(pdfPrintSheet_, paper, 0.0f, 0.0f, (REAL)pdfPrintSheet_->GetWidth(),
                        (REAL)pdfPrintSheet_->GetHeight(), UnitPixel);
        } else {
            std::wstring msg = pdfPrintJobs_.empty()
                                   ? Tr(L"没有可打印的页面，请检查页码范围")
                                   : Tr(L"正在渲染预览…");
            Text(g, msg, fBody_, paper, kMuted, 1);
        }
        Pen edge(Color(255, 90, 90, 90), 1.0f);
        g.DrawRectangle(&edge, paper.X, paper.Y, paper.Width, paper.Height);

        // 预览翻页按钮、滑轨、页码
        const int total = (int)pdfPrintJobs_.size();
        auto navBtn = [&](const RECT& rc, const wchar_t* glyph, bool enabled, bool hot) {
            fillRect(rc, hot && enabled ? kHover : kWhite);
            strokeRect(rc, hot && enabled ? kAccent : kBorder, 1.0f);
            Text(g, glyph, fBody_, rct(rc), enabled ? kText : kDisabled, 1, false);
        };
        navBtn(pdfPrintRcPrev_, L"‹", pdfPrintPreviewPage_ > 0, pdfPrintHover_ == 46);
        navBtn(pdfPrintRcNext_, L"›", pdfPrintPreviewPage_ < total - 1, pdfPrintHover_ == 47);
        {
            float x0 = (REAL)pdfPrintRcPrev_.right + SF(10.0f);
            float x1 = (REAL)pdfPrintRcNext_.left - SF(10.0f);
            float ty = ((REAL)pdfPrintRcPrev_.top + (REAL)pdfPrintRcPrev_.bottom) * 0.5f;
            Pen track(Color(255, 200, 200, 200), std::max(1.5f, SF(3.0f)));
            g.DrawLine(&track, x0, ty, x1, ty);
            float frac = (total > 1) ? (float)pdfPrintPreviewPage_ / (float)(total - 1) : 0.0f;
            float tw = SF(26.0f);
            float tx = x0 + (x1 - x0 - tw) * std::max(0.0f, std::min(1.0f, frac));
            FillRR(g, RectF(tx, ty - SF(4.0f), tw, SF(8.0f)), SF(4.0f),
                   total > 0 ? kAccent : Color(255, 170, 170, 170));
        }
        {
            wchar_t pg[128] = L"";
            const int srcTotal = std::max(1, doc_.pageCount > 0 ? doc_.pageCount : 1);
            if (total > 0 && pdfPrintPreviewPage_ >= 0 && pdfPrintPreviewPage_ < total) {
                const PdfPrintJob& job = pdfPrintJobs_[(size_t)pdfPrintPreviewPage_];
                int first = -1, last = -1;
                for (int v : job.pages) {
                    if (v < 0) continue;
                    if (first < 0) first = v;
                    last = v;
                }
                if (first < 0) first = 0;
                if (pdfPrintSizeMode_ == 1) {
                    swprintf(pg, 128, Tr(L"第 %d 页，共 %d 页（拼块 %d/%d）"), first + 1, srcTotal,
                             pdfPrintPreviewPage_ % (pdfPrintPosterGrid_ * pdfPrintPosterGrid_) + 1,
                             pdfPrintPosterGrid_ * pdfPrintPosterGrid_);
                } else if (pdfPrintSizeMode_ == 2 && last > first) {
                    swprintf(pg, 128, Tr(L"第 %d-%d 页，共 %d 页（第 %d/%d 张）"), first + 1,
                             last + 1, srcTotal, pdfPrintPreviewPage_ + 1, total);
                } else if (pdfPrintSizeMode_ == 3) {
                    swprintf(pg, 128, Tr(L"第 %d 页，共 %d 页（第 %d/%d 张）"), first + 1, srcTotal,
                             pdfPrintPreviewPage_ + 1, total);
                } else {
                    swprintf(pg, 128, Tr(L"第 %d 页，共 %d 页"), first + 1, srcTotal);
                }
            } else {
                swprintf(pg, 128, Tr(L"第 0 页，共 %d 页"), srcTotal);
            }
            Text(g, pg, fBody_, RectF(rx, (REAL)(H_ - S(64)), rw, SF(24.0f)), kText, 1, false);
        }
    }

    // ===== 底部按钮 =====
    drawButton(pdfPrintRcPageSetup_, Tr(L"页面设置(S)..."), false, pdfPrintHover_ == 43);
    drawButton(pdfPrintRcPrint_, Tr(L"打印"), true, pdfPrintHover_ == 44);
    drawButton(pdfPrintRcCancel_, Tr(L"取消"), false, pdfPrintHover_ == 45);

    // ===== 浮出菜单：打印机下拉 =====
    if (pdfPrintComboDrop_ == 1 && pdfPrintPrinterCount_ > 0) {
        RECT rc = pdfPrintRcPrinterDrop_;
        RectF r = rct(rc);
        for (int i = 4; i >= 1; --i)
            FillRR(g, RectF(r.X - i, r.Y - i + SF(3.0f), r.Width + i * 2.0f, r.Height + i * 2.0f),
                   SF(2.0f), Color((BYTE)(10 + i * 9), 0, 0, 0));
        fillRect(rc, kWhite);
        strokeRect(rc, kBorder, 1.0f);
        for (int i = 0; i < pdfPrintPrinterCount_; ++i) {
            RECT ir = pdfPrintRcPrinterItem_[i];
            bool hot = pdfPrintHover_ == 200 + i;
            bool cur = (i < (int)pdfPrintPrinters_.size() &&
                        _wcsicmp(pdfPrintPrinters_[(size_t)i].c_str(), pdfPrintPrinter_.c_str()) == 0);
            if (hot) fillRect(ir, kHover);
            Text(g, pdfPrintPrinters_[(size_t)i], fBody_, rct(ir), kText, 0);
            if (cur) {
                Pen cp(kAccent, std::max(1.5f, SF(1.7f)));
                float cx = (REAL)ir.right - SF(18.0f), cy = ((REAL)ir.top + (REAL)ir.bottom) * 0.5f;
                g.DrawLine(&cp, cx - SF(5.0f), cy, cx - SF(1.0f), cy + SF(4.0f));
                g.DrawLine(&cp, cx - SF(1.0f), cy + SF(4.0f), cx + SF(6.0f), cy - SF(5.0f));
            }
        }
    }

    // ===== 浮出菜单：注释和表单下拉 =====
    if (pdfPrintComboDrop_ == 2) {
        RECT rc = pdfPrintRcAnnotDrop_;
        RectF r = rct(rc);
        for (int i = 4; i >= 1; --i)
            FillRR(g, RectF(r.X - i, r.Y - i + SF(3.0f), r.Width + i * 2.0f, r.Height + i * 2.0f),
                   SF(2.0f), Color((BYTE)(10 + i * 9), 0, 0, 0));
        fillRect(rc, kWhite);
        strokeRect(rc, kBorder, 1.0f);
        static const wchar_t* kAnnot[3] = {Tr(L"文档和标记"), Tr(L"文档"), Tr(L"仅标记")};
        for (int i = 0; i < 3; ++i) {
            RECT ir = pdfPrintRcAnnotItem_[i];
            bool hot = pdfPrintHover_ == 300 + i;
            bool cur = pdfPrintAnnot_ == i;
            if (hot) fillRect(ir, kHover);
            Text(g, kAnnot[i], fBody_, rct(ir), kText, 0);
            if (cur) {
                Pen cp(kAccent, std::max(1.5f, SF(1.7f)));
                float cx = (REAL)ir.right - SF(18.0f), cy = ((REAL)ir.top + (REAL)ir.bottom) * 0.5f;
                g.DrawLine(&cp, cx - SF(5.0f), cy, cx - SF(1.0f), cy + SF(4.0f));
                g.DrawLine(&cp, cx - SF(1.0f), cy + SF(4.0f), cx + SF(6.0f), cy - SF(5.0f));
            }
        }
    }

    // ===== 浮出菜单：页面设置纸张 =====
    if (pdfPrintPaperPop_) {
        RECT rc = pdfPrintRcPaperPop_;
        RectF r = rct(rc);
        for (int i = 4; i >= 1; --i)
            FillRR(g, RectF(r.X - i, r.Y - i + SF(3.0f), r.Width + i * 2.0f, r.Height + i * 2.0f),
                   SF(2.0f), Color((BYTE)(10 + i * 9), 0, 0, 0));
        fillRect(rc, kWhite);
        strokeRect(rc, kBorder, 1.0f);
        Text(g, Tr(L"纸张大小"), fBold_,
             RectF(r.X + SF(10.0f), r.Y + SF(4.0f), r.Width - SF(20.0f), SF(26.0f)), kText, 0);
        static const wchar_t* kPaperName[4] = {L"A4", L"A3", L"A5", L"Letter"};
        static const wchar_t* kPaperDim[4] = {L"21 × 29.7 厘米", L"29.7 × 42 厘米",
                                              L"14.8 × 21 厘米", L"21.6 × 27.9 厘米"};
        for (int i = 0; i < 4; ++i) {
            RECT ir = pdfPrintRcPaperItem_[i];
            bool hot = pdfPrintHover_ == 48 + i;
            bool cur = pdfPrintPaper_ == i;
            if (hot) fillRect(ir, kHover);
            Text(g, kPaperName[i], cur ? fBold_ : fBody_,
                 RectF((REAL)ir.left + SF(10.0f), (REAL)ir.top, SF(56.0f),
                       (REAL)(ir.bottom - ir.top)),
                 cur ? kAccent : kText, 0);
            Text(g, kPaperDim[i], fSmall_,
                 RectF((REAL)ir.left + SF(66.0f), (REAL)ir.top, (REAL)(ir.right - ir.left) - SF(74.0f),
                       (REAL)(ir.bottom - ir.top)),
                 kMuted, 0);
            if (cur) {
                Pen cp(kAccent, std::max(1.5f, SF(1.7f)));
                float cx = (REAL)ir.right - SF(14.0f), cy = ((REAL)ir.top + (REAL)ir.bottom) * 0.5f;
                g.DrawLine(&cp, cx - SF(5.0f), cy, cx - SF(1.0f), cy + SF(4.0f));
                g.DrawLine(&cp, cx - SF(1.0f), cy + SF(4.0f), cx + SF(6.0f), cy - SF(5.0f));
            }
        }
    }

    // ===== 浮出菜单：更多选项（奇偶页） =====
    if (pdfPrintMore_) {
        RECT rc = pdfPrintRcMorePop_;
        RectF r = rct(rc);
        for (int i = 4; i >= 1; --i)
            FillRR(g, RectF(r.X - i, r.Y - i + SF(3.0f), r.Width + i * 2.0f, r.Height + i * 2.0f),
                   SF(2.0f), Color((BYTE)(10 + i * 9), 0, 0, 0));
        fillRect(rc, kWhite);
        strokeRect(rc, kBorder, 1.0f);
        static const wchar_t* kSub[3] = {Tr(L"所有页面"), Tr(L"仅奇数页"), Tr(L"仅偶数页")};
        for (int i = 0; i < 3; ++i) {
            RECT ir = pdfPrintRcMoreItem_[i];
            bool hot = pdfPrintHover_ == 15 + i;
            bool cur = pdfPrintSubset_ == i;
            if (hot) fillRect(ir, kHover);
            float d = SF(14.0f);
            float cx = (REAL)ir.left + SF(8.0f), cy = ((REAL)ir.top + (REAL)ir.bottom - d) * 0.5f;
            SolidBrush wb(kWhite);
            g.FillEllipse(&wb, cx, cy, d, d);
            Pen bp(kBorder, 1.0f);
            g.DrawEllipse(&bp, cx + 0.5f, cy + 0.5f, d - 1.0f, d - 1.0f);
            if (cur) {
                SolidBrush dot(kAccent);
                float id = d * 0.46f;
                g.FillEllipse(&dot, cx + (d - id) * 0.5f, cy + (d - id) * 0.5f, id, id);
            }
            Text(g, kSub[i], fBody_,
                 RectF(cx + d + SF(8.0f), (REAL)ir.top,
                       (REAL)(ir.right - ir.left) - d - SF(12.0f), (REAL)(ir.bottom - ir.top)),
                 kText, 0);
        }
    }
    g.Restore(outerGs);
}
