#!/usr/bin/env python3
"""LiveArea pictures for Pokemon Saphir (icon0.png 128x128, bg.png 840x500,
startup.png 280x158), made like in Formz/FSE: scenes rendered with the port
itself (host build, wide view, battle without boxes: PKR_NOUI), sharpened
pixel art, an own logo (Fredoka/Nunito, OFL, fonts/), three variants.

    make -f Makefile.port -j8          # host build first
    python3 tools/port/keyart/make_keyart.py [--use A|B|C] [--sheet out.png]

Variants go to platform/vita/keyart/<V>/; --use copies one to
platform/vita/sce_sys_sapphire/ (taken by the Vita build; the version is
stamped on at build time by tools/port/stamp_version.py).
  A  Kyogre on the open sea (battle on Route 105), icon: Kyogre
  B  Pacifidlog at sea, icon: Mudkip on the water
  C  beach of Route 109 at dusk, icon: sapphire gem
"""
import argparse
import math
import os
import shutil
import subprocess
import tempfile

from PIL import Image, ImageChops, ImageDraw, ImageEnhance, ImageFilter, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
HERE = os.path.dirname(os.path.abspath(__file__))
FONT = os.path.join(HERE, "fonts/Fredoka-SemiBold.ttf")
SMALL = os.path.join(HERE, "fonts/Nunito-ExtraBold.ttf")
HOST = os.path.join(ROOT, "build/port-host-sapphire/pokemon_host")
SAV = os.path.join(ROOT, "tools/port/test/test.sav")
OUT = os.path.join(ROOT, "platform/vita/keyart")
ACTIVE = os.path.join(ROOT, "platform/vita/sce_sys_sapphire")

# warp g:n:x:y, optional battle species:level, frame to take
SCENES = {
    "sea_battle": dict(warp="0:20:20:20", battle="404:70", frame=2480),
    "pacifidlog": dict(warp="0:15:10:12", frame=1990),
    "beach": dict(warp="0:24:20:20", frame=1990),
}


def render(name, tmp):
    s = SCENES[name]
    d = os.path.join(tmp, name)
    os.makedirs(d, exist_ok=True)
    shutil.copy(SAV, os.path.join(d, "s.sav"))
    env = dict(os.environ, PKR_NOAUDIO="1", PKR_VIEW="1", PKR_TIME="1700000000", PKR_SAVE=os.path.join(d, "s.sav"),
               PKR_OUT=d, PKR_TEST_WARP="1700:" + s["warp"], PKR_FRAMES=str(s["frame"] + 5),
               PKR_SHOT=str(s["frame"]), PKR_NOUI="1")
    if "battle" in s:
        env.update(PKR_AUTO_A="1", PKR_TEST_BATTLE="1900:" + s["battle"])
    else:   # through the title screen with A presses (as tools/port/test/field.sh)
        env.update(PKR_INPUT=",".join("%d:1:3" % f for f in range(1, 1690, 30)))
    subprocess.run([HOST], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    return Image.open(os.path.join(d, "frame_%05d.ppm" % s["frame"])).convert("RGB")


def sprite(species, scale):
    im = Image.open(os.path.join(ROOT, "graphics/pokemon/%s/front.png" % species)).convert("RGBA")
    im = im.crop(im.getbbox())
    return im.resize((im.width * scale, im.height * scale), Image.NEAREST)


def cover(im, w, h, focus=(0.5, 0.5)):
    """pixel art to w x h: whole-number nearest scale, then fit (crop) with a soft resize"""
    k = max(1, math.ceil(max(w / im.width, h / im.height)))
    big = im.resize((im.width * k, im.height * k), Image.NEAREST)
    s = max(w / big.width, h / big.height)
    big = big.resize((round(big.width * s), round(big.height * s)), Image.LANCZOS)
    x = int((big.width - w) * focus[0])
    y = int((big.height - h) * focus[1])
    return big.crop((x, y, x + w, y + h))


def grade(im, tint=(20, 60, 160), amount=0.18, vignette=0.55, bright=1.0):
    im = ImageEnhance.Color(im).enhance(1.15)
    im = ImageEnhance.Brightness(im).enhance(bright)
    im = Image.blend(im, Image.new("RGB", im.size, tint), amount)
    w, h = im.size
    m = Image.radial_gradient("L").resize((w, h))   # 0 centre .. 255 edge
    m = m.point(lambda v: int(min(255, v * vignette * 1.6)))
    return Image.composite(Image.new("RGB", im.size, (2, 8, 30)), im, m)


def gradient_text(size, text, font, top, bottom, stroke, outline=(8, 22, 70)):
    f = ImageFont.truetype(font, size)
    l, t, r, b = f.getbbox(text, stroke_width=stroke)
    w, h = r - l + 8, b - t + 8
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).text((4 - l, 4 - t), text, font=f, fill=255)
    edge = Image.new("L", (w, h), 0)
    ImageDraw.Draw(edge).text((4 - l, 4 - t), text, font=f, fill=255, stroke_width=stroke, stroke_fill=255)
    grad = Image.new("RGBA", (w, h))
    gd = ImageDraw.Draw(grad)
    for y in range(h):
        k = y / max(1, h - 1)
        gd.line([(0, y), (w, y)], fill=tuple(int(top[i] + (bottom[i] - top[i]) * k) for i in range(3)) + (255,))
    out = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    out.paste(Image.new("RGBA", (w, h), outline + (255,)), (0, 0), edge)
    out.paste(grad, (0, 0), mask)
    # a highlight on the upper half of the letters
    hi = Image.new("L", (w, h), 0)
    ImageDraw.Draw(hi).rectangle((0, 0, w, int(h * 0.42)), fill=70)
    out.paste(Image.new("RGBA", (w, h), (255, 255, 255, 255)), (0, 0), ImageChops.multiply(hi, mask))
    return out


def shadow(img, radius, alpha=170, off=(0, 4)):
    a = img.split()[3].filter(ImageFilter.GaussianBlur(radius))
    sh = Image.new("RGBA", img.size, (0, 0, 0, 0))
    sh.putalpha(a.point(lambda v: v * alpha // 255))
    return sh, off


def gem(size):
    """a faceted sapphire, drawn"""
    s = size
    im = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    cx, top, mid, bot = s / 2, s * 0.22, s * 0.40, s * 0.86
    w1, w2 = s * 0.22, s * 0.42
    pts = dict(tl=(cx - w1, top), tr=(cx + w1, top), ml=(cx - w2, mid), mr=(cx + w2, mid), b=(cx, bot),
               m1=(cx - w1 * 0.9, mid), m2=(cx, mid), m3=(cx + w1 * 0.9, mid), t=(cx, top))
    faces = [
        (("tl", "t", "m2", "m1"), (90, 160, 255)), (("t", "tr", "m3", "m2"), (60, 120, 240)),
        (("ml", "tl", "m1"), (110, 180, 255)), (("tr", "mr", "m3"), (30, 80, 200)),
        (("ml", "m1", "b"), (40, 100, 230)), (("m1", "m2", "b"), (25, 75, 210)),
        (("m2", "m3", "b"), (15, 55, 175)), (("m3", "mr", "b"), (10, 40, 140)),
    ]
    for keys, col in faces:
        d.polygon([pts[k] for k in keys], fill=col + (255,))
    for keys, _ in faces:
        d.line([pts[k] for k in keys] + [pts[keys[0]]], fill=(190, 225, 255, 150), width=max(1, s // 90))
    return im


def sparkle(im, x, y, r, alpha=230):
    d = ImageDraw.Draw(im)
    d.polygon([(x, y - r), (x + r * 0.18, y - r * 0.18), (x + r, y), (x + r * 0.18, y + r * 0.18), (x, y + r),
               (x - r * 0.18, y + r * 0.18), (x - r, y), (x - r * 0.18, y - r * 0.18)], fill=(255, 255, 255, alpha))


def glow(base, img, pos, radius, color=(120, 190, 255), strength=200):
    a = img.split()[3].filter(ImageFilter.GaussianBlur(radius))
    g = Image.new("RGBA", img.size, color + (0,))
    g.putalpha(a.point(lambda v: min(255, v * strength // 128)))
    base.alpha_composite(g, pos)


def logo(width):
    """'Pokemon' small above, 'SAPHIR' big in sapphire blue, gem as the A's accent"""
    big = gradient_text(int(width * 0.27), "SAPHIR", FONT, (170, 220, 255), (20, 70, 200), max(3, width // 60))
    small = gradient_text(int(width * 0.11), "Pokémon", FONT, (255, 236, 120), (240, 170, 30),
                          max(2, width // 110), outline=(60, 35, 0))
    w = max(big.width, small.width)
    h = small.height + big.height - int(big.height * 0.12)
    out = Image.new("RGBA", (w + 20, h + 20), (0, 0, 0, 0))
    out.alpha_composite(small, ((w - small.width) // 2 + 10, 6))
    out.alpha_composite(big, ((w - big.width) // 2 + 10, small.height - int(big.height * 0.12) + 6))
    sh = out.split()[3].filter(ImageFilter.GaussianBlur(max(2, width // 70)))
    res = Image.new("RGBA", out.size, (0, 0, 0, 0))
    shl = Image.new("RGBA", out.size, (0, 0, 20, 0))
    shl.putalpha(sh.point(lambda v: v * 190 // 255))
    res.alpha_composite(shl, (0, 0))
    res.alpha_composite(out)
    sparkle(res, res.width - 16, 16, max(5, width // 40))
    return res


def subtitle(text, size):
    f = ImageFont.truetype(SMALL, size)
    l, t, r, b = f.getbbox(text)
    im = Image.new("RGBA", (r - l + 24, b - t + 12), (0, 0, 0, 0))
    ImageDraw.Draw(im).rounded_rectangle((0, 0, im.width - 1, im.height - 1), radius=im.height // 2,
                                         fill=(5, 20, 60, 170))
    ImageDraw.Draw(im).text((12 - l, 6 - t), text, font=f, fill=(225, 238, 255, 255))
    return im


def compose_bg(scene, lg_pos, focus, tint, amount):
    bg = grade(cover(scene, 840, 500, focus), tint=tint, amount=amount).convert("RGBA")
    lg = logo(380)
    x = {"left": 30, "right": 840 - lg.width - 30, "center": (840 - lg.width) // 2}[lg_pos]
    bg.alpha_composite(lg, (x, 22))
    st = subtitle("PS Vita Port", 18)
    bg.alpha_composite(st, (x + (lg.width - st.width) // 2, 22 + lg.height + 2))
    return bg


def compose_startup(scene, focus, tint, amount):
    st = grade(cover(scene, 280, 158, focus), tint=tint, amount=amount, vignette=0.45).convert("RGBA")
    lg = logo(150)
    st.alpha_composite(lg, ((280 - lg.width) // 2, 158 - lg.height - 4))
    return st


def icon_bg(c0, c1):
    im = Image.new("RGBA", (128, 128))
    m = Image.radial_gradient("L").resize((128, 128))
    im.paste(Image.composite(Image.new("RGBA", (128, 128), c1 + (255,)), Image.new("RGBA", (128, 128), c0 + (255,)),
                             m), (0, 0))
    return im


def icon_mon(species, c0, c1, waves=True):
    im = icon_bg(c0, c1)
    d = ImageDraw.Draw(im)
    if waves:
        for i, y in enumerate((92, 104, 116)):
            d.arc((-20 + i * 9, y - 10, 70 + i * 9, y + 14), 200, 340, fill=(170, 215, 255, 120), width=3)
            d.arc((58 - i * 7, y - 6, 150 - i * 7, y + 18), 200, 340, fill=(170, 215, 255, 100), width=3)
    sp = sprite(species, 2)
    if sp.width > 120:
        sp = sp.resize((120, sp.height * 120 // sp.width), Image.NEAREST)
    x, y = (128 - sp.width) // 2, (128 - sp.height) // 2 + 4
    glow(im, sp, (x, y), 6, strength=170)
    im.alpha_composite(sp, (x, y))
    sparkle(im, 108, 18, 8)
    sparkle(im, 20, 30, 5, 180)
    return im


def icon_gem():
    im = icon_bg((40, 110, 230), (4, 14, 50))
    g = gem(112)
    glow(im, g, (8, 2), 10, color=(110, 180, 255), strength=220)
    im.alpha_composite(g, (8, 2))
    sparkle(im, 98, 30, 9)
    sparkle(im, 34, 92, 5, 190)
    return im


def save_set(v, icon, bg, st):
    d = os.path.join(OUT, v)
    os.makedirs(os.path.join(d, "livearea/contents"), exist_ok=True)
    # the Vita shows LiveArea images only as 8-bit palette PNGs (else grey)
    for im, p in ((icon, "icon0.png"), (bg, "livearea/contents/bg.png"), (st, "livearea/contents/startup.png")):
        im.convert("RGB").quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG) \
            .save(os.path.join(d, p), optimize=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--use", choices="ABC")
    ap.add_argument("--sheet")
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        sc = {n: render(n, tmp) for n in SCENES}
    save_set("A", icon_mon("kyogre", (40, 90, 200), (3, 10, 40)),
             compose_bg(sc["sea_battle"], "center", (0.55, 0.55), (10, 40, 140), 0.12),
             compose_startup(sc["sea_battle"], (0.6, 0.3), (10, 40, 140), 0.12))
    save_set("B", icon_mon("mudkip", (90, 170, 240), (10, 40, 120)),
             compose_bg(sc["pacifidlog"], "left", (0.5, 0.6), (20, 70, 170), 0.15),
             compose_startup(sc["pacifidlog"], (0.5, 0.35), (20, 70, 170), 0.15))
    save_set("C", icon_gem(),
             compose_bg(sc["beach"], "right", (0.5, 0.55), (90, 40, 140), 0.22),
             compose_startup(sc["beach"], (0.5, 0.35), (90, 40, 140), 0.22))
    if a.use:
        src = os.path.join(OUT, a.use)
        for p in ("icon0.png", "livearea/contents/bg.png", "livearea/contents/startup.png"):
            shutil.copy(os.path.join(src, p), os.path.join(ACTIVE, p))
        with open(os.path.join(OUT, "VARIANT"), "w") as f:
            f.write(a.use + "\n")
    if a.sheet:
        rows = []
        for v in "ABC":
            d = os.path.join(OUT, v)
            row = Image.new("RGB", (128 + 12 + 840 + 12 + 280, 500), (30, 30, 30))
            row.paste(Image.open(os.path.join(d, "icon0.png")).convert("RGB"), (0, 0))
            row.paste(Image.open(os.path.join(d, "livearea/contents/bg.png")).convert("RGB"), (140, 0))
            row.paste(Image.open(os.path.join(d, "livearea/contents/startup.png")).convert("RGB"), (992, 0))
            ImageDraw.Draw(row).text((10, 140), v, font=ImageFont.truetype(FONT, 60), fill=(255, 255, 255))
            rows.append(row)
        sheet = Image.new("RGB", (rows[0].width, 500 * 3 + 24), (30, 30, 30))
        for i, r in enumerate(rows):
            sheet.paste(r, (0, i * 512))
        sheet.save(a.sheet)


if __name__ == "__main__":
    main()
