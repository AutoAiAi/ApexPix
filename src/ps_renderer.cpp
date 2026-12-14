// ps_renderer.cpp —— PostScript（Level 1/2 子集）解释器，用于 EPS / 老式 AI 的完整预览
//
// 覆盖：路径构造与填充/描边、颜色（gray/rgb/cmyk）、变换栈（gsave/grestore/translate/scale/
// rotate/concat）、裁剪（clip/eoclip）、文本（findfont/scalefont/setfont/show/moveto+show）、
// 过程与控制（def/begin/end/if/ifelse/for/repeat/dup/pop/exch/index/load）、圆弧与虚线。
// 不覆盖：image/colorimage、图案、渐变、Type3 字形过程、二进制内联数据（遇到则退回内嵌预览）。
#include "ps_renderer.h"

#include <windows.h>
#include <gdiplus.h>
#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace Gdiplus;

namespace {

struct Tok;

struct Mat {
    REAL a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    static Mat Mul(const Mat& A, const Mat& B) {  // 先 A 后 B
        Mat r;
        r.a = A.a * B.a + A.b * B.c;
        r.b = A.a * B.b + A.b * B.d;
        r.c = A.c * B.a + A.d * B.c;
        r.d = A.c * B.b + A.d * B.d;
        r.e = A.e * B.a + A.f * B.c + B.e;
        r.f = A.e * B.b + A.f * B.d + B.f;
        return r;
    }
    Matrix ToG() const { return Matrix(a, b, c, d, e, f); }
    bool Inv(Mat& o) const {
        REAL det = a * d - b * c;
        if (fabs(det) < 1e-12f) return false;
        o.a = d / det;
        o.b = -b / det;
        o.c = -c / det;
        o.d = a / det;
        o.e = -(o.a * e + o.c * f);
        o.f = -(o.b * e + o.d * f);
        return true;
    }
};

enum TT { TNum, TName, TStr, TArr, TProc, TOp, TNull, TDict };

struct Tok {
    TT t = TNull;
    double num = 0;
    std::string s;              // TName（含前导 /）、TStr 的字节、TOp 的名字
    std::vector<Tok> kids;      // TArr / TProc

    bool IsNum() const { return t == TNum; }
    bool IsOp(const char* o) const { return t == TOp && s == o; }
};

// ---------------- 词法 ----------------

class Lexer {
public:
    Lexer(const char* d, size_t n) : p_(d), n_(n) {}

    bool Parse(std::vector<Tok>& out) {
        while (true) {
            Tok t;
            if (!ParseOne(t, 0)) break;
            out.push_back(t);
        }
        return !out.empty();
    }

private:
    const char* p_;
    size_t n_, i_ = 0;

    void Skip() {
        while (i_ < n_) {
            char c = p_[i_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0') {
                ++i_;
            } else if (c == '%') {
                while (i_ < n_ && p_[i_] != '\n' && p_[i_] != '\r') ++i_;
            } else {
                break;
            }
        }
    }
    bool Delim(char c) const { return c && strchr("()[]{}<>/%%", c) != nullptr; }

    bool AtLineStart() const {
        size_t k = i_;
        while (k > 0 && (p_[k - 1] == ' ' || p_[k - 1] == '\t')) --k;
        if (k == 0) return true;
        return p_[k - 1] == '\n' || p_[k - 1] == '\r';
    }

    bool ParseString(Tok& t) {
        t.t = TStr;
        int depth = 1;
        ++i_;
        while (i_ < n_ && depth > 0) {
            char ch = p_[i_++];
            if (ch == '\\' && i_ < n_) {
                char e = p_[i_++];
                switch (e) {
                    case 'n': t.s.push_back('\n'); break;
                    case 'r': t.s.push_back('\r'); break;
                    case 't': t.s.push_back('\t'); break;
                    case 'b': t.s.push_back('\b'); break;
                    case 'f': t.s.push_back('\f'); break;
                    default:
                        if (e >= '0' && e <= '7') {
                            int v = e - '0';
                            for (int k = 0; k < 2 && i_ < n_ && p_[i_] >= '0' && p_[i_] <= '7'; ++k)
                                v = v * 8 + (p_[i_++] - '0');
                            t.s.push_back((char)v);
                        } else {
                            t.s.push_back(e);
                        }
                }
                continue;
            }
            if (ch == '(') ++depth;
            if (ch == ')') {
                if (--depth == 0) break;
            }
            t.s.push_back(ch);
        }
        return true;
    }

    bool ParseOne(Tok& t, int depth) {
        Skip();
        if (i_ >= n_) return false;
        if (depth > 12) return false;
        char c = p_[i_];

        if (c == '(') return ParseString(t);

        if (c == '<') {
            ++i_;
            if (i_ < n_ && p_[i_] == '<') {  // << 字典：解析成 key/value 交替的 kid 列表
                ++i_;
                t.t = TDict;
                while (true) {
                    Skip();
                    if (i_ >= n_) break;
                    if (p_[i_] == '>' && i_ + 1 < n_ && p_[i_ + 1] == '>') {
                        i_ += 2;
                        break;
                    }
                    Tok sub;
                    size_t save = i_;
                    if (!ParseOne(sub, depth + 1)) {
                        i_ = save + 1;
                        continue;
                    }
                    t.kids.push_back(sub);
                }
                return true;
            }
            t.t = TStr;
            int hi = -1;
            while (i_ < n_ && p_[i_] != '>') {
                char ch = p_[i_++];
                int v = -1;
                if (ch >= '0' && ch <= '9') v = ch - '0';
                else if (ch >= 'a' && ch <= 'f') v = ch - 'a' + 10;
                else if (ch >= 'A' && ch <= 'F') v = ch - 'A' + 10;
                if (v < 0) continue;
                if (hi < 0) hi = v;
                else {
                    t.s.push_back((char)((hi << 4) | v));
                    hi = -1;
                }
            }
            if (hi >= 0) t.s.push_back((char)(hi << 4));
            if (i_ < n_) ++i_;
            return true;
        }
        if (c == '>') {
            ++i_;
            if (i_ < n_ && p_[i_] == '>') ++i_;
            t.t = TOp;
            t.s = "dictend";
            return true;
        }
        if (c == '[' || c == '{') {
            char close = (c == '[') ? ']' : '}';
            t.t = (c == '[') ? TArr : TProc;
            ++i_;
            while (true) {
                // 只跳空白，不动 %，因为要判断这一行是不是结构注释
                while (i_ < n_ && (p_[i_] == ' ' || p_[i_] == '\t' || p_[i_] == '\r' ||
                                   p_[i_] == '\n' || p_[i_] == '\f'))
                    ++i_;
                if (i_ >= n_) break;
                if (p_[i_] == close) {
                    ++i_;
                    break;
                }
                if (p_[i_] == '%') {
                    // 未闭合的容器里冒出 DSC / AI 结构注释：Corel 6 导出的 AI 用 TE 收尾、
                    // 根本不给 ]，按隐式结束处理，否则整份文件会被这一个数组吞掉
                    size_t k = i_ + 1;
                    if (k < n_ && (p_[k] == '%' || (p_[k] == 'A' && k + 1 < n_ && p_[k + 1] == 'I')))
                        break;
                    while (i_ < n_ && p_[i_] != '\n' && p_[i_] != '\r') ++i_;  // 普通注释吃掉
                    continue;
                }
                Tok sub;
                size_t save = i_;
                if (!ParseOne(sub, depth + 1)) {
                    i_ = save + 1;
                    continue;
                }
                t.kids.push_back(sub);
            }
            return true;
        }
        if (c == ']' || c == '}') {
            ++i_;
            t.t = TNull;
            return ParseOne(t, depth);  // 丢弃多余的闭合符
        }
        if (c == '/') {
            ++i_;
            t.t = TName;
            t.s = "/";
            while (i_ < n_ && !Delim(p_[i_]) && !isspace((unsigned char)p_[i_])) t.s.push_back(p_[i_++]);
            return true;
        }

        std::string w;
        while (i_ < n_ && !Delim(p_[i_]) && !isspace((unsigned char)p_[i_])) w.push_back(p_[i_++]);
        if (w.empty()) {
            ++i_;
            return ParseOne(t, depth);
        }
        // 数字？
        char* end = nullptr;
        double v = strtod(w.c_str(), &end);
        if (end && *end == '\0') {
            t.t = TNum;
            t.num = v;
            return true;
        }
        t.t = TOp;
        t.s = w;
        return true;
    }
};

// ---------------- 字体名映射 ----------------

struct FontSel {
    std::wstring family = L"Arial";
    double size = 12;
    bool bold = false, italic = false;
};

FontSel FontFromPsName(const std::string& nm, double size) {
    std::string s;
    for (char c : nm) s.push_back((char)tolower((unsigned char)c));
    FontSel f;
    f.size = size;
    f.bold = s.find("bold") != std::string::npos || s.find("black") != std::string::npos ||
             s.find("heavy") != std::string::npos;
    f.italic = s.find("italic") != std::string::npos || s.find("oblique") != std::string::npos;
    if (s.find("courier") != std::string::npos || s.find("mono") != std::string::npos)
        f.family = L"Consolas";
    else if (s.find("times") != std::string::npos || s.find("roman") != std::string::npos ||
             s.find("serif") != std::string::npos)
        f.family = L"Times New Roman";
    else if (s.find("song") != std::string::npos || s.find("simsun") != std::string::npos ||
             s.find("mincho") != std::string::npos)
        f.family = L"SimSun";
    else if (s.find("hei") != std::string::npos || s.find("yahei") != std::string::npos ||
             s.find("gothic") != std::string::npos)
        f.family = L"Microsoft YaHei";
    else if (s.find("symbol") != std::string::npos)
        f.family = L"Segoe UI Symbol";
    else
        f.family = L"Arial";
    return f;
}

// 调试追踪：PS_DEBUG=1 时把解释器动作追加到 %TEMP%\ps_trace.txt
// （-mwindows 子系统的 stderr 在缩略图/命令行两条路径上都不稳定，所以直接落盘）
void PsTrace(const char* fmt, ...) {
    if (!getenv("PS_DEBUG")) return;
    wchar_t path[MAX_PATH];
    GetEnvironmentVariableW(L"TEMP", path, MAX_PATH);
    wchar_t full[MAX_PATH + 32];
    swprintf_s(full, L"%s\\ps_trace.txt", path);
    FILE* f = _wfopen(full, L"ab");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

// ---------------- 解释器 ----------------

class Interp {
public:
    Interp(Graphics& g, int w, int h) : g_(g), w_(w), h_(h) {}

    void SetBase(const Mat& m) {
        base_ = m;
        st_.ctm = Mat();
    }
    void Run(const std::vector<Tok>& list) { ExecList(list); }
    bool anyMark() const { return marks_ > 0; }
    bool stopped() const { return stop_; }

private:
    struct GState {
        Mat ctm;
        Color fill = Color(255, 0, 0, 0);
        Color stroke = Color(255, 0, 0, 0);
        float lw = 1;
        std::vector<float> dash;
        FontSel font;
        GraphicsState gdi = 0;
    };

    bool Lookup(const std::string& name, Tok& out) const {
        auto it = defs_.find(name);
        if (it == defs_.end()) return false;
        out = it->second;
        return true;
    }

    void ExecList(const std::vector<Tok>& list) {
        for (size_t i = 0; i < list.size() && !stop_ && depth_ < 64; ++i) {
            Exec(list[i]);
        }
    }

    void Exec(const Tok& t) {
        switch (t.t) {
            case TNum:
            case TStr:
            case TArr:
            case TProc:
            case TDict:
                stack_.push_back(t);
                return;
            case TName:
                // 带斜杠的是「字面名」：只压栈，不查字典也不执行（PS 语义）
                stack_.push_back(t);
                return;
            case TOp:
                Op(t.s);
                return;
            default:
                return;
        }
    }

    // ---- 栈工具 ----
    bool PopNum(double& v) {
        if (stack_.empty()) return false;
        Tok t = stack_.back();
        stack_.pop_back();
        if (t.t != TNum) return false;
        v = t.num;
        return true;
    }
    double Num(double def = 0) {
        double v = def;
        if (!PopNum(v)) return def;
        return v;
    }
    bool PopStr(std::string& s) {
        if (stack_.empty()) return false;
        Tok t = stack_.back();
        stack_.pop_back();
        if (t.t != TStr) return false;
        s = t.s;
        return true;
    }
    bool PopName(std::string& s) {
        if (stack_.empty()) return false;
        Tok t = stack_.back();
        stack_.pop_back();
        if (t.t != TName) return false;
        s = t.s;
        return true;
    }

    void Op(const std::string& o);
    void FillPath(bool eo);
    void StrokePath();
    void ClipPath(bool eo);
    void Show(const std::string& s, bool moveBy);
    void DrawImageOp(bool mask);
    void ShFill();
    void Finalize();

    Graphics& g_;
    int w_, h_;
    Mat base_;
    GState st_;
    std::vector<GState> gstack_;
    GraphicsPath path_;
    double cx_ = 0, cy_ = 0;
    bool hasPath_ = false;
    std::vector<Tok> stack_;
    std::map<std::string, Tok> defs_;
    int marks_ = 0;
    int depth_ = 0;
    bool stop_ = false;
    int pageCount_ = 0;
};

// 字典取值：kids 是 key/value 交替，key 存成 "/Name"
const Tok* DictGet(const Tok& d, const char* key) {
    if (d.t != TDict) return nullptr;
    std::string k = std::string("/") + key;
    for (size_t i = 0; i + 1 < d.kids.size(); i += 2)
        if (d.kids[i].t == TName && d.kids[i].s == k) return &d.kids[i + 1];
    return nullptr;
}

void ColorFromArr(const Tok* arr, double out[3], double def0, double def1, double def2) {
    out[0] = def0;
    out[1] = def1;
    out[2] = def2;
    if (!arr || arr->t != TArr) return;
    for (size_t i = 0; i < arr->kids.size() && i < 3; ++i)
        if (arr->kids[i].t == TNum) out[i] = arr->kids[i].num;
}

void Interp::DrawImageOp(bool mask) {
    if (stack_.empty()) return;
    Tok src = stack_.back();
    stack_.pop_back();

    // Level 1 彩色写法：... bits matrix [b1 b2 b3] datasrc image。先探明栈顶有没有
    // 那串 0/1 标志位（矩阵本身是数组，不会和标志位混淆）。
    int flags = 0;
    {
        size_t n = stack_.size();
        auto isFlag = [&](size_t back) {
            return n >= back && stack_[n - back].t == TNum &&
                   (stack_[n - back].num == 0 || stack_[n - back].num == 1);
        };
        if (isFlag(1) && isFlag(2) && isFlag(3) && n >= 4 && stack_[n - 4].t == TArr)
            flags = 3;
        else if (isFlag(1) && n >= 2 && stack_[n - 2].t == TArr)
            flags = 1;
    }
    bool rgb = false, cmyk = false;
    for (int i = 0; i < flags; ++i) {
        double v = Num(0);
        if (i == 0) rgb = v != 0;
        else if (i == 1) cmyk = v != 0;
    }

    double mtx[6] = {1, 0, 0, 1, 0, 0};
    if (!stack_.empty() && stack_.back().t == TArr) {
        Tok m = stack_.back();
        stack_.pop_back();
        for (size_t i = 0; i < m.kids.size() && i < 6; ++i)
            if (m.kids[i].t == TNum) mtx[i] = m.kids[i].num;
    }
    int bits = (int)Num(8);
    double hh = Num(1), ww = Num(1);
    int w = (int)(ww > 0 ? ww : 1), h = (int)(hh > 0 ? hh : 1);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return;
    if (bits <= 0 || bits > 12) bits = 8;

    // 取像素数据：直接给的字符串，或 { ... readhexstring pop ... } 里现成的字面量
    std::string data;
    std::vector<const Tok*> q = {&src};
    int guard = 0;
    while (!q.empty() && guard++ < 64) {
        const Tok* t = q.back();
        q.pop_back();
        if (t->t == TStr) {
            data += t->s;
        } else if (t->t == TProc || t->t == TArr) {
            for (auto& k : t->kids) q.push_back(&k);
        }
    }

    int comp = rgb ? 3 : (cmyk ? 4 : 1);
    size_t rowBytes = ((size_t)w * bits + 7) / 8;
    size_t need = rowBytes * (size_t)h * (comp > 1 ? comp : 1);
    if (data.size() < need) {
        // 有的发行器把 image 数据作为 process 内 hex 串，长度不足时按行补 0
        data.resize(need, '\0');
    }

    Bitmap bmp(w, h, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return;
    Rect lock(0, 0, w, h);
    BitmapData bd;
    if (bmp.LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Ok) return;
    BYTE* base = (BYTE*)bd.Scan0;
    auto sample = [&](int x, int y, int c) -> int {
        size_t idx = ((size_t)y * (size_t)rowBytes) * (comp > 1 ? comp : 1) +
                     (size_t)c * rowBytes;
        int bitPos = x * bits;
        size_t b = idx + (size_t)(bitPos / 8);
        if (b >= data.size()) return 0;
        unsigned v = (unsigned char)data[b];
        int shift = 8 - bits - (bitPos % 8);
        int val = (shift >= 0) ? (int)((v >> shift) & ((1u << bits) - 1))
                               : (int)((v << (-shift)) & ((1u << bits) - 1));
        return val;
    };
    for (int y = 0; y < h; ++y) {
        BYTE* row = base + (size_t)y * bd.Stride;
        for (int x = 0; x < w; ++x) {
            int r = 0, g = 0, b = 0, a = 255;
            if (mask) {
                int v = sample(x, y, 0);
                a = v ? 0 : 255;   // imagemask：0 处涂色、1 处透明
                r = GetRValue(0); (void)r;
                r = 0; g = 0; b = 0;
                // 按当前填充色上色
                r = st_.fill.GetR(); g = st_.fill.GetG(); b = st_.fill.GetB();
            } else if (comp == 1) {
                int v = sample(x, y, 0);
                int maxv = (1 << bits) - 1;
                int grey = bits == 8 ? v : (int)(v * 255 / (maxv ? maxv : 1));
                r = g = b = grey;
            } else {
                int maxv = (1 << bits) - 1;
                auto scale = [&](int v) { return bits == 8 ? v : (int)(v * 255 / (maxv ? maxv : 1)); };
                if (comp == 3) {
                    r = scale(sample(x, y, 0));
                    g = scale(sample(x, y, 1));
                    b = scale(sample(x, y, 2));
                } else {
                    int c = scale(sample(x, y, 0)), mm = scale(sample(x, y, 1));
                    int yy = scale(sample(x, y, 2)), kk = scale(sample(x, y, 3));
                    r = (255 - std::min(255, c + kk));
                    g = (255 - std::min(255, mm + kk));
                    b = (255 - std::min(255, yy + kk));
                }
            }
            row[x * 4 + 0] = (BYTE)b;
            row[x * 4 + 1] = (BYTE)g;
            row[x * 4 + 2] = (BYTE)r;
            row[x * 4 + 3] = (BYTE)a;
        }
    }
    bmp.UnlockBits(&bd);

    Mat img;
    img.a = (REAL)mtx[0]; img.b = (REAL)mtx[1]; img.c = (REAL)mtx[2];
    img.d = (REAL)mtx[3]; img.e = (REAL)mtx[4]; img.f = (REAL)mtx[5];
    Mat total = Mat::Mul(img, Mat::Mul(st_.ctm, base_));
    PsTrace("image w=%d h=%d bits=%d comp=%d data=%zu need=%zu total=(%.2f %.2f %.2f %.2f %.2f %.2f)\n",
            w, h, bits, comp, data.size(), need, total.a, total.b, total.c, total.d, total.e, total.f);
    Matrix ident(1, 0, 0, 1, 0, 0);
    Matrix m = total.ToG();
    g_.SetTransform(&ident);
    g_.SetTransform(&m);
    g_.ScaleTransform(1.0f, -1.0f);
    InterpolationMode oldIp = g_.GetInterpolationMode();
    g_.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g_.DrawImage(&bmp, RectF(0, (REAL)-h, (REAL)w, (REAL)h));
    g_.SetInterpolationMode(oldIp);
    g_.SetTransform(&ident);
    ++marks_;
}

void Interp::ShFill() {
    if (stack_.empty() || stack_.back().t != TDict) return;
    Tok d = stack_.back();
    stack_.pop_back();

    int type = 2;
    if (const Tok* t = DictGet(d, "ShadingType"))
        if (t->t == TNum) type = (int)t->num;
    double co[6] = {0, 0, 1, 0, 0, 1};
    if (const Tok* c = DictGet(d, "Coords"))
        for (size_t i = 0; i < c->kids.size() && i < 6; ++i)
            if (c->kids[i].t == TNum) co[i] = c->kids[i].num;

    double c0[3] = {0, 0, 0}, c1[3] = {1, 1, 1};
    const Tok* fn = DictGet(d, "Function");
    if (fn && fn->t == TDict) {
        int ft = 2;
        if (const Tok* p = DictGet(*fn, "FunctionType"))
            if (p->t == TNum) ft = (int)p->num;
        if (ft == 3) {   // 分段函数：取第一段的首尾色做近似
            const Tok* fns = DictGet(*fn, "Functions");
            if (fns && fns->t == TArr && !fns->kids.empty() && fns->kids[0].t == TDict) {
                ColorFromArr(DictGet(fns->kids[0], "C0"), c0, 0, 0, 0);
                ColorFromArr(DictGet(fns->kids[0], "C1"), c1, 1, 1, 1);
            }
        } else {
            ColorFromArr(DictGet(*fn, "C0"), c0, 0, 0, 0);
            ColorFromArr(DictGet(*fn, "C1"), c1, 1, 1, 1);
        }
    }

    Mat full = Mat::Mul(st_.ctm, base_);
    Mat inv;
    if (!full.Inv(inv)) return;

    RectF cb;
    { RectF r2; if (g_.GetClipBounds(&r2) == Ok) cb = r2; }
    if (cb.Width <= 0 || cb.Height <= 0) cb = RectF(0, 0, (REAL)w_, (REAL)h_);
    int iw = (int)cb.Width, ih = (int)cb.Height;
    if (iw <= 0 || ih <= 0) return;
    // 太大的裁剪区按 1/2 采样，避免每像素算矩阵
    int step = 1;
    while ((long long)(iw / step) * (ih / step) > 2500000) ++step;
    int bw = (iw + step - 1) / step, bh = (ih + step - 1) / step;

    Bitmap bmp(bw, bh, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return;
    Rect lock(0, 0, bw, bh);
    BitmapData bd;
    if (bmp.LockBits(&lock, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Ok) return;
    BYTE* base = (BYTE*)bd.Scan0;

    double ax = co[2] - co[0], ay = co[3] - co[1];
    double alen2 = ax * ax + ay * ay;
    if (type != 3 && alen2 < 1e-9) alen2 = 1e-9;
    double r0 = type == 3 ? co[2] : 0.0;
    double r1 = type == 3 ? co[5] : 1.0;
    if (r1 <= r0) r1 = r0 + 1e-6;

    for (int y = 0; y < bh; ++y) {
        BYTE* row = base + (size_t)y * bd.Stride;
        double dy = cb.Y + y * step + step * 0.5;
        for (int x = 0; x < bw; ++x) {
            double dx = cb.X + x * step + step * 0.5;
            // 设备 → PS 用户空间
            double px = inv.a * dx + inv.c * dy + inv.e;
            double py = inv.b * dx + inv.d * dy + inv.f;
            double t;
            if (type == 3) {
                double d0 = sqrt((px - co[0]) * (px - co[0]) + (py - co[1]) * (py - co[1]));
                double d1 = sqrt((px - co[3]) * (px - co[3]) + (py - co[4]) * (py - co[4]));
                t = (d0 - r0) / (d1 - r1 > 1e-6 ? (d1 - r1) : 1e-6);
            } else {
                t = ((px - co[0]) * ax + (py - co[1]) * ay) / alen2;
            }
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            int r = (int)((c0[0] + (c1[0] - c0[0]) * t) * 255);
            int g = (int)((c0[1] + (c1[1] - c0[1]) * t) * 255);
            int b = (int)((c0[2] + (c1[2] - c0[2]) * t) * 255);
            r = std::max(0, std::min(255, r));
            g = std::max(0, std::min(255, g));
            b = std::max(0, std::min(255, b));
            row[x * 4 + 0] = (BYTE)b;
            row[x * 4 + 1] = (BYTE)g;
            row[x * 4 + 2] = (BYTE)r;
            row[x * 4 + 3] = 255;
        }
    }
    bmp.UnlockBits(&bd);
    Matrix ident(1, 0, 0, 1, 0, 0);
    g_.SetTransform(&ident);
    g_.DrawImage(&bmp, cb);
    ++marks_;
}

void Interp::FillPath(bool eo) {
    if (!hasPath_) return;
    Matrix ident(1, 0, 0, 1, 0, 0);
    GraphicsPath p;
    p.AddPath(&path_, false);
    Mat full = Mat::Mul(st_.ctm, base_);
    Matrix m = full.ToG();
    p.SetFillMode(eo ? FillModeAlternate : FillModeWinding);
    g_.SetTransform(&ident);
    g_.SetTransform(&m);
    SolidBrush br(st_.fill);
    g_.FillPath(&br, &p);
    g_.SetTransform(&ident);
    ++marks_;
    path_.Reset();
    hasPath_ = false;
}

void Interp::StrokePath() {
    if (!hasPath_) return;
    Matrix ident(1, 0, 0, 1, 0, 0);
    GraphicsPath p;
    p.AddPath(&path_, false);
    Mat full = Mat::Mul(st_.ctm, base_);
    Matrix m = full.ToG();
    g_.SetTransform(&ident);
    g_.SetTransform(&m);
    Pen pen(st_.stroke, std::max(0.05f, st_.lw));
    if (st_.dash.size() >= 2) {
        std::vector<REAL> d;
        for (float v : st_.dash) d.push_back((REAL)std::max(0.01f, v));
        if (d.size() % 2) d.push_back(d.back());
        pen.SetDashPattern(d.data(), (INT)d.size());
    }
    g_.DrawPath(&pen, &p);
    g_.SetTransform(&ident);
    ++marks_;
    path_.Reset();
    hasPath_ = false;
}

void Interp::ClipPath(bool eo) {
    if (!hasPath_) return;
    GraphicsPath p;
    p.AddPath(&path_, false);
    Mat full = Mat::Mul(st_.ctm, base_);
    Matrix m = full.ToG();
    Matrix ident(1, 0, 0, 1, 0, 0);
    g_.SetTransform(&ident);
    p.Transform(&m);
    Region r(&p);
    g_.SetClip(&r, CombineModeIntersect);
    path_.Reset();
    hasPath_ = false;
    (void)eo;
}

void Interp::Show(const std::string& s, bool moveBy) {
    if (s.empty()) return;
    std::wstring ws;
    for (unsigned char c : s) ws.push_back((wchar_t)c);

    FontStyle fs = FontStyleRegular;
    if (st_.font.bold && st_.font.italic) fs = FontStyleBoldItalic;
    else if (st_.font.bold) fs = FontStyleBold;
    else if (st_.font.italic) fs = FontStyleItalic;

    double sz = st_.font.size > 0.01 ? st_.font.size : 12;
    Font font(st_.font.family.c_str(), 1.0f, fs, UnitPixel);
    if (font.GetLastStatus() != Ok) {
        Font fb(L"Arial", 1.0f, fs, UnitPixel);
        if (fb.GetLastStatus() != Ok) return;
        // 用备用字体重画
        Mat tr;
        tr.e = (REAL)cx_;
        tr.f = (REAL)cy_;
        Mat glyph;
        glyph.a = (REAL)sz;
        glyph.d = (REAL)sz;
        Mat full = Mat::Mul(glyph, Mat::Mul(tr, Mat::Mul(st_.ctm, base_)));
        Matrix ident(1, 0, 0, 1, 0, 0);
        Matrix m = full.ToG();
        g_.SetTransform(&ident);
        g_.SetTransform(&m);
        g_.ScaleTransform(1.0f, -1.0f);
        SolidBrush br(st_.fill);
        StringFormat fmt;
        fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
        g_.DrawString(ws.c_str(), (INT)ws.size(), &fb, PointF(0, -0.82f), &fmt, &br);
        g_.SetTransform(&ident);
        ++marks_;
    } else {
        Mat tr;
        tr.e = (REAL)cx_;
        tr.f = (REAL)cy_;
        Mat glyph;
        glyph.a = (REAL)sz;
        glyph.d = (REAL)sz;
        Mat full = Mat::Mul(glyph, Mat::Mul(tr, Mat::Mul(st_.ctm, base_)));
        Matrix ident(1, 0, 0, 1, 0, 0);
        Matrix m = full.ToG();
        g_.SetTransform(&ident);
        g_.SetTransform(&m);
        g_.ScaleTransform(1.0f, -1.0f);
        SolidBrush br(st_.fill);
        StringFormat fmt;
        fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
        g_.DrawString(ws.c_str(), (INT)ws.size(), &font, PointF(0, -0.82f), &fmt, &br);
        g_.SetTransform(&ident);
        ++marks_;
    }

    // 推进当前点
    StringFormat fmt;
    fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    RectF bounds;
    g_.MeasureString(ws.c_str(), (INT)ws.size(), &font, PointF(0, 0), &fmt, &bounds);
    double advUser = bounds.Width * sz;
    if (moveBy) cx_ += advUser;
}

void Interp::Op(const std::string& o) {
    PsTrace("op:%s\n", o.c_str());
    // 裸词先当「可执行名字」查用户字典。AI 3.x 的 procset 把 bdef / ldef / m / c / f / g
    // 这些绘制算子全定义在这一层，不查这里，整份文件只剩路径数据、一次 fill 都不会发生。
    {
        Tok v;
        if (Lookup("/" + o, v) && !(v.t == TOp && v.s == o)) {
            if (v.t == TProc) {
                ++depth_;
                ExecList(v.kids);
                --depth_;
            } else if (v.t == TOp) {
                Op(v.s);  // 内建算子的别名（/n /newpath ldef）
            } else {
                stack_.push_back(v);
            }
            return;
        }
    }
    // AI 3.x 短算子兜底：Corel 6 / 老 Illustrator 导出的文件常只写 %%IncludeResource，
    // 不把 procset 内容内嵌进来（Ghostscript 直接报 undefined），这里按 AI 的语义
    // 把它们映射到标准算子，让这类「半成品」AI 至少能出图
    if (o == "m") { Op("moveto"); return; }
    if (o == "l" || o == "L") { Op("lineto"); return; }
    if (o == "c" || o == "C") { Op("curveto"); return; }
    if (o == "v" || o == "V") {
        double y2 = Num(0), x2 = Num(0), y1 = Num(0), x1 = Num(0);
        path_.AddBezier((REAL)cx_, (REAL)cy_, (REAL)cx_, (REAL)cy_, (REAL)x1, (REAL)y1, (REAL)x2,
                        (REAL)y2);
        cx_ = x2;
        cy_ = y2;
        hasPath_ = true;
        return;
    }
    if (o == "y" || o == "Y") {
        double y2 = Num(0), x2 = Num(0), y1 = Num(0), x1 = Num(0);
        path_.AddBezier((REAL)cx_, (REAL)cy_, (REAL)x1, (REAL)y1, (REAL)x2, (REAL)y2, (REAL)x2,
                        (REAL)y2);
        cx_ = x2;
        cy_ = y2;
        hasPath_ = true;
        return;
    }
    if (o == "f") { Op("closepath"); Op("fill"); return; }
    if (o == "F") { Op("fill"); return; }
    if (o == "S") { Op("stroke"); return; }
    if (o == "s") { Op("closepath"); Op("stroke"); return; }
    if (o == "B" || o == "b") { Op("closepath"); Op("fill"); return; }
    if (o == "n" || o == "N") { Op("newpath"); return; }
    if (o == "k" || o == "K") { Op("setcmykcolor"); return; }
    if (o == "g" || o == "G") { Op("setgray"); return; }
    if (o == "w") { Op("setlinewidth"); return; }
    if (o == "d") { Op("setdash"); return; }
    if (o == "J") { Op("setlinecap"); return; }
    if (o == "j") { Op("setlinejoin"); return; }
    if (o == "M") { Op("setmiterlimit"); return; }
    if (o == "i" || o == "u" || o == "U") return;
    // ---- 用户字典与矩阵 ----（AI procset 的兼容层）
    if (o == "stopped") {
        // 本解释器不抛错误：执行一次过程，恒返回 false，让 {fill} stopped 真正把 fill 跑掉
        Tok p;
        if (!stack_.empty()) {
            p = stack_.back();
            stack_.pop_back();
        }
        if (p.t == TProc) {
            ++depth_;
            ExecList(p.kids);
            --depth_;
        }
        Tok t;
        t.t = TNum;
        t.num = 0;
        stack_.push_back(t);
        return;
    }
    if (o == "where") {
        std::string nm;
        Tok t;
        t.t = TNum;
        t.num = 0;
        if (PopName(nm)) {
            Tok v;
            if (Lookup(nm, v)) t.num = 1;
        }
        stack_.push_back(t);
        return;
    }
    if (o == "transform" || o == "itransform") {
        double y = Num(0), x = Num(0);
        Mat full = Mat::Mul(st_.ctm, base_);
        Mat m = full;
        if (o == "itransform") {
            Mat inv;
            if (!full.Inv(inv)) return;
            m = inv;
        }
        Tok tx, ty;
        tx.t = ty.t = TNum;
        tx.num = m.a * x + m.c * y + m.e;
        ty.num = m.b * x + m.d * y + m.f;
        stack_.push_back(tx);
        stack_.push_back(ty);
        return;
    }
    if (o == "pathbbox") {
        RectF r;
        path_.GetBounds(&r);
        Tok v[4];
        for (int k = 0; k < 4; ++k) {
            v[k].t = TNum;
            v[k].num = 0;
        }
        if (hasPath_) {
            v[0].num = r.X;
            v[1].num = r.Y;
            v[2].num = r.X + r.Width;
            v[3].num = r.Y + r.Height;
        }
        for (int k = 0; k < 4; ++k) stack_.push_back(v[k]);
        return;
    }
    if (o == "matrix") {
        Tok arr;
        arr.t = TArr;
        const double id[6] = {1, 0, 0, 1, 0, 0};
        for (int k = 0; k < 6; ++k) {
            Tok n;
            n.t = TNum;
            n.num = id[k];
            arr.kids.push_back(n);
        }
        stack_.push_back(arr);
        return;
    }
    if (o == "currentmatrix") {
        const double v[6] = {st_.ctm.a, st_.ctm.b, st_.ctm.c, st_.ctm.d, st_.ctm.e, st_.ctm.f};
        Tok arr;
        arr.t = TArr;
        for (int k = 0; k < 6; ++k) {
            Tok n;
            n.t = TNum;
            n.num = v[k];
            arr.kids.push_back(n);
        }
        // PS 语义：接受一个数组并写回；这里先把旧数组吃掉，保证栈上只留一份结果
        if (!stack_.empty() && stack_.back().t == TArr) stack_.pop_back();
        stack_.push_back(arr);
        return;
    }
    if (o == "setmatrix") {
        double f = Num(0), e = Num(0), d = Num(1), c = Num(0), b = Num(0), a = Num(1);
        Mat m;
        m.a = (REAL)a;
        m.b = (REAL)b;
        m.c = (REAL)c;
        m.d = (REAL)d;
        m.e = (REAL)e;
        m.f = (REAL)f;
        st_.ctm = m;
        return;
    }
    if (o == "currentflat" || o == "setflat" || o == "currentlinewidth") {
        if (o == "currentflat" || o == "currentlinewidth") {
            Tok t;
            t.t = TNum;
            t.num = (o == "currentflat") ? 1 : st_.lw;
            stack_.push_back(t);
        }
        return;
    }
    // ---- 路径 ----
    if (o == "newpath") {
        path_.Reset();
        hasPath_ = false;
        return;
    }
    if (o == "moveto") {
        cy_ = Num(0);
        cx_ = Num(0);
        path_.StartFigure();
        path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)cx_, (REAL)cy_);
        hasPath_ = true;
        return;
    }
    if (o == "lineto") {
        double y = Num(0), x = Num(0);
        if (!hasPath_) {
            path_.StartFigure();
            path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)cx_, (REAL)cy_);
            hasPath_ = true;
        }
        path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)x, (REAL)y);
        cx_ = x;
        cy_ = y;
        return;
    }
    if (o == "rmoveto") {
        double dy = Num(0), dx = Num(0);
        cx_ += dx;
        cy_ += dy;
        path_.StartFigure();
        path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)cx_, (REAL)cy_);
        hasPath_ = true;
        return;
    }
    if (o == "rlineto") {
        double dy = Num(0), dx = Num(0);
        if (!hasPath_) {
            path_.StartFigure();
            path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)cx_, (REAL)cy_);
            hasPath_ = true;
        }
        path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)(cx_ + dx), (REAL)(cy_ + dy));
        cx_ += dx;
        cy_ += dy;
        return;
    }
    if (o == "curveto") {
        double y3 = Num(0), x3 = Num(0), y2 = Num(0), x2 = Num(0), y1 = Num(0), x1 = Num(0);
        path_.AddBezier((REAL)cx_, (REAL)cy_, (REAL)x1, (REAL)y1, (REAL)x2, (REAL)y2, (REAL)x3,
                        (REAL)y3);
        cx_ = x3;
        cy_ = y3;
        hasPath_ = true;
        return;
    }
    if (o == "rcurveto") {
        double y3 = Num(0), x3 = Num(0), y2 = Num(0), x2 = Num(0), y1 = Num(0), x1 = Num(0);
        double ox = cx_, oy = cy_;
        path_.AddBezier((REAL)ox, (REAL)oy, (REAL)(ox + x1), (REAL)(oy + y1), (REAL)(ox + x2),
                        (REAL)(oy + y2), (REAL)(ox + x3), (REAL)(oy + y3));
        cx_ = ox + x3;
        cy_ = oy + y3;
        hasPath_ = true;
        return;
    }
    if (o == "closepath") {
        if (hasPath_) path_.CloseFigure();
        return;
    }
    if (o == "arc" || o == "arcn") {
        double a2 = Num(0), a1 = Num(0), rr = Num(0), yy = Num(0), xx = Num(0);
        const double PI = 3.14159265358979323846;
        const double TWO = 2 * PI;
        double sweep = a2 - a1;
        if (o == "arc") {
            while (sweep <= 1e-9) sweep += TWO;
        } else {
            while (sweep >= -1e-9) sweep -= TWO;
        }
        int seg = (int)ceil(fabs(sweep) / (PI / 2));
        if (seg < 1) seg = 1;
        double step = sweep / seg;
        double sx = xx + rr * cos(a1), sy = yy + rr * sin(a1);
        if (!hasPath_) {
            cx_ = sx;
            cy_ = sy;
            path_.StartFigure();
            path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)cx_, (REAL)cy_);
            hasPath_ = true;
        } else {
            path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)sx, (REAL)sy);
        }
        double ang = a1;
        for (int i = 0; i < seg; ++i) {
            double next = ang + step;
            double h = 4.0 / 3.0 * tan(step / 4.0) * rr;
            double p0x = xx + rr * cos(ang), p0y = yy + rr * sin(ang);
            double p3x = xx + rr * cos(next), p3y = yy + rr * sin(next);
            double c1x = p0x - h * sin(ang), c1y = p0y + h * cos(ang);
            double c2x = p3x + h * sin(next), c2y = p3y - h * cos(next);
            path_.AddBezier((REAL)p0x, (REAL)p0y, (REAL)c1x, (REAL)c1y, (REAL)c2x, (REAL)c2y,
                            (REAL)p3x, (REAL)p3y);
            ang = next;
        }
        cx_ = xx + rr * cos(a2);
        cy_ = yy + rr * sin(a2);
        return;
    }
    if (o == "fill" || o == "eofill") {
        FillPath(o == "eofill");
        return;
    }
    if (o == "rectfill" || o == "rectstroke" || o == "rectclip") {
        double hh = Num(0), ww = Num(0), yy = Num(0), xx = Num(0);
        GraphicsPath r;
        r.StartFigure();
        r.AddLine((REAL)xx, (REAL)yy, (REAL)(xx + ww), (REAL)yy);
        r.AddLine((REAL)(xx + ww), (REAL)yy, (REAL)(xx + ww), (REAL)(yy + hh));
        r.AddLine((REAL)(xx + ww), (REAL)(yy + hh), (REAL)xx, (REAL)(yy + hh));
        r.AddLine((REAL)xx, (REAL)(yy + hh), (REAL)xx, (REAL)yy);
        r.CloseFigure();
        GraphicsPath save;
        save.AddPath(&path_, false);
        bool had = hasPath_;
        path_.Reset();
        path_.AddPath(&r, false);
        hasPath_ = true;
        if (o == "rectfill") FillPath(false);
        else if (o == "rectstroke") StrokePath();
        else ClipPath(false);
        if (had) {
            path_.Reset();
            path_.AddPath(&save, false);
            hasPath_ = true;
        }
        return;
    }
    if (o == "stroke") {
        StrokePath();
        return;
    }
    if (o == "clip" || o == "eoclip") {
        ClipPath(o == "eoclip");
        return;
    }

    // ---- 状态 ----
    if (o == "gsave") {
        GState s = st_;
        s.gdi = g_.Save();
        gstack_.push_back(s);
        return;
    }
    if (o == "grestore" || o == "grestoreall") {
        if (!gstack_.empty()) {
            GState s = gstack_.back();
            gstack_.pop_back();
            if (s.gdi) g_.Restore(s.gdi);
            st_ = s;
        }
        return;
    }
    if (o == "translate") {
        double dy = Num(0), dx = Num(0);
        Mat m;
        m.e = (REAL)dx;
        m.f = (REAL)dy;
        st_.ctm = Mat::Mul(m, st_.ctm);
        return;
    }
    if (o == "scale") {
        double sy = Num(1), sx = Num(1);
        Mat m;
        m.a = (REAL)sx;
        m.d = (REAL)sy;
        st_.ctm = Mat::Mul(m, st_.ctm);
        return;
    }
    if (o == "rotate") {
        double deg = Num(0);
        double r = deg * 3.14159265358979323846 / 180.0;
        Mat m;
        m.a = (REAL)cos(r);
        m.b = (REAL)sin(r);
        m.c = (REAL)-sin(r);
        m.d = (REAL)cos(r);
        st_.ctm = Mat::Mul(m, st_.ctm);
        return;
    }
    if (o == "concat") {
        // AI procset 里 currentmatrix 存下的是矩阵数组，concat 直接吃它
        if (!stack_.empty() && stack_.back().t == TArr && stack_.back().kids.size() >= 6) {
            double v[6] = {1, 0, 0, 1, 0, 0};
            Tok arr = stack_.back();
            stack_.pop_back();
            for (int k = 0; k < 6; ++k)
                if (arr.kids[k].t == TNum) v[k] = arr.kids[k].num;
            Mat mm;
            mm.a = (REAL)v[0];
            mm.b = (REAL)v[1];
            mm.c = (REAL)v[2];
            mm.d = (REAL)v[3];
            mm.e = (REAL)v[4];
            mm.f = (REAL)v[5];
            st_.ctm = Mat::Mul(mm, st_.ctm);
            return;
        }
        double f = Num(0), e = Num(0), d = Num(1), c = Num(0), b = Num(0), a = Num(1);
        Mat m;
        m.a = (REAL)a;
        m.b = (REAL)b;
        m.c = (REAL)c;
        m.d = (REAL)d;
        m.e = (REAL)e;
        m.f = (REAL)f;
        st_.ctm = Mat::Mul(m, st_.ctm);
        return;
    }
    if (o == "initmatrix" || o == "initgraphics") {
        st_.ctm = Mat();
        st_.fill = Color(255, 0, 0, 0);
        st_.stroke = Color(255, 0, 0, 0);
        st_.lw = 1;
        st_.dash.clear();
        st_.font = FontSel();
        return;
    }
    if (o == "setlinewidth") {
        st_.lw = (float)Num(1);
        return;
    }
    if (o == "setlinecap" || o == "setlinejoin" || o == "setmiterlimit") {
        Num(0);
        return;
    }
    if (o == "setdash") {
        st_.dash.clear();
        if (stack_.size() >= 2) {
            Tok phase = stack_.back();
            stack_.pop_back();
            Tok arr = stack_.back();
            stack_.pop_back();
            if (arr.t == TArr) {
                for (auto& e : arr.kids)
                    if (e.t == TNum) st_.dash.push_back((float)e.num);
            }
        }
        return;
    }

    // ---- 颜色 ----
    if (o == "setgray") {
        double v = Num(0);
        BYTE b = (BYTE)std::max(0.0, std::min(255.0, v * 255.0));
        st_.fill = st_.stroke = Color(255, b, b, b);
        return;
    }
    if (o == "setrgbcolor") {
        double bb = Num(0), gg = Num(0), rr = Num(1);
        st_.fill = st_.stroke =
            Color(255, (BYTE)std::max(0.0, std::min(255.0, rr * 255)),
                  (BYTE)std::max(0.0, std::min(255.0, gg * 255)),
                  (BYTE)std::max(0.0, std::min(255.0, bb * 255)));
        return;
    }
    if (o == "sethsbcolor") {
        double v = Num(0), s = Num(0), h = Num(0);
        h = h - floor(h);
        double c = v * s;
        double x = c * (1 - fabs(fmod(h * 6, 2) - 1));
        double m = v - c;
        double R = 0, G = 0, B = 0;
        int seg = (int)(h * 6);
        switch (seg) {
            case 0: R = c; G = x; break;
            case 1: R = x; G = c; break;
            case 2: G = c; B = x; break;
            case 3: G = x; B = c; break;
            case 4: R = x; B = c; break;
            default: R = c; B = x; break;
        }
        st_.fill = st_.stroke =
            Color(255, (BYTE)((R + m) * 255), (BYTE)((G + m) * 255), (BYTE)((B + m) * 255));
        return;
    }
    if (o == "setcmykcolor") {
        double k = Num(0), y = Num(0), m = Num(0), c = Num(0);
        st_.fill = st_.stroke = Color(255,
                                      (BYTE)std::max(0.0, std::min(255.0, (1 - std::min(1.0, c + k)) * 255)),
                                      (BYTE)std::max(0.0, std::min(255.0, (1 - std::min(1.0, m + k)) * 255)),
                                      (BYTE)std::max(0.0, std::min(255.0, (1 - std::min(1.0, y + k)) * 255)));
        return;
    }

    // ---- 字体与文本 ----
    if (o == "findfont") {
        std::string nm;
        if (stack_.empty()) return;
        Tok t = stack_.back();
        stack_.pop_back();
        if (t.t == TName) nm = t.s;
        Tok f;
        f.t = TOp;
        f.s = "fontsel:" + nm;
        stack_.push_back(f);
        return;
    }
    if (o == "scalefont") {
        double sz = Num(1);
        if (stack_.empty()) return;
        Tok t = stack_.back();
        stack_.pop_back();
        if (t.t == TOp && t.s.rfind("fontsel:", 0) == 0) {
            Tok f;
            f.t = TOp;
            f.s = t.s + "@" + std::to_string(sz);
            stack_.push_back(f);
        }
        return;
    }
    if (o == "setfont") {
        if (stack_.empty()) return;
        Tok t = stack_.back();
        stack_.pop_back();
        if (t.t == TOp && t.s.rfind("fontsel:", 0) == 0) {
            std::string body = t.s.substr(8);
            size_t at = body.find('@');
            std::string nm = body;
            double sz = 12;
            if (at != std::string::npos) {
                nm = body.substr(0, at);
                sz = atof(body.c_str() + at + 1);
            }
            st_.font = FontFromPsName(nm, sz);
        }
        return;
    }
    if (o == "charpath") {
        // <string> <bool> charpath：把字形轮廓并进当前路径（AI 的 EPS 常把文字转曲成这样）
        double wantFill = Num(0);
        std::string s;
        if (!PopStr(s)) return;
        std::wstring ws;
        for (unsigned char c : s) ws.push_back((wchar_t)c);
        FontStyle fs2 = FontStyleRegular;
        if (st_.font.bold && st_.font.italic) fs2 = FontStyleBoldItalic;
        else if (st_.font.bold) fs2 = FontStyleBold;
        else if (st_.font.italic) fs2 = FontStyleItalic;
        double sz2 = st_.font.size > 0.01 ? st_.font.size : 12;
        Font fnt(st_.font.family.c_str(), 1.0f, fs2, UnitPixel);
        if (fnt.GetLastStatus() != Ok) return;
        GraphicsPath gp;
        StringFormat fmt2(StringFormat::GenericTypographic());
        FontFamily fam;
        fnt.GetFamily(&fam);
        gp.AddString(ws.c_str(), (INT)ws.size(), &fam, (INT)fs2, 1.0f,
                     RectF(0, 0, 2000, 2000), &fmt2);
        if (gp.GetPointCount() <= 0) return;
        Matrix mx((REAL)sz2, 0, 0, (REAL)-sz2, (REAL)cx_, (REAL)cy_);
        gp.Transform(&mx);
        if (!hasPath_) path_.StartFigure();
        path_.AddPath(&gp, false);
        hasPath_ = true;
        (void)wantFill;
        return;
    }
    if (o == "show") {
        std::string s;
        if (PopStr(s)) Show(s, true);
        return;
    }
    if (o == "ashow" || o == "widthshow" || o == "awidthshow") {
        std::string s;
        // 简化：吃掉多余参数后按 show 处理
        if (o == "ashow") {
            Num(0); Num(0);
        } else if (o == "widthshow") {
            Num(0); Num(0); Num(0);
        } else {
            Num(0); Num(0); Num(0); Num(0); Num(0);
        }
        if (PopStr(s)) Show(s, true);
        return;
    }
    if (o == "xshow" || o == "yshow" || o == "xyshow") {
        std::string s;
        if (stack_.size() >= 2) {
            stack_.pop_back();
        }
        if (PopStr(s)) Show(s, true);
        return;
    }
    if (o == "stringwidth") {
        std::string s;
        if (PopStr(s)) {
            StringFormat fmt;
            fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
            double sz = st_.font.size > 0.01 ? st_.font.size : 12;
            Font font(st_.font.family.c_str(), 1.0f, FontStyleRegular, UnitPixel);
            RectF b;
            if (font.GetLastStatus() == Ok) {
                std::wstring ws;
                for (unsigned char c : s) ws.push_back((wchar_t)c);
                g_.MeasureString(ws.c_str(), (INT)ws.size(), &font, PointF(0, 0), &fmt, &b);
            }
            Tok w;
            w.t = TNum;
            w.num = b.Width * sz;
            Tok z;
            z.t = TNum;
            z.num = 0;
            stack_.push_back(w);
            stack_.push_back(z);
        }
        return;
    }
    if (o == "currentpoint") {
        Tok x, y;
        x.t = y.t = TNum;
        x.num = cx_;
        y.num = cy_;
        stack_.push_back(x);
        stack_.push_back(y);
        return;
    }

    // ---- 栈与字典 ----
    if (o == "pop") {
        if (!stack_.empty()) stack_.pop_back();
        return;
    }
    if (o == "dup") {
        if (!stack_.empty()) stack_.push_back(stack_.back());
        return;
    }
    if (o == "exch") {
        if (stack_.size() >= 2) std::swap(stack_[stack_.size() - 1], stack_[stack_.size() - 2]);
        return;
    }
    if (o == "index") {
        int n = (int)Num(0);
        if (n >= 0 && (int)stack_.size() > n) stack_.push_back(stack_[stack_.size() - 1 - n]);
        return;
    }
    if (o == "clear") {
        stack_.clear();
        return;
    }
    // ---- 复合对象与遍历 ----（AI procset 的 v / y 曲线要用 6 2 roll；文本描边路径要用 copy/put/forall）
    if (o == "copy") {
        int n = (int)Num(0);
        if (n > 0 && (int)stack_.size() >= n) {
            size_t base = stack_.size() - (size_t)n;
            for (int k = 0; k < n; ++k) stack_.push_back(stack_[base + (size_t)k]);
        }
        return;
    }
    if (o == "roll") {
        int j = (int)Num(0), n = (int)Num(0);
        if (n <= 0 || (int)stack_.size() < n) return;
        size_t base = stack_.size() - (size_t)n;
        std::vector<Tok> tmp(stack_.begin() + base, stack_.end());
        int jj = ((j % n) + n) % n;
        std::vector<Tok> rot((size_t)n);
        for (int k = 0; k < n; ++k) rot[(size_t)((k + jj) % n)] = tmp[(size_t)k];
        for (int k = 0; k < n; ++k) stack_[base + (size_t)k] = rot[(size_t)k];
        return;
    }
    if (o == "array") {
        int n = (int)Num(0);
        Tok a;
        a.t = TArr;
        for (int k = 0; k < n && k < 8192; ++k) {
            Tok z;
            z.t = TNum;
            z.num = 0;
            a.kids.push_back(z);
        }
        stack_.push_back(a);
        return;
    }
    if (o == "length") {
        Tok t;
        t.t = TNum;
        t.num = 0;
        if (!stack_.empty()) {
            Tok v = stack_.back();
            stack_.pop_back();
            if (v.t == TStr) t.num = (double)v.s.size();
            else if (v.t == TArr || v.t == TProc) t.num = (double)v.kids.size();
        }
        stack_.push_back(t);
        return;
    }
    if (o == "get") {
        int idx = (int)Num(0);
        Tok out;
        out.t = TNull;
        if (!stack_.empty()) {
            Tok v = stack_.back();
            stack_.pop_back();
            if (v.t == TArr && idx >= 0 && (size_t)idx < v.kids.size()) {
                out = v.kids[(size_t)idx];
            } else if (v.t == TStr && idx >= 0 && idx < 256 && (size_t)idx < v.s.size()) {
                out.t = TNum;
                out.num = (unsigned char)v.s[(size_t)idx];
            }
        }
        stack_.push_back(out);
        return;
    }
    if (o == "put") {
        Tok val;
        if (!stack_.empty()) {
            val = stack_.back();
            stack_.pop_back();
        }
        int idx = (int)Num(0);
        if (!stack_.empty() && stack_.back().t == TArr && idx >= 0 &&
            (size_t)idx < stack_.back().kids.size()) {
            stack_.back().kids[(size_t)idx] = val;   // put 不弹出数组本身
        }
        return;
    }
    if (o == "forall") {
        Tok proc;
        if (!stack_.empty()) {
            proc = stack_.back();
            stack_.pop_back();
        }
        Tok arr;
        if (!stack_.empty()) {
            arr = stack_.back();
            stack_.pop_back();
        }
        if (proc.t != TProc) return;
        if (arr.t == TArr || arr.t == TProc) {
            for (size_t k = 0; k < arr.kids.size() && !stop_; ++k) {
                stack_.push_back(arr.kids[k]);
                ++depth_;
                ExecList(proc.kids);
                --depth_;
            }
        } else if (arr.t == TStr) {
            for (char c : arr.s) {
                Tok t;
                t.t = TNum;
                t.num = (unsigned char)c;
                stack_.push_back(t);
                ++depth_;
                ExecList(proc.kids);
                --depth_;
                if (stop_) break;
            }
        }
        return;
    }
    if (o == "def") {
        std::string nm;
        if (stack_.empty()) {
            PsTrace("def: empty stack\n");
            return;
        }
        Tok val = stack_.back();
        stack_.pop_back();
        if (!PopName(nm)) {
            PsTrace("def: no name, valtype=%d\n", (int)val.t);
            return;
        }
        defs_[nm] = val;
        return;
    }
    if (o == "load") {
        std::string nm;
        if (!PopName(nm)) return;
        Tok v;
        if (Lookup(nm, v)) {
            stack_.push_back(v);
        } else {
            // 用户字典里没有，就把名字本身当算子交还给后续执行（/n /newpath ldef 这类别名）
            Tok op;
            op.t = TOp;
            op.s = nm.size() > 1 ? nm.substr(1) : nm;
            stack_.push_back(op);
        }
        return;
    }
    if (o == "begin" || o == "end" || o == "dict" || o == "dictbegin" || o == "dictend" ||
        o == "bind" || o == "save" || o == "restore" || o == "readonly" || o == "noaccess")
        return;
    if (o == "if") {
        Tok proc;
        if (stack_.empty()) return;
        proc = stack_.back();
        stack_.pop_back();
        double cond = Num(0);
        if (cond != 0 && proc.t == TProc) {
            ++depth_;
            ExecList(proc.kids);
            --depth_;
        }
        return;
    }
    if (o == "ifelse") {
        if (stack_.size() < 2) return;
        Tok pF = stack_.back();
        stack_.pop_back();
        Tok pT = stack_.back();
        stack_.pop_back();
        double cond = Num(0);
        const Tok& chosen = (cond != 0) ? pT : pF;
        if (chosen.t == TProc) {
            ++depth_;
            ExecList(chosen.kids);
            --depth_;
        }
        return;
    }
    if (o == "for") {
        if (stack_.size() < 4) return;
        Tok proc = stack_.back();
        stack_.pop_back();
        double by = Num(1), to = Num(0), from = Num(0);
        if (proc.t != TProc || by == 0) return;
        for (double v = from; (by > 0 ? v <= to + 1e-9 : v >= to - 1e-9); v += by) {
            Tok n;
            n.t = TNum;
            n.num = v;
            stack_.push_back(n);
            ++depth_;
            ExecList(proc.kids);
            --depth_;
            if (stop_ || depth_ > 60) break;
        }
        return;
    }
    if (o == "repeat") {
        Tok proc;
        if (stack_.empty()) return;
        proc = stack_.back();
        stack_.pop_back();
        int cnt = (int)Num(0);
        if (proc.t != TProc) return;
        for (int i = 0; i < cnt && i < 10000; ++i) {
            ++depth_;
            ExecList(proc.kids);
            --depth_;
            if (stop_) break;
        }
        return;
    }

    // ---- 算术 ----
    if (o == "add") { double b = Num(0), a = Num(0); Tok t; t.t = TNum; t.num = a + b; stack_.push_back(t); return; }
    if (o == "sub") { double b = Num(0), a = Num(0); Tok t; t.t = TNum; t.num = a - b; stack_.push_back(t); return; }
    if (o == "mul") { double b = Num(0), a = Num(0); Tok t; t.t = TNum; t.num = a * b; stack_.push_back(t); return; }
    if (o == "div") { double b = Num(1), a = Num(0); Tok t; t.t = TNum; t.num = (b != 0) ? a / b : 0; stack_.push_back(t); return; }
    if (o == "idiv") { double b = Num(1), a = Num(0); Tok t; t.t = TNum; t.num = (int)((b != 0) ? a / b : 0); stack_.push_back(t); return; }
    if (o == "mod") { double b = Num(1), a = Num(0); Tok t; t.t = TNum; t.num = (b != 0) ? fmod(a, b) : 0; stack_.push_back(t); return; }
    if (o == "neg") { double a = Num(0); Tok t; t.t = TNum; t.num = -a; stack_.push_back(t); return; }
    if (o == "abs") { double a = Num(0); Tok t; t.t = TNum; t.num = fabs(a); stack_.push_back(t); return; }
    if (o == "sqrt") { double a = Num(0); Tok t; t.t = TNum; t.num = a > 0 ? sqrt(a) : 0; stack_.push_back(t); return; }
    if (o == "sin") { double a = Num(0); Tok t; t.t = TNum; t.num = sin(a * 3.14159265358979323846 / 180); stack_.push_back(t); return; }
    if (o == "cos") { double a = Num(0); Tok t; t.t = TNum; t.num = cos(a * 3.14159265358979323846 / 180); stack_.push_back(t); return; }
    if (o == "atan") { double b = Num(0), a = Num(1); Tok t; t.t = TNum; t.num = atan2(b, a) * 180 / 3.14159265358979323846; stack_.push_back(t); return; }
    if (o == "floor") { double a = Num(0); Tok t; t.t = TNum; t.num = floor(a); stack_.push_back(t); return; }
    if (o == "ceiling") { double a = Num(0); Tok t; t.t = TNum; t.num = ceil(a); stack_.push_back(t); return; }
    if (o == "round") { double a = Num(0); Tok t; t.t = TNum; t.num = floor(a + 0.5); stack_.push_back(t); return; }
    if (o == "eq" || o == "ne" || o == "gt" || o == "lt" || o == "ge" || o == "le") {
        double b = Num(0), a = Num(0);
        bool r = false;
        if (o == "eq") r = (a == b);
        else if (o == "ne") r = (a != b);
        else if (o == "gt") r = (a > b);
        else if (o == "lt") r = (a < b);
        else if (o == "ge") r = (a >= b);
        else r = (a <= b);
        Tok t;
        t.t = TNum;
        t.num = r ? 1 : 0;
        stack_.push_back(t);
        return;
    }
    if (o == "not") {
        double a = Num(0);
        Tok t;
        t.t = TNum;
        t.num = (a == 0) ? 1 : 0;
        stack_.push_back(t);
        return;
    }
    if (o == "and" || o == "or") {
        double b = Num(0), a = Num(0);
        Tok t;
        t.t = TNum;
        t.num = (o == "and") ? (((a != 0) && (b != 0)) ? 1 : 0) : (((a != 0) || (b != 0)) ? 1 : 0);
        stack_.push_back(t);
        return;
    }
    if (o == "true" || o == "false") {
        Tok t;
        t.t = TNum;
        t.num = (o == "true") ? 1 : 0;
        stack_.push_back(t);
        return;
    }

    // ---- 位图与渐变 ----
    if (o == "image") {
        if (getenv("PS_DEBUG")) fprintf(stderr, "op image stack=%zu\n", stack_.size());
        DrawImageOp(false);
        return;
    }
    if (o == "imagemask") {
        DrawImageOp(true);
        return;
    }
    if (o == "colorimage") {
        // Level 1 彩色写法已经吃掉了标志位，按 RGB 走同一条路
        DrawImageOp(false);
        return;
    }
    if (o == "shfill" || o == "sh") {
        ShFill();
        return;
    }
    if (o == "selectfont") {
        // Level 2：<fontdict> <size> selectfont
        double sz = Num(12);
        if (!stack_.empty() && stack_.back().t == TDict) {
            Tok d = stack_.back();
            stack_.pop_back();
            std::string nm = "Helvetica";
            if (const Tok* f = DictGet(d, "FontName"))
                if (f->t == TName) nm = f->s;
            st_.font = FontFromPsName(nm, sz > 0.01 ? sz : 12);
        } else if (!stack_.empty() && stack_.back().t == TOp &&
                   stack_.back().s.rfind("fontsel:", 0) == 0) {
            std::string body = stack_.back().s.substr(8);
            stack_.pop_back();
            st_.font = FontFromPsName(body, sz > 0.01 ? sz : 12);
        }
        return;
    }
    if (o == "setcolorspace" || o == "setcolor") {
        // 颜色空间描述与 Level 2 的 setcolor：取出分量按 DeviceRGB/Gray 近似
        if (o == "setcolor" && !stack_.empty() && stack_.back().t == TArr) {
            Tok a = stack_.back();
            stack_.pop_back();
            if (!a.kids.empty() && a.kids[0].t == TNum) {
                double v0 = a.kids[0].num;
                double g = 1 - std::max(0.0, std::min(1.0, v0));
                BYTE gray = (BYTE)(g * 255);
                st_.fill = st_.stroke = Color(255, gray, gray, gray);
            } else if (a.kids.size() >= 3) {
                double r = 1 - a.kids[0].num, gg = 1 - a.kids[1].num, b = 1 - a.kids[2].num;
                st_.fill = st_.stroke = Color(255, (BYTE)(std::max(0.0, std::min(1.0, r)) * 255),
                                              (BYTE)(std::max(0.0, std::min(1.0, gg)) * 255),
                                              (BYTE)(std::max(0.0, std::min(1.0, b)) * 255));
            }
        }
        return;
    }
    if (o == "currentfile") {
        Tok t;
        t.t = TStr;
        stack_.push_back(t);
        return;
    }

    // ---- 页面 ----
    if (o == "showpage") {
        ++pageCount_;
        stop_ = true;
        return;
    }
    // 其余未知操作符：忽略
}

// ---------------- 入口 ----------------

bool FindBoundingBox(const std::string& src, double bb[4]) {
    bb[0] = bb[1] = 0;
    bb[2] = 612;
    bb[3] = 792;
    bool found = false;
    const char* keys[2] = {"%%HiResBoundingBox:", "%%BoundingBox:"};
    for (int ki = 0; ki < 2 && !found; ++ki) {
        size_t p = src.find(keys[ki]);
        if (p == std::string::npos) continue;
        const char* s = src.c_str() + p + strlen(keys[ki]);
        double v[4] = {0, 0, 0, 0};
        if (sscanf(s, "%lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]) == 4 && v[2] > v[0] &&
            v[3] > v[1]) {
            for (int i = 0; i < 4; ++i) bb[i] = v[i];
            found = true;
        }
    }    if (!found) {
        // 有些 EPS 用整数坐标且带 bounding box 的变体，退而求其次用 PageBoundingBox
        size_t p = src.find("%%PageBoundingBox:");
        if (p != std::string::npos) {
            const char* s = src.c_str() + p + strlen("%%PageBoundingBox:");
            double v[4] = {0, 0, 0, 0};
            if (sscanf(s, "%lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]) == 4 && v[2] > v[0] &&
                v[3] > v[1]) {
                for (int i = 0; i < 4; ++i) bb[i] = v[i];
                found = true;
            }
        }
    }
    return found;
}

}  // namespace

// ---------------- 预处理：把内联图像数据变成普通字符串 ----------------
// Illustrator/Corel 导出的 EPS 把位图放进 %%BeginBinary…%%EndBinary（二进制）或
// <~ … ~>（ASCII85），再由 image 的 datasrc 过程用 currentfile 一边读一边喂。
// 本解释器没有文件流对象，所以先把这些数据段解码成十六进制串就地内联，
// 再把 "w h bits { … currentfile … } image" 里的过程换成这个字符串——
// 栈顺序天然正确，后面的 image 就能像读普通字符串一样拿到位图。

static bool A85Decode(const std::string& in, std::vector<uint8_t>& out) {
    unsigned int acc = 0;
    int cnt = 0;
    out.clear();
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f') continue;
        if (c == '~') break;
        if (c == 'z') {
            if (cnt) return false;
            out.insert(out.end(), 4, 0);
            continue;
        }
        if (c < '!' || c > 'u') return false;
        acc = acc * 85u + (unsigned int)(c - '!');
        if (++cnt == 5) {
            out.push_back((uint8_t)(acc >> 24));
            out.push_back((uint8_t)(acc >> 16));
            out.push_back((uint8_t)(acc >> 8));
            out.push_back((uint8_t)acc);
            acc = 0;
            cnt = 0;
        }
    }
    if (cnt) {
        if (cnt == 1) return false;
        for (int k = cnt; k < 5; ++k) acc = acc * 85u + 84u;
        for (int k = 0; k < cnt - 1; ++k) out.push_back((uint8_t)(acc >> (24 - 8 * k)));
    }
    return !out.empty();
}

static std::string HexOf(const std::vector<uint8_t>& d) {
    std::string s;
    s.reserve(d.size() * 2 + 2);
    s.push_back('<');
    for (size_t i = 0; i < d.size(); ++i) {
        static const char* kHex = "0123456789abcdef";
        s.push_back(kHex[d[i] >> 4]);
        s.push_back(kHex[d[i] & 15]);
    }
    s.push_back('>');
    return s;
}

static size_t MatchBrace(const std::string& s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); ++i) {
        char c = s[i];
        if (c == '{') {
            ++depth;
        } else if (c == '}') {
            if (--depth == 0) return i;
        } else if (c == '%') {
            while (i < s.size() && s[i] != '\n') ++i;
        } else if (c == '(') {  // 跳过字符串，避免里面的括号干扰
            int d = 1;
            ++i;
            while (i < s.size() && d > 0) {
                if (s[i] == '\\') {
                    ++i;
                } else if (s[i] == '(') {
                    ++d;
                } else if (s[i] == ')') {
                    --d;
                }
                ++i;
            }
            --i;
        }
    }
    return std::string::npos;
}

static void InlinePsImageData(std::string& src) {
    // 1) %%BeginBinary … %%EndBinary → 十六进制串（原来是整体拒绝，位图会缺）
    size_t p = 0;
    while ((p = src.find("%%BeginBinary", p)) != std::string::npos) {
        size_t ls = src.find('\n', p);
        if (ls == std::string::npos) break;
        size_t ds = ls + 1;
        size_t de = src.find("%%EndBinary", ds);
        if (de == std::string::npos) break;
        std::vector<uint8_t> bytes(src.begin() + ds, src.begin() + de);
        while (!bytes.empty() && (bytes.back() == '\r' || bytes.back() == '\n')) bytes.pop_back();
        std::string hex = HexOf(bytes);
        size_t ee = src.find('\n', de);
        if (ee == std::string::npos) ee = src.size() - 1;
        src.replace(p, ee - p + 1, hex);
        p += hex.size();
    }

    // 2) <~ … ~> ASCII85 → 十六进制串
    p = 0;
    while ((p = src.find("<~", p)) != std::string::npos) {
        size_t e = src.find("~>", p);
        if (e == std::string::npos) break;
        std::vector<uint8_t> bytes;
        if (!A85Decode(src.substr(p + 2, e - p - 2), bytes)) {
            p = e + 2;
            continue;
        }
        std::string hex = HexOf(bytes);
        src.replace(p, e + 2 - p, hex);
        p += hex.size();
    }

    // 3) "… { … currentfile … } image  <数据>"：把过程换成数据串，删掉 image 后面的数据
    p = 0;
    while ((p = src.find('{', p)) != std::string::npos) {
        size_t b = MatchBrace(src, p);
        if (b == std::string::npos) break;
        std::string body = src.substr(p, b - p + 1);
        if (body.find("currentfile") == std::string::npos) {
            p = b + 1;
            continue;
        }
        size_t im = src.find("image", b);
        if (im == std::string::npos || im - b > 64) {  // 过程后面跟着的不是 image，放过
            p = b + 1;
            continue;
        }
        size_t q = im + 5;
        while (q < src.size() && isspace((unsigned char)src[q])) ++q;
        if (q >= src.size() || src[q] != '<') {
            p = b + 1;
            continue;
        }
        size_t gt = src.find('>', q);
        if (gt == std::string::npos) break;
        std::string hex = src.substr(q, gt - q + 1);
        src.erase(q, gt - q + 1);              // 先删后面的数据段（在 p 之后，不影响 p）
        src.replace(p, b - p + 1, hex);        // 再用数据串顶替过程
        p += hex.size();
    }
}

bool DecodePsFile(const std::wstring& path, DIB32& out, int maxDim) {
    out = DIB32();
    PsTrace("ps: enter size-file\n");

    std::vector<uint8_t> raw;
    if (!ReadWholeFile(path, raw)) return false;
    if (raw.size() < 32) return false;
    if (raw.size() > 32u * 1024 * 1024) return false;

    std::string src((const char*)raw.data(), raw.size());
    if (src.compare(0, 4, "%!PS") != 0 && src.find("%!PS") == std::string::npos) return false;
    // 含二进制/压缩软数据的 EPS 不再整体拒绝：先把内联图像数据解码成十六进制串，
    // 让矢量和位图都能画；解不干净的流最多缺一张图，比整体退回系统缩略图好。
    InlinePsImageData(src);
    // 可打印比例过低说明是二进制
    size_t printable = 0, sample = std::min<size_t>(src.size(), 65536);
    for (size_t i = 0; i < sample; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\n' || c == '\r' || c == '\t' || (c >= 32 && c < 127)) ++printable;
    }
    if (sample > 0 && printable * 100 < sample * 90) return false;

    double bb[4];
    bool hasBB = FindBoundingBox(src, bb);
    double bw = bb[2] - bb[0], bh = bb[3] - bb[1];
    if (bw <= 1 || bh <= 1) return false;

    int capDim = maxDim > 0 ? maxDim : 1600;
    double scale = std::min((double)capDim / std::max(bw, bh), 3.0);
    if (scale <= 0.01) scale = 1;
    int devW = (int)std::max(1.0, floor(bw * scale + 0.5));
    int devH = (int)std::max(1.0, floor(bh * scale + 0.5));

    Bitmap bmp(devW, devH, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return false;

    bool marked = false;
    {
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.SetCompositingQuality(CompositingQualityHighQuality);
        g.Clear(Color(255, 255, 255, 255));

        Mat base;
        base.a = (REAL)scale;
        base.d = (REAL)-scale;
        base.e = (REAL)(-bb[0] * scale);
        base.f = (REAL)(bb[3] * scale);

        std::vector<Tok> toks;
        Lexer lx(src.data(), src.size());
        lx.Parse(toks);

        Interp in(g, devW, devH);
        in.SetBase(base);
        in.Run(toks);
        marked = in.anyMark();
        PsTrace("ps: toks=%zu marked=%d dev=%dx%d\n", toks.size(), marked ? 1 : 0, devW, devH);

        (void)hasBB;
    }

    if (!marked) return false;

    out.w = devW;
    out.h = devH;
    out.stride = devW * 4;
    out.bits.assign((size_t)out.stride * devH, 0);

    Rect lock(0, 0, devW, devH);
    BitmapData bd;
    bool ok = false;
    if (bmp.LockBits(&lock, ImageLockModeRead, PixelFormat32bppPARGB, &bd) == Ok) {
        for (int y = 0; y < devH; ++y) {
            const BYTE* s = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
            memcpy(out.bits.data() + (size_t)y * out.stride, s, (size_t)devW * 4);
        }
        bmp.UnlockBits(&bd);
        ok = true;
    }
    return ok;
}
