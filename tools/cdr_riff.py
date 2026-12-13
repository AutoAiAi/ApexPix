#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cdr_riff.py -- CDR RIFF structure walker (X4+ ZIP container aware).

Prints the record tree of the main riffData.cdr, with chunk redirection
(X6+: records whose length==0x10 point into content/data/<n> streams,
streamNumber==0xffffffff means inline-after-header) fully resolved.
Interprets loda/trfd/spnd/spid/bbox/fild/mcfg/flgs/vrsn.

usage: python cdr_riff.py <file.cdr> [maxdepth] [--only clpt,vect,...]
"""
import zipfile, struct, sys, zlib

def fourcc(v):
    return v.to_bytes(4, 'little').decode('latin1')

class Ctx:
    pass

def load(path):
    ctx = Ctx()
    try:
        z = zipfile.ZipFile(path)
    except zipfile.BadZipFile:
        z = None  # 老版（X3 及以前）是裸 RIFF，不是 ZIP 容器
    names = z.namelist() if z else []
    ctx.zipnames = names
    main = None
    for cand in ("content/riffData.cdr", "content/root.dat"):
        if cand in names:
            main = z.read(cand)
            break
    if main is None:
        main = open(path, 'rb').read()
    ctx.main = main
    ctx.streams = []
    if z and "content/dataFileList.dat" in names:
        lst = z.read("content/dataFileList.dat").decode('latin1')
        files = [s for s in lst.split('\n') if s.strip()]
        for i, f in enumerate(files):
            n = "content/data/" + f.strip()
            ctx.streams.append(z.read(n) if n in names else b'')
    return ctx

def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def s32(b, o): return struct.unpack_from('<i', b, o)[0]
def dbl(b, o): return struct.unpack_from('<d', b, o)[0]
def coord(b, o): return s32(b, o) / 254000.0

def char_version(ch):
    if ch.isdigit():
        return 100 * (ord(ch) - 0x30)
    if 'A' <= ch <= 'Z':
        return 100 * (ord(ch) - 0x37)
    return 0

def parse_loda(data, version, out, indent):
    if len(data) < 20:
        out.append(indent + "loda: short(%d)" % len(data)); return
    numOfArgs = u32(data, 4)
    startOfArgs = u32(data, 8)
    startOfTypes = u32(data, 12)
    chunkType = u32(data, 16)
    out.append(indent + "loda: chunkType=0x%x numArgs=%d chunkLen=%d" % (chunkType, numOfArgs, u32(data, 0)))
    if numOfArgs > 64 or startOfArgs >= len(data) or startOfTypes >= len(data):
        out.append(indent + "loda: bad header"); return
    offs = [u32(data, startOfArgs + 4*i) for i in range(numOfArgs)]
    typs = [u32(data, startOfTypes + 4*i) for i in range(numOfArgs)]
    names = {0x1e:'coords',0x14:'fill',0x0a:'outl',0xc8:'style',0x2af8:'polytrafo',
             0x1f40:'opacity',0x64:'trfd16',0x4aba:'pagesize'}
    for i in range(numOfArgs):
        o = offs[i]; t = typs[i]
        info = ""
        if t == 0x14 and o + 4 <= len(data):
            info = " fillId=%d" % u32(data, o)
        elif t == 0x0a and o + 4 <= len(data):
            info = " outlId=%d" % u32(data, o)
        elif t == 0xc8 and o + 4 <= len(data):
            info = " styleId=%d" % u32(data, o)
        elif t == 0x1e:
            info = " [" + data[o:o+16].hex() + "]"
        elif t == 0x1f40 and o + 8 <= len(data):
            ln = u32(data, o+4)
            info = " a=%d len=%d json=%s" % (u32(data, o), ln,
                    data[o+8:min(o+8+ln, len(data))].decode('latin1', 'replace')[:400])
        out.append("%s  arg[%d] type=0x%-6x %-9s off=%d%s" % (indent, i, t, names.get(t, '?'), o, info))

def parse_trfd(data, version, out, indent):
    if len(data) < 16:
        out.append(indent + "trfd: short(%d)" % len(data)); return
    numOfArgs = u32(data, 4)
    startOfArgs = u32(data, 8)
    if numOfArgs > 32 or startOfArgs >= len(data):
        out.append(indent + "trfd: bad"); return
    offs = [u32(data, startOfArgs + 4*i) for i in range(numOfArgs)]
    for i, o in enumerate(offs):
        if o >= len(data): continue
        skip = 8 if version >= 1300 else 0
        t = u16(data, o + skip) if o + skip + 2 <= len(data) else 0
        if t == 0x08 and o + skip + 8 + 48 <= len(data):
            base = o + skip + 8
            v0 = dbl(data, base); v1 = dbl(data, base+8)
            x0 = dbl(data, base+16)/254000.0
            v3 = dbl(data, base+24); v4 = dbl(data, base+32)
            y0 = dbl(data, base+40)/254000.0
            out.append("%s  trafo[%d]: %.4f %.4f dx=%.4f | %.4f %.4f dy=%.4f" % (indent, i, v0, v1, x0, v3, v4, y0))
        else:
            out.append("%s  arg[%d] off=%d type=0x%x" % (indent, i, o, t))

def parse_fild(data, version, out, indent):
    if len(data) < 6: return
    fillId = u32(data, 0)
    p = 8 if version >= 1300 else 4
    if p + 2 > len(data): return
    ft = u16(data, p)
    out.append(indent + "fild: id=%d fillType=%d" % (fillId, ft))

def walk(ctx, off, end, blockLengths, version, level, maxlevel, out, counts, only=None):
    b = ctx.main
    p = off
    while p + 8 <= end:
        while p < end and b[p] == 0:
            p += 1
        if p + 8 > end:
            break
        recStart = p
        fc = u32(b, p); length = u32(b, p+4)
        if blockLengths and length < len(blockLengths):
            length = blockLengths[length]
        fs = fourcc(fc)
        isList = fs in ("RIFF", "LIST")
        redirected = False
        payload = b''
        note = ""
        if isList:
            listType = fourcc(u32(b, p+8))
            payload = b[recStart+12:recStart+8+length]
            lt = listType
            if lt[:3].lower() == 'cdr':
                version = char_version(lt[3])
            if lt == 'cmpr':
                # compressed list
                cmprsize = u32(b, recStart+12)
                sig = b[recStart+28:recStart+36]
                comp = b[recStart+36:recStart+36+cmprsize]
                try:
                    payload = zlib.decompress(comp)
                    blocks = b''
                    blkStart = recStart + 36 + cmprsize
                    blkLen = (recStart + 8 + length) - blkStart
                    if blkLen > 0:
                        blocks = zlib.decompress(b[blkStart:recStart+8+length])
                    bl = [u32(blocks, i*4) for i in range(len(blocks)//4)]
                    out.append("%sLIST[cmpr] len=%d cmpr=%d %s" % ("  "*level, length, cmprsize, sig.hex()))
                    counts['cmpr'] = counts.get('cmpr', 0) + 1
                    if level < maxlevel:
                        walk(ctx, 0, len(payload), bl, version, level+1, maxlevel, out, counts, only)
                    p = recStart + 8 + length
                    continue
                except Exception as e:
                    out.append("%sLIST[cmpr] FAILED %s" % ("  "*level, e))
                    p = recStart + 8 + length
                    continue
            if lt == 'stlt' and version >= 700:
                # parsed as record 'stlt'
                isList = False
                fs = 'stlt'
                payload = b[recStart+12:recStart+8+length]
                note = "stlt-list"
                p = recStart + 8 + length
            else:
                out.append("%sLIST[%s] len=%d" % ("  "*level, listType, length))
                counts['LIST:' + listType] = counts.get('LIST:' + listType, 0) + 1
                if level < maxlevel and (only is None or listType in only):
                    walk(ctx, recStart+12, recStart+8+length, blockLengths, version,
                         level+1, maxlevel, out, counts, only)
                p = recStart + 8 + length
                continue
        else:
            if version >= 1600 and length == 0x10:
                streamNumber = u32(b, p+8)
                realLen = u32(b, p+12)
                streamOff = u32(b, p+16)
                redirected = True
                if streamNumber == 0xffffffff:
                    # inline: data starts at recStart+16 (streamOff field not read)
                    payload = b[recStart+16:recStart+16+realLen]
                    note = "inline len=%d" % realLen
                elif streamNumber < len(ctx.streams):
                    src = ctx.streams[streamNumber]
                    payload = src[streamOff:streamOff+realLen]
                    note = "->st%d@0x%x len=%d" % (streamNumber, streamOff, realLen)
                else:
                    note = "->st%d(OOB)" % streamNumber
                p = recStart + 24  # fixed advance; zero-skip handles padding
            else:
                payload = b[recStart+8:recStart+8+length]
                p = recStart + 8 + length
        counts[fs] = counts.get(fs, 0) + 1
        out.append("%s%s len=%d %s" % ("  "*level, fs, length, note))
        if only is not None and fs not in only and fs not in ('loda','lobj'):
            pass
        if fs in ('loda', 'lobj'):
            parse_loda(payload, version, out, "  "*level)
        elif fs == 'trfd':
            parse_trfd(payload, version, out, "  "*level)
        elif fs == 'fild' or fs == 'fill':
            parse_fild(payload, version, out, "  "*level)
        elif fs == 'spnd' and len(payload) >= 4:
            out.append("  "*level + "  spnd=%d" % u32(payload, 0))
        elif fs == 'usdn' and len(payload) >= 4:
            out.append("  "*level + "  usdn=0x%08x (%d)" % (u32(payload, 0), u32(payload, 0)))
        elif fs == 'spid' and len(payload) >= 4:
            out.append("  "*level + "  spid=%d" % u32(payload, 0))
        elif fs == 'bbox' and len(payload) >= 16:
            out.append("  "*level + "  bbox=(%.3f,%.3f)-(%.3f,%.3f)" % (coord(payload,0), coord(payload,4), coord(payload,8), coord(payload,12)))
        elif fs == 'flgs' and len(payload) >= 4:
            out.append("  "*level + "  flags=0x%08x" % u32(payload, 0))
        elif fs == 'vrsn' and len(payload) >= 2:
            out.append("  "*level + "  version=%d" % u16(payload, 0))
            version = u16(payload, 0)
        elif fs == 'mcfg' and len(payload) >= 8:
            out.append("  "*level + "  page=%.2f x %.2f in" % (coord(payload,0), coord(payload,4)))
        elif fs == 'stlt':
            out.append("  "*level + "  [stlt: numRecords=%d numFills=%d]" % (u32(payload,0), u32(payload,4)))

def main():
    path = sys.argv[1]
    maxlevel = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else 40
    only = None
    for a in sys.argv[3:]:
        if a.startswith('--only='):
            only = set(a.split('=')[1].split(','))
    ctx = load(path)
    print("zip entries: %d, data streams: %d" % (len(ctx.zipnames), len(ctx.streams)))
    for i, s in enumerate(ctx.streams):
        print("  st%d: %d bytes" % (i, len(s)))
    out = []
    counts = {}
    walk(ctx, 0, len(ctx.main), [], 0, 0, maxlevel, out, counts, only)
    print("\n".join(out))
    print("\n== fourcc counts ==")
    for k in sorted(counts, key=lambda k: -counts[k]):
        print("  %s: %d" % (k, counts[k]))

if __name__ == '__main__':
    main()
