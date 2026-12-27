#!/usr/bin/env python3
# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only
"""Render the screenshot and thumbnail for both pedals in the bundle.

Writes screenshot-sustain.png / thumbnail-sustain.png and the -sustain-stereo
pair. The two pedals share one icon template and one stylesheet, so the only
thing that differs here is the name painted near the bottom; everything else is
deliberately identical, because they are the same pedal in two I/O
configurations.

The live pedal UI is drawn by the browser from stylesheet-sustain.css - these
PNGs are only what mod-ui shows in the plugin browser and the pedalboard
constructor, which cannot run CSS. They are generated rather than hand-drawn so
the geometry below can be kept in step with the stylesheet by editing one place.

If modgui:screenshot / modgui:thumbnail are missing, mod-ui falls back to its own
default pedal image (webserver.py, EffectImage.parse_url_path) - so a stale image
here is a cosmetic bug, never a broken plugin.

    python3 tools/make-modgui-images.py

Needs Pillow on the HOST only; nothing generated here is built or run on device.
"""

import math
import os
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("Pillow is required: pip install --user Pillow")

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(HERE, "modgui")

# Geometry mirrors stylesheet-sustain.css. Supersampled and downscaled at the
# end, because PIL has no antialiased primitives.
SS = 4
W, H = 230, 562

# Burnt amber, so this and the sibling green delay and blue-grey choruses are
# told apart at thumbnail size.
BODY_TOP = (0x7A, 0x4A, 0x1E)
BODY_MID = (0x5A, 0x34, 0x14)
BODY_BOT = (0x3A, 0x20, 0x10)

SCREW = (0x24, 0x12, 0x08)
KNOB_DARK = (0x62, 0x5A, 0x4C)
KNOB_LIGHT = (0xF2, 0xED, 0xE6)
POINTER = (0x1A, 0x12, 0x0A)

BUTTON_TOP = (0x4A, 0x2A, 0x12)
BUTTON_BOT = (0x2E, 0x19, 0x0A)

LABEL = (0xEE, 0xDF, 0xCE)
VALUE = (0xC8, 0xB2, 0x9C)

# Knob centres. Three 66px columns fill one row exactly inside a 230px pedal,
# so the five knobs wrap after three - the same as the browser gets from
# inline-block flow, which is why the second row is centred on two columns
# rather than left-aligned under the first.
KNOB_Y = 53
KNOB_ROW2_Y = KNOB_Y + 92
KNOB_X = (45, 115, 185)
KNOB_X2 = (80, 150)
KNOB_R = 27

# Button caps. 74x30 on 94px columns, centred as a pair.
BUTTON_Y = 235
BUTTON_X = (68, 162)
BUTTON_W, BUTTON_H = 74, 30


def lerp(a, b, t):
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def body_gradient(draw, w, h):
    """Vertical three-stop gradient, matching the CSS 0% / 46% / 100% stops."""
    for y in range(h):
        t = y / (h - 1)
        if t < 0.46:
            colour = lerp(BODY_TOP, BODY_MID, t / 0.46)
        else:
            colour = lerp(BODY_MID, BODY_BOT, (t - 0.46) / 0.54)
        draw.line([(0, y), (w, y)], fill=colour)


def rounded_mask(w, h, radius):
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, w - 1, h - 1], radius, fill=255)
    return mask


def font(size, bold=False):
    """Best-effort system font. Falls back to PIL's bitmap font, which is ugly
    but keeps the script working on a machine with no DejaVu installed."""
    names = (
        ["DejaVuSans-Bold.ttf", "LiberationSans-Bold.ttf"]
        if bold
        else ["DejaVuSans.ttf", "LiberationSans-Regular.ttf"]
    )
    for name in names:
        for root in ("/usr/share/fonts/truetype/dejavu", "/usr/share/fonts/truetype/liberation",
                     "/usr/share/fonts/TTF", "/usr/share/fonts"):
            path = os.path.join(root, name)
            if os.path.exists(path):
                return ImageFont.truetype(path, size)
    try:
        return ImageFont.truetype(names[0], size)
    except OSError:
        return ImageFont.load_default()


def centred(draw, y, text, fnt, fill, w):
    box = draw.textbbox((0, 0), text, font=fnt)
    draw.text(((w - (box[2] - box[0])) / 2 - box[0], y), text, font=fnt, fill=fill)


def centred_at(draw, cx, y, text, fnt, fill):
    box = draw.textbbox((0, 0), text, font=fnt)
    draw.text((cx - (box[2] - box[0]) / 2 - box[0], y), text, font=fnt, fill=fill)


def knob(draw, cx, cy, r, angle_deg):
    """Chrome cap with a pointer, matching .mod-knob-image + .mod-knob-pointer."""
    # Drop shadow, then the cap as a light-to-dark vertical ramp of arcs.
    draw.ellipse([cx - r, cy - r + 2 * SS, cx + r, cy + r + 2 * SS], fill=(0x2A, 0x16, 0x08))
    for i in range(r, 0, -1):
        t = 1 - (i / r)
        draw.ellipse(
            [cx - i, cy - i, cx + i, cy + i],
            fill=lerp(KNOB_DARK, KNOB_LIGHT, t ** 0.7),
        )

    theta = math.radians(angle_deg - 90)
    x0 = cx + math.cos(theta) * (r * 0.30)
    y0 = cy + math.sin(theta) * (r * 0.30)
    x1 = cx + math.cos(theta) * (r * 0.82)
    y1 = cy + math.sin(theta) * (r * 0.82)
    draw.line([(x0, y0), (x1, y1)], fill=POINTER, width=max(1, round(3 * SS / 2)))


def button(draw, cx, cy):
    """An unlit .mod-button-cap. Both are triggers, so the resting state is off -
    which is also the only state the pedal is ever in when nobody is pressing."""
    # cx/cy arrive already supersampled, so the cap size has to be scaled too.
    x0 = cx - BUTTON_W * SS / 2
    x1 = cx + BUTTON_W * SS / 2
    y0 = cy - BUTTON_H * SS / 2
    y1 = cy + BUTTON_H * SS / 2
    draw.rounded_rectangle([x0, y0 + 2 * SS, x1, y1 + 2 * SS], 6 * SS, fill=(0x2A, 0x16, 0x08))
    height = max(1, round(y1 - y0))
    for i in range(height):
        colour = lerp(BUTTON_TOP, BUTTON_BOT, i / max(1, height - 1))
        draw.rectangle([x0, y0 + i, x1, y0 + i + 1], fill=colour)
    # Re-round the corners the flat scanlines above just squared off.
    draw.rounded_rectangle([x0, y0, x1, y1], 6 * SS,
                           outline=(0x33, 0x1C, 0x0C), width=2 * SS)


def sweep(frac):
    """CSS -135deg..+135deg for a mod-widget-rotation of 270."""
    return -135.0 + 270.0 * frac


def render(label):
    w, h = W * SS, H * SS
    img = Image.new("RGB", (w, h), BODY_BOT)
    draw = ImageDraw.Draw(img)

    body_gradient(draw, w, h)

    # Corner screws
    for x in (18 * SS, w - 18 * SS):
        for y in (16 * SS, h - 16 * SS):
            draw.ellipse([x - 4 * SS, y - 4 * SS, x + 4 * SS, y + 4 * SS], fill=SCREW)

    # Knobs at their TTL defaults, in the order icon-sustain.html emits them:
    # Length / Tone / Smear on the first row, Level / Fade Time on the second.
    # Every port is linear, so the knob fraction is just the value's position
    # in its range.
    rows = (
        (KNOB_Y, KNOB_X,
         (("LENGTH", "0.80 s", (0.8 - 0.2) / (2.0 - 0.2)),
          ("TONE",   "50.0 %", 50.0 / 100.0),
          ("SMEAR",  "55.0 %", 55.0 / 100.0))),
        (KNOB_ROW2_Y, KNOB_X2,
         (("LEVEL",     "80.0 %", 80.0 / 100.0),
          ("FADE TIME", "2.0 s",  (2.0 - 0.1) / (10.0 - 0.1)))),
    )

    title_font = font(9 * SS, bold=True)
    small = font(10 * SS)
    for cy_css, xs, controls in rows:
        for cx_css, (title, value, frac) in zip(xs, controls):
            knob(draw, cx_css * SS, cy_css * SS, KNOB_R * SS, sweep(frac))
            centred_at(draw, cx_css * SS, (cy_css + 32) * SS, title, title_font, LABEL)
            centred_at(draw, cx_css * SS, (cy_css + 45) * SS, value, small, VALUE)

    # Capture and Fade, unlit.
    button_label = font(10 * SS, bold=True)
    for cx_css, title in zip(BUTTON_X, ("CAPTURE", "FADE")):
        button(draw, cx_css * SS, BUTTON_Y * SS)
        centred_at(draw, cx_css * SS, (BUTTON_Y + 21) * SS, title, button_label, LABEL)

    # Brand plate. Unspaced: "LOOPERLATIVE" is twelve characters, and tracking it
    # the way a six-character brand can be would overrun a 230px pedal.
    brand = font(15 * SS, bold=True)
    text = "LOOPERLATIVE"
    box = draw.textbbox((0, 0), text, font=brand)
    tw, th = box[2] - box[0], box[3] - box[1]
    bx, by = (w - tw) / 2, 299 * SS
    draw.rounded_rectangle(
        [bx - 11 * SS, by - 5 * SS, bx + tw + 11 * SS, by + th + 8 * SS],
        9 * SS, outline=(0xC0, 0xA4, 0x8A), width=2 * SS,
    )
    draw.text((bx - box[0], by - box[1]), text, font=brand, fill=(0xE0, 0xCB, 0xB6))

    # Bypass light, lit
    draw.ellipse([w / 2 - 7 * SS, 351 * SS, w / 2 + 7 * SS, 365 * SS], fill=(0xE8, 0x3B, 0x3B))
    draw.ellipse([w / 2 - 3 * SS, 354 * SS, w / 2 + 3 * SS, 360 * SS], fill=(0xFF, 0xB0, 0xB0))

    # Footswitch: CSS puts it at bottom:100px, height 66, so its centre is
    # H - 100 - 33.
    fx, fy, fr = w / 2, (H - 100 - 33) * SS, 33 * SS
    draw.ellipse([fx - fr, fy - fr, fx + fr, fy + fr], fill=(0x28, 0x16, 0x0A))
    draw.ellipse([fx - fr + 5 * SS, fy - fr + 4 * SS, fx + fr - 5 * SS, fy + fr - 6 * SS],
                 fill=(0x9C, 0x91, 0x83))
    draw.ellipse([fx - fr + 11 * SS, fy - fr + 9 * SS, fx + fr - 11 * SS, fy + fr - 13 * SS],
                 fill=(0xD2, 0xC8, 0xBB))

    centred(draw, 477 * SS, label, font(20 * SS), (0xF7, 0xF3, 0xEF), w)

    img = img.resize((W, H), Image.LANCZOS)
    img = img.convert("RGBA")
    img.putalpha(rounded_mask(W, H, 16))
    return img


# slug -> the name drawn on the pedal. The slugs match the filenames in
# modgui.ttl; change one, change both.
VARIANTS = (
    ("sustain", "Sustain"),
    ("sustain-stereo", "Sustain Stereo"),
)


def main():
    os.makedirs(OUT, exist_ok=True)

    for slug, label in VARIANTS:
        shot = render(label)

        screenshot = os.path.join(OUT, "screenshot-%s.png" % slug)
        thumbnail = os.path.join(OUT, "thumbnail-%s.png" % slug)

        shot.save(screenshot)
        # 64px tall, same aspect - the size mod-ui's own default thumbnail uses.
        shot.resize((round(W * 64 / H), 64), Image.LANCZOS).save(thumbnail)

        for path in (screenshot, thumbnail):
            print("  wrote %s (%d bytes)"
                  % (os.path.relpath(path, HERE), os.path.getsize(path)))


if __name__ == "__main__":
    main()
