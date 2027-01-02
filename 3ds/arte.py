"""arte.py GAME DIR: icon, banner and a silent sound for the 3DS menu, drawn here (nothing of the games' art)."""
import sys, wave
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont
game, out = sys.argv[1], Path(sys.argv[2])
top, low, ink, a, b = {"UCES01401": ("#7f1d1d", "#1c0a0a", "#fde68a", "GoS", "GHOST OF SPARTA"), "ULES01372": ("#3f4a2c", "#12160d", "#fb923c", "PW", "PEACE WALKER")}[game]
def rgb(h): return tuple(int(h[i:i + 2], 16) for i in (1, 3, 5))
def font(n):
    for f in ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf"):
        if Path(f).exists(): return ImageFont.truetype(f, n)
    return ImageFont.load_default(n)
def mark(d, cx, cy, r):
    """The logo, r = half its height: a helmet over two blades, or a star on the sign of peace. Drawn here."""
    P = lambda *v: [(cx + x * r, cy + y * r) for x, y in v]
    if game == "UCES01401":
        for k in (-1, 1):  # blades, with their edge lit
            d.polygon(P((k * 1.00, -0.95), (k * 0.62, -0.78), (-k * 0.62, 0.66), (-k * 0.46, 0.80), (k * 0.92, -0.52)), fill="#9ca3af")
            d.polygon(P((k * 1.00, -0.95), (k * 0.80, -0.68), (-k * 0.54, 0.73), (-k * 0.46, 0.80), (k * 0.92, -0.52)), fill="#f3f4f6")
            d.line(P((-k * 0.78, 0.50), (-k * 0.34, 0.92)), fill="#b45309", width=int(r * 0.13))
            d.line(P((-k * 0.56, 0.72), (-k * 0.84, 0.98)), fill="#78350f", width=int(r * 0.15))
        d.pieslice([cx - r * 0.74, cy - r * 1.0, cx + r * 0.74, cy + r * 0.5], 180, 360, fill="#dc2626")  # crest
        d.pieslice([cx - r * 0.60, cy - r * 0.78, cx + r * 0.60, cy + r * 0.5], 180, 360, fill="#1c0a0a")
        helm = ((-0.54, -0.12), (-0.50, -0.42), (-0.30, -0.64), (0, -0.72), (0.30, -0.64), (0.50, -0.42), (0.54, -0.12), (0.50, 0.42), (0.20, 0.86), (0.09, 0.60), (0.09, 0.06),
                (-0.09, 0.06), (-0.09, 0.60), (-0.20, 0.86), (-0.50, 0.42))
        d.polygon(P(*helm), fill="#fbbf24")
        d.polygon(P(*[(x, y) for x, y in helm if x >= 0]), fill="#d97706")
        for k in (-1, 1): d.polygon(P((k * 0.12, 0.10), (k * 0.42, -0.06), (k * 0.40, 0.12), (k * 0.14, 0.26)), fill="#1c0a0a")  # eyes
        d.polygon(P((-0.06, -0.70), (0.06, -0.70), (0.08, 0.28), (0, 0.40), (-0.08, 0.28)), fill="#fde68a")
    else:
        import math
        w = int(r * 0.15)
        d.ellipse([cx - r * 0.92, cy - r * 0.92, cx + r * 0.92, cy + r * 0.92], outline="#fb923c", width=w)
        for a in (90, 270, 45, 135):  # the sign of peace
            q = math.radians(a); d.line([(cx, cy), (cx + math.cos(q) * r * 0.85, cy + math.sin(q) * r * 0.85)], fill="#fb923c", width=w)
        d.polygon(P((0, -0.50), (0.17, -0.12), (0.56, -0.08), (0.27, 0.18), (0.35, 0.56), (0, 0.36), (-0.35, 0.56), (-0.27, 0.18), (-0.56, -0.08), (-0.17, -0.12)), fill="#f8fafc")
def back(w, h, s):
    """A light in the middle that fades to the edges."""
    im = Image.new("RGB", (w, h)); px = im.load(); p, q = rgb(top), rgb(low)
    for y in range(h):
        for x in range(w):
            k = min(1, (((x - w * (0.5 if w == h else 0.24)) / (w * (0.62 if w == h else 0.5))) ** 2 + ((y - h * 0.45) / (h * 0.75)) ** 2) ** 0.5)
            px[x, y] = tuple(int(p[i] + (q[i] - p[i]) * k) for i in range(3))
    return im.resize((w * s, h * s), Image.BICUBIC)
def icon(n):
    s = 8; im = back(n, n, s); d = ImageDraw.Draw(im); mark(d, n * s / 2, n * s * 0.5, n * s * 0.43)
    d.rectangle([0, 0, n * s - 1, n * s - 1], outline=ink, width=s)
    return im.resize((n, n), Image.LANCZOS)
def banner(w, h):
    s = 4; im = back(w, h, s); d = ImageDraw.Draw(im); mark(d, w * s * 0.235, h * s * 0.49, h * s * 0.41)
    one, two = b.rsplit(" ", 1) if game == "ULES01372" else ("GHOST OF", "SPARTA")
    for i, t in enumerate((one, two)):
        n = int(h * s * 0.25)
        while d.textlength(t, font=font(n)) > w * s * 0.48: n -= 2
        y = h * s * (0.27 + 0.27 * i)
        d.text((w * s * 0.715 + s, y + s), t, font=font(n), fill="#000000", anchor="mm"); d.text((w * s * 0.715, y), t, font=font(n), fill=ink, anchor="mm")
    d.line([(w * s * 0.48, h * s * 0.72), (w * s * 0.95, h * s * 0.72)], fill=ink, width=s)
    d.text((w * s * 0.715, h * s * 0.83), "port no oficial", font=font(int(h * s * 0.085)), fill="#cbd5e1", anchor="mm")
    d.rectangle([0, 0, w * s - 1, h * s - 1], outline=ink, width=s * 2)
    return im.resize((w, h), Image.LANCZOS)
icon(48).save(out / "icono.png")
banner(256, 128).convert("RGBA").save(out / "banner.png")
with wave.open(str(out / "silencio.wav"), "wb") as w: w.setnchannels(2); w.setsampwidth(2); w.setframerate(22050); w.writeframes(bytes(22050 * 2))
