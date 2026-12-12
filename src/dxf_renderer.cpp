#include "dxf_renderer.h"

#include <windows.h>
#include <gdiplus.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace Gdiplus;

namespace {

struct Code {
    int code = 0;
    std::string value;
};

std::vector<Code> ParsePairs(const std::string& text) {
    std::vector<Code> out;
    size_t i = 0;
    while (i < text.size()) {
        size_t e = text.find('\n', i);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(i, e - i);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        i = e + 1;

        int code = atoi(line.c_str());
        // 值行
        size_t e2 = text.find('\n', i);
        if (e2 == std::string::npos) e2 = text.size();
        std::string val = text.substr(i, e2 - i);
        while (!val.empty() && (val.back() == '\r' || val.back() == ' ')) val.pop_back();
        i = e2 + 1;

        Code c;
        c.code = code;
        c.value = val;
        out.push_back(c);
    }
    return out;
}

Color AciColor(int idx) {
    switch (idx) {
        case 1: return Color(255, 255, 96, 96);
        case 2: return Color(255, 240, 220, 90);
        case 3: return Color(255, 110, 210, 110);
        case 4: return Color(255, 90, 210, 220);
        case 5: return Color(255, 100, 150, 240);
        case 6: return Color(255, 220, 120, 230);
        case 7: return Color(255, 235, 235, 235);
        case 8: return Color(255, 150, 150, 150);
        case 9: return Color(255, 190, 190, 190);
        case 250:
        case 251:
        case 252:
        case 253:
        case 254: return Color(255, 120, 120, 120);
        default: {
            // 其余按色相近似（仅常见 10-18 段做区分）
            static const Color extra[] = {
                Color(255, 230, 120, 60),  Color(255, 200, 160, 80),
                Color(255, 160, 200, 80),  Color(255, 90, 190, 90),
                Color(255, 80, 200, 160),  Color(255, 80, 170, 210),
            };
            return extra[(idx / 10) % 6];
        }
    }
}

struct Ent {
    std::string type;
    std::vector<Code> codes;
    double Num(int c, double def = 0.0) const {
        for (auto& x : codes)
            if (x.code == c) return atof(x.value.c_str());
        return def;
    }
    int Int(int c, int def = 0) const {
        for (auto& x : codes)
            if (x.code == c) return atoi(x.value.c_str());
        return def;
    }
    bool Has(int c) const {
        for (auto& x : codes)
            if (x.code == c) return true;
        return false;
    }
    std::string Str(int c, const char* def = "") const {
        for (auto& x : codes)
            if (x.code == c) return x.value;
        return def;
    }
    std::vector<std::pair<double, double>> Verts() const {
        std::vector<std::pair<double, double>> v;
        double x = 0;
        bool haveX = false;
        for (auto& c : codes) {
            if (c.code == 10) {
                x = atof(c.value.c_str());
                haveX = true;
            } else if (c.code == 20 && haveX) {
                v.push_back({x, atof(c.value.c_str())});
                haveX = false;
            }
        }
        return v;
    }
};

struct Bounds {
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    void Add(double x, double y) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    bool Valid() const { return x1 >= x0 && y1 >= y0; }
};

}  // namespace

bool DecodeDxfFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();

    std::vector<BYTE> raw;
    if (!ReadWholeFile(path, raw)) return false;
    if (raw.size() < 16) return false;

    std::string text((const char*)raw.data(), raw.size());
    std::vector<Code> pairs = ParsePairs(text);
    if (pairs.empty()) return false;

    // 找到 ENTITIES 段
    std::vector<Ent> ents;
    size_t i = 0;
    bool inEntities = false;
    while (i + 1 < pairs.size()) {
        if (pairs[i].code == 0 && pairs[i].value == "SECTION") {
            if (i + 1 < pairs.size() && pairs[i + 1].code == 2)
                inEntities = (pairs[i + 1].value == "ENTITIES");
            i += 2;
            continue;
        }
        if (pairs[i].code == 0 && pairs[i].value == "ENDSEC") {
            inEntities = false;
            ++i;
            continue;
        }
        if (inEntities && pairs[i].code == 0) {
            Ent e;
            e.type = pairs[i].value;
            ++i;
            while (i < pairs.size() && pairs[i].code != 0) {
                e.codes.push_back(pairs[i]);
                ++i;
            }
            ents.push_back(e);
            continue;
        }
        ++i;
    }
    if (ents.empty()) return false;

    // 累计包围盒（弧、圆按整圆近似）
    Bounds bb;
    for (auto& e : ents) {
        if (e.type == "LINE") {
            bb.Add(e.Num(10), e.Num(20));
            bb.Add(e.Num(11), e.Num(21));
        } else if (e.type == "CIRCLE" || e.type == "ARC") {
            double cx = e.Num(10), cy = e.Num(20), r = e.Num(40);
            bb.Add(cx - r, cy - r);
            bb.Add(cx + r, cy + r);
        } else if (e.type == "LWPOLYLINE" || e.type == "POLYLINE") {
            for (auto& v : e.Verts()) bb.Add(v.first, v.second);
        } else if (e.type == "ELLIPSE") {
            double cx = e.Num(10), cy = e.Num(20);
            double mx = e.Num(11), my = e.Num(21);
            double r = sqrt(mx * mx + my * my);
            bb.Add(cx - r, cy - r);
            bb.Add(cx + r, cy + r);
        } else if (e.type == "TEXT" || e.type == "MTEXT") {
            bb.Add(e.Num(10), e.Num(20));
        } else if (e.type == "VERTEX") {
            bb.Add(e.Num(10), e.Num(20));
        }
    }
    if (!bb.Valid()) return false;

    double spanX = std::max(bb.x1 - bb.x0, 1e-6);
    double spanY = std::max(bb.y1 - bb.y0, 1e-6);
    double margin = 0.06;
    int maxPx = maxDim > 0 ? maxDim : 1600;
    double scale = std::min((double)maxPx * (1 - 2 * margin) / spanX,
                            (double)maxPx * (1 - 2 * margin) / spanY);
    if (scale <= 0) scale = 1;
    int W = (int)std::max(64.0, ceil(spanX * scale / (1 - 2 * margin)));
    int H = (int)std::max(64.0, ceil(spanY * scale / (1 - 2 * margin)));
    if (W > 8000) W = 8000;
    if (H > 8000) H = 8000;

    Bitmap bmp(W, H, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return false;
    {
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.Clear(Color(255, 14, 18, 22));

        double cxWorld = (bb.x0 + bb.x1) / 2.0;
        double cyWorld = (bb.y0 + bb.y1) / 2.0;
        g.TranslateTransform((REAL)(W / 2.0), (REAL)(H / 2.0));
        g.ScaleTransform((REAL)scale, (REAL)-scale);  // DXF 的 Y 轴朝上
        g.TranslateTransform((REAL)(-cxWorld), (REAL)(-cyWorld));

        bool polyOpen = false;
        std::vector<PointF> polyPts;

        for (size_t k = 0; k < ents.size(); ++k) {
            Ent& e = ents[k];
            Color col = AciColor(7);
            if (e.Has(62)) {
                int aci = e.Int(62, 7);
                if (aci != 0) col = AciColor(aci);
            }
            Pen pen(col, (REAL)(1.4 / scale < 0.6 ? 0.6 : 1.4 / scale));
            pen.SetLineJoin(LineJoinRound);

            if (e.type == "LINE") {
                g.DrawLine(&pen, (REAL)e.Num(10), (REAL)e.Num(20), (REAL)e.Num(11), (REAL)e.Num(21));
            } else if (e.type == "CIRCLE") {
                double c1 = e.Num(10), c2 = e.Num(20), r = e.Num(40);
                g.DrawEllipse(&pen, (REAL)(c1 - r), (REAL)(c2 - r), (REAL)(r * 2), (REAL)(r * 2));
            } else if (e.type == "ARC") {
                double c1 = e.Num(10), c2 = e.Num(20), r = e.Num(40);
                double a1 = e.Num(50), a2 = e.Num(51);
                double sweep = a2 - a1;
                while (sweep <= 0) sweep += 360.0;
                GraphicsPath pth;
                pth.AddArc((REAL)(c1 - r), (REAL)(c2 - r), (REAL)(r * 2), (REAL)(r * 2), (REAL)a1,
                           (REAL)sweep);
                g.DrawPath(&pen, &pth);
            } else if (e.type == "LWPOLYLINE") {
                auto v = e.Verts();
                if (v.size() >= 2) {
                    std::vector<PointF> pts;
                    for (auto& t : v) pts.push_back(PointF((REAL)t.first, (REAL)t.second));
                    if (e.Int(70) & 1)
                        g.DrawPolygon(&pen, pts.data(), (INT)pts.size());
                    else
                        g.DrawLines(&pen, pts.data(), (INT)pts.size());
                }
            } else if (e.type == "POLYLINE") {
                bool closed = (e.Int(70) & 1) != 0;
                polyPts.clear();
                size_t j = k + 1;
                while (j < ents.size() && ents[j].type == "VERTEX") {
                    polyPts.push_back(PointF((REAL)ents[j].Num(10), (REAL)ents[j].Num(20)));
                    ++j;
                }
                if (polyPts.size() >= 2) {
                    if (closed)
                        g.DrawPolygon(&pen, polyPts.data(), (INT)polyPts.size());
                    else
                        g.DrawLines(&pen, polyPts.data(), (INT)polyPts.size());
                }
                while (j < ents.size() && (ents[j].type == "VERTEX" || ents[j].type == "SEQEND")) ++j;
                k = j > 0 ? j - 1 : k;
            } else if (e.type == "ELLIPSE") {
                double c1 = e.Num(10), c2 = e.Num(20);
                double mx = e.Num(11), my = e.Num(21);
                double ratio = e.Num(40, 1.0);
                double major = sqrt(mx * mx + my * my);
                double minor = major * ratio;
                double ang = atan2(my, mx) * 180.0 / 3.14159265358979;
                GraphicsPath pth;
                pth.AddEllipse((REAL)(-major), (REAL)(-minor), (REAL)(major * 2), (REAL)(minor * 2));
                Matrix mtx;
                mtx.Rotate((REAL)ang);
                mtx.Translate((REAL)c1, (REAL)c2, MatrixOrderAppend);
                pth.Transform(&mtx);
                g.DrawPath(&pen, &pth);
            } else if (e.type == "TEXT" || e.type == "MTEXT") {
                std::string s = e.Str(1);
                if (!s.empty()) {
                    double hgt = e.Num(40, 12.0);
                    if (hgt <= 0) hgt = 12.0;
                    int wlen = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
                    std::wstring wt((size_t)wlen, L' ');
                    MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &wt[0], wlen);
                    Font font(L"Segoe UI", (REAL)hgt, FontStyleRegular, UnitPixel);
                    SolidBrush br(col);
                    // 全局 Y 轴被翻转，文字再翻一次才能正着读
                    GraphicsState gsText = g.Save();
                    g.TranslateTransform((REAL)e.Num(10), (REAL)e.Num(20));
                    g.ScaleTransform(1.0f, -1.0f);
                    g.DrawString(wt.c_str(), -1, &font, PointF(0.0f, (REAL)(-hgt * 0.8f)), &br);
                    g.Restore(gsText);
                }
            }
        }
    }

    out.w = W;
    out.h = H;
    out.stride = W * 4;
    out.bits.assign((size_t)out.stride * H, 0);

    Rect lock(0, 0, W, H);
    BitmapData bd;
    bool ok = false;
    if (bmp.LockBits(&lock, ImageLockModeRead, PixelFormat32bppPARGB, &bd) == Ok) {
        for (int y = 0; y < H; ++y) {
            const BYTE* src = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
            memcpy(out.bits.data() + (size_t)y * out.stride, src, (size_t)W * 4);
        }
        bmp.UnlockBits(&bd);
        ok = true;
    }
    return ok;
}
