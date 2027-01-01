#!/usr/bin/env python3
"""subs.py GAME.iso OUTDIR FONT.otf [preview.png]
Subtitles of Ghost of Sparta's movies for the 3DS, drawn beforehand from the game's own text files. Writes
OUTDIR/subs.bin, read by runtime/rt_movie3ds.c: 'GMSA', count, then per movie and language: the two numbers of the movie's
name, channel (0 English, 1 French, 2 German, 3 Italian, 4 Spanish), offset (u32). There:
 'GMS1', count, then per subtitle: first picture, picture after the last, offset (u32), width, height (u16), r, g, b,
 1 at the top of the screen (u8); then the bitmaps, LA4, 512 wide, in the chip's order (tiles of 8 x 8)."""
import struct, sys
from PIL import Image, ImageDraw, ImageFont

f = open(sys.argv[1], 'rb')
def rd(l, n): f.seek(l * 2048); return f.read(n)
def ls(l, n):
    d, i, o = rd(l, n), 0, []
    while i < n:
        k = d[i]
        if not k: i = (i // 2048 + 1) * 2048; continue
        o.append((d[i + 33:i + 33 + d[i + 32]].decode('latin1').split(';')[0], *struct.unpack('<I4xI', d[i + 2:i + 14]))); i += k
    return o[2:]
def go(path):
    p = rd(16, 2048); c = struct.unpack('<I', p[158:162])[0], struct.unpack('<I', p[166:170])[0]
    for s in path.split('/'): c = [x for x in ls(*c) if x[0] == s][0][1:]
    return ls(*c)

def parse(d):
    """[(first picture, length, style, text)] of one of the game's packs"""
    times, blob, strings = (d.find(bytes.fromhex(h)) for h in ('1d41f37f', '61b38ba2', 'c1fc10a6'))
    if min(times, blob, strings) < 0: return []
    text = d[blob + 12:blob + 12 + struct.unpack_from('<I', d, blob + 8)[0]]
    names = {}
    for i in range(struct.unpack_from('<H', d, strings + 8)[0]):
        h, o, _, st = struct.unpack_from('<4I', d, strings + 12 + i * 16)
        names[h] = st, text[o:text.index(b'\0', o)].decode('utf8')
    out = []
    for i in range(struct.unpack_from('<H', d, times + 8)[0]):
        a, n, h = struct.unpack_from('<HHI', d, times + 12 + i * 8)
        out.append((a, n & 0x7FFF, *names[h]))
    return out

COLOUR = {0x513F1B70: (0xD8, 0xB4, 0xA0), 0x1F40452B: (0xD3, 0xCE, 0xB0), 0xB4618A0C: (0xD8, 0xD8, 0xD8)}
HINT = 0x6823802B
SS = 4  # drawn larger and reduced
fonts = {}
def font(s):
    if s not in fonts: fonts[s] = ImageFont.truetype(sys.argv[3], s)
    return fonts[s]
def runs(line):  # small capitals
    o = []
    for ch in line:
        big = not ch.islower()
        if o and o[-1][1] == big: o[-1][0] += ch.upper()
        else: o.append([ch.upper(), big])
    return o
def draw(text, size, lead):
    """(luminance, alpha) images, 400 wide; the letters get a dark edge"""
    lines = text.split('\n')
    while True:
        F = {True: font(size * SS), False: font(int(size * .8 * SS))}
        w = [sum(F[b].getlength(t) for t, b in runs(l)) for l in lines]
        if max(w) <= 394 * SS: break
        size -= 1
    H = len(lines) * lead + 6
    m = Image.new('L', (400 * SS, H * SS), 0)
    d = ImageDraw.Draw(m)
    for i, l in enumerate(lines):
        x, y = (400 * SS - w[i]) / 2, (i * lead + lead - 1) * SS
        for t, b in runs(l): d.text((x, y), t, font=F[b], fill=255, anchor='ls'); x += F[b].getlength(t)
    face = m.resize((400, H), Image.LANCZOS)
    e = Image.new('L', (400 * SS, H * SS), 0)
    d = ImageDraw.Draw(e)
    for i, l in enumerate(lines):
        x, y = (400 * SS - w[i]) / 2, (i * lead + lead - 1) * SS
        for t, b in runs(l): d.text((x, y), t, font=F[b], fill=255, anchor='ls', stroke_width=int(1.4 * SS), stroke_fill=255); x += F[b].getlength(t)
    edge = e.resize((400, H), Image.LANCZOS)
    fp, ep = face.load(), edge.load()
    for y in range(H):
        k = 1 - .22 * ((y % lead) / lead)
        for x in range(400):
            a = max(fp[x, y], ep[x, y])
            ep[x, y] = a
            fp[x, y] = int(fp[x, y] * k)  # (black edge under it: luminance is the letter's share)
    return face, edge

MORTON = [[(x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3 for x in range(8)] for y in range(8)]
def tiles(face, edge):
    H = (face.height + 7) & ~7
    o = bytearray(512 * H)
    fp, ep = face.load(), edge.load()
    for y in range(face.height):
        for x in range(400):
            a = ep[x, y]
            if a: o[(y >> 3) * 4096 + (x >> 3) * 64 + MORTON[y & 7][x & 7]] = min(15, (fp[x, y] + 8) // 17) << 4 | min(15, (a + 8) // 17)
    return o, H

show, files = [], []
pmf = {n[:-4]: (l, s) for n, l, s in go('PSP_GAME/USRDIR/MOVIES') if n.endswith('.PMF')}
total = 0
for ch, lang in enumerate(('ENGLISH', 'FRENCH', 'GERMAN', 'ITALIAN', 'SPANISH')):
    for n, l, s in go('PSP_GAME/USRDIR/DATA/' + lang):
        if n[:-4] not in pmf: continue
        h = rd(pmf[n[:-4]][0], 96)
        name = '%08X_%08X' % (int.from_bytes(h[12:16], 'big'), int.from_bytes(h[0x5a:0x60], 'big') & 0xffffffff)
        ents, data = [], b''
        for a, k, style, text in sorted(parse(rd(l, s)), key=lambda e: e[0]):
            if style == HINT:  # (its drawing of the button is in the game's own font)
                i = [i for i, c in enumerate(text) if c >= '\ue000']
                if i: text = text[:i[0]] + 'SELECT' + text[i[-1] + 1:]
            elif style not in COLOUR: print('style %08X?' % style, n, text)
            face, edge = draw(text, 13 if style == HINT else 17, 17)
            t, H = tiles(face, edge)
            assert H <= 64, (n, text)
            ents.append((a, a + k, H, COLOUR.get(style, (255, 255, 255)), style == HINT, len(data))); data += t
            if ch == 4 and n == 'R6_INTRO.BIN': show.append((face, edge, COLOUR.get(style, (255, 255, 255))))
        if not ents: continue
        base = 8 + 20 * len(ents)
        o = b'GMS1' + struct.pack('<I', len(ents))
        for a, b, H, c, top, off in ents: o += struct.pack('<IIIHH4B', a, b, base + off, 400, H, *c, top)
        files.append((name, ch, o + data))
        total += len(ents)
with open(sys.argv[2] + '/subs.bin', 'wb') as o:
    at = 8 + 16 * len(files)
    o.write(b'GMSA' + struct.pack('<I', len(files)))
    for n, c, d in files: o.write(struct.pack('<4I', int(n[:8], 16), int(n[9:], 16), c, at)); at += len(d)
    for n, c, d in files: o.write(d)
print(total, 'subtitles')
if len(sys.argv) > 4:
    im = Image.new('RGB', (1200, 70 * ((len(show) + 2) // 3)), (90, 70, 60))
    for i, (a, b, c) in enumerate(show):
        col = Image.merge('RGB', [a.point(lambda v, k=k: v * k // 255) for k in c])
        im.paste(col, (i % 3 * 400, i // 3 * 70), b)
    im.save(sys.argv[4])
