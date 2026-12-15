#include "svg_renderer.h"

#include <windows.h>
#include <gdiplus.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

using namespace Gdiplus;

namespace {

bool IsSpace(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
}

// ---- data: URI（内联图片）----
// CorelDRAW 经 libcdr 出来的位图全是 `data:image/bmp;base64,...` 这种内联形式，
// 不认它就等于整页照片全丢。XNoda 那边靠 Qt 的 SVG 渲染顺带支持了，这边得自己解。

int Base64Value(wchar_t c) {
    if (c >= L'A' && c <= L'Z') return c - L'A';
    if (c >= L'a' && c <= L'z') return c - L'a' + 26;
    if (c >= L'0' && c <= L'9') return c - L'0' + 52;
    if (c == L'+') return 62;
    if (c == L'/') return 63;
    return -1;
}

bool DecodeBase64(const std::wstring& s, std::vector<BYTE>& out) {
    int acc = 0, bits = 0;
    for (wchar_t c : s) {
        if (c == L'=') break;
        int v = Base64Value(c);
        if (v < 0) continue;  // 换行/空白
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((BYTE)((acc >> bits) & 0xFF));
        }
    }
    return !out.empty();
}

Bitmap* BitmapFromBytes(const std::vector<BYTE>& bytes) {
    if (bytes.empty()) return nullptr;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!h) return nullptr;
    void* p = GlobalLock(h);
    if (!p) {
        GlobalFree(h);
        return nullptr;
    }
    memcpy(p, bytes.data(), bytes.size());
    GlobalUnlock(h);
    IStream* s = nullptr;
    if (FAILED(CreateStreamOnHGlobal(h, TRUE, &s)) || !s) {
        GlobalFree(h);
        return nullptr;
    }
    Bitmap* bmp = Bitmap::FromStream(s);
    s->Release();
    if (!bmp || bmp->GetLastStatus() != Ok) {
        delete bmp;
        return nullptr;
    }
    return bmp;
}

bool DecodeDataUri(const std::wstring& href, std::vector<BYTE>& out) {
    size_t comma = href.find(L',');
    if (comma == std::wstring::npos) return false;
    if (href.find(L";base64") == std::wstring::npos) return false;  // 只处理 base64
    return DecodeBase64(href.substr(comma + 1), out);
}

std::wstring Trim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && IsSpace(s[a])) ++a;
    while (b > a && IsSpace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::wstring> SplitList(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (c == L',' || IsSpace(c)) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

double ToD(const std::wstring& s, double def = 0.0) {
    if (s.empty()) return def;
    wchar_t* end = nullptr;
    double v = wcstod(s.c_str(), &end);
    if (end == s.c_str()) return def;
    return v;
}

double ParseLen(const std::wstring& raw, double refLen, double defVal) {
    std::wstring s = Trim(raw);
    if (s.empty()) return defVal;
    size_t i = 0;
    while (i < s.size() && (iswdigit(s[i]) || s[i] == L'.' || s[i] == L'-' || s[i] == L'+' ||
                            s[i] == L'e' || s[i] == L'E'))
        ++i;
    std::wstring num = s.substr(0, i);
    std::wstring unit = Trim(s.substr(i));
    double v = ToD(num, defVal);
    if (unit == L"%") return refLen > 0 ? v / 100.0 * refLen : v;
    if (unit == L"px" || unit.empty()) return v;
    if (unit == L"pt") return v * 96.0 / 72.0;
    if (unit == L"pc") return v * 16.0;
    if (unit == L"mm") return v * 96.0 / 25.4;
    if (unit == L"cm") return v * 96.0 / 2.54;
    if (unit == L"in") return v * 96.0;
    if (unit == L"em") return v * 16.0;
    if (unit == L"ex") return v * 8.0;
    return v;
}

struct NamedColor {
    const wchar_t* name;
    BYTE r, g, b;
};

const NamedColor kNamed[] = {
    {L"black", 0, 0, 0},           {L"white", 255, 255, 255},    {L"red", 255, 0, 0},
    {L"lime", 0, 255, 0},          {L"blue", 0, 0, 255},         {L"yellow", 255, 255, 0},
    {L"cyan", 0, 255, 255},        {L"aqua", 0, 255, 255},       {L"magenta", 255, 0, 255},
    {L"fuchsia", 255, 0, 255},     {L"silver", 192, 192, 192},   {L"gray", 128, 128, 128},
    {L"grey", 128, 128, 128},      {L"maroon", 128, 0, 0},       {L"olive", 128, 128, 0},
    {L"green", 0, 128, 0},         {L"purple", 128, 0, 128},     {L"teal", 0, 128, 128},
    {L"navy", 0, 0, 128},          {L"orange", 255, 165, 0},     {L"pink", 255, 192, 203},
    {L"brown", 165, 42, 42},       {L"gold", 255, 215, 0},       {L"indigo", 75, 0, 130},
    {L"violet", 238, 130, 238},    {L"darkgray", 169, 169, 169}, {L"darkgrey", 169, 169, 169},
    {L"lightgray", 211, 211, 211}, {L"lightgrey", 211, 211, 211},{L"dimgray", 105, 105, 105},
    {L"whitesmoke", 245, 245, 245},{L"beige", 245, 245, 220},    {L"ivory", 255, 255, 240},
    {L"khaki", 240, 230, 140},     {L"salmon", 250, 128, 114},   {L"coral", 255, 127, 80},
    {L"crimson", 220, 20, 60},     {L"tomato", 255, 99, 71},     {L"skyblue", 135, 206, 235},
    {L"steelblue", 70, 130, 180},  {L"royalblue", 65, 105, 225}, {L"dodgerblue", 30, 144, 255},
    {L"forestgreen", 34, 139, 34}, {L"seagreen", 46, 139, 87},   {L"darkgreen", 0, 100, 0},
    {L"darkblue", 0, 0, 139},      {L"darkred", 139, 0, 0},      {L"transparent", 0, 0, 0}};

struct Paint {
    enum Type { None, Solid, Ref } type = Solid;
    Color color = Color(255, 0, 0, 0);
    std::wstring ref;
};

struct Style {
    Paint fill;
    Paint stroke;
    float strokeWidth = 1.0f;
    float opacity = 1.0f;
    float fillOpacity = 1.0f;
    float strokeOpacity = 1.0f;
    int fillMode = FillModeWinding;
    std::wstring fontFamily = L"Segoe UI";
    float fontSize = 16.0f;
    int textAnchor = 0;
    bool visible = true;
};

struct Node {
    std::wstring tag;
    std::vector<std::pair<std::wstring, std::wstring>> attrs;
    std::vector<Node*> kids;
    std::wstring text;

    const std::wstring* A(const wchar_t* n) const {
        for (auto& kv : attrs)
            if (kv.first == n) return &kv.second;
        return nullptr;
    }
    std::wstring Get(const wchar_t* n, const wchar_t* def = L"") const {
        const std::wstring* v = A(n);
        return v ? *v : def;
    }
};

void FreeTree(Node* n) {
    if (!n) return;
    for (auto* k : n->kids) FreeTree(k);
    delete n;
}

Node* ParseXml(const std::wstring& s) {
    size_t i = 0;
    Node* root = nullptr;
    std::vector<Node*> stack;
    while (i < s.size()) {
        if (s[i] != L'<') {
            if (!stack.empty() && (stack.back()->tag == L"text" || stack.back()->tag == L"tspan")) {
                size_t e = s.find(L'<', i);
                if (e == std::wstring::npos) e = s.size();
                std::wstring t = s.substr(i, e - i);
                for (auto& c : t)
                    if (c == L'\n' || c == L'\r' || c == L'\t') c = L' ';
                stack.back()->text += t;
                i = e;
                continue;
            }
            ++i;
            continue;
        }
        if (s.compare(i, 4, L"<!--") == 0) {
            size_t e = s.find(L"-->", i);
            i = (e == std::wstring::npos) ? s.size() : e + 3;
            continue;
        }
        if (s.compare(i, 9, L"<![CDATA[") == 0) {
            size_t e = s.find(L"]]>", i);
            i = (e == std::wstring::npos) ? s.size() : e + 3;
            continue;
        }
        if (s.compare(i, 2, L"<!") == 0 || s.compare(i, 2, L"<?") == 0) {
            size_t e = s.find(L'>', i);
            i = (e == std::wstring::npos) ? s.size() : e + 1;
            continue;
        }
        if (s.compare(i, 2, L"</") == 0) {
            size_t e = s.find(L'>', i);
            std::wstring name = (e == std::wstring::npos) ? std::wstring()
                                                         : Trim(s.substr(i + 2, e - i - 2));
            // libcdr 生成的 SVG 常有孤立的结束标签（PowerClip 分组在开始标签之前
            // 就写了一个 </g>）。以前无论遇到什么都直接弹栈，会把 <svg> 自己弹掉，
            // 后面所有图元都挂在一棵接不回根上的子树上——整段内容渲染成空白
            // （北国风情画 152 段内容全是 alpha=0）。这里只在栈里确实找得到同名
            // 开始标签时才按它回退，找不到就忽略这个结束标签。
            if (!name.empty()) {
                size_t found = stack.size();
                for (size_t d = stack.size(); d > 0; --d) {
                    if (stack[d - 1]->tag == name) {
                        found = d - 1;
                        break;
                    }
                }
                if (found < stack.size()) {
                    while (stack.size() > found) stack.pop_back();
                }
            } else if (!stack.empty()) {
                stack.pop_back();
            }
            i = (e == std::wstring::npos) ? s.size() : e + 1;
            continue;
        }

        size_t j = i + 1;
        while (j < s.size() && !IsSpace(s[j]) && s[j] != L'>' && s[j] != L'/') ++j;
        Node* n = new Node();
        n->tag = s.substr(i + 1, j - i - 1);
        bool selfClose = false;

        while (j < s.size()) {
            while (j < s.size() && IsSpace(s[j])) ++j;
            if (j >= s.size()) break;
            if (s[j] == L'/') {
                selfClose = true;
                ++j;
                continue;
            }
            if (s[j] == L'>') {
                ++j;
                break;
            }
            size_t k = j;
            while (k < s.size() && s[k] != L'=' && !IsSpace(s[k]) && s[k] != L'>' && s[k] != L'/') ++k;
            std::wstring name = s.substr(j, k - j);
            std::wstring val;
            while (k < s.size() && IsSpace(s[k])) ++k;
            if (k < s.size() && s[k] == L'=') {
                ++k;
                while (k < s.size() && IsSpace(s[k])) ++k;
                if (k < s.size() && (s[k] == L'"' || s[k] == L'\'')) {
                    wchar_t q = s[k++];
                    size_t e = s.find(q, k);
                    if (e == std::wstring::npos) e = s.size();
                    val = s.substr(k, e - k);
                    k = e + 1;
                } else {
                    size_t e = k;
                    while (e < s.size() && !IsSpace(s[e]) && s[e] != L'>' && s[e] != L'/') ++e;
                    val = s.substr(k, e - k);
                    k = e;
                }
            }
            if (!name.empty()) n->attrs.push_back({name, val});
            j = k;
        }

        if (!stack.empty())
            stack.back()->kids.push_back(n);
        else if (!root)
            root = n;
        if (!selfClose) stack.push_back(n);
        i = j;
    }
    return root;
}

void ParseColor(const std::wstring& raw, Paint& p) {
    std::wstring s = Trim(raw);
    if (s.empty() || s == L"none" || s == L"transparent" || s == L"inherit") {
        p.type = Paint::None;
        return;
    }
    if (s.size() > 6 && s.compare(0, 5, L"url(#") == 0 && s.back() == L')') {
        p.type = Paint::Ref;
        p.ref = s.substr(5, s.size() - 6);
        return;
    }
    p.type = Paint::Solid;
    auto hex = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return 0;
    };
    if (s[0] == L'#') {
        std::wstring h = s.substr(1);
        if (h.size() == 3) {
            p.color = Color(255, (BYTE)(hex(h[0]) * 17), (BYTE)(hex(h[1]) * 17), (BYTE)(hex(h[2]) * 17));
            return;
        }
        if (h.size() >= 6) {
            p.color = Color(255, (BYTE)(hex(h[0]) * 16 + hex(h[1])), (BYTE)(hex(h[2]) * 16 + hex(h[3])),
                            (BYTE)(hex(h[4]) * 16 + hex(h[5])));
            return;
        }
    }
    if (s.compare(0, 4, L"rgb(") == 0 || s.compare(0, 5, L"rgba(") == 0) {
        size_t lp = s.find(L'(');
        size_t rp = s.rfind(L')');
        std::vector<std::wstring> parts =
            SplitList(s.substr(lp + 1, rp == std::wstring::npos ? std::wstring::npos : rp - lp - 1));
        if (parts.size() >= 3) {
            int r = (int)ToD(parts[0]);
            int g = (int)ToD(parts[1]);
            int b = (int)ToD(parts[2]);
            int a = parts.size() >= 4 ? (int)(ToD(parts[3]) * 255.0) : 255;
            p.color = Color((BYTE)std::max(0, std::min(255, a)), (BYTE)std::max(0, std::min(255, r)),
                            (BYTE)std::max(0, std::min(255, g)), (BYTE)std::max(0, std::min(255, b)));
            return;
        }
    }
    std::wstring low;
    for (wchar_t c : s) low.push_back((wchar_t)towlower(c));
    for (auto& nc : kNamed) {
        if (low == nc.name) {
            p.color = Color(255, nc.r, nc.g, nc.b);
            return;
        }
    }
    p.color = Color(255, 128, 128, 128);
}

void ApplyDecl(Style& st, const std::wstring& key, const std::wstring& val) {
    std::wstring k = Trim(key), v = Trim(val);
    if (k.empty()) return;
    if (k == L"fill") ParseColor(v, st.fill);
    else if (k == L"stroke") ParseColor(v, st.stroke);
    else if (k == L"stroke-width") st.strokeWidth = (float)ParseLen(v, 0, 1);
    else if (k == L"opacity") st.opacity = (float)std::max(0.0, std::min(1.0, ToD(v, 1)));
    else if (k == L"fill-opacity") st.fillOpacity = (float)std::max(0.0, std::min(1.0, ToD(v, 1)));
    else if (k == L"stroke-opacity") st.strokeOpacity = (float)std::max(0.0, std::min(1.0, ToD(v, 1)));
    else if (k == L"fill-rule") st.fillMode = (v == L"evenodd") ? FillModeAlternate : FillModeWinding;
    else if (k == L"font-family") st.fontFamily = v;
    else if (k == L"font-size") st.fontSize = (float)ParseLen(v, 16, 16);
    else if (k == L"text-anchor") st.textAnchor = (v == L"middle") ? 1 : (v == L"end" ? 2 : 0);
    else if (k == L"display" && v == L"none") st.visible = false;
    else if (k == L"visibility" && v == L"hidden") st.visible = false;
}

Style ResolveStyle(const Node* n, Style st) {
    for (auto& kv : n->attrs)
        if (kv.first != L"style" && kv.first != L"class" && kv.first != L"id")
            ApplyDecl(st, kv.first, kv.second);
    const std::wstring* styleAttr = n->A(L"style");
    if (styleAttr) {
        std::wstring cur;
        auto flush = [&]() {
            size_t cpos = cur.find(L':');
            if (cpos != std::wstring::npos) ApplyDecl(st, cur.substr(0, cpos), cur.substr(cpos + 1));
            cur.clear();
        };
        for (wchar_t c : *styleAttr) {
            if (c == L';') flush();
            else cur.push_back(c);
        }
        flush();
    }
    return st;
}

// MinGW 版 GDI+ 头把 Matrix 的拷贝构造/赋值声明成了 private，所以这里用自建 6 参数矩阵，
// 只在真正下发给 Graphics 时临时构造一个 Gdiplus::Matrix。
struct Mat {
    REAL a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;

    static Mat Translate(REAL tx, REAL ty) {
        Mat m;
        m.e = tx;
        m.f = ty;
        return m;
    }
    static Mat Scale(REAL sx, REAL sy) {
        Mat m;
        m.a = sx;
        m.d = sy;
        return m;
    }
    static Mat Rotate(REAL deg) {
        REAL r = deg * 3.14159265358979f / 180.0f;
        Mat m;
        m.a = cosf(r);
        m.b = sinf(r);
        m.c = -sinf(r);
        m.d = cosf(r);
        return m;
    }
    // 行向量约定：p' = p * M。返回「先 A 后 B」的复合矩阵
    static Mat Compose(const Mat& A, const Mat& B) {
        Mat r;
        r.a = A.a * B.a + A.b * B.c;
        r.b = A.a * B.b + A.b * B.d;
        r.c = A.c * B.a + A.d * B.c;
        r.d = A.c * B.b + A.d * B.d;
        r.e = A.e * B.a + A.f * B.c + B.e;
        r.f = A.e * B.b + A.f * B.d + B.f;
        return r;
    }
    Matrix ToGdip() { return Matrix(a, b, c, d, e, f); }
};

Mat ParseTransform(const std::wstring& t) {
    Mat m;
    size_t i = 0;
    while (i < t.size()) {
        while (i < t.size() && (IsSpace(t[i]) || t[i] == L',')) ++i;
        size_t s = i;
        while (i < t.size() && (iswalpha(t[i]) || t[i] == L'_')) ++i;
        std::wstring name = t.substr(s, i - s);
        if (name.empty()) break;
        while (i < t.size() && IsSpace(t[i])) ++i;
        if (i >= t.size() || t[i] != L'(') break;
        size_t close = t.find(L')', i);
        if (close == std::wstring::npos) break;
        std::vector<std::wstring> args = SplitList(t.substr(i + 1, close - i - 1));
        i = close + 1;

        std::vector<double> a;
        for (auto& s2 : args) a.push_back(ToD(s2));

        Mat local;
        if (name == L"translate" && !a.empty()) {
            local = Mat::Translate((REAL)a[0], (REAL)(a.size() > 1 ? a[1] : 0.0));
        } else if (name == L"scale" && !a.empty()) {
            local = Mat::Scale((REAL)a[0], (REAL)(a.size() > 1 ? a[1] : a[0]));
        } else if (name == L"rotate" && !a.empty()) {
            if (a.size() >= 3) {
                Mat up = Mat::Translate((REAL)a[1], (REAL)a[2]);
                Mat rot = Mat::Rotate((REAL)a[0]);
                Mat down = Mat::Translate((REAL)-a[1], (REAL)-a[2]);
                local = Mat::Compose(up, Mat::Compose(rot, down));
            } else {
                local = Mat::Rotate((REAL)a[0]);
            }
        } else if (name == L"matrix" && a.size() >= 6) {
            local.a = (REAL)a[0];
            local.b = (REAL)a[1];
            local.c = (REAL)a[2];
            local.d = (REAL)a[3];
            local.e = (REAL)a[4];
            local.f = (REAL)a[5];
        } else if (name == L"skewX" && !a.empty()) {
            local.c = (REAL)tan(a[0] * 3.14159265 / 180.0);
        } else if (name == L"skewY" && !a.empty()) {
            local.b = (REAL)tan(a[0] * 3.14159265 / 180.0);
        }
        m = Mat::Compose(m, local);  // SVG 变换列表按书写顺序依次作用于图形
    }
    return m;
}

struct PathReader {
    const std::wstring& s;
    size_t i = 0;
    explicit PathReader(const std::wstring& str) : s(str) {}
    void SkipSep() {
        while (i < s.size() && (IsSpace(s[i]) || s[i] == L',')) ++i;
    }
    bool HasNumber() {
        SkipSep();
        if (i >= s.size()) return false;
        wchar_t c = s[i];
        return iswdigit(c) || c == L'-' || c == L'+' || c == L'.';
    }
    double Num() {
        SkipSep();
        wchar_t* end = nullptr;
        double v = wcstod(s.c_str() + i, &end);
        if (end == s.c_str() + i) {
            ++i;
            return 0;
        }
        i = (size_t)(end - s.c_str());
        return v;
    }
    wchar_t Peek() {
        SkipSep();
        return i < s.size() ? s[i] : L'\0';
    }
    bool More() {
        SkipSep();
        return i < s.size();
    }
};

void ArcTo(GraphicsPath& p, double x1, double y1, double rx, double ry, double phiDeg, bool largeArc,
           bool sweep, double x2, double y2) {
    if (rx == 0 || ry == 0) {
        p.AddLine((REAL)x1, (REAL)y1, (REAL)x2, (REAL)y2);
        return;
    }
    double phi = phiDeg * 3.14159265358979 / 180.0;
    double dx2 = (x1 - x2) / 2.0, dy2 = (y1 - y2) / 2.0;
    double x1p = cos(phi) * dx2 + sin(phi) * dy2;
    double y1p = -sin(phi) * dx2 + cos(phi) * dy2;
    rx = fabs(rx);
    ry = fabs(ry);
    double lambda = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lambda > 1) {
        double sq = sqrt(lambda);
        rx *= sq;
        ry *= sq;
    }
    double sign = (largeArc != sweep) ? 1.0 : -1.0;
    double num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
    double den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    double coef = den == 0 ? 0 : sign * sqrt(std::max(0.0, num / den));
    double cxp = coef * rx * y1p / ry;
    double cyp = -coef * ry * x1p / rx;
    double cx = cos(phi) * cxp - sin(phi) * cyp + (x1 + x2) / 2.0;
    double cy = sin(phi) * cxp + cos(phi) * cyp + (y1 + y2) / 2.0;

    auto angle = [](double ux, double uy, double vx, double vy) {
        double dot = ux * vx + uy * vy;
        double len = sqrt(ux * ux + uy * uy) * sqrt(vx * vx + vy * vy);
        double a = acos(std::max(-1.0, std::min(1.0, len == 0 ? 1.0 : dot / len)));
        if (ux * vy - uy * vx < 0) a = -a;
        return a;
    };
    double theta1 = angle(1, 0, (x1p - cxp) / rx, (y1p - cyp) / ry);
    double dtheta = angle((x1p - cxp) / rx, (y1p - cyp) / ry, (-x1p - cxp) / rx, (-y1p - cyp) / ry);
    if (!sweep && dtheta > 0) dtheta -= 2 * 3.14159265358979;
    if (sweep && dtheta < 0) dtheta += 2 * 3.14159265358979;

    int segs = (int)ceil(fabs(dtheta) / (3.14159265358979 / 2.0));
    if (segs < 1) segs = 1;
    double delta = dtheta / segs;
    double t = 4.0 / 3.0 * tan(delta / 4.0);

    double curX = x1, curY = y1;
    for (int k = 0; k < segs; ++k) {
        double a1 = theta1 + k * delta;
        double a2 = a1 + delta;
        double cos1 = cos(a1), sin1 = sin(a1), cos2 = cos(a2), sin2 = sin(a2);
        double e1x = cx + rx * cos1 * cos(phi) - ry * sin1 * sin(phi);
        double e1y = cy + rx * cos1 * sin(phi) + ry * sin1 * cos(phi);
        double e2x = cx + rx * cos2 * cos(phi) - ry * sin2 * sin(phi);
        double e2y = cy + rx * cos2 * sin(phi) + ry * sin2 * cos(phi);
        double d1x = -rx * sin1 * cos(phi) - ry * cos1 * sin(phi);
        double d1y = -rx * sin1 * sin(phi) + ry * cos1 * cos(phi);
        double d2x = -rx * sin2 * cos(phi) - ry * cos2 * sin(phi);
        double d2y = -rx * sin2 * sin(phi) + ry * cos2 * cos(phi);
        p.AddBezier((REAL)curX, (REAL)curY, (REAL)(e1x + t * d1x), (REAL)(e1y + t * d1y),
                    (REAL)(e2x - t * d2x), (REAL)(e2y - t * d2y), (REAL)e2x, (REAL)e2y);
        curX = e2x;
        curY = e2y;
    }
}

void BuildPath(const std::wstring& d, GraphicsPath& p) {
    PathReader r(d);
    double cx = 0, cy = 0, sx = 0, sy = 0;
    double lastCx = 0, lastCy = 0;
    wchar_t lastCmd = 0;
    while (r.More()) {
        wchar_t c = r.Peek();
        if (!iswalpha(c)) {
            ++r.i;
            continue;
        }
        r.i++;
        bool rel = iswlower(c);
        wchar_t cmd = (wchar_t)towupper(c);

        switch (cmd) {
            case L'M': {
                double x = r.Num(), y = r.Num();
                if (rel) { x += cx; y += cy; }
                p.StartFigure();
                cx = sx = x;
                cy = sy = y;
                while (r.HasNumber()) {
                    double nx = r.Num(), ny = r.Num();
                    if (rel) { nx += cx; ny += cy; }
                    p.AddLine((REAL)cx, (REAL)cy, (REAL)nx, (REAL)ny);
                    cx = nx;
                    cy = ny;
                }
                lastCmd = L'L';
                break;
            }
            case L'L': {
                while (r.HasNumber()) {
                    double x = r.Num(), y = r.Num();
                    if (rel) { x += cx; y += cy; }
                    p.AddLine((REAL)cx, (REAL)cy, (REAL)x, (REAL)y);
                    cx = x;
                    cy = y;
                }
                lastCmd = L'L';
                break;
            }
            case L'H': {
                while (r.HasNumber()) {
                    double x = r.Num();
                    if (rel) x += cx;
                    p.AddLine((REAL)cx, (REAL)cy, (REAL)x, (REAL)cy);
                    cx = x;
                }
                lastCmd = L'H';
                break;
            }
            case L'V': {
                while (r.HasNumber()) {
                    double y = r.Num();
                    if (rel) y += cy;
                    p.AddLine((REAL)cx, (REAL)cy, (REAL)cx, (REAL)y);
                    cy = y;
                }
                lastCmd = L'V';
                break;
            }
            case L'C': {
                while (r.HasNumber()) {
                    double x1 = r.Num(), y1 = r.Num(), x2 = r.Num(), y2 = r.Num(), x = r.Num(),
                           y = r.Num();
                    if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy; }
                    p.AddBezier((REAL)cx, (REAL)cy, (REAL)x1, (REAL)y1, (REAL)x2, (REAL)y2, (REAL)x,
                                (REAL)y);
                    lastCx = x2;
                    lastCy = y2;
                    cx = x;
                    cy = y;
                }
                lastCmd = L'C';
                break;
            }
            case L'S': {
                while (r.HasNumber()) {
                    double x2 = r.Num(), y2 = r.Num(), x = r.Num(), y = r.Num();
                    if (rel) { x2 += cx; y2 += cy; x += cx; y += cy; }
                    double x1 = cx, y1 = cy;
                    if (lastCmd == L'C' || lastCmd == L'S') {
                        x1 = 2 * cx - lastCx;
                        y1 = 2 * cy - lastCy;
                    }
                    p.AddBezier((REAL)cx, (REAL)cy, (REAL)x1, (REAL)y1, (REAL)x2, (REAL)y2, (REAL)x,
                                (REAL)y);
                    lastCx = x2;
                    lastCy = y2;
                    cx = x;
                    cy = y;
                }
                lastCmd = L'S';
                break;
            }
            case L'Q': {
                while (r.HasNumber()) {
                    double qx = r.Num(), qy = r.Num(), x = r.Num(), y = r.Num();
                    if (rel) { qx += cx; qy += cy; x += cx; y += cy; }
                    double c1x = cx + 2.0 / 3.0 * (qx - cx), c1y = cy + 2.0 / 3.0 * (qy - cy);
                    double c2x = x + 2.0 / 3.0 * (qx - x), c2y = y + 2.0 / 3.0 * (qy - y);
                    p.AddBezier((REAL)cx, (REAL)cy, (REAL)c1x, (REAL)c1y, (REAL)c2x, (REAL)c2y, (REAL)x,
                                (REAL)y);
                    lastCx = qx;
                    lastCy = qy;
                    cx = x;
                    cy = y;
                }
                lastCmd = L'Q';
                break;
            }
            case L'T': {
                while (r.HasNumber()) {
                    double x = r.Num(), y = r.Num();
                    if (rel) { x += cx; y += cy; }
                    double qx = cx, qy = cy;
                    if (lastCmd == L'Q' || lastCmd == L'T') {
                        qx = 2 * cx - lastCx;
                        qy = 2 * cy - lastCy;
                    }
                    double c1x = cx + 2.0 / 3.0 * (qx - cx), c1y = cy + 2.0 / 3.0 * (qy - cy);
                    double c2x = x + 2.0 / 3.0 * (qx - x), c2y = y + 2.0 / 3.0 * (qy - y);
                    p.AddBezier((REAL)cx, (REAL)cy, (REAL)c1x, (REAL)c1y, (REAL)c2x, (REAL)c2y, (REAL)x,
                                (REAL)y);
                    lastCx = qx;
                    lastCy = qy;
                    cx = x;
                    cy = y;
                }
                lastCmd = L'T';
                break;
            }
            case L'A': {
                while (r.HasNumber()) {
                    double rx = r.Num(), ry = r.Num(), rot = r.Num();
                    bool large = r.Num() != 0;
                    bool sweep = r.Num() != 0;
                    double x = r.Num(), y = r.Num();
                    if (rel) { x += cx; y += cy; }
                    ArcTo(p, cx, cy, rx, ry, rot, large, sweep, x, y);
                    cx = x;
                    cy = y;
                }
                lastCmd = L'A';
                break;
            }
            case L'Z': {
                p.CloseFigure();
                cx = sx;
                cy = sy;
                lastCmd = L'Z';
                break;
            }
            default:
                break;
        }
    }
}

class Renderer {
public:
    explicit Renderer(Graphics& g) : g_(g) {}

    std::map<std::wstring, Node*> ids;

    void CollectIds(Node* n) {
        if (!n) return;
        const std::wstring* id = n->A(L"id");
        if (id && !id->empty()) ids[*id] = n;
        for (auto* k : n->kids) CollectIds(k);
    }

    void Render(Node* n, Style st, const Mat& parent, float alpha) {
        if (!n) return;
        st = ResolveStyle(n, st);
        if (!st.visible) return;

        Mat m;
        const std::wstring* tr = n->A(L"transform");
        if (tr) {
            m = Mat::Compose(ParseTransform(*tr), parent);
        } else {
            m = parent;
        }

        float a = alpha * st.opacity;
        if (a <= 0.001f) return;

        const std::wstring& tag = n->tag;
        if (tag == L"svg" || tag == L"g" || tag == L"a") {
            GraphicsState gs = 0;
            bool clipped = false;
            const std::wstring* cp = n->A(L"clip-path");
            if (cp && cp->size() > 6 && cp->compare(0, 5, L"url(#") == 0) {
                auto it = ids.find(cp->substr(5, cp->size() - 6));
                if (it != ids.end()) {
                    GraphicsPath cpPath;
                    BuildClipPath(it->second, cpPath);
                    if (cpPath.GetPointCount() > 0) {
                        gs = g_.Save();
                        SetXform(g_, m);
                        g_.SetClip(&cpPath, CombineModeIntersect);
                        clipped = true;
                    }
                }
            }
            for (auto* k : n->kids) Render(k, st, m, a);
            if (clipped) g_.Restore(gs);
            return;
        }
        if (tag == L"defs" || tag == L"symbol" || tag == L"clipPath" || tag == L"mask" ||
            tag == L"style" || tag == L"title" || tag == L"desc" || tag == L"metadata" ||
            tag == L"linearGradient" || tag == L"radialGradient")
            return;

        if (tag == L"use") {
            std::wstring href = n->Get(L"href");
            if (href.empty()) href = n->Get(L"xlink:href");
            if (href.size() > 1 && href[0] == L'#') {
                auto it = ids.find(href.substr(1));
                if (it != ids.end()) {
                    double ux = ParseLen(n->Get(L"x"), 0, 0);
                    double uy = ParseLen(n->Get(L"y"), 0, 0);
                    Mat mm = Mat::Compose(Mat::Translate((REAL)ux, (REAL)uy), m);
                    Render(it->second, st, mm, a);
                }
            }
            return;
        }
        if (tag == L"text" || tag == L"tspan") {
            DrawText(n, st, m, a);
            return;
        }

        GraphicsPath path;
        bool hasGeom = false;

        if (tag == L"path") {
            std::wstring d = n->Get(L"d");
            if (!d.empty()) {
                BuildPath(d, path);
                hasGeom = true;
            }
        } else if (tag == L"rect") {
            double x = ParseLen(n->Get(L"x"), 0, 0), y = ParseLen(n->Get(L"y"), 0, 0);
            double w = ParseLen(n->Get(L"width"), 0, 0), h = ParseLen(n->Get(L"height"), 0, 0);
            if (w > 0 && h > 0) {
                double rx = ParseLen(n->Get(L"rx"), w / 2, 0);
                double ry = ParseLen(n->Get(L"ry"), h / 2, 0);
                if (rx <= 0 && ry > 0) rx = ry;
                if (ry <= 0 && rx > 0) ry = rx;
                if (rx > 0 && ry > 0) {
                    rx = std::min(rx, w / 2);
                    ry = std::min(ry, h / 2);
                    path.AddArc((REAL)x, (REAL)y, (REAL)(rx * 2), (REAL)(ry * 2), 180.0f, 90.0f);
                    path.AddArc((REAL)(x + w - rx * 2), (REAL)y, (REAL)(rx * 2), (REAL)(ry * 2), 270.0f,
                                90.0f);
                    path.AddArc((REAL)(x + w - rx * 2), (REAL)(y + h - ry * 2), (REAL)(rx * 2),
                                (REAL)(ry * 2), 0.0f, 90.0f);
                    path.AddArc((REAL)x, (REAL)(y + h - ry * 2), (REAL)(rx * 2), (REAL)(ry * 2), 90.0f,
                                90.0f);
                    path.CloseFigure();
                } else {
                    path.AddRectangle(RectF((REAL)x, (REAL)y, (REAL)w, (REAL)h));
                }
                hasGeom = true;
            }
        } else if (tag == L"circle") {
            double cx = ParseLen(n->Get(L"cx"), 0, 0), cy = ParseLen(n->Get(L"cy"), 0, 0);
            double r = ParseLen(n->Get(L"r"), 0, 0);
            if (r > 0) {
                path.AddEllipse((REAL)(cx - r), (REAL)(cy - r), (REAL)(r * 2), (REAL)(r * 2));
                hasGeom = true;
            }
        } else if (tag == L"ellipse") {
            double cx = ParseLen(n->Get(L"cx"), 0, 0), cy = ParseLen(n->Get(L"cy"), 0, 0);
            double rx = ParseLen(n->Get(L"rx"), 0, 0), ry = ParseLen(n->Get(L"ry"), 0, 0);
            if (rx > 0 && ry > 0) {
                path.AddEllipse((REAL)(cx - rx), (REAL)(cy - ry), (REAL)(rx * 2), (REAL)(ry * 2));
                hasGeom = true;
            }
        } else if (tag == L"line") {
            double x1 = ParseLen(n->Get(L"x1"), 0, 0), y1 = ParseLen(n->Get(L"y1"), 0, 0);
            double x2 = ParseLen(n->Get(L"x2"), 0, 0), y2 = ParseLen(n->Get(L"y2"), 0, 0);
            path.AddLine((REAL)x1, (REAL)y1, (REAL)x2, (REAL)y2);
            hasGeom = true;
            st.fill.type = Paint::None;
        } else if (tag == L"polyline" || tag == L"polygon") {
            std::vector<std::wstring> pts = SplitList(n->Get(L"points"));
            if (pts.size() >= 4) {
                std::vector<PointF> v;
                for (size_t i = 0; i + 1 < pts.size(); i += 2)
                    v.push_back(PointF((REAL)ToD(pts[i]), (REAL)ToD(pts[i + 1])));
                if (v.size() >= 2) {
                    if (tag == L"polygon")
                        path.AddPolygon(v.data(), (INT)v.size());
                    else
                        path.AddLines(v.data(), (INT)v.size());
                    hasGeom = true;
                }
            }
            if (tag == L"polyline") st.fill.type = Paint::None;
        } else if (tag == L"image") {
            DrawImageNode(n, m, a);
            return;
        }

        if (!hasGeom) return;

        GraphicsState gs = g_.Save();
        SetXform(g_, m);

        const std::wstring* clip = n->A(L"clip-path");
        if (clip && clip->size() > 6 && clip->compare(0, 5, L"url(#") == 0) {
            std::wstring cid = clip->substr(5, clip->size() - 6);
            auto it = ids.find(cid);
            if (it != ids.end()) {
                GraphicsPath cp;
                BuildClipPath(it->second, cp);
                if (cp.GetPointCount() > 0) g_.SetClip(&cp, CombineModeIntersect);
            }
        }

        path.SetFillMode((FillMode)st.fillMode);

        RectF bounds;
        path.GetBounds(&bounds);

        if (st.fill.type != Paint::None) {
            Brush* br = MakeBrush(st.fill, bounds, st.fillOpacity * a);
            if (br) {
                g_.FillPath(br, &path);
                delete br;
            }
        }
        if (st.stroke.type != Paint::None && st.strokeWidth > 0) {
            Pen pen(Color(255, 255, 0, 0), st.strokeWidth);
            Brush* br = MakeBrush(st.stroke, bounds, st.strokeOpacity * a);
            if (br) {
                pen.SetBrush(br);
                delete br;
            }
            pen.SetLineJoin(LineJoinRound);
            pen.SetStartCap(LineCapRound);
            pen.SetEndCap(LineCapRound);
            g_.DrawPath(&pen, &path);
        }

        g_.Restore(gs);
    }

private:
    static void SetXform(Graphics& g, const Mat& m) {
        Matrix gm(m.a, m.b, m.c, m.d, m.e, m.f);
        g.SetTransform(&gm);
    }

    static void BuildClipPath(Node* clip, GraphicsPath& out) {
        if (!clip) return;
        for (auto* k : clip->kids) {
            if (k->tag == L"rect") {
                double x = ParseLen(k->Get(L"x"), 0, 0), y = ParseLen(k->Get(L"y"), 0, 0);
                double w = ParseLen(k->Get(L"width"), 0, 0), h = ParseLen(k->Get(L"height"), 0, 0);
                if (w > 0 && h > 0) out.AddRectangle(RectF((REAL)x, (REAL)y, (REAL)w, (REAL)h));
            } else if (k->tag == L"circle") {
                double cx = ParseLen(k->Get(L"cx"), 0, 0), cy = ParseLen(k->Get(L"cy"), 0, 0);
                double r = ParseLen(k->Get(L"r"), 0, 0);
                if (r > 0) out.AddEllipse((REAL)(cx - r), (REAL)(cy - r), (REAL)(r * 2), (REAL)(r * 2));
            } else if (k->tag == L"ellipse") {
                double cx = ParseLen(k->Get(L"cx"), 0, 0), cy = ParseLen(k->Get(L"cy"), 0, 0);
                double rx = ParseLen(k->Get(L"rx"), 0, 0), ry = ParseLen(k->Get(L"ry"), 0, 0);
                if (rx > 0 && ry > 0)
                    out.AddEllipse((REAL)(cx - rx), (REAL)(cy - ry), (REAL)(rx * 2), (REAL)(ry * 2));
            } else if (k->tag == L"path") {
                BuildPath(k->Get(L"d"), out);
            }
        }
    }

    Brush* MakeBrush(const Paint& p, const RectF& b, float alpha) {
        if (p.type == Paint::Solid) {
            Color c = p.color;
            BYTE a = (BYTE)std::max(0.0f, std::min(255.0f, c.GetA() * alpha));
            return new SolidBrush(Color(a, c.GetR(), c.GetG(), c.GetB()));
        }
        if (p.type != Paint::Ref) return nullptr;
        auto it = ids.find(p.ref);
        if (it == ids.end()) return new SolidBrush(Color((BYTE)(255 * alpha), 0, 0, 0));
        Node* gn = it->second;
        bool radial = gn->tag == L"radialGradient";
        if (gn->tag != L"linearGradient" && !radial)
            return new SolidBrush(Color((BYTE)(255 * alpha), 128, 128, 128));

        std::vector<std::pair<double, Color>> stops;
        // Corel 导出的 SVG 里渐变常用「xlink:href 继承」写法：grad2 只写方向，色标全在
        // grad1 里。以前只看自己的 <stop>，取不到色标就当黑色画，整片图案变黑。
        Node* stopSrc = gn;
        for (int depth = 0; depth < 6 && stopSrc; ++depth) {
            bool has = false;
            for (auto* k : stopSrc->kids)
                if (k->tag == L"stop") { has = true; break; }
            if (has) break;
            std::wstring href = stopSrc->Get(L"xlink:href", L"");
            if (href.empty()) href = stopSrc->Get(L"href", L"");
            if (href.empty() || href[0] != L'#') { stopSrc = nullptr; break; }
            auto hi = ids.find(href.substr(1));
            stopSrc = (hi == ids.end()) ? nullptr : hi->second;
        }
        if (stopSrc) {
            for (auto* k : stopSrc->kids) {
                if (k->tag != L"stop") continue;
                std::wstring off = k->Get(L"offset", L"0");
                double o = ToD(off);
                if (!off.empty() && off.back() == L'%') o /= 100.0;
                Paint pp;
                ParseColor(k->Get(L"stop-color", L"black"), pp);
                Color c = pp.color;
                double so = ToD(k->Get(L"stop-opacity", L"1"), 1);
                BYTE aa = (BYTE)std::max(0.0f, std::min(255.0f, c.GetA() * (float)so * alpha));
                stops.push_back({o, Color(aa, c.GetR(), c.GetG(), c.GetB())});
            }
        }
        if (stops.empty()) return new SolidBrush(Color((BYTE)(255 * alpha), 0, 0, 0));
        std::sort(stops.begin(), stops.end(),
                  [](const std::pair<double, Color>& x, const std::pair<double, Color>& y) {
                      return x.first < y.first;
                  });

        bool userSpace = gn->Get(L"gradientUnits") == L"userSpaceOnUse";
        auto coord = [&](const wchar_t* name, double def, bool isX) -> double {
            const std::wstring* v = gn->A(name);
            double val = v ? ToD(*v) : def;
            if (userSpace) return val;
            return isX ? b.X + val * b.Width : b.Y + val * b.Height;
        };

        if (!radial) {
            float x1 = (float)coord(L"x1", 0, true), y1 = (float)coord(L"y1", 0, false);
            float x2 = (float)coord(L"x2", 1, true), y2 = (float)coord(L"y2", 0, false);
            if (fabs(x2 - x1) < 0.01f && fabs(y2 - y1) < 0.01f) x2 = x1 + 1.0f;
            auto* br = new LinearGradientBrush(PointF(x1, y1), PointF(x2, y2), stops.front().second,
                                               stops.back().second);
            br->SetWrapMode(WrapModeTileFlipXY);
            std::vector<Color> colors;
            std::vector<REAL> pos;
            for (auto& s : stops) {
                colors.push_back(s.second);
                pos.push_back((REAL)s.first);
            }
            br->SetInterpolationColors(colors.data(), pos.data(), (INT)stops.size());
            return br;
        }

        float ccx = (float)coord(L"cx", 0.5, true), ccy = (float)coord(L"cy", 0.5, false);
        float rr = userSpace ? (float)ToD(gn->Get(L"r", L"0.5"))
                             : (float)(ToD(gn->Get(L"r", L"0.5")) * std::max(b.Width, b.Height));
        if (rr <= 0.01f) rr = 0.01f;
        GraphicsPath circle;
        circle.AddEllipse(ccx - rr, ccy - rr, rr * 2, rr * 2);
        auto* br = new PathGradientBrush(&circle);
        br->SetCenterColor(stops.front().second);
        std::vector<Color> colors;
        for (size_t i = 1; i < stops.size(); ++i) colors.push_back(stops[i].second);
        if (colors.empty()) colors.push_back(stops.back().second);
        INT cnt = (INT)colors.size();
        br->SetSurroundColors(colors.data(), &cnt);
        br->SetSurroundColors(colors.data(), &cnt);
        return br;
    }

    void DrawText(Node* n, const Style& st, const Mat& m, float alpha) {
        // 文字可能整个放在 <tspan> 里（CorelDRAW 导出的 SVG 就是每条文字若干
        // <tspan font-family font-size fill>），此时 <text> 自身既没有内容也没有样式，
        // 得先把 tspan 的文本与样式合并出来，否则一个字都画不出来。
        std::wstring txt = Trim(n->text);
        Style tst = st;
        const Node* styleSrc = nullptr;
        if (!n->kids.empty()) {
            for (auto* k : n->kids) {
                if (!k || k->tag != L"tspan") continue;
                std::wstring part = k->text;
                if (part.empty())
                    for (auto* kk : k->kids)
                        if (kk && kk->tag == L"tspan") part += kk->text;
                if (part.empty()) continue;
                txt += part;
                if (!styleSrc) styleSrc = k;
            }
        }
        txt = Trim(txt);
        if (txt.empty()) return;
        if (styleSrc) tst = ResolveStyle(styleSrc, tst);
        double x = ParseLen(n->Get(L"x"), 0, 0), y = ParseLen(n->Get(L"y"), 0, 0);
        DrawTextCore(tst.fontFamily, txt, x, y, tst, alpha, m);
    }

    // <image>：CDR 传来的位图都是 data: URI 内联，另外也接路径形式
    void DrawImageNode(Node* n, const Mat& m, float alpha) {
        double x = ParseLen(n->Get(L"x"), 0, 0), y = ParseLen(n->Get(L"y"), 0, 0);
        double w = ParseLen(n->Get(L"width"), 0, 0), h = ParseLen(n->Get(L"height"), 0, 0);
        if (!(w > 0) || !(h > 0)) return;

        std::wstring href = n->Get(L"xlink:href");
        if (href.empty()) href = n->Get(L"href");
        href = Trim(href);
        if (href.empty()) return;

        std::vector<BYTE> bytes;
        if (href.compare(0, 5, L"data:") == 0) {
            if (!DecodeDataUri(href, bytes)) return;
        } else {
            // 外部引用：允许相对路径，按当前目录找
            std::wstring p = href;
            size_t hash = p.find(L'#');
            if (hash != std::wstring::npos) p = p.substr(0, hash);
            FILE* f = _wfopen(p.c_str(), L"rb");
            if (!f) return;
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0 && sz < 128 * 1024 * 1024) {
                bytes.resize((size_t)sz);
                fread(bytes.data(), 1, (size_t)sz, f);
            }
            fclose(f);
            if (bytes.empty()) return;
        }

        Bitmap* bmp = BitmapFromBytes(bytes);
        if (!bmp) return;

        GraphicsState gs = g_.Save();
        SetXform(g_, m);
        g_.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g_.SetPixelOffsetMode(PixelOffsetModeHighQuality);

        RectF dst((REAL)x, (REAL)y, (REAL)w, (REAL)h);
        if (alpha < 0.999f) {
            ColorMatrix cm = {{{1, 0, 0, 0, 0},
                               {0, 1, 0, 0, 0},
                               {0, 0, 1, 0, 0},
                               {0, 0, 0, alpha, 0},
                               {0, 0, 0, 0, 1}}};
            ImageAttributes ia;
            ia.SetColorMatrix(&cm);
            g_.DrawImage(bmp, dst, 0, 0, (REAL)bmp->GetWidth(), (REAL)bmp->GetHeight(),
                         UnitPixel, &ia);
        } else {
            g_.DrawImage(bmp, dst, 0, 0, (REAL)bmp->GetWidth(), (REAL)bmp->GetHeight(),
                         UnitPixel);
        }
        g_.Restore(gs);
        delete bmp;
    }

    void DrawTextCore(const std::wstring& family, const std::wstring& txt, double x, double y,
                      const Style& st, float alpha, const Mat& m) {
        // GDI+ 的 DrawString 不跟随世界变换（字形既不缩放、位置也不变换），
        // 所以这里自己把「用户坐标 + 字号」换算到设备坐标再画。
        const double det = (double)m.a * m.d - (double)m.b * m.c;
        double scale = std::sqrt(std::fabs(det));
        if (!(scale > 1e-9)) scale = 1.0;

        float devSize = (float)(st.fontSize * scale);
        if (devSize < 1.0f) devSize = 1.0f;

        Font f1(family.c_str(), devSize, FontStyleRegular, UnitPixel);
        const bool ok1 = f1.GetLastStatus() == Ok;
        Font f2(L"Segoe UI", devSize, FontStyleRegular, UnitPixel);
        const bool ok2 = f2.GetLastStatus() == Ok;
        if (!ok1 && !ok2) return;
        const Font& font = ok1 ? f1 : f2;

        // 基线上沿：用字体自身度量，拿不到就按 0.86 估
        float ascentRatio = 0.86f;
        {
            FontFamily fam;
            if (font.GetFamily(&fam) == Ok) {
                int em = fam.GetEmHeight(FontStyleRegular);
                int asc = fam.GetCellAscent(FontStyleRegular);
                if (em > 0 && asc > 0) ascentRatio = (float)asc / (float)em;
            }
        }
        const double baselineY = y - st.fontSize * ascentRatio;  // 用户单位下的行顶
        const REAL px = (REAL)((double)m.a * x + (double)m.c * baselineY + (double)m.e);
        const REAL py = (REAL)((double)m.b * x + (double)m.d * baselineY + (double)m.f);

        Color c = st.fill.color;
        BYTE a = (BYTE)std::max(0.0f, std::min(255.0f, c.GetA() * st.fillOpacity * alpha));
        SolidBrush br(Color(a, c.GetR(), c.GetG(), c.GetB()));
        StringFormat fmt;
        fmt.SetAlignment(st.textAnchor == 1 ? StringAlignmentCenter
                                            : (st.textAnchor == 2 ? StringAlignmentFar
                                                                  : StringAlignmentNear));
        fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);

        GraphicsState gs = g_.Save();
        g_.ResetTransform();
        g_.DrawString(txt.c_str(), -1, &font, PointF(px, py), &fmt, &br);
        g_.Restore(gs);
    }

    Graphics& g_;
};

// ---- 只算范围、不画东西：CDR 的稿件常常画在页面框外面，得先知道它画在哪儿 ----

struct BoundsAcc {
    REAL x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    bool any = false;
    void Add(REAL a, REAL b, REAL c, REAL d) {
        if (!(c > a) || !(d > b)) return;
        if (a < x0) x0 = a;
        if (b < y0) y0 = b;
        if (c > x1) x1 = c;
        if (d > y1) y1 = d;
        any = true;
    }
};

void CollectIds(Node* n, std::map<std::wstring, Node*>& ids) {
    if (!n) return;
    const std::wstring* id = n->A(L"id");
    if (id && !id->empty()) ids[*id] = n;
    for (auto* k : n->kids) CollectIds(k, ids);
}

void WalkBounds(Node* n, const Mat& parent, std::map<std::wstring, Node*>& ids, BoundsAcc& acc) {
    if (!n) return;
    Mat m = parent;
    const std::wstring* tr = n->A(L"transform");
    if (tr) m = Mat::Compose(ParseTransform(*tr), parent);

    const std::wstring& tag = n->tag;
    if (tag == L"svg" || tag == L"g" || tag == L"a") {
        for (auto* k : n->kids) WalkBounds(k, m, ids, acc);
        return;
    }
    if (tag == L"defs" || tag == L"symbol" || tag == L"clipPath" || tag == L"mask" ||
        tag == L"style" || tag == L"title" || tag == L"desc" || tag == L"metadata" ||
        tag == L"linearGradient" || tag == L"radialGradient")
        return;

    if (tag == L"use") {
        std::wstring href = n->Get(L"href");
        if (href.empty()) href = n->Get(L"xlink:href");
        if (href.size() > 1 && href[0] == L'#') {
            auto it = ids.find(href.substr(1));
            if (it != ids.end()) {
                Mat mm = Mat::Compose(
                    Mat::Translate((REAL)ParseLen(n->Get(L"x"), 0, 0),
                                   (REAL)ParseLen(n->Get(L"y"), 0, 0)),
                    m);
                WalkBounds(it->second, mm, ids, acc);
            }
        }
        return;
    }

    if (tag == L"text") {
        double x = ParseLen(n->Get(L"x"), 0, 0);
        double y = ParseLen(n->Get(L"y"), 0, 0);
        double fs = ParseLen(n->Get(L"font-size"), 12, 12);
        size_t len = Trim(n->text).size();
        double w = (double)(len ? len : 1) * fs * 0.62;
        Matrix gm(m.a, m.b, m.c, m.d, m.e, m.f);
        PointF pts[2] = {PointF((REAL)x, (REAL)(y - fs)), PointF((REAL)(x + w), (REAL)(y + fs * 0.25f))};
        gm.TransformPoints(pts, 2);
        acc.Add(pts[0].X, pts[0].Y, pts[1].X, pts[1].Y);
        return;
    }

    if (tag == L"image") {
        double x = ParseLen(n->Get(L"x"), 0, 0), y = ParseLen(n->Get(L"y"), 0, 0);
        double w = ParseLen(n->Get(L"width"), 0, 0), h = ParseLen(n->Get(L"height"), 0, 0);
        if (w > 0 && h > 0) {
            Matrix gm(m.a, m.b, m.c, m.d, m.e, m.f);
            PointF pts[2] = {PointF((REAL)x, (REAL)y), PointF((REAL)(x + w), (REAL)(y + h))};
            gm.TransformPoints(pts, 2);
            acc.Add(pts[0].X, pts[0].Y, pts[1].X, pts[1].Y);
        }
        return;
    }

    GraphicsPath path;
    bool hasGeom = false;
    if (tag == L"path") {
        std::wstring d = n->Get(L"d");
        if (!d.empty()) {
            BuildPath(d, path);
            hasGeom = path.GetPointCount() > 0;
        }
    } else if (tag == L"rect") {
        double x = ParseLen(n->Get(L"x"), 0, 0), y = ParseLen(n->Get(L"y"), 0, 0);
        double w = ParseLen(n->Get(L"width"), 0, 0), h = ParseLen(n->Get(L"height"), 0, 0);
        if (w > 0 && h > 0) {
            path.AddRectangle(RectF((REAL)x, (REAL)y, (REAL)w, (REAL)h));
            hasGeom = true;
        }
    } else if (tag == L"circle") {
        double cx = ParseLen(n->Get(L"cx"), 0, 0), cy = ParseLen(n->Get(L"cy"), 0, 0);
        double r = ParseLen(n->Get(L"r"), 0, 0);
        if (r > 0) {
            path.AddEllipse((REAL)(cx - r), (REAL)(cy - r), (REAL)(r * 2), (REAL)(r * 2));
            hasGeom = true;
        }
    } else if (tag == L"ellipse") {
        double cx = ParseLen(n->Get(L"cx"), 0, 0), cy = ParseLen(n->Get(L"cy"), 0, 0);
        double rx = ParseLen(n->Get(L"rx"), 0, 0), ry = ParseLen(n->Get(L"ry"), 0, 0);
        if (rx > 0 && ry > 0) {
            path.AddEllipse((REAL)(cx - rx), (REAL)(cy - ry), (REAL)(rx * 2), (REAL)(ry * 2));
            hasGeom = true;
        }
    } else if (tag == L"line") {
        path.AddLine((REAL)ParseLen(n->Get(L"x1"), 0, 0), (REAL)ParseLen(n->Get(L"y1"), 0, 0),
                     (REAL)ParseLen(n->Get(L"x2"), 0, 0), (REAL)ParseLen(n->Get(L"y2"), 0, 0));
        hasGeom = true;
    } else if (tag == L"polyline" || tag == L"polygon") {
        std::vector<std::wstring> pts = SplitList(n->Get(L"points"));
        if (pts.size() >= 4) {
            std::vector<PointF> v;
            for (size_t i = 0; i + 1 < pts.size(); i += 2)
                v.push_back(PointF((REAL)ToD(pts[i]), (REAL)ToD(pts[i + 1])));
            if (v.size() >= 2) {
                if (tag == L"polygon")
                    path.AddPolygon(v.data(), (INT)v.size());
                else
                    path.AddLines(v.data(), (INT)v.size());
                hasGeom = true;
            }
        }
    }
    if (!hasGeom) return;

    Matrix gm(m.a, m.b, m.c, m.d, m.e, m.f);
    path.Transform(&gm);
    RectF b;
    if (path.GetBounds(&b) == Ok) acc.Add(b.X, b.Y, b.X + b.Width, b.Y + b.Height);
}

}  // namespace

bool DecodeSvgText(const std::wstring& text, DIB32& out, int maxDim, const double* view) {
    out = DIB32();

    Node* root = ParseXml(text);
    if (!root) return false;

    Node* svg = root;
    if (svg->tag != L"svg") {
        for (auto* k : svg->kids)
            if (k->tag == L"svg") {
                svg = k;
                break;
            }
    }

    double vbX = 0, vbY = 0, vbW = 0, vbH = 0;
    bool hasViewBox = false;
    {
        const std::wstring* vb = svg->A(L"viewBox");
        if (!vb) vb = svg->A(L"viewbox");
        if (vb) {
            std::vector<std::wstring> p = SplitList(*vb);
            if (p.size() >= 4) {
                vbX = ToD(p[0]);
                vbY = ToD(p[1]);
                vbW = ToD(p[2]);
                vbH = ToD(p[3]);
                hasViewBox = vbW > 0 && vbH > 0;
            }
        }
    }

    double outW = ParseLen(svg->Get(L"width"), vbW, vbW > 0 ? vbW : 300);
    double outH = ParseLen(svg->Get(L"height"), vbH, vbH > 0 ? vbH : 150);
    if (outW <= 0 || outH <= 0) {
        outW = vbW > 0 ? vbW : 300;
        outH = vbH > 0 ? vbH : 150;
    }
    if (!hasViewBox) {
        vbW = outW;
        vbH = outH;
    }

    // 调用方直接指定视口（CDR 的稿件常常画在页面框外面，按内容外框渲染）
    if (view) {
        vbX = view[0];
        vbY = view[1];
        vbW = view[2];
        vbH = view[3];
        outW = vbW;
        outH = vbH;
        hasViewBox = vbW > 0 && vbH > 0;
        if (!hasViewBox) {
            FreeTree(root);
            return false;
        }
    }

    double scale = 1.0;
    if (maxDim > 0) {
        double s = (double)maxDim / std::max(outW, outH);
        if (s < 1.0) scale = s;
    }
    int devW = (int)std::max(1.0, floor(outW * scale + 0.5));
    int devH = (int)std::max(1.0, floor(outH * scale + 0.5));
    if (devW > 16000 || devH > 16000) {
        FreeTree(root);
        return false;
    }

    Bitmap bmp(devW, devH, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) {
        FreeTree(root);
        return false;
    }
    {
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.Clear(Color(0, 0, 0, 0));

        Renderer r(g);
        r.CollectIds(svg);

        std::wstring par = svg->Get(L"preserveAspectRatio", L"xMidYMid meet");
        bool stretch = view != nullptr || par.find(L"none") != std::wstring::npos;
        double sx = devW / vbW, sy = devH / vbH;
        double tx = 0, ty = 0;
        if (!stretch) {
            double s = std::min(sx, sy);
            sx = sy = s;
            tx = (devW - vbW * s) / 2.0;
            ty = (devH - vbH * s) / 2.0;
        }
        // 行向量约定下 Compose(A,B) 表示「先 A 后 B」，所以必须先缩放再平移：
        // 先平移的话平移量会被乘进缩放里，viewBox 原点不为 0（CDR 是负坐标）就会整体错位。
        Mat rootM = Mat::Compose(Mat::Scale((REAL)sx, (REAL)sy),
                                 Mat::Translate((REAL)(tx - vbX * sx), (REAL)(ty - vbY * sy)));

        Style base;
        base.fill.type = Paint::Solid;
        base.fill.color = Color(255, 0, 0, 0);
        base.stroke.type = Paint::None;

        for (auto* k : svg->kids) r.Render(k, base, rootM, 1.0f);
    }

    out.w = devW;
    out.h = devH;
    out.stride = devW * 4;
    out.bits.assign((size_t)out.stride * devH, 0);

    Rect lock(0, 0, devW, devH);
    BitmapData bd;
    bool ok = false;
    if (bmp.LockBits(&lock, ImageLockModeRead, PixelFormat32bppPARGB, &bd) == Ok) {
        for (int y = 0; y < devH; ++y) {
            const BYTE* src = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
            memcpy(out.bits.data() + (size_t)y * out.stride, src, (size_t)devW * 4);
        }
        bmp.UnlockBits(&bd);
        ok = true;
    }

    FreeTree(root);
    return ok;
}

bool DecodeSvgData(const char* data, size_t len, DIB32& out, int maxDim, const double* view) {
    out = DIB32();
    if (!data || len == 0 || len > 64u * 1024u * 1024u) return false;

    std::wstring text;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, data, (int)len, nullptr, 0);
    if (wlen > 0) {
        text.resize((size_t)wlen);
        MultiByteToWideChar(CP_UTF8, 0, data, (int)len, &text[0], wlen);
    }
    if (!text.empty() && text[0] == 0xFEFF) text.erase(text.begin());
    return DecodeSvgText(text, out, maxDim, view);
}

bool SvgDataBounds(const char* data, size_t len, double box[4]) {
    if (!data || len == 0 || len > 64u * 1024u * 1024u) return false;

    std::wstring text;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, data, (int)len, nullptr, 0);
    if (wlen <= 0) return false;
    text.resize((size_t)wlen);
    MultiByteToWideChar(CP_UTF8, 0, data, (int)len, &text[0], wlen);
    if (!text.empty() && text[0] == 0xFEFF) text.erase(text.begin());

    Node* root = ParseXml(text);
    if (!root) return false;
    Node* svg = root;
    if (svg->tag != L"svg") {
        for (auto* k : svg->kids)
            if (k->tag == L"svg") {
                svg = k;
                break;
            }
    }

    std::map<std::wstring, Node*> ids;
    CollectIds(svg, ids);

    BoundsAcc acc;
    Mat identity;
    for (auto* k : svg->kids) WalkBounds(k, identity, ids, acc);
    FreeTree(root);

    if (!acc.any || !(acc.x1 > acc.x0) || !(acc.y1 > acc.y0)) return false;
    box[0] = acc.x0;
    box[1] = acc.y0;
    box[2] = acc.x1 - acc.x0;
    box[3] = acc.y1 - acc.y0;
    return true;
}

bool DecodeSvgFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();

    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 64 * 1024 * 1024) {
        fclose(f);
        return false;
    }
    std::vector<char> raw((size_t)size);
    size_t got = fread(raw.data(), 1, (size_t)size, f);
    fclose(f);
    if (got == 0) return false;
    return DecodeSvgData(raw.data(), got, out, maxDim, nullptr);
}
