# -*- coding: utf-8 -*-
# 生成透明度测试 PDF：/ca 半透明填充与文本、图像 /SMask 亮度蒙版、表单 /SMask（投影）、
# 页面 /CropBox 与 /UserUnit
import zlib, sys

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
objects[1] = obj(1, b"<< /Type /Catalog /Pages 2 0 R >>")

kids = b"[3 0 R 12 0 R 14 0 R]"
objects[2] = obj(2, b"<< /Type /Pages /Kids " + kids + b" /Count 3 /MediaBox [0 0 600 800] >>")

# 5: ExtGState 半透明
objects[5] = obj(5, b"<< /ca 0.5 /CA 0.5 >>")
objects[6] = obj(6, b"<< /ca 1 /CA 1 >>")

# 7: 64x64 RGB 图像（从左到右 深蓝 -> 亮青），8: 它的亮度蒙版（左黑右白）
W = H = 64
img = bytearray()
for y in range(H):
    for x in range(W):
        img += bytes((10 + x * 3, 40 + x * 2, 200 - x * 2))
objects[7] = obj(7, stream(b"/Type /XObject /Subtype /Image /Width 64 /Height 64 "
                           b"/ColorSpace /DeviceRGB /BitsPerComponent 8 /SMask 16 0 R", bytes(img)))

# 8: 图像的 /SMask —— 横向灰度渐变（左黑右白），用 64 条竖带拼出来
def grad_rects():
    out = b"q "
    for i in range(W):
        v = i / (W - 1)
        out += ("%.4f %.4f %.4f rg %d 0 1 1 re f " % (v, v, v, i)).encode()
    out += b"Q"
    return out
objects[8] = obj(8, stream(b"/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 64 1] "
                           b"/Group << /S /Transparency /CS /DeviceGray >> /Resources << >>",
                           grad_rects()))

# 9/10: 投影表单（黑圆角块）+ 它的软蒙版（径向渐变，中心黑边白）
shadow = (b"q 0 0 0 rg 0 0 120 60 re f Q")
objects[9] = obj(9, stream(b"/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 120 60] "
                           b"/Group << /S /Transparency >> /Resources << >> /SMask 17 0 R", shadow))

# 蒙版：黑底 + 由内向外变亮的同心矩形（近似羽化），投影只在中心显现、边缘淡出
mb = b"q 0 0 0 rg 0 0 120 60 re f "
for i in range(14):
    t = i / 13.0
    g = 0.10 + 0.90 * t
    mb += ("%.3f %.3f %.3f rg %.2f %.2f %.2f %.2f re f " %
           (g, g, g, 60 - 55 * (1 - t), 30 - 28 * (1 - t), 110 * (1 - t), 56 * (1 - t))).encode()
mb += b"Q"
objects[10] = obj(10, stream(b"/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 120 60] "
                             b"/Group << /S /Transparency /CS /DeviceGray >> /Resources << >>", mb))

RES = (b"<< /Font << /F1 20 0 R >> /ExtGState << /GS50 5 0 R /GS100 6 0 R >> "
       b"/XObject << /Im1 7 0 R /Sh1 9 0 R >> >>")

# 第 1 页：透明度主测试
c1 = b"""
q 1 1 1 rg 0 0 600 800 re f Q
BT /F1 24 Tf 60 740 Td 0.1 0.1 0.15 rg (Transparency Test) Tj ET
BT /F1 11 Tf 60 716 Td 0.4 0.4 0.45 rg (50 percent red / blue overlap, image SMask, form SMask) Tj ET
/GS50 gs
0.90 0.10 0.10 rg 60 560 200 120 re f
0.10 0.20 0.90 rg 180 500 200 120 re f
BT /F1 16 Tf 0 0 0 rg 60 470 Td (Alpha text 50 percent) Tj ET
/GS100 gs
q 100 0 0 100 60 330 cm /Im1 Do Q
q 1 0 0 1 320 330 cm /Sh1 Do Q
0.2 0.55 0.35 rg 60 240 120 40 re f
BT /F1 11 Tf 0.35 0.35 0.4 rg 60 210 Td (solid green for reference) Tj ET
"""
objects[3] = obj(3, b"<< /Type /Page /Parent 2 0 R /Resources " + RES +
                 b" /Contents 4 0 R >>")
objects[4] = obj(4, stream(b"", c1))

# 第 2 页：CropBox（可见区域 480x600，MediaBox 600x800）
RES2 = b"<< /Font << /F1 20 0 R >> >>"
c2 = b"""
q 1 1 1 rg 0 0 600 800 re f Q
q 0.85 0.85 0.9 RG 4 w 2 2 596 796 re S Q
q 0.95 0.9 0.85 rg 0 0 60 800 re f 540 0 60 800 re f 0 0 600 100 re f 0 700 600 100 re f Q
0.15 0.35 0.62 rg 60 100 480 600 re f
BT /F1 26 Tf 1 1 1 rg 100 380 Td (CropBox page) Tj ET
BT /F1 12 Tf 0.9 0.95 1 rg 100 350 Td (visible 480 x 600, MediaBox 600 x 800) Tj ET
"""
objects[12] = obj(12, b"<< /Type /Page /Parent 2 0 R /Resources " + RES2 +
                  b" /CropBox [60 100 540 700] /Contents 13 0 R >>")
objects[13] = obj(13, stream(b"", c2))

# 第 3 页：UserUnit 2（MediaBox 300x200 -> 600x400 pt）
c3 = b"""
q 0.98 0.96 0.92 rg 0 0 300 200 re f Q
q 0.2 0.45 0.7 rg 20 20 260 160 re f Q
BT /F1 20 Tf 1 1 1 rg 40 100 Td (UserUnit 2) Tj ET
"""
objects[14] = obj(14, b"<< /Type /Page /Parent 2 0 R /Resources " + RES2 +
                  b" /MediaBox [0 0 300 200] /UserUnit 2 /Contents 15 0 R >>")
objects[15] = obj(15, stream(b"", c3))

# 16/17: 软蒙版字典（/S /Luminosity + /G 引用灰度表单）
objects[16] = obj(16, b"<< /Type /Mask /S /Luminosity /G 8 0 R >>")
objects[17] = obj(17, b"<< /Type /Mask /S /Luminosity /G 10 0 R >>")

objects[20] = obj(20, b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>")

out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
offsets = {}
for n in sorted(objects):
    offsets[n] = len(out)
    out += objects[n]

xref_at = len(out)
maxn = max(objects)
out += b"xref\n0 " + str(maxn + 1).encode() + b"\n0000000000 65535 f \n"
for n in range(1, maxn + 1):
    out += (("%010d 00000 n \n" % offsets[n]).encode() if n in offsets
            else b"0000000000 65535 f \n")
out += b"trailer\n<< /Size " + str(maxn + 1).encode() + b" /Root 1 0 R >>\nstartxref\n"
out += str(xref_at).encode() + b"\n%%EOF\n"

dst = sys.argv[1] if len(sys.argv) > 1 else "sample_alpha.pdf"
open(dst, "wb").write(bytes(out))
print("wrote", dst, len(out), "bytes")
