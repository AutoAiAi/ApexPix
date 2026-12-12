// 生成一个真正的 placeable WMF 测试文件（GDI 绘制 + 手工加 placeable 头）
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

static uint16_t WordAt(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }

int wmain() {
    const wchar_t* tmp = L"tmp_standard.wmf";
    HDC ref = GetDC(nullptr);
    HDC mf = CreateMetaFileW(tmp);
    if (!mf) {
        ReleaseDC(nullptr, ref);
        return 1;
    }
    // 设置映射：把 400x300 设备单位映射到逻辑坐标
    SetWindowOrgEx(mf, 0, 0, nullptr);
    SetWindowExtEx(mf, 400, 300, nullptr);
    SetViewportOrgEx(mf, 0, 0, nullptr);
    SetViewportExtEx(mf, 400, 300, nullptr);

    HBRUSH green = CreateSolidBrush(RGB(60, 179, 113));
    HBRUSH old = (HBRUSH)SelectObject(mf, green);
    Ellipse(mf, 40, 40, 360, 220);
    SelectObject(mf, old);
    DeleteObject(green);

    HPEN blue = CreatePen(PS_SOLID, 4, RGB(30, 90, 220));
    HPEN oldp = (HPEN)SelectObject(mf, blue);
    MoveToEx(mf, 20, 250, nullptr);
    LineTo(mf, 380, 250);
    SelectObject(mf, oldp);
    DeleteObject(blue);

    HMETAFILE hmf = CloseMetaFile(mf);
    ReleaseDC(nullptr, ref);
    if (!hmf) return 1;

    UINT need = GetMetaFileBitsEx(hmf, 0, nullptr);
    std::vector<uint8_t> stdw(need);
    GetMetaFileBitsEx(hmf, need, stdw.data());
    DeleteMetaFile(hmf);
    DeleteFileW(tmp);

    // placeable header（22 字节）
    int left = 0, top = 0, right = 6000, bottom = 4500;  // twips，对应 400x300px @96dpi
    uint16_t inch = 1440;
    uint16_t words[11] = {};
    words[0] = 0xCDD7;
    words[1] = 0x9AC6;
    words[2] = 0;
    words[3] = (uint16_t)left;
    words[4] = (uint16_t)top;
    words[5] = (uint16_t)right;
    words[6] = (uint16_t)bottom;
    words[7] = inch;
    words[8] = 0;
    words[9] = 0;
    uint16_t chk = 0;
    for (int i = 0; i < 10; ++i) chk ^= words[i];
    words[10] = chk;

    std::vector<uint8_t> out;
    out.reserve(22 + stdw.size());
    auto put16 = [&](uint16_t v) {
        out.push_back(uint8_t(v & 0xFF));
        out.push_back(uint8_t(v >> 8));
    };
    for (int i = 0; i < 11; ++i) put16(words[i]);
    out.insert(out.end(), stdw.begin(), stdw.end());

    const char* dst = "sample.wmf";
    FILE* f = fopen(dst, "wb");
    if (!f) return 1;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    printf("wrote %s (%zu bytes, standard=%u)\n", dst, out.size(), need);
    return 0;
}