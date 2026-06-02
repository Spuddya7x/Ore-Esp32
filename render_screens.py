"""
Render mock screenshots of each on-device screen at 1:1 pixel scale.

Mirrors the layout, colours and primitives from esp32-ore-display.ino so the
output closely matches what the device shows. Fonts are TTF substitutes
(TFT_eSPI uses its own bitmap fonts), so individual glyphs may differ slightly
from the device — overall composition is faithful.

Outputs into ./screenshots/ :
  <name>.png         native 320x170
  <name>@4x.png      4x nearest-neighbour upscale (1280x680)

Edit the MOCK_* values at the top of this file to change displayed numbers.
"""

from pathlib import Path
from PIL import Image, ImageDraw, ImageFont
import argparse
import json
import math
import urllib.request

# ============================================================================
# Mock data — tweak these to change what the screenshots show
# ============================================================================

MOCK_STATS = {
    "rounds_played": 61,
    "rounds_won": 15,
    "win_rate": 24.6,
    "total_ore_earned": 370.8,      # ORE
    "cost_per_ore_sol": 0.0123,     # SOL per ORE
}

MOCK_PRICE = {
    "ore_usd": 0.05,
    "sol_usd": 145.30,
    "change_24h": 3.42,             # percent
}

MOCK_PORTFOLIO = {
    # Only the 24h ORE-earned delta is a free input — usd_value and
    # delta_24h_usd are derived from MOCK_STATS["total_ore_earned"] * ore_usd
    # at render time (same formula as the firmware).
    "ore_24h": 5.24,
}

MOCK_TREASURY_ORE = 370.8           # current motherlode pool size, ORE

MOCK_MOTHERLODE = {                 # last motherlode win (ORE summed across all
    "round_id": 44985,              # tracked wallets that won that same round)
    "ore_earned": 12.45,
    "rounds_ago": 30,
    "winners": 2,                   # how many wallets won it (>1 shows a badge)
}

MOCK_TOPMINER = {                   # most-recent top-miner win across all wallets
    "round_id": 44960,
    "ore_earned": 1.00,
    "rounds_ago": 55,
    "winners": 1,
}

MOCK_AP_SSID = "ORE-Display-AB12"
MOCK_AP_IP   = "192.168.4.1"

ORE_ROUND_SECONDS = 80

# ============================================================================
# Constants from config.h / esp32-ore-display.ino
# ============================================================================

SCREEN_W, SCREEN_H = 320, 170
HEADER_H, FOOTER_H = 26, 22

OUT_DIR = Path("screenshots")
OUT_DIR.mkdir(exist_ok=True)


def rgb565_to_rgb(c):
    r = ((c >> 11) & 0x1F) * 255 // 31
    g = ((c >>  5) & 0x3F) * 255 // 63
    b = ( c        & 0x1F) * 255 // 31
    return (r, g, b)


COL_BG         = rgb565_to_rgb(0x0000)
COL_PANEL      = rgb565_to_rgb(0x10A2)
COL_PANEL_HI   = rgb565_to_rgb(0x1944)
COL_BORDER     = rgb565_to_rgb(0x3186)
COL_DIVIDER    = rgb565_to_rgb(0x18C3)
COL_TEXT       = rgb565_to_rgb(0xFFFF)
COL_TEXT_DIM   = rgb565_to_rgb(0xBDF7)
COL_TEXT_MUTED = rgb565_to_rgb(0x73AE)
COL_TEXT_LABEL = rgb565_to_rgb(0x528A)
COL_GOLD       = rgb565_to_rgb(0xFEA0)
COL_GOLD_DIM   = rgb565_to_rgb(0x8200)
COL_AMBER      = rgb565_to_rgb(0xFD20)
COL_GREEN      = rgb565_to_rgb(0x07E6)
COL_RED        = rgb565_to_rgb(0xFA28)
COL_CYAN       = rgb565_to_rgb(0x07FF)
COL_ORANGE     = rgb565_to_rgb(0xFCC0)


def alpha_blend(alpha, fg, bg):
    """Mirror of TFT_eSPI's alphaBlend: alpha in 0..255 (255 = full fg)."""
    return tuple(int((alpha * f + (255 - alpha) * b) / 255) for f, b in zip(fg, bg))


# ============================================================================
# Font loading — TTF substitutes for TFT_eSPI's bitmap fonts
# ============================================================================

_FONT_CACHE = {}

def load_font(size, bold=False):
    key = (size, bold)
    if key in _FONT_CACHE:
        return _FONT_CACHE[key]
    candidates = [
        "C:/Windows/Fonts/arialbd.ttf" if bold else "C:/Windows/Fonts/arial.ttf",
        "C:/Windows/Fonts/consola.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold else
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
    ]
    for path in candidates:
        try:
            f = ImageFont.truetype(path, size)
            _FONT_CACHE[key] = f
            return f
        except (OSError, IOError):
            continue
    f = ImageFont.load_default()
    _FONT_CACHE[key] = f
    return f


# Approximate TFT_eSPI font sizes (cell-height matched, slightly tweaked for legibility)
def F(n, bold=False):
    return load_font({1: 9, 2: 13, 4: 20, 6: 34, 7: 34}[n], bold=bold)


def text_size(text, font):
    bbox = font.getbbox(text)
    return bbox[2] - bbox[0], bbox[3] - bbox[1]


def draw_text(draw, text, x, y, font, color, datum="TL"):
    """Mimic TFT_eSPI's setTextDatum + drawString anchoring."""
    tw, th = text_size(text, font)
    # TFT_eSPI baselines are tight; correct for PIL's bbox top padding.
    bbox = font.getbbox(text)
    pad_top = bbox[1]
    v, h = datum[0], datum[1]
    if   v == "T": py = y - pad_top
    elif v == "M": py = y - th // 2 - pad_top
    else:          py = y - th - pad_top      # B
    if   h == "L": px = x
    elif h == "C": px = x - tw // 2
    else:          px = x - tw                # R
    draw.text((px, py), text, font=font, fill=color)


def text_width(text, font):
    return text_size(text, font)[0]


# ============================================================================
# Drawing primitives (port of TFT_eSPI calls from the .ino)
# ============================================================================

def new_canvas():
    img = Image.new("RGB", (SCREEN_W, SCREEN_H), COL_BG)
    return img, ImageDraw.Draw(img)


def draw_grad_line(draw, x, y, w, edge_col, center_col):
    half = w // 2
    if half < 1:
        return
    for i in range(w):
        dist = abs(i - half)
        alpha = 255 - (dist * 235 // half)
        if alpha < 12:
            alpha = 12
        c = alpha_blend(alpha, center_col, edge_col)
        draw.point((x + i, y), fill=c)


def draw_ore_logo(draw, cx, cy, s, fill_col, edge_col):
    stroke_t = max(2, min(s, int(s * 0.30 + 0.5)))
    stub = max(1, int(s * 0.15 + 0.5))

    # Outer ring
    draw.ellipse((cx - s, cy - s, cx + s, cy + s), fill=fill_col)
    inner_r = s - stroke_t
    if inner_r > 0:
        draw.ellipse((cx - inner_r, cy - inner_r, cx + inner_r, cy + inner_r), fill=COL_BG)

    # Diagonal stubs (upper-right + lower-left)
    reach = s + stub
    ex = int(reach * 0.7071 + 0.5)
    hx = max(1, int(0.7071 * (stroke_t * 0.5) + 0.5))
    hy = hx
    ax, ay = cx + ex, cy - ex
    bx, by = cx - ex, cy + ex
    poly = [
        (ax - hx, ay - hy),
        (ax + hx, ay + hy),
        (bx + hx, by + hy),
        (bx - hx, by - hy),
    ]
    draw.polygon(poly, fill=fill_col)

    # Carve interior again to leave only the protruding nubs
    if inner_r > 0:
        draw.ellipse((cx - inner_r, cy - inner_r, cx + inner_r, cy + inner_r), fill=COL_BG)

    # Re-stamp outer edge
    draw.ellipse((cx - s, cy - s, cx + s, cy + s), outline=edge_col)


def draw_wifi_bars(draw, x, y, connected):
    on = COL_GREEN if connected else COL_TEXT_LABEL
    draw.rectangle((x,      y + 9, x + 1,  y + 11), fill=on)
    draw.rectangle((x + 4,  y + 6, x + 5,  y + 11), fill=on)
    draw.rectangle((x + 8,  y + 3, x + 9,  y + 11), fill=on)
    draw.rectangle((x + 12, y,     x + 13, y + 11), fill=on)


def draw_page_dots(draw, cx, cy, active, count):
    gap = 10
    total_w = (count - 1) * gap
    x0 = cx - total_w // 2
    for i in range(count):
        px = x0 + i * gap
        if i == active:
            draw.ellipse((px - 3, cy - 3, px + 3, cy + 3), fill=COL_GOLD)
            ring = alpha_blend(120, COL_GOLD, COL_BG)
            draw.ellipse((px - 4, cy - 4, px + 4, cy + 4), outline=ring)
        else:
            draw.ellipse((px - 2, cy - 2, px + 2, cy + 2), fill=(0x40, 0x40, 0x40))


def draw_card(draw, x, y, w, h, accent):
    draw.rounded_rectangle((x, y, x + w - 1, y + h - 1), radius=5, fill=COL_PANEL, outline=COL_BORDER)
    # Top accent stripe (fades at the ends)
    stripe_w = w - 28
    sx = x + 14
    half = max(1, stripe_w // 2)
    for i in range(stripe_w):
        dist = abs(i - half)
        alpha = 255 - (dist * 220 // (half + 1))
        if alpha < 30:
            alpha = 30
        c = alpha_blend(alpha, accent, COL_PANEL)
        draw.point((sx + i, y + 2), fill=c)


def draw_progress_bar(draw, x, y, w, h, pct, col):
    pct = max(0.0, min(100.0, pct))
    r = h // 2
    draw.rounded_rectangle((x, y, x + w - 1, y + h - 1), radius=r, fill=(0x18, 0x18, 0x30))
    fill_w = int((pct / 100.0) * w)
    if 0 < fill_w < h:
        fill_w = h
    if fill_w > 0:
        draw.rounded_rectangle((x, y, x + fill_w - 1, y + h - 1), radius=r, fill=col)


def draw_trend_arrow(draw, cx, cy, s, up, col):
    if up:
        draw.polygon([(cx - s, cy + s // 2), (cx + s, cy + s // 2), (cx, cy - s // 2 - 1)], fill=col)
    else:
        draw.polygon([(cx - s, cy - s // 2), (cx + s, cy - s // 2), (cx, cy + s // 2 + 1)], fill=col)


# ============================================================================
# Header / Footer / Splash
# ============================================================================

def draw_header(draw, title):
    draw_ore_logo(draw, 12, HEADER_H // 2 - 1, 7, COL_TEXT, COL_TEXT)
    draw_text(draw, title, 26, HEADER_H // 2, F(2), COL_TEXT, "ML")

    # ORE / SOL ratio pill on the right
    ratio = MOCK_PRICE["ore_usd"] / MOCK_PRICE["sol_usd"]
    tag = f"{ratio:.5f}"
    tw = text_width(tag, F(1)) + 4
    pill_x = SCREEN_W - 24 - tw - 6
    pill_y = (HEADER_H - 12) // 2 - 1
    draw.rounded_rectangle((pill_x, pill_y, pill_x + tw + 4 - 1, pill_y + 12 - 1), radius=3, outline=COL_BORDER)
    draw_text(draw, tag, pill_x + (tw + 4) // 2, pill_y + 6, F(1), COL_CYAN, "MC")

    draw_wifi_bars(draw, SCREEN_W - 18, (HEADER_H - 14) // 2 - 1, connected=True)
    draw_grad_line(draw, 0, HEADER_H - 1, SCREEN_W, COL_BG, COL_GOLD)


SCREEN_NAMES = ["STATS", "PORTFOLIO", "PRICE", "ML POOL", "MOTHERLODE", "TOP MINER"]

def draw_footer(draw, active_idx):
    y0 = SCREEN_H - FOOTER_H
    draw_grad_line(draw, 0, y0, SCREEN_W, COL_BG, COL_GOLD_DIM)
    draw_text(draw, SCREEN_NAMES[active_idx], 10, y0 + FOOTER_H // 2 + 1,
              F(2), COL_TEXT_DIM, "ML")
    draw_page_dots(draw, SCREEN_W - 36, y0 + FOOTER_H // 2 + 1,
                   active_idx, len(SCREEN_NAMES))


# ============================================================================
# Page renderers
# ============================================================================

def render_stats():
    img, d = new_canvas()
    draw_header(d, "MINER STATS")

    content_y = HEADER_H + 4
    content_h = SCREEN_H - HEADER_H - FOOTER_H - 6

    s = MOCK_STATS
    played = f"{s['rounds_played']}"
    won = f"{s['rounds_won']}"
    win_pct = f"{s['win_rate']:.1f}%"
    ore = s["total_ore_earned"]
    if ore >= 1000:   ore_buf = f"{ore:.0f}"
    elif ore >= 10:   ore_buf = f"{ore:.1f}"
    else:             ore_buf = f"{ore:.2f}"
    cost_buf = f"{s['cost_per_ore_sol']:.4f}"

    margin, gap = 6, 4
    card_w = (SCREEN_W - margin * 2 - gap) // 2
    card_h = (content_h - gap) // 2
    x1, x2 = margin, margin + card_w + gap
    y1, y2 = content_y, content_y + card_h + gap

    # PLAYED
    draw_card(d, x1, y1, card_w, card_h, COL_CYAN)
    draw_text(d, "PLAYED", x1 + card_w // 2, y1 + 7, F(2), COL_TEXT_MUTED, "TC")
    draw_text(d, played, x1 + card_w // 2, y1 + card_h // 2 + 12, F(4, bold=True), COL_CYAN, "MC")

    # WON + win-rate bar
    draw_card(d, x2, y1, card_w, card_h, COL_GREEN)
    draw_text(d, "WON", x2 + card_w // 2, y1 + 7, F(2), COL_TEXT_MUTED, "TC")
    draw_text(d, won, x2 + card_w // 2, y1 + card_h // 2 + 2, F(4, bold=True), COL_GREEN, "MC")
    draw_text(d, win_pct, x2 + 10, y1 + card_h - 2, F(2), COL_TEXT_DIM, "BL")
    bar_x = x2 + 10 + text_width(win_pct, F(2)) + 6
    bar_w = card_w - 24 - text_width(win_pct, F(2))
    draw_progress_bar(d, bar_x, y1 + card_h - 9, bar_w, 4, s["win_rate"], COL_GREEN)

    # ORE HELD
    draw_card(d, x1, y2, card_w, card_h, COL_GOLD)
    draw_text(d, "ORE HELD", x1 + card_w // 2, y2 + 7, F(2), COL_TEXT_MUTED, "TC")
    draw_text(d, ore_buf, x1 + card_w // 2, y2 + card_h // 2 + 12, F(4, bold=True), COL_GOLD, "MC")
    draw_ore_logo(d, x1 + 14, y2 + 11, 4, COL_TEXT, COL_TEXT)

    # SOL / ORE
    draw_card(d, x2, y2, card_w, card_h, COL_ORANGE)
    draw_text(d, "SOL / ORE", x2 + card_w // 2, y2 + 7, F(2), COL_TEXT_MUTED, "TC")
    draw_text(d, cost_buf, x2 + card_w // 2, y2 + card_h // 2 + 12, F(4, bold=True), COL_ORANGE, "MC")
    draw_text(d, "net cost", x2 + card_w // 2, y2 + card_h - 4, F(1), COL_TEXT_LABEL, "BC")

    draw_footer(d, 0)
    return img


def render_portfolio():
    img, d = new_canvas()
    draw_header(d, "PORTFOLIO")

    content_y = HEADER_H + 4
    content_h = SCREEN_H - HEADER_H - FOOTER_H - 6
    card_x, card_w = 6, SCREEN_W - 12

    draw_card(d, card_x, content_y, card_w, content_h, COL_GOLD)

    p = MOCK_PORTFOLIO
    ore_usd = MOCK_PRICE["ore_usd"]
    change = MOCK_PRICE["change_24h"]
    chg_col = COL_GREEN if change >= 0 else COL_RED

    # Derived (mirrors firmware: drawPortfolioScreen)
    total_ore = MOCK_STATS["total_ore_earned"]
    usd = total_ore * ore_usd
    chg_frac = change / 100.0
    ore_usd_24h_ago = ore_usd / (1.0 + chg_frac) if (1.0 + chg_frac) != 0 else ore_usd
    price_delta_24h_usd = (ore_usd - ore_usd_24h_ago) * total_ore
    earn_delta_24h_usd = p["ore_24h"] * ore_usd
    total_delta_24h_usd = price_delta_24h_usd + earn_delta_24h_usd

    # 24h pct pill (top-right)
    pct_str = f"{change:+.2f}%"
    pct_w = text_width(pct_str, F(2))
    pct_x = card_x + card_w - 12 - pct_w
    draw_text(d, pct_str, pct_x, content_y + 8, F(2), chg_col, "TL")
    draw_trend_arrow(d, pct_x - 9, content_y + 8 + 8, 5, change >= 0, chg_col)
    draw_text(d, "24H", card_x + card_w - 12, content_y + 22, F(1), COL_TEXT_LABEL, "TR")

    # Big USD value
    if usd >= 1000:
        # Thousands and up: drop the pennies (mirrors firmware drawPortfolioScreen).
        # Space (not comma) separator: font 6 has no comma glyph on-device.
        whole = round(usd)
        if whole >= 1_000_000:
            big = f"{whole // 1_000_000} {(whole // 1000) % 1000:03d} {whole % 1000:03d}"
        else:
            big = f"{whole // 1000} {whole % 1000:03d}"
    else:
        big = f"{usd:.2f}"

    dollar_w = text_width("$", F(4))
    num_w = text_width(big, F(6))
    total_w = dollar_w + 2 + num_w
    val_left = card_x + (card_w - total_w) // 2
    val_y = content_y + 38

    draw_text(d, "$", val_left, val_y - 5, F(4, bold=True), COL_GOLD, "ML")
    draw_text(d, big, val_left + dollar_w + 2, val_y, F(6, bold=True), COL_GOLD, "ML")

    # 24h USD delta caption
    delta_col = COL_GREEN if total_delta_24h_usd >= 0 else COL_RED
    draw_text(d, f"{total_delta_24h_usd:+.2f} USD  (24h)",
              card_x + card_w // 2, content_y + 62, F(2), delta_col, "MC")

    # Divider
    d.line((card_x + 18, content_y + 78, card_x + card_w - 18, content_y + 78), fill=COL_DIVIDER)

    # Bottom row: ORE held | 24H ORE earned
    row_y = content_y + 88
    draw_ore_logo(d, card_x + 16, row_y + 6, 5, COL_TEXT, COL_TEXT)
    draw_text(d, "ORE", card_x + 26, row_y, F(2), COL_TEXT_MUTED, "TL")
    held = MOCK_STATS["total_ore_earned"]
    if held >= 1000:   held_buf = f"{held:.0f}"
    elif held >= 10:   held_buf = f"{held:.1f}"
    else:              held_buf = f"{held:.2f}"
    label_w = text_width("ORE ", F(2))
    draw_text(d, held_buf, card_x + 26 + label_w, row_y, F(2), COL_GOLD, "TL")

    ore24 = p["ore_24h"]
    ore_col = COL_GREEN if ore24 > 0 else COL_TEXT_DIM
    ore_str = f"{ore24:+.2f} ORE"
    draw_text(d, ore_str, card_x + card_w - 12, row_y, F(2), ore_col, "TR")
    val_w = text_width(ore_str, F(2))
    draw_text(d, "24H", card_x + card_w - 12 - val_w - 8, row_y, F(2), COL_TEXT_MUTED, "TR")

    draw_footer(d, 1)
    return img


def render_price():
    img, d = new_canvas()
    draw_header(d, "ORE PRICE")

    content_y = HEADER_H + 4
    content_h = SCREEN_H - HEADER_H - FOOTER_H - 6
    card_x, card_w = 6, SCREEN_W - 12

    draw_card(d, card_x, content_y, card_w, content_h, COL_GOLD)

    p = MOCK_PRICE
    draw_text(d, "USD", card_x + 12, content_y + 10, F(2), COL_TEXT_MUTED, "TL")

    big = f"{p['ore_usd']:.2f}"
    val_y = content_y + 36
    draw_text(d, "$", card_x + 12, val_y - 4, F(4, bold=True), COL_GOLD, "ML")
    dollar_w = text_width("$", F(4))
    draw_text(d, big, card_x + 12 + dollar_w + 2, val_y, F(6, bold=True), COL_GOLD, "ML")

    # 24h pct on the right
    change = p["change_24h"]
    ch_col = COL_GREEN if change >= 0 else COL_RED
    pct_str = f"{change:+.2f}%"
    right_x = card_x + card_w - 12
    draw_text(d, pct_str, right_x, val_y, F(4, bold=True), ch_col, "MR")
    ch_w = text_width(pct_str, F(4))
    draw_trend_arrow(d, right_x - ch_w - 10, val_y, 6, change >= 0, ch_col)
    draw_text(d, "24H", right_x, content_y + 10, F(2), COL_TEXT_MUTED, "TR")

    div_y = content_y + 70
    d.line((card_x + 16, div_y, card_x + card_w - 16, div_y), fill=COL_DIVIDER)

    draw_text(d, "ORE / SOL", card_x + 12, div_y + 16, F(2), COL_TEXT_MUTED, "ML")
    ratio = p["ore_usd"] / p["sol_usd"]
    draw_text(d, f"{ratio:.6f}", card_x + card_w - 12, div_y + 16,
              F(4, bold=True), COL_CYAN, "MR")

    draw_text(d, f"SOL  ${p['sol_usd']:.2f}", card_x + card_w - 12,
              content_y + content_h - 5, F(1), COL_TEXT_LABEL, "BR")

    draw_footer(d, 2)
    return img


def render_current_motherlode():
    img, d = new_canvas()
    draw_header(d, "CURRENT MOTHERLODE")

    content_y = HEADER_H + 4
    content_h = SCREEN_H - HEADER_H - FOOTER_H - 6
    card_x, card_w = 6, SCREEN_W - 12

    draw_card(d, card_x, content_y, card_w, content_h, COL_GOLD)

    draw_ore_logo(d, card_x + card_w - 18, content_y + 14, 5, COL_GOLD, COL_GOLD)

    ml = MOCK_TREASURY_ORE
    if   ml >= 1000: buf = f"{ml:.0f}"
    elif ml >= 100:  buf = f"{ml:.1f}"
    elif ml >= 10:   buf = f"{ml:.2f}"
    else:            buf = f"{ml:.3f}"

    num_w = text_width(buf, F(6))
    suf_w = text_width(" ORE", F(4))
    total_w = num_w + suf_w
    x_l = card_x + (card_w - total_w) // 2
    val_y = content_y + 48

    draw_text(d, buf, x_l, val_y, F(6, bold=True), COL_GOLD, "ML")
    draw_text(d, " ORE", x_l + num_w, val_y + 4, F(4), COL_TEXT_DIM, "ML")

    d.line((card_x + 18, content_y + 78, card_x + card_w - 18, content_y + 78), fill=COL_DIVIDER)

    usd_y = content_y + 86
    draw_text(d, "USD VALUE", card_x + 12, usd_y + 4, F(2), COL_TEXT_MUTED, "TL")
    usd = ml * MOCK_PRICE["ore_usd"]
    if usd >= 1000:
        whole = int(usd)
        dec = round((usd - whole) * 100)
        if dec >= 100:
            whole += 1
            dec -= 100
        if whole >= 1_000_000:
            buf2 = f"${whole // 1_000_000},{(whole // 1000) % 1000:03d},{whole % 1000:03d}.{dec:02d}"
        else:
            buf2 = f"${whole // 1000},{whole % 1000:03d}.{dec:02d}"
    else:
        buf2 = f"${usd:.2f}"
    draw_text(d, buf2, card_x + card_w - 12, usd_y, F(4, bold=True), COL_GREEN, "TR")

    draw_footer(d, 3)
    return img


def _format_time_ago(rounds_ago):
    secs = rounds_ago * ORE_ROUND_SECONDS
    if secs < 60:  return f"{secs}s ago"
    mins = secs // 60
    if mins < 60: return f"{mins}m ago"
    hours = mins // 60
    if hours < 24: return f"{hours}h ago"
    return f"{hours // 24}d ago"


def render_highlight(title, data, accent, active_idx):
    img, d = new_canvas()
    draw_header(d, title)

    content_y = HEADER_H + 4
    content_h = SCREEN_H - HEADER_H - FOOTER_H - 6
    card_x, card_w = 6, SCREEN_W - 12

    draw_card(d, card_x, content_y, card_w, content_h, accent)

    draw_ore_logo(d, card_x + 36, content_y + content_h // 2, 24, COL_TEXT, COL_TEXT)

    col_x = card_x + 80
    draw_text(d, "ORE EARNED", col_x, content_y + 10, F(2), COL_TEXT_MUTED, "TL")

    # Multi-wallet motherlode: badge showing how many wallets won this round.
    winners = data.get("winners", 1)
    if winners > 1:
        draw_text(d, f"x{winners} wallets", card_x + card_w - 12, content_y + 10,
                  F(2), COL_GOLD, "TR")

    ore = data["ore_earned"]
    if   ore >= 100: amt = f"+{ore:.1f}"
    elif ore >= 1:   amt = f"+{ore:.2f}"
    else:            amt = f"+{ore:.4f}"
    draw_text(d, amt, col_x, content_y + 28, F(6, bold=True), accent, "TL")

    div_y = content_y + 72
    d.line((col_x, div_y, card_x + card_w - 12, div_y), fill=COL_DIVIDER)

    draw_text(d, "ROUND", col_x, div_y + 6, F(1), COL_TEXT_MUTED, "TL")
    draw_text(d, f"#{data['round_id']}", col_x, div_y + 16, F(4, bold=True), COL_CYAN, "TL")

    draw_text(d, "AGO", card_x + card_w - 12, div_y + 6, F(1), COL_TEXT_MUTED, "TR")
    draw_text(d, _format_time_ago(data["rounds_ago"]),
              card_x + card_w - 12, div_y + 16, F(4, bold=True), COL_TEXT, "TR")

    draw_footer(d, active_idx)
    return img


def render_motherlode():
    return render_highlight("MOTHERLODE", MOCK_MOTHERLODE, COL_GOLD, 4)


def render_top_miner():
    return render_highlight("TOP MINER", MOCK_TOPMINER, COL_ORANGE, 5)


# ============================================================================
# Setup splash + factory-reset overlay
# ============================================================================

def render_setup():
    img, d = new_canvas()
    cx = SCREEN_W // 2

    draw_ore_logo(d, cx, 24, 14, COL_GOLD, COL_GOLD)
    draw_text(d, "SETUP MODE", cx, 50, F(4, bold=True), COL_TEXT, "MC")
    draw_grad_line(d, cx - 80, 66, 160, COL_BG, COL_GOLD)

    cw = SCREEN_W - 16
    cy = 78
    ch = SCREEN_H - cy - 6
    draw_card(d, 8, cy, cw, ch, COL_CYAN)

    draw_text(d, "Connect phone to WiFi:", cx, cy + 8, F(2), COL_TEXT_MUTED, "TC")
    draw_text(d, MOCK_AP_SSID, cx, cy + 26, F(4, bold=True), COL_GOLD, "TC")
    draw_text(d, "Then open in browser:", cx, cy + 54, F(2), COL_TEXT_MUTED, "TC")
    draw_text(d, MOCK_AP_IP, cx, cy + 72, F(4, bold=True), COL_CYAN, "TC")

    return img


def render_reset_overlay():
    # Overlay on top of the stats page so the user sees context behind the card.
    img = render_stats()
    d = ImageDraw.Draw(img)

    cw, ch = 200, 110
    cx0 = (SCREEN_W - cw) // 2
    cy0 = (SCREEN_H - ch) // 2

    draw_card(d, cx0, cy0, cw, ch, COL_RED)
    draw_text(d, "FACTORY RESET", cx0 + cw // 2, cy0 + 8, F(2), COL_RED, "TC")
    draw_text(d, "3", cx0 + cw // 2, cy0 + ch // 2 + 2, F(7, bold=True), COL_TEXT, "MC")
    draw_text(d, "Release to cancel", cx0 + cw // 2, cy0 + ch - 6, F(1), COL_TEXT_MUTED, "BC")

    return img


# ============================================================================
# Main
# ============================================================================

def save(img, name):
    native = OUT_DIR / f"{name}.png"
    upscaled = OUT_DIR / f"{name}@4x.png"
    img.save(native)
    img.resize((SCREEN_W * 4, SCREEN_H * 4), Image.NEAREST).save(upscaled)
    print(f"  {native}")
    print(f"  {upscaled}")


def http_get_json(url, timeout=15):
    req = urllib.request.Request(url, headers={"User-Agent": "esp32-ore-display-screens/1.0"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode())


def fetch_live_data():
    """Best-effort fetch of public market data.

    Mutates MOCK_PRICE, MOCK_TREASURY_ORE, and the round_id fields of the
    win-highlight mocks (so 'rounds_ago' stays anchored to the current round).
    Wallet-specific mocks (stats, portfolio, ore_earned on highlights) are
    left untouched — fill those in by hand if you want realistic values."""
    global MOCK_TREASURY_ORE

    print("Fetching live data...")
    ORE_MINT = "oreoU2P8bN6jkk3jbaiVxYnG1dCXcYxwhwyK9jSybcp"
    SOL_MINT = "So11111111111111111111111111111111111111112"

    def fetch_jup(mint, label):
        try:
            d = http_get_json(f"https://api.jup.ag/tokens/v2/search?query={mint}")
            return d[0] if isinstance(d, list) and d else d
        except Exception as e:
            print(f"  {label}: failed ({type(e).__name__}: {e}); keeping mock")
            return None

    obj = fetch_jup(ORE_MINT, "ORE price")
    if obj:
        usd = obj.get("usdPrice") if obj.get("usdPrice") is not None else obj.get("price")
        if usd is not None:
            MOCK_PRICE["ore_usd"] = float(usd)
        chg = obj.get("priceChange24h")
        if chg is None:
            chg = obj.get("stats24h", {}).get("priceChange")
        if chg is not None:
            MOCK_PRICE["change_24h"] = float(chg)
    print(f"  ORE: ${MOCK_PRICE['ore_usd']:.4f}  ({MOCK_PRICE['change_24h']:+.2f}% 24h)")

    obj = fetch_jup(SOL_MINT, "SOL price")
    if obj:
        usd = obj.get("usdPrice") if obj.get("usdPrice") is not None else obj.get("price")
        if usd is not None:
            MOCK_PRICE["sol_usd"] = float(usd)
    print(f"  SOL: ${MOCK_PRICE['sol_usd']:.2f}")

    try:
        d = http_get_json("https://api.ore-stats.com/treasury")
        MOCK_TREASURY_ORE = d["motherlode"] / 1e11
    except Exception as e:
        print(f"  Treasury: failed ({type(e).__name__}: {e}); keeping mock")
    print(f"  Motherlode pool: {MOCK_TREASURY_ORE:.2f} ORE")

    try:
        d = http_get_json("https://api.ore-stats.com/history/rounds?order=desc&limit=1")
        arr = d.get("data") if isinstance(d, dict) else d
        if arr:
            current = int(arr[0]["round_id"])
            MOCK_MOTHERLODE["round_id"] = current - MOCK_MOTHERLODE["rounds_ago"]
            MOCK_TOPMINER["round_id"]   = current - MOCK_TOPMINER["rounds_ago"]
            print(f"  Current round: #{current}")
    except Exception as e:
        print(f"  Current round: failed ({type(e).__name__}: {e}); keeping mock")


def main():
    p = argparse.ArgumentParser(description="Render mock screenshots of each on-device screen.")
    p.add_argument("--offline", action="store_true",
                   help="Skip live data fetch; render purely from MOCK_* constants.")
    args = p.parse_args()

    if not args.offline:
        fetch_live_data()

    print("Rendering screenshots to ./screenshots/")
    save(render_stats(),              "01_stats")
    save(render_portfolio(),          "02_portfolio")
    save(render_price(),              "03_price")
    save(render_current_motherlode(), "04_current_motherlode")
    save(render_motherlode(),         "05_motherlode_win")
    save(render_top_miner(),          "06_top_miner")
    save(render_setup(),              "07_setup_mode")
    save(render_reset_overlay(),      "08_reset_overlay")
    print("Done.")


if __name__ == "__main__":
    main()
