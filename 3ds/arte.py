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
def paint(w, h, big, sub):
    s = 4; im = Image.new("RGB", (w * s, h * s)); d = ImageDraw.Draw(im); p, q = rgb(top), rgb(low)
    for y in range(h * s): d.line([(0, y), (w * s, y)], fill=tuple(int(p[i] + (q[i] - p[i]) * y / (h * s)) for i in range(3)))
    cw, ch = (w * 0.84, h * 0.46) if sub else (w * 0.88, h * 0.42)   # a handheld console
    x, y = (w - cw) / 2, h * (0.14 if sub else 0.13); box = lambda *v: [k * s for k in v]
    d.rounded_rectangle(box(x, y, x + cw, y + ch), ch * s * 0.45, fill="#0b0f17", outline=ink, width=int(s * (1.6 if sub else 1)))
    d.rectangle(box(x + cw * 0.24, y + ch * 0.17, x + cw * 0.76, y + ch * 0.83), fill=top)
    cx, cy, r = x + cw * 0.12, y + ch * 0.5, ch * 0.17
    d.rectangle(box(cx - r, cy - r / 3, cx + r, cy + r / 3), fill=ink); d.rectangle(box(cx - r / 3, cy - r, cx + r / 3, cy + r), fill=ink)
    for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
        ax, ay, e = x + cw * 0.88 + dx * r * 0.8, cy + dy * r * 0.8, r * 0.34; d.ellipse(box(ax - e, ay - e, ax + e, ay + e), fill=ink)
    d.text((w * s / 2, h * s * (0.77 if sub else 0.78)), big, font=font(int(h * s * (0.15 if sub else 0.34))), fill=ink, anchor="mm")
    if sub: d.text((w * s / 2, h * s * 0.92), sub, font=font(int(h * s * 0.075)), fill="#cbd5e1", anchor="mm")
    return im.resize((w, h), Image.LANCZOS)
paint(48, 48, a, "").save(out / "icono.png")
paint(256, 128, b, "port no oficial · PSP Recomp 3DS").convert("RGBA").save(out / "banner.png")
with wave.open(str(out / "silencio.wav"), "wb") as w: w.setnchannels(2); w.setsampwidth(2); w.setframerate(22050); w.writeframes(bytes(22050 * 2))
