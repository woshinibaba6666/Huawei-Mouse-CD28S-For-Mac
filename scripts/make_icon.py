#!/usr/bin/env python3
"""Generate AppIcon.icns.

Design: Apple's macOS icon grid — a 1024×1024 canvas with 100 px padding,
an 824×824 white rounded square (radius 185, close to Apple's 185.4),
a centered black HUAWEI wordmark (from Wikimedia Commons' Huawei wordmark 2019.svg),
and a subtle drop shadow so the icon matches system icon proportions in the Dock.
"""
import os
import shutil
import subprocess

from PIL import Image, ImageDraw, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = os.path.join(ROOT, "assets")
ICONSET = os.path.join(ASSETS, "AppIcon.iconset")

SIZE = 1024
INSET = 100                 # macOS icon grid padding
CONTENT = SIZE - 2 * INSET  # 824
RADIUS = 185                # Apple template ~185.4
WORDMARK_WIDTH = 610        # on the 824 white square


def build_master() -> Image.Image:
    canvas = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))

    # subtle drop shadow (kept inside the 100px margin)
    shadow = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
    d = ImageDraw.Draw(shadow)
    d.rounded_rectangle(
        [INSET, INSET + 8, INSET + CONTENT, INSET + CONTENT + 8],
        radius=RADIUS,
        fill=(0, 0, 0, 70),
    )
    shadow = shadow.filter(ImageFilter.GaussianBlur(14))
    canvas = Image.alpha_composite(canvas, shadow)

    # white rounded square
    plate = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
    d = ImageDraw.Draw(plate)
    d.rounded_rectangle(
        [INSET, INSET, INSET + CONTENT, INSET + CONTENT],
        radius=RADIUS,
        fill=(255, 255, 255, 255),
    )
    canvas = Image.alpha_composite(canvas, plate)

    # black HUAWEI wordmark, centred
    mark = Image.open(os.path.join(ASSETS, "huawei_wordmark_black.png")).convert("RGBA")
    w = WORDMARK_WIDTH
    h = round(w * mark.height / mark.width)
    mark = mark.resize((w, h), Image.LANCZOS)
    canvas.alpha_composite(mark, ((SIZE - w) // 2, (SIZE - h) // 2))

    return canvas


def main() -> None:
    master = build_master()
    master.save(os.path.join(ASSETS, "AppIcon-1024.png"))

    if os.path.isdir(ICONSET):
        shutil.rmtree(ICONSET)
    os.makedirs(ICONSET)
    entries = [
        ("icon_16x16.png", 16),
        ("icon_16x16@2x.png", 32),
        ("icon_32x32.png", 32),
        ("icon_32x32@2x.png", 64),
        ("icon_128x128.png", 128),
        ("icon_128x128@2x.png", 256),
        ("icon_256x256.png", 256),
        ("icon_256x256@2x.png", 512),
        ("icon_512x512.png", 512),
        ("icon_512x512@2x.png", 1024),
    ]
    for name, px in entries:
        master.resize((px, px), Image.LANCZOS).save(os.path.join(ICONSET, name))

    out = os.path.join(ASSETS, "AppIcon.icns")
    subprocess.run(["/usr/bin/iconutil", "-c", "icns", ICONSET, "-o", out], check=True)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
