// t_draw.cpp —— 复现 GDI+ DrawString 在大字号/远坐标/裁剪下的行为
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
using namespace Gdiplus;

static void Try(const char* tag, float size, float x, float y, bool clip, const wchar_t* fam)
{
    fprintf(stderr, "[%s] size=%g x=%g y=%g clip=%d\n", tag, size, x, y, (int)clip);
    Bitmap bmp(1400, 1400, PixelFormat32bppPARGB);
    Graphics g(&bmp);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.Clear(Color(255, 255, 255, 255));
    if (clip) {
        GraphicsPath p;
        p.AddRectangle(RectF(0, 0, 1190, 1683));
        g.SetClip(&p);
    }
    Font f(fam, size, FontStyleRegular, UnitPoint);
    fprintf(stderr, "  font status=%d\n", (int)f.GetLastStatus());
    SolidBrush br(Color(255, 0, 0, 0));
    g.DrawString(L"TESTAB", 6, &f, PointF(x, y), &br);
    fprintf(stderr, "  drawn\n");
}

int wmain()
{
    GdiplusStartupInput si;
    ULONG_PTR tk = 0;
    GdiplusStartup(&tk, &si, nullptr);
    Try("A small-in", 24, 100, 100, true, L"Microsoft YaHei");
    Try("B big-in", 240, 100, 600, true, L"Microsoft YaHei");
    Try("C big-out", 240, 2821, 608, true, L"Microsoft YaHei");
    Try("D big-out-noclip", 240, 2821, 608, false, L"Microsoft YaHei");
    Try("E nofam-big", 240, 100, 600, true, L"");
    GdiplusShutdown(tk);
    fprintf(stderr, "done\n");
    return 0;
}
