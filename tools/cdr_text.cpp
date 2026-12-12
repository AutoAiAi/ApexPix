// cdr_text.cpp —— 专用探针：只打印 CDR 中文本对象的框坐标与文字内容。
// 刻意只用 p["key"] 取已知键，不遍历属性表，避免大文件上 getStr() 巨慢。
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <librevenge/librevenge.h>
#include <librevenge-stream/librevenge-stream.h>
#include <libcdr/libcdr.h>

using namespace librevenge;

static int g_idx = 0;
static bool g_inText = false;
static int g_para = 0;
static int g_span = 0;
static std::string g_buf;

static std::string Key(const RVNGPropertyList& p, const char* k)
{
    const RVNGProperty* pr = p[k];
    if (!pr) return "-";
    return std::string(pr->getStr().cstr());
}

class TextPainter : public RVNGDrawingInterface
{
public:
    void startDocument(const RVNGPropertyList&) override {}
    void endDocument() override {}
    void setDocumentMetaData(const RVNGPropertyList&) override {}
    void defineEmbeddedFont(const RVNGPropertyList&) override {}
    void startPage(const RVNGPropertyList&) override { printf("== page ==\n"); }
    void endPage() override {}
    void startMasterPage(const RVNGPropertyList&) override {}
    void endMasterPage() override {}
    void setStyle(const RVNGPropertyList&) override {}
    void startLayer(const RVNGPropertyList&) override {}
    void endLayer() override {}
    void startEmbeddedGraphics(const RVNGPropertyList&) override {}
    void endEmbeddedGraphics() override {}
    void openGroup(const RVNGPropertyList& p) override
    {
        printf("  group x=%s y=%s w=%s h=%s\n", Key(p, "svg:x").c_str(), Key(p, "svg:y").c_str(),
               Key(p, "svg:width").c_str(), Key(p, "svg:height").c_str());
    }
    void closeGroup() override {}
    void drawRectangle(const RVNGPropertyList&) override {}
    void drawEllipse(const RVNGPropertyList&) override {}
    void drawPolygon(const RVNGPropertyList&) override {}
    void drawPolyline(const RVNGPropertyList&) override {}
    void drawPath(const RVNGPropertyList&) override {}
    void drawConnector(const RVNGPropertyList&) override {}
    void drawGraphicObject(const RVNGPropertyList&) override {}
    void startTextObject(const RVNGPropertyList& p) override
    {
        g_inText = true;
        g_buf.clear();
        g_para = 0;
        printf("[text %d] x=%s y=%s w=%s h=%s\n", g_idx++, Key(p, "svg:x").c_str(),
               Key(p, "svg:y").c_str(), Key(p, "svg:width").c_str(), Key(p, "svg:height").c_str());
    }
    void endTextObject() override
    {
        printf("  content=\"%s\"\n", g_buf.c_str());
        g_inText = false;
    }
    void startTableObject(const RVNGPropertyList&) override {}
    void endTableObject() override {}
    void openTableRow(const RVNGPropertyList&) override {}
    void closeTableRow() override {}
    void openTableCell(const RVNGPropertyList&) override {}
    void closeTableCell() override {}
    void insertCoveredTableCell(const RVNGPropertyList&) override {}
    void insertTab() override {}
    void insertSpace() override { if (g_inText) g_buf += ' '; }
    void insertText(const RVNGString& t) override { if (g_inText) g_buf += t.cstr(); }
    void insertLineBreak() override { if (g_inText) g_buf += "|"; }
    void insertField(const RVNGPropertyList&) override {}
    void openOrderedListLevel(const RVNGPropertyList&) override {}
    void openUnorderedListLevel(const RVNGPropertyList&) override {}
    void closeOrderedListLevel() override {}
    void closeUnorderedListLevel() override {}
    void openListElement(const RVNGPropertyList&) override {}
    void closeListElement() override {}
    void defineParagraphStyle(const RVNGPropertyList&) override {}
    void openParagraph(const RVNGPropertyList& p) override
    {
        if (!g_inText) return;
        std::string a = Key(p, "fo:text-align");
        printf("  para%d align=%s\n", g_para++, a.c_str());
    }
    void closeParagraph() override {}
    void defineCharacterStyle(const RVNGPropertyList&) override {}
    void openSpan(const RVNGPropertyList& p) override
    {
        if (!g_inText) return;
        printf("    span%d size=%s font=%s color=%s\n", g_span++, Key(p, "fo:font-size").c_str(),
               Key(p, "style:font-name").c_str(), Key(p, "fo:color").c_str());
    }
    void closeSpan() override {}
    void openLink(const RVNGPropertyList&) override {}
    void closeLink() override {}
};

static bool ReadFileBytes(const wchar_t* path, std::vector<unsigned char>& out)
{
    FILE* f = _wfopen(path, L"rb");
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

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { printf("usage: cdr_text <file.cdr>\n"); return 2; }
    setvbuf(stdout, nullptr, _IOFBF, 1 << 20);
    std::vector<unsigned char> bytes;
    if (!ReadFileBytes(argv[1], bytes)) { printf("read fail\n"); return 1; }
    RVNGStringStream stream(bytes.data(), (unsigned)bytes.size());
    TextPainter painter;
    bool ok = libcdr::CDRDocument::parse(&stream, &painter);
    printf("parse=%d texts=%d\n", (int)ok, g_idx);
    return ok ? 0 : 1;
}
