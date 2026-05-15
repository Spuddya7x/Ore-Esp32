"""
Preview the ORE logo as drawn by drawOreLogo() in esp32-ore-display.ino.

Mirrors the C++ algorithm exactly: same offsets, same fill colors, same
ordering of bar / ring / outline, so what you see here is what the ESP32
will render at the actual on-device pixel sizes.
"""

from PIL import Image, ImageDraw

# RGB565 colours used in the sketch, converted to RGB888 for preview.
def rgb565_to_rgb(c):
    r = ((c >> 11) & 0x1F) * 255 // 31
    g = ((c >>  5) & 0x3F) * 255 // 63
    b = ( c        & 0x1F) * 255 // 31
    return (r, g, b)

COL_BG    = rgb565_to_rgb(0x0000)     # black
COL_TEXT  = rgb565_to_rgb(0xFFFF)     # white (ORE mark colour)

# ---- Drawing primitives (TFT_eSPI -> PIL equivalents) ----

def fill_circle(d, cx, cy, r, col):
    if r < 0: return
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=col)

def draw_circle(d, cx, cy, r, col):
    if r < 0: return
    d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=col)

def fill_triangle(d, x0, y0, x1, y1, x2, y2, col):
    d.polygon([(x0, y0), (x1, y1), (x2, y2)], fill=col)

# ---- drawOreLogo (line-for-line port) ----

def draw_ore_logo(d, cx, cy, s, fill_col, edge_col):
    stroke_t = int(s * 0.30 + 0.5)
    if stroke_t < 2: stroke_t = 2
    if stroke_t > s: stroke_t = s

    stub = int(s * 0.15 + 0.5)
    if stub < 1: stub = 1

    fill_circle(d, cx, cy, s, fill_col)
    if s - stroke_t > 0:
        fill_circle(d, cx, cy, s - stroke_t, COL_BG)

    reach = s + stub
    ex = int(reach * 0.7071 + 0.5)
    hx = int(0.7071 * (stroke_t * 0.5) + 0.5)
    if hx < 1: hx = 1
    hy = hx

    ax, ay = cx + ex, cy - ex
    bx, by = cx - ex, cy + ex

    v0 = (ax - hx, ay - hy)
    v1 = (ax + hx, ay + hy)
    v2 = (bx + hx, by + hy)
    v3 = (bx - hx, by - hy)
    fill_triangle(d, *v0, *v1, *v2, fill_col)
    fill_triangle(d, *v0, *v2, *v3, fill_col)

    if s - stroke_t > 0:
        fill_circle(d, cx, cy, s - stroke_t, COL_BG)

    draw_circle(d, cx, cy, s, edge_col)


# ---- Render a comparison sheet at every size the sketch calls drawOreLogo ----

CALL_SITES = [
    # (radius_s, where_used)
    ( 4, "stats card mini"),
    ( 5, "portfolio row mini"),
    ( 7, "header logo"),
    (18, "highlight 'not found' watermark"),
    (22, "splash screen"),
    (24, "highlight big"),
]

PAD          = 12
ZOOM         = 8                # each device pixel -> 8x8 preview pixel
LABEL_BAND_H = 18

def render_one(s):
    canvas_dev = (s * 2 + PAD * 2)
    img = Image.new("RGB", (canvas_dev, canvas_dev), COL_BG)
    d = ImageDraw.Draw(img)
    draw_ore_logo(d, canvas_dev // 2, canvas_dev // 2, s, COL_TEXT, COL_TEXT)
    return img.resize((canvas_dev * ZOOM, canvas_dev * ZOOM), Image.NEAREST)

def main():
    tiles = [(s, label, render_one(s)) for s, label in CALL_SITES]

    # Simple horizontal strip with each tile labelled below.
    tile_w = max(t[2].width for t in tiles)
    tile_h = max(t[2].height for t in tiles)
    sheet_w = sum(t[2].width for t in tiles) + PAD * (len(tiles) + 1)
    sheet_h = tile_h + LABEL_BAND_H * 4 + PAD * 2

    sheet = Image.new("RGB", (sheet_w, sheet_h), (20, 20, 26))
    d = ImageDraw.Draw(sheet)

    x = PAD
    for s, label, tile in tiles:
        sheet.paste(tile, (x, PAD))
        d.text((x + 4, PAD + tile.height + 4), f"s={s}  ({s*2+1}px)", fill=(220, 220, 220))
        d.text((x + 4, PAD + tile.height + 18), label, fill=(170, 170, 170))
        d.text((x + 4, PAD + tile.height + 32), f"zoom {ZOOM}x", fill=(120, 120, 120))
        x += tile.width + PAD

    out_path = "ore_logo_preview.png"
    sheet.save(out_path)
    print(f"Wrote {out_path}  ({sheet.width}x{sheet.height})")

if __name__ == "__main__":
    main()
