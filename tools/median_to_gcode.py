#!/usr/bin/env python3
"""Make Me a Hanzi medians -> G-code + preview PNG.

Data: graphics.txt from https://github.com/skishore/makemeahanzi
(Arphic Public License). Each character: strokes (outlines) + medians
(centerline polylines, 1024x1024 grid, y up, baseline offset ~124).
"""
import json
import sys
from PIL import Image, ImageDraw

DATA = "/home/hatch/workspace/writing_machine/fontdata/graphics.txt"
GRID = 1024.0
Y_OFFSET = 124.0  # medians y range approx [-124, 900]


def load_chars(wanted):
    chars = {}
    with open(DATA, encoding="utf-8") as f:
        for line in f:
            # cheap pre-filter before json parsing the whole 30MB file
            if not any(f'"character":"{c}"' in line for c in wanted):
                continue
            obj = json.loads(line)
            if obj["character"] in wanted:
                chars[obj["character"]] = obj["medians"]
            if len(chars) == len(wanted):
                break
    return chars


def char_strokes_mm(medians, size_mm):
    """Yield strokes as lists of (x_mm, y_mm), origin at char lower-left, y up."""
    scale = size_mm / GRID
    for stroke in medians:
        pts = [(x * scale, (y + Y_OFFSET) * scale) for x, y in stroke]
        yield pts


def layout(text, size_mm=20.0, gap_mm=4.0):
    """Return list of strokes in page coords (mm), one line, y up."""
    chars = load_chars(set(text))
    missing = [c for c in text if c not in chars]
    if missing:
        print("missing chars:", missing, file=sys.stderr)
    strokes = []
    x_cursor = 0.0
    for c in text:
        if c not in chars:
            x_cursor += size_mm + gap_mm
            continue
        for pts in char_strokes_mm(chars[c], size_mm):
            strokes.append([(x + x_cursor, y) for x, y in pts])
        x_cursor += size_mm + gap_mm
    return strokes


def to_gcode(strokes, pen_up_z=5.0, pen_down_z=0.0,
             travel_feed=3000, write_feed=1200):
    lines = [
        "; generated from Make Me a Hanzi medians (Arphic Public License)",
        "G21 ; mm",
        "G90 ; absolute",
        f"G0 Z{pen_up_z:.1f}",
    ]
    for pts in strokes:
        x0, y0 = pts[0]
        lines.append(f"G0 X{x0:.2f} Y{y0:.2f} F{travel_feed}")
        lines.append(f"G1 Z{pen_down_z:.1f} F600")
        for x, y in pts[1:]:
            lines.append(f"G1 X{x:.2f} Y{y:.2f} F{write_feed}")
        lines.append(f"G0 Z{pen_up_z:.1f}")
    lines += ["G0 X0 Y0", "M2"]
    return "\n".join(lines) + "\n"


def render_preview(strokes, path, px_per_mm=12, margin_mm=6):
    max_x = max(x for pts in strokes for x, _ in pts)
    max_y = max(y for pts in strokes for _, y in pts)
    w = int((max_x + 2 * margin_mm) * px_per_mm)
    h = int((max_y + 2 * margin_mm) * px_per_mm)
    img = Image.new("RGB", (w, h), "white")
    d = ImageDraw.Draw(img)
    for pts in strokes:
        pix = [((x + margin_mm) * px_per_mm,
                h - (y + margin_mm) * px_per_mm) for x, y in pts]
        d.line(pix, fill=(30, 30, 30), width=3, joint="curve")
        # mark pen-down point of each stroke
        d.ellipse([pix[0][0] - 3, pix[0][1] - 3, pix[0][0] + 3, pix[0][1] + 3],
                  fill=(200, 40, 40))
    img.save(path)
    return path


if __name__ == "__main__":
    text = sys.argv[1] if len(sys.argv) > 1 else "老老鼠大将军"
    strokes = layout(text)
    gcode = to_gcode(strokes)
    out_nc = "/home/hatch/workspace/writing_machine/sample.nc"
    out_png = "/home/hatch/workspace/writing_machine/preview.png"
    with open(out_nc, "w", encoding="utf-8") as f:
        f.write(gcode)
    render_preview(strokes, out_png)
    print(f"text={text} strokes={len(strokes)} "
          f"gcode_lines={gcode.count(chr(10))}")
    print(out_nc)
    print(out_png)
