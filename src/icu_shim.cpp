// icu_shim.cpp —— 极简 ICU 兼容层
//
// libcdr 只需要 ICU 的 3 个函数（ucnv_open / ucnv_close / ucnv_getNextUChar），
// 用于把 CorelDRAW 里的单/双字节本地代码页文本转成 Unicode。
// 静态链接整个 ICU 会带来约 30MB 的 icudt 数据，而本项目坚持单 exe + 体积可控，
// 因此这里用 Windows 自带的 MultiByteToWideChar 实现同样语义，符号名带 _78 后缀
// 以匹配 libcdr（MSYS2 ICU 78）的引用名。
#include <windows.h>

#include <cstring>

namespace
{
struct UConverter
{
    UINT cp;
    bool utf16le;
};

UINT CodePageFromIcuName(const char *name)
{
    if (!name) return 1252;
    // 形如 windows-932 / windows-1252 / UTF-16LE / UTF-8
    if (!_stricmp(name, "UTF-16LE")) return 1200;
    if (!_stricmp(name, "UTF-16BE")) return 1201;
    if (!_stricmp(name, "UTF-8")) return CP_UTF8;
    if (!_strnicmp(name, "windows-", 8)) {
        int n = atoi(name + 8);
        if (n > 0) return (UINT)n;
    }
    if (!_strnicmp(name, "ibm-", 4)) {
        int n = atoi(name + 4);
        if (n == 1208) return CP_UTF8;
        if (n > 0) return (UINT)n;
    }
    if (!_stricmp(name, "ISO-8859-1")) return 28591;
    return 1252;
}
} // namespace

extern "C" {

UConverter *ucnv_open_78(const char *name, int *status)
{
    UConverter *c = new UConverter();
    c->cp = CodePageFromIcuName(name);
    c->utf16le = (c->cp == 1200);
    if (status) *status = 0; // U_ZERO_ERROR
    return c;
}

void ucnv_close_78(UConverter *c) { delete c; }

// 读取下一个码点；失败/越界时把 *status 置为非 0（U_INVALID_CHAR_FOUND 等），
// 调用方据此停止。
int ucnv_getNextUChar_78(UConverter *c, const char **src, const char *limit, int *status)
{
    if (!c || !src || !*src || *src >= limit) {
        if (status) *status = 1;
        return 0xffff;
    }
    const char *p = *src;
    size_t avail = (size_t)(limit - p);

    if (c->utf16le) {
        if (avail < 2) { if (status) *status = 1; return 0xffff; }
        unsigned u = (unsigned char)p[0] | ((unsigned char)p[1] << 8);
        *src = p + 2;
        if (u >= 0xd800 && u <= 0xdbff && (size_t)(limit - *src) >= 2) {
            unsigned u2 = (unsigned char)(*src)[0] | ((unsigned char)(*src)[1] << 8);
            if (u2 >= 0xdc00 && u2 <= 0xdfff) {
                *src += 2;
                return (int)(0x10000 + ((u - 0xd800) << 10) + (u2 - 0xdc00));
            }
        }
        return (int)u;
    }

    // 多字节代码页：按最大长度尝试，失败则退化为 1 字节原样输出（避免死循环）
    for (int len = 1; len <= 2 && (size_t)len <= avail; ++len) {
        wchar_t wbuf[4] = {0};
        int got = MultiByteToWideChar(c->cp, MB_ERR_INVALID_CHARS, p, len, wbuf, 4);
        if (got >= 1) {
            // 只有单字节代码页才会在 len=2 时误判，故单字节代码页固定 1 字节
            if (len == 2) {
                int got1 = MultiByteToWideChar(c->cp, MB_ERR_INVALID_CHARS, p, 1, wbuf, 4);
                if (got1 == 1) {
                    *src = p + 1;
                    return (int)(unsigned short)wbuf[0];
                }
            }
            *src = p + len;
            return (int)(unsigned short)wbuf[0];
        }
    }
    *src = p + 1;
    return 0x20; // 非法字节按空格处理，保证推进
}

// libcdr 还引用 UErrorCode 判断成功与否，用到的常量都是 0/负值，此处无需导出。

// ---------------------------------------------------------------- 字符集检测
// libcdr 在文件没有明确代码页时，用 ICU 的 CharsetDetector 猜编码，
// 再用猜到的名字去 ucnv_open。这里给出一个够用的轻量检测：
// 纯 7 位 ASCII / 合法 UTF-8 / 双字节区（GBK）/ 兜底 1252。
struct UCharsetDetector
{
    const char *text;
    int length;
    const char *name;
    int confidence;
};

struct UCharsetMatch
{
    const char *name;
    int confidence;
};

static bool IsPureAscii(const unsigned char *p, int n)
{
    for (int i = 0; i < n; ++i)
        if (p[i] >= 0x80) return false;
    return true;
}

static bool IsValidUtf8(const unsigned char *p, int n)
{
    int i = 0, multi = 0;
    while (i < n) {
        unsigned c = p[i];
        if (c < 0x80) { ++i; continue; }
        int extra = 0;
        if ((c & 0xe0) == 0xc0) extra = 1;
        else if ((c & 0xf0) == 0xe0) extra = 2;
        else if ((c & 0xf8) == 0xf0) extra = 3;
        else return false;
        if (i + extra >= n) return false;
        for (int k = 1; k <= extra; ++k)
            if ((p[i + k] & 0xc0) != 0x80) return false;
        multi++;
        i += extra + 1;
    }
    return multi > 0;
}

UCharsetDetector *ucsdet_open_78(int *status)
{
    if (status) *status = 0;
    UCharsetDetector *d = new UCharsetDetector();
    d->text = nullptr;
    d->length = 0;
    d->name = "windows-1252";
    d->confidence = 10;
    return d;
}

void ucsdet_close_78(UCharsetDetector *d) { delete d; }

void ucsdet_enableInputFilter_78(UCharsetDetector *, int) {}

void ucsdet_setText_78(UCharsetDetector *d, const char *text, int len, int *status)
{
    if (status) *status = 0;
    if (!d) return;
    d->text = text;
    d->length = len;
    const unsigned char *p = (const unsigned char *)text;
    if (!p || len <= 0) { d->name = "windows-1252"; d->confidence = 10; return; }
    if (IsPureAscii(p, len)) { d->name = "ISO-8859-1"; d->confidence = 10; return; }
    if (IsValidUtf8(p, len)) { d->name = "UTF-8"; d->confidence = 60; return; }
    // 双字节区：出现 0xA1..0xFE 打头的成对字节，按 GBK 处理（简中素材最常见）
    int pairs = 0;
    for (int i = 0; i + 1 < len; ++i) {
        if (p[i] >= 0xa1 && p[i] <= 0xfe && p[i + 1] >= 0x40 && p[i + 1] <= 0xfe) { pairs++; i++; }
    }
    if (pairs >= 1) { d->name = "windows-936"; d->confidence = 50; return; }
    d->name = "windows-1252";
    d->confidence = 30;
}

const UCharsetMatch *ucsdet_detect_78(UCharsetDetector *d, int *status)
{
    if (status) *status = 0;
    if (!d) { if (status) *status = 1; return nullptr; }
    static UCharsetMatch m; // 单线程使用，够用
    m.name = d->name;
    m.confidence = d->confidence;
    return &m;
}

const char *ucsdet_getName_78(const UCharsetMatch *m, int *status)
{
    if (status) *status = 0;
    return m ? m->name : "";
}

int ucsdet_getConfidence_78(const UCharsetMatch *m, int *status)
{
    if (status) *status = 0;
    return m ? m->confidence : 0;
}

} // extern "C"
