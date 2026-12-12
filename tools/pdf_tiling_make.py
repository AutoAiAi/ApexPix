# -*- coding: utf-8 -*-
# 生成测试 PDF：3 页，第 1 页含平铺图案（圆点 + 斜线）+ 渐变，第 2/3 页为纯色标题，验证多页与 PatternType 1
import zlib, sys, os

def obj(n, body):
    return f"{n} 0 obj\n".encode() + body + b"\nendobj\n"

def stream(dict_extra, data, compress=False):
    if dict_extra.startswith(b"<<"):
        dict_extra = dict_extra[2:]
    if compress:
        data = zlib.compress(data)
        dict_extra += b" /Filter /FlateDecode"
    return b"<< " + dict_extra + b" /Length " + str(len(data)).encode() + b" >>\nstream\n" + data + b"\nendstream"

objects = {}

# 1: Catalog, 2: Pages
objects[1] = obj(1, b"<< /Type /Catalog /Pages 2 0 R >>")

W, H = 595.0, 842.0
kids = b"[3 0 R 4 0 R 5 0 R]"
objects[2] = obj(2, b"<< /Type /Pages /Kids " + kids + b" /Count 3 /MediaBox [0 0 595 842] >>")

# ---- 平铺图案定义 ----
# 8/9: 图案的 Form XObject（24x24 圆点瓦片 / 16x16 斜线瓦片）
dots = (b"q 1 1 1 rg 0 0 24 24 re f "
        b"0.80 0.87 0.96 rg 12 18.5 m 15.59 18.5 18.5 15.59 18.5 12 c "
        b"18.5 8.41 15.59 5.5 12 5.5 c 8.41 5.5 5.5 8.41 5.5 12 c "
        b"5.5 15.59 8.41 18.5 12 18.5 c f "
        b"0.55 0.70 0.92 RG 0.8 w [3 3] 0 d 0 0 m 24 24 l S Q")
objects[8] = obj(8, stream(b"/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 24 24] "
                           b"/Matrix [1 0 0 1 0 0] /Resources << >>", dots))

stripes = b"q 0.98 0.94 0.86 rg 0 0 16 16 re f 0.75 0.55 0.25 RG 1.2 w 0 -4 m 20 16 l S Q"
objects[9] = obj(9, stream(b"/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 16 16] "
                           b"/Matrix [1 0 0 1 0 0] /Resources << >>", stripes))

# 6/7: PatternType 1，引用上面的 Form
objects[6] = obj(6, b"<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                     b"/BBox [0 0 24 24] /XStep 24 /YStep 24 /Matrix [1 0 0 1 0 0] "
                     b"/Resources << >> /XObject 8 0 R >>")
objects[7] = obj(7, b"<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                     b"/BBox [0 0 16 16] /XStep 16 /YStep 16 /Matrix [1 0 0 1 0 0] "
                     b"/Resources << >> /XObject 9 0 R >>")

def page(n, contents, extra_res=b""):
    res = b"<< /Font << /F1 20 0 R >> /Pattern << /Pdots 6 0 R /Pstripes 7 0 R >> " + extra_res + b">>"
    objects[n] = obj(n, b"<< /Type /Page /Parent 2 0 R /Resources " + res +
                     b" /Contents " + str(n + 10).encode() + b" 0 R >>")

c1 = b"""
q 1 1 1 rg 0 0 595 842 re f Q
q /Pattern cs /Pdots scn 40 520 515 260 re f Q
q 0.75 0.35 0.15 RG 2 w 40 520 515 260 re S Q
BT /F1 26 Tf 40 790 Td 0.13 0.20 0.35 rg (Tiling Pattern Test) Tj ET
BT /F1 13 Tf 40 762 Td 0.35 0.35 0.40 rg (Dots tile 24x24 via /Pattern cs /Pdots scn) Tj ET
q /Pattern cs /Pstripes scn 40 200 515 280 re f Q
q 0.55 0.40 0.15 RG 1.5 w 40 200 515 280 re S Q
BT /F1 13 Tf 40 175 Td 0.35 0.35 0.40 rg (Stripes tile 16x16, 45 deg) Tj ET
0.20 0.45 0.75 rg 40 60 240 80 re f
BT /F1 18 Tf 60 95 Td 1 1 1 rg (solid after pattern) Tj ET
"""
c2 = b"""
q 0.95 0.97 1 rg 0 0 595 842 re f Q
0.15 0.35 0.62 rg 0 720 595 122 re f
BT /F1 32 Tf 40 762 Td 1 1 1 rg (Page Two) Tj ET
BT /F1 14 Tf 40 680 Td 0.2 0.2 0.25 rg (Second page of a 3-page test document.) Tj ET
BT /F1 14 Tf 40 650 Td 0.2 0.2 0.25 rg (Used to check page navigation and page count.) Tj ET
0.85 0.30 0.25 rg 40 560 100 100 re f
0.30 0.75 0.45 rg 170 560 100 100 re f
0.95 0.75 0.20 rg 300 560 100 100 re f
"""
c3 = b"""
q 0.99 0.97 0.94 rg 0 0 595 842 re f Q
0.72 0.18 0.22 rg 0 0 595 90 re f
BT /F1 30 Tf 40 40 Td 1 1 1 rg (Page Three) Tj ET
q /Pattern cs /Pdots scn 40 500 515 250 re f Q
q 0.55 0.62 0.75 RG 1.5 w 40 500 515 250 re S Q
BT /F1 15 Tf 40 460 Td 0.25 0.25 0.30 rg (Dots again on the last page.) Tj ET
"""

page(3, c1)
page(4, c2)
page(5, c3)
objects[13] = obj(13, stream(b"", c1, compress=False))
objects[14] = obj(14, stream(b"", c2, compress=False))
objects[15] = obj(15, stream(b"", c3, compress=False))

# 20: Helvetica 字体
objects[20] = obj(20, b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>")

out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
offsets = {}
for n in sorted(objects):
    offsets[n] = len(out)
    out += objects[n]

xref_at = len(out)
maxn = max(objects)
out += b"xref\n0 " + str(maxn + 1).encode() + b"\n"
out += b"0000000000 65535 f \n"
for n in range(1, maxn + 1):
    if n in offsets:
        out += ("%010d 00000 n \n" % offsets[n]).encode()
    else:
        out += b"0000000000 65535 f \n"
out += b"trailer\n<< /Size " + str(maxn + 1).encode() + b" /Root 1 0 R >>\nstartxref\n"
out += str(xref_at).encode() + b"\n%%EOF\n"

dst = sys.argv[1] if len(sys.argv) > 1 else "sample_multipage.pdf"
with open(dst, "wb") as f:
    f.write(bytes(out))
print("wrote", dst, len(out), "bytes")
