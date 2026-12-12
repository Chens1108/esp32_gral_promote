#!/usr/bin/env python3
"""Build compact builtin font for ESP32 Flash (SPIFFS).

Source: fontdata/medians/*.json (Make Me a Hanzi medians, Arphic
Public License) + fontdata/latin.json (Hershey Simplex, public
domain). Output: Grbl_Esp32/data/font.bin.gz

Format (before gzip):
  magic "WMF1", u8 scale, i16 y_offset, u32 hanzi_count,
  u16 latin_count
  hanzi entries sorted by codepoint:
    varint cp_delta, varint stroke_count,
    per stroke: varint pt_count, delta zigzag varints (x,y)
    coords quantized: qx=round(x/scale), qy=round((y-y_offset)/scale)
    strokes simplified with Douglas-Peucker eps=16 (1024 grid)
  latin entries sorted by codepoint:
    varint cp_delta, varint width_milli, varint stroke_count,
    per stroke: varint pt_count, delta zigzag varints
    coords quantized x1000 (normalized Hershey coords)
"""
import json, glob, gzip, math, struct, os

SCALE = 6
Y_OFFSET = -100
EPS = 16

def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F; n >>= 7
        if n: out.append(b | 0x80)
        else: out.append(b); break
    return bytes(out)

def zz(n):
    return (n << 1) if n >= 0 else ((-n << 1) - 1)

def dp(pts, eps):
    if len(pts) <= 2: return pts
    (x1, y1), (x2, y2) = pts[0], pts[-1]
    dx, dy = x2 - x1, y2 - y1
    L = math.hypot(dx, dy) or 1
    dmax, idx = 0, 0
    for i, (x, y) in enumerate(pts):
        d = abs(dy * x - dx * y + x2 * y1 - y2 * x1) / L
        if d > dmax: dmax, idx = d, i
    if dmax > eps:
        return dp(pts[:idx + 1], eps)[:-1] + dp(pts[idx:], eps)
    return [pts[0], pts[-1]]

def encode_strokes(data, strokes, quantize):
    data += varint(len(strokes))
    for st in strokes:
        q = [quantize(x, y) for x, y in st]
        q = [p for i, p in enumerate(q) if i == 0 or p != q[i - 1]]
        data += varint(len(q))
        px = py = 0
        for x, y in q:
            data += varint(zz(x - px)); data += varint(zz(y - py))
            px, py = x, y

root = os.path.join(os.path.dirname(__file__), "..")
chars = []
for f in sorted(glob.glob(os.path.join(root, "fontdata/medians/*.json"))):
    for ch, st in json.load(open(f, encoding="utf-8")).items():
        chars.append((ord(ch), st))
chars.sort()
latin = json.load(open(os.path.join(root, "fontdata/latin.json"), encoding="utf-8"))
latin_items = sorted(latin.items(), key=lambda kv: ord(kv[0]))

data = bytearray()
data += b"WMF1"
data += struct.pack("<BhIH", SCALE, Y_OFFSET, len(chars), len(latin_items))
prev = 0
for cp, strokes in chars:
    data += varint(cp - prev); prev = cp
    simplified = [dp(st, EPS) for st in strokes]
    encode_strokes(data, simplified,
                   lambda x, y: (round(x / SCALE), round((y - Y_OFFSET) / SCALE)))
prev = 0
for ch, g in latin_items:
    cp = ord(ch)
    data += varint(cp - prev); prev = cp
    data += varint(round(g["o"] * 1000))
    encode_strokes(data, g["s"],
                   lambda x, y: (round(x * 1000), round(y * 1000)))

out = os.path.join(root, "Grbl_Esp32/data/font.bin.gz")
gz = gzip.compress(bytes(data), 9)
open(out, "wb").write(gz)
print(f"hanzi={len(chars)} latin={len(latin_items)} raw={len(data)} gz={len(gz)} -> {out}")
