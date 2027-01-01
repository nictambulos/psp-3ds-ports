"""iso_put.py ISO GMV...: puts converted movies into a copy of the game image, over the PSP's own movies, which the 3DS
does not play. The first megabyte of every PMF stays (the game reads it to know the movie). The table that
runtime/rt_movie3ds.c looks for is 1 MB into R6_INTRO.PMF: 'GMVD', movies, then per movie: the two numbers of its name,
bytes, first piece, pieces; from byte 1024 on the pieces: offset, bytes (whole 32 KB but for a movie's last, and 64 more in the first: the header).
Prints the pieces of the image that changed."""
import os, struct, sys
K, KEEP = 32768, 1 << 20
f = open(sys.argv[1], 'r+b'); f.seek(16 * 2048 + 156); r = f.read(34)
def ls(l, n, p):
    f.seek(l * 2048); d = f.read(n); i = 0; o = []
    while i < n:
        k = d[i]
        if not k: i = (i // 2048 + 1) * 2048; continue
        e, s = struct.unpack_from('<I', d, i + 2)[0], struct.unpack_from('<I', d, i + 10)[0]; nm = d[i + 33:i + 33 + d[i + 32]].decode('latin1')
        if nm not in ('\0', '\1'):
            if d[i + 25] & 2: o += ls(e, s, p + nm + '/')
            else: o.append((e * 2048, s, p + nm))
        i += k
    return o
pmf = [x for x in ls(struct.unpack_from('<I', r, 2)[0], struct.unpack_from('<I', r, 10)[0], '') if x[2].endswith('.PMF') and '/MOVIES/' in x[2]]
table = next(e for e, s, p in pmf if p.endswith('R6_INTRO.PMF')) + KEEP
free = []
for e, s, p in sorted(pmf, key=lambda x: -x[1]):
    a, z = e + KEEP, e + s
    if a == table: a += K
    if z - a >= K: free.append([a, (z - a) // K * K])
movies, pieces = [], []
for g in sys.argv[2:]:
    d = open(g, 'rb').read(); n = os.path.basename(g); at = 0; first = len(pieces)
    assert d[:4] == b'GMV1'
    while at < len(d):
        a, room = free[0]; k = min(room - (0 if at else K - 64), len(d) - at)  # whole reads after the 64 byte header
        f.seek(a); f.write(d[at:at + k]); pieces.append((a, k)); at += k; u = (k + K - 1) // K * K
        free[0][0] += u; free[0][1] -= u
        if not free[0][1]: free.pop(0)
    movies.append((int(n[:8], 16), int(n[9:17], 16), len(d), first, len(pieces) - first))
assert len(movies) <= 50 and len(pieces) <= 128
t = (b'GMVD' + struct.pack('<I', len(movies)) + b''.join(struct.pack('<5I', *m) for m in movies)).ljust(1024, b'\0') + b''.join(struct.pack('<2I', *p) for p in pieces)
f.seek(table); f.write(t.ljust(2048, b'\0')); f.close()
f = open(sys.argv[1], 'rb')
for g, m in zip(sys.argv[2:], movies):
    d = b''
    for a, k in pieces[m[3]:m[3] + m[4]]: f.seek(a); d += f.read(k)
    assert d == open(g, 'rb').read(), g
for a, k in [(table, 2048)] + pieces: print(a, k)
print(len(movies), 'movies,', len(pieces), 'pieces,', sum(x[1] for x in free) // 1000000, 'MB left, table at', table, file=sys.stderr)
