#include "dxf_renderer.h"
#include "dwg_plugin.h"

#include <windows.h>
#include <gdiplus.h>
#include <algorithm>
#include <cmath>
#include <memory>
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
            if (n == L'P' || n == L'p') { out.push_back(L'\n'); i++; continue; }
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
    double p5x = Quantile(xs, 0.05), p95x = Quantile(xs, 0.95);
    double p5y = Quantile(ys, 0.05), p95y = Quantile(ys, 0.95);
    double coreW = p95x - p5x, coreH = p95y - p5y;
    if (coreW <= 0) coreW = std::max(all.x1 - all.x0, 1.0);
    if (coreH <= 0) coreH = std::max(all.y1 - all.y0, 1.0);
    double loX = p5x - 0.6 * coreW, hiX = p95x + 0.6 * coreW;
    double loY = p5y - 0.6 * coreH, hiY = p95y + 0.6 * coreH;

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
               const Mat& m, Bounds& bb, int depth) {
    if (depth > 16) return;
    double ms = MatScale(m);
    for (size_t k = 0; k < ents.size(); ++k) {
        const Ent& e = ents[k];
        const std::string& t = e.type;
        EBox lb;
        auto addPt = [&](double x, double y) {
            auto p = Apply(m, x, y);
            lb.Add(p.first, p.second);
        };
        if (t == "LINE") {
            addPt(e.Num(10), e.Num(20));
            addPt(e.Num(11), e.Num(21));
        } else if (t == "CIRCLE" || t == "ARC") {
            auto c = Apply(m, e.Num(10), e.Num(20));
            double r = e.Num(40) * ms;
            lb.Add(c.first - r, c.second - r);
            lb.Add(c.first + r, c.second + r);
        } else if (t == "ELLIPSE") {
            auto c = Apply(m, e.Num(10), e.Num(20));
            double mx = e.Num(11), my = e.Num(21);
            double r = sqrt(mx * mx + my * my) * ms;
            lb.Add(c.first - r, c.second - r);
            lb.Add(c.first + r, c.second + r);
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
                        AccBounds(it->second.ents, blocks, m2, bb, depth + 1);
                    }
            }
        } else if (t == "DIMENSION") {
            std::string bn = e.Str(2);
            auto it = blocks.find(bn);
            if (it != blocks.end()) AccBounds(it->second.ents, blocks, m, bb, depth + 1);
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
};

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
    Font font(L"Microsoft YaHei UI", (REAL)hgt, FontStyleRegular, UnitPixel);
    SolidBrush br(col);
    GraphicsState gs = g.Save();
    g.TranslateTransform((REAL)x, (REAL)y);
    g.ScaleTransform(1.0f, -1.0f);
    if (std::fabs(rot) > 1e-6) g.RotateTransform((REAL)(-rot));
    g.DrawString(wt.c_str(), -1, &font, PointF(0.0f, (REAL)(-hgt * 0.8f)), &br);
    g.Restore(gs);
}

void DrawEntities(Graphics& g, const std::vector<Ent>& ents, const std::map<std::string, Block>& blocks,
                  DrawCtx& ctx, Color inherited, double curScale, int depth);

void DrawBlock(Graphics& g, const std::string& name, const std::map<std::string, Block>& blocks,
               DrawCtx& ctx, Color inherited, double curScale, int depth, Mat* extra = nullptr) {
    auto it = blocks.find(name);
    if (it == blocks.end() || depth > 16) return;
    if (extra) {
        GraphicsState gs = g.Save();
        Matrix gm((REAL)extra->a, (REAL)extra->b, (REAL)extra->c, (REAL)extra->d,
                  (REAL)extra->tx, (REAL)extra->ty);
        g.MultiplyTransform(&gm, MatrixOrderPrepend);
        DrawEntities(g, it->second.ents, blocks, ctx, inherited, curScale * MatScale(*extra), depth + 1);
        g.Restore(gs);
    } else {
        DrawEntities(g, it->second.ents, blocks, ctx, inherited, curScale, depth + 1);
    }
}

void DrawEntities(Graphics& g, const std::vector<Ent>& ents, const std::map<std::string, Block>& blocks,
                  DrawCtx& ctx, Color inherited, double curScale, int depth) {
    if (depth > 16) return;
    for (size_t k = 0; k < ents.size(); ++k) {
        if (++ctx.count > DrawCtx::kMaxCount) return;
        const Ent& e = ents[k];
        const std::string& t = e.type;
        if (t == "VERTEX" || t == "SEQEND" || t == "ENDBLK" || t == "BLOCK") continue;
        if (e.Int(60, 0) == 1) continue;  // 不可见图元
        static const std::map<std::string, LayerDef> kNoLayers;
        Color col;
        if (!ResolveColor(e, inherited, ctx.layers ? *ctx.layers : kNoLayers, col)) continue;
        double penWorld = 1.25 / std::max(1e-9, ctx.baseScale * curScale);
        if (penWorld < 1e-7) penWorld = 1e-7;
        Pen pen(col, (REAL)penWorld);
        pen.SetLineJoin(LineJoinRound);

        if (t == "LINE") {
            double lx1 = e.Num(10), ly1 = e.Num(20), lx2 = e.Num(11), ly2 = e.Num(21);
            if (depth == 0 && ctx.hasClip &&
                !SegTouchesBox(lx1, ly1, lx2, ly2, ctx.clipX0, ctx.clipY0, ctx.clipX1, ctx.clipY1))
                continue;
            g.DrawLine(&pen, (REAL)lx1, (REAL)ly1, (REAL)lx2, (REAL)ly2);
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
        } else if (t == "TEXT" || t == "ATTRIB") {
            DrawTextEnt(g, e, col, false);
        } else if (t == "MTEXT") {
            DrawTextEnt(g, e, col, true);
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
                        DrawBlock(g, bn, blocks, ctx, col, curScale * MatScale(m), depth + 1, &m);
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
}

}  // namespace

// ---------------- 公开矢量场景接口 ----------------

struct CadScene {
    std::vector<Ent> ents;
    std::map<std::string, Block> blocks;
    std::map<std::string, LayerDef> layers;
    double cx = 0, cy = 0;      // 世界坐标中心
    double spanX = 1, spanY = 1;
    double scale = 1;           // 世界单位 -> 基准像素
    int baseW = 1600, baseH = 1200;
};

static std::shared_ptr<CadScene> BuildCadScene(const std::vector<BYTE>& raw, int maxDim) {
    if (raw.size() < 16) return nullptr;
    std::string text((const char*)raw.data(), raw.size());
    std::vector<Code> pairs = ParsePairs(text);
    if (pairs.empty()) return nullptr;

    auto s = std::make_shared<CadScene>();
    s->ents = SectionPairs(pairs, "ENTITIES");
    s->blocks = ParseBlocks(pairs);
    s->layers = ParseLayers(pairs);

    Bounds rawb;
    Mat ident;
    AccBounds(s->ents, s->blocks, ident, rawb, 0);
    if (rawb.boxes.empty()) {
        auto it = s->blocks.find("*Model_Space");
        if (it != s->blocks.end()) AccBounds(it->second.ents, s->blocks, ident, rawb, 0);
    }
    if (rawb.boxes.empty()) return nullptr;
    // 用完整包围盒，保证外框、标注、边缘图元都显示出来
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

std::shared_ptr<CadScene> LoadCadSceneFromDxf(const std::wstring& dxfPath, int maxDim) {
    std::vector<BYTE> raw;
    if (!ReadWholeFile(dxfPath, raw)) return nullptr;
    return BuildCadScene(raw, maxDim);
}

std::shared_ptr<CadScene> LoadCadScene(const std::wstring& path, int maxDim) {
    std::wstring dxf = path;
    size_t dot = path.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    if (_wcsicmp(ext.c_str(), L".dwg") == 0) {
        dxf = ConvertDwgToDxf(path);
        if (dxf.empty()) return nullptr;
    }
    return LoadCadSceneFromDxf(dxf, maxDim);
}

void CadSceneInfo(const CadScene& scene, double* cx, double* cy, double* scale, int* w, int* h) {
    if (cx) *cx = scene.cx;
    if (cy) *cy = scene.cy;
    if (scale) *scale = scene.scale;
    if (w) *w = scene.baseW;
    if (h) *h = scene.baseH;
}

void PaintCadScene(Gdiplus::Graphics& g, const CadScene& s, float zoom) {
    if (zoom <= 0) zoom = 1.0f;
    GraphicsState gs = g.Save();
    g.ScaleTransform(zoom, zoom);
    g.TranslateTransform((REAL)(-s.baseW / 2.0f), (REAL)(-s.baseH / 2.0f));

    // CAD 黑色底
    SolidBrush bg(Color(255, 0, 0, 0));
    g.FillRectangle(&bg, 0.0f, 0.0f, (REAL)s.baseW, (REAL)s.baseH);

    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);

    g.TranslateTransform((REAL)(s.baseW / 2.0f), (REAL)(s.baseH / 2.0f));
    g.ScaleTransform((REAL)s.scale, (REAL)-s.scale);  // DXF 的 Y 轴朝上
    g.TranslateTransform((REAL)(-s.cx), (REAL)(-s.cy));

    DrawCtx ctx;
    ctx.g = &g;
    // 画笔宽度按“屏幕像素”恒定：基准缩放 * 当前倍率
    ctx.baseScale = s.scale * (double)zoom;
    ctx.blocks = &s.blocks;
    ctx.layers = &s.layers;
    ctx.maxRadius = std::max(s.spanX, s.spanY) * 3.0;
    ctx.hasClip = true;
    ctx.clipX0 = s.cx - s.spanX * 0.52;
    ctx.clipX1 = s.cx + s.spanX * 0.52;
    ctx.clipY0 = s.cy - s.spanY * 0.52;
    ctx.clipY1 = s.cy + s.spanY * 0.52;
    DrawEntities(g, s.ents, s.blocks, ctx, AciColor(7), 1.0, 0);
    g.Restore(gs);
}

bool DecodeDxfFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();
    auto scene = LoadCadSceneFromDxf(path, maxDim);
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
