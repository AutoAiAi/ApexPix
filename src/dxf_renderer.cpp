#include "dxf_renderer.h"
#include "dwg_plugin.h"

#include <windows.h>
#include <gdiplus.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <array>
#include <memory>
#include <unordered_set>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace Gdiplus;

namespace {

const double kPi = 3.14159265358979323846;

struct Code {
    int code = 0;
    std::string value;
};

struct Ent {
    std::string type;
    std::vector<Code> codes;
    // DWG XCLIP：块引用自身的裁剪边界（块定义坐标系，逆时针/任意多边形）
    bool hasClip = false;
    std::vector<std::pair<double, double>> clipPoly;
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

struct PolyV {
    double x = 0, y = 0, bulge = 0;
};

struct Block {
    double bx = 0, by = 0;
    std::vector<Ent> ents;
    // 块定义坐标系下的包围盒（用于视口裁剪：不在视野内的块引用直接跳过）
    bool hasBnd = false;
    double bndX0 = 0, bndY0 = 0, bndX1 = 0, bndY1 = 0;
};

struct Mat {
    double a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;  // x'=a*x+c*y+tx, y'=b*x+d*y+ty
};

Mat Mul(const Mat& A, const Mat& B) {
    // 先应用 B，再应用 A
    Mat R;
    R.a = A.a * B.a + A.c * B.b;
    R.b = A.b * B.a + A.d * B.b;
    R.c = A.a * B.c + A.c * B.d;
    R.d = A.b * B.c + A.d * B.d;
    R.tx = A.a * B.tx + A.c * B.ty + A.tx;
    R.ty = A.b * B.tx + A.d * B.ty + A.ty;
    return R;
}

std::pair<double, double> Apply(const Mat& m, double x, double y) {
    return {m.a * x + m.c * y + m.tx, m.b * x + m.d * y + m.ty};
}

double MatScale(const Mat& m) {
    double sx = sqrt(m.a * m.a + m.b * m.b);
    double sy = sqrt(m.c * m.c + m.d * m.d);
    double s = std::max(sx, sy);
    return s > 1e-9 ? s : 1.0;
}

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
        size_t e2 = text.find('\n', i);
        if (e2 == std::string::npos) e2 = text.size();
        std::string val = text.substr(i, e2 - i);
        while (!val.empty() && (val.back() == '\r')) val.pop_back();
        i = e2 + 1;
        Code c;
        c.code = code;
        c.value = val;
        out.push_back(c);
    }
    return out;
}

std::vector<Ent> SplitEntities(const std::vector<Code>& seg) {
    std::vector<Ent> ents;
    size_t i = 0;
    while (i < seg.size()) {
        if (seg[i].code != 0) {
            ++i;
            continue;
        }
        Ent e;
        e.type = seg[i].value;
        ++i;
        while (i < seg.size() && seg[i].code != 0) {
            e.codes.push_back(seg[i]);
            ++i;
        }
        ents.push_back(std::move(e));
    }
    return ents;
}

std::vector<Ent> SectionPairs(const std::vector<Code>& pairs, const char* name) {
    std::vector<Code> seg;
    bool in = false;
    for (size_t i = 0; i + 1 < pairs.size(); ++i) {
        if (pairs[i].code == 0 && pairs[i].value == "SECTION" && pairs[i + 1].code == 2) {
            in = (pairs[i + 1].value == name);
            i += 1;
            continue;
        }
        if (pairs[i].code == 0 && pairs[i].value == "ENDSEC") {
            if (in) break;
            in = false;
            continue;
        }
        if (in) seg.push_back(pairs[i]);
    }
    return SplitEntities(seg);
}

std::map<std::string, Block> ParseBlocks(const std::vector<Code>& pairs) {
    std::map<std::string, Block> blocks;
    std::vector<Ent> all = SectionPairs(pairs, "BLOCKS");
    size_t i = 0;
    while (i < all.size()) {
        if (all[i].type != "BLOCK") {
            ++i;
            continue;
        }
        Block b;
        b.bx = all[i].Num(10, 0.0);
        b.by = all[i].Num(20, 0.0);
        std::string name = all[i].Str(2);
        ++i;
        while (i < all.size() && all[i].type != "ENDBLK") {
            b.ents.push_back(all[i]);
            ++i;
        }
        if (i < all.size() && all[i].type == "ENDBLK") ++i;
        if (!name.empty()) blocks[name] = std::move(b);
    }
    return blocks;
}

Color AciColor(int idx) {
    switch (idx) {
        case 1: return Color(255, 255, 80, 80);
        case 2: return Color(255, 250, 235, 70);
        case 3: return Color(255, 80, 230, 110);
        case 4: return Color(255, 80, 225, 235);
        case 5: return Color(255, 100, 150, 245);
        case 6: return Color(255, 225, 110, 235);
        case 7: return Color(255, 240, 240, 240);
        case 8: return Color(255, 130, 130, 130);
        case 9: return Color(255, 185, 185, 185);
        case 250: return Color(255, 70, 70, 70);
        case 251: return Color(255, 100, 100, 100);
        case 252: return Color(255, 135, 135, 135);
        case 253: return Color(255, 170, 170, 170);
        case 254: return Color(255, 205, 205, 205);
        case 255: return Color(255, 235, 235, 235);
        default: {
            static const Color extra[] = {
                Color(255, 240, 120, 60),  Color(255, 210, 170, 80),
                Color(255, 160, 210, 80),  Color(255, 80, 200, 90),
                Color(255, 80, 205, 170),  Color(255, 80, 175, 220),
            };
            return extra[(idx / 10) % 6];
        }
    }
}

std::string LowerAscii(const std::string& s) {
    std::string r = s;
    for (auto& c : r)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return r;
}

struct LayerDef {
    Color col = Color(255, 240, 240, 240);
    bool off = false;
};

std::map<std::string, LayerDef> ParseLayers(const std::vector<Code>& pairs) {
    std::map<std::string, LayerDef> out;
    std::vector<Ent> all = SectionPairs(pairs, "TABLES");
    for (auto& e : all) {
        if (e.type != "LAYER") continue;
        std::string name = e.Str(2);
        if (name.empty()) continue;
        LayerDef d;
        int aci = e.Int(62, 7);
        if (e.Has(420)) {
            unsigned long tc = strtoul(e.Str(420).c_str(), nullptr, 10);
            d.col = Color(255, (int)((tc >> 16) & 255), (int)((tc >> 8) & 255), (int)(tc & 255));
        } else {
            if (aci < 0) {
                d.off = true;
                aci = -aci;
            }
            d.col = AciColor(aci);
        }
        out[LowerAscii(name)] = d;
    }
    return out;
}

bool ResolveColor(const Ent& e, Color inherited, const std::map<std::string, LayerDef>& layers, Color& out) {
    if (e.Has(420)) {
        unsigned long tc = strtoul(e.Str(420).c_str(), nullptr, 10);
        out = Color(255, (int)((tc >> 16) & 255), (int)((tc >> 8) & 255), (int)(tc & 255));
        return true;
    }
    int aci = 256;
    if (e.Has(62)) aci = e.Int(62, 256);
    if (aci == 0) {  // BYBLOCK
        out = inherited;
        return out.GetA() != 0;
    }
    if (aci == 256) {  // BYLAYER
        auto it = layers.find(LowerAscii(e.Str(8, "0")));
        if (it == layers.end()) {
            out = AciColor(7);
            return true;
        }
        if (it->second.off) return false;
        out = it->second.col;
        return true;
    }
    if (aci < 0) return false;  // 图层/图元关闭
    out = AciColor(aci);
    return true;
}

std::vector<PolyV> PolyVertices(const Ent& e) {
    std::vector<PolyV> v;
    for (auto& c : e.codes) {
        if (c.code == 10) {
            PolyV pv;
            pv.x = atof(c.value.c_str());
            v.push_back(pv);
        } else if (c.code == 20 && !v.empty()) {
            v.back().y = atof(c.value.c_str());
        } else if (c.code == 42 && !v.empty()) {
            v.back().bulge = atof(c.value.c_str());
        }
    }
    return v;
}

using Pt = std::pair<double, double>;

void AppendArc(std::vector<Pt>& out, double x1, double y1, double x2, double y2, double bulge) {
    if (std::fabs(bulge) < 1e-9) {
        out.push_back({x2, y2});
        return;
    }
    double theta = 4.0 * atan(bulge);
    double dx = x2 - x1, dy = y2 - y1;
    double chord = sqrt(dx * dx + dy * dy);
    if (chord < 1e-12) {
        out.push_back({x2, y2});
        return;
    }
    double tt = tan(theta / 2.0);
    double d = (std::fabs(tt) < 1e-12) ? 0.0 : chord / (2.0 * tt);
    double mx = (x1 + x2) / 2.0, my = (y1 + y2) / 2.0;
    double cx = mx - d * dy / chord;
    double cy = my + d * dx / chord;
    double r = sqrt((x1 - cx) * (x1 - cx) + (y1 - cy) * (y1 - cy));
    double a0 = atan2(y1 - cy, x1 - cx);
    int n = (int)ceil(std::fabs(theta) / (kPi / 24.0));
    if (n < 2) n = 2;
    if (n > 64) n = 64;
    for (int i = 1; i < n; ++i) {
        double a = a0 + theta * i / n;
        out.push_back({cx + r * cos(a), cy + r * sin(a)});
    }
    out.push_back({x2, y2});
}

std::vector<Pt> FlattenPoly(const std::vector<PolyV>& v, bool closed, std::vector<Pt>* fillOut) {
    std::vector<Pt> pts;
    if (v.empty()) return pts;
    pts.push_back({v[0].x, v[0].y});
    size_t segs = closed ? v.size() : (v.size() > 0 ? v.size() - 1 : 0);
    for (size_t i = 0; i < segs; ++i) {
        size_t j = (i + 1) % v.size();
        AppendArc(pts, v[i].x, v[i].y, v[j].x, v[j].y, v[i].bulge);
    }
    if (fillOut) {
        *fillOut = pts;
        if (closed && fillOut->size() > 1) fillOut->pop_back();  // 闭合多边形不重复首点
    }
    return pts;
}

// 从 VERTEX 序列拼出 POLYLINE 顶点（含凸度）
std::vector<PolyV> CollectPolylineVerts(const std::vector<Ent>& ents, size_t start, size_t* endIdx) {
    std::vector<PolyV> v;
    size_t j = start;
    while (j < ents.size() && ents[j].type == "VERTEX") {
        PolyV pv;
        double x = 0;
        bool haveX = false;
        for (auto& c : ents[j].codes) {
            if (c.code == 10) { x = atof(c.value.c_str()); haveX = true; }
            else if (c.code == 20 && haveX) { pv.x = x; pv.y = atof(c.value.c_str()); haveX = false; }
            else if (c.code == 42) pv.bulge = atof(c.value.c_str());
        }
        v.push_back(pv);
        ++j;
    }
    if (j < ents.size() && ents[j].type == "SEQEND") ++j;
    if (endIdx) *endIdx = j;
    return v;
}

std::vector<Pt> FlattenSpline(const Ent& e) {
    std::vector<Pt> ctrl;
    for (auto& c : e.codes) {
        if (c.code == 10) ctrl.push_back({atof(c.value.c_str()), 0.0});
        else if (c.code == 20 && !ctrl.empty()) ctrl.back().second = atof(c.value.c_str());
    }
    std::vector<Pt> out;
    if (ctrl.size() < 2) return ctrl;
    int deg = e.Int(71, 3);
    if (deg < 1) deg = 1;
    std::vector<double> knots;
    for (auto& c : e.codes)
        if (c.code == 40) knots.push_back(atof(c.value.c_str()));
    if ((int)ctrl.size() <= deg || (int)knots.size() != (int)ctrl.size() + deg + 1) {
        return ctrl;  // 数据不完整时退回控制多边形
    }
    int n = (int)ctrl.size();
    auto deBoor = [&](int span, double u) {
        std::vector<Pt> d(deg + 1);
        for (int j = 0; j <= deg; ++j) d[j] = ctrl[j + span - deg];
        for (int r = 1; r <= deg; ++r) {
            for (int j = deg; j >= r; --j) {
                double den = knots[j + 1 + span - r] - knots[j + span - deg];
                double alpha = std::fabs(den) < 1e-15 ? 0.0 : (u - knots[j + span - deg]) / den;
                d[j].first = d[j - 1].first * (1.0 - alpha) + d[j].first * alpha;
                d[j].second = d[j - 1].second * (1.0 - alpha) + d[j].second * alpha;
            }
        }
        return d[deg];
    };
    double u0 = knots[deg], u1 = knots[n];
    if (u1 <= u0) return ctrl;
    for (int span = deg; span < n; ++span) {
        double a = knots[span], b = knots[span + 1];
        if (b <= a + 1e-15) continue;
        int steps = 12;
        for (int k = 0; k <= steps; ++k) {
            if (span > deg && k == 0) continue;
            double u = a + (b - a) * k / steps;
            if (u > u1) u = u1;
            Pt p = deBoor(span, u);
            if (!out.empty() && std::fabs(out.back().first - p.first) < 1e-9 &&
                std::fabs(out.back().second - p.second) < 1e-9)
                continue;
            out.push_back(p);
        }
    }
    if (out.empty()) return ctrl;
    return out;
}

std::wstring DecodeDxfText(const std::string& s) {
    std::wstring out;
    size_t i = 0;
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    while (i < s.size()) {
        if (i + 7 <= s.size() && s[i] == '\\' && (s[i + 1] == 'U' || s[i + 1] == 'u') && s[i + 2] == '+') {
            int v[4];
            bool ok = true;
            for (int k = 0; k < 4; ++k) {
                v[k] = hexVal(s[i + 3 + k]);
                if (v[k] < 0) ok = false;
            }
            if (ok) {
                wchar_t ch = (wchar_t)((v[0] << 12) | (v[1] << 8) | (v[2] << 4) | v[3]);
                out.push_back(ch);
                i += 7;
                continue;
            }
        }
        // 其余片段按 UTF-8 优先，失败再按系统 ANSI
        size_t j = i;
        while (j < s.size() && !(j + 7 <= s.size() && s[j] == '\\' &&
                                 (s[j + 1] == 'U' || s[j + 1] == 'u') && s[j + 2] == '+'))
            ++j;
        std::string chunk = s.substr(i, j - i);
        int wl = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, chunk.c_str(), (int)chunk.size(), nullptr, 0);
        UINT cp = CP_UTF8;
        if (wl <= 0) {
            cp = CP_ACP;
            wl = MultiByteToWideChar(cp, 0, chunk.c_str(), (int)chunk.size(), nullptr, 0);
        }
        if (wl > 0) {
            std::wstring wt((size_t)wl, L' ');
            MultiByteToWideChar(cp, 0, chunk.c_str(), (int)chunk.size(), &wt[0], wl);
            out += wt;
        }
        i = j;
    }
    return out;
}

std::wstring MTextPlain(const std::string& raw) {
    std::wstring w = DecodeDxfText(raw);
    std::wstring out;
    for (size_t i = 0; i < w.size(); ++i) {
        wchar_t c = w[i];
        if (c == L'{' || c == L'}') continue;
        if (c == L'\\' && i + 1 < w.size()) {
            wchar_t n = w[i + 1];
            if (n == L'P') { out.push_back(L'\n'); i++; continue; }
            if (n == L'p') {
                // 小写 \p...; 是段落/制表位等格式控制码（如 \pt550;），不是换行
                size_t j = i + 2;
                while (j < w.size() && w[j] != L';') ++j;
                if (j < w.size()) { i = j; continue; }
            }
            if (n == L'~') { out.push_back(L' '); i++; continue; }
            if (n == L'\\' || n == L'{' || n == L'}') { out.push_back(n); i++; continue; }
            // 跳过 \f...; \H...; \C...; 等格式控制码
            size_t j = i + 2;
            while (j < w.size() && w[j] != L';' && w[j] != L' ') ++j;
            if (j < w.size() && w[j] == L';') { i = j; continue; }
            i++; continue;
        }
        out.push_back(c);
    }
    // 压掉多余空行
    std::wstring res;
    for (wchar_t c : out) {
        if (c == L'\n' && (res.empty() || res.back() == L'\n')) continue;
        res.push_back(c);
    }
    return res;
}

struct EBox {
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    void Add(double x, double y) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    bool Valid() const { return x1 >= x0 && y1 >= y0; }
};

struct Bounds {
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    void Add(double x, double y) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    void AddBox(const EBox& b) {
        if (!b.Valid()) return;
        Add(b.x0, b.y0);
        Add(b.x1, b.y1);
    }
    bool Valid() const { return x1 >= x0 && y1 >= y0; }
    std::vector<EBox> boxes;
};

double Quantile(std::vector<double>& v, double q) {
    if (v.empty()) return 0;
    size_t i = (size_t)std::min((double)(v.size() - 1), std::max(0.0, q * (v.size() - 1)));
    return v[i];
}

// 稳健包围盒：CAD 文件里常有离群标注、损坏的椭圆/三维块（坐标几百万甚至上千万），
// 直接取所有图元极值会把正常图纸缩成一个小点。先用图元中心的四分位范围找主体，
// 再只保留中心落在主体内、尺寸不夸张的图元；找不到时退回全量包围盒。
Bounds RobustBounds(const std::vector<EBox>& boxes) {
    Bounds all;
    for (auto& b : boxes) all.AddBox(b);
    if (boxes.size() < 20 || !all.Valid()) return all;

    std::vector<double> xs, ys;
    xs.reserve(boxes.size());
    ys.reserve(boxes.size());
    for (auto& b : boxes) {
        xs.push_back(std::max(-1e9, std::min(1e9, (b.x0 + b.x1) / 2.0)));
        ys.push_back(std::max(-1e9, std::min(1e9, (b.y0 + b.y1) / 2.0)));
    }
    std::sort(xs.begin(), xs.end());
    std::sort(ys.begin(), ys.end());
    // 5%–95% 分位确定主体区域，避免少数离群标注/坏块把范围拉大
    double p5x = Quantile(xs, 0.05), p95x = Quantile(xs, 0.95);
    double p5y = Quantile(ys, 0.05), p95y = Quantile(ys, 0.95);
    double coreW = p95x - p5x, coreH = p95y - p5y;
    if (coreW <= 0) coreW = std::max(all.x1 - all.x0, 1.0);
    if (coreH <= 0) coreH = std::max(all.y1 - all.y0, 1.0);
    double loX = p5x - 0.15 * coreW, hiX = p95x + 0.15 * coreW;
    double loY = p5y - 0.15 * coreH, hiY = p95y + 0.15 * coreH;

    Bounds out;
    size_t kept = 0;
    for (auto& b : boxes) {
        double cx = (b.x0 + b.x1) / 2.0, cy = (b.y0 + b.y1) / 2.0;
        if (!(cx >= loX && cx <= hiX && cy >= loY && cy <= hiY)) continue;
        if (b.x1 - b.x0 > coreW * 2.0 || b.y1 - b.y0 > coreH * 2.0) continue;
        if (!std::isfinite(b.x0) || !std::isfinite(b.y0) || !std::isfinite(b.x1) || !std::isfinite(b.y1)) continue;
        out.AddBox(b);
        ++kept;
    }
    if (!out.Valid() || kept * 2 < boxes.size()) return all;
    return out;
}

// 完整包围盒：在主体区域基础上向外放宽 60%，把所有正常图元（外框、尺寸线、
// 边缘标注）都纳入；只剔除跨度远超主体（>3 倍）或远离主体的损坏/离群图元。
Bounds CompleteBounds(const std::vector<EBox>& boxes) {
    Bounds all;
    for (auto& b : boxes) {
        if (!std::isfinite(b.x0) || !std::isfinite(b.y0) || !std::isfinite(b.x1) || !std::isfinite(b.y1))
            continue;
        if (std::fabs(b.x0) > 1e9 || std::fabs(b.x1) > 1e9 || std::fabs(b.y0) > 1e9 ||
            std::fabs(b.y1) > 1e9)
            continue;
        all.AddBox(b);
    }
    if (!all.Valid() || boxes.size() < 20) return all;

    std::vector<double> xs, ys;
    xs.reserve(boxes.size());
    ys.reserve(boxes.size());
    for (auto& b : boxes) {
        if (!std::isfinite(b.x0) || !std::isfinite(b.y0) || !std::isfinite(b.x1) || !std::isfinite(b.y1))
            continue;
        xs.push_back((b.x0 + b.x1) / 2.0);
        ys.push_back((b.y0 + b.y1) / 2.0);
    }
    if (xs.size() < 20) return all;
    std::sort(xs.begin(), xs.end());
    std::sort(ys.begin(), ys.end());
    // 1%–99% 分位确定主体区域：分位太窄（如 5%–95%）时，图里数量很少的附图/边角小图
    // （一整张图纸可能只占不到 5% 的图元数）会被误当离群点裁掉，表现为下半部分/边角被切断；
    // 这里用 1%–99% + 外扩继续剔除真正极远的损坏/离群图元。
    double p1x = Quantile(xs, 0.01), p99x = Quantile(xs, 0.99);
    double p1y = Quantile(ys, 0.01), p99y = Quantile(ys, 0.99);
    double coreW = p99x - p1x, coreH = p99y - p1y;
    if (coreW <= 0) coreW = std::max(all.x1 - all.x0, 1.0);
    if (coreH <= 0) coreH = std::max(all.y1 - all.y0, 1.0);
    double loX = p1x - 0.6 * coreW, hiX = p99x + 0.6 * coreW;
    double loY = p1y - 0.6 * coreH, hiY = p99y + 0.6 * coreH;

    Bounds out;
    size_t kept = 0;
    for (auto& b : boxes) {
        if (!std::isfinite(b.x0) || !std::isfinite(b.y0) || !std::isfinite(b.x1) || !std::isfinite(b.y1))
            continue;
        double cx = (b.x0 + b.x1) / 2.0, cy = (b.y0 + b.y1) / 2.0;
        if (!(cx >= loX && cx <= hiX && cy >= loY && cy <= hiY)) continue;
        if (b.x1 - b.x0 > coreW * 3.0 || b.y1 - b.y0 > coreH * 3.0) continue;
        out.AddBox(b);
        ++kept;
    }
    if (!out.Valid() || kept * 3 < boxes.size()) return all;
    return out;
}

Mat InsertMatrix(const Ent& ins, const Block& b, double offX, double offY) {
    double sx = ins.Num(41, 1.0);
    double sy = ins.Num(42, 1.0);
    if (std::fabs(sx) < 1e-12) sx = 1.0;
    if (std::fabs(sy) < 1e-12) sy = 1.0;
    double rot = ins.Num(50, 0.0) * kPi / 180.0;
    double cr = cos(rot), sr = sin(rot);
    // T(ins) * R(rot) * T(off) * S(sx,sy) * T(-base)
    Mat m;
    m.a = cr * sx;
    m.b = sr * sx;
    m.c = -sr * sy;
    m.d = cr * sy;
    double ox = offX * sx, oy = offY * sy;
    double wx = ins.Num(10) + cr * ox - sr * oy;
    double wy = ins.Num(20) + sr * ox + cr * oy;
    m.tx = wx - (m.a * b.bx + m.c * b.by);
    m.ty = wy - (m.b * b.bx + m.d * b.by);
    return m;
}

void AccBounds(const std::vector<Ent>& ents, const std::map<std::string, Block>& blocks,
               const Mat& m, Bounds& bb, int depth,
               const std::map<std::string, LayerDef>* layers = nullptr) {
    if (depth > 16) return;
    double ms = MatScale(m);
    for (size_t k = 0; k < ents.size(); ++k) {
        const Ent& e = ents[k];
        const std::string& t = e.type;
        if (e.Int(60, 0) == 1) continue;  // 不可见图元不参与包围盒
        if (layers && !e.Str(8).empty()) {
            auto li = layers->find(LowerAscii(e.Str(8, "0")));
            if (li != layers->end() && li->second.off) continue;  // 关闭/冻结图层不参与包围盒
        }
        EBox lb;
        auto addPt = [&](double x, double y) {
            auto p = Apply(m, x, y);
            lb.Add(p.first, p.second);
        };
        if (t == "LINE") {
            addPt(e.Num(10), e.Num(20));
            addPt(e.Num(11), e.Num(21));
        } else if (t == "CIRCLE") {
            auto c = Apply(m, e.Num(10), e.Num(20));
            double r = e.Num(40) * ms;
            lb.Add(c.first - r, c.second - r);
            lb.Add(c.first + r, c.second + r);
        } else if (t == "ARC") {
            // 大半径小角度圆弧：只能按真实角度采样，不能按 center±radius 画框
            double cx = e.Num(10), cy = e.Num(20), r = e.Num(40);
            if (r <= 0 || !std::isfinite(r)) continue;
            double a0 = e.Num(50, 0.0), a1 = e.Num(51, 360.0);
            double sweep = a1 - a0;
            while (sweep <= 0) sweep += 360.0;
            if (sweep > 360.0) sweep = 360.0;
            int n = std::max(4, std::min(180, (int)ceil(sweep / 5.0)));
            for (int i = 0; i <= n; ++i) {
                double a = (a0 + sweep * i / n) * kPi / 180.0;
                addPt(cx + r * cos(a), cy + r * sin(a));
            }
        } else if (t == "ELLIPSE") {
            // 椭圆形小弧同样按参数采样，避免 center±major 把包围盒撑到几百万
            double cx = e.Num(10), cy = e.Num(20);
            double mx = e.Num(11), my = e.Num(21);
            double ratio = e.Num(40, 1.0);
            double major = sqrt(mx * mx + my * my);
            if (!(major > 1e-9) || !std::isfinite(major)) continue;
            double minor = major * ratio;
            double ang = atan2(my, mx);
            double p0 = e.Num(41, 0.0), p1 = e.Num(42, 2.0 * kPi);
            double sweep = p1 - p0;
            if (sweep <= 0) sweep += 2.0 * kPi;
            if (sweep > 2.0 * kPi) sweep = 2.0 * kPi;
            int n = std::max(4, std::min(180, (int)ceil(sweep / (kPi / 36.0))));
            for (int i = 0; i <= n; ++i) {
                double a = p0 + sweep * i / n;
                double lx = major * cos(a), ly = minor * sin(a);
                addPt(cx + lx * cos(ang) - ly * sin(ang), cy + lx * sin(ang) + ly * cos(ang));
            }
        } else if (t == "LWPOLYLINE") {
            auto v = PolyVertices(e);
            auto pts = FlattenPoly(v, (e.Int(70) & 1) != 0, nullptr);
            for (auto& p : pts) addPt(p.first, p.second);
        } else if (t == "POLYLINE") {
            size_t next = k + 1;
            auto v = CollectPolylineVerts(ents, k + 1, &next);
            for (auto& pv : v) addPt(pv.x, pv.y);
            k = next > 0 ? next - 1 : k;
        } else if (t == "SPLINE") {
            for (auto& p : FlattenSpline(e)) addPt(p.first, p.second);
        } else if (t == "TEXT" || t == "MTEXT" || t == "ATTRIB") {
            bool hasText = !e.Str(1).empty();
            if (!hasText)
                for (auto& c : e.codes)
                    if (c.code == 3 && !c.value.empty()) hasText = true;
            if (!hasText) continue;
            double tx = e.Num(10), ty = e.Num(20);
            addPt(tx, ty);
            // 文本实际宽度/高度也纳入包围盒，避免最右侧文字被裁掉
            double th = e.Num(40, 12.0);
            if (th <= 0) th = 12.0;
            std::wstring wt = t == "MTEXT" ? MTextPlain(e.Str(1)) : DecodeDxfText(e.Str(1));
            double tw = std::max(1.0, (double)wt.size()) * th * 0.75;
            addPt(tx + tw, ty + th);
            addPt(tx, ty - th * 0.35);
        } else if (t == "HATCH") {
            // 图案填充：边界顶点参与包围盒
            for (auto& c : e.codes) {
                // 顶点 10/20 成对，直接按 Add 逐点处理（粗略取所有坐标点）
            }
            bool haveX = false;
            double hx = 0, hy = 0;
            for (auto& c : e.codes) {
                if (c.code == 10) { hx = atof(c.value.c_str()); haveX = true; }
                else if (c.code == 20 && haveX) { hy = atof(c.value.c_str()); addPt(hx, hy); haveX = false; }
            }
        } else if (t == "LEADER") {
            bool haveX = false;
            double lx = 0;
            for (auto& c : e.codes) {
                if (c.code == 10) { lx = atof(c.value.c_str()); haveX = true; }
                else if (c.code == 20 && haveX) { addPt(lx, atof(c.value.c_str())); haveX = false; }
            }
        } else if (t == "SOLID" || t == "TRACE" || t == "3DFACE") {
            addPt(e.Num(10), e.Num(20));
            addPt(e.Num(11), e.Num(21));
            addPt(e.Num(12), e.Num(22));
            addPt(e.Num(13), e.Num(23));
        } else if (t == "INSERT") {
            auto it = blocks.find(e.Str(2));
            if (it != blocks.end()) {
                int cols = std::max(1, std::min(64, e.Int(70, 1)));
                int rows = std::max(1, std::min(64, e.Int(71, 1)));
                double cs = e.Num(44), rs = e.Num(45);
                for (int r = 0; r < rows; ++r)
                    for (int c = 0; c < cols; ++c) {
                        Mat m2 = Mul(m, InsertMatrix(e, it->second, c * cs, r * rs));
                        AccBounds(it->second.ents, blocks, m2, bb, depth + 1, layers);
                    }
            }
        } else if (t == "DIMENSION") {
            std::string bn = e.Str(2);
            auto it = blocks.find(bn);
            if (it != blocks.end()) AccBounds(it->second.ents, blocks, m, bb, depth + 1, layers);
        }
        if (lb.Valid()) bb.boxes.push_back(lb);
    }
}

struct DrawCtx {
    Graphics* g = nullptr;
    double baseScale = 1.0;
    const std::map<std::string, Block>* blocks = nullptr;
    const std::map<std::string, LayerDef>* layers = nullptr;
    double maxRadius = 1e30;
    long long count = 0;
    static const long long kMaxCount = 400000;
    bool hasClip = false;
    double clipX0 = 0, clipY0 = 0, clipX1 = 0, clipY1 = 0;
    // 高倍视口渲染时的世界坐标裁剪框（当前 DrawEntities 坐标系），只画框内图元
    bool hasCull = false;
    double cullX0 = 0, cullY0 = 0, cullX1 = 0, cullY1 = 0;
    // 后台重绘已被新缩放/平移取代时置位，长循环定期检查并尽早退出
    const std::atomic<bool>* cancel = nullptr;
    bool cancelled = false;
    unsigned int cancelTick = 0;
    // 打印/预览模式：白纸配色、黑白、线宽缩放、隐藏图层
    bool printMode = false;
    bool printMono = false;
    bool printUseLw = false;
    float printLwScale = 1.0f;
    float printBasePx = 1.35f;
    const std::set<std::string>* hiddenLayers = nullptr;
};

Color PrintAdjustedColor(const Color& c, bool mono) {
    if (mono) return Color(255, 24, 24, 24);
    int r = c.GetR(), g = c.GetG(), b = c.GetB();
    int mx = std::max(r, std::max(g, b));
    int mn = std::min(r, std::min(g, b));
    // 白/近白（ACI 7）在白纸上映射为黑色；其余浅灰按灰阶压暗
    if (mn >= 190) return Color(255, 20, 20, 20);
    if (mx - mn < 26) {
        int v = std::max(20, std::min(190, (int)(mn * 0.62)));
        return Color(255, v, v, v);
    }
    // 黑底用的高亮彩色压暗，白纸上清晰可见且保持色相
    if (mx > 185) {
        double f = 185.0 / mx;
        r = (int)(r * f);
        g = (int)(g * f);
        b = (int)(b * f);
    }
    return Color(255, r, g, b);
}

bool SegTouchesBox(double x1, double y1, double x2, double y2, double x0, double y0, double x1b,
                   double y1b) {
    if (std::max(x1, x2) < x0 || std::min(x1, x2) > x1b || std::max(y1, y2) < y0 ||
        std::min(y1, y2) > y1b)
        return false;
    // 端点之一在盒内直接保留；否则用线段与矩形边求交
    auto inside = [&](double x, double y) { return x >= x0 && x <= x1b && y >= y0 && y <= y1b; };
    if (inside(x1, y1) || inside(x2, y2)) return true;
    double dx = x2 - x1, dy = y2 - y1;
    auto hitV = [&](double x) {
        if (std::fabs(dx) < 1e-12) return false;
        double t = (x - x1) / dx;
        if (t < 0 || t > 1) return false;
        double y = y1 + t * dy;
        return y >= y0 && y <= y1b;
    };
    auto hitH = [&](double y) {
        if (std::fabs(dy) < 1e-12) return false;
        double t = (y - y1) / dy;
        if (t < 0 || t > 1) return false;
        double x = x1 + t * dx;
        return x >= x0 && x <= x1b;
    };
    return hitV(x0) || hitV(x1b) || hitH(y0) || hitH(y1b);
}

void DrawPoints(Graphics& g, const std::vector<Pt>& pts, bool closed, const Pen& pen, bool fill,
                const Color& fillCol) {
    if (pts.size() < 2) return;
    std::vector<PointF> pf;
    pf.reserve(pts.size());
    for (auto& p : pts) pf.push_back(PointF((REAL)p.first, (REAL)p.second));
    if (fill && pf.size() >= 3) {
        // 跳过 CAD 里充当背景/遮罩的超大半透明填充（整页大色块），保持黑底显示
        bool hugeBackdrop = false;
        if (fillCol.GetA() < 255) {
            RectF clip;
            if (g.GetVisibleClipBounds(&clip) == Ok && clip.Width > 0 && clip.Height > 0) {
                float x0 = pf[0].X, x1 = pf[0].X, y0 = pf[0].Y, y1 = pf[0].Y;
                for (size_t i = 1; i < pf.size(); ++i) {
                    x0 = std::min(x0, pf[i].X); x1 = std::max(x1, pf[i].X);
                    y0 = std::min(y0, pf[i].Y); y1 = std::max(y1, pf[i].Y);
                }
                float cw = std::max(1.0f, clip.Width), ch = std::max(1.0f, clip.Height);
                if ((x1 - x0) * (y1 - y0) > cw * ch * 0.45f) hugeBackdrop = true;
            }
        }
        if (!hugeBackdrop) {
            SolidBrush br(fillCol);
            g.FillPolygon(&br, pf.data(), (INT)pf.size());
        }
    }
    if (closed && pf.size() >= 3)
        g.DrawPolygon(&pen, pf.data(), (INT)pf.size());
    else
        g.DrawLines(&pen, pf.data(), (INT)pf.size());
}

void DrawTextEnt(Graphics& g, const Ent& e, const Color& col, bool mtext) {
    std::string raw;
    std::wstring wt;
    if (mtext) {
        for (auto& c : e.codes)
            if (c.code == 3) raw += c.value;
        raw += e.Str(1);
        wt = MTextPlain(raw);
    } else {
        wt = DecodeDxfText(e.Str(1));
    }
    if (wt.empty()) return;
    double hgt = e.Num(40, 12.0);
    if (hgt <= 0) hgt = 12.0;
    double x = e.Num(10), y = e.Num(20);
    double rot = e.Num(50, 0.0);
    FontFamily ff(L"Microsoft YaHei UI");
    Font font(&ff, (REAL)hgt, FontStyleRegular, UnitPixel);
    SolidBrush br(col);

    // 对齐方式：TEXT/ATTRIB 看 72/73，MTEXT 看 71（1..9 九宫格）
    // alignH: 0=左 1=中 2=右；alignV: 0=上 1=中 2=下 3=基线（仅 TEXT 基线对齐）
    int alignH = 0, alignV = 0;
    double wrapW = 0;
    if (mtext) {
        int att = e.Int(71, 1);
        if (att < 1 || att > 9) att = 1;
        alignH = (att - 1) % 3;
        alignV = (att - 1) / 3;
        wrapW = e.Num(41, 0.0);
        if (!(wrapW > 1e-9)) wrapW = 0;
    } else {
        int ha = e.Int(72, 0), va = e.Int(73, 0);
        alignH = (ha == 1 || ha == 4) ? 1 : (ha == 2 ? 2 : 0);
        if (ha == 4) alignV = 1;  // Middle 对齐：水平垂直都居中
        else alignV = (va == 1) ? 2 : (va == 2 ? 1 : (va == 3 ? 0 : 3));
    }

    StringFormat fmt;
    UINT fmtFlags = StringFormatFlagsNoClip | StringFormatFlagsMeasureTrailingSpaces;
    if (!(wrapW > 0)) fmtFlags |= StringFormatFlagsNoWrap;
    fmt.SetFormatFlags(fmtFlags);
    fmt.SetTrimming(StringTrimmingNone);

    float blockW = 0, blockH = 0, rw = (float)wrapW;
    if (wrapW > 0) {
        fmt.SetAlignment(alignH == 1 ? StringAlignmentCenter
                                     : (alignH == 2 ? StringAlignmentFar : StringAlignmentNear));
        RectF layout(0, 0, rw, 1000000.0f), bnd;
        g.MeasureString(wt.c_str(), -1, &font, layout, &fmt, &bnd);
        blockW = rw;
        blockH = bnd.Height;
    } else {
        RectF bnd;
        g.MeasureString(wt.c_str(), -1, &font, PointF(0, 0), &fmt, &bnd);
        blockW = bnd.Width;
        blockH = bnd.Height;
    }
    double ox = 0, oy = 0;
    // GDI+ 的 DrawString 原点在行框顶部，基线位于 cellAscent 处（雅黑约 1.016em），
    // 而 CAD 的基线对齐/默认文字锚点在基线上，所以要把行框整体上移一个 ascent，
    // 否则所有左/右基线文字都会比 CAD 参考图低约 0.2 倍字高。
    double ascentPx = hgt * 0.8;
    {
        UINT em = ff.GetEmHeight(FontStyleRegular);
        UINT asc = ff.GetCellAscent(FontStyleRegular);
        if (em > 0 && asc > 0) ascentPx = hgt * (double)asc / (double)em;
    }
    if (alignH == 1) ox = -blockW * 0.5;
    else if (alignH == 2) ox = -blockW;
    if (alignV == 0) oy = 0;          // 顶对齐
    else if (alignV == 1) oy = -blockH * 0.5;  // 垂直居中
    else if (alignV == 2) oy = -blockH;        // 底对齐
    else oy = -ascentPx;              // TEXT 默认左/右基线对齐

    GraphicsState gs = g.Save();
    g.TranslateTransform((REAL)x, (REAL)y);
    g.ScaleTransform(1.0f, -1.0f);
    if (std::fabs(rot) > 1e-6) g.RotateTransform((REAL)(-rot));
    if (wrapW > 0) {
        RectF drawRect((REAL)ox, (REAL)oy, rw, (REAL)(blockH + hgt));
        g.DrawString(wt.c_str(), -1, &font, drawRect, &fmt, &br);
    } else {
        g.DrawString(wt.c_str(), -1, &font, PointF((REAL)ox, (REAL)oy), &fmt, &br);
    }
    g.Restore(gs);
}

struct CullRect {
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

bool OverlapRect(const CullRect& a, const CullRect& b) {
    return a.x1 >= b.x0 && a.x0 <= b.x1 && a.y1 >= b.y0 && a.y0 <= b.y1;
}

// 把父坐标系里的视口裁剪框映射到子块定义坐标系（旋转/缩放块用逆矩阵后取 AABB）
bool CullToLocal(const Mat& m, const CullRect& parent, CullRect& out) {
    double det = m.a * m.d - m.b * m.c;
    if (std::fabs(det) < 1e-18) return false;
    Mat inv;
    inv.a = m.d / det;
    inv.b = -m.b / det;
    inv.c = -m.c / det;
    inv.d = m.a / det;
    inv.tx = -(inv.a * m.tx + inv.c * m.ty);
    inv.ty = -(inv.b * m.tx + inv.d * m.ty);
    double xs[4] = {parent.x0, parent.x1, parent.x1, parent.x0};
    double ys[4] = {parent.y0, parent.y0, parent.y1, parent.y1};
    double lx0 = 1e300, ly0 = 1e300, lx1 = -1e300, ly1 = -1e300;
    for (int i = 0; i < 4; ++i) {
        auto p = Apply(inv, xs[i], ys[i]);
        lx0 = std::min(lx0, p.first);
        lx1 = std::max(lx1, p.first);
        ly0 = std::min(ly0, p.second);
        ly1 = std::max(ly1, p.second);
    }
    out = {lx0, ly0, lx1, ly1};
    return true;
}

bool BlockRectVisible(const Block& b, const Mat& m, const CullRect& cull) {
    if (!b.hasBnd) return true;
    double xs[4] = {b.bndX0, b.bndX1, b.bndX1, b.bndX0};
    double ys[4] = {b.bndY0, b.bndY0, b.bndY1, b.bndY1};
    CullRect r{1e300, 1e300, -1e300, -1e300};
    for (int i = 0; i < 4; ++i) {
        auto p = Apply(m, xs[i], ys[i]);
        r.x0 = std::min(r.x0, p.first);
        r.x1 = std::max(r.x1, p.first);
        r.y0 = std::min(r.y0, p.second);
        r.y1 = std::max(r.y1, p.second);
    }
    return OverlapRect(r, cull);
}

bool PointNearRect(double x, double y, double radius, const CullRect& cull) {
    double dx = x < cull.x0 ? cull.x0 - x : (x > cull.x1 ? x - cull.x1 : 0.0);
    double dy = y < cull.y0 ? cull.y0 - y : (y > cull.y1 ? y - cull.y1 : 0.0);
    return dx * dx + dy * dy <= radius * radius;
}

// 当前坐标系下粗判图元是否可能出现在视口内（用于高倍缩放的视口裁剪）
bool EntMayBeVisible(const Ent& e, const DrawCtx& ctx) {
    if (!ctx.hasCull) return true;
    const CullRect cull{ctx.cullX0, ctx.cullY0, ctx.cullX1, ctx.cullY1};
    const std::string& t = e.type;
    if (t == "HATCH" || t == "POINT") return false;
    if (t == "LINE") {
        CullRect r;
        r.x0 = std::min(e.Num(10), e.Num(11));
        r.x1 = std::max(e.Num(10), e.Num(11));
        r.y0 = std::min(e.Num(20), e.Num(21));
        r.y1 = std::max(e.Num(20), e.Num(21));
        return OverlapRect(r, cull);
    }
    if (t == "CIRCLE" || t == "ARC") {
        double cx = e.Num(10), cy = e.Num(20), rr = std::fabs(e.Num(40));
        CullRect r{cx - rr, cy - rr, cx + rr, cy + rr};
        return OverlapRect(r, cull);
    }
    if (t == "ELLIPSE") {
        double cx = e.Num(10), cy = e.Num(20);
        double mx = e.Num(11), my = e.Num(21);
        double major = sqrt(mx * mx + my * my);
        double ratio = std::fabs(e.Num(40, 1.0));
        double rr = major * std::max(1.0, ratio) * 1.02;
        CullRect r{cx - rr, cy - rr, cx + rr, cy + rr};
        return OverlapRect(r, cull);
    }
    if (t == "LWPOLYLINE") {
        // 含凸度的多段线圆弧可能鼓出顶点包围盒，保守地不做裁剪
        for (auto& c : e.codes)
            if (c.code == 42 && std::fabs(atof(c.value.c_str())) > 1e-9) return true;
        CullRect r{1e300, 1e300, -1e300, -1e300};
        double x = 0;
        bool haveX = false, any = false;
        for (auto& c : e.codes) {
            if (c.code == 10) { x = atof(c.value.c_str()); haveX = true; }
            else if (c.code == 20 && haveX) {
                double y = atof(c.value.c_str());
                r.x0 = std::min(r.x0, x); r.x1 = std::max(r.x1, x);
                r.y0 = std::min(r.y0, y); r.y1 = std::max(r.y1, y);
                haveX = false; any = true;
            }
        }
        return !any || OverlapRect(r, cull);
    }
    if (t == "SPLINE") {
        // 样条曲线位于控制点凸包内，用控制点包围盒粗判是安全的
        CullRect r{1e300, 1e300, -1e300, -1e300};
        double x = 0;
        bool haveX = false, any = false;
        for (auto& c : e.codes) {
            if (c.code == 10) { x = atof(c.value.c_str()); haveX = true; }
            else if (c.code == 20 && haveX) {
                double y = atof(c.value.c_str());
                r.x0 = std::min(r.x0, x); r.x1 = std::max(r.x1, x);
                r.y0 = std::min(r.y0, y); r.y1 = std::max(r.y1, y);
                haveX = false; any = true;
            }
        }
        return !any || OverlapRect(r, cull);
    }
    if (t == "SOLID" || t == "TRACE" || t == "3DFACE") {
        double xs[4] = {e.Num(10), e.Num(11), e.Num(12), e.Num(13)};
        double ys[4] = {e.Num(20), e.Num(21), e.Num(22), e.Num(23)};
        CullRect r{xs[0], ys[0], xs[0], ys[0]};
        for (int i = 1; i < 4; ++i) {
            r.x0 = std::min(r.x0, xs[i]); r.x1 = std::max(r.x1, xs[i]);
            r.y0 = std::min(r.y0, ys[i]); r.y1 = std::max(r.y1, ys[i]);
        }
        return OverlapRect(r, cull);
    }
    if (t == "TEXT" || t == "ATTRIB" || t == "MTEXT") {
        double hgt = std::fabs(e.Num(40, 12.0));
        if (!(hgt > 1e-9)) hgt = 12.0;
        double span = 0;
        if (t == "MTEXT") {
            for (auto& c : e.codes)
                if (c.code == 3) span += (double)c.value.size();
            span += (double)e.Str(1).size();
            double rw = e.Num(41, 0.0);
            if (rw > 0) span = std::max(span, rw / std::max(1e-9, hgt) * 0.6);
        } else {
            span = (double)e.Str(1).size();
        }
        double radius = std::max(hgt * 1.5, span * hgt * 1.1) + hgt * 2.0;
        return PointNearRect(e.Num(10), e.Num(20), radius, cull);
    }
    if (t == "LEADER") {
        CullRect r{1e300, 1e300, -1e300, -1e300};
        double x = 0; bool haveX = false, any = false;
        for (auto& c : e.codes) {
            if (c.code == 10) { x = atof(c.value.c_str()); haveX = true; }
            else if (c.code == 20 && haveX) {
                double y = atof(c.value.c_str());
                r.x0 = std::min(r.x0, x); r.x1 = std::max(r.x1, x);
                r.y0 = std::min(r.y0, y); r.y1 = std::max(r.y1, y);
                haveX = false; any = true;
            }
        }
        return !any || OverlapRect(r, cull);
    }
    if (t == "INSERT") {
        auto it = ctx.blocks ? ctx.blocks->find(e.Str(2)) : std::map<std::string, Block>::const_iterator();
        if (ctx.blocks && it != ctx.blocks->end()) {
            int cols = std::max(1, std::min(64, e.Int(70, 1)));
            int rows = std::max(1, std::min(64, e.Int(71, 1)));
            double cs = e.Num(44), rs = e.Num(45);
            for (int r = 0; r < rows; ++r)
                for (int c = 0; c < cols; ++c)
                    if (BlockRectVisible(it->second, InsertMatrix(e, it->second, c * cs, r * rs), cull))
                        return true;
            return false;
        }
        return true;
    }
    if (t == "DIMENSION") {
        auto it = ctx.blocks ? ctx.blocks->find(e.Str(2)) : std::map<std::string, Block>::const_iterator();
        if (ctx.blocks && it != ctx.blocks->end()) {
            Mat ident;
            return BlockRectVisible(it->second, ident, cull);
        }
        return true;
    }
    return true;
}

void DrawEntities(Graphics& g, const std::vector<Ent>& ents, const std::map<std::string, Block>& blocks,
                  DrawCtx& ctx, Color inherited, double curScale, int depth);

void DrawBlock(Graphics& g, const std::string& name, const std::map<std::string, Block>& blocks,
               DrawCtx& ctx, Color inherited, double curScale, int depth, Mat* extra = nullptr,
               const std::vector<std::pair<double, double>>* clip = nullptr) {
    auto it = blocks.find(name);
    if (it == blocks.end() || depth > 16 || ctx.cancelled) return;
    const Block& blk = it->second;
    bool savedCull = ctx.hasCull;
    CullRect savedRect{ctx.cullX0, ctx.cullY0, ctx.cullX1, ctx.cullY1};
    if (ctx.hasCull) {
        CullRect parentRect = savedRect;
        Mat localToParent = extra ? *extra : Mat();
        if (!BlockRectVisible(blk, localToParent, parentRect)) return;
        CullRect localRect;
        if (!CullToLocal(localToParent, parentRect, localRect)) return;
        ctx.cullX0 = localRect.x0; ctx.cullY0 = localRect.y0;
        ctx.cullX1 = localRect.x1; ctx.cullY1 = localRect.y1;
    }
    if (extra) {
        GraphicsState gs = g.Save();
        Matrix gm((REAL)extra->a, (REAL)extra->b, (REAL)extra->c, (REAL)extra->d,
                  (REAL)extra->tx, (REAL)extra->ty);
        g.MultiplyTransform(&gm, MatrixOrderPrepend);
        if (clip && clip->size() >= 3) {
            // 块引用的 XCLIP 裁剪边界：只显示边界内的块内容（边界坐标为块定义坐标系，
            // 此时 Graphics 已叠加本次 INSERT 变换，GDI+ 会按当前世界变换映射裁剪区）
            std::vector<PointF> cp;
            cp.reserve(clip->size());
            for (auto& p : *clip) cp.push_back(PointF((REAL)p.first, (REAL)p.second));
            GraphicsPath clipPath;
            clipPath.AddPolygon(cp.data(), (INT)cp.size());
            g.SetClip(&clipPath, CombineModeIntersect);
        }
        DrawEntities(g, blk.ents, blocks, ctx, inherited, curScale * MatScale(*extra), depth + 1);
        g.Restore(gs);
    } else {
        DrawEntities(g, blk.ents, blocks, ctx, inherited, curScale, depth + 1);
    }
    if (ctx.hasCull) {
        ctx.hasCull = savedCull;
        ctx.cullX0 = savedRect.x0; ctx.cullY0 = savedRect.y0;
        ctx.cullX1 = savedRect.x1; ctx.cullY1 = savedRect.y1;
    }
}

void DrawEntities(Graphics& g, const std::vector<Ent>& ents, const std::map<std::string, Block>& blocks,
                  DrawCtx& ctx, Color inherited, double curScale, int depth) {
    if (depth > 16) return;
    GraphicsPath lineBatch;
    int lineColor = -1;
    double linePenW = 0.01;
    double linePenPx = 1.25;
    int lineCount = 0;
    auto flushLines = [&]() {
        if (lineCount > 0) {
            Pen bp(lineColor, (REAL)linePenW);
            bp.SetLineJoin(LineJoinRound);
            g.DrawPath(&bp, &lineBatch);
            lineBatch.Reset();
            lineCount = 0;
        }
    };
    for (size_t k = 0; k < ents.size(); ++k) {
        if (ctx.cancelled) { flushLines(); return; }
        if (ctx.cancel && ((++ctx.cancelTick & 511) == 0) &&
            ctx.cancel->load(std::memory_order_relaxed)) {
            ctx.cancelled = true;
            flushLines();
            return;
        }
        if (++ctx.count > DrawCtx::kMaxCount) { flushLines(); return; }
        const Ent& e = ents[k];
        const std::string& t = e.type;
        if (t == "VERTEX" || t == "SEQEND" || t == "ENDBLK" || t == "BLOCK") continue;
        if (e.Int(60, 0) == 1) continue;  // 不可见图元
        if (ctx.hiddenLayers) {
            std::string ln = LowerAscii(e.Str(8));
            if (ln.empty()) ln = "0";
            if (ctx.hiddenLayers->count(ln)) continue;  // 打印时用户关闭的图层
        }
        if (!EntMayBeVisible(e, ctx)) continue;
        static const std::map<std::string, LayerDef> kNoLayers;
        Color col;
        if (!ResolveColor(e, inherited, ctx.layers ? *ctx.layers : kNoLayers, col)) continue;
        if (ctx.printMode) col = PrintAdjustedColor(col, ctx.printMono);
        double penPx = 1.25;
        if (ctx.printMode) {
            penPx = (double)ctx.printBasePx * std::max(0.1f, std::min(4.0f, ctx.printLwScale));
            if (ctx.printUseLw) {
                int lw = e.Int(370, -1);
                if (lw > 0) penPx *= std::max(0.25, std::min(8.0, lw / 25.0));
            }
            if (penPx < 0.12) penPx = 0.12;
        }
        double penWorld = penPx / std::max(1e-9, ctx.baseScale * curScale);
        if (penWorld < 1e-7) penWorld = 1e-7;
        Pen pen(col, (REAL)penWorld);
        pen.SetLineJoin(LineJoinRound);

        if (t != "LINE" && lineCount > 0) flushLines();
        if (t == "LINE") {
            double lx1 = e.Num(10), ly1 = e.Num(20), lx2 = e.Num(11), ly2 = e.Num(21);
            double segLen = sqrt((lx2 - lx1) * (lx2 - lx1) + (ly2 - ly1) * (ly2 - ly1));
            // 极短到不足 0.05 像素的线段（典型是 1:1 的微型填充块被微小缩放插入）不可见，
            // 但配合超粗画笔交给 GDI+ 描边会出现横跨整张图的异常长直线，直接跳过
            if (segLen * curScale * ctx.baseScale < 0.05) continue;
            if (depth == 0 && ctx.hasClip &&
                !SegTouchesBox(lx1, ly1, lx2, ly2, ctx.clipX0, ctx.clipY0, ctx.clipX1, ctx.clipY1))
                continue;
            // 大量同色直线合并进一个 GraphicsPath 一次绘制，比逐条 DrawLine 快数倍
            if (lineCount == 0 || lineColor != col.GetValue() ||
                std::fabs(linePenPx - penPx) > 1e-6 || lineCount >= 20000) {
                flushLines();
                lineColor = col.GetValue();
                linePenW = penWorld;
                linePenPx = penPx;
            }
            lineBatch.StartFigure();
            lineBatch.AddLine((REAL)lx1, (REAL)ly1, (REAL)lx2, (REAL)ly2);
            ++lineCount;
        } else if (t == "CIRCLE" || t == "ARC") {
            double cx = e.Num(10), cy = e.Num(20), r = e.Num(40);
            if (r <= 0 || r > ctx.maxRadius) continue;
            double a0 = 0, a1 = 360.0;
            if (t == "ARC") {
                a0 = e.Num(50, 0.0);
                a1 = e.Num(51, 360.0);
                double sweep = a1 - a0;
                while (sweep <= 0) sweep += 360.0;
                if (sweep > 360.0) sweep = 360.0;
                a1 = a0 + sweep;
            }
            int n = t == "CIRCLE" ? 72 : std::max(6, (int)ceil((a1 - a0) / 5.0));
            if (n > 180) n = 180;
            std::vector<Pt> pts;
            for (int i = 0; i <= n; ++i) {
                double a = (a0 + (a1 - a0) * i / n) * kPi / 180.0;
                pts.push_back({cx + r * cos(a), cy + r * sin(a)});
            }
            DrawPoints(g, pts, false, pen, false, col);
        } else if (t == "LWPOLYLINE") {
            auto v = PolyVertices(e);
            bool closed = (e.Int(70) & 1) != 0;
            std::vector<Pt> fillPts;
            auto pts = FlattenPoly(v, closed, &fillPts);
            if (pts.size() >= 2) {
                // 只描边，不铺色；全局宽度（43）常有脏数据（几万单位）会把画面拉花，统一按细线画
                DrawPoints(g, closed ? fillPts : pts, closed, pen, false,
                           Color(140, col.GetR(), col.GetG(), col.GetB()));
            }
        } else if (t == "POLYLINE") {
            size_t next = k + 1;
            auto v = CollectPolylineVerts(ents, k + 1, &next);
            bool closed = (e.Int(70) & 1) != 0;
            std::vector<Pt> fillPts;
            auto pts = FlattenPoly(v, closed, &fillPts);
            if (pts.size() >= 2)
                DrawPoints(g, closed ? fillPts : pts, closed, pen, false, col);
            k = next > 0 ? next - 1 : k;
        } else if (t == "SPLINE") {
            auto pts = FlattenSpline(e);
            if (pts.size() >= 2) DrawPoints(g, pts, false, pen, false, col);
        } else if (t == "SOLID" || t == "TRACE" || t == "3DFACE") {
            std::vector<Pt> pts;
            pts.push_back({e.Num(10), e.Num(20)});
            pts.push_back({e.Num(11), e.Num(21)});
            pts.push_back({e.Num(13, e.Num(12)), e.Num(23, e.Num(22))});
            pts.push_back({e.Num(12), e.Num(22)});
            // SOLID 顶点顺序是 1-2-4-3
            if (t == "SOLID") {
                std::vector<Pt> quad{pts[0], pts[1], pts[3], pts[2]};
                DrawPoints(g, quad, true, pen, true, col);
            } else {
                DrawPoints(g, pts, true, pen, false, col);
            }
        } else if (t == "ELLIPSE") {
            double cx = e.Num(10), cy = e.Num(20);
            double mx = e.Num(11), my = e.Num(21);
            double ratio = e.Num(40, 1.0);
            double major = sqrt(mx * mx + my * my);
            if (major <= 1e-9 || major > ctx.maxRadius) continue;
            double minor = major * ratio;
            double ang = atan2(my, mx);
            double p0 = e.Num(41, 0.0);
            double p1 = e.Num(42, 2.0 * kPi);
            double sweep = p1 - p0;
            if (sweep <= 0) sweep += 2.0 * kPi;
            if (sweep > 2.0 * kPi) sweep = 2.0 * kPi;
            int n = std::max(8, (int)ceil(sweep / (kPi / 36.0)));
            if (n > 180) n = 180;
            std::vector<Pt> pts;
            for (int i = 0; i <= n; ++i) {
                double a = p0 + sweep * i / n;
                double lx = major * cos(a), ly = minor * sin(a);
                pts.push_back({cx + lx * cos(ang) - ly * sin(ang), cy + lx * sin(ang) + ly * cos(ang)});
            }
            DrawPoints(g, pts, false, pen, false, col);
        } else if (t == "TEXT" || t == "ATTRIB" || t == "MTEXT") {
            DrawTextEnt(g, e, col, t == "MTEXT");
        } else if (t == "INSERT") {
            std::string bn = e.Str(2);
            auto it = blocks.find(bn);
            if (it != blocks.end()) {
                int cols = std::max(1, std::min(64, e.Int(70, 1)));
                int rows = std::max(1, std::min(64, e.Int(71, 1)));
                double cs = e.Num(44), rs = e.Num(45);
                for (int r = 0; r < rows; ++r)
                    for (int c = 0; c < cols; ++c) {
                        Mat m = InsertMatrix(e, it->second, c * cs, r * rs);
                        DrawBlock(g, bn, blocks, ctx, col, curScale * MatScale(m), depth + 1, &m,
                                  e.hasClip ? &e.clipPoly : nullptr);
                    }
            }
        } else if (t == "DIMENSION") {
            std::string bn = e.Str(2);
            if (blocks.count(bn)) DrawBlock(g, bn, blocks, ctx, col, curScale, depth + 1, nullptr);
        } else if (t == "LEADER") {
            std::vector<Pt> pts;
            bool haveX = false;
            double lx = 0;
            for (auto& c : e.codes) {
                if (c.code == 10) { lx = atof(c.value.c_str()); haveX = true; }
                else if (c.code == 20 && haveX) { pts.push_back({lx, atof(c.value.c_str())}); haveX = false; }
            }
            if (pts.size() >= 2) DrawPoints(g, pts, false, pen, false, col);
        } else if (t == "HATCH") {
            // 图案填充不解析内部图案线（原样连接边界点会产生跨图斜线），保持黑底线稿清晰
        }
    }
    flushLines();
}

}  // namespace

// ======================= dwg-kernel JSON 解析 =======================
// dwg-kernel（自研 Rust DWG 内核）输出的是 JSON，本段把它直接转成与 DXF 相同的
// Ent / Block / Layer 结构，后续的包围盒计算与矢量/光栅绘制完全共用。

struct DwgObj {
    std::string kind;
    uint32_t handle = 0, owner = 0, layer = 0, blockRef = 0, dimBlock = 0;
    int entmode = 0;
    bool invisible = false;
    // colour
    int colorIndex = 256;
    uint32_t trueColor = 0xFFFFFFFFu;
    // geometry
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    double cx = 0, cy = 0, radius = 0, angle0 = 0, angle1 = 0;
    double smx = 0, smy = 0, ratio = 1;
    double insx = 0, insy = 0, height = 12, rot = 0;
    double scaleX = 1, scaleY = 1;
    double rectW = 0;
    double alignX = 0, alignY = 0, axX = 1, axY = 0;
    int halign = 0, valign = 0, attachment = 1;
    bool hasAlignPt = false;
    double baseX = 0, baseY = 0;
    bool off = false, frozen = false;
    std::string text, name;
    std::vector<std::array<double, 2>> pts, fitPts, ctrlPts;
    std::vector<double> bulges;
    std::vector<uint32_t> refs;
    bool hasExtr = false;
    double ex = 0, ey = 0, ez = 1;
    // LWPOLYLINE flag / POLYLINE_2D flag
    int lwflag = 0;
    // VERTEX_2D / VERTEX_3D
    double px = 0, py = 0, pz = 0, bulge = 0, startW = 0, endW = 0;
    bool hasPoint = false;
    // ATTRIB
    int attrFlags = 0;
    // VPORT（保存视图）
    double viewCtrX = 0, viewCtrY = 0, viewSize = 0, viewWidth = 0;
    // XCLIP（DICTIONARY / ACAD_FILTER / SPATIAL_FILTER）
    std::vector<std::pair<std::string, uint32_t>> dictItems;
    std::vector<double> clipVerts, invXform;
};

static void AppendUtf8(std::string& out, unsigned int cp) {
    if (cp < 0x80) out.push_back((char)cp);
    else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// dwg-kernel 的 strings_encoding = latin1-bytes：JSON 里的每个 U+00xx 实际是
// 原 DWG 的一个字节（中文图纸是 GBK/CP936），这里还原成 UTF-8 供 GDI+ 显示。
static std::string FixDwgJsonString(const std::string& s) {
    bool allLatin1 = true;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        unsigned int cp = 0;
        int n = 0;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F);
            n = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) |
                 ((unsigned char)s[i + 2] & 0x3F);
            n = 3;
        } else { allLatin1 = false; break; }
        if (cp > 0xFF) { allLatin1 = false; break; }
        i += n;
    }
    if (!allLatin1) return s;
    std::string bytes;
    bytes.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        unsigned int cp = 0;
        int n = 0;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = ((c & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F); n = 2; }
        else { cp = ((c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) | ((unsigned char)s[i + 2] & 0x3F); n = 3; }
        bytes.push_back((char)(cp & 0xFF));
        i += n;
    }
    int wn = MultiByteToWideChar(936, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
    if (wn <= 0) return s;
    std::wstring ws((size_t)wn, L'\0');
    MultiByteToWideChar(936, 0, bytes.data(), (int)bytes.size(), &ws[0], wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, ws.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return s;
    std::string out((size_t)un, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), wn, &out[0], un, nullptr, nullptr);
    return out;
}

struct OcsM {
    double axx = 1, axy = 0, ayx = 0, ayy = 1;
    double det = 1;
    bool identity = true;
    void Apply(double x, double y, double& wx, double& wy) const {
        wx = axx * x + ayx * y;
        wy = axy * x + ayy * y;
    }
    void Linear(double vx, double vy, double& wx, double& wy) const {
        wx = axx * vx + ayx * vy;
        wy = axy * vx + ayy * vy;
    }
};

static OcsM OcsOf(const DwgObj& o) {
    OcsM m;
    if (!o.hasExtr) return m;
    double nx = o.ex, ny = o.ey, nz = o.ez;
    double len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (!(len > 1e-12)) return m;
    nx /= len; ny /= len; nz /= len;
    if (std::fabs(nx - 0.0) < 1e-12 && std::fabs(ny - 0.0) < 1e-12 && nz > 0) return m;
    double axx, axy, axz;
    if (std::fabs(nx) < 1.0 / 64.0 && std::fabs(ny) < 1.0 / 64.0) {
        axx = nz; axy = 0; axz = -nx;
    } else {
        axx = -ny; axy = nx; axz = 0;
    }
    double alen = std::sqrt(axx * axx + axy * axy + axz * axz);
    if (!(alen > 1e-12)) return m;
    axx /= alen; axy /= alen; axz /= alen;
    double ayx = ny * axz - nz * axy;
    double ayy = nz * axx - nx * axz;
    m.axx = axx; m.axy = axy; m.ayx = ayx; m.ayy = ayy;
    m.det = axx * ayy - ayx * axy;
    m.identity = false;
    return m;
}

struct JsonCur {
    const char* p = nullptr;
    const char* e = nullptr;
    void Ws() {
        while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    }
    bool Ch(char c) {
        Ws();
        if (p < e && *p == c) { ++p; return true; }
        return false;
    }
    bool Str(std::string& out) {
        Ws();
        if (p >= e || *p != '"') return false;
        ++p;
        out.clear();
        while (p < e) {
            unsigned char c = (unsigned char)*p++;
            if (c == '"') return true;
            if (c == '\\') {
                if (p >= e) return false;
                char x = *p++;
                switch (x) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (p + 4 > e) return false;
                        unsigned int cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = *p++;
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF && p + 6 <= e && p[0] == '\\' && p[1] == 'u') {
                            p += 2;
                            unsigned int lo = 0;
                            for (int i = 0; i < 4; ++i) {
                                char h = *p++;
                                lo <<= 4;
                                if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                                else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                            }
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default: out.push_back(x); break;
                }
            } else {
                out.push_back((char)c);
            }
        }
        return false;
    }
    bool Num(double& d) {
        Ws();
        if (p >= e) return false;
        char* endp = nullptr;
        d = strtod(p, &endp);
        if (endp == p) return false;
        p = endp;
        return true;
    }
    bool Int(int& v) {
        double d = 0;
        if (!Num(d)) return false;
        v = (int)d;
        return true;
    }
    bool Bool(bool& v) {
        Ws();
        if (p + 4 <= e && memcmp(p, "true", 4) == 0) { p += 4; v = true; return true; }
        if (p + 5 <= e && memcmp(p, "false", 5) == 0) { p += 5; v = false; return true; }
        v = false;
        return true;
    }
    bool Skip() {
        Ws();
        if (p >= e) return false;
        char c = *p;
        if (c == '"') { std::string t; return Str(t); }
        if (c == '{') {
            ++p;
            Ws();
            if (Ch('}')) return true;
            while (true) {
                std::string k;
                if (!Str(k)) return false;
                if (!Ch(':')) return false;
                if (!Skip()) return false;
                Ws();
                if (Ch(',')) continue;
                return Ch('}');
            }
        }
        if (c == '[') {
            ++p;
            Ws();
            if (Ch(']')) return true;
            while (true) {
                if (!Skip()) return false;
                Ws();
                if (Ch(',')) continue;
                return Ch(']');
            }
        }
        if (p + 4 <= e && memcmp(p, "true", 4) == 0) { p += 4; return true; }
        if (p + 5 <= e && memcmp(p, "false", 5) == 0) { p += 5; return true; }
        if (p + 4 <= e && memcmp(p, "null", 4) == 0) { p += 4; return true; }
        double d;
        return Num(d);
    }
    bool Point(double& x, double& y, double* zOut = nullptr) {
        Ws();
        if (!Ch('[')) return false;
        double a = 0, b = 0, c = 0;
        if (!Num(a)) return false;
        Ws();
        if (!Ch(',')) return false;
        if (!Num(b)) return false;
        x = a; y = b;
        Ws();
        bool firstExtra = true;
        while (Ch(',')) {
            if (!Num(c)) { Ws(); if (!Skip()) return false; }
            else if (firstExtra && zOut) { *zOut = c; }
            firstExtra = false;
        }
        return Ch(']');
    }
    bool Points(std::vector<std::array<double, 2>>& out) {
        Ws();
        if (!Ch('[')) return false;
        Ws();
        if (Ch(']')) return true;
        while (true) {
            Ws();
            if (p < e && *p == '[') {
                double x = 0, y = 0;
                if (!Point(x, y)) return false;
                out.push_back({x, y});
            } else if (!Skip()) return false;
            Ws();
            if (Ch(',')) continue;
            return Ch(']');
        }
    }
    bool Doubles(std::vector<double>& out) {
        Ws();
        if (!Ch('[')) return false;
        Ws();
        if (Ch(']')) return true;
        while (true) {
            Ws();
            double d = 0;
            if (!Num(d)) { if (!Skip()) return false; }
            else out.push_back(d);
            Ws();
            if (Ch(',')) continue;
            return Ch(']');
        }
    }
    bool Handle(uint32_t& h) {
        Ws();
        if (p < e && *p == '[') {
            std::vector<double> nums;
            if (!Doubles(nums)) return false;
            if (!nums.empty()) h = (uint32_t)nums.back();
            return true;
        }
        double d = 0;
        if (!Num(d)) return Skip();
        h = (uint32_t)d;
        return true;
    }
    bool DictItems(std::vector<std::pair<std::string, uint32_t>>& out) {
        Ws();
        if (!Ch('[')) return false;
        Ws();
        if (Ch(']')) return true;
        while (true) {
            Ws();
            if (!Ch('[')) return false;
            std::string nm;
            if (!Str(nm)) return false;
            Ws();
            if (!Ch(',')) return false;
            uint32_t h = 0;
            if (!Handle(h)) return false;
            Ws();
            if (!Ch(']')) return false;
            out.push_back({nm, h});
            Ws();
            if (Ch(',')) continue;
            return Ch(']');
        }
    }
    bool Handles(std::vector<uint32_t>& out) {
        Ws();
        if (!Ch('[')) return false;
        Ws();
        if (Ch(']')) return true;
        while (true) {
            Ws();
            uint32_t h = 0;
            if (!Handle(h)) return false;
            if (h) out.push_back(h);
            Ws();
            if (Ch(',')) continue;
            return Ch(']');
        }
    }
    void Color(DwgObj& o) {
        Ws();
        if (p < e && *p == '{') {
            ++p;
            Ws();
            if (Ch('}')) return;
            while (true) {
                std::string k;
                if (!Str(k)) return;
                if (!Ch(':')) return;
                if (k == "index") {
                    int v = 0;
                    if (Int(v)) o.colorIndex = v;
                    else Skip();
                } else if (k == "rgb") {
                    std::string s;
                    if (Str(s)) {
                        unsigned long long w = strtoull(s.c_str(), nullptr, 16);
                        if (w != 0) {
                            if ((w >> 24) == 0xC3ull) {
                                o.colorIndex = (int)(w & 0xFFFFFF);
                                o.trueColor = 0xFFFFFFFFu;
                            } else {
                                o.trueColor = (uint32_t)(w & 0xFFFFFF);
                            }
                        }
                    } else Skip();
                } else Skip();
                Ws();
                if (Ch(',')) continue;
                Ch('}');
                return;
            }
        } else {
            double d = 0;
            if (Num(d)) o.colorIndex = (int)d;
            else Skip();
        }
    }
    bool Obj(DwgObj& o) {
        Ws();
        if (!Ch('{')) return false;
        Ws();
        if (Ch('}')) return true;
        while (true) {
            Ws();
            std::string k;
            if (!Str(k)) return false;
            if (!Ch(':')) return false;
            Ws();
            if (k == "entity" || k == "object") {
                if (!Str(o.kind)) return false;
            } else if (k == "handle") {
                if (!Handle(o.handle)) return false;
            } else if (k == "ownerhandle") {
                if (!Handle(o.owner)) return false;
            } else if (k == "layer") {
                if (!Handle(o.layer)) return false;
            } else if (k == "block_header") {
                if (!Handle(o.blockRef)) return false;
            } else if (k == "block") {
                if (!Handle(o.dimBlock)) return false;
            } else if (k == "invisible") {
                int v = 0;
                if (Int(v)) o.invisible = v != 0;
                else Skip();
            } else if (k == "entmode") {
                int v = 0;
                if (Int(v)) o.entmode = v;
                else Skip();
            } else if (k == "color") {
                Color(o);
            } else if (k == "start") {
                if (!Point(o.x1, o.y1)) return false;
            } else if (k == "end") {
                if (!Point(o.x2, o.y2)) return false;
            } else if (k == "center") {
                if (!Point(o.cx, o.cy)) return false;
            } else if (k == "radius") {
                if (!Num(o.radius)) return false;
            } else if (k == "start_angle") {
                if (!Num(o.angle0)) return false;
            } else if (k == "end_angle") {
                if (!Num(o.angle1)) return false;
            } else if (k == "sm_axis") {
                if (!Point(o.smx, o.smy)) return false;
            } else if (k == "axis_ratio") {
                if (!Num(o.ratio)) return false;
            } else if (k == "points" || k == "corners") {
                if (!Points(o.pts)) return false;
            } else if (k == "fit_pts") {
                if (!Points(o.fitPts)) return false;
            } else if (k == "ctrl_pts") {
                if (!Points(o.ctrlPts)) return false;
            } else if (k == "bulges") {
                if (!Doubles(o.bulges)) return false;
            } else if (k == "ins_pt") {
                if (!Point(o.insx, o.insy)) return false;
            } else if (k == "height" || k == "text_height") {
                if (!Num(o.height)) return false;
            } else if (k == "rect_width") {
                if (!Num(o.rectW)) return false;
            } else if (k == "rotation") {
                if (!Num(o.rot)) return false;
            } else if (k == "scale") {
                if (!Point(o.scaleX, o.scaleY)) return false;
            } else if (k == "text_value") {
                if (!Str(o.text)) return false;
            } else if (k == "text") {
                if (!Str(o.text)) return false;
            } else if (k == "name") {
                if (!Str(o.name)) return false;
            } else if (k == "base_pt") {
                if (!Point(o.baseX, o.baseY)) return false;
            } else if (k == "alignment_pt") {
                if (Point(o.alignX, o.alignY)) o.hasAlignPt = true;
                else return false;
            } else if (k == "horiz_alignment") {
                if (!Int(o.halign)) return false;
            } else if (k == "vert_alignment") {
                if (!Int(o.valign)) return false;
            } else if (k == "attachment") {
                if (!Int(o.attachment)) return false;
            } else if (k == "x_axis_dir") {
                if (!Point(o.axX, o.axY)) return false;
            } else if (k == "entities") {
                if (!Handles(o.refs)) return false;
            } else if (k == "items") {
                if (!DictItems(o.dictItems)) return false;
            } else if (k == "clip_verts") {
                if (!Doubles(o.clipVerts)) return false;
            } else if (k == "inverse_transform") {
                if (!Doubles(o.invXform)) return false;
            } else if (k == "off") {
                if (!Bool(o.off)) return false;
            } else if (k == "frozen") {
                if (!Bool(o.frozen)) return false;
            } else if (k == "flag") {
                if (!Int(o.lwflag)) return false;
            } else if (k == "point") {
                if (!Point(o.px, o.py, &o.pz)) return false;
                o.hasPoint = true;
            } else if (k == "bulge") {
                if (!Num(o.bulge)) return false;
            } else if (k == "start_width") {
                if (!Num(o.startW)) return false;
            } else if (k == "end_width") {
                if (!Num(o.endW)) return false;
            } else if (k == "attr_flags") {
                if (!Int(o.attrFlags)) return false;
            } else if (k == "VIEWSIZE") {
                if (!Num(o.viewSize)) return false;
            } else if (k == "view_width") {
                if (!Num(o.viewWidth)) return false;
            } else if (k == "VIEWCTR") {
                if (!Point(o.viewCtrX, o.viewCtrY)) return false;
            } else if (k == "extrusion") {
                o.ez = 0;
                if (!Point(o.ex, o.ey, &o.ez)) return false;
                o.hasExtr = true;
            } else {
                if (!Skip()) return false;
            }
            Ws();
            if (Ch(',')) continue;
            return Ch('}');
        }
    }
};

static std::string LowerAsciiStr(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

static void AddCode(Ent& e, int code, const std::string& v) { e.codes.push_back({code, v}); }
static void AddNum(Ent& e, int code, double v) {
    char b[64];
    snprintf(b, sizeof(b), "%.12g", v);
    e.codes.push_back({code, b});
}
static void AddInt(Ent& e, int code, int v) {
    char b[32];
    snprintf(b, sizeof(b), "%d", v);
    e.codes.push_back({code, b});
}

static void ApplyObjColorAndLayer(const DwgObj& o, const std::map<uint32_t, std::string>& layerName,
                                  Ent& e) {
    auto lit = layerName.find(o.layer);
    AddCode(e, 8, lit != layerName.end() ? lit->second : "0");
    if (o.trueColor != 0xFFFFFFFFu) {
        AddNum(e, 420, (double)o.trueColor);
    } else {
        AddInt(e, 62, o.colorIndex);
    }
    if (o.invisible) AddInt(e, 60, 1);
}

static bool ConvertDwgObj(const DwgObj& o, const std::map<uint32_t, std::string>& blockName,
                          const std::map<uint32_t, std::string>& layerName, std::vector<Ent>& out,
                          const std::vector<DwgObj>* all = nullptr,
                          const std::unordered_map<uint32_t, std::vector<std::pair<double, double>>>* xclips =
                              nullptr) {
    const std::string& k = o.kind;
    if (k.empty() || k == "BLOCK" || k == "ENDBLK" || k == "SEQEND" || k == "VERTEX" ||
        k == "VERTEX_2D" || k == "VERTEX_3D" || k == "VERTEX_MESH" || k == "VERTEX_PFACE" ||
        k == "VERTEX_PFACE_FACE" || k == "POINT" || k == "ATTDEF" || k == "VIEWPORT" ||
        k == "OLE2FRAME" || k == "PROXY_ENTITY" || k == "HATCH")
        return false;
    OcsM ocs = OcsOf(o);
    Ent e;
    auto finish = [&]() {
        if (e.codes.empty() && e.type.empty()) return;
        out.push_back(std::move(e));
    };
    if (k == "LINE") {
        e.type = "LINE";
        double ax, ay, bx, by;
        ocs.Apply(o.x1, o.y1, ax, ay);
        ocs.Apply(o.x2, o.y2, bx, by);
        AddNum(e, 10, ax); AddNum(e, 20, ay);
        AddNum(e, 11, bx); AddNum(e, 21, by);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "LWPOLYLINE") {
        e.type = "LWPOLYLINE";
        for (size_t i = 0; i < o.pts.size(); ++i) {
            double x, y;
            ocs.Apply(o.pts[i][0], o.pts[i][1], x, y);
            AddNum(e, 10, x); AddNum(e, 20, y);
            double bulge = i < o.bulges.size() ? o.bulges[i] : 0.0;
            if (ocs.det < 0) bulge = -bulge;
            if (std::fabs(bulge) > 1e-12) AddNum(e, 42, bulge);
        }
        AddInt(e, 70, (o.lwflag & 512) ? 1 : 0);  // DWG flag bit 512 = closed
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "CIRCLE") {
        if (!(o.radius > 0)) return false;
        e.type = "CIRCLE";
        double x, y;
        ocs.Apply(o.cx, o.cy, x, y);
        AddNum(e, 10, x); AddNum(e, 20, y); AddNum(e, 40, o.radius);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "ARC") {
        if (!(o.radius > 0)) return false;
        e.type = "ARC";
        double x, y;
        ocs.Apply(o.cx, o.cy, x, y);
        double a0 = o.angle0, a1 = o.angle1;
        if (!ocs.identity) {
            double v0x = cos(a0), v0y = sin(a0), v1x = cos(a1), v1y = sin(a1);
            double w0x, w0y, w1x, w1y;
            ocs.Linear(v0x, v0y, w0x, w0y);
            ocs.Linear(v1x, v1y, w1x, w1y);
            double n0 = atan2(w0y, w0x), n1 = atan2(w1y, w1x);
            if (ocs.det < 0) { a0 = n1; a1 = n0; }
            else { a0 = n0; a1 = n1; }
            double sw = a1 - a0;
            while (sw <= 0) sw += 2.0 * kPi;
            a1 = a0 + sw;
        }
        AddNum(e, 10, x); AddNum(e, 20, y); AddNum(e, 40, o.radius);
        AddNum(e, 50, a0 * 180.0 / kPi);
        AddNum(e, 51, a1 * 180.0 / kPi);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "ELLIPSE") {
        double major = std::sqrt(o.smx * o.smx + o.smy * o.smy);
        if (!(major > 0)) return false;
        e.type = "ELLIPSE";
        AddNum(e, 10, o.cx); AddNum(e, 20, o.cy);
        AddNum(e, 11, o.smx); AddNum(e, 21, o.smy);
        AddNum(e, 40, o.ratio > 0 ? o.ratio : 1.0);
        double a0 = o.angle0, a1 = o.angle1;
        if (a1 <= a0 + 1e-12) a1 = a0 + 2.0 * kPi;
        AddNum(e, 41, a0); AddNum(e, 42, a1);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "SPLINE") {
        const auto& pts = o.fitPts.size() >= 2 ? o.fitPts : o.ctrlPts;
        if (pts.size() < 2) return false;
        e.type = "SPLINE";
        for (auto& p : pts) { AddNum(e, 10, p[0]); AddNum(e, 20, p[1]); }
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "TEXT" || k == "ATTRIB") {
        if (k == "ATTRIB" && (o.attrFlags & 1)) return false;  // invisible attribute
        std::string txt = FixDwgJsonString(o.text);
        if (txt.empty()) return false;
        e.type = (k == "ATTRIB") ? "ATTRIB" : "TEXT";
        double x = o.insx, y = o.insy;
        if ((o.halign != 0 || o.valign != 0) && o.hasAlignPt) { x = o.alignX; y = o.alignY; }
        double wx, wy;
        ocs.Apply(x, y, wx, wy);
        double rot = o.rot;
        if (!ocs.identity) {
            double vx = cos(rot), vy = sin(rot), ux, uy;
            ocs.Linear(vx, vy, ux, uy);
            rot = atan2(uy, ux);
        }
        AddCode(e, 1, txt);
        AddNum(e, 10, wx); AddNum(e, 20, wy);
        AddNum(e, 40, o.height > 0 ? o.height : 12.0);
        AddNum(e, 50, rot * 180.0 / kPi);
        if (o.halign) AddInt(e, 72, o.halign);
        if (o.valign) AddInt(e, 73, o.valign);
        if (o.halign || o.valign) { AddNum(e, 11, wx); AddNum(e, 21, wy); }
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "MTEXT") {
        std::string txt = FixDwgJsonString(o.text);
        if (txt.empty()) return false;
        e.type = "MTEXT";
        AddCode(e, 1, txt);
        AddNum(e, 10, o.insx); AddNum(e, 20, o.insy);
        AddNum(e, 40, o.height > 0 ? o.height : 12.0);
        double rot = atan2(o.axY, o.axX);
        AddNum(e, 50, rot * 180.0 / kPi);
        if (o.attachment) AddInt(e, 71, o.attachment);
        if (o.rectW > 0) AddNum(e, 41, o.rectW);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "INSERT" || k == "MINSERT") {
        auto it = blockName.find(o.blockRef);
        if (it == blockName.end()) return false;
        e.type = "INSERT";
        AddCode(e, 2, it->second);
        double wx, wy;
        ocs.Apply(o.insx, o.insy, wx, wy);
        AddNum(e, 10, wx); AddNum(e, 20, wy);
        double sx = o.scaleX, sy = o.scaleY;
        if (std::fabs(sx) < 1e-12) sx = 1.0;
        if (std::fabs(sy) < 1e-12) sy = 1.0;
        double rot = o.rot;
        if (!ocs.identity) {
            double cr = cos(rot), sr = sin(rot);
            double w1x, w1y, w2x, w2y;
            ocs.Linear(cr * sx, sr * sx, w1x, w1y);
            ocs.Linear(-sr * sy, cr * sy, w2x, w2y);
            rot = atan2(w1y, w1x);
            sx = std::sqrt(w1x * w1x + w1y * w1y);
            sy = w2x * (-sin(rot)) + w2y * cos(rot);
        }
        AddNum(e, 41, sx); AddNum(e, 42, sy);
        AddNum(e, 50, rot * 180.0 / kPi);
        ApplyObjColorAndLayer(o, layerName, e);
        if (xclips) {
            auto ci = xclips->find(o.handle);
            if (ci != xclips->end() && ci->second.size() >= 3) {
                e.hasClip = true;
                e.clipPoly = ci->second;
            }
        }
        finish();
        return true;
    }
    if (k == "LEADER") {
        if (o.pts.size() < 2) return false;
        e.type = "LEADER";
        for (auto& p : o.pts) { AddNum(e, 10, p[0]); AddNum(e, 20, p[1]); }
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k == "POLYLINE_2D" || k == "POLYLINE_3D" || k == "POLYLINE_MESH" || k == "POLYLINE_PFACE") {
        e.type = "POLYLINE";
        AddInt(e, 70, (o.lwflag & 1) ? 1 : 0);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        if (all) {
            for (auto& v : *all) {
                if (v.owner != o.handle) continue;
                if (v.kind != "VERTEX_2D" && v.kind != "VERTEX_3D" && v.kind != "VERTEX_MESH") continue;
                Ent ve;
                ve.type = "VERTEX";
                double vx = v.px, vy = v.py, wx, wy;
                if (!v.hasPoint) { vx = v.cx; vy = v.cy; }
                if (k == "POLYLINE_2D") ocs.Apply(vx, vy, wx, wy);
                else { wx = vx; wy = vy; }
                AddNum(ve, 10, wx); AddNum(ve, 20, wy);
                if (v.kind == "VERTEX_2D") {
                    if (std::fabs(v.bulge) > 1e-12) AddNum(ve, 42, ocs.det < 0 ? -v.bulge : v.bulge);
                    if (std::fabs(v.startW) > 1e-12) AddNum(ve, 40, v.startW);
                    if (std::fabs(v.endW) > 1e-12) AddNum(ve, 41, v.endW);
                }
                out.push_back(std::move(ve));
            }
        }
        return true;
    }
    if (k == "SOLID" || k == "TRACE" || k == "3DFACE") {
        if (o.pts.size() < 3) return false;
        e.type = "SOLID";
        auto P = [&](int idx, double& x, double& y) {
            if (idx < (int)o.pts.size()) ocs.Apply(o.pts[idx][0], o.pts[idx][1], x, y);
            else { x = 0; y = 0; }
        };
        double x0, y0, x1, y1, x2, y2, x3, y3;
        P(0, x0, y0); P(1, x1, y1);
        if (o.pts.size() >= 4) { P(3, x2, y2); P(2, x3, y3); }
        else { P(2, x2, y2); x3 = x2; y3 = y2; }
        AddNum(e, 10, x0); AddNum(e, 20, y0);
        AddNum(e, 11, x1); AddNum(e, 21, y1);
        AddNum(e, 12, x2); AddNum(e, 22, y2);
        AddNum(e, 13, x3); AddNum(e, 23, y3);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    if (k.rfind("DIMENSION", 0) == 0) {
        auto it = blockName.find(o.dimBlock);
        if (it == blockName.end()) return false;
        e.type = "INSERT";
        AddCode(e, 2, it->second);
        AddNum(e, 10, 0); AddNum(e, 20, 0);
        AddNum(e, 41, 1); AddNum(e, 42, 1);
        AddNum(e, 50, 0);
        ApplyObjColorAndLayer(o, layerName, e);
        finish();
        return true;
    }
    return false;
}

struct CadSavedView {
    bool valid = false;
    double cx = 0, cy = 0, w = 0, h = 0;
};

static bool BuildCadSceneFromDwgJson(const std::string& jsonText, int maxDim,
                                     std::vector<Ent>& rootEnts,
                                     std::map<std::string, Block>& blocksOut,
                                     std::map<std::string, LayerDef>& layersOut,
                                     CadSavedView* savedView = nullptr) {
    std::vector<DwgObj> objs;
    JsonCur cur;
    cur.p = jsonText.data();
    cur.e = jsonText.data() + jsonText.size();
    cur.Ws();
    if (!cur.Ch('{')) return false;
    while (true) {
        cur.Ws();
        if (cur.Ch('}')) break;
        std::string key;
        if (!cur.Str(key)) return false;
        if (!cur.Ch(':')) return false;
        if (key == "OBJECTS") {
            if (!cur.Ch('[')) return false;
            cur.Ws();
            if (!cur.Ch(']')) {
                while (true) {
                    cur.Ws();
                    if (cur.p < cur.e && *cur.p == '{') {
                        DwgObj o;
                        if (!cur.Obj(o)) return false;
                        objs.push_back(std::move(o));
                    } else if (!cur.Skip()) {
                        return false;
                    }
                    cur.Ws();
                    if (cur.Ch(',')) continue;
                    if (!cur.Ch(']')) return false;
                    break;
                }
            }
        } else {
            if (!cur.Skip()) return false;
        }
        cur.Ws();
        if (cur.Ch(',')) continue;
        if (!cur.Ch('}')) return false;
        break;
    }
    if (objs.empty()) return false;

    std::unordered_map<uint32_t, const DwgObj*> byH;
    byH.reserve(objs.size() * 2);
    for (auto& o : objs)
        if (o.handle) byH[o.handle] = &o;

    // 解析块引用裁剪：INSERT -> 扩展字典(ACAD_FILTER) -> DICTIONARY(SPATIAL) -> SPATIAL_FILTER
    // SPATIAL_FILTER.clip_verts 位于裁剪空间，需用 inverse_transform(3x4 行主序) 转回块定义坐标
    std::unordered_map<uint32_t, std::vector<std::pair<double, double>>> xclips;
    auto dictItem = [&](const DwgObj* d, const char* nm) -> uint32_t {
        if (!d) return 0;
        for (auto& kv : d->dictItems)
            if (_stricmp(kv.first.c_str(), nm) == 0) return kv.second;
        return 0;
    };
    for (auto& od : objs) {
        if (od.kind != "DICTIONARY" || od.owner == 0 || od.dictItems.empty()) continue;
        uint32_t fh = dictItem(&od, "ACAD_FILTER");
        if (!fh) continue;
        auto fit = byH.find(fh);
        if (fit == byH.end() || fit->second->kind != "DICTIONARY") continue;
        uint32_t sfh = dictItem(fit->second, "SPATIAL");
        if (!sfh) continue;
        auto sit = byH.find(sfh);
        if (sit == byH.end() || sit->second->kind != "SPATIAL_FILTER") continue;
        const DwgObj& sf = *sit->second;
        if (sf.clipVerts.size() < 4) continue;
        std::vector<std::pair<double, double>> pts;
        bool hasInv = sf.invXform.size() >= 12;
        for (size_t i = 0; i + 1 < sf.clipVerts.size(); i += 2) {
            double x = sf.clipVerts[i], y = sf.clipVerts[i + 1];
            double lx = x, ly = y;
            if (hasInv) {
                const auto& iv = sf.invXform;
                lx = iv[0] * x + iv[1] * y + iv[3];
                ly = iv[4] * x + iv[5] * y + iv[7];
            }
            if (std::isfinite(lx) && std::isfinite(ly)) pts.push_back({lx, ly});
        }
        if (pts.size() == 2) {
            double x0 = std::min(pts[0].first, pts[1].first);
            double x1 = std::max(pts[0].first, pts[1].first);
            double y0 = std::min(pts[0].second, pts[1].second);
            double y1 = std::max(pts[0].second, pts[1].second);
            if (x1 - x0 < 1e-9 || y1 - y0 < 1e-9) continue;
            pts = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
        }
        if (pts.size() >= 3) xclips[od.owner] = std::move(pts);
    }

    const DwgObj* model = nullptr;
    for (auto& o : objs) {
        if (o.kind == "BLOCK_HEADER" && _stricmp(FixDwgJsonString(o.name).c_str(), "*Model_Space") == 0) {
            model = &o;
            break;
        }
    }

    // 图层
    std::map<uint32_t, std::string> layerName;
    for (auto& o : objs) {
        if (o.kind != "LAYER") continue;
        std::string nm = FixDwgJsonString(o.name);
        if (nm.empty()) nm = "0";
        layerName[o.handle] = nm;
        LayerDef d;
        if (o.trueColor != 0xFFFFFFFFu) {
            d.col = Color(255, (int)((o.trueColor >> 16) & 255), (int)((o.trueColor >> 8) & 255),
                          (int)(o.trueColor & 255));
        } else {
            int aci = o.colorIndex;
            if (aci <= 0 || aci > 255) aci = 7;
            d.col = AciColor(aci);
        }
        d.off = o.off || o.frozen;
        layersOut[LowerAscii(nm)] = d;
    }
    if (!layersOut.count("0")) {
        LayerDef d; d.col = AciColor(7); layersOut["0"] = d;
    }

    // 保存视图：优先 *Active VPORT，CAD 打开 DWG 时按它决定初始窗口
    if (savedView) {
        for (auto& o : objs) {
            if (o.kind != "VPORT" || !(o.viewSize > 0) || !(o.viewWidth > 0)) continue;
            if (!std::isfinite(o.viewSize) || !std::isfinite(o.viewWidth) ||
                !std::isfinite(o.viewCtrX) || !std::isfinite(o.viewCtrY))
                continue;
            bool active = _stricmp(o.name.c_str(), "*Active") == 0;
            if (!active && savedView->valid) continue;
            savedView->valid = true;
            savedView->cx = o.viewCtrX;
            savedView->cy = o.viewCtrY;
            savedView->w = o.viewWidth;
            savedView->h = o.viewSize;
            if (active) break;
        }
    }

    // 块名表 + 块内容（BLOCK_HEADER.entities；没有时按 ownerhandle 兜底）
    std::map<uint32_t, std::string> blockName;
    std::map<uint32_t, std::vector<uint32_t>> blockMembers;
    for (auto& o : objs) {
        if (o.kind != "BLOCK_HEADER") continue;
        std::string rawNm = FixDwgJsonString(o.name);
        std::string nm = rawNm.empty() ? ("#" + std::to_string(o.handle)) : rawNm;
        // *D / *U / *X 等匿名块在 DWG 里可以重名，必须按句柄区分，否则会互相覆盖
        if (!nm.empty() && nm[0] == '*') nm += "#" + std::to_string(o.handle);
        blockName[o.handle] = nm;
        if (!o.refs.empty()) blockMembers[o.handle] = o.refs;
    }
    auto membersOf = [&](uint32_t bh) -> std::vector<uint32_t> {
        auto it = blockMembers.find(bh);
        if (it != blockMembers.end()) return it->second;
        std::vector<uint32_t> v;
        for (auto& o : objs)
            if (o.owner == bh) v.push_back(o.handle);
        return v;
    };

    if (!model) {
        // 没有 Model_Space 头时，退回 entmode==0 的实体
        for (auto& o : objs) {
            if (o.entmode == 0 && !o.kind.empty() && o.kind != "BLOCK_HEADER" &&
                o.kind != "BLOCK" && o.kind != "ENDBLK")
                ConvertDwgObj(o, blockName, layerName, rootEnts, &objs, &xclips);
        }
        return !rootEnts.empty();
    }

    for (auto& o : objs) {
        if (o.kind != "BLOCK_HEADER" || &o == model) continue;
        std::string nm = blockName[o.handle];
        if (nm.rfind("*Paper_Space#", 0) == 0) continue;
        Block b;
        b.bx = o.baseX;
        b.by = o.baseY;
        for (uint32_t h : membersOf(o.handle)) {
            auto it = byH.find(h);
            if (it == byH.end()) continue;
            ConvertDwgObj(*it->second, blockName, layerName, b.ents, &objs, &xclips);
        }
        if (b.ents.empty()) continue;
        blocksOut[nm] = std::move(b);
    }

    auto rootHandles = membersOf(model->handle);
    std::unordered_set<uint32_t> seen;
    for (uint32_t h : rootHandles) {
        if (!seen.insert(h).second) continue;
        auto it = byH.find(h);
        if (it == byH.end()) continue;
        ConvertDwgObj(*it->second, blockName, layerName, rootEnts, &objs, &xclips);
    }
    if (rootEnts.empty()) {
        for (auto& o : objs) {
            if (o.owner == model->handle && o.kind != "BLOCK_HEADER" && o.kind != "BLOCK" &&
                o.kind != "ENDBLK")
                ConvertDwgObj(o, blockName, layerName, rootEnts, &objs, &xclips);
        }
    }
    return !rootEnts.empty();
}

// ---------------- 公开矢量场景接口 ----------------

struct CadScene {
    std::vector<Ent> ents;
    std::map<std::string, Block> blocks;
    std::map<std::string, LayerDef> layers;
    double cx = 0, cy = 0;      // 世界坐标中心
    double spanX = 1, spanY = 1;
    double scale = 1;           // 世界单位 -> 基准像素
    int baseW = 1600, baseH = 1200;
    // DWG 保存的初始视口（VPORT *Active）；仅在主程序打开时作为初始视图，缩略图仍用全图
    bool hasSavedView = false;
    double viewCx = 0, viewCy = 0, viewW = 0, viewH = 0;
};

static std::shared_ptr<CadScene> FinalizeCadScene(std::vector<Ent>&& ents,
                                                  std::map<std::string, Block>&& blocks,
                                                  std::map<std::string, LayerDef>&& layers,
                                                  int maxDim, const CadSavedView* savedView = nullptr) {
    auto s = std::make_shared<CadScene>();
    s->ents = std::move(ents);
    s->blocks = std::move(blocks);
    s->layers = std::move(layers);
    // 预计算每个块定义（含其嵌套块）的局部包围盒，供高倍视口裁剪跳过画面外的块引用
    for (auto& kv : s->blocks) {
        Bounds bb;
        Mat ident;
        AccBounds(kv.second.ents, s->blocks, ident, bb, 0, &s->layers);
        if (bb.Valid()) {
            kv.second.hasBnd = true;
            kv.second.bndX0 = bb.x0;
            kv.second.bndY0 = bb.y0;
            kv.second.bndX1 = bb.x1;
            kv.second.bndY1 = bb.y1;
        }
    }
    if (savedView && savedView->valid) {
        s->hasSavedView = true;
        s->viewCx = savedView->cx;
        s->viewCy = savedView->cy;
        s->viewW = savedView->w;
        s->viewH = savedView->h;
    }

    Bounds rawb;
    Mat ident;
    AccBounds(s->ents, s->blocks, ident, rawb, 0, &s->layers);
    if (rawb.boxes.empty()) return nullptr;
    // 完整包围盒（放宽边缘、剔除离群损坏图元）
    Bounds bb = CompleteBounds(rawb.boxes);
    if (!bb.Valid()) return nullptr;

    s->spanX = std::max(bb.x1 - bb.x0, 1e-6);
    s->spanY = std::max(bb.y1 - bb.y0, 1e-6);
    s->cx = (bb.x0 + bb.x1) / 2.0;
    s->cy = (bb.y0 + bb.y1) / 2.0;

    int maxPx = maxDim > 0 ? maxDim : 1600;
    if (maxPx < 64) maxPx = 64;
    if (maxPx > 8000) maxPx = 8000;
    const double margin = 0.06;
    double scale = std::min((double)maxPx * (1 - 2 * margin) / s->spanX,
                            (double)maxPx * (1 - 2 * margin) / s->spanY);
    if (scale <= 0 || !std::isfinite(scale)) scale = 1;
    s->scale = scale;
    s->baseW = (int)std::max(64.0, ceil(s->spanX * scale / (1 - 2 * margin)));
    s->baseH = (int)std::max(64.0, ceil(s->spanY * scale / (1 - 2 * margin)));
    if (s->baseW > 8000) s->baseW = 8000;
    if (s->baseH > 8000) s->baseH = 8000;
    return s;
}

static std::shared_ptr<CadScene> BuildCadSceneFromDxf(const std::vector<BYTE>& raw, int maxDim) {
    if (raw.size() < 16) return nullptr;
    std::string text((const char*)raw.data(), raw.size());
    std::vector<Code> pairs = ParsePairs(text);
    if (pairs.empty()) return nullptr;
    std::vector<Ent> ents = SectionPairs(pairs, "ENTITIES");
    std::map<std::string, Block> blocks = ParseBlocks(pairs);
    std::map<std::string, LayerDef> layers = ParseLayers(pairs);
    auto s = FinalizeCadScene(std::move(ents), std::move(blocks), std::move(layers), maxDim);
    if (s && s->ents.empty()) {
        auto it = s->blocks.find("*Model_Space");
        if (it != s->blocks.end()) {
            auto m = FinalizeCadScene(std::move(it->second.ents), std::move(s->blocks),
                                      std::move(s->layers), maxDim);
            return m;
        }
    }
    return s;
}

std::shared_ptr<CadScene> LoadCadSceneFromDxf(const std::wstring& dxfPath, int maxDim) {
    std::vector<BYTE> raw;
    if (!ReadWholeFile(dxfPath, raw)) return nullptr;
    return BuildCadSceneFromDxf(raw, maxDim);
}

std::shared_ptr<CadScene> LoadCadScene(const std::wstring& path, int maxDim) {
    size_t dot = path.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    if (_wcsicmp(ext.c_str(), L".dwg") == 0) {
        std::string json;
        std::wstring err;
        if (!DecodeDwgToJson(path, json, &err)) return nullptr;
        std::vector<Ent> ents;
        std::map<std::string, Block> blocks;
        std::map<std::string, LayerDef> layers;
        CadSavedView sv;
        if (!BuildCadSceneFromDwgJson(json, maxDim, ents, blocks, layers, &sv)) return nullptr;
        return FinalizeCadScene(std::move(ents), std::move(blocks), std::move(layers), maxDim, &sv);
    }
    return LoadCadSceneFromDxf(path, maxDim);
}

void CadSceneInfo(const CadScene& scene, double* cx, double* cy, double* scale, int* w, int* h) {
    if (cx) *cx = scene.cx;
    if (cy) *cy = scene.cy;
    if (scale) *scale = scene.scale;
    if (w) *w = scene.baseW;
    if (h) *h = scene.baseH;
}

void CadSceneBounds(const CadScene& scene, double* x0, double* y0, double* x1, double* y1) {
    if (x0) *x0 = scene.cx - scene.spanX * 0.5;
    if (x1) *x1 = scene.cx + scene.spanX * 0.5;
    if (y0) *y0 = scene.cy - scene.spanY * 0.5;
    if (y1) *y1 = scene.cy + scene.spanY * 0.5;
}

static std::wstring LayerNameToWide(const std::string& s) {
    if (s.empty()) return L"0";
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, s.c_str(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(cp, flags, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

void CadSceneLayers(const CadScene& scene, std::vector<CadLayerInfo>& out) {
    out.clear();
    std::set<std::string> keys;
    for (const auto& kv : scene.layers) {
        if (kv.second.off) continue;
        keys.insert(kv.first);
    }
    for (const auto& e : scene.ents) {
        std::string ln = LowerAscii(e.Str(8));
        if (ln.empty()) ln = "0";
        auto it = scene.layers.find(ln);
        if (it != scene.layers.end() && it->second.off) continue;
        keys.insert(ln);
    }
    if (keys.empty()) keys.insert("0");
    for (const auto& k : keys) {
        CadLayerInfo li;
        li.key = k;
        li.name = LayerNameToWide(k);
        li.visible = true;
        out.push_back(std::move(li));
    }
    std::sort(out.begin(), out.end(), [](const CadLayerInfo& a, const CadLayerInfo& b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
}

bool CadSceneSavedView(const CadScene& scene, double* cx, double* cy, double* w, double* h) {
    if (!scene.hasSavedView) return false;
    if (cx) *cx = scene.viewCx;
    if (cy) *cy = scene.viewCy;
    if (w) *w = scene.viewW;
    if (h) *h = scene.viewH;
    return true;
}

static void PaintCadSceneImpl(Gdiplus::Graphics& g, const CadScene& s, float zoom,
                              const CullRect* cull, const std::atomic<bool>* cancel,
                              const CadPrintOptions* popt = nullptr) {
    if (zoom <= 0) zoom = 1.0f;
    GraphicsState gs = g.Save();
    g.ScaleTransform(zoom, zoom);
    g.TranslateTransform((REAL)(-s.baseW / 2.0f), (REAL)(-s.baseH / 2.0f));

    // CAD 黑色底（打印/预览使用白纸，不铺黑底，由调用方画白纸）
    if (!popt) {
        SolidBrush bg(Color(255, 0, 0, 0));
        g.FillRectangle(&bg, 0.0f, 0.0f, (REAL)s.baseW, (REAL)s.baseH);
    }

    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);

    g.TranslateTransform((REAL)(s.baseW / 2.0f), (REAL)(s.baseH / 2.0f));
    g.ScaleTransform((REAL)s.scale, (REAL)-s.scale);  // DXF/DWG 的 Y 轴朝上
    g.TranslateTransform((REAL)(-s.cx), (REAL)(-s.cy));

    DrawCtx ctx;
    ctx.g = &g;
    ctx.baseScale = s.scale * (double)zoom;
    ctx.blocks = &s.blocks;
    ctx.layers = &s.layers;
    ctx.maxRadius = std::max(s.spanX, s.spanY) * 3.0;
    ctx.hasClip = true;
    ctx.clipX0 = s.cx - s.spanX * 0.52;
    ctx.clipX1 = s.cx + s.spanX * 0.52;
    ctx.clipY0 = s.cy - s.spanY * 0.52;
    ctx.clipY1 = s.cy + s.spanY * 0.52;
    if (cull) {
        ctx.hasCull = true;
        ctx.cullX0 = cull->x0;
        ctx.cullY0 = cull->y0;
        ctx.cullX1 = cull->x1;
        ctx.cullY1 = cull->y1;
    }
    ctx.cancel = cancel;
    if (popt) {
        ctx.printMode = popt->whitePaper;
        ctx.printMono = popt->monochrome;
        ctx.printUseLw = popt->useLineWeight;
        ctx.printLwScale = popt->lineWeightScale;
        ctx.printBasePx = std::max(0.1f, popt->baseLinePx);
        ctx.hiddenLayers = popt->hiddenLayers;
        if (popt->hasCull) {
            ctx.hasCull = true;
            ctx.cullX0 = popt->cullX0;
            ctx.cullY0 = popt->cullY0;
            ctx.cullX1 = popt->cullX1;
            ctx.cullY1 = popt->cullY1;
        }
    }
    DrawEntities(g, s.ents, s.blocks, ctx, AciColor(7), 1.0, 0);
    g.Restore(gs);
}

void PaintCadScenePrint(Gdiplus::Graphics& g, const CadScene& s, float zoom,
                        const CadPrintOptions& opt) {
    CullRect cull;
    const CullRect* cp = nullptr;
    if (opt.hasCull) {
        cull.x0 = std::min(opt.cullX0, opt.cullX1);
        cull.x1 = std::max(opt.cullX0, opt.cullX1);
        cull.y0 = std::min(opt.cullY0, opt.cullY1);
        cull.y1 = std::max(opt.cullY0, opt.cullY1);
        cp = &cull;
    }
    PaintCadSceneImpl(g, s, zoom, cp, nullptr, &opt);
}

void PaintCadScene(Gdiplus::Graphics& g, const CadScene& s, float zoom) {
    PaintCadSceneImpl(g, s, zoom, nullptr, nullptr);
}

void PaintCadSceneView(Gdiplus::Graphics& g, const CadScene& s, float zoom, double wx0, double wy0,
                       double wx1, double wy1, const std::atomic<bool>* cancel) {
    CullRect cull;
    cull.x0 = std::min(wx0, wx1);
    cull.x1 = std::max(wx0, wx1);
    cull.y0 = std::min(wy0, wy1);
    cull.y1 = std::max(wy0, wy1);
    PaintCadSceneImpl(g, s, zoom, &cull, cancel);
}

// ---------------- 测量吸附（边 / 端点 / 圆弧最近点） ----------------
namespace {

struct SnapCtx {
    double qx = 0, qy = 0, tol2 = 0;
    double best = 1e300, bx = 0, by = 0;
    bool found = false;

    void AddPoint(double x, double y) {
        double dx = x - qx, dy = y - qy;
        double d2 = dx * dx + dy * dy;
        if (d2 <= tol2 && d2 < best) {
            best = d2;
            bx = x;
            by = y;
            found = true;
        }
    }
    void AddSegment(double x1, double y1, double x2, double y2) {
        double vx = x2 - x1, vy = y2 - y1;
        double L2 = vx * vx + vy * vy;
        double t = 0;
        if (L2 > 1e-18) {
            t = ((qx - x1) * vx + (qy - y1) * vy) / L2;
            if (t < 0) t = 0;
            if (t > 1) t = 1;
        }
        AddPoint(x1 + t * vx, y1 + t * vy);
    }
};

void SnapTransformedPoly(SnapCtx& sc, const std::vector<Pt>& pts, bool closed, const Mat& m) {
    if (pts.size() < 2) return;
    Pt prev = Apply(m, pts[0].first, pts[0].second);
    for (size_t i = 1; i < pts.size(); ++i) {
        Pt cur = Apply(m, pts[i].first, pts[i].second);
        sc.AddSegment(prev.first, prev.second, cur.first, cur.second);
        prev = cur;
    }
    if (closed) {
        Pt cur = Apply(m, pts[0].first, pts[0].second);
        sc.AddSegment(prev.first, prev.second, cur.first, cur.second);
    }
}

void SnapEnts(const std::vector<Ent>& ents, const std::map<std::string, Block>& blocks,
              const std::map<std::string, LayerDef>& layers, const Mat& m, SnapCtx& sc, int depth) {
    if (depth > 16) return;
    for (size_t k = 0; k < ents.size(); ++k) {
        const Ent& e = ents[k];
        const std::string& t = e.type;
        if (t == "VERTEX" || t == "SEQEND" || t == "ENDBLK" || t == "BLOCK") continue;
        if (e.Int(60, 0) == 1) continue;
        if (t == "POLYLINE") {
            size_t next = k + 1;
            auto v = CollectPolylineVerts(ents, k + 1, &next);
            std::vector<Pt> pts;
            for (auto& p : v) pts.push_back({p.x, p.y});
            SnapTransformedPoly(sc, pts, (e.Int(70) & 1) != 0, m);
            k = next > 0 ? next - 1 : k;
            continue;
        }
        Color col;
        if (!ResolveColor(e, Color(255, 240, 240, 240), layers, col)) continue;
        if (t == "LINE") {
            Pt a = Apply(m, e.Num(10), e.Num(20));
            Pt b = Apply(m, e.Num(11), e.Num(21));
            sc.AddSegment(a.first, a.second, b.first, b.second);
        } else if (t == "LWPOLYLINE") {
            auto v = PolyVertices(e);
            bool closed = (e.Int(70) & 1) != 0;
            auto pts = FlattenPoly(v, closed, nullptr);
            SnapTransformedPoly(sc, pts, closed, m);
        } else if (t == "CIRCLE" || t == "ARC") {
            double cx = e.Num(10), cy = e.Num(20), r = e.Num(40);
            if (r <= 0) continue;
            double a0 = 0, a1 = 360.0;
            if (t == "ARC") {
                a0 = e.Num(50, 0.0);
                double b1 = e.Num(51, 360.0);
                double sweep = b1 - a0;
                while (sweep <= 0) sweep += 360.0;
                if (sweep > 360.0) sweep = 360.0;
                a1 = a0 + sweep;
            }
            int n = t == "CIRCLE" ? 72 : std::max(8, (int)ceil((a1 - a0) / 5.0));
            if (n > 180) n = 180;
            std::vector<Pt> pts;
            for (int i = 0; i <= n; ++i) {
                double a = (a0 + (a1 - a0) * i / n) * kPi / 180.0;
                pts.push_back({cx + r * cos(a), cy + r * sin(a)});
            }
            SnapTransformedPoly(sc, pts, false, m);
        } else if (t == "ELLIPSE") {
            double cx = e.Num(10), cy = e.Num(20);
            double mx = e.Num(11), my = e.Num(21);
            double ratio = e.Num(40, 1.0);
            double major = sqrt(mx * mx + my * my);
            if (major <= 1e-9) continue;
            double minor = major * ratio;
            double ang = atan2(my, mx);
            double p0 = e.Num(41, 0.0), p1 = e.Num(42, 2.0 * kPi);
            double sweep = p1 - p0;
            if (sweep <= 0) sweep += 2.0 * kPi;
            if (sweep > 2.0 * kPi) sweep = 2.0 * kPi;
            int n = std::max(16, (int)ceil(sweep / (kPi / 36.0)));
            if (n > 180) n = 180;
            std::vector<Pt> pts;
            for (int i = 0; i <= n; ++i) {
                double a = p0 + sweep * i / n;
                double lx = major * cos(a), ly = minor * sin(a);
                pts.push_back({cx + lx * cos(ang) - ly * sin(ang), cy + lx * sin(ang) + ly * cos(ang)});
            }
            SnapTransformedPoly(sc, pts, false, m);
        } else if (t == "SPLINE") {
            auto pts = FlattenSpline(e);
            SnapTransformedPoly(sc, pts, false, m);
        } else if (t == "SOLID" || t == "TRACE" || t == "3DFACE") {
            std::vector<Pt> pts{{e.Num(10), e.Num(20)}, {e.Num(11), e.Num(21)},
                                {e.Num(12), e.Num(22)}, {e.Num(13, e.Num(12)), e.Num(23, e.Num(22))}};
            SnapTransformedPoly(sc, pts, true, m);
        } else if (t == "LEADER") {
            std::vector<Pt> pts;
            bool haveX = false;
            double lx = 0;
            for (auto& c : e.codes) {
                if (c.code == 10) { lx = atof(c.value.c_str()); haveX = true; }
                else if (c.code == 20 && haveX) { pts.push_back({lx, atof(c.value.c_str())}); haveX = false; }
            }
            SnapTransformedPoly(sc, pts, false, m);
        } else if (t == "INSERT") {
            auto it = blocks.find(e.Str(2));
            if (it != blocks.end()) {
                int cols = std::max(1, std::min(64, e.Int(70, 1)));
                int rows = std::max(1, std::min(64, e.Int(71, 1)));
                double cs = e.Num(44), rs = e.Num(45);
                for (int r = 0; r < rows; ++r)
                    for (int c = 0; c < cols; ++c) {
                        Mat m2 = Mul(m, InsertMatrix(e, it->second, c * cs, r * rs));
                        SnapEnts(it->second.ents, blocks, layers, m2, sc, depth + 1);
                    }
            }
        } else if (t == "DIMENSION") {
            auto it = blocks.find(e.Str(2));
            if (it != blocks.end()) SnapEnts(it->second.ents, blocks, layers, m, sc, depth + 1);
        }
    }
}

}  // namespace

bool CadSceneSnap(const CadScene& scene, double wx, double wy, double tolWorld, double* outX, double* outY) {
    if (tolWorld <= 0) return false;
    SnapCtx sc;
    sc.qx = wx; sc.qy = wy;
    sc.tol2 = tolWorld * tolWorld;
    Mat ident;
    SnapEnts(scene.ents, scene.blocks, scene.layers, ident, sc, 0);
    if (!sc.found) return false;
    if (outX) *outX = sc.bx;
    if (outY) *outY = sc.by;
    return true;
}

bool RenderCadSceneToDib(const std::shared_ptr<CadScene>& scene, DIB32& out) {
    out = DIB32();
    if (!scene) return false;
    const int W = scene->baseW, H = scene->baseH;
    Bitmap bmp(W, H, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return false;
    {
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.Clear(Color(255, 0, 0, 0));
        g.TranslateTransform((REAL)(W / 2.0f), (REAL)(H / 2.0f));
        PaintCadScene(g, *scene, 1.0f);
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

bool DecodeDxfFile(const std::wstring& path, DIB32& out, int maxDim) {
    auto scene = LoadCadSceneFromDxf(path, maxDim);
    return RenderCadSceneToDib(scene, out);
}
