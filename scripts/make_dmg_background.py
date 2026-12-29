#!/usr/bin/env python3
"""Generate the DMG installer window background: light gradient, title and drag arrow."""
import os
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = os.path.join(ROOT, "assets")
W, H = 560, 340
SF = "/System/Library/Fonts/SFNS.ttf"
PINGFANG = "/System/Library/AssetsV2/com_apple_MobileAsset_Font7/3419f2a427639ad8c8e139149a287865a90fa17e.asset/AssetData/PingFang.ttc"


def render(scale: int) -> Image.Image:
    w, h = W * scale, H * scale
    # vertical gradient
    top, bottom = (251, 251, 253), (233, 236, 241)
    grad = Image.new("RGB", (1, h))
    for y in range(h):
        t = y / (h - 1)
        grad.putpixel((0, y), tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3)))
    img = grad.resize((w, h))
    d = ImageDraw.Draw(img)

    title_font = ImageFont.truetype(SF, 22 * scale)
    try:
        title_font.set_variation_by_name("Semibold")
    except Exception:
        pass
    d.text((w / 2, 50 * scale), "Huawei Mouse CD28S", font=title_font,
           fill=(29, 29, 31), anchor="mm")

    # arrow between the app icon (left) and Applications (right)
    color = (142, 147, 156)
    y = 180 * scale
    x1, x2 = 244 * scale, 332 * scale
    width = max(2, round(4 * scale))
    d.line([(x1, y), (x2, y)], fill=color, width=width)
    r = max(1, round(2 * scale))
    for cx in (x1, x2):
        d.ellipse([cx - r, y - r, cx + r, y + r], fill=color)
    d.polygon([(x2, y - 11 * scale), (352 * scale, y), (x2, y + 11 * scale)], fill=color)

    # Keep the installer window language-neutral: product name and arrow only.
    return img


def main() -> None:
    master = render(2)
    master.resize((W, H), Image.LANCZOS).save(os.path.join(ASSETS, "dmg-background.png"))
    master.save(os.path.join(ASSETS, "dmg-background@2x.png"))
    print("wrote dmg-background.png / dmg-background@2x.png")


if __name__ == "__main__":
    main()
