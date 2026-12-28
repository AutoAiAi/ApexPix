#include "pdf_renderer.h"
#include "cmyk_profile.h"
#include <lcms2.h>

#include <windows.h>
#include <gdiplus.h>
#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

using namespace Gdiplus;

namespace {

struct Obj;
using ObjP = std::shared_ptr<Obj>;

const std::string kEmpty;

// PDF_STATS 诊断计数：仅当环境变量 PDF_STATS 置位时累计（生产路径零额外开销）
static const bool g_pdfStatsOn = getenv("PDF_STATS") != nullptr;
static long long g_pdfStatImg = 0, g_pdfStatImgPx = 0, g_pdfStatImgMs = 0;
static long long g_pdfStatImgHit = 0;
static long long g_pdfStatRunMs = 0, g_pdfStatOpMs = 0;  // 内容流解析 vs 算子执行
static long long g_pdfStatPath = 0, g_pdfStatText = 0;
static long long g_pdfStatPathMs = 0;
static long long g_pdfStatFill = 0, g_pdfStatStroke = 0, g_pdfStatTextMs = 0;

struct Obj {
    enum T { Nul, Bool, Num, Str, Name, Arr, Dict, Stream, Ref } t = Nul;
    bool b = false;
    double num = 0;
    std::string str;  // Str 的字节串 / Name 的标识
    std::vector<ObjP> arr;
    std::vector<std::pair<std::string, ObjP>> dict;
    std::vector<uint8_t> data;
    int ref = 0;

    ObjP Get(const std::string& k) const {
        for (auto& kv : dict)
            if (kv.first == k) return kv.second;
        return nullptr;
    }
    bool Has(const std::string& k) const { return Get(k) != nullptr; }
    std::string S(const std::string& k) const {
        ObjP v = Get(k);
        return (v && v->t == Obj::Name) ? v->str : kEmpty;
    }
    double N(const std::string& k, double def = 0) const {
        ObjP v = Get(k);
        return (v && v->t == Obj::Num) ? v->num : def;
    }
};

bool IsSpaceCh(char c) {
    return c == '\0' || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ';
}
bool IsDelimCh(char c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' ||
           c == '}' || c == '/' || c == '%';
}

class Lexer {
public:
    Lexer(const uint8_t* p, size_t n, size_t i = 0) : p_(p), n_(n), i_(i) {}

    size_t Pos() const { return i_; }
    void Seek(size_t i) { i_ = i; }
    bool Eof() const { return i_ >= n_; }

    void SkipWs() {
        while (i_ < n_) {
            char c = (char)p_[i_];
            if (IsSpaceCh(c)) {
                ++i_;
            } else if (c == '%') {
                while (i_ < n_ && p_[i_] != '\n' && p_[i_] != '\r') ++i_;
            } else {
                break;
            }
        }
    }

    bool PeekWord(std::string& w) {
        SkipWs();
        size_t save = i_;
        w.clear();
        while (i_ < n_) {
            char c = (char)p_[i_];
            if (IsSpaceCh(c) || IsDelimCh(c)) break;
            w.push_back(c);
            ++i_;
        }
        if (w.empty()) {
            i_ = save;
            return false;
        }
        return true;
    }

    // 解析一个值
    ObjP Value(int depth = 0) {
        if (depth > 32) return nullptr;
        SkipWs();
        if (i_ >= n_) return nullptr;
        char c = (char)p_[i_];

        if (c == '<' && i_ + 1 < n_ && p_[i_ + 1] == '<') {
            i_ += 2;
            auto o = std::make_shared<Obj>();
            o->t = Obj::Dict;
            while (true) {
                SkipWs();
                if (i_ + 1 < n_ && p_[i_] == '>' && p_[i_ + 1] == '>') {
                    i_ += 2;
                    break;
                }
                if (i_ >= n_) break;
                ObjP key = Value(depth + 1);
                if (!key) break;
                ObjP val = Value(depth + 1);
                if (!key || key->t != Obj::Name) continue;
                if (val) o->dict.push_back({key->str, val});
            }
            return o;
        }
        if (c == '<') {  // 十六进制字符串
            ++i_;
            auto o = std::make_shared<Obj>();
            o->t = Obj::Str;
            int hi = -1;
            while (i_ < n_ && p_[i_] != '>') {
                char h = (char)p_[i_++];
                int v = -1;
                if (h >= '0' && h <= '9') v = h - '0';
                else if (h >= 'a' && h <= 'f') v = h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') v = h - 'A' + 10;
                if (v < 0) continue;
                if (hi < 0) hi = v;
                else {
                    o->str.push_back((char)((hi << 4) | v));
                    hi = -1;
                }
            }
            if (hi >= 0) o->str.push_back((char)(hi << 4));
            if (i_ < n_) ++i_;
            return o;
        }
        if (c == '(') {
            ++i_;
            auto o = std::make_shared<Obj>();
            o->t = Obj::Str;
            int nest = 1;
            while (i_ < n_) {
                char ch = (char)p_[i_++];
                if (ch == '\\') {
                    if (i_ >= n_) break;
                    char e = (char)p_[i_++];
                    switch (e) {
                        case 'n': o->str.push_back('\n'); break;
                        case 'r': o->str.push_back('\r'); break;
                        case 't': o->str.push_back('\t'); break;
                        case 'b': o->str.push_back('\b'); break;
                        case 'f': o->str.push_back('\f'); break;
                        case '(': o->str.push_back('('); break;
                        case ')': o->str.push_back(')'); break;
                        case '\\': o->str.push_back('\\'); break;
                        default:
                            if (e >= '0' && e <= '7') {
                                int v = e - '0';
                                for (int k = 0; k < 2 && i_ < n_; ++k) {
                                    char d = (char)p_[i_];
                                    if (d < '0' || d > '7') break;
                                    v = v * 8 + (d - '0');
                                    ++i_;
                                }
                                o->str.push_back((char)v);
                            } else {
                                o->str.push_back(e);
                            }
                    }
                    continue;
                }
                if (ch == '(') ++nest;
                if (ch == ')') {
                    if (--nest == 0) break;
                }
                o->str.push_back(ch);
            }
            return o;
        }
        if (c == '[') {
            ++i_;
            auto o = std::make_shared<Obj>();
            o->t = Obj::Arr;
            while (true) {
                SkipWs();
                if (i_ >= n_) break;
                if (p_[i_] == ']') {
                    ++i_;
                    break;
                }
                ObjP v = Value(depth + 1);
                if (!v) break;
                o->arr.push_back(v);
            }
            return o;
        }
        if (c == '/') {
            ++i_;
            auto o = std::make_shared<Obj>();
            o->t = Obj::Name;
            while (i_ < n_) {
                char ch = (char)p_[i_];
                if (IsSpaceCh(ch) || IsDelimCh(ch)) break;
                if (ch == '#' && i_ + 2 < n_) {
                    auto hexv = [](char h) -> int {
                        if (h >= '0' && h <= '9') return h - '0';
                        if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                        if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                        return -1;
                    };
                    int a = hexv((char)p_[i_ + 1]), b = hexv((char)p_[i_ + 2]);
                    if (a >= 0 && b >= 0) {
                        o->str.push_back((char)((a << 4) | b));
                        i_ += 3;
                        continue;
                    }
                }
                o->str.push_back(ch);
                ++i_;
            }
            return o;
        }

        // 数字 / 关键字 / 引用
        std::string w;
        if (!PeekWord(w)) {
            ++i_;
            return nullptr;
        }
        if (w == "true" || w == "false") {
            auto o = std::make_shared<Obj>();
            o->t = Obj::Bool;
            o->b = (w == "true");
            return o;
        }
        if (w == "null") return std::make_shared<Obj>();

        bool numeric = !w.empty();
        for (char ch : w)
            if (!((ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '+' || ch == 'e' ||
                  ch == 'E'))
                numeric = false;
        if (!numeric) {
            auto o = std::make_shared<Obj>();
            o->t = Obj::Name;  // 当作裸关键字
            o->str = w;
            return o;
        }

        auto o = std::make_shared<Obj>();
        o->t = Obj::Num;
        o->num = atof(w.c_str());

        // 可能是 "num gen R"
        if (w.find('.') == std::string::npos) {
            size_t save = i_;
            std::string w2, w3;
            if (PeekWord(w2)) {
                bool num2 = !w2.empty();
                for (char ch : w2)
                    if (!(ch >= '0' && ch <= '9')) num2 = false;
                if (num2 && PeekWord(w3) && w3 == "R") {
                    auto r = std::make_shared<Obj>();
                    r->t = Obj::Ref;
                    r->ref = atoi(w.c_str());
                    return r;
                }
            }
            i_ = save;
        }
        return o;
    }

private:
    const uint8_t* p_;
    size_t n_;
    size_t i_;
};

// ---------------- 滤镜 ----------------

int PaethPredictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

std::vector<uint8_t> ApplyPredictor(const std::vector<uint8_t>& in, int predictor, int colors,
                                    int bpc, int columns) {
    if (predictor < 2) return in;
    int bpp = std::max(1, (colors * bpc + 7) / 8);
    size_t rowLen = ((size_t)columns * colors * bpc + 7) / 8;
    if (rowLen == 0) return in;

    if (predictor == 2) {  // TIFF 预测
        std::vector<uint8_t> out = in;
        if (bpc == 8) {
            for (size_t r = 0; r * rowLen < out.size(); ++r) {
                size_t base = r * rowLen;
                for (size_t i = bpp; i < rowLen && base + i < out.size(); ++i)
                    out[base + i] = (uint8_t)(out[base + i] + out[base + i - bpp]);
            }
        }
        return out;
    }

    // PNG 预测：每行首字节是过滤器类型
    std::vector<uint8_t> out;
    std::vector<uint8_t> prev(rowLen, 0);
    std::vector<uint8_t> cur(rowLen, 0);
    size_t i = 0;
    while (i + 1 <= in.size()) {
        uint8_t ft = in[i++];
        size_t take = std::min(rowLen, in.size() - i);
        memset(cur.data(), 0, rowLen);
        memcpy(cur.data(), in.data() + i, take);
        i += take;

        for (size_t x = 0; x < rowLen; ++x) {
            int a = x >= (size_t)bpp ? cur[x - bpp] : 0;
            int b = prev[x];
            int c = x >= (size_t)bpp ? prev[x - bpp] : 0;
            int v = cur[x];
            switch (ft) {
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: v += PaethPredictor(a, b, c); break;
                default: break;
            }
            cur[x] = (uint8_t)v;
        }
        out.insert(out.end(), cur.begin(), cur.begin() + take);
        prev = cur;
        if (take < rowLen) break;
    }
    return out;
}

bool InflateAll(const uint8_t* src, size_t sn, std::vector<uint8_t>& out) {
    out.clear();
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit(&zs) != Z_OK) return false;
    zs.next_in = (Bytef*)src;
    zs.avail_in = (uInt)sn;
    std::vector<uint8_t> buf(65536);
    int rc = Z_OK;
    while (rc == Z_OK) {
        zs.next_out = buf.data();
        zs.avail_out = (uInt)buf.size();
        rc = inflate(&zs, Z_NO_FLUSH);
        size_t got = buf.size() - zs.avail_out;
        if (got) out.insert(out.end(), buf.begin(), buf.begin() + got);
        if (rc == Z_STREAM_END) break;
        if (zs.avail_in == 0 && got == 0) break;
    }
    inflateEnd(&zs);
    return !out.empty();
}

std::vector<uint8_t> A85Decode(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    uint32_t tuple = 0;
    int count = 0;
    size_t i = 0;
    if (n >= 2 && p[0] == '<' && p[1] == '~') i = 2;
    for (; i < n; ++i) {
        uint8_t c = p[i];
        if (c == '~') break;
        if (IsSpaceCh((char)c)) continue;
        if (c == 'z' && count == 0) {
            out.insert(out.end(), 4, 0);
            continue;
        }
        if (c < '!' || c > 'u') continue;
        tuple = tuple * 85 + (uint32_t)(c - '!');
        if (++count == 5) {
            out.push_back((uint8_t)(tuple >> 24));
            out.push_back((uint8_t)(tuple >> 16));
            out.push_back((uint8_t)(tuple >> 8));
            out.push_back((uint8_t)tuple);
            tuple = 0;
            count = 0;
        }
    }
    if (count > 1) {
        int pad = 5 - count;
        for (int k = 0; k < pad; ++k) tuple = tuple * 85 + 84;
        uint8_t bytes[4] = {(uint8_t)(tuple >> 24), (uint8_t)(tuple >> 16), (uint8_t)(tuple >> 8),
                            (uint8_t)tuple};
        for (int k = 0; k < 4 - pad; ++k) out.push_back(bytes[k]);
    }
    return out;
}

std::vector<uint8_t> HexDecode(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    int hi = -1;
    for (size_t i = 0; i < n; ++i) {
        char c = (char)p[i];
        if (c == '>') break;
        int v = -1;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        if (v < 0) continue;
        if (hi < 0) hi = v;
        else {
            out.push_back((uint8_t)((hi << 4) | v));
            hi = -1;
        }
    }
    if (hi >= 0) out.push_back((uint8_t)(hi << 4));
    return out;
}

std::vector<uint8_t> RleDecode(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i++];
        if (c == 128) break;
        if (c < 128) {
            size_t cnt = (size_t)c + 1;
            for (size_t k = 0; k < cnt && i < n; ++k) out.push_back(p[i++]);
        } else {
            if (i >= n) break;
            uint8_t v = p[i++];
            out.insert(out.end(), 257 - c, v);
        }
    }
    return out;
}

std::vector<uint8_t> LzwDecode(const uint8_t* p, size_t n, int earlyChange) {
    std::vector<uint8_t> out;
    std::vector<std::vector<uint8_t>> table;
    auto reset = [&]() {
        table.clear();
        for (int i = 0; i < 256; ++i) table.push_back({(uint8_t)i});
        table.push_back({});
        table.push_back({});
    };
    reset();
    int codeLen = 9;
    uint32_t bitBuf = 0;
    int bitCnt = 0;
    size_t pos = 0;
    std::vector<uint8_t> prev;

    while (true) {
        while (bitCnt < codeLen && pos < n) {
            bitBuf = (bitBuf << 8) | p[pos++];
            bitCnt += 8;
        }
        if (bitCnt < codeLen) break;
        int code = (int)((bitBuf >> (bitCnt - codeLen)) & ((1u << codeLen) - 1));
        bitCnt -= codeLen;

        if (code == 256) {
            reset();
            codeLen = 9;
            prev.clear();
            continue;
        }
        if (code == 257) break;
        std::vector<uint8_t> entry;
        if (code < (int)table.size() && !table[code].empty()) {
            entry = table[code];
        } else if (!prev.empty()) {
            entry = prev;
            entry.push_back(prev[0]);
        } else {
            break;
        }
        out.insert(out.end(), entry.begin(), entry.end());
        if (!prev.empty()) {
            std::vector<uint8_t> ne = prev;
            ne.push_back(entry[0]);
            table.push_back(ne);
        }
        prev = entry;
        size_t limit = (size_t)1 << codeLen;
        if (table.size() + (size_t)(earlyChange ? 1 : 0) >= limit && codeLen < 12) ++codeLen;
    }
    return out;
}

// ---------------- 矩阵 ----------------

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
    void Apply(double x, double y, double& ox, double& oy) const {
        ox = a * x + c * y + e;
        oy = b * x + d * y + f;
    }
    Matrix ToG() const { return Matrix(a, b, c, d, e, f); }
    bool Inv(Mat& out) const {
        REAL det = a * d - b * c;
        if (fabs(det) < 1e-12) return false;
        out.a = d / det;
        out.b = -b / det;
        out.c = -c / det;
        out.d = a / det;
        out.e = -(out.a * e + out.c * f);
        out.f = -(out.b * e + out.d * f);
        return true;
    }
};

// ---------------- 文档 ----------------

class Doc {
public:
    std::vector<uint8_t> buf;
    std::map<int, ObjP> objs;
    std::map<int, std::vector<uint8_t>> cache;
    std::mutex cacheMutex_;
    size_t cacheBytes_ = 0;
    static constexpr size_t kMaxStreamCacheBytes = (size_t)4 * 1024 * 1024;
    static constexpr size_t kStreamCacheBudget = (size_t)96 * 1024 * 1024;

    // 图像像素缓存（Doc 级）：WIC 解码 + ICC 换算在大图上要几百毫秒，
    // 缩放/翻页重绘同一张图不该重做。键是 XObject 对象指针（Doc 存活期内稳定）。
    struct PixEntry {
        int w = 0;
        int h = 0;
        ULONGLONG used = 0;
        std::vector<uint8_t> bgra;  // PixelFormat32bppPARGB
    };
    static constexpr size_t kPixCacheBudget = (size_t)64 * 1024 * 1024;

    std::shared_ptr<const PixEntry> GetPix(const void* key) {
        std::lock_guard<std::mutex> lk(pixMutex_);
        auto it = pixCache_.find(key);
        if (it == pixCache_.end()) return nullptr;
        it->second->used = GetTickCount64();
        return it->second;
    }

    void PutPix(const void* key, std::shared_ptr<PixEntry> e) {
        if (!e || e->bgra.empty()) return;
        const size_t sz = e->bgra.size();
        if (sz > kPixCacheBudget / 2) return;  // 单张过大的不缓存，避免挤掉其它
        std::lock_guard<std::mutex> lk(pixMutex_);
        auto old = pixCache_.find(key);
        if (old != pixCache_.end()) {
            pixBytes_ -= old->second->bgra.size();
            pixCache_.erase(old);
        }
        while (pixBytes_ + sz > kPixCacheBudget && !pixCache_.empty()) {
            auto lru = pixCache_.begin();
            for (auto i = pixCache_.begin(); i != pixCache_.end(); ++i)
                if (i->second->used < lru->second->used) lru = i;
            pixBytes_ -= lru->second->bgra.size();
            pixCache_.erase(lru);
        }
        e->used = GetTickCount64();
        pixBytes_ += sz;
        pixCache_[key] = std::move(e);
    }

    size_t PixBytes() {
        std::lock_guard<std::mutex> lk(pixMutex_);
        return pixBytes_;
    }

private:
    std::map<const void*, std::shared_ptr<PixEntry>> pixCache_;
    size_t pixBytes_ = 0;
    std::mutex pixMutex_;

public:

    bool Load(const std::wstring& path) {
        if (!ReadWholeFile(path, buf)) return false;
        if (buf.size() < 16) return false;
        ScanObjects();
        ParseObjStreams();
        return !objs.empty();
    }

    ObjP Res(const ObjP& o) const {
        if (!o) return nullptr;
        if (o->t == Obj::Ref) {
            auto it = objs.find(o->ref);
            if (it != objs.end()) return it->second;
            return nullptr;
        }
        return o;
    }

    ObjP Find(int num) const {
        auto it = objs.find(num);
        return it == objs.end() ? nullptr : it->second;
    }

    std::vector<uint8_t> Decode(const ObjP& s) {
        if (!s || s->t != Obj::Stream) return {};
        const int key = (int)(intptr_t)s.get();
        {
            std::lock_guard<std::mutex> lk(cacheMutex_);
            auto it = cache.find(key);
            if (it != cache.end()) return it->second;  // 同一页缩放重绘 / 多页共用资源时省掉解压
        }
        std::vector<uint8_t> data = s->data;

        ObjP filter = Res(s->Get("Filter"));
        ObjP parms = Res(s->Get("DecodeParms"));
        if (!parms) parms = Res(s->Get("DP"));

        auto applyOne = [&](const std::string& fname, ObjP prm) -> bool {
            if (fname == "FlateDecode" || fname == "Fl") {
                std::vector<uint8_t> out;
                if (!InflateAll(data.data(), data.size(), out)) return false;
                int pred = 1, colors = 1, bpc = 8, cols = 1;
                if (prm) {
                    pred = (int)prm->N("Predictor", 1);
                    colors = (int)prm->N("Colors", 1);
                    bpc = (int)prm->N("BitsPerComponent", 8);
                    cols = (int)prm->N("Columns", 1);
                }
                data = ApplyPredictor(out, pred, colors, bpc, cols);
                return true;
            }
            if (fname == "ASCIIHexDecode" || fname == "AHx")
                data = HexDecode(data.data(), data.size());
            else if (fname == "ASCII85Decode" || fname == "A85")
                data = A85Decode(data.data(), data.size());
            else if (fname == "RunLengthDecode" || fname == "RL")
                data = RleDecode(data.data(), data.size());
            else if (fname == "LZWDecode" || fname == "LZW") {
                int early = 1;
                if (prm) early = (int)prm->N("EarlyChange", 1);
                data = LzwDecode(data.data(), data.size(), early);
            } else if (fname == "DCTDecode" || fname == "DCT" || fname == "JPXDecode" ||
                       fname == "CCITTFaxDecode" || fname == "JBIG2Decode") {
                return true;  // 交给图像解码器处理原始字节
            }
            return true;
        };

        if (filter) {
            if (filter->t == Obj::Name) {
                applyOne(filter->str, parms);
            } else if (filter->t == Obj::Arr) {
                for (size_t i = 0; i < filter->arr.size(); ++i) {
                    ObjP f = Res(filter->arr[i]);
                    if (!f || f->t != Obj::Name) continue;
                    ObjP prm;
                    if (parms) {
                        if (parms->t == Obj::Arr && i < parms->arr.size()) prm = Res(parms->arr[i]);
                        else if (i == 0) prm = parms;
                    }
                    if (!applyOne(f->str, prm)) break;
                }
            }
        }
        {
            // 小流才缓存（内容流/图像流），大图不占内存
            std::lock_guard<std::mutex> lk(cacheMutex_);
            if (data.size() <= kMaxStreamCacheBytes && cacheBytes_ + data.size() <= kStreamCacheBudget) {
                cacheBytes_ += data.size();
                cache[key] = data;
            }
        }
        return data;
    }

private:
    void ScanObjects() {
        Lexer l(buf.data(), buf.size());
        while (!l.Eof()) {
            l.SkipWs();
            if (l.Eof()) break;
            size_t start = l.Pos();
            ObjP a = l.Value();
            if (!a || a->t != Obj::Num) {
                l.Seek(start + 1);
                continue;
            }
            ObjP b = l.Value();
            ObjP c = l.Value();
            if (!b || !c || c->t != Obj::Name || c->str != "obj") {
                l.Seek(start + 1);
                continue;
            }
            int num = (int)a->num;
            ObjP val = l.Value();
            if (!val) {
                l.Seek(start + 1);
                continue;
            }
            size_t afterVal = l.Pos();
            std::string kw;
            size_t beforeKw = l.Pos();
            if (l.PeekWord(kw) && kw == "stream") {
                size_t dstart = l.Pos();
                if (dstart < buf.size() && buf[dstart] == '\r') ++dstart;
                if (dstart < buf.size() && buf[dstart] == '\n') ++dstart;

                size_t len = 0;
                bool haveLen = false;
                ObjP lo = val->Get("Length");
                if (lo && lo->t == Obj::Num) {
                    len = (size_t)lo->num;
                    haveLen = true;
                }
                size_t end = 0;
                if (haveLen && dstart + len <= buf.size()) {
                    // 校验 endstream
                    size_t k = dstart + len;
                    while (k < buf.size() && IsSpaceCh((char)buf[k])) ++k;
                    if (k + 9 <= buf.size() && memcmp(buf.data() + k, "endstream", 9) == 0) {
                        end = dstart + len;
                    } else {
                        haveLen = false;
                    }
                }
                if (!haveLen) {
                    for (size_t k = dstart; k + 9 <= buf.size(); ++k) {
                        if (buf[k] == 'e' && memcmp(buf.data() + k, "endstream", 9) == 0) {
                            end = k;
                            while (end > dstart && (buf[end - 1] == '\n' || buf[end - 1] == '\r')) --end;
                            break;
                        }
                    }
                }
                if (end > dstart && end <= buf.size()) {
                    val->t = Obj::Stream;
                    val->data.assign(buf.begin() + dstart, buf.begin() + end);
                    size_t k = end;
                    while (k + 9 <= buf.size() && memcmp(buf.data() + k, "endstream", 9) != 0) ++k;
                    l.Seek(std::min(buf.size(), k + 9));
                } else {
                    l.Seek(afterVal);
                }
            } else {
                l.Seek(beforeKw);
            }
            objs[num] = val;
        }
    }

    void ParseObjStreams() {
        std::vector<int> targets;
        for (auto& kv : objs) {
            ObjP o = kv.second;
            if (o && o->t == Obj::Stream && o->S("Type") == "ObjStm") targets.push_back(kv.first);
        }
        for (int num : targets) {
            ObjP s = objs[num];
            int n = (int)s->N("N", 0);
            int first = (int)s->N("First", 0);
            std::vector<uint8_t> d = Decode(s);
            if (d.empty() || n <= 0) continue;
            Lexer l(d.data(), d.size());
            std::vector<std::pair<int, int>> entries;
            for (int k = 0; k < n; ++k) {
                ObjP on = l.Value();
                ObjP off = l.Value();
                if (!on || !off || on->t != Obj::Num || off->t != Obj::Num) break;
                entries.push_back({(int)on->num, (int)off->num});
            }
            for (auto& e : entries) {
                if (objs.count(e.first)) continue;
                Lexer l2(d.data(), d.size(), (size_t)(first + e.second));
                ObjP v = l2.Value();
                if (v) objs[e.first] = v;
            }
        }
    }
};

// ---------------- 文本编码 ----------------

const wchar_t* GlyphToUnicode(const std::string& g) {
    static const struct { const char* n; wchar_t c; } kMap[] = {
        {"space", L' '}, {"exclam", L'!'}, {"quotedbl", L'"'}, {"numbersign", L'#'},
        {"dollar", L'$'}, {"percent", L'%'}, {"ampersand", L'&'}, {"quotesingle", L'\''},
        {"parenleft", L'('}, {"parenright", L')'}, {"asterisk", L'*'}, {"plus", L'+'},
        {"comma", L','}, {"hyphen", L'-'}, {"period", L'.'}, {"slash", L'/'},
        {"zero", L'0'}, {"one", L'1'}, {"two", L'2'}, {"three", L'3'}, {"four", L'4'},
        {"five", L'5'}, {"six", L'6'}, {"seven", L'7'}, {"eight", L'8'}, {"nine", L'9'},
        {"colon", L':'}, {"semicolon", L';'}, {"less", L'<'}, {"equal", L'='},
        {"greater", L'>'}, {"question", L'?'}, {"at", L'@'}, {"bracketleft", L'['},
        {"backslash", L'\\'}, {"bracketright", L']'}, {"asciicircum", L'^'},
        {"underscore", L'_'}, {"grave", L'`'}, {"braceleft", L'{'}, {"bar", L'|'},
        {"braceright", L'}'}, {"asciitilde", L'~'}, {"endash", L'-'}, {"emdash", L'-'},
        {"quoteright", L'\''}, {"quoteleft", L'\''}, {"quotedblleft", L'"'},
        {"quotedblright", L'"'}, {"bullet", L'*'}, {"ellipsis", L'.'}};
    if (g.size() == 1) return nullptr;
    for (auto& m : kMap)
        if (g == m.n) {
            static thread_local wchar_t out[2];
            out[0] = m.c;
            out[1] = 0;
            return out;
        }
    return nullptr;
}

wchar_t GlyphNameToChar(const std::string& g) {
    if (g.size() == 1) return (wchar_t)(unsigned char)g[0];
    if (g.size() > 3 && g.compare(0, 3, "uni") == 0 && g.size() >= 7) {
        int v = (int)strtol(g.substr(3, 4).c_str(), nullptr, 16);
        return (wchar_t)v;
    }
    const wchar_t* u = GlyphToUnicode(g);
    if (u) return u[0];
    return L'?';
}

// ---------------- 字体 ----------------

struct FontRes {
    bool cid = false;
    bool type3 = false;
    int firstChar = 0;
    std::vector<double> widths;
    std::map<uint32_t, std::wstring> toUni;
    std::map<uint32_t, double> cidW;
    double defaultW = 1000;
    std::wstring family = L"Segoe UI";
    bool bold = false;
    bool italic = false;
    Gdiplus::FontFamily* embFam = nullptr;  // 嵌入字体（FontFile2/3）注册后的家族
    ObjP obj;
};

std::wstring PickFamily(const std::string& base) {
    auto has = [&](const char* s) { return base.find(s) != std::string::npos; };
    if (has("Courier") || has("Consol") || has("Mono")) return L"Consolas";
    if (has("Times") || has("Serif") || has("Georgia") || has("Roman")) return L"Times New Roman";
    if (has("Helvetica") || has("Arial") || has("Sans")) return L"Arial";
    if (has("Song") || has("SimSun") || has("MSung")) return L"SimSun";
    if (has("Hei") || has("Gothic") || has("YaHei")) return L"Microsoft YaHei";
    if (has("Kai")) return L"KaiTi";
    if (has("Symbol")) return L"Segoe UI Symbol";
    return L"Segoe UI";
}

// ---------------- 嵌入字体 ----------------
// PDF/AI 常把用到的字体内嵌在 FontFile2(TrueType) / FontFile3(OpenType-CFF 以外的 TrueType)。
// 以前一律用系统字体按名字替代（方正黑体/雅黑/宋体），字形、字宽都对不上原稿。
// 这里把内嵌字节直接用 PrivateFontCollection 挂进进程，之后按文档里的 Unicode 映射绘字，
// 拿到的就是原稿字形。字形集合持有的 FontFamily 指针不要释放，字体字节也要常驻。

static std::map<std::string, FontFamily*>& EmbFamilyCache() {
    static std::map<std::string, FontFamily*> m;
    return m;
}

static std::vector<std::vector<uint8_t>>& EmbFontKeepAlive() {
    static std::vector<std::vector<uint8_t>> v;
    return v;
}

// GetFamilies 返回的 FontFamily 是调用方分配的独立对象，必须一直活着
static std::vector<FontFamily*>& EmbFamilyArrays() {
    static std::vector<FontFamily*> v;
    return v;
}

// 每个内嵌字体单独一个 PrivateFontCollection：所有字体塞进同一个集合时
// GetFamilies 返回的是全集，取最后一个拿到的可能不是刚添加的字体（会错用成
// 之前加载过的子集字体，导致部分汉字缺字、字距错乱）。
static std::vector<std::unique_ptr<PrivateFontCollection>>& EmbFontCollections() {
    static std::vector<std::unique_ptr<PrivateFontCollection>> v;
    return v;
}

static void EmbDbg(const char* s, long a = -1, long b = -1) {
    if (!getenv("PDF_EMB_TRACE")) return;
    char p[512];
    const char* tmp = getenv("TEMP");
    snprintf(p, sizeof(p), "%s\\pdf_emb.log", tmp ? tmp : "C:\\Windows\\Temp");
    FILE* f = fopen(p, "a");
    if (!f) return;
    fprintf(f, "%s %ld %ld\n", s, a, b);
    fclose(f);
}

static FontFamily* LoadEmbeddedFamily(const std::vector<uint8_t>& data) {
    if (data.size() < 128) return nullptr;
    auto dbg = [](const char* s, long a = -1, long b = -1) { EmbDbg(s, a, b); };
    dbg("enter", (long)data.size(), -1);
    uint64_t h = 1469598103934665603ULL;
    for (uint8_t b : data) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    std::string key = std::to_string((unsigned long long)data.size()) + ":" +
                      std::to_string((unsigned long long)h);
    auto it = EmbFamilyCache().find(key);
    if (it != EmbFamilyCache().end()) return it->second;

    EmbFontKeepAlive().push_back(data);  // AddMemoryFont 不拷贝内存，字节得一直活着
    const std::vector<uint8_t>& keep = EmbFontKeepAlive().back();

    std::unique_ptr<PrivateFontCollection> pfc(new PrivateFontCollection());
    INT before = pfc->GetFamilyCount();
    Status st = pfc->AddMemoryFont(keep.data(), (INT)keep.size());
    dbg("add", (long)st, (long)before);
    if (st != Ok) {
        EmbFamilyCache()[key] = nullptr;
        return nullptr;
    }
    INT n = pfc->GetFamilyCount();
    dbg("count", (long)n, -1);
    if (n <= before) {
        EmbFamilyCache()[key] = nullptr;
        return nullptr;
    }
    FontFamily* fams = new FontFamily[n];
    INT found = 0;
    Status gs = pfc->GetFamilies(n, fams, &found);
    dbg("families", (long)gs, (long)found);
    FontFamily* fam = (gs == Ok && found > 0) ? &fams[found - 1] : nullptr;
    if (fam) {
        EmbFontCollections().push_back(std::move(pfc));  // 集合必须活着，字体族才有效
        EmbFamilyArrays().push_back(fams);                // 保住数组，fam 指向其中元素
    } else {
        delete[] fams;
    }
    EmbFamilyCache()[key] = fam;
    dbg("done", fam ? 1 : 0, -1);
    return fam;
}

// 从字体描述符里取内嵌字体字节（FontFile2 优先，其次 FontFile3）
static FontFamily* EmbeddedFamilyFromDescriptor(Doc& doc, ObjP fd) {
    if (getenv("PDF_NO_EMB")) return nullptr;  // 调试开关：禁用内嵌字体
    fd = doc.Res(fd);
    if (!fd || fd->t != Obj::Dict) return nullptr;
    const char* keys[3] = {"FontFile2", "FontFile3", "FontFile"};
    for (int i = 0; i < 3; ++i) {
        ObjP ff = doc.Res(fd->Get(keys[i]));
        if (!ff || ff->t != Obj::Stream) continue;
        std::vector<uint8_t> d = doc.Decode(ff);
        if (d.empty()) continue;
        FontFamily* fam = LoadEmbeddedFamily(d);
        if (fam) return fam;
    }
    return nullptr;
}

void ParseCMap(const std::string& s, std::map<uint32_t, std::wstring>& out) {    // beginbfchar ... endbfchar
    size_t p = 0;
    while ((p = s.find("beginbfchar", p)) != std::string::npos) {
        size_t e = s.find("endbfchar", p);
        if (e == std::string::npos) break;
        std::string body = s.substr(p, e - p);
        size_t i = 0;
        while (true) {
            size_t lt = body.find('<', i);
            if (lt == std::string::npos) break;
            size_t gt = body.find('>', lt);
            if (gt == std::string::npos) break;
            std::string hx = body.substr(lt + 1, gt - lt - 1);
            uint32_t code = (uint32_t)strtoul(hx.c_str(), nullptr, 16);
            size_t lt2 = body.find('<', gt);
            if (lt2 == std::string::npos) break;
            size_t gt2 = body.find('>', lt2);
            if (gt2 == std::string::npos) break;
            std::string hx2 = body.substr(lt2 + 1, gt2 - lt2 - 1);
            std::wstring ws;
            for (size_t k = 0; k + 4 <= hx2.size(); k += 4) {
                ws.push_back((wchar_t)strtoul(hx2.substr(k, 4).c_str(), nullptr, 16));
            }
            if (ws.empty() && hx2.size() >= 2)
                ws.push_back((wchar_t)strtoul(hx2.c_str(), nullptr, 16));
            out[code] = ws;
            i = gt2 + 1;
        }
        p = e + 9;
    }
    // beginbfrange ... endbfrange
    p = 0;
    while ((p = s.find("beginbfrange", p)) != std::string::npos) {
        size_t e = s.find("endbfrange", p);
        if (e == std::string::npos) break;
        std::string body = s.substr(p, e - p);
        size_t i = 0;
        while (true) {
            size_t lt = body.find('<', i);
            if (lt == std::string::npos) break;
            size_t gt = body.find('>', lt);
            if (gt == std::string::npos) break;
            size_t lt2 = body.find('<', gt);
            if (lt2 == std::string::npos) break;
            size_t gt2 = body.find('>', lt2);
            if (gt2 == std::string::npos) break;
            uint32_t lo = (uint32_t)strtoul(body.substr(lt + 1, gt - lt - 1).c_str(), nullptr, 16);
            uint32_t hi = (uint32_t)strtoul(body.substr(lt2 + 1, gt2 - lt2 - 1).c_str(), nullptr, 16);
            size_t lt3 = body.find('<', gt2);
            size_t lb = body.find('[', gt2);
            if (lb != std::string::npos && (lt3 == std::string::npos || lb < lt3)) {
                // 数组形式：逐个映射
                size_t rb = body.find(']', lb);
                if (rb == std::string::npos) break;
                std::string arr = body.substr(lb, rb - lb);
                uint32_t code = lo;
                size_t k = 0;
                while (k < arr.size()) {
                    size_t a = arr.find('<', k);
                    if (a == std::string::npos) break;
                    size_t b = arr.find('>', a);
                    if (b == std::string::npos) break;
                    std::string hx = arr.substr(a + 1, b - a - 1);
                    std::wstring ws;
                    for (size_t q = 0; q + 4 <= hx.size(); q += 4)
                        ws.push_back((wchar_t)strtoul(hx.substr(q, 4).c_str(), nullptr, 16));
                    if (ws.empty() && hx.size() >= 2)
                        ws.push_back((wchar_t)strtoul(hx.c_str(), nullptr, 16));
                    out[code++] = ws;
                    k = b + 1;
                }
                i = rb + 1;
            } else if (lt3 != std::string::npos) {
                size_t gt3 = body.find('>', lt3);
                if (gt3 == std::string::npos) break;
                uint32_t base =
                    (uint32_t)strtoul(body.substr(lt3 + 1, gt3 - lt3 - 1).c_str(), nullptr, 16);
                if (hi - lo < 65536) {
                    for (uint32_t c = lo; c <= hi; ++c) {
                        std::wstring ws;
                        ws.push_back((wchar_t)(base + (c - lo)));
                        out[c] = ws;
                    }
                }
                i = gt3 + 1;
            } else {
                break;
            }
        }
        p = e + 11;
    }
}

void BuildFont(Doc& doc, ObjP fobj, FontRes& fr) {
    fr = FontRes();
    fr.obj = fobj;
    if (!fobj) return;
    std::string base = fobj->S("BaseFont");
    if (base.size() > 7 && base[6] == '+') base = base.substr(7);  // 去子集前缀
    std::string sub = fobj->S("Subtype");
    fr.family = PickFamily(base);
    if (base.find("Bold") != std::string::npos || base.find("Black") != std::string::npos)
        fr.bold = true;
    if (base.find("Italic") != std::string::npos || base.find("Oblique") != std::string::npos)
        fr.italic = true;

    if (sub == "Type0") {
        fr.cid = true;
        fr.defaultW = 1000;
        ObjP desc = doc.Res(fobj->Get("DescendantFonts"));
        if (desc && desc->t == Obj::Arr && !desc->arr.empty()) {
            ObjP df = doc.Res(desc->arr[0]);
            if (df) {
                std::string dfb = df->S("BaseFont");
                if (dfb.size() > 7 && dfb[6] == '+') dfb = dfb.substr(7);
                if (!dfb.empty()) fr.family = PickFamily(dfb);
                if (dfb.find("Bold") != std::string::npos) fr.bold = true;
                fr.defaultW = df->N("DW", 1000);
                ObjP warr = doc.Res(df->Get("W"));
                if (warr && warr->t == Obj::Arr) {
                    size_t i = 0;
                    while (i < warr->arr.size()) {
                        ObjP c0 = doc.Res(warr->arr[i]);
                        if (!c0 || c0->t != Obj::Num) break;
                        ObjP c1 = (i + 1 < warr->arr.size()) ? doc.Res(warr->arr[i + 1]) : nullptr;
                        if (c1 && c1->t == Obj::Arr) {
                            for (size_t k = 0; k < c1->arr.size(); ++k) {
                                ObjP wv = doc.Res(c1->arr[k]);
                                if (wv && wv->t == Obj::Num)
                                    fr.cidW[(uint32_t)((int)c0->num + (int)k)] = wv->num;
                            }
                            i += 2;
                        } else if (c1 && c1->t == Obj::Num && i + 2 < warr->arr.size()) {
                            ObjP wv = doc.Res(warr->arr[i + 2]);
                            double w = (wv && wv->t == Obj::Num) ? wv->num : 1000;
                            int lo = (int)c0->num, hi = (int)c1->num;
                            if (hi >= lo && hi - lo < 65536)
                                for (int c = lo; c <= hi; ++c) fr.cidW[(uint32_t)c] = w;
                            i += 3;
                        } else {
                            break;
                        }
                    }
                }
            }
        }
    }

    ObjP widths = doc.Res(fobj->Get("Widths"));
    if (widths && widths->t == Obj::Arr) {
        fr.firstChar = (int)fobj->N("FirstChar", 0);
        for (auto& w : widths->arr) {
            ObjP r = doc.Res(w);
            fr.widths.push_back(r && r->t == Obj::Num ? r->num : 500);
        }
    }
    if (sub == "Type3") {
        // Type3 字形是内容流里的过程，这里只按字宽推进，不画
        fr.type3 = true;
        ObjP fm = doc.Res(fobj->Get("FontMatrix"));
        if (fm && fm->t == Obj::Arr && !fm->arr.empty()) {
            ObjP e = doc.Res(fm->arr[0]);
            if (e && e->t == Obj::Num && e->num > 0)
                for (auto& wv : fr.widths) wv = wv * e->num * 1000.0;
        }
    }

    ObjP tu = doc.Res(fobj->Get("ToUnicode"));
    if (tu && tu->t == Obj::Stream) {
        std::vector<uint8_t> d = doc.Decode(tu);
        if (!d.empty()) ParseCMap(std::string((const char*)d.data(), d.size()), fr.toUni);
    }

    // 内嵌字体优先：拿到真字形就不用系统字体顶替了
    fr.embFam = EmbeddedFamilyFromDescriptor(doc, fobj->Get("FontDescriptor"));
    if (!fr.embFam && fr.cid) {
        ObjP desc = doc.Res(fobj->Get("DescendantFonts"));
        if (desc && desc->t == Obj::Arr && !desc->arr.empty()) {
            ObjP df = doc.Res(desc->arr[0]);
            if (df) fr.embFam = EmbeddedFamilyFromDescriptor(doc, df->Get("FontDescriptor"));
        }
    }
}

double CharWidth(const FontRes& fr, uint32_t code) {
    if (fr.cid) {
        auto it = fr.cidW.find(code);
        if (it != fr.cidW.end()) return it->second;
        return fr.defaultW > 0 ? fr.defaultW : 1000;
    }
    int idx = (int)code - fr.firstChar;
    if (idx >= 0 && idx < (int)fr.widths.size()) return fr.widths[idx];
    return 500;
}

wchar_t MapSimpleChar(Doc& doc, ObjP fobj, uint32_t code) {
    // Differences
    ObjP enc = doc.Res(fobj ? fobj->Get("Encoding") : nullptr);
    if (enc && enc->t == Obj::Dict) {
        ObjP diff = doc.Res(enc->Get("Differences"));
        if (diff && diff->t == Obj::Arr) {
            int cur = 0;
            for (auto& e : diff->arr) {
                ObjP v = doc.Res(e);
                if (!v) continue;
                if (v->t == Obj::Num) {
                    cur = (int)v->num;
                } else if (v->t == Obj::Name) {
                    if ((uint32_t)cur == code) return GlyphNameToChar(v->str);
                    ++cur;
                }
            }
        }
    }
    if (code >= 32) return (wchar_t)code;
    return L' ';
}

// ---------------- 内容流解释 ----------------

// 位图 → Doc 级像素缓存条目
static std::shared_ptr<Doc::PixEntry> GrabPixels(Bitmap* bmp) {
    if (!bmp || bmp->GetLastStatus() != Ok) return nullptr;
    const int w = (int)bmp->GetWidth(), h = (int)bmp->GetHeight();
    if (w <= 0 || h <= 0) return nullptr;
    auto e = std::make_shared<Doc::PixEntry>();
    e->w = w;
    e->h = h;
    e->bgra.resize((size_t)w * h * 4);
    Rect lr(0, 0, w, h);
    BitmapData bd;
    if (bmp->LockBits(&lr, ImageLockModeRead, PixelFormat32bppPARGB, &bd) != Ok) return nullptr;
    for (int y = 0; y < h; ++y)
        memcpy(e->bgra.data() + (size_t)y * w * 4, (BYTE*)bd.Scan0 + (size_t)y * bd.Stride,
               (size_t)w * 4);
    bmp->UnlockBits(&bd);
    return e;
}

// Doc 级像素缓存条目 → 新位图（缩放/翻页重绘时只花一次 memcpy）
static Bitmap* PixelsToBitmap(const Doc::PixEntry& e) {
    if (e.w <= 0 || e.h <= 0 || e.bgra.size() < (size_t)e.w * e.h * 4) return nullptr;
    Bitmap* bmp = new Bitmap(e.w, e.h, PixelFormat32bppPARGB);
    if (!bmp || bmp->GetLastStatus() != Ok) {
        delete bmp;
        return nullptr;
    }
    Rect lr(0, 0, e.w, e.h);
    BitmapData bd;
    if (bmp->LockBits(&lr, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Ok) {
        delete bmp;
        return nullptr;
    }
    for (int y = 0; y < e.h; ++y)
        memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride,
               e.bgra.data() + (size_t)y * e.w * 4, (size_t)e.w * 4);
    bmp->UnlockBits(&bd);
    return bmp;
}

struct GState {
    Mat ctm;
    double lw = 1;
    Color fill = Color(255, 0, 0, 0);
    Color stroke = Color(255, 0, 0, 0);
    float fillA = 1, strokeA = 1;
    double dash[8] = {0};
    int dashCount = 0;
    bool evenOdd = false;
    std::string fontKey;
    double fontSize = 12, charSpace = 0, wordSpace = 0, hscale = 1, leading = 0, rise = 0;
    Mat tm, tlm;
    std::string fillPat, strokePat;   // Pattern 名字（shading pattern）
    bool fillPatCS = false, strokePatCS = false;
    int fillCSN = 3, strokeCSN = 3;   // 当前颜色空间分量数
    ObjP fillCS, strokeCS;            // 当前颜色空间对象（scn 按它换算颜色）
    int bm = 0;                       // /BM 混合模式（0 = Normal）
    int renderMode = 0;               // /Tr 文本渲染模式（3 = 不可见，7 = 仅裁剪）
    ObjP smask;                       // /ExtGState 里的 /SMask 软蒙版（dict，内含 /G 表单）
    Mat smaskCtm;                     // 设置该 SMask 时的 CTM（蒙版表单 → 设备像素）
};

class Interp {
public:
    Interp(Doc& d, Graphics& g, int devW, int devH, Bitmap* dst = nullptr)
        : doc_(d), g_(&g), mainG_(&g), dst_(dst), devW_(devW), devH_(devH) {
        cur_ = GState();
        Region full(Rect(0, 0, devW, devH));
        clip_ = full.Clone();
    }
    ~Interp() {
        delete clip_;
        delete layerG_;
        delete layer_;
        for (auto& kv : fontCache_) delete kv.second;
        for (auto& kv : imageCache_) delete kv.second;
        delete maskBits_;
    }

    void SetBase(const Mat& m) {
        base_ = m;
        cur_.ctm = m;
    }

    void Run(const std::vector<uint8_t>& data, ObjP res, int depth);

private:
    struct Saved {
        GState st;
        Region* clip;
    };

    void Op(const std::string& o, std::vector<ObjP>& a);
    void PaintPath(bool fill, bool stroke, bool eo);
    void FillShading(ObjP sh);
    bool DoTilingPattern(ObjP pat, int depth);
    void DoXObject(const std::string& name);
    void DoImage(ObjP xobj, const Mat& ctm);
    void ShowText(const std::string& bytes);
    void ApplyClip();
    Bitmap* ImageBits(ObjP xobj);
    // 把一个表单/图像流渲染到 w×h 位图（opaque=false 时背景透明），base 决定用户空间 → 位图像素
    Bitmap* RenderStream(ObjP streamObj, ObjP res, const Mat& base, int w, int h, bool opaque);
    // 把 /SMask 软蒙版渲染成 w×h 位图
    Bitmap* SoftMaskBits(ObjP smask, int w, int h);
    // ExtGState 里的 /SMask：按设置时的 CTM 渲染成整页尺寸的 alpha 图（按对象缓存）
    Bitmap* GsMaskBits();
    // 蒙版在某设备像素上的 alpha（无蒙版时返回 255）
    BYTE GsMaskAt(int x, int y);
    // 把当前软蒙版乘到离屏层上
    void ApplyMaskToLayer();
    // 层 × 蒙版（逐像素乘 alpha），useAlpha 时取 alpha 通道，否则取亮度
    void MultiplyAlpha(Bitmap* layer, Bitmap* mask, bool useAlpha);
    // 带透明度的图像绘制（alpha<1 时走 ImageAttributes）
    void DrawImageBmp(Bitmap* bmp, const PointF* pts, float alpha);
    // 混合模式：开一张离屏层，画完按 /BM 逐像素合成回目标位图
    bool BeginLayer();
    void EndLayer(int bm);
    void CompositeLayer(const Rect& bb, int bm);
    bool LayerNeeded() const {
        return (cur_.bm != 0 || cur_.smask != nullptr) && dst_ && !inLayer_;
    }

    // 连续「同状态纯描边」合并成一批再画：CAD 类稿件一页几十万条线段，
    // 逐条 DrawPath 光是设变换/裁剪就占八成时间。批次只在状态（ctm/颜色/线宽/
    // 虚线/裁剪）完全一致时累积，任何其它绘制或状态变化前先刷出，绘制顺序不变。
    void FlushStrokeBatch();
    bool StrokeBatchMatches(const Color& c, REAL lw, float a, Region* clip, const Mat& ctm) const;

    Doc& doc_;
    Graphics* g_;
    Graphics* mainG_;
    Bitmap* dst_ = nullptr;
    Bitmap* layer_ = nullptr;
    Graphics* layerG_ = nullptr;
    bool inLayer_ = false;
    int devW_, devH_;
    GState cur_;
    Mat base_;
    double cx_ = 0, cy_ = 0;
    GraphicsPath path_;
    bool hasPath_ = false;
    bool pendingClip_ = false;
    bool pendingClipEO_ = false;
    std::vector<Saved> stack_;
    Region* clip_ = nullptr;
    int baseN_ = 3;
    std::vector<ObjP> resStack_;
    std::map<void*, Bitmap*> imageCache_;
    std::map<std::wstring, Font*> fontCache_;
    std::map<void*, FontRes> fontResCache_;
    // 描边批次
    GraphicsPath batch_;
    bool batchOn_ = false;
    Mat batchCtm_;
    Color batchCol_;
    REAL batchLw_ = 0;
    float batchA_ = 1;
    int batchDashN_ = 0;
    double batchDash_[8] = {0};
    Region* batchClip_ = nullptr;
    // ExtGState /SMask 的整页 alpha 图（同一蒙版对象只烘一次）
    Bitmap* maskBits_ = nullptr;
    ObjP maskObj_;
    Mat maskCtm_;
    bool maskUseAlpha_ = false;
};

// ---------------- 混合模式（/BM）----------------

// 1 单位 = 0..1；返回值同样是 0..1
static inline double BmLum(double r, double g, double b) { return 0.3 * r + 0.59 * g + 0.11 * b; }

static inline void BmClipColor(double& r, double& g, double& b) {
    double l = BmLum(r, g, b);
    double n = std::min(r, std::min(g, b));
    double x = std::max(r, std::max(g, b));
    if (n < 0) {
        double d = l - n;
        if (d > 1e-9) {
            r = l + (r - l) * l / d;
            g = l + (g - l) * l / d;
            b = l + (b - l) * l / d;
        } else {
            r = g = b = l;
        }
    }
    if (x > 1) {
        double d = x - l;
        if (d > 1e-9) {
            r = l + (r - l) * (1 - l) / d;
            g = l + (g - l) * (1 - l) / d;
            b = l + (b - l) * (1 - l) / d;
        } else {
            r = g = b = l;
        }
    }
}

static inline void BmSetLum(double& r, double& g, double& b, double l) {
    double d = l - BmLum(r, g, b);
    r += d;
    g += d;
    b += d;
    BmClipColor(r, g, b);
}

static inline double BmSat(double r, double g, double b) {
    return std::max(r, std::max(g, b)) - std::min(r, std::min(g, b));
}

static inline void BmSetSat(double& r, double& g, double& b, double s) {
    double* mx = &r;
    double* md = &g;
    double* mn = &b;
    if (*mx < *md) std::swap(mx, md);
    if (*mx < *mn) std::swap(mx, mn);
    if (*md < *mn) std::swap(md, mn);
    if (*mx > *mn) {
        *md = (*md - *mn) * s / (*mx - *mn);
        *mx = s;
    } else {
        *md = *mx = 0;
    }
    *mn = 0;
}

static inline double BmChannel(int bm, double cb, double cs) {
    switch (bm) {
        case 1: return cb * cs;                                  // Multiply
        case 2: return cb + cs - cb * cs;                        // Screen
        case 3:                                                  // Overlay
            return cb <= 0.5 ? 2 * cb * cs : 1 - 2 * (1 - cb) * (1 - cs);
        case 4: return std::min(cb, cs);                         // Darken
        case 5: return std::max(cb, cs);                         // Lighten
        case 6: {                                                // ColorDodge
            if (cb <= 0) return 0;
            if (cs >= 1) return 1;
            return std::min(1.0, cb / (1 - cs));
        }
        case 7: {                                                // ColorBurn
            if (cb >= 1) return 1;
            if (cs <= 0) return 0;
            return 1 - std::min(1.0, (1 - cb) / cs);
        }
        case 8:                                                  // HardLight
            return cs <= 0.5 ? 2 * cb * cs : 1 - 2 * (1 - cb) * (1 - cs);
        case 9: {                                                // SoftLight
            if (cs <= 0.5) return cb - (1 - 2 * cs) * cb * (1 - cb);
            double d = cb <= 0.25 ? ((16 * cb - 12) * cb + 4) * cb : sqrt(cb);
            return cb + (2 * cs - 1) * (d - cb);
        }
        case 10: return fabs(cb - cs);                           // Difference
        case 11: return cb + cs - 2 * cb * cs;                   // Exclusion
        default: return cs;                                      // Normal
    }
}

// 非可分离模式（Hue / Saturation / Color / Luminosity）一次算三通道
static void BmNonSeparable(int bm, double& r, double& g, double& b, double sr, double sg,
                           double sb) {
    switch (bm) {
        case 12: {  // Hue
            double R = r, G = g, B = b;
            BmSetSat(sr, sg, sb, BmSat(R, G, B));
            BmSetLum(sr, sg, sb, BmLum(R, G, B));
            r = sr; g = sg; b = sb;
            break;
        }
        case 13: {  // Saturation
            double R = r, G = g, B = b;
            BmSetSat(R, G, B, BmSat(sr, sg, sb));
            BmSetLum(R, G, B, BmLum(r, g, b));
            r = R; g = G; b = B;
            break;
        }
        case 14: {  // Color
            double R = r, G = g, B = b;
            r = sr; g = sg; b = sb;
            BmSetLum(r, g, b, BmLum(R, G, B));
            break;
        }
        case 15: {  // Luminosity
            double R = r, G = g, B = b;
            r = sr; g = sg; b = sb;
            BmSetLum(R, G, B, BmLum(r, g, b));
            r = R; g = G; b = B;
            break;
        }
        default:
            r = sr; g = sg; b = sb;
            break;
    }
}

bool Interp::BeginLayer() {
    if (!dst_ || inLayer_ || devW_ <= 0 || devH_ <= 0) return false;
    if (!layer_ || layer_->GetWidth() != devW_ || layer_->GetHeight() != devH_) {
        delete layerG_;
        layerG_ = nullptr;
        delete layer_;
        layer_ = new Bitmap(devW_, devH_, PixelFormat32bppPARGB);
        if (!layer_ || layer_->GetLastStatus() != Ok) {
            delete layer_;
            layer_ = nullptr;
            return false;
        }
    }
    if (!layerG_) {
        layerG_ = new Graphics(layer_);
        if (!layerG_ || layerG_->GetLastStatus() != Ok) {
            delete layerG_;
            layerG_ = nullptr;
            return false;
        }
    }
    {
        Graphics cl(layer_);
        cl.SetCompositingMode(CompositingModeSourceCopy);
        cl.Clear(Color(0, 0, 0, 0));
    }
    layerG_->ResetTransform();
    layerG_->ResetClip();
    layerG_->SetSmoothingMode(SmoothingModeAntiAlias);
    layerG_->SetPixelOffsetMode(PixelOffsetModeHighQuality);
    layerG_->SetTextRenderingHint(TextRenderingHintAntiAlias);
    layerG_->SetCompositingQuality(CompositingQualityDefault);
    layerG_->SetCompositingMode(CompositingModeSourceOver);
    g_ = layerG_;
    inLayer_ = true;
    return true;
}

void Interp::EndLayer(int bm) {
    if (!inLayer_) return;
    g_ = mainG_;
    inLayer_ = false;
    if (!layer_ || !dst_) return;
    // clip_ 是设备像素坐标，取包围盒/判可见都必须用单位变换
    Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
    g_->SetTransform(&ident);

    // 只合成「层里真正画过的区域」：粗扫 alpha，避免整页逐像素
    Rect bb;
    if (clip_->GetBounds(&bb, g_) != Ok) return;
    bb.Intersect(Rect(0, 0, devW_, devH_));
    if (bb.Width <= 0 || bb.Height <= 0) return;

    Rect content;
    {
        BitmapData sd;
        Rect full(0, 0, devW_, devH_);
        if (layer_->LockBits(&full, ImageLockModeRead, PixelFormat32bppPARGB, &sd) == Ok) {
            int minx = devW_, miny = devH_, maxx = -1, maxy = -1;
            for (int y = 0; y < devH_; y += 4) {
                const BYTE* row = (const BYTE*)sd.Scan0 + (size_t)y * sd.Stride;
                for (int x = 0; x < devW_; x += 4) {
                    if (row[(size_t)x * 4 + 3]) {
                        if (x < minx) minx = x;
                        if (x > maxx) maxx = x;
                        if (y < miny) miny = y;
                        if (y > maxy) maxy = y;
                    }
                }
            }
            layer_->UnlockBits(&sd);
            if (maxx >= minx && maxy >= miny) {
                content = Rect(std::max(0, minx - 5), std::max(0, miny - 5),
                               std::min(devW_ - 1, maxx + 5) - std::max(0, minx - 5) + 1,
                               std::min(devH_ - 1, maxy + 5) - std::max(0, miny - 5) + 1);
                bb.Intersect(content);
            }
        }
    }
    if (bb.Width <= 0 || bb.Height <= 0) return;
    if (cur_.smask) ApplyMaskToLayer();
    CompositeLayer(bb, bm);
}

void Interp::CompositeLayer(const Rect& bb, int bm) {
    BitmapData ld, dd;
    if (layer_->LockBits(&bb, ImageLockModeRead, PixelFormat32bppPARGB, &ld) != Ok) return;
    if (dst_->LockBits(&bb, ImageLockModeRead | ImageLockModeWrite, PixelFormat32bppPARGB, &dd) !=
        Ok) {
        layer_->UnlockBits(&ld);
        return;
    }

    bool separable = !(bm >= 12 && bm <= 15);

    for (int y = 0; y < bb.Height; ++y) {
        const BYTE* lp = (const BYTE*)ld.Scan0 + (size_t)y * ld.Stride;
        BYTE* dp = (BYTE*)dd.Scan0 + (size_t)y * dd.Stride;
        for (int x = 0; x < bb.Width; ++x) {
            const BYTE* s = lp + (size_t)x * 4;
            BYTE* d = dp + (size_t)x * 4;
            int sa = s[3];
            if (sa == 0) continue;
            BOOL vis = clip_->IsVisible(bb.X + x, bb.Y + y, g_);
            if (!vis) continue;

            int da = d[3];
            double saF = sa / 255.0, daF = da / 255.0;
            // 反预乘得到直通色
            double sr = s[2] / (double)sa, sg = s[1] / (double)sa, sb = s[0] / (double)sa;
            double dr = da ? d[2] / (double)da : 0;
            double dg = da ? d[1] / (double)da : 0;
            double db = da ? d[0] / (double)da : 0;

            double br = dr, bg = dg, bl = db;
            double cr = sr, cg = sg, cb = sb;
            if (separable) {
                br = BmChannel(bm, dr, sr);
                bg = BmChannel(bm, dg, sg);
                bl = BmChannel(bm, db, sb);
            } else {
                double rr = dr, gg = dg, bb2 = db;
                BmNonSeparable(bm, rr, gg, bb2, sr, sg, sb);
                br = rr;
                bg = gg;
                bl = bb2;
            }

            // W3C / PDF 合成公式：co = (1-da)*cs*sa + (1-sa)*cb*da + sa*da*B(cb,cs)
            double oa = saF + daF - saF * daF;
            if (oa <= 1e-6) {
                d[0] = d[1] = d[2] = d[3] = 0;
                continue;
            }
            double ro = ((1 - daF) * saF * sr + (1 - saF) * daF * dr + saF * daF * br) / oa;
            double go = ((1 - daF) * saF * sg + (1 - saF) * daF * dg + saF * daF * bg) / oa;
            double bo = ((1 - daF) * saF * sb + (1 - saF) * daF * db + saF * daF * bl) / oa;

            ro = std::max(0.0, std::min(1.0, ro));
            go = std::max(0.0, std::min(1.0, go));
            bo = std::max(0.0, std::min(1.0, bo));
            // 写回预乘
            d[3] = (BYTE)(oa * 255 + 0.5);
            d[0] = (BYTE)(bo * oa * 255 + 0.5);
            d[1] = (BYTE)(go * oa * 255 + 0.5);
            d[2] = (BYTE)(ro * oa * 255 + 0.5);
        }
    }
    dst_->UnlockBits(&dd);
    layer_->UnlockBits(&ld);
}

void Interp::ApplyClip() {
    FlushStrokeBatch();
    if (!hasPath_) return;
    GraphicsPath tmp;
    tmp.AddPath(&path_, false);
    Matrix m = cur_.ctm.ToG();
    tmp.Transform(&m);
    Region r(&tmp);
    clip_->Intersect(&r);
    pendingClip_ = false;
    pendingClipEO_ = false;
}

// ---------------- 渐变 / 着色 ----------------

static int CSComps(Doc& doc, ObjP cs) {
    ObjP c = doc.Res(cs);
    if (!c) return 3;
    if (c->t == Obj::Name) {
        if (c->str == "DeviceGray" || c->str == "G" || c->str == "CalGray") return 1;
        if (c->str == "DeviceCMYK" || c->str == "CMYK") return 4;
        return 3;
    }
    if (c->t == Obj::Arr && !c->arr.empty()) {
        ObjP h = doc.Res(c->arr[0]);
        std::string hn = (h && h->t == Obj::Name) ? h->str : "";
        if (hn == "ICCBased" && c->arr.size() > 1) {
            ObjP st = doc.Res(c->arr[1]);
            if (st) {
                int n = (int)st->N("N", 3);
                return (n >= 1 && n <= 4) ? n : 3;
            }
        }
        if (hn == "Indexed") return 1;
        if (hn == "CalGray") return 1;
        if (hn == "CalRGB") return 3;
        if (hn == "Lab") return 3;
        if (hn == "Separation") return 1;
        if (hn == "DeviceN" && c->arr.size() > 1) {
            ObjP names = doc.Res(c->arr[1]);
            if (names && names->t == Obj::Arr) return (int)names->arr.size();
            return 1;
        }
        if (hn == "Pattern") return 0;
    }
    return 3;
}

static void EvalFunc(Doc& doc, ObjP fn, double t, std::vector<double>& out, int depth);

static void EvalType2(Doc& doc, ObjP fn, double t, std::vector<double>& out) {
    ObjP c0 = doc.Res(fn->Get("C0"));
    ObjP c1 = doc.Res(fn->Get("C1"));
    double n = fn->N("N", 1);
    size_t nc = out.empty() ? 1 : out.size();
    if (c0 && c0->t == Obj::Arr) nc = c0->arr.size();
    out.assign(nc, 0.0);
    double tt = (t <= 0) ? 0 : (t >= 1 ? 1 : pow(t, n));
    for (size_t i = 0; i < nc; ++i) {
        double v0 = 0, v1 = 1;
        if (c0 && c0->t == Obj::Arr && i < c0->arr.size()) {
            ObjP e = doc.Res(c0->arr[i]);
            if (e && e->t == Obj::Num) v0 = e->num;
        }
        if (c1 && c1->t == Obj::Arr && i < c1->arr.size()) {
            ObjP e = doc.Res(c1->arr[i]);
            if (e && e->t == Obj::Num) v1 = e->num;
        }
        out[i] = v0 + (v1 - v0) * tt;
    }
}

static void EvalFunc(Doc& doc, ObjP fn, double t, std::vector<double>& out, int depth) {
    if (!fn || depth > 4) return;
    int type = (int)fn->N("FunctionType", 2);
    if (type == 2) {
        EvalType2(doc, fn, t, out);
        return;
    }
    if (type == 3) {  // 分段拼接
        ObjP fns = doc.Res(fn->Get("Functions"));
        ObjP bnd = doc.Res(fn->Get("Bounds"));
        ObjP enc = doc.Res(fn->Get("Encode"));
        if (!fns || fns->t != Obj::Arr || fns->arr.empty()) return;
        size_t idx = 0;
        if (bnd && bnd->t == Obj::Arr) {
            for (size_t i = 0; i < bnd->arr.size(); ++i) {
                ObjP e = doc.Res(bnd->arr[i]);
                if (e && e->t == Obj::Num && t > e->num) idx = i + 1;
            }
        }
        if (idx >= fns->arr.size()) idx = fns->arr.size() - 1;
        double e0 = 0, e1 = 1;
        if (enc && enc->t == Obj::Arr && idx * 2 + 1 < enc->arr.size()) {
            ObjP a0 = doc.Res(enc->arr[idx * 2]);
            ObjP a1 = doc.Res(enc->arr[idx * 2 + 1]);
            if (a0 && a0->t == Obj::Num) e0 = a0->num;
            if (a1 && a1->t == Obj::Num) e1 = a1->num;
        }
        double lo = (idx == 0) ? 0.0 : 0.0;
        if (bnd && bnd->t == Obj::Arr && idx > 0 && idx - 1 < bnd->arr.size()) {
            ObjP e = doc.Res(bnd->arr[idx - 1]);
            if (e && e->t == Obj::Num) lo = e->num;
        }
        double hi = 1.0;
        if (bnd && bnd->t == Obj::Arr && idx < bnd->arr.size()) {
            ObjP e = doc.Res(bnd->arr[idx]);
            if (e && e->t == Obj::Num) hi = e->num;
        }
        double u = (hi - lo > 1e-9) ? (t - lo) / (hi - lo) : 0;
        if (u < 0) u = 0;
        if (u > 1) u = 1;
        EvalFunc(doc, doc.Res(fns->arr[idx]), e0 + u * (e1 - e0), out, depth + 1);
        return;
    }
    if (type == 0 && fn->t == Obj::Stream) {  // 采样表
        ObjP size = doc.Res(fn->Get("Size"));
        ObjP range = doc.Res(fn->Get("Range"));
        std::vector<uint8_t> d = doc.Decode(fn);
        if (d.empty()) return;
        int n = range && range->t == Obj::Arr ? (int)range->arr.size() / 2 : 1;
        if (n < 1) n = 1;
        int sz = 1;
        if (size && size->t == Obj::Arr && !size->arr.empty()) {
            ObjP e = doc.Res(size->arr[0]);
            if (e && e->t == Obj::Num) sz = (int)e->num;
        }
        if (sz < 1) sz = 1;
        double u = (t < 0) ? 0 : (t > 1 ? 1 : t);
        int idx = (int)(u * (sz - 1) + 0.5);
        out.assign(n, 0.0);
        if ((size_t)(idx * n + n) <= d.size())
            for (int k = 0; k < n; ++k) out[k] = d[idx * n + k] / 255.0;
        return;
    }
    // Type 4 (PostScript) 等：退化为灰度斜坡
    out.assign(1, t);
}

// ---------------- 颜色空间 → RGB ----------------
// 之前 sc/scn 按操作数个数猜颜色空间，遇到 DeviceCMYK / ICCBased(N=4) / Separation
// 就会被当成 RGB 解释，整块填充偏色；这里按声明的颜色空间逐类换算。

static inline BYTE U8(double v) {
    return (BYTE)std::max(0.0, std::min(255.0, v * 255.0 + 0.5));
}

static inline Color CmykColor(double c, double m, double y, double k) {
    c = std::max(0.0, std::min(1.0, c));
    m = std::max(0.0, std::min(1.0, m));
    y = std::max(0.0, std::min(1.0, y));
    k = std::max(0.0, std::min(1.0, k));
    // 走内嵌的铜版纸 CMYK 表：原来的 (1-C)(1-K) 会让饱和色过艳、K 单独压到纯黑
    unsigned char rgb[3];
    CmykProfileToRgb8(c, m, y, k, rgb);
    return Color(255, rgb[0], rgb[1], rgb[2]);
}

// 带内嵌 ICC 的 CMYK → RGB：有 ICC 就按文档自己的特性文件转，转换器按 profile 内容缓存
static bool IccCmykToRgb(const std::vector<uint8_t>& icc, const double v[4], unsigned char rgb[3]) {
    struct Entry {
        std::vector<uint8_t> icc;
        cmsHTRANSFORM tr = nullptr;
    };
    static std::map<uint64_t, Entry> cache;
    if (icc.size() < 128) return false;
    uint64_t h = 1469598103934665603ULL;
    for (uint8_t b : icc) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    cmsHTRANSFORM tr = nullptr;
    auto it = cache.find(h);
    if (it != cache.end() && it->second.icc == icc) {
        tr = it->second.tr;
    } else {
        cmsHPROFILE src = cmsOpenProfileFromMem(icc.data(), (cmsUInt32Number)icc.size());
        cmsHPROFILE dst = cmsCreate_sRGBProfile();
        if (!src || !dst) {
            if (src) cmsCloseProfile(src);
            if (dst) cmsCloseProfile(dst);
            return false;
        }
        tr = cmsCreateTransform(src, TYPE_CMYK_8, dst, TYPE_RGB_8, INTENT_PERCEPTUAL, 0);
        cmsCloseProfile(dst);
        cmsCloseProfile(src);
        if (!tr) return false;
        Entry e;
        e.icc = icc;
        e.tr = tr;
        cache[h] = e;
    }
    uint8_t in[4], out[3];
    for (int i = 0; i < 4; ++i) {
        double x = std::max(0.0, std::min(1.0, v[i]));
        in[i] = (uint8_t)(x * 255.0 + 0.5);
    }
    cmsDoTransform(tr, in, out, 1);
    rgb[0] = out[0];
    rgb[1] = out[1];
    rgb[2] = out[2];
    return true;
}

static Color ComposeColor(Doc& doc, ObjP cs, const std::vector<double>& v);

// Indexed 调色板取色
static bool IndexedColor(Doc& doc, ObjP base, int hival, ObjP lookup, double value, Color& out) {
    if (hival < 0) hival = 0;
    int idx = (int)(std::max(0.0, std::min(1.0, value)) * hival + 0.5);
    int nc = CSComps(doc, base);
    if (nc < 1) nc = 3;
    std::vector<double> comp(nc, 0.0);
    if (lookup && lookup->t == Obj::Stream) {
        std::vector<uint8_t> d = doc.Decode(lookup);
        size_t off = (size_t)idx * nc;
        if (off + nc <= d.size()) {
            for (int i = 0; i < nc; ++i) comp[i] = d[off + i] / 255.0;
            out = ComposeColor(doc, base, comp);
            return true;
        }
        return false;
    }
    if (lookup && lookup->t == Obj::Str) {
        const std::string& s = lookup->str;
        size_t off = (size_t)idx * nc;
        if (off + nc <= s.size()) {
            for (int i = 0; i < nc; ++i) comp[i] = (uint8_t)s[off + i] / 255.0;
            out = ComposeColor(doc, base, comp);
            return true;
        }
    }
    return false;
}

static Color ComposeColor(Doc& doc, ObjP cs, const std::vector<double>& v) {
    cs = doc.Res(cs);
    double c0 = v.size() > 0 ? v[0] : 0.0;
    double c1 = v.size() > 1 ? v[1] : 0.0;
    double c2 = v.size() > 2 ? v[2] : 0.0;
    double c3 = v.size() > 3 ? v[3] : 0.0;

    if (!cs) {  // 没声明颜色空间：按分量个数猜（1 灰 / 4 CMYK / 其余 RGB）
        if (v.size() == 1) { BYTE b = U8(c0); return Color(255, b, b, b); }
        if (v.size() == 4) return CmykColor(c0, c1, c2, c3);
        return Color(255, U8(c0), U8(c1), U8(c2));
    }

    std::string head;
    ObjP arrItem;  // ICCBased 的流 / Indexed 的基色空间等
    if (cs->t == Obj::Name) {
        head = cs->str;
    } else if (cs->t == Obj::Arr && !cs->arr.empty()) {
        ObjP h = doc.Res(cs->arr[0]);
        if (h && h->t == Obj::Name) head = h->str;
    }

    if (head == "DeviceGray" || head == "G" || head == "CalGray") {
        BYTE b = U8(c0);
        return Color(255, b, b, b);
    }
    if (head == "DeviceCMYK" || head == "CMYK") return CmykColor(c0, c1, c2, c3);
    if (head == "DeviceRGB" || head == "RGB" || head == "CalRGB")
        return Color(255, U8(c0), U8(c1), U8(c2));
    if (head == "Lab") {  // Lab → 近似 sRGB
        double L = c0, a = c1, b2 = c2;
        if (L < 0) L = 0;
        if (L > 100) L = 100;
        double fy = (L + 16) / 116.0;
        double fx = fy + a / 500.0, fz = fy - b2 / 200.0;
        auto finv = [](double t) {
            return t > 6.0 / 29.0 ? t * t * t : 3 * (6.0 / 29.0) * (6.0 / 29.0) * (t - 4.0 / 29.0);
        };
        double X = 0.95047 * finv(fx), Y = finv(fy), Z = 1.08883 * finv(fz);
        double R = 3.2406 * X - 1.5372 * Y - 0.4986 * Z;
        double G = -0.9689 * X + 1.8758 * Y + 0.0415 * Z;
        double B = 0.0557 * X - 0.2040 * Y + 1.0570 * Z;
        auto gam = [](double x) {
            x = std::max(0.0, std::min(1.0, x));
            return x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - 0.055;
        };
        return Color(255, U8(gam(R)), U8(gam(G)), U8(gam(B)));
    }
    if (head == "ICCBased" && cs->t == Obj::Arr && cs->arr.size() > 1) {
        ObjP st = doc.Res(cs->arr[1]);
        int n = st ? (int)st->N("N", 3) : 3;
        if (n == 1) { BYTE b = U8(c0); return Color(255, b, b, b); }
        if (n == 4) {
            // 文档自带 CMYK 特性文件时按它转，没带才退回默认铜版纸表
            if (st && st->t == Obj::Stream) {
                static std::map<const void*, std::pair<size_t, std::vector<uint8_t>>> iccCache;
                std::vector<uint8_t> icc;
                auto it = iccCache.find((const void*)st.get());
                if (it != iccCache.end() && it->second.first == st->data.size()) {
                    icc = it->second.second;
                } else {
                    icc = doc.Decode(st);
                    iccCache[(const void*)st.get()] = std::make_pair(st->data.size(), icc);
                }
                double v4[4] = {c0, c1, c2, c3};
                unsigned char rgb[3];
                if (IccCmykToRgb(icc, v4, rgb)) return Color(255, rgb[0], rgb[1], rgb[2]);
            }
            return CmykColor(c0, c1, c2, c3);
        }
        return Color(255, U8(c0), U8(c1), U8(c2));
    }
    if (head == "Indexed" && cs->t == Obj::Arr && cs->arr.size() >= 4) {
        ObjP base = doc.Res(cs->arr[1]);
        ObjP hi = doc.Res(cs->arr[2]);
        ObjP lk = doc.Res(cs->arr[3]);
        int hival = (hi && hi->t == Obj::Num) ? (int)hi->num : 255;
        Color out(255, 0, 0, 0);
        if (IndexedColor(doc, base, hival, lk, c0, out)) return out;
        return Color(255, 0, 0, 0);
    }
    if ((head == "Separation" || head == "DeviceN") && cs->t == Obj::Arr) {
        // [Separation name alternate fn] / [DeviceN names alternate fn]
        size_t altIdx = (head == "Separation") ? 2 : 2;
        size_t fnIdx = (head == "Separation") ? 3 : 3;
        ObjP alt = cs->arr.size() > altIdx ? doc.Res(cs->arr[altIdx]) : nullptr;
        ObjP fn = cs->arr.size() > fnIdx ? doc.Res(cs->arr[fnIdx]) : nullptr;

        // DeviceN 分色名若全是标准印刷油墨（Cyan/Magenta/Yellow/Black），
        // 其 tint transform 实质就是把 n 个分量原样铺到 CMYK 上（缺失分量补 0）。
        // Illustrator 导出的 [Cyan Magenta Yellow] 铁版渐变就属于这类，直接按下标落位，
        // 比让 Type 4 / 采样函数退化稳妥（早前整块渐变被当 RGB 解释，青条显绿、品红条显蓝）。
        if (head == "DeviceN" && cs->arr.size() >= 2) {
            ObjP names = doc.Res(cs->arr[1]);
            if (names && names->t == Obj::Arr && !names->arr.empty() && v.size() >= names->arr.size()) {
                std::vector<int> slot;
                bool known = true;
                for (size_t i = 0; i < names->arr.size(); ++i) {
                    ObjP nm = doc.Res(names->arr[i]);
                    std::string s = (nm && nm->t == Obj::Name) ? nm->str : "";
                    if (s == "Cyan") slot.push_back(0);
                    else if (s == "Magenta") slot.push_back(1);
                    else if (s == "Yellow") slot.push_back(2);
                    else if (s == "Black") slot.push_back(3);
                    else { known = false; break; }
                }
                if (known) {
                    std::vector<double> comps(4, 0.0);
                    for (size_t i = 0; i < slot.size(); ++i) comps[slot[i]] = v[i];
                    ObjP altCS = doc.Res(alt);
                    if (altCS && CSComps(doc, altCS) == 4) return CmykColor(comps[0], comps[1], comps[2], comps[3]);
                    if (altCS) return ComposeColor(doc, altCS, comps);
                    return CmykColor(comps[0], comps[1], comps[2], comps[3]);
                }
            }
        }
        std::vector<double> comps;
        if (alt) {
            int na = CSComps(doc, alt);
            comps.assign(na > 0 ? na : 1, 0.0);
        }
        if (fn) EvalFunc(doc, fn, c0, comps, 0);
        if (alt) return ComposeColor(doc, alt, comps);
        BYTE b = U8(c0);
        return Color(255, b, b, b);
    }
    if (head == "Pattern") return Color(255, 0, 0, 0);

    if (v.size() == 1) { BYTE b = U8(c0); return Color(255, b, b, b); }
    if (v.size() == 4) return CmykColor(c0, c1, c2, c3);
    return Color(255, U8(c0), U8(c1), U8(c2));
}

void Interp::FillShading(ObjP sh) {
    FlushStrokeBatch();
    if (!sh) return;
    int type = (int)sh->N("ShadingType", 2);
    if (type != 2 && type != 3) return;

    ObjP co = doc_.Res(sh->Get("Coords"));
    if (!co || co->t != Obj::Arr) return;
    double c[6] = {0, 0, 0, 0, 1, 0};
    for (size_t i = 0; i < co->arr.size() && i < 6; ++i) {
        ObjP e = doc_.Res(co->arr[i]);
        if (e && e->t == Obj::Num) c[i] = e->num;
    }

    ObjP fn = doc_.Res(sh->Get("Function"));
    if (!fn) return;
    // 颜色空间不再靠 CSComps 猜分量，交给 ComposeColor 逐类换算

    bool ext0 = false, ext1 = false;
    ObjP ex = doc_.Res(sh->Get("Extend"));
    if (ex && ex->t == Obj::Arr) {
        for (size_t i = 0; i < ex->arr.size() && i < 2; ++i) {
            ObjP e = doc_.Res(ex->arr[i]);
            bool v = e && e->t == Obj::Bool ? e->b : false;
            if (e && e->t == Obj::Name) v = (e->str == "true");
            if (i == 0) ext0 = v; else ext1 = v;
        }
    }

    Mat inv;
    if (!cur_.ctm.Inv(inv)) return;

    Rect bb;
    if (clip_->GetBounds(&bb, g_) != Ok) return;
    int x0 = std::max(0, (int)bb.X), y0 = std::max(0, (int)bb.Y);
    int x1 = std::min(devW_, (int)(bb.X + bb.Width)), y1 = std::min(devH_, (int)(bb.Y + bb.Height));
    int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) return;
    if ((long long)w * h > 12000000) return;

    // 设备空间 → 着色空间：t 关于设备坐标的函数
    double p0x = 0, p0y = 0, p1x = 0, p1y = 0, r0 = 0, r1 = 0;
    double invA = 1, invB = 0, invC = 0, invD = 0, invE = 0, invF = 0;
    invA = inv.a; invB = inv.b; invC = inv.c; invD = inv.d; invE = inv.e; invF = inv.f;
    if (type == 2) {
        p0x = c[0]; p0y = c[1]; p1x = c[2]; p1y = c[3];
    } else {
        p0x = c[0]; p0y = c[1]; r0 = c[2];
        p1x = c[3]; p1y = c[4]; r1 = c[5];
    }

    Bitmap tmp(w, h, PixelFormat32bppPARGB);
    if (tmp.GetLastStatus() != Ok) return;
    Rect lr(0, 0, w, h);
    BitmapData bd;
    if (tmp.LockBits(&lr, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Ok) return;

    // ExtGState 软蒙版：阴影/渐隐叠色常用，不乘就会整块实色盖住底图
    BitmapData mb;
    bool haveMask = false;
    int mstride = 0;
    const BYTE* mscan = nullptr;
    Bitmap* maskBmp = nullptr;
    if (cur_.smask) {
        maskBmp = GsMaskBits();
        if (maskBmp) {
            Rect full(0, 0, devW_, devH_);
            if (maskBmp->LockBits(&full, ImageLockModeRead, PixelFormat32bppPARGB, &mb) == Ok) {
                haveMask = true;
                mscan = (const BYTE*)mb.Scan0;
                mstride = mb.Stride;
            }
        }
    }

    std::vector<double> val;
    for (int py = 0; py < h; ++py) {
        BYTE* dst = (BYTE*)bd.Scan0 + (size_t)py * bd.Stride;
        for (int px = 0; px < w; ++px) {
            double dx = x0 + px + 0.5, dy = y0 + py + 0.5;
            double sx = invA * dx + invC * dy + invE;
            double sy = invB * dx + invD * dy + invF;
            double t = 0;
            bool ok = true;
            if (type == 2) {
                double ax = p1x - p0x, ay = p1y - p0y;
                double len2 = ax * ax + ay * ay;
                if (len2 < 1e-12) { t = 0; }
                else t = ((sx - p0x) * ax + (sy - p0y) * ay) / len2;
            } else {
                // 求 |P - C0 - t*(C1-C0)| = r0 + t*(r1-r0)
                double cdx = p1x - p0x, cdy = p1y - p0y;
                double dr = r1 - r0;
                double fx = p0x - sx, fy = p0y - sy;
                double A = cdx * cdx + cdy * cdy - dr * dr;
                double B = 2 * (fx * cdx + fy * cdy + r0 * dr);
                double C = fx * fx + fy * fy - r0 * r0;
                if (fabs(A) < 1e-12) {
                    t = (fabs(B) < 1e-12) ? 0 : -C / B;
                } else {
                    double disc = B * B - 4 * A * C;
                    if (disc < 0) { ok = false; }
                    else {
                        double sq = sqrt(disc);
                        double ta = (-B + sq) / (2 * A), tb = (-B - sq) / (2 * A);
                        double lo = std::min(ta, tb), hi = std::max(ta, tb);
                        if (lo >= 0 && lo <= 1) t = lo;
                        else if (hi >= 0 && hi <= 1) t = hi;
                        else if (lo >= 0) t = lo;
                        else t = hi;
                    }
                }
            }
            double tt = t;
            if (tt < 0) { if (ext0) tt = 0; else ok = false; }
            if (tt > 1) { if (ext1) tt = 1; else ok = false; }

            BYTE* q = dst + (size_t)px * 4;
            if (!ok) {
                q[0] = q[1] = q[2] = q[3] = 0;
                continue;
            }
            EvalFunc(doc_, fn, tt, val, 0);
            // 不再按分量个数硬猜：走完整颜色空间换算，DeviceN/Separation/ICCBased
            // 的渐变条才能转成正确的 RGB（早前把 DeviceN 三分量直接当 RGB 用）。
            Color sc = ComposeColor(doc_, sh->Get("ColorSpace"), val);
            double R = sc.GetRed() / 255.0;
            double G = sc.GetGreen() / 255.0;
            double B = sc.GetBlue() / 255.0;
            double A = std::max(0.0f, std::min(1.0f, cur_.fillA));
            if (haveMask) {
                int mx = x0 + px, my = y0 + py;
                int mv = 0;
                if (mx >= 0 && my >= 0 && mx < devW_ && my < devH_) {
                    const BYTE* m = mscan + (size_t)my * mstride + (size_t)mx * 4;
                    mv = maskUseAlpha_ ? m[3] : (30 * m[2] + 59 * m[1] + 11 * m[0]) / 100;
                }
                A *= mv / 255.0;
            }
            q[0] = (BYTE)std::max(0.0, std::min(255.0, B * 255 * A));
            q[1] = (BYTE)std::max(0.0, std::min(255.0, G * 255 * A));
            q[2] = (BYTE)std::max(0.0, std::min(255.0, R * 255 * A));
            q[3] = (BYTE)(A * 255);
        }
    }
    tmp.UnlockBits(&bd);
    if (haveMask) maskBmp->UnlockBits(&mb);
    Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
    g_->SetTransform(&ident);
    g_->SetClip(clip_);
    g_->SetInterpolationMode(InterpolationModeNearestNeighbor);
    g_->DrawImage(&tmp, x0, y0, w, h);
}

// 平铺图案（PatternType 1）：把 /XObject 的内容在 /BBox 网格里重复绘制
bool Interp::DoTilingPattern(ObjP pat, int depth) {
    FlushStrokeBatch();
    if (!pat || depth > 4) return false;
    ObjP xo = doc_.Res(pat->Get("XObject"));
    if (!xo || xo->t != Obj::Stream) return false;
    ObjP bb = doc_.Res(pat->Get("BBox"));
    if (!bb || bb->t != Obj::Arr || bb->arr.size() != 4) return false;

    double v[4] = {0, 0, 1, 1};
    for (int i = 0; i < 4; ++i) {
        ObjP e = doc_.Res(bb->arr[i]);
        if (e && e->t == Obj::Num) v[i] = e->num;
    }
    double bx = std::min(v[0], v[2]), by = std::min(v[1], v[3]);
    double bw = fabs(v[2] - v[0]), bh = fabs(v[3] - v[1]);
    if (bw < 0.01 || bh < 0.01) return false;

    Mat patM;
    ObjP mo = doc_.Res(pat->Get("Matrix"));
    if (mo && mo->t == Obj::Arr && mo->arr.size() == 6) {
        double mv[6] = {1, 0, 0, 1, 0, 0};
        for (int i = 0; i < 6; ++i) {
            ObjP e = doc_.Res(mo->arr[i]);
            if (e && e->t == Obj::Num) mv[i] = e->num;
        }
        patM.a = (REAL)mv[0]; patM.b = (REAL)mv[1]; patM.c = (REAL)mv[2];
        patM.d = (REAL)mv[3]; patM.e = (REAL)mv[4]; patM.f = (REAL)mv[5];
    }
    Mat full = Mat::Mul(patM, base_);
    Mat inv;
    if (!full.Inv(inv)) return false;

    std::vector<uint8_t> body = doc_.Decode(xo);
    if (body.empty()) return false;

    Rect eb;
    if (clip_->GetBounds(&eb, g_) != Ok) return false;
    if (eb.Width <= 0 || eb.Height <= 0) return false;
    // 设备裁剪框反算到图案空间，得到需要铺的瓦片范围
    double cx[4], cy[4];
    inv.Apply(eb.X, eb.Y, cx[0], cy[0]);
    inv.Apply(eb.X + eb.Width, eb.Y, cx[1], cy[1]);
    inv.Apply(eb.X, eb.Y + eb.Height, cx[2], cy[2]);
    inv.Apply(eb.X + eb.Width, eb.Y + eb.Height, cx[3], cy[3]);
    double minx = cx[0], maxx = cx[0], miny = cy[0], maxy = cy[0];
    for (int i = 1; i < 4; ++i) {
        minx = std::min(minx, cx[i]);
        maxx = std::max(maxx, cx[i]);
        miny = std::min(miny, cy[i]);
        maxy = std::max(maxy, cy[i]);
    }
    int i0 = (int)floor((minx - bx) / bw) - 1, i1 = (int)ceil((maxx - bx) / bw) + 1;
    int j0 = (int)floor((miny - by) / bh) - 1, j1 = (int)ceil((maxy - by) / bh) + 1;
    long long count = (long long)(i1 - i0 + 1) * (j1 - j0 + 1);
    if (count <= 0 || count > 4096) return false;

    ObjP subRes = doc_.Res(xo->Get("Resources"));
    if (!subRes && !resStack_.empty()) subRes = resStack_.back();

    int drawn = 0;
    for (int j = j0; j <= j1; ++j) {
        for (int i = i0; i <= i1; ++i) {
            Mat tile;
            tile.e = (REAL)(bx + i * bw);
            tile.f = (REAL)(by + j * bh);
            Mat m = Mat::Mul(tile, full);

            Region* savedClip = clip_->Clone();
            GState saved = cur_;

            // 瓦片本身也裁到 bbox
            GraphicsPath tp;
            tp.AddLine((REAL)bx, (REAL)by, (REAL)(bx + bw), (REAL)by);
            tp.AddLine((REAL)(bx + bw), (REAL)by, (REAL)(bx + bw), (REAL)(by + bh));
            tp.AddLine((REAL)(bx + bw), (REAL)(by + bh), (REAL)bx, (REAL)(by + bh));
            tp.AddLine((REAL)bx, (REAL)(by + bh), (REAL)bx, (REAL)by);
            tp.CloseFigure();
            Matrix tm = m.ToG();
            tp.Transform(&tm);
            Region tr(&tp);
            clip_->Intersect(&tr);

            Matrix ident(1, 0, 0, 1, 0, 0);
            g_->SetTransform(&ident);
            g_->SetClip(clip_);

            cur_.ctm = m;
            Run(body, subRes, depth + 1);
            cur_ = saved;

            delete clip_;
            clip_ = savedClip;
            g_->SetClip(clip_);
            ++drawn;
        }
    }
    return drawn > 0;
}

bool Interp::StrokeBatchMatches(const Color& c, REAL lw, float a, Region* clip,
                                const Mat& ctm) const {
    if (!batchOn_) return false;
    if (clip != batchClip_) return false;
    if (c.GetValue() != batchCol_.GetValue() || lw != batchLw_ || a != batchA_) return false;
    if (cur_.dashCount != batchDashN_) return false;
    for (int i = 0; i < cur_.dashCount && i < 8; ++i)
        if (cur_.dash[i] != batchDash_[i]) return false;
    return ctm.a == batchCtm_.a && ctm.b == batchCtm_.b && ctm.c == batchCtm_.c &&
           ctm.d == batchCtm_.d && ctm.e == batchCtm_.e && ctm.f == batchCtm_.f;
}

void Interp::FlushStrokeBatch() {
    if (!batchOn_) return;
    batchOn_ = false;
    if (batch_.GetPointCount() <= 0) {
        batch_.Reset();
        return;
    }
    Color sc((BYTE)std::max(0.0f, std::min(255.0f, batchCol_.GetA() * batchA_)), batchCol_.GetR(),
             batchCol_.GetG(), batchCol_.GetB());
    Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
    g_->SetTransform(&ident);
    g_->SetClip(batchClip_ ? batchClip_ : clip_);
    Matrix m = batchCtm_.ToG();
    g_->SetTransform(&m);
    Pen pen(sc, batchLw_);
    if (batchDashN_ > 0) {
        std::vector<REAL> dashes;
        for (int i = 0; i < batchDashN_ && i < 8; ++i)
            dashes.push_back((REAL)std::max(0.01, batchDash_[i]));
        if (!dashes.empty()) pen.SetDashPattern(dashes.data(), (INT)dashes.size());
    }
    batch_.SetFillMode(FillModeWinding);
    g_->DrawPath(&pen, &batch_);
    batch_.Reset();
}

void Interp::PaintPath(bool fill, bool stroke, bool eo) {
    if (!hasPath_) return;
    if (g_pdfStatsOn) {
        g_pdfStatPath++;
        if (fill) g_pdfStatFill++;
        if (stroke) g_pdfStatStroke++;
    }
    ULONGLONG statT0 = g_pdfStatsOn ? GetTickCount64() : 0;

    int bm = cur_.bm;
    bool lay = LayerNeeded() && BeginLayer();

    // 纯描边 + 状态稳定 → 攒进批次，稍后一次性画（CAD 图纸能有几十万条线段）。
    // 只用不透明颜色合并：半透明多次叠加会被记成一次，颜色就变了。
    // 填充不合并：CAD 稿里填充/描边高频交替，合并反而不断打断描边批次。
    if (stroke && !fill && !lay && cur_.dashCount <= 8 && cur_.strokeA >= 0.999f &&
        cur_.fillPat.empty() && cur_.strokePat.empty()) {
        Color raw = cur_.stroke;
        REAL lw = (REAL)std::max(0.05, cur_.lw);
        if (!StrokeBatchMatches(raw, lw, cur_.strokeA, clip_, cur_.ctm)) {
            FlushStrokeBatch();
            batchOn_ = true;
            batchCol_ = raw;
            batchLw_ = lw;
            batchA_ = cur_.strokeA;
            batchDashN_ = cur_.dashCount;
            for (int i = 0; i < 8; ++i) batchDash_[i] = i < cur_.dashCount ? cur_.dash[i] : 0;
            batchClip_ = clip_;
            batchCtm_ = cur_.ctm;
        }
        batch_.AddPath(&path_, false);
        if (batch_.GetPointCount() > 40000) FlushStrokeBatch();
        if (g_pdfStatsOn) g_pdfStatPathMs += (long long)(GetTickCount64() - statT0);
        return;
    }
    FlushStrokeBatch();  // 填充/图案描边/分层：先把之前攒的描边按原顺序画掉

    Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
    Matrix m = cur_.ctm.ToG();

    g_->SetTransform(&ident);
    g_->SetClip(clip_);
    g_->SetTransform(&m);

    path_.SetFillMode(eo ? FillModeAlternate : FillModeWinding);

    if (fill) {
        bool shaded = false;
        if (!cur_.fillPat.empty()) {
            ObjP res = resStack_.empty() ? nullptr : resStack_.back();
            ObjP pats = res ? doc_.Res(res->Get("Pattern")) : nullptr;
            ObjP pat = pats ? doc_.Res(pats->Get(cur_.fillPat)) : nullptr;
            if (pat) {
                // 先各自计算图案状态，再统一裁剪到「当前路径 ∩ 现裁剪」
                Region* saved = clip_;
                GraphicsPath tap;
                tap.AddPath(&path_, false);
                Matrix pm = cur_.ctm.ToG();
                tap.Transform(&pm);
                Region pr(&tap);
                Region* nc = clip_->Clone();
                nc->Intersect(&pr);
                clip_ = nc;

                ObjP sh = doc_.Res(pat->Get("Shading"));
                int ptype = (int)pat->N("PatternType", 1);

                if (sh) {
                    // 图案矩阵：pattern space -> 页面默认用户空间（与当前 CTM 无关）
                    Mat patM;
                    ObjP mo = doc_.Res(pat->Get("Matrix"));
                    if (mo && mo->t == Obj::Arr && mo->arr.size() == 6) {
                        double v[6] = {1, 0, 0, 1, 0, 0};
                        for (int i = 0; i < 6; ++i) {
                            ObjP e = doc_.Res(mo->arr[i]);
                            if (e && e->t == Obj::Num) v[i] = e->num;
                        }
                        patM.a = (REAL)v[0]; patM.b = (REAL)v[1]; patM.c = (REAL)v[2];
                        patM.d = (REAL)v[3]; patM.e = (REAL)v[4]; patM.f = (REAL)v[5];
                    }
                    Mat keep = cur_.ctm;
                    cur_.ctm = Mat::Mul(patM, base_);
                    FillShading(sh);
                    cur_.ctm = keep;
                    shaded = true;
                } else if (ptype == 1) {
                    shaded = DoTilingPattern(pat, 0);
                }

                delete clip_;
                clip_ = saved;
                g_->SetClip(clip_);
            }
        }
        if (!shaded) {
            Color c = cur_.fill;
            SolidBrush br(Color((BYTE)std::max(0.0f, std::min(255.0f, c.GetA() * cur_.fillA)),
                                c.GetR(), c.GetG(), c.GetB()));
            g_->FillPath(&br, &path_);
        }
    }
    if (stroke) {
        Color c = cur_.stroke;
        Color sc((BYTE)std::max(0.0f, std::min(255.0f, c.GetA() * cur_.strokeA)), c.GetR(), c.GetG(),
                 c.GetB());
        REAL lw = (REAL)std::max(0.05, cur_.lw);
        Pen pen(sc, lw);
        if (cur_.dashCount > 0) {
            std::vector<REAL> dashes;
            for (int i = 0; i < cur_.dashCount; ++i) dashes.push_back((REAL)std::max(0.01, cur_.dash[i]));
            if (!dashes.empty()) pen.SetDashPattern(dashes.data(), (INT)dashes.size());
        }
        g_->DrawPath(&pen, &path_);
    }

    if (lay) EndLayer(bm);
    if (g_pdfStatsOn) g_pdfStatPathMs += (long long)(GetTickCount64() - statT0);
}

void Interp::ShowText(const std::string& bytes) {
    FlushStrokeBatch();
    ULONGLONG statT0 = g_pdfStatsOn ? GetTickCount64() : 0;
    if (g_pdfStatsOn) g_pdfStatText++;
    ObjP res = resStack_.empty() ? nullptr : resStack_.back();
    ObjP fonts = res ? doc_.Res(res->Get("Font")) : nullptr;
    if (!fonts) return;
    ObjP fobj = doc_.Res(fonts->Get(cur_.fontKey));
    // 字体描述（/Widths、/ToUnicode CMap、内嵌字体）按对象缓存：同一字体在一页里
    // 往往被上百个文字段引用，每次重建 CMap 要多花几百毫秒。
    FontRes fr;
    {
        auto it = fontResCache_.find((void*)fobj.get());
        if (it != fontResCache_.end()) {
            fr = it->second;
        } else {
            BuildFont(doc_, fobj, fr);
            fontResCache_[(void*)fobj.get()] = fr;
        }
    }

    std::wstring text;
    std::vector<double> adv;
    if (fr.cid) {
        if (fr.toUni.empty()) return;  // 无 ToUnicode 的 CID 字体：宁可不画，避免乱码
        for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
            uint32_t code = ((uint8_t)bytes[i] << 8) | (uint8_t)bytes[i + 1];
            auto it = fr.toUni.find(code);
            wchar_t ch = (it != fr.toUni.end() && !it->second.empty()) ? it->second[0] : 0;
            text.push_back(ch);
            adv.push_back(CharWidth(fr, code));
        }
    } else if (fr.type3) {
        for (unsigned char b : bytes) {
            text.push_back(0);
            adv.push_back(CharWidth(fr, b));
        }
    } else {
        for (unsigned char b : bytes) {
            text.push_back(MapSimpleChar(doc_, fobj, b));
            adv.push_back(CharWidth(fr, b));
        }
    }
    if (text.empty()) return;
    {
        bool cjk = false;
        for (wchar_t c : text)
            if (c >= 0x2E80) cjk = true;
        if (cjk) EmbDbg("cjk", (long)text.size(), (long)adv.size());
    }

    // /Tr 文本渲染模式：3（不可见，常见于 OCR/排版隐藏层）与 7（仅裁剪）不画字；
    // 1/5 只描边，2/6 填充+描边。以前一律当填充画，隐藏文字会整个透出来。
    const bool doFill = (cur_.renderMode == 0 || cur_.renderMode == 2 || cur_.renderMode == 4 ||
                         cur_.renderMode == 6);
    const bool doStroke = (cur_.renderMode == 1 || cur_.renderMode == 2 ||
                           cur_.renderMode == 5 || cur_.renderMode == 6);
    if (!doFill && !doStroke) return;

    FontStyle st = FontStyleRegular;
    if (fr.bold && fr.italic) st = FontStyleBoldItalic;
    else if (fr.bold) st = FontStyleBold;
    else if (fr.italic) st = FontStyleItalic;

    double size = cur_.fontSize;
    if (size <= 0.01) size = 12;

    // 字体 em 固定为 1，字号由文本矩阵承担，避免尺寸被乘两次
    std::wstring fkey = fr.family + L"|" + std::to_wstring((int)st);
    if (fr.embFam)
        fkey = L"emb" + std::to_wstring((unsigned long long)(uintptr_t)fr.embFam) + L"|" +
               std::to_wstring((int)st);
    Font* font = nullptr;
    auto fit = fontCache_.find(fkey);
    if (fit != fontCache_.end()) {
        font = fit->second;
    } else {
        if (fr.embFam) {
            // 内嵌字体：先试声明的字重/斜体，缺样式再退回常规
            font = new Font(fr.embFam, 1.0f, st, UnitPixel);
            if (font->GetLastStatus() != Ok) {
                delete font;
                font = new Font(fr.embFam, 1.0f, FontStyleRegular, UnitPixel);
            }
            if (font->GetLastStatus() != Ok) {
                delete font;
                font = nullptr;
            }
        }
        if (!font) {
            font = new Font(fr.family.c_str(), 1.0f, st, UnitPixel);
            if (font->GetLastStatus() != Ok) {
                delete font;
                font = new Font(L"Segoe UI", 1.0f, st, UnitPixel);
            }
        }
        fontCache_[fkey] = font;
    }

    StringFormat fmt;
    fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    Color c = cur_.fill;
    SolidBrush br(Color((BYTE)std::max(0.0f, std::min(255.0f, c.GetA() * cur_.fillA)), c.GetR(),
                        c.GetG(), c.GetB()));

    // GDI+ 的 DrawString 在半透明画刷下会重复合成（实测 0.5 变成 0.75），
    // 所以带透明度或需要描边的文本改用「字形转路径」，单次合成才准。
    bool translucent = cur_.fillA < 0.999f;
    bool pathMode = translucent || doStroke || !doFill;
    GraphicsPath runPath;
    // 不用 Font::GetFamily：GDI+ 的 FontFamily 副本与 Font 共享同一底层对象，
    // 副本析构会连着底层一起删，字体被缓存复用后就踩空了。
    // FontFamily 只在「字形转路径」时才需要：从字体名构造一次要加载字体面，
    // 普通填充文本每段都造一遍会白花一半以上的文字渲染时间。
    std::unique_ptr<FontFamily> famOwned;
    FontFamily* fam = fr.embFam;
    if (pathMode && !fam) {
        famOwned.reset(new FontFamily(fr.family.c_str()));
        fam = famOwned.get();
    }
    if (fam) EmbDbg("st_fam", fr.embFam ? 1 : 0, (long)fam->GetLastStatus());

    int bm = cur_.bm;
    bool lay = LayerNeeded() && BeginLayer();

    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != 0) {
            Mat glyph = Mat{(REAL)(size * cur_.hscale), 0, 0, (REAL)size, 0, (REAL)cur_.rise};
            Mat trm = Mat::Mul(glyph, Mat::Mul(cur_.tm, cur_.ctm));

            wchar_t one[2] = {text[i], 0};
            if (pathMode) {
                GraphicsPath gp;
                if (fam && fam->GetLastStatus() == Ok &&
                    gp.AddString(one, -1, fam, (INT)font->GetStyle(), 1.0f, PointF(0.0f, -0.82f),
                                 &fmt) == Ok) {
                    Matrix flip(1.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f);
                    gp.Transform(&flip);
                    Matrix mm = trm.ToG();
                    gp.Transform(&mm);
                    runPath.AddPath(&gp, false);
                }
            } else {
                Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
                g_->SetTransform(&ident);
                g_->SetClip(clip_);
                Matrix mm = trm.ToG();
                g_->SetTransform(&mm);
                g_->ScaleTransform(1.0f, -1.0f);
                g_->DrawString(one, -1, font, PointF(0.0f, -0.82f), &fmt, &br);
            }
        }

        double tx = (adv[i] / 1000.0) * size + cur_.charSpace;
        if (text[i] == L' ') tx += cur_.wordSpace;
        tx *= cur_.hscale;
        Mat shift = Mat{1, 0, 0, 1, (REAL)tx, 0};
        cur_.tm = Mat::Mul(shift, cur_.tm);
    }

    if (pathMode) {
        Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
        g_->SetTransform(&ident);
        g_->SetClip(clip_);
        g_->SetSmoothingMode(SmoothingModeAntiAlias);
        if (doFill) g_->FillPath(&br, &runPath);
        if (doStroke) {
            // 描边宽度在用户空间，路径已经是设备像素，按 CTM 的行列式缩放
            double det = std::fabs((double)cur_.ctm.a * cur_.ctm.d - (double)cur_.ctm.b * cur_.ctm.c);
            REAL sw = (REAL)std::max(0.3, cur_.lw * std::sqrt(std::max(1e-9, det)));
            Color sc2 = cur_.stroke;
            Pen sp(Color((BYTE)std::max(0.0f, std::min(255.0f, sc2.GetA() * cur_.strokeA)),
                         sc2.GetR(), sc2.GetG(), sc2.GetB()), sw);
            g_->DrawPath(&sp, &runPath);
        }
    }

    if (lay) EndLayer(bm);
    if (g_pdfStatsOn) g_pdfStatTextMs += (long long)(GetTickCount64() - statT0);
}

double OpNum(std::vector<ObjP>& a, size_t i, double def = 0) {
    if (i >= a.size() || !a[i] || a[i]->t != Obj::Num) return def;
    return a[i]->num;
}
std::string OpName(std::vector<ObjP>& a, size_t i, const char* def = "") {
    if (i >= a.size() || !a[i] || a[i]->t != Obj::Name) return def;
    return a[i]->str;
}

void Interp::Op(const std::string& o, std::vector<ObjP>& a) {
    // 除「构路径 / 描绘路径」外，任何算子执行前先刷出攒着的描边批次：
    // 变换、裁剪、文字、图像、颜色状态都可能改变后续绘制结果，顺序不能错。
    if (o != "m" && o != "l" && o != "c" && o != "v" && o != "y" && o != "h" && o != "re" &&
        o != "S" && o != "s" && o != "f" && o != "F" && o != "f*" && o != "B" && o != "b" &&
        o != "B*" && o != "b*" && o != "n" && o != "W" && o != "W*")
        FlushStrokeBatch();
    if (o == "q") {
        Saved s;
        s.st = cur_;
        s.clip = clip_->Clone();
        stack_.push_back(s);
        return;
    }
    if (o == "Q") {
        if (!stack_.empty()) {
            delete clip_;
            clip_ = stack_.back().clip;
            cur_ = stack_.back().st;
            stack_.pop_back();
        }
        return;
    }
    if (o == "cm") {
        Mat m{(REAL)OpNum(a, 0, 1), (REAL)OpNum(a, 1), (REAL)OpNum(a, 2), (REAL)OpNum(a, 3, 1),
              (REAL)OpNum(a, 4), (REAL)OpNum(a, 5)};
        cur_.ctm = Mat::Mul(m, cur_.ctm);
        return;
    }
    if (o == "w") { cur_.lw = OpNum(a, 0, 1); return; }
    if (o == "Tr") { cur_.renderMode = (int)OpNum(a, 0, 0); return; }
    if (o == "J" || o == "j" || o == "M" || o == "ri" || o == "i" || o == "d0" || o == "d1") return;
    if (o == "d") {
        cur_.dashCount = 0;
        if (!a.empty() && a[0] && a[0]->t == Obj::Arr) {
            for (auto& e : a[0]->arr) {
                if (cur_.dashCount >= 8) break;
                if (e && e->t == Obj::Num) cur_.dash[cur_.dashCount++] = e->num;
            }
        }
        if (cur_.dashCount % 2 == 1 && cur_.dashCount < 8) cur_.dash[cur_.dashCount++] = cur_.dash[0];
        return;
    }
    if (o == "gs") {
        ObjP res = resStack_.empty() ? nullptr : resStack_.back();
        ObjP egs = res ? doc_.Res(res->Get("ExtGState")) : nullptr;
        std::string nm = OpName(a, 0);
        ObjP g = egs ? doc_.Res(egs->Get(nm)) : nullptr;
        if (g) {
            if (g->Has("ca")) cur_.fillA = (float)g->N("ca", 1);
            if (g->Has("CA")) cur_.strokeA = (float)g->N("CA", 1);
            if (g->Has("LW")) cur_.lw = g->N("LW", cur_.lw);
            // /SMask：软蒙版挂在 ExtGState 上（不是 XObject 上），/None 表示清除
            {
                ObjP smo = doc_.Res(g->Get("SMask"));
                ObjP gform = smo ? doc_.Res(smo->Get("G")) : nullptr;
                if (gform && gform->t == Obj::Stream) {
                    cur_.smask = smo;
                    cur_.smaskCtm = cur_.ctm;
                } else if (smo && smo->t == Obj::Stream) {
                    cur_.smask = smo;  // 少数文档直接把表单挂在 /SMask
                    cur_.smaskCtm = cur_.ctm;
                } else if (smo) {
                    cur_.smask = nullptr;  // /None 或无法识别的形式：视为不透明
                }
            }
            // /BM：可以是单个名字，也可以是名字数组（取第一个）
            ObjP bmo = doc_.Res(g->Get("BM"));
            if (bmo && bmo->t == Obj::Arr && !bmo->arr.empty()) bmo = doc_.Res(bmo->arr[0]);
            if (bmo && bmo->t == Obj::Name) {
                static const char* kNames[] = {"Normal",      "Multiply",  "Screen",
                                               "Overlay",     "Darken",    "Lighten",
                                               "ColorDodge",  "ColorBurn", "HardLight",
                                               "SoftLight",   "Difference", "Exclusion",
                                               "Hue",         "Saturation", "Color",
                                               "Luminosity"};
                cur_.bm = 0;
                for (int i = 1; i < 16; ++i) {
                    if (bmo->str == kNames[i]) {
                        cur_.bm = i;
                        break;
                    }
                }
            }
        }
        return;
    }

    // ---- 路径 ----
    if (o == "m") {
        double x = OpNum(a, 0), y = OpNum(a, 1);
        path_.StartFigure();
        path_.AddLine((REAL)x, (REAL)y, (REAL)x, (REAL)y);
        cx_ = x;
        cy_ = y;
        hasPath_ = true;
        return;
    }
    if (o == "l") {
        double x = OpNum(a, 0), y = OpNum(a, 1);
        if (!hasPath_) {
            path_.StartFigure();
        }
        path_.AddLine((REAL)cx_, (REAL)cy_, (REAL)x, (REAL)y);
        cx_ = x;
        cy_ = y;
        hasPath_ = true;
        return;
    }
    if (o == "c") {
        double x1 = OpNum(a, 0), y1 = OpNum(a, 1), x2 = OpNum(a, 2), y2 = OpNum(a, 3),
               x = OpNum(a, 4), y = OpNum(a, 5);
        path_.AddBezier((REAL)cx_, (REAL)cy_, (REAL)x1, (REAL)y1, (REAL)x2, (REAL)y2, (REAL)x, (REAL)y);
        cx_ = x;
        cy_ = y;
        hasPath_ = true;
        return;
    }
    if (o == "v") {
        double x2 = OpNum(a, 0), y2 = OpNum(a, 1), x = OpNum(a, 2), y = OpNum(a, 3);
        path_.AddBezier((REAL)cx_, (REAL)cy_, (REAL)cx_, (REAL)cy_, (REAL)x2, (REAL)y2, (REAL)x, (REAL)y);
        cx_ = x;
        cy_ = y;
        hasPath_ = true;
        return;
    }
    if (o == "y") {
        double x1 = OpNum(a, 0), y1 = OpNum(a, 1), x = OpNum(a, 2), y = OpNum(a, 3);
        path_.AddBezier((REAL)cx_, (REAL)cy_, (REAL)x1, (REAL)y1, (REAL)x, (REAL)y, (REAL)x, (REAL)y);
        cx_ = x;
        cy_ = y;
        hasPath_ = true;
        return;
    }
    if (o == "h") {
        path_.CloseFigure();
        return;
    }
    if (o == "re") {
        double x = OpNum(a, 0), y = OpNum(a, 1), w = OpNum(a, 2), h = OpNum(a, 3);
        path_.StartFigure();
        path_.AddLine((REAL)x, (REAL)y, (REAL)(x + w), (REAL)y);
        path_.AddLine((REAL)(x + w), (REAL)y, (REAL)(x + w), (REAL)(y + h));
        path_.AddLine((REAL)(x + w), (REAL)(y + h), (REAL)x, (REAL)(y + h));
        path_.AddLine((REAL)x, (REAL)(y + h), (REAL)x, (REAL)y);
        path_.CloseFigure();
        cx_ = x;
        cy_ = y;
        hasPath_ = true;
        return;
    }

    // ---- 裁剪与绘制 ----
    if (o == "W") { pendingClip_ = true; pendingClipEO_ = false; return; }
    if (o == "W*") { pendingClip_ = true; pendingClipEO_ = true; return; }
    if (o == "n") {
        if (pendingClip_) ApplyClip();
        path_.Reset();
        hasPath_ = false;
        return;
    }
    if (o == "S") { PaintPath(false, true, false); path_.Reset(); hasPath_ = false; return; }
    if (o == "s") {
        path_.CloseFigure();
        PaintPath(false, true, false);
        path_.Reset();
        hasPath_ = false;
        return;
    }
    if (o == "f" || o == "F") { PaintPath(true, false, false); path_.Reset(); hasPath_ = false; return; }
    if (o == "f*") { PaintPath(true, false, true); path_.Reset(); hasPath_ = false; return; }
    if (o == "B") { PaintPath(true, true, false); path_.Reset(); hasPath_ = false; return; }
    if (o == "B*") { PaintPath(true, true, true); path_.Reset(); hasPath_ = false; return; }
    if (o == "b") {
        path_.CloseFigure();
        PaintPath(true, true, false);
        path_.Reset();
        hasPath_ = false;
        return;
    }
    if (o == "b*") {
        path_.CloseFigure();
        PaintPath(true, true, true);
        path_.Reset();
        hasPath_ = false;
        return;
    }

    // ---- 颜色 ----
    if (o == "g") {
        double v = OpNum(a, 0, 0);
        BYTE b = (BYTE)std::max(0.0, std::min(255.0, v * 255.0));
        cur_.fill = Color(255, b, b, b);
        cur_.fillPat.clear();
        return;
    }
    if (o == "G") {
        double v = OpNum(a, 0, 0);
        BYTE b = (BYTE)std::max(0.0, std::min(255.0, v * 255.0));
        cur_.stroke = Color(255, b, b, b);
        cur_.strokePat.clear();
        return;
    }
    if (o == "rg" || o == "RG") {
        double r = OpNum(a, 0), g = OpNum(a, 1), b = OpNum(a, 2);
        Color c(255, (BYTE)std::max(0.0, std::min(255.0, r * 255)),
                (BYTE)std::max(0.0, std::min(255.0, g * 255)),
                (BYTE)std::max(0.0, std::min(255.0, b * 255)));
        if (o == "rg") { cur_.fill = c; cur_.fillPat.clear(); }
        else { cur_.stroke = c; cur_.strokePat.clear(); }
        return;
    }
    if (o == "k" || o == "K") {
        double c = OpNum(a, 0), m = OpNum(a, 1), y = OpNum(a, 2), k = OpNum(a, 3);
        Color col = CmykColor(c, m, y, k);
        if (o == "k") { cur_.fill = col; cur_.fillPat.clear(); }
        else { cur_.stroke = col; cur_.strokePat.clear(); }
        return;
    }
    if (o == "cs" || o == "CS") {
        std::string nm = OpName(a, 0);
        if (o == "cs") {
            cur_.fillPatCS = (nm == "Pattern");
            cur_.fillPat.clear();
            cur_.fillCS = a.empty() ? nullptr : doc_.Res(a[0]);
            cur_.fillCSN = CSComps(doc_, a.empty() ? nullptr : a[0]);
        } else {
            cur_.strokePatCS = (nm == "Pattern");
            cur_.strokePat.clear();
            cur_.strokeCS = a.empty() ? nullptr : doc_.Res(a[0]);
            cur_.strokeCSN = CSComps(doc_, a.empty() ? nullptr : a[0]);
        }
        return;
    }
    if (o == "sc" || o == "scn" || o == "SC" || o == "SCN") {
        bool isStroke = (o == "SC" || o == "SCN");
        // Pattern 名字作为最后一个 operand
        if (!a.empty() && a.back() && a.back()->t == Obj::Name) {
            if ((isStroke && cur_.strokePatCS) || (!isStroke && cur_.fillPatCS)) {
                if (isStroke) cur_.strokePat = a.back()->str;
                else cur_.fillPat = a.back()->str;
                return;
            }
        }
        std::vector<double> v;
        for (size_t i = 0; i < a.size(); ++i)
            if (a[i] && a[i]->t == Obj::Num) v.push_back(a[i]->num);
        // 按当前颜色空间换算（DeviceCMYK / ICCBased / Indexed / Separation 都走这里）
        Color col = ComposeColor(doc_, isStroke ? cur_.strokeCS : cur_.fillCS, v);
        if (isStroke) { cur_.stroke = col; cur_.strokePat.clear(); }
        else { cur_.fill = col; cur_.fillPat.clear(); }
        return;
    }

    // ---- 文本 ----
    if (o == "BT") {
        cur_.tm = Mat();
        cur_.tlm = Mat();
        return;
    }
    if (o == "ET") return;
    if (o == "Tf") {
        cur_.fontKey = OpName(a, 0);
        cur_.fontSize = OpNum(a, 1, 12);
        return;
    }
    if (o == "Tc") { cur_.charSpace = OpNum(a, 0); return; }
    if (o == "Tw") { cur_.wordSpace = OpNum(a, 0); return; }
    if (o == "Tz") { cur_.hscale = OpNum(a, 0, 100) / 100.0; return; }
    if (o == "TL") { cur_.leading = OpNum(a, 0); return; }
    if (o == "Ts") { cur_.rise = OpNum(a, 0); return; }
    if (o == "Td" || o == "TD") {
        double tx = OpNum(a, 0), ty = OpNum(a, 1);
        if (o == "TD") cur_.leading = -ty;
        cur_.tlm = Mat::Mul(Mat{1, 0, 0, 1, (REAL)tx, (REAL)ty}, cur_.tlm);
        cur_.tm = cur_.tlm;
        return;
    }
    if (o == "Tm") {
        Mat m{(REAL)OpNum(a, 0, 1), (REAL)OpNum(a, 1), (REAL)OpNum(a, 2), (REAL)OpNum(a, 3, 1),
              (REAL)OpNum(a, 4), (REAL)OpNum(a, 5)};
        cur_.tlm = m;
        cur_.tm = m;
        return;
    }
    if (o == "T*") {
        cur_.tlm = Mat::Mul(Mat{1, 0, 0, 1, 0, (REAL)-cur_.leading}, cur_.tlm);
        cur_.tm = cur_.tlm;
        return;
    }
    if (o == "Tj") {
        if (!a.empty() && a[0] && a[0]->t == Obj::Str) ShowText(a[0]->str);
        return;
    }
    if (o == "'") {
        cur_.tlm = Mat::Mul(Mat{1, 0, 0, 1, 0, (REAL)-cur_.leading}, cur_.tlm);
        cur_.tm = cur_.tlm;
        if (!a.empty() && a[0] && a[0]->t == Obj::Str) ShowText(a[0]->str);
        return;
    }
    if (o == "\"") {
        cur_.wordSpace = OpNum(a, 0);
        cur_.charSpace = OpNum(a, 1);
        cur_.tlm = Mat::Mul(Mat{1, 0, 0, 1, 0, (REAL)-cur_.leading}, cur_.tlm);
        cur_.tm = cur_.tlm;
        if (a.size() >= 3 && a[2] && a[2]->t == Obj::Str) ShowText(a[2]->str);
        return;
    }
    if (o == "TJ") {
        if (a.empty() || !a[0] || a[0]->t != Obj::Arr) return;
        for (auto& e : a[0]->arr) {
            if (!e) continue;
            if (e->t == Obj::Str) {
                ShowText(e->str);
            } else if (e->t == Obj::Num) {
                double tx = -e->num / 1000.0 * cur_.fontSize * cur_.hscale;
                cur_.tm = Mat::Mul(Mat{1, 0, 0, 1, (REAL)tx, 0}, cur_.tm);
            }
        }
        return;
    }

    if (o == "Do") { DoXObject(OpName(a, 0)); return; }
    if (o == "sh") {
        ObjP res = resStack_.empty() ? nullptr : resStack_.back();
        ObjP shs = res ? doc_.Res(res->Get("Shading")) : nullptr;
        std::string nm = OpName(a, 0);
        ObjP sh = shs ? doc_.Res(shs->Get(nm)) : nullptr;
        if (sh) FillShading(sh);
        return;
    }
    if (o == "BI") return;
}

// ---------------- 图像 XObject ----------------

// 图像颜色空间：分量数 + 内嵌 ICC 描述文件字节
template <typename DocT>
static void ImageCSInfo(DocT& doc, ObjP cs, int& ncomp, std::vector<uint8_t>& icc) {
    ncomp = 3;
    icc.clear();
    ObjP c = doc.Res(cs);
    if (!c) return;
    if (c->t == Obj::Name) {
        if (c->str == "DeviceCMYK" || c->str == "CMYK") ncomp = 4;
        else if (c->str == "DeviceGray" || c->str == "G") ncomp = 1;
        else if (c->str == "DeviceRGB" || c->str == "RGB") ncomp = 3;
        return;
    }
    if (c->t == Obj::Arr && !c->arr.empty()) {
        ObjP head = doc.Res(c->arr[0]);
        std::string hn = (head && head->t == Obj::Name) ? head->str : "";
        if (hn == "ICCBased" && c->arr.size() > 1) {
            ObjP st = doc.Res(c->arr[1]);
            if (st) {
                ncomp = (int)st->N("N", 3);
                icc = doc.Decode(st);
            }
            return;
        }
        if (hn == "Indexed") {
            ncomp = 1;
            return;
        }
        ImageCSInfo(doc, c->arr[0], ncomp, icc);
    }
}

// CMYK 像素 → 预乘 BGRA。有内嵌 ICC 就走 lcms2（和 Acrobat 一致），否则简单公式兜底
static void CmykToBgra(const uint8_t* cmyk, int w, int h, const std::vector<uint8_t>& icc,
                       std::vector<uint8_t>& bgra) {
    bgra.assign((size_t)w * h * 4, 255);
    if (icc.size() > 128) {
        cmsHPROFILE src = cmsOpenProfileFromMem(icc.data(), (cmsUInt32Number)icc.size());
        cmsHPROFILE dst = cmsCreate_sRGBProfile();
        if (src && dst) {
            cmsHTRANSFORM tr =
                cmsCreateTransform(src, TYPE_CMYK_8, dst, TYPE_BGR_8, INTENT_PERCEPTUAL, 0);
            if (tr) {
                std::vector<uint8_t> tmp((size_t)w * h * 3);
                cmsDoTransform(tr, cmyk, tmp.data(), (cmsUInt32Number)((size_t)w * h));
                for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
                    bgra[i * 4 + 0] = tmp[i * 3 + 0];
                    bgra[i * 4 + 1] = tmp[i * 3 + 1];
                    bgra[i * 4 + 2] = tmp[i * 3 + 2];
                }
                cmsDeleteTransform(tr);
                cmsCloseProfile(dst);
                cmsCloseProfile(src);
                return;
            }
        }
        if (dst) cmsCloseProfile(dst);
        if (src) cmsCloseProfile(src);
    }
    for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
        unsigned char rgb[3];
        CmykProfileToRgb8(cmyk[i * 4 + 0] / 255.0, cmyk[i * 4 + 1] / 255.0,
                          cmyk[i * 4 + 2] / 255.0, cmyk[i * 4 + 3] / 255.0, rgb);
        bgra[i * 4 + 0] = rgb[2];
        bgra[i * 4 + 1] = rgb[1];
        bgra[i * 4 + 2] = rgb[0];
    }
}

Bitmap* Interp::ImageBits(ObjP x) {
    if (!x) return nullptr;
    auto it = imageCache_.find((void*)x.get());
    if (it != imageCache_.end()) return it->second;
    ULONGLONG statT0 = GetTickCount64();

    int w = (int)x->N("Width", 0), h = (int)x->N("Height", 0);
    if (w <= 0 || h <= 0 || w > 20000 || h > 20000) {
        imageCache_[(void*)x.get()] = nullptr;
        return nullptr;
    }

    // Doc 级像素缓存：同一张图在缩放、翻页、多页共用时只解一次。
    // 命中时只剩一次 memcpy，省掉 WIC 解码 + CMYK→RGB 的 ICC 换算（大图可达数百毫秒）。
    if (auto pix = doc_.GetPix(x.get())) {
        if (Bitmap* bmp = PixelsToBitmap(*pix)) {
            imageCache_[(void*)x.get()] = bmp;
            if (g_pdfStatsOn) g_pdfStatImgHit++;
            return bmp;
        }
    }

    std::string filter = x->S("Filter");
    ObjP fArr = doc_.Res(x->Get("Filter"));
    bool isDct = (filter == "DCTDecode" || filter == "DCT");
    if (fArr && fArr->t == Obj::Arr) {
        for (auto& f : fArr->arr) {
            if (f && f->t == Obj::Name && (f->str == "DCTDecode" || f->str == "DCT")) isDct = true;
        }
    }

    Bitmap* outBmp = nullptr;

    if (isDct) {
        wchar_t tmpDir[MAX_PATH] = L"";
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring fn = std::wstring(tmpDir) + L"viewer_pdfimg_" +
                          std::to_wstring((unsigned long long)GetTickCount64()) + L".jpg";
        FILE* f = _wfopen(fn.c_str(), L"wb");
        if (f) {
            fwrite(x->data.data(), 1, x->data.size(), f);
            fclose(f);
            DIB32 d;
            bool got = false;
            // 四分量 JPEG（Adobe CMYK）：WIC 只会给出 Cmyk32 原生样本，得自己按 ICC 转 RGB，
            // 否则直接丢给 WIC 转 BGRA 会把颜色算反（背景发白、亮部发黑）
            int ncomp = 3;
            std::vector<uint8_t> icc;
            ImageCSInfo(doc_, x->Get("ColorSpace"), ncomp, icc);
            if (ncomp == 4) {
                std::vector<uint8_t> cmyk;
                int cw = 0, ch = 0;
                if (DecodeWicCmykFile(fn, cmyk, cw, ch) && cw == w && ch == h) {
                    // Adobe APP14 标记：CMYK 样本按反相存储
                    bool adobe = false;
                    for (size_t i = 0; i + 5 < x->data.size() && i < 4096; ++i) {
                        if (x->data[i] == 'A' && x->data[i + 1] == 'd' && x->data[i + 2] == 'o' &&
                            x->data[i + 3] == 'b' && x->data[i + 4] == 'e') {
                            adobe = true;
                            break;
                        }
                    }
                    if (adobe)
                        for (size_t i = 0, n = cmyk.size(); i < n; ++i) cmyk[i] = (uint8_t)(255 - cmyk[i]);
                    std::vector<uint8_t> bgra;
                    CmykToBgra(cmyk.data(), cw, ch, icc, bgra);
                    outBmp = new Bitmap(cw, ch, PixelFormat32bppPARGB);
                    if (outBmp->GetLastStatus() == Ok) {
                        Rect lr(0, 0, cw, ch);
                        BitmapData bd;
                        if (outBmp->LockBits(&lr, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) ==
                            Ok) {
                            for (int y = 0; y < ch; ++y)
                                memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride,
                                       bgra.data() + (size_t)y * cw * 4, (size_t)cw * 4);
                            outBmp->UnlockBits(&bd);
                            got = true;
                        }
                    }
                    if (!got) {
                        delete outBmp;
                        outBmp = nullptr;
                    }
                }
            }
            if (!got && DecodeWicFile(fn, d, 0)) {
                outBmp = new Bitmap(d.w, d.h, PixelFormat32bppPARGB);
                if (outBmp->GetLastStatus() == Ok) {
                    Rect lr(0, 0, d.w, d.h);
                    BitmapData bd;
                    if (outBmp->LockBits(&lr, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) == Ok) {
                        for (int y = 0; y < d.h; ++y)
                            memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride,
                                   d.bits.data() + (size_t)y * d.stride, (size_t)d.w * 4);
                        outBmp->UnlockBits(&bd);
                    }
                } else {
                    delete outBmp;
                    outBmp = nullptr;
                }
            }
            DeleteFileW(fn.c_str());
        }
    } else {
        std::vector<uint8_t> raw = doc_.Decode(x);
        int bpc = (int)x->N("BitsPerComponent", 8);

        // 颜色空间
        int ncomp = 3;
        std::vector<uint8_t> palette;
        ObjP cs = doc_.Res(x->Get("ColorSpace"));
        auto csComps = [&](ObjP c, auto&& self) -> void {
            if (!c) return;
            if (c->t == Obj::Name) {
                if (c->str == "DeviceRGB" || c->str == "RGB") ncomp = 3;
                else if (c->str == "DeviceGray" || c->str == "G") ncomp = 1;
                else if (c->str == "DeviceCMYK" || c->str == "CMYK") ncomp = 4;
                return;
            }
            if (c->t == Obj::Arr && !c->arr.empty()) {
                ObjP head = doc_.Res(c->arr[0]);
                std::string hn = (head && head->t == Obj::Name) ? head->str : "";
                if (hn == "ICCBased" && c->arr.size() > 1) {
                    ObjP st = doc_.Res(c->arr[1]);
                    if (st) {
                        ncomp = (int)st->N("N", 3);
                        if (ncomp < 1 || ncomp > 4) ncomp = 3;
                    }
                    return;
                }
                if (hn == "Indexed" && c->arr.size() >= 4) {
                    ncomp = 1;
                    ObjP base = doc_.Res(c->arr[1]);
                    int baseN = 3;
                    if (base && base->t == Obj::Name && base->str == "DeviceGray") baseN = 1;
                    ObjP look = doc_.Res(c->arr[3]);
                    if (look && look->t == Obj::Str) {
                        palette.assign(look->str.begin(), look->str.end());
                    } else if (look && look->t == Obj::Stream) {
                        palette = doc_.Decode(look);
                    }
                    baseN_ = baseN;
                    return;
                }
                if (hn == "CalRGB" || hn == "Lab") {
                    ncomp = 3;
                    return;
                }
                if (hn == "CalGray") {
                    ncomp = 1;
                    return;
                }
                self(doc_.Res(c->arr[0]), self);
            }
        };
        baseN_ = 3;
        csComps(cs, csComps);

        // 四分量原始像素同样走 ICC 换算，避免偏色
        std::vector<uint8_t> cmykRgb;
        if (ncomp == 4 && bpc == 8 && raw.size() >= (size_t)w * h * 4) {
            int n2 = 4;
            std::vector<uint8_t> icc2;
            ImageCSInfo(doc_, cs, n2, icc2);
            if (n2 == 4) CmykToBgra(raw.data(), w, h, icc2, cmykRgb);
        }

        // Decode 数组（可反相）
        bool invert = false;
        ObjP dec = doc_.Res(x->Get("Decode"));
        if (dec && dec->t == Obj::Arr && dec->arr.size() >= 2) {
            ObjP d0 = doc_.Res(dec->arr[0]);
            if (d0 && d0->t == Obj::Num && d0->num > 0.5) invert = true;
        }

        size_t rowBytes = ((size_t)w * ncomp * bpc + 7) / 8;
        if (raw.size() < rowBytes * h) {
            imageCache_[(void*)x.get()] = nullptr;
            return nullptr;
        }

        outBmp = new Bitmap(w, h, PixelFormat32bppPARGB);
        if (outBmp->GetLastStatus() != Ok) {
            delete outBmp;
            imageCache_[(void*)x.get()] = nullptr;
            return nullptr;
        }
        Rect lr(0, 0, w, h);
        BitmapData bd;
        if (outBmp->LockBits(&lr, ImageLockModeWrite, PixelFormat32bppPARGB, &bd) == Ok) {
            for (int y = 0; y < h; ++y) {
                const uint8_t* src = raw.data() + (size_t)y * rowBytes;
                BYTE* dst = (BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
                for (int xx = 0; xx < w; ++xx) {
                    int R = 0, G = 0, B = 0;
                    if (bpc == 8) {
                        if (ncomp == 1) {
                            if (!palette.empty()) {
                                int idx = src[xx];
                                if (baseN_ == 1) {
                                    if ((size_t)idx < palette.size()) R = G = B = palette[idx];
                                } else if ((size_t)(idx * 3 + 2) < palette.size()) {
                                    R = palette[idx * 3 + 0];
                                    G = palette[idx * 3 + 1];
                                    B = palette[idx * 3 + 2];
                                }
                            } else {
                                int v = src[xx];
                                R = G = B = invert ? 255 - v : v;
                            }
                        } else if (ncomp == 3) {
                            R = src[xx * 3 + 0];
                            G = src[xx * 3 + 1];
                            B = src[xx * 3 + 2];
                        } else if (ncomp == 4) {
                            if (!cmykRgb.empty()) {
                                const uint8_t* p = cmykRgb.data() + ((size_t)y * w + xx) * 4;
                                B = p[0];
                                G = p[1];
                                R = p[2];
                            } else {
                                int C = src[xx * 4 + 0], M = src[xx * 4 + 1], Y = src[xx * 4 + 2],
                                    K = src[xx * 4 + 3];
                                R = 255 - std::min(255, C + K);
                                G = 255 - std::min(255, M + K);
                                B = 255 - std::min(255, Y + K);
                            }
                        }
                    } else if (bpc == 1) {
                        int bit = (src[xx >> 3] >> (7 - (xx & 7))) & 1;
                        int v = invert ? (1 - bit) * 255 : bit * 255;
                        R = G = B = v;
                    } else if (bpc == 16) {
                        int v = src[xx * ncomp * 2];
                        R = G = B = v;
                    }
                    BYTE* q = dst + (size_t)xx * 4;
                    q[0] = (BYTE)B;
                    q[1] = (BYTE)G;
                    q[2] = (BYTE)R;
                    q[3] = 255;
                }
            }
            outBmp->UnlockBits(&bd);
        }
    }

    // 软蒙版（/SMask）：SDK 里没有现成的逐像素 alpha 合成，先烘进位图再缓存
    ObjP sm = doc_.Res(x->Get("SMask"));
    if (sm && sm.get() != x.get()) {
        bool imgMask = (sm->t == Obj::Stream) && sm->N("Width", 0) > 0 && sm->N("Height", 0) > 0;
        if (imgMask) {
            // 灰度图像蒙版：直接当 alpha 用（结果在 imageCache_ 里，不能释放）
            Bitmap* mask = ImageBits(sm);
            if (mask) MultiplyAlpha(outBmp, mask, false);
        } else {
            Bitmap* mask = SoftMaskBits(sm, outBmp->GetWidth(), outBmp->GetHeight());
            if (mask) {
                MultiplyAlpha(outBmp, mask, sm->S("S") == "Alpha");
                delete mask;
            }
        }
    }

    // 解码结果放进 Doc 级像素缓存（软蒙版已烘进 alpha，结果确定可复用）
    if (outBmp) doc_.PutPix(x.get(), GrabPixels(outBmp));

    imageCache_[(void*)x.get()] = outBmp;
    if (outBmp && g_pdfStatsOn) {
        g_pdfStatImg++;
        g_pdfStatImgPx += (long long)w * h;
        g_pdfStatImgMs += (long long)(GetTickCount64() - statT0);
    }
    return outBmp;
}

// 把一个表单流渲染到独立位图；base 负责「表单用户空间 → 位图像素」
Bitmap* Interp::RenderStream(ObjP streamObj, ObjP res, const Mat& base, int w, int h,
                             bool opaque) {
    if (!streamObj || w <= 0 || h <= 0) return nullptr;
    if ((long long)w * h > 12000000) return nullptr;
    Bitmap* out = new Bitmap(w, h, PixelFormat32bppPARGB);
    if (!out || out->GetLastStatus() != Ok) {
        delete out;
        return nullptr;
    }
    {
        Graphics g(out);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.SetCompositingQuality(CompositingQualityDefault);  // PDF 在设备空间混色，不能走线性光
        g.Clear(opaque ? Color(255, 255, 255, 255) : Color(0, 0, 0, 0));
        std::vector<uint8_t> d = doc_.Decode(streamObj);
        if (!d.empty()) {
            Interp sub(doc_, g, w, h, out);
            sub.SetBase(base);
            sub.Run(d, res, 1);
        }
    }
    return out;
}

Bitmap* Interp::SoftMaskBits(ObjP smask, int w, int h) {
    if (!smask || w <= 0 || h <= 0) return nullptr;
    ObjP g = doc_.Res(smask->Get("G"));
    if (!g && smask->t == Obj::Stream) g = smask;  // 少数文档直接把表单挂在 /SMask 上
    if (!g || g->t != Obj::Stream) return nullptr;

    double bb[4] = {0, 0, (double)w, (double)h};
    ObjP bbo = doc_.Res(g->Get("BBox"));
    if (bbo && bbo->t == Obj::Arr && bbo->arr.size() == 4) {
        for (int i = 0; i < 4; ++i) {
            ObjP e = doc_.Res(bbo->arr[i]);
            if (e && e->t == Obj::Num) bb[i] = e->num;
        }
    }
    double bw = bb[2] - bb[0], bh = bb[3] - bb[1];
    if (bw <= 1e-6 || bh <= 1e-6) return nullptr;

    Mat base;
    base.a = (REAL)(w / bw);
    base.d = (REAL)(-h / bh);
    base.e = (REAL)(-bb[0] * w / bw);
    base.f = (REAL)(bb[3] * h / bh);

    ObjP sub = doc_.Res(g->Get("Resources"));
    Bitmap* bmp = RenderStream(g, sub, base, w, h, true);  // 蒙版底为黑
    return bmp;
}

void Interp::MultiplyAlpha(Bitmap* layer, Bitmap* mask, bool useAlpha) {
    if (!layer || !mask) return;
    int w = (int)std::min(layer->GetWidth(), mask->GetWidth());
    int h = (int)std::min(layer->GetHeight(), mask->GetHeight());
    if (w <= 0 || h <= 0) return;

    Rect lr(0, 0, w, h);
    BitmapData ld, md;
    if (layer->LockBits(&lr, ImageLockModeRead | ImageLockModeWrite, PixelFormat32bppPARGB, &ld) !=
        Ok)
        return;
    if (mask->LockBits(&lr, ImageLockModeRead, PixelFormat32bppPARGB, &md) != Ok) {
        layer->UnlockBits(&ld);
        return;
    }

    for (int y = 0; y < h; ++y) {
        BYTE* lp = (BYTE*)ld.Scan0 + (size_t)y * ld.Stride;
        const BYTE* mp = (const BYTE*)md.Scan0 + (size_t)y * md.Stride;
        for (int x = 0; x < w; ++x) {
            BYTE* q = lp + (size_t)x * 4;
            const BYTE* m = mp + (size_t)x * 4;
            int mv;
            if (useAlpha) {
                mv = m[3];
            } else {
                // 蒙版是黑底上的灰度图：预乘后 rgb 已是「黑+灰度」，亮度即可
                mv = (30 * m[2] + 59 * m[1] + 11 * m[0]) / 100;
            }
            if (mv >= 255) continue;
            q[0] = (BYTE)(q[0] * mv / 255);
            q[1] = (BYTE)(q[1] * mv / 255);
            q[2] = (BYTE)(q[2] * mv / 255);
            q[3] = (BYTE)(q[3] * mv / 255);
        }
    }
    mask->UnlockBits(&md);
    layer->UnlockBits(&ld);
}

// ExtGState 里的 /SMask：蒙版是「设置蒙版时的用户空间」里的一个表单，
// 要用当时的 CTM 贴到整页设备像素上，不能按图像蒙版的 BBox 拉伸（那是图像专用口径）。
Bitmap* Interp::GsMaskBits() {
    if (!cur_.smask || devW_ <= 0 || devH_ <= 0) return nullptr;
    ObjP g = doc_.Res(cur_.smask->Get("G"));
    if (!g && cur_.smask->t == Obj::Stream) g = cur_.smask;
    if (!g || g->t != Obj::Stream) return nullptr;
    if (maskBits_ && maskObj_.get() == g.get() && maskCtm_.e == cur_.smaskCtm.e &&
        maskCtm_.f == cur_.smaskCtm.f && maskCtm_.a == cur_.smaskCtm.a &&
        maskCtm_.d == cur_.smaskCtm.d)
        return maskBits_;

    delete maskBits_;
    maskBits_ = nullptr;
    maskObj_ = g;
    maskCtm_ = cur_.smaskCtm;
    maskUseAlpha_ = (cur_.smask->S("S") == "Alpha");
    ObjP sub = doc_.Res(g->Get("Resources"));
    // /Alpha 蒙版看 alpha 通道，其余（/Luminosity，默认）看亮度：前者背景要透明
    maskBits_ = RenderStream(g, sub, cur_.smaskCtm, devW_, devH_, !maskUseAlpha_);
    if (maskBits_ && GetEnvironmentVariableW(L"PDF_MASK_DUMP", nullptr, 0) > 0) {
        BitmapData dd;
        Rect full(0, 0, devW_, devH_);
        if (maskBits_->LockBits(&full, ImageLockModeRead, PixelFormat32bppPARGB, &dd) == Ok) {
            wchar_t path[MAX_PATH];
            GetTempPathW(MAX_PATH, path);
            std::wstring fn = std::wstring(path) + L"pdf_mask_dump.raw";
            FILE* f = _wfopen(fn.c_str(), L"wb");
            if (f) {
                for (int y = 0; y < devH_; ++y)
                    fwrite((BYTE*)dd.Scan0 + (size_t)y * dd.Stride, 1, (size_t)devW_ * 4, f);
                fclose(f);
            }
            maskBits_->UnlockBits(&dd);
        }
    }
    return maskBits_;
}

BYTE Interp::GsMaskAt(int x, int y) {
    if (!cur_.smask) return 255;
    Bitmap* m = GsMaskBits();
    if (!m) return 255;
    if (x < 0 || y < 0 || x >= (int)m->GetWidth() || y >= (int)m->GetHeight()) return 0;
    BitmapData md;
    Rect one(x, y, 1, 1);
    if (m->LockBits(&one, ImageLockModeRead, PixelFormat32bppPARGB, &md) != Ok) return 255;
    const BYTE* p = (const BYTE*)md.Scan0;
    int mv = maskUseAlpha_ ? p[3] : (30 * p[2] + 59 * p[1] + 11 * p[0]) / 100;
    m->UnlockBits(&md);
    return (BYTE)mv;
}

void Interp::ApplyMaskToLayer() {
    Bitmap* m = GsMaskBits();
    if (!m || !layer_) return;
    Rect bb;
    if (clip_->GetBounds(&bb, mainG_) != Ok) return;
    bb.Intersect(Rect(0, 0, devW_, devH_));
    if (bb.Width <= 0 || bb.Height <= 0) return;

    Rect lr(0, 0, devW_, devH_);
    BitmapData ld, md;
    if (layer_->LockBits(&lr, ImageLockModeRead | ImageLockModeWrite, PixelFormat32bppPARGB, &ld) !=
        Ok)
        return;
    if (m->LockBits(&lr, ImageLockModeRead, PixelFormat32bppPARGB, &md) != Ok) {
        layer_->UnlockBits(&ld);
        return;
    }
    int x0 = (int)bb.X, y0 = (int)bb.Y;
    int x1 = std::min(devW_, (int)(bb.X + bb.Width));
    int y1 = std::min(devH_, (int)(bb.Y + bb.Height));
    for (int y = y0; y < y1; ++y) {
        BYTE* lp = (BYTE*)ld.Scan0 + (size_t)y * ld.Stride;
        const BYTE* mp = (const BYTE*)md.Scan0 + (size_t)y * md.Stride;
        for (int x = x0; x < x1; ++x) {
            const BYTE* s = mp + (size_t)x * 4;
            int mv = maskUseAlpha_ ? s[3] : (30 * s[2] + 59 * s[1] + 11 * s[0]) / 100;
            if (mv >= 255) continue;
            BYTE* q = lp + (size_t)x * 4;
            q[0] = (BYTE)(q[0] * mv / 255);
            q[1] = (BYTE)(q[1] * mv / 255);
            q[2] = (BYTE)(q[2] * mv / 255);
            q[3] = (BYTE)(q[3] * mv / 255);
        }
    }
    m->UnlockBits(&md);
    layer_->UnlockBits(&ld);
}

void Interp::DrawImageBmp(Bitmap* bmp, const PointF* pts, float alpha) {    if (!bmp) return;
    if (alpha >= 0.999f) {
        g_->DrawImage(bmp, pts, 3);
        return;
    }
    ImageAttributes ia;
    ColorMatrix cm = {{1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, alpha, 0, 0, 0, 0, 0, 1}};
    ia.SetColorMatrix(&cm, ColorMatrixFlagsDefault, ColorAdjustTypeBitmap);
    g_->DrawImage(bmp, pts, 3, 0, 0, (REAL)bmp->GetWidth(), (REAL)bmp->GetHeight(), UnitPixel, &ia);
}

void Interp::DoImage(ObjP x, const Mat& ctm) {
    FlushStrokeBatch();
    Bitmap* bmp = ImageBits(x);
    if (!bmp) return;

    double ulx, uly, urx, ury, llx, lly;
    ctm.Apply(0, 1, ulx, uly);
    ctm.Apply(1, 1, urx, ury);
    ctm.Apply(0, 0, llx, lly);

    Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
    g_->SetTransform(&ident);
    g_->SetClip(clip_);
    g_->SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g_->SetPixelOffsetMode(PixelOffsetModeHighQuality);
    PointF pts[3] = {PointF((REAL)ulx, (REAL)uly), PointF((REAL)urx, (REAL)ury),
                     PointF((REAL)llx, (REAL)lly)};

    int bm = cur_.bm;
    bool lay = LayerNeeded() && BeginLayer();
    if (lay) {
        g_->SetTransform(&ident);
        g_->SetClip(clip_);
        g_->SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g_->SetPixelOffsetMode(PixelOffsetModeHighQuality);
    }
    DrawImageBmp(bmp, pts, cur_.fillA);
    if (lay) EndLayer(bm);
}

void Interp::DoXObject(const std::string& name) {
    ObjP res = resStack_.empty() ? nullptr : resStack_.back();
    ObjP xobjs = res ? doc_.Res(res->Get("XObject")) : nullptr;
    if (!xobjs) return;
    ObjP x = doc_.Res(xobjs->Get(name));
    if (!x) return;

    if (x->S("Subtype") == "Image") {
        DoImage(x, cur_.ctm);
        return;
    }
    if (x->S("Subtype") == "Form") {
        std::vector<uint8_t> d = doc_.Decode(x);
        if (d.empty()) return;
        ObjP mtx = doc_.Res(x->Get("Matrix"));
        Mat m = cur_.ctm;
        if (mtx && mtx->t == Obj::Arr && mtx->arr.size() == 6) {
            Mat fm;
            for (int i = 0; i < 6; ++i) {
                ObjP v = doc_.Res(mtx->arr[i]);
                double dv = (v && v->t == Obj::Num) ? v->num : (i == 0 || i == 3 ? 1 : 0);
                if (i == 0) fm.a = (REAL)dv;
                else if (i == 1) fm.b = (REAL)dv;
                else if (i == 2) fm.c = (REAL)dv;
                else if (i == 3) fm.d = (REAL)dv;
                else if (i == 4) fm.e = (REAL)dv;
                else fm.f = (REAL)dv;
            }
            m = Mat::Mul(fm, cur_.ctm);
        }
        ObjP subRes = doc_.Res(x->Get("Resources"));

        // 带软蒙版的表单（阴影 / 羽化）：先画到离屏层，再按蒙版乘 alpha 贴回
        ObjP sm = doc_.Res(x->Get("SMask"));
        if (sm) {
            double bb[4] = {0, 0, 0, 0};
            ObjP bbo = doc_.Res(x->Get("BBox"));
            bool hasBb = bbo && bbo->t == Obj::Arr && bbo->arr.size() == 4;
            if (hasBb) {
                for (int i = 0; i < 4; ++i) {
                    ObjP e = doc_.Res(bbo->arr[i]);
                    if (e && e->t == Obj::Num) bb[i] = e->num;
                }
            }
            if (hasBb) {
                double xs[4], ys[4];
                m.Apply(bb[0], bb[1], xs[0], ys[0]);
                m.Apply(bb[2], bb[1], xs[1], ys[1]);
                m.Apply(bb[0], bb[3], xs[2], ys[2]);
                m.Apply(bb[2], bb[3], xs[3], ys[3]);
                double x0 = xs[0], x1 = xs[0], y0 = ys[0], y1 = ys[0];
                for (int i = 1; i < 4; ++i) {
                    x0 = std::min(x0, xs[i]);
                    x1 = std::max(x1, xs[i]);
                    y0 = std::min(y0, ys[i]);
                    y1 = std::max(y1, ys[i]);
                }
                x0 = std::max(0.0, std::floor(x0));
                y0 = std::max(0.0, std::floor(y0));
                x1 = std::min((double)devW_, std::ceil(x1));
                y1 = std::min((double)devH_, std::ceil(y1));
                int W = (int)(x1 - x0), H = (int)(y1 - y0);
                if (W > 0 && H > 0 && (long long)W * H <= 8000000) {
                    Mat off;
                    off.e = (REAL)-x0;
                    off.f = (REAL)-y0;
                    Mat lBase = Mat::Mul(m, off);
                    Bitmap* layer = RenderStream(x, subRes ? subRes : res, lBase, W, H, false);
                    if (layer) {
                        Bitmap* mask = SoftMaskBits(sm, W, H);
                        if (mask) {
                            MultiplyAlpha(layer, mask, sm->S("S") == "Alpha");
                            delete mask;
                        }
                        Matrix ident(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
                        g_->SetTransform(&ident);
                        g_->SetClip(clip_);
                        g_->DrawImage(layer, (REAL)x0, (REAL)y0, (REAL)W, (REAL)H);
                        delete layer;
                    }
                    return;
                }
            }
        }

        GState saved = cur_;
        Region* savedClip = clip_->Clone();
        int bm = cur_.bm;
        bool lay = LayerNeeded() && BeginLayer();
        cur_.ctm = m;
        Run(d, subRes ? subRes : res, 0);
        cur_ = saved;
        delete clip_;
        clip_ = savedClip;
        if (lay) EndLayer(bm);
    }
}

// ---------------- 主循环 ----------------

void Interp::Run(const std::vector<uint8_t>& data, ObjP res, int depth) {
    if (depth > 8 || data.empty()) return;
    FlushStrokeBatch();  // 外层流攒的描边先按原顺序画掉，再进入这一层
    resStack_.push_back(res);

    ULONGLONG runT0 = g_pdfStatsOn ? GetTickCount64() : 0;
    Lexer l(data.data(), data.size());
    std::vector<ObjP> ops;
    while (true) {
        l.SkipWs();
        if (l.Eof()) break;
        char c = (char)data[l.Pos()];
        unsigned char uc = (unsigned char)c;
        if (isalpha(uc) || c == '*' || c == '\'' || c == '"') {
            std::string w;
            size_t before = l.Pos();
            if (!l.PeekWord(w)) {
                l.Seek(before + 1);
                continue;
            }
            if (w == "BI") {
                // 内联图像：先解析字典，再跳过二进制体
                ObjP dict = std::make_shared<Obj>();
                dict->t = Obj::Dict;
                while (true) {
                    l.SkipWs();
                    if (l.Eof()) break;
                    ObjP k = l.Value();
                    if (!k || k->t != Obj::Name) break;
                    if (k->str == "ID") {
                        size_t p = l.Pos() + 1;
                        // 找结束的 EI
                        size_t end = data.size();
                        for (size_t q = p; q + 1 < data.size(); ++q) {
                            if (data[q] == 'E' && data[q + 1] == 'I' &&
                                (q == 0 || IsSpaceCh((char)data[q - 1]))) {
                                if (q + 2 >= data.size() || IsSpaceCh((char)data[q + 2])) {
                                    end = q;
                                    break;
                                }
                            }
                        }
                        dict->dict.push_back({"__inline", nullptr});
                        dict->t = Obj::Stream;
                        dict->dict.push_back({"Length", nullptr});
                        size_t ds = std::min(p, data.size());
                        dict->data.assign(data.begin() + ds, data.begin() + end);
                        DoImage(dict, cur_.ctm);
                        l.Seek(std::min(data.size(), end + 2));
                        ops.clear();
                        break;
                    }
                    ObjP v = l.Value();
                    if (v) dict->dict.push_back({k->str, v});
                }
                continue;
            }
            {
                ULONGLONG opT0 = g_pdfStatsOn ? GetTickCount64() : 0;
                Op(w, ops);
                if (g_pdfStatsOn) g_pdfStatOpMs += (long long)(GetTickCount64() - opT0);
            }
            ops.clear();
        } else {
            size_t before = l.Pos();
            ObjP v = l.Value();
            if (!v) {
                l.Seek(before + 1);
                continue;
            }
            ops.push_back(v);
        }
    }
    FlushStrokeBatch();  // 本层内容结束，攒下的描边立即画出（层级/裁剪即将恢复）
    resStack_.pop_back();
    if (g_pdfStatsOn) g_pdfStatRunMs += (long long)(GetTickCount64() - runT0);
}

// ---------------- 页面定位 ----------------

struct PageRef {
    ObjP page;
    ObjP res;
    double mb[4];
    double cb[4];
    bool hasCrop;
    double userUnit;
    int rotate;
};

void CollectPages(Doc& doc, ObjP node, ObjP res, double* mb, double* cb, bool hasCrop,
                  double userUnit, int rotate, std::vector<PageRef>& out, int depth = 0,
                  std::unordered_set<const Obj*>* seen = nullptr) {
    if (!node || depth > 24 || out.size() > 5000) return;

    ObjP r = doc.Res(node->Get("Resources"));
    if (r) res = r;

    double box[4] = {0, 0, 612, 792};
    for (int i = 0; i < 4; ++i) box[i] = mb[i];
    ObjP mbObj = doc.Res(node->Get("MediaBox"));
    if (mbObj && mbObj->t == Obj::Arr && mbObj->arr.size() == 4) {
        for (int i = 0; i < 4; ++i) {
            ObjP e = doc.Res(mbObj->arr[i]);
            if (e && e->t == Obj::Num) box[i] = e->num;
        }
    }

    double crop[4] = {box[0], box[1], box[2], box[3]};
    bool cropOn = hasCrop;
    for (int i = 0; i < 4; ++i) crop[i] = cb[i];
    ObjP cbObj = doc.Res(node->Get("CropBox"));
    if (cbObj && cbObj->t == Obj::Arr && cbObj->arr.size() == 4) {
        for (int i = 0; i < 4; ++i) {
            ObjP e = doc.Res(cbObj->arr[i]);
            if (e && e->t == Obj::Num) crop[i] = e->num;
        }
        cropOn = true;
    }

    ObjP uu = doc.Res(node->Get("UserUnit"));
    if (uu && uu->t == Obj::Num && uu->num > 0) userUnit = uu->num;

    ObjP rot = doc.Res(node->Get("Rotate"));
    if (rot && rot->t == Obj::Num) rotate = ((int)rot->num % 360 + 360) % 360;

    if (node->S("Type") == "Page") {
        if (seen && !seen->insert(node.get()).second) return;  // 页树里重复引用同一页时只算一次
        PageRef pr;
        pr.page = node;
        pr.res = res;
        for (int i = 0; i < 4; ++i) pr.mb[i] = box[i];
        for (int i = 0; i < 4; ++i) pr.cb[i] = crop[i];
        pr.hasCrop = cropOn;
        pr.userUnit = userUnit;
        pr.rotate = rotate;
        out.push_back(pr);
        return;
    }

    ObjP kids = doc.Res(node->Get("Kids"));
    if (kids && kids->t == Obj::Arr) {
        for (auto& k : kids->arr) {
            ObjP kid = doc.Res(k);
            CollectPages(doc, kid, res, box, crop, cropOn, userUnit, rotate, out, depth + 1, seen);
        }
    } else if (node->Has("Contents") || node->S("Type") == "Page") {
        if (seen && !seen->insert(node.get()).second) return;
        PageRef pr;
        pr.page = node;
        pr.res = res;
        for (int i = 0; i < 4; ++i) pr.mb[i] = box[i];
        for (int i = 0; i < 4; ++i) pr.cb[i] = crop[i];
        pr.hasCrop = cropOn;
        pr.userUnit = userUnit;
        pr.rotate = rotate;
        out.push_back(pr);
    }
}

// 优先用 trailer 里 /Root 指向的 Catalog（增量保存过的文件里可能残留旧 Catalog，
// 用旧的那个会少页）。
ObjP FindCatalog(Doc& doc) {
    std::string s((const char*)doc.buf.data(), doc.buf.size());
    size_t p = s.rfind("/Root");
    while (p != std::string::npos) {
        int num = atoi(s.c_str() + p + 6);
        if (num > 0) {
            ObjP c = doc.Find(num);
            if (c && c->S("Type") == "Catalog") return c;
        }
        p = p == 0 ? std::string::npos : s.rfind("/Root", p - 1);
    }
    for (auto& kv : doc.objs) {
        if (kv.second && kv.second->S("Type") == "Catalog") return kv.second;
    }
    return nullptr;
}

bool CollectAllPages(Doc& doc, ObjP catalog, std::vector<PageRef>& pages) {
    std::unordered_set<const Obj*> seen;
    double mb0[4] = {0, 0, 612, 792};
    double cb0[4] = {0, 0, 612, 792};
    ObjP root = doc.Res(catalog->Get("Pages"));
    if (root) CollectPages(doc, root, nullptr, mb0, cb0, false, 1.0, 0, pages, 0, &seen);
    if (pages.empty() && catalog->S("Type") == "Catalog") {
        CollectPages(doc, catalog, nullptr, mb0, cb0, false, 1.0, 0, pages, 0, &seen);
    }
    return !pages.empty();
}

// ---------------- 文档解析缓存 ----------------
// 打开一个 PDF 会多次走解析入口：首屏渲染、书签、连续阅读逐页、缩放重绘、缩略图。
// 每次 Doc::Load 都要把整个文件扫一遍并拷出所有流，几十 MB 的稿子每页重来一次就是
// 几百毫秒。这里按 路径+大小+修改时间 缓存解析结果（对象表 + 页面树），跨调用复用。

struct PdfDocRef {
    std::shared_ptr<Doc> doc;
    std::vector<PageRef> pages;
    ObjP catalog;
};

struct PdfDocCacheEntry {
    std::wstring key;
    std::shared_ptr<Doc> doc;
    std::vector<PageRef> pages;
    ObjP catalog;
    size_t bytes = 0;
    unsigned long long lastUse = 0;
};

static std::mutex g_pdfCacheMutex;
static std::vector<PdfDocCacheEntry> g_pdfCache;
static unsigned long long g_pdfCacheTick = 0;
static const size_t kPdfCacheBudget = (size_t)320 * 1024 * 1024;  // 解析结果总内存上限
static const size_t kPdfCacheMaxFiles = 4;

static std::wstring PdfCacheKey(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return std::wstring();
    ULARGE_INTEGER sz, wt;
    sz.LowPart = fad.nFileSizeLow;
    sz.HighPart = fad.nFileSizeHigh;
    wt.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    wt.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    wchar_t tail[96];
    swprintf(tail, 96, L"|%llu|%llu", (unsigned long long)sz.QuadPart,
             (unsigned long long)wt.QuadPart);
    return path + tail;
}

static size_t PdfDocBytes(const Doc& doc) {
    size_t n = doc.buf.capacity();
    for (auto& kv : doc.objs) {
        ObjP o = kv.second;
        if (!o) continue;
        n += sizeof(Obj) + o->str.capacity() + o->data.capacity();
        n += o->arr.capacity() * sizeof(ObjP);
        n += o->dict.capacity() * sizeof(std::pair<std::string, ObjP>);
        for (auto& kv2 : o->dict) n += kv2.first.capacity();
    }
    return n;
}

// 取（或解析）一份文档；失败返回 false。pages/catalog 一并缓存，省掉每次遍历页树。
static bool AcquirePdfDoc(const std::wstring& path, PdfDocRef& out) {
    std::wstring key = PdfCacheKey(path);
    if (key.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(g_pdfCacheMutex);
        for (auto& e : g_pdfCache) {
            if (e.key == key) {
                e.lastUse = ++g_pdfCacheTick;
                out.doc = e.doc;
                out.pages = e.pages;
                out.catalog = e.catalog;
                return true;
            }
        }
    }

    auto doc = std::make_shared<Doc>();
    if (!doc->Load(path)) return false;
    ObjP catalog = FindCatalog(*doc);
    if (!catalog) return false;
    std::vector<PageRef> pages;
    if (!CollectAllPages(*doc, catalog, pages)) return false;

    out.doc = doc;
    out.pages = pages;
    out.catalog = catalog;

    size_t bytes = PdfDocBytes(*doc);
    std::lock_guard<std::mutex> lk(g_pdfCacheMutex);
    for (auto& e : g_pdfCache)
        if (e.key == key) return true;  // 已被别的线程放入
    PdfDocCacheEntry e;
    e.key = key;
    e.doc = doc;
    e.pages = pages;
    e.catalog = catalog;
    e.bytes = bytes;
    e.lastUse = ++g_pdfCacheTick;
    g_pdfCache.push_back(std::move(e));
    // 超预算或超文件数：先扔最久没用的（保留正在用的那个）
    for (;;) {
        size_t total = 0;
        for (auto& x : g_pdfCache) total += x.bytes + (x.doc ? x.doc->PixBytes() : 0);
        if ((total <= kPdfCacheBudget && g_pdfCache.size() <= kPdfCacheMaxFiles) ||
            g_pdfCache.size() <= 1)
            break;
        size_t victim = 0;
        for (size_t i = 1; i < g_pdfCache.size(); ++i)
            if (g_pdfCache[i].lastUse < g_pdfCache[victim].lastUse) victim = i;
        g_pdfCache.erase(g_pdfCache.begin() + (std::ptrdiff_t)victim);
    }
    return true;
}

// ---- 书签（/Outlines） ----

std::wstring PdfTextToWide(const std::string& s) {
    std::wstring out;
    if (s.size() >= 2 && (BYTE)s[0] == 0xFE && (BYTE)s[1] == 0xFF) {  // UTF-16BE
        for (size_t i = 2; i + 1 < s.size(); i += 2)
            out.push_back((wchar_t)(((BYTE)s[i] << 8) | (BYTE)s[i + 1]));
        return out;
    }
    if (s.size() >= 2 && (BYTE)s[0] == 0xFF && (BYTE)s[1] == 0xFE) {  // UTF-16LE
        for (size_t i = 2; i + 1 < s.size(); i += 2)
            out.push_back((wchar_t)(((BYTE)s[i + 1] << 8) | (BYTE)s[i]));
        return out;
    }
    bool utf8 = true;
    for (size_t i = 0; i < s.size(); ++i) {
        BYTE b = (BYTE)s[i];
        if (b < 0x80) continue;
        int extra = (b >> 5) == 0x6 ? 1 : ((b >> 4) == 0xE ? 2 : ((b >> 3) == 0x1E ? 3 : -1));
        if (extra < 0 || i + extra >= s.size()) { utf8 = false; break; }
        for (int k = 1; k <= extra; ++k)
            if (((BYTE)s[i + k] & 0xC0) != 0x80) { utf8 = false; break; }
        if (!utf8) break;
        i += extra;
    }
    UINT cp = utf8 ? CP_UTF8 : 1252;
    int n = MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n > 0) {
        out.resize(n);
        MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), &out[0], n);
    }
    return out;
}

int LookupNamedDest(Doc& doc, ObjP catalog, ObjP nameObj);

int DestToPage(Doc& doc, ObjP dest, ObjP catalog,
               const std::unordered_map<const Obj*, int>& idx, int depth = 0) {
    if (!dest || depth > 4) return -1;
    dest = doc.Res(dest);
    if (!dest) return -1;
    if (dest->t == Obj::Arr && !dest->arr.empty()) {
        ObjP raw = dest->arr[0];
        ObjP p0 = doc.Res(raw);
        if (p0) {
            if (p0->t == Obj::Num) return (int)p0->num;
            auto it = idx.find(p0.get());
            if (it != idx.end()) return it->second;
        }
        if (raw && (raw->t == Obj::Str || raw->t == Obj::Name))
            return LookupNamedDest(doc, catalog, raw);
        return -1;
    }
    if (dest->t == Obj::Str || dest->t == Obj::Name) return LookupNamedDest(doc, catalog, dest);
    if (dest->t == Obj::Dict) return DestToPage(doc, dest->Get("D"), catalog, idx, depth + 1);
    return -1;
}

// 名字树（/Names /Dests 常是树：根节点只有 /Kids，叶子才挂 /Names 数组）
ObjP FindInNameTree(Doc& doc, ObjP node, const std::string& name, int depth = 0) {
    if (!node || depth > 8) return nullptr;
    node = doc.Res(node);
    if (!node) return nullptr;
    ObjP names = doc.Res(node->Get("Names"));
    if (names && names->t == Obj::Arr) {
        for (size_t i = 0; i + 1 < names->arr.size(); i += 2) {
            ObjP k = doc.Res(names->arr[i]);
            if (k && k->t == Obj::Str && k->str == name) return doc.Res(names->arr[i + 1]);
        }
    }
    ObjP kids = doc.Res(node->Get("Kids"));
    if (kids && kids->t == Obj::Arr) {
        for (auto& kid : kids->arr) {
            ObjP v = FindInNameTree(doc, kid, name, depth + 1);
            if (v) return v;
        }
    }
    return nullptr;
}

// 具名目标：/Dests 字典 或 /Names /Dests 名字树
int LookupNamedDest(Doc& doc, ObjP catalog, ObjP nameObj) {
    if (!catalog || !nameObj) return -1;
    std::string name = nameObj->str;
    std::vector<PageRef> pages;
    if (!CollectAllPages(doc, catalog, pages)) return -1;
    std::unordered_map<const Obj*, int> idx;
    for (size_t i = 0; i < pages.size(); ++i) idx[pages[i].page.get()] = (int)i;

    auto resolve = [&](ObjP v) {
        ObjP d = (v && v->t == Obj::Dict) ? v->Get("D") : v;
        return DestToPage(doc, d, catalog, idx);
    };

    ObjP dests = doc.Res(catalog->Get("Dests"));
    if (dests) {
        if (dests->t == Obj::Dict) {
            for (auto& kv : dests->dict) {
                if (kv.first == name) return resolve(kv.second);
            }
            // 也可能是名字树
            ObjP v = FindInNameTree(doc, dests, name);
            if (v) return resolve(v);
        } else if (dests->t == Obj::Arr) {
            return resolve(dests);
        }
    }
    ObjP names = doc.Res(catalog->Get("Names"));
    if (names) {
        ObjP v = FindInNameTree(doc, names->Get("Dests"), name);
        if (v) return resolve(v);
    }
    return -1;
}

}  // namespace

// 只要第一页的可见框尺寸（pt），给外部换算用，不做渲染
bool PdfPageSizePts(const std::wstring& path, double* outW, double* outH) {
    if (!outW || !outH) return false;
    PdfDocRef ref;
    if (!AcquirePdfDoc(path, ref)) return false;
    const std::vector<PageRef>& pages = ref.pages;
    const PageRef& p = pages[0];
    double box[4] = {p.mb[0], p.mb[1], p.mb[2], p.mb[3]};
    if (p.hasCrop) {
        double cx0 = std::max(std::min(p.cb[0], p.cb[2]), std::min(p.mb[0], p.mb[2]));
        double cx1 = std::min(std::max(p.cb[0], p.cb[2]), std::max(p.mb[0], p.mb[2]));
        double cy0 = std::max(std::min(p.cb[1], p.cb[3]), std::min(p.mb[1], p.mb[3]));
        double cy1 = std::min(std::max(p.cb[1], p.cb[3]), std::max(p.mb[1], p.mb[3]));
        if (cx1 - cx0 > 1 && cy1 - cy0 > 1) {
            box[0] = cx0;
            box[1] = cy0;
            box[2] = cx1;
            box[3] = cy1;
        }
    }
    double uu = p.userUnit > 0 ? p.userUnit : 1.0;
    *outW = (box[2] - box[0]) * uu;
    *outH = (box[3] - box[1]) * uu;
    return *outW > 0 && *outH > 0;
}

// 所有页的可见框尺寸（pt，已按页面旋转交换宽高），给 PDF 打印对话框排版用
bool PdfPageSizesPts(const std::wstring& path, std::vector<std::pair<double, double>>& out) {
    out.clear();
    PdfDocRef ref;
    if (!AcquirePdfDoc(path, ref)) return false;
    out.reserve(ref.pages.size());
    for (const PageRef& p : ref.pages) {
        double box[4] = {p.mb[0], p.mb[1], p.mb[2], p.mb[3]};
        if (p.hasCrop) {
            double cx0 = std::max(std::min(p.cb[0], p.cb[2]), std::min(p.mb[0], p.mb[2]));
            double cx1 = std::min(std::max(p.cb[0], p.cb[2]), std::max(p.mb[0], p.mb[2]));
            double cy0 = std::max(std::min(p.cb[1], p.cb[3]), std::min(p.mb[1], p.mb[3]));
            double cy1 = std::min(std::max(p.cb[1], p.cb[3]), std::max(p.mb[1], p.mb[3]));
            if (cx1 - cx0 > 1 && cy1 - cy0 > 1) {
                box[0] = cx0;
                box[1] = cy0;
                box[2] = cx1;
                box[3] = cy1;
            }
        }
        double uu = p.userUnit > 0 ? p.userUnit : 1.0;
        double w = (box[2] - box[0]) * uu;
        double h = (box[3] - box[1]) * uu;
        if (w <= 0) w = 595;
        if (h <= 0) h = 842;
        if (p.rotate == 90 || p.rotate == 270) std::swap(w, h);
        out.emplace_back(w, h);
    }
    return !out.empty();
}

// 一次性的可见框覆盖（CorelDRAW 导出的 PDF 页面框和内容范围可能对不上）
static bool g_boxOverrideOn = false;
static double g_boxOverride[4] = {0, 0, 0, 0};

void PdfSetPageBoxOverride(double x0, double y0, double x1, double y1) {
    g_boxOverrideOn = true;
    g_boxOverride[0] = x0;
    g_boxOverride[1] = y0;
    g_boxOverride[2] = x1;
    g_boxOverride[3] = y1;
}

void PdfClearPageBoxOverride() { g_boxOverrideOn = false; }

bool DecodePdfFile(const std::wstring& path, DIB32& out, int maxDim, int pageIndex,
                   int* pageCount) {
    out = DIB32();
    if (pageCount) *pageCount = 0;

    PdfDocRef ref;
    if (!AcquirePdfDoc(path, ref)) return false;
    Doc& doc = *ref.doc;

    ObjP catalog = ref.catalog;
    if (!catalog) return false;

    const std::vector<PageRef>& pages = ref.pages;
    if (pageCount) *pageCount = (int)pages.size();

    if (pageIndex < 0) pageIndex = 0;
    if (pageIndex >= (int)pages.size()) pageIndex = (int)pages.size() - 1;
    const PageRef& pref = pages[pageIndex];
    ObjP page = pref.page;
    ObjP res = pref.res;
    double mb[4];
    for (int i = 0; i < 4; ++i) mb[i] = pref.mb[i];
    int rotate = pref.rotate;

    // 可见区域：有 CropBox 用 CropBox（并与 MediaBox 求交），否则用 MediaBox
    double box[4] = {mb[0], mb[1], mb[2], mb[3]};
    if (pref.hasCrop) {
        double cx0 = std::max(std::min(pref.cb[0], pref.cb[2]), std::min(mb[0], mb[2]));
        double cx1 = std::min(std::max(pref.cb[0], pref.cb[2]), std::max(mb[0], mb[2]));
        double cy0 = std::max(std::min(pref.cb[1], pref.cb[3]), std::min(mb[1], mb[3]));
        double cy1 = std::min(std::max(pref.cb[1], pref.cb[3]), std::max(mb[1], mb[3]));
        if (cx1 - cx0 > 1 && cy1 - cy0 > 1) {
            box[0] = cx0;
            box[1] = cy0;
            box[2] = cx1;
            box[3] = cy1;
        }
    }
    // UserUnit：1 单位对应的 pt 数（默认 1）
    double uu = pref.userUnit > 0 ? pref.userUnit : 1.0;
    if (uu != 1.0) {
        for (int i = 0; i < 4; ++i) box[i] *= uu;
    }

    // 外部指定的可见框（已按 pt 给好，不再乘 UserUnit），只生效一次
    if (g_boxOverrideOn) {
        g_boxOverrideOn = false;
        if (g_boxOverride[2] - g_boxOverride[0] > 1 && g_boxOverride[3] - g_boxOverride[1] > 1) {
            for (int i = 0; i < 4; ++i) box[i] = g_boxOverride[i];
        }
    }

    double pw = box[2] - box[0];
    double ph = box[3] - box[1];
    if (pw <= 0) pw = 612;
    if (ph <= 0) ph = 792;

    int capDim = maxDim > 0 ? maxDim : 1600;
    // 矢量页按目标像素尺寸直接栅格化，不再限制 2.5 倍：放大时由调用方按需
    // 提高 maxDim 重新渲染，文字和路径在任意缩放级别都保持清晰。
    double scale = (double)capDim / std::max(pw, ph);
    if (scale <= 0) scale = 1;

    bool swap = (rotate == 90 || rotate == 270);
    int devW = (int)std::max(1.0, floor((swap ? ph : pw) * scale + 0.5));
    int devH = (int)std::max(1.0, floor((swap ? pw : ph) * scale + 0.5));

    Bitmap bmp(devW, devH, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return false;

    {
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.SetCompositingQuality(CompositingQualityDefault);  // PDF 在设备空间混色，不能走线性光
        g.Clear(Color(255, 255, 255, 255));

        // 页面坐标系 → 设备像素（以可见框左上为原点）
        Mat base;
        base.a = (REAL)scale;
        base.d = (REAL)-scale;
        base.e = (REAL)(-box[0] * scale);
        base.f = (REAL)(box[3] * scale);

        if (rotate == 90) {
            Mat r;
            r.a = 0;
            r.b = 1;
            r.c = -1;
            r.d = 0;
            r.e = (REAL)devW;
            r.f = 0;
            base = Mat::Mul(base, r);
        } else if (rotate == 180) {
            Mat r;
            r.a = -1;
            r.b = 0;
            r.c = 0;
            r.d = -1;
            r.e = (REAL)devW;
            r.f = (REAL)devH;
            base = Mat::Mul(base, r);
        } else if (rotate == 270) {
            Mat r;
            r.a = 0;
            r.b = -1;
            r.c = 1;
            r.d = 0;
            r.e = 0;
            r.f = (REAL)devH;
            base = Mat::Mul(base, r);
        }

        Interp in(doc, g, devW, devH, &bmp);
        in.SetBase(base);

        // 内容流
        std::vector<uint8_t> content;
        ObjP cobj = page->Get("Contents");
        ObjP contents = doc.Res(cobj);
        if (getenv("PDF_DEBUG")) {
            fprintf(stderr, "[pdf] objs=%d pageKeys=%d contentsRef=%d res=%p cdata=%d\n",
                    (int)doc.objs.size(), (int)page->dict.size(), cobj ? cobj->ref : -1,
                    (void*)contents.get(), contents ? (int)contents->data.size() : -1);
        }
        if (contents) {
            if (contents->t == Obj::Stream) {
                content = doc.Decode(contents);
            } else if (contents->t == Obj::Arr) {
                for (auto& c : contents->arr) {
                    ObjP s = doc.Res(c);
                    if (s && s->t == Obj::Stream) {
                        std::vector<uint8_t> part = doc.Decode(s);
                        content.insert(content.end(), part.begin(), part.end());
                        content.push_back('\n');
                    }
                }
            }
        }
        if (const char* dp = getenv("PDF_DUMP")) {  // 调试用：导出内容流
            FILE* f = fopen(dp, "wb");
            if (f) {
                fwrite(content.data(), 1, content.size(), f);
                fclose(f);
            }
        }
        if (!content.empty()) in.Run(content, res, 0);
    }

    if (getenv("PDF_STATS")) {
        fprintf(stderr, "[pdf-stats] img=%lld imgHit=%lld imgPx=%lld imgMs=%lld paths=%lld pathMs=%lld fill=%lld stroke=%lld text=%lld textMs=%lld runMs=%lld opMs=%lld\n",
                g_pdfStatImg, g_pdfStatImgHit, g_pdfStatImgPx, g_pdfStatImgMs, g_pdfStatPath, g_pdfStatPathMs,
                g_pdfStatFill, g_pdfStatStroke, g_pdfStatText, g_pdfStatTextMs, g_pdfStatRunMs,
                g_pdfStatOpMs);
    }
    g_pdfStatImg = g_pdfStatImgHit = g_pdfStatImgPx = g_pdfStatImgMs = g_pdfStatPath = g_pdfStatPathMs =
        g_pdfStatFill = g_pdfStatStroke = g_pdfStatText = g_pdfStatTextMs =
        g_pdfStatRunMs = g_pdfStatOpMs = 0;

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
    return ok;
}

// 读取 PDF 大纲（书签）：标题 + 层级 + 目标页
bool LoadPdfOutlines(const std::wstring& path, std::vector<PdfBookmark>& out) {
    out.clear();
    PdfDocRef ref;
    if (!AcquirePdfDoc(path, ref)) return false;
    Doc& doc = *ref.doc;
    ObjP catalog = ref.catalog;
    const std::vector<PageRef>& pages = ref.pages;

    std::unordered_map<const Obj*, int> idx;
    for (size_t i = 0; i < pages.size(); ++i) idx[pages[i].page.get()] = (int)i;

    ObjP outlines = doc.Res(catalog->Get("Outlines"));
    if (!outlines) return false;

    std::function<void(ObjP, int)> walk = [&](ObjP first, int level) {
        ObjP cur = first;
        int guard = 0;
        while (cur && guard++ < 4000) {
            PdfBookmark bm;
            bm.level = level;
            ObjP t = doc.Res(cur->Get("Title"));
            if (t && t->t == Obj::Str) bm.title = PdfTextToWide(t->str);

            ObjP dest = doc.Res(cur->Get("Dest"));
            if (!dest) {
                ObjP act = doc.Res(cur->Get("A"));
                if (act && act->t == Obj::Dict && act->S("S") == "GoTo") dest = doc.Res(act->Get("D"));
            }
            if (dest) bm.page = DestToPage(doc, dest, catalog, idx);

            if (!bm.title.empty()) out.push_back(bm);
            ObjP child = doc.Res(cur->Get("First"));
            if (child && level < 16) walk(child, level + 1);
            cur = doc.Res(cur->Get("Next"));
        }
    };
    walk(doc.Res(outlines->Get("First")), 0);
    return !out.empty();
}

