# -*- coding: utf-8 -*-
# 生成混合模式测试 PDF：16 种 /BM 各一格 + 2 格「透明度 × 混合」，同时输出期望颜色
import zlib, sys, json

def obj(n, body):
    return f"{n} 0 obj\n".encode() + body + b"\nendobj\n"

def stream(dict_extra, data, compress=False):
    if dict_extra.startswith(b"<<"):
        dict_extra = dict_extra[2:]
    if compress:
        data = zlib.compress(data)
        dict_extra += b" /Filter /FlateDecode"
    return b"<< " + dict_extra + b" /Length " + str(len(data)).encode() + b" >>\nstream\n" + data + b"\nendstream"

MODES = ["Normal", "Multiply", "Screen", "Overlay", "Darken", "Lighten", "ColorDodge",
         "ColorBurn", "HardLight", "SoftLight", "Difference", "Exclusion", "Hue",
         "Saturation", "Color", "Luminosity"]

# 背衬色 / 源色（0..1）
CB = (0.25, 0.50, 0.75)
CS = (0.75, 0.50, 0.25)

def lum(r, g, b):
    return 0.3 * r + 0.59 * g + 0.11 * b

def clip_color(c):
    r, g, b = c
    l = lum(r, g, b)
    n = min(r, g, b)
    x = max(r, g, b)
    if n < 0:
        d = l - n
        r, g, b = (l + (v - l) * l / d for v in (r, g, b)) if d > 1e-9 else (l, l, l)
    if x > 1:
        d = x - l
        r, g, b = (l + (v - l) * (1 - l) / d for v in (r, g, b)) if d > 1e-9 else (l, l, l)
    return (r, g, b)

def set_lum(c, l):
    d = l - lum(*c)
    return clip_color(tuple(v + d for v in c))

def sat(c):
    return max(c) - min(c)

def set_sat2(c, s):
    r, g, b = c
    idx = sorted(range(3), key=lambda i: c[i])
    mn, md, mx = idx[0], idx[1], idx[2]
    out = [0.0, 0.0, 0.0]
    if c[mx] > c[mn]:
        out[md] = (c[md] - c[mn]) * s / (c[mx] - c[mn])
        out[mx] = s
    out[mn] = 0.0
    return tuple(out)

def blend(mode, cb, cs):
    if mode == "Normal":
        return cs
    if mode == "Multiply":
        return tuple(b * s for b, s in zip(cb, cs))
    if mode == "Screen":
        return tuple(b + s - b * s for b, s in zip(cb, cs))
    if mode == "Overlay":
        return tuple(2 * b * s if b <= 0.5 else 1 - 2 * (1 - b) * (1 - s) for b, s in zip(cb, cs))
    if mode == "Darken":
        return tuple(min(b, s) for b, s in zip(cb, cs))
    if mode == "Lighten":
        return tuple(max(b, s) for b, s in zip(cb, cs))
    if mode == "ColorDodge":
        out = []
        for b, s in zip(cb, cs):
            out.append(0.0 if b <= 0 else (1.0 if s >= 1 else min(1.0, b / (1 - s))))
        return tuple(out)
    if mode == "ColorBurn":
        out = []
        for b, s in zip(cb, cs):
            out.append(1.0 if b >= 1 else (0.0 if s <= 0 else 1 - min(1.0, (1 - b) / s)))
        return tuple(out)
    if mode == "HardLight":
        return tuple(2 * b * s if s <= 0.5 else 1 - 2 * (1 - b) * (1 - s) for b, s in zip(cb, cs))
    if mode == "SoftLight":
        out = []
        for b, s in zip(cb, cs):
            if s <= 0.5:
                out.append(b - (1 - 2 * s) * b * (1 - b))
            else:
                d = ((16 * b - 12) * b + 4) * b if b <= 0.25 else b ** 0.5
                out.append(b + (2 * s - 1) * (d - b))
        return tuple(out)
    if mode == "Difference":
        return tuple(abs(b - s) for b, s in zip(cb, cs))
    if mode == "Exclusion":
        return tuple(b + s - 2 * b * s for b, s in zip(cb, cs))
    if mode == "Hue":
        return set_lum(set_sat2(cs, sat(cb)), lum(*cb))
    if mode == "Saturation":
        return set_lum(set_sat2(cb, sat(cs)), lum(*cb))
    if mode == "Color":
        return set_lum(cs, lum(*cb))
    if mode == "Luminosity":
        return set_lum(cb, lum(*cs))
    raise ValueError(mode)

objects = {}
objects[1] = obj(1, b"<< /Type /Catalog /Pages 2 0 R >>")

# ExtGState：每格一个单独命名，干净
gs_names = {}
nid = 30
for m in MODES:
    objects[nid] = obj(nid, ("<< /BM /%s >>" % m).encode())
    gs_names[m] = nid
    nid += 1
objects[nid] = obj(nid, b"<< /BM /Multiply /ca 0.6 >>")
gs_alpha_mul = nid
nid += 1
objects[nid] = obj(nid, b"<< /BM /Screen /ca 0.6 >>")
gs_alpha_scr = nid

PAGE_W, PAGE_H = 620, 800
CELL_W, CELL_H = 140, 132
cols, rows = 4, 4
x0, y0 = 20, 60

content = bytearray(b"q 1 1 1 rg 0 0 620 800 re f Q\n")
content += b"BT /F1 18 Tf 0.1 0.1 0.15 rg 20 770 Td (Blend Modes /BM) Tj ET\n"

expected = {}
for i, mode in enumerate(MODES):
    cx = x0 + (i % cols) * (CELL_W + 6)
    cy = y0 + (rows - 1 - i // cols) * (CELL_H + 8) + 40
    # 背景（背衬）
    content += ("q %.4f %.4f %.4f rg %d %d %d %d re f Q\n" %
                (CB[0], CB[1], CB[2], cx, cy + 24, CELL_W, CELL_H - 30)).encode()
    # 叠加源色，带混合模式
    content += ("q /GS%d gs %.4f %.4f %.4f rg %d %d %d %d re f Q\n" %
                (gs_names[mode], CS[0], CS[1], CS[2], cx + 20, cy + 40, CELL_W - 40,
                 CELL_H - 60)).encode()
    content += ("BT /F1 8 Tf 0.15 0.15 0.2 rg %d %d Td (%s) Tj ET\n" %
                (cx + 4, cy + 8, mode)).encode()
    # 取样点：叠加层中心
    px, py = cx + CELL_W // 2, cy + 40 + (CELL_H - 60) // 2
    r, g, b = blend(mode, CB, CS)
    expected[mode] = {"page": [px, py], "rgb": [round(v * 255) for v in (r, g, b)]}

# 两格「透明度 × 混合」：ca 0.6
ry = 20
for name, gsid, mode in (("Multiply+ca0.6", gs_alpha_mul, "Multiply"),
                         ("Screen+ca0.6", gs_alpha_scr, "Screen")):
    idx = 0 if mode == "Multiply" else 1
    cx = x0 + idx * (CELL_W + 6)
    content += ("q %.4f %.4f %.4f rg %d %d %d %d re f Q\n" %
                (CB[0], CB[1], CB[2], cx, ry, CELL_W, 56)).encode()
    content += ("q /GS%d gs %.4f %.4f %.4f rg %d %d %d %d re f Q\n" %
                (gsid, CS[0], CS[1], CS[2], cx + 30, ry + 8, CELL_W - 60, 40)).encode()
    content += ("BT /F1 8 Tf 0.15 0.15 0.2 rg %d %d Td (%s) Tj ET\n" %
                (cx + 4, ry + 44, name)).encode()
    px, py = cx + CELL_W // 2, ry + 8 + 20
    r, g, b = blend(mode, CB, CS)
    a = 0.6
    rr = a * r + (1 - a) * CB[0]
    gg = a * g + (1 - a) * CB[1]
    bb = a * b + (1 - a) * CB[2]
    expected[name] = {"page": [px, py], "rgb": [round(v * 255) for v in (rr, gg, bb)]}

objects[3] = obj(3, b"<< /Type /Page /Parent 2 0 R /Resources << /Font << /F1 20 0 R >> /ExtGState << " +
                 b" ".join(("/GS%d %d 0 R" % (v, v)).encode() for v in gs_names.values()) +
                 (" /GS%d %d 0 R /GS%d %d 0 R >> >>" % (gs_alpha_mul, gs_alpha_mul, gs_alpha_scr,
                                                         gs_alpha_scr)).encode() +
                 b" /Contents 4 0 R >>")
objects[4] = obj(4, stream(b"", bytes(content)))
objects[2] = obj(2, b"<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 620 800] >>")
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
    out += (("%010d 00000 n \n" % offsets[n]).encode() if n in offsets else b"0000000000 65535 f \n")
out += b"trailer\n<< /Size " + str(maxn + 1).encode() + b" /Root 1 0 R >>\nstartxref\n"
out += str(xref_at).encode() + b"\n%%EOF\n"

dst = sys.argv[1] if len(sys.argv) > 1 else "sample_blend.pdf"
open(dst, "wb").write(bytes(out))
json.dump({"page": [PAGE_W, PAGE_H], "expected": expected}, open(dst + ".json", "w"), indent=1)
print("wrote", dst, len(out), "bytes; expected ->", dst + ".json")
