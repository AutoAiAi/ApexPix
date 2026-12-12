// cdr_dump.cpp —— 探路工具：把 libcdr 解析 CDR 时回调的绘图接口全部打印出来，
// 用于确认真实 CDR 文件给出的属性键名/坐标/图形类型，指导自研渲染器实现。
// 无界面，纯命令行。
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <iostream>

#include <librevenge/librevenge.h>
#include <librevenge-stream/librevenge-stream.h>
#include <libcdr/libcdr.h>

using namespace librevenge;

static int g_depth = 0;
static std::string g_indent() { return std::string(g_depth * 2, ' '); }
static long g_count = 0;
static bool g_verbose = true;
static int g_maxPrint = 4000;
static long gGraphicImages = 0;
static long gFillImages = 0;

static std::string ToUtf8(const RVNGString &s)
{
    return std::string(s.cstr());
}

static void PrintProps(const RVNGPropertyList &props, const char *tag)
{
    static int noProps = -1;
    if (noProps < 0) noProps = getenv("CDR_NOPROPS") ? 1 : 0;
    if (noProps) { std::cout << g_indent() << tag << "\n"; return; }
    if (!g_verbose) return;
    if (++g_count > g_maxPrint) return;
    fprintf(stderr, "[props] %s\n", tag);
    std::string line = g_indent() + tag + " {";
    bool first = true;
    for (RVNGPropertyList::Iter i(props); i.next();) {
        if (!first) line += ", ";
        first = false;
        line += i.key();
        line += "=";
        static int keyOnly = -1;
        if (keyOnly < 0) keyOnly = getenv("CDR_KEYONLY") ? 1 : 0;
        if (keyOnly) { continue; }
        if (const RVNGPropertyListVector *vec = props.child(i.key())) {
            line += "[vec " + std::to_string(vec->count()) + "]";
        } else {
            RVNGString s = i()->getStr();
            std::string sv(s.cstr());
            if (sv.size() > 80) sv = sv.substr(0, 80) + "...";
            line += sv;
        }
    }
    line += "}";
    std::cout << line << "\n";
    fprintf(stderr, "[props-ok] %s\n", tag);
}

class DumpPainter : public RVNGDrawingInterface
{
public:
    void startDocument(const RVNGPropertyList &p) override { PrintProps(p, "startDocument"); g_depth++; }
    void endDocument() override { g_depth--; std::cout << g_indent() << "endDocument\n"; }
    void setDocumentMetaData(const RVNGPropertyList &p) override { PrintProps(p, "meta"); }
    void defineEmbeddedFont(const RVNGPropertyList &p) override { PrintProps(p, "defineEmbeddedFont"); }
    void startPage(const RVNGPropertyList &p) override { PrintProps(p, "startPage"); g_depth++; }
    void endPage() override { g_depth--; std::cout << g_indent() << "endPage\n"; }
    void startMasterPage(const RVNGPropertyList &p) override { PrintProps(p, "startMasterPage"); g_depth++; }
    void endMasterPage() override { g_depth--; std::cout << g_indent() << "endMasterPage\n"; }
    void setStyle(const RVNGPropertyList &p) override {
        if (p["draw:fill-image"]) ++gFillImages;
        PrintProps(p, "setStyle");
    }
    void startLayer(const RVNGPropertyList &p) override { PrintProps(p, "startLayer"); g_depth++; }
    void endLayer() override { g_depth--; std::cout << g_indent() << "endLayer\n"; }
    void startEmbeddedGraphics(const RVNGPropertyList &p) override { PrintProps(p, "startEmbeddedGraphics"); g_depth++; }
    void endEmbeddedGraphics() override { g_depth--; std::cout << g_indent() << "endEmbeddedGraphics\n"; }
    void openGroup(const RVNGPropertyList &p) override { PrintProps(p, "openGroup"); g_depth++; }
    void closeGroup() override { g_depth--; std::cout << g_indent() << "closeGroup\n"; }
    void drawRectangle(const RVNGPropertyList &p) override { PrintProps(p, "drawRectangle"); }
    void drawEllipse(const RVNGPropertyList &p) override { PrintProps(p, "drawEllipse"); }
    void drawPolygon(const RVNGPropertyList &p) override { PrintProps(p, "drawPolygon"); }
    void drawPolyline(const RVNGPropertyList &p) override { PrintProps(p, "drawPolyline"); }
    void drawPath(const RVNGPropertyList &p) override { PrintProps(p, "drawPath"); }
    void drawConnector(const RVNGPropertyList &p) override { PrintProps(p, "drawConnector"); }
    void drawGraphicObject(const RVNGPropertyList &p) override
    {
        ++gGraphicImages;
        std::string line = g_indent() + "drawGraphicObject {";
        for (RVNGPropertyList::Iter i(p); i.next();) {
            line += i.key();
            line += "=";
            if (!strcmp(i.key(), "office:binary-data")) {
                const RVNGBinaryData *bd = dynamic_cast<const RVNGBinaryData *>(i());
                if (bd) {
                    line += "<binary " + std::to_string(bd->size()) + " bytes>";
                    static int n = 0;
                    const unsigned char *raw = bd->getDataBuffer();
                    unsigned long sz = bd->size();
                    if (raw && sz > 8) {
                        char fn[256];
                        snprintf(fn, sizeof(fn), "%s/cdr_obj_%d.bin", getenv("TEMP") ? getenv("TEMP") : ".", n++);
                        FILE *f = fopen(fn, "wb");
                        if (f) { fwrite(raw, 1, sz, f); fclose(f); }
                    }
                } else line += "?";
            } else {
                std::string v(i()->getStr().cstr());
                if (v.size() > 60) v = v.substr(0, 60) + "...";
                line += v;
            }
            line += ", ";
        }
        line += "}";
        std::cout << line << "\n";
    }
    void startTextObject(const RVNGPropertyList &p) override { PrintProps(p, "startTextObject"); g_depth++; }
    void endTextObject() override { g_depth--; std::cout << g_indent() << "endTextObject\n"; }
    void startTableObject(const RVNGPropertyList &p) override { PrintProps(p, "startTableObject"); g_depth++; }
    void endTableObject() override { g_depth--; }
    void openTableRow(const RVNGPropertyList &p) override { PrintProps(p, "openTableRow"); }
    void closeTableRow() override {}
    void openTableCell(const RVNGPropertyList &p) override { PrintProps(p, "openTableCell"); }
    void closeTableCell() override {}
    void insertCoveredTableCell(const RVNGPropertyList &p) override {}
    void insertTab() override {}
    void insertSpace() override {}
    void insertText(const RVNGString &t) override
    {
        if (!g_verbose) return;
        std::string s(t.cstr());
        if (s.size() > 100) s = s.substr(0, 100) + "...";
        std::cout << g_indent() << "insertText \"" << s << "\"\n";
    }
    void insertLineBreak() override {}
    void insertField(const RVNGPropertyList &p) override {}
    void openOrderedListLevel(const RVNGPropertyList &p) override {}
    void openUnorderedListLevel(const RVNGPropertyList &p) override {}
    void closeOrderedListLevel() override {}
    void closeUnorderedListLevel() override {}
    void openListElement(const RVNGPropertyList &p) override { PrintProps(p, "openListElement"); }
    void closeListElement() override {}
    void defineParagraphStyle(const RVNGPropertyList &p) override { PrintProps(p, "defineParagraphStyle"); }
    void openParagraph(const RVNGPropertyList &p) override { PrintProps(p, "openParagraph"); }
    void closeParagraph() override {}
    void defineCharacterStyle(const RVNGPropertyList &p) override { PrintProps(p, "defineCharacterStyle"); }
    void openSpan(const RVNGPropertyList &p) override { PrintProps(p, "openSpan"); }
    void closeSpan() override {}
    void openLink(const RVNGPropertyList &p) override {}
    void closeLink() override {}
};

static bool ReadFileBytes(const wchar_t *path, std::vector<unsigned char> &out)
{
    FILE *f = _wfopen(path, L"rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return false; }
    out.resize((size_t)n);
    size_t rd = fread(out.data(), 1, out.size(), f);
    fclose(f);
    return rd == out.size();
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) { printf("usage: cdr_dump <file.cdr> [maxprint]\n"); return 2; }
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3) g_maxPrint = _wtoi(argv[2]);
    std::vector<unsigned char> bytes;
    if (!ReadFileBytes(argv[1], bytes)) { printf("read fail\n"); return 1; }
    printf("size=%zu\n", bytes.size());
    if (getenv("CDR_FILE_STREAM")) {
        // 对照实验：用 RVNGFileStream（需要 ASCII 路径）
        char narrow[1024];
        WideCharToMultiByte(CP_ACP, 0, argv[1], -1, narrow, sizeof(narrow), nullptr, nullptr);
        RVNGFileStream fstream(narrow);
        printf("isSupported=%d\n", (int)libcdr::CDRDocument::isSupported(&fstream));
        fstream.seek(0, RVNG_SEEK_SET);
        DumpPainter painter2;
        bool ok2 = libcdr::CDRDocument::parse(&fstream, &painter2);
        printf("parse=%d calls=%ld graphicImages=%ld fillImages=%ld\n", (int)ok2, g_count, gGraphicImages, gFillImages);
        return ok2 ? 0 : 1;
    }
    RVNGStringStream stream(bytes.data(), (unsigned)bytes.size());
    printf("isSupported=%d\n", (int)libcdr::CDRDocument::isSupported(&stream));
    stream.seek(0, RVNG_SEEK_SET);
    DumpPainter painter;
    bool ok = libcdr::CDRDocument::parse(&stream, &painter);
    printf("parse=%d calls=%ld graphicImages=%ld fillImages=%ld\n", (int)ok, g_count, gGraphicImages, gFillImages);
    return ok ? 0 : 1;
}
