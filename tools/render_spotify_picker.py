#!/usr/bin/env python3
"""Render user-guide images for the Spotify on-device Connect picker.

Composites the implemented pill/picker geometry onto the real 720x720 player
capture (images/Spotify_overlay.jpg), so the result matches the LVGL layout:
  - pill 40px tall, radius 20, top-centre at y=24, black 60%
  - picker backdrop black 60%, 480px-wide centred panel, 52px rows
Produces:
  images/spotify_device_page.jpg   (album art + device pill)
  images/spotify_device_picker.jpg (picker open)
"""

from PIL import Image, ImageDraw, ImageFont

BASE = "images/Spotify_overlay.jpg"
OUT1 = "images/spotify_device_page.jpg"
OUT2 = "images/spotify_device_picker.jpg"

FONT_R = "/System/Library/Fonts/Supplemental/Roboto-Regular.ttf"
FONT_B = "/System/Library/Fonts/Supplemental/Roboto-Bold.ttf"
FONT_M = "/System/Library/Fonts/Supplemental/Roboto-Medium.ttf"

TEXT = (0xE5, 0xE7, 0xEB)
DIM = (0x9C, 0xA3, 0xAF)
ACCENT = (0x1D, 0xB9, 0x54)
ROW_BG = (0x2A, 0x2A, 0x2A)
PANEL_BG = (0x1A, 0x1A, 0x1A)
BORDER = (0x2F, 0x35, 0x42)

DEVICE = "Living Room"


def font(path, size):
    return ImageFont.truetype(path, size)


def rounded(draw, box, radius, fill=None, outline=None, width=1):
    draw.rounded_rectangle(box, radius=radius, fill=fill, outline=outline, width=width)


def speaker_icon(draw, x, y, h, color):
    """Draw a small speaker glyph with sound arcs, centred on y+h/2."""
    cy = y + h / 2
    # cone opening left, tapering to the magnet on the right (classic volume icon)
    cone_x1 = x + h * 0.56
    draw.polygon(
        [
            (x, cy - h * 0.46),
            (cone_x1, cy - h * 0.18),
            (cone_x1, cy + h * 0.18),
            (x, cy + h * 0.46),
        ],
        fill=color,
    )
    # magnet block
    draw.rectangle([cone_x1 - 1, cy - h * 0.20, cone_x1 + h * 0.10, cy + h * 0.20],
                   fill=color)
    # sound arcs, starting clear of the magnet
    wx = cone_x1 + h * 0.16
    for r in (h * 0.20, h * 0.38):
        draw.arc(
            [wx, cy - r, wx + 2 * r, cy + r],
            start=-55,
            end=55,
            fill=color,
            width=max(1, int(h * 0.10)),
        )


def check_icon(draw, x, y, s, color):
    draw.line([(x, y + s * 0.55), (x + s * 0.38, y + s * 0.9)], fill=color, width=3)
    draw.line([(x + s * 0.38, y + s * 0.9), (x + s, y + s * 0.08)], fill=color, width=3)


def base_image():
    return Image.open(BASE).convert("RGB")


def draw_pill(img):
    layer = Image.new("RGBA", img.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    f = font(FONT_R, 18)

    text_w = int(d.textlength(DEVICE, font=f))
    label_w = max(190, text_w)
    pad_h, gap, icon_w, pill_h = 14, 8, 26, 40
    pill_w = pad_h * 2 + icon_w + gap + label_w
    x0 = (img.width - pill_w) // 2
    y0 = 24

    rounded(d, [x0, y0, x0 + pill_w, y0 + pill_h], 20, fill=(0, 0, 0, 153))
    speaker_icon(d, x0 + pad_h, y0 + (pill_h - 18) // 2, 18, TEXT + (255,))
    d.text((x0 + pad_h + icon_w + gap, y0 + pill_h / 2), DEVICE,
           font=f, fill=TEXT + (255,), anchor="lm")
    return Image.alpha_composite(img.convert("RGBA"), layer)


def draw_picker(img):
    layer = Image.new("RGBA", img.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)

    # Backdrop
    d.rectangle([0, 0, img.width, img.height], fill=(0, 0, 0, 153))

    rows = [
        ("Active device (follow playback)", None, False),
        (f"{DEVICE}  (active)", DEVICE, True),
        ("Kitchen Speaker", "dev-kit", False),
        ("Office", "dev-off", False),
    ]

    pw = 480
    px = (img.width - pw) // 2
    pad = 18
    row_h, row_gap = 52, 6
    title_h = 32
    rows_h = len(rows) * row_h + (len(rows) - 1) * row_gap
    ph = pad * 2 + title_h + 8 + rows_h
    py = (img.height - ph) // 2

    rounded(d, [px, py, px + pw, py + ph], 18, fill=PANEL_BG + (255,),
            outline=BORDER + (255,), width=1)

    d.text((px + pad, py + pad), "Connect", font=font(FONT_B, 26),
           fill=(255, 255, 255, 255), anchor="la")

    ry = py + pad + title_h + 8
    row_w = pw - pad * 2
    for i, (label, _id, selected) in enumerate(rows):
        y0 = ry + i * (row_h + row_gap)
        rounded(d, [px + pad, y0, px + pad + row_w, y0 + row_h], 10,
                fill=ROW_BG + (255,))
        speaker_icon(d, px + pad + 14, y0 + (row_h - 18) // 2, 18, DIM + (255,))
        d.text((px + pad + 14 + 26 + 10, y0 + row_h / 2), label,
               font=font(FONT_R, 18),
               fill=(ACCENT if selected else TEXT) + (255,), anchor="lm")
        if selected:
            check_icon(d, px + pad + row_w - 32, y0 + (row_h - 18) // 2, 18,
                       ACCENT + (255,))

    return Image.alpha_composite(img.convert("RGBA"), layer)


def main():
    img = base_image()
    with_pill = draw_pill(img)
    with_pill.convert("RGB").save(OUT1, quality=92, optimize=True)

    with_picker = draw_picker(with_pill)
    with_picker.convert("RGB").save(OUT2, quality=92, optimize=True)

    print("wrote", OUT1, OUT2)


if __name__ == "__main__":
    main()
