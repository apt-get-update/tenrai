# Tenrai's icon, Ryūgin's frame with one element changed, as Fuyō's: a frosted vermilion
# sleeve (the torii's red; the Vermilion Bird, Suzaku) with a pale speaker peeking out behind
# it, a white phoenix rising on two lines of sound (天籟, Zhuangzi's piping of heaven).
# The phoenix: the Hō-ō of the Hatano clan's kamon, "Hatano Tate Nihikiryō ni Hō-ō (No background
# and Black color drawing).svg", Gameposo, vectorised by Marnanel, Wikimedia Commons, CC BY-SA 4.0
# (phoenix.svg: its two bars cropped out by the viewBox).
# Run from this folder (needs rsvg-convert): python3 icon.py ->
#   icon.png (1024 px), icon-sailfish.png (the sleeve alone, filling a Sailfish OS launcher shape),
#   ../dist/icons/<size>/tenrai.png (its launcher sizes).
import io
import os
import subprocess

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter

S, A = 1024, 3  # size, supersampling
VERMILION = (186, 64, 48)  # shu-iro, the torii's red, aged a little (wabi-sabi)


def supersampled(draw):
    m = Image.new("L", (S * A, S * A))
    draw(ImageDraw.Draw(m))
    return m.resize((S, S), Image.LANCZOS)


def white(alpha):
    return Image.merge("RGBA", [Image.new("L", (S, S), 255)] * 3 + [alpha])


def clip(im, mask):
    im = im.copy()
    im.putalpha(ImageChops.multiply(im.getchannel("A"), mask))
    return im


def phoenix(width):
    """The phoenix in white, its drawn lines cut out; the far half a light grey (Deepin)."""
    png = subprocess.run(["rsvg-convert", "-w", str(width), "phoenix.svg"], capture_output=True, check=True).stdout
    a = np.asarray(Image.open(io.BytesIO(png)).convert("RGBA"), float) / 255
    ink = np.clip(((1 - a[..., :3].mean(2)) * a[..., 3] - 0.35) / 0.4, 0, 1)
    h, w = ink.shape
    yy, xx = np.mgrid[:h, :w]
    tone = np.where(xx / w + yy / h > 1.15, 232, 255).astype(float)
    return Image.fromarray(np.dstack([tone, tone, tone + 2, ink * 255]).clip(0, 255).astype("uint8"), "RGBA")


def curve(p, n=100):
    out = []
    for i in range(n + 1):
        t = i / n
        u = 1 - t
        out.append(tuple(A * (u**3 * p[0][k] + 3 * u * u * t * p[1][k] + 3 * u * t * t * p[2][k] + t**3 * p[3][k]) for k in (0, 1)))
    return out


def glow(color):
    """The colour with a soft light in its middle."""
    yy, xx = np.mgrid[:S, :S]
    k = np.clip(1 - np.hypot(xx - S / 2, yy - S / 2) / (S / 2), 0, 1) ** 1.6 * 0.35
    rgb = np.array(color, float) + (255 - np.array(color, float)) * k[..., None]
    return Image.fromarray(np.dstack([rgb, np.full((S, S), 255.0)]).astype("uint8"), "RGBA")


# The speaker behind, peeking out to the right: a pale disc, its surround, cone and dust cap.
spk = Image.new("RGBA", (S, S))
d = ImageDraw.Draw(spk)
cx, cy, r = 650, 512, 340
d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(238, 238, 242, 255))
for rr, w in ((300, 14), (250, 8), (200, 5), (150, 5)):
    d.ellipse((cx - rr, cy - rr, cx + rr, cy + rr), outline=(222, 222, 228, 255), width=w)
d.ellipse((cx - 70, cy - 70, cx + 70, cy + 70), fill=(222, 222, 228, 255))

# The sleeve: frosted glass, the speaker blurred behind it, vermilion over that, two lines of sound
sleeve = supersampled(lambda d: d.rounded_rectangle([v * A for v in (70, 150, 800, 880)], 56 * A, fill=255))
frost = Image.new("RGBA", (S, S), VERMILION + (255,))
frost.alpha_composite(spk.filter(ImageFilter.GaussianBlur(34)))
tint = glow(VERMILION)
tint.putalpha(int(255 * 0.86))
frost.alpha_composite(tint)
lines = supersampled(lambda d: [d.line(curve(p), fill=80, width=7 * A, joint="curve") for p in (
    [(40, 740), (300, 600), (560, 940), (990, 660)], [(40, 820), (320, 680), (600, 1020), (990, 740)])])
frost.alpha_composite(white(lines))
back = frost.copy()
frost.alpha_composite(phoenix(600), (130, 205))


icon = Image.new("RGBA", (S, S))
icon.alpha_composite(spk)
icon.alpha_composite(clip(frost, sleeve))
icon.save("icon.png")

# Sailfish OS: no padding, the art fills a base shape of its launcher (Jolla's "Apps icon
# story"), as Ryūgin's: round but for a square top-right corner (r 1.423 of 86, as Jolla's;
# the sleeve's own round corner left out).
# The phoenix a little smaller: its crest and tail almost touched the shape's edge (now 5.5 px
# of 86 clear): scaled by s around c, then moved by (dx, dy).
s, c, dx, dy = 0.91, (388.9, 528.7), 0.0, 2.9
back.alpha_composite(phoenix(round(600 * s)), (round(c[0] + s * (130 - c[0]) + dx), round(c[1] + s * (205 - c[1]) + dy)))
shape = supersampled(lambda d: (d.rounded_rectangle([0, 0, S * A - 1, S * A - 1], S * A // 2, fill=255),
                                d.rounded_rectangle([S * A // 2, 0, S * A - 1, S * A // 2], round(1.423 / 86 * S * A), fill=255)))
sailfish = back.crop((70, 150, 800, 880)).resize((S, S), Image.LANCZOS)
clip(sailfish, shape).save("icon-sailfish.png")

# Harpoon and the app list read the icon of /usr/share/applications/tenrai.desktop (NoDisplay):
# the launcher icon at the four Sailfish sizes, as Fuyō's.
for px in (86, 108, 128, 172):
    os.makedirs(f"../dist/icons/{px}x{px}", exist_ok=True)
    clip(sailfish, shape).resize((px, px), Image.LANCZOS).save(f"../dist/icons/{px}x{px}/tenrai.png")
