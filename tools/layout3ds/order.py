"""order.py PC_EXE GMON_START GMON_FIGHT NM_3DS OUT
Order of the 3DS program's functions: the ones that run in every frame of play together, callers beside callees, so that
they share instruction cache lines and pages (the ARM11 has 16 KB of cache and few page entries; the program has 5 MB of
code). Input: two gprof files of the PC build made with -pg, one that ends where play begins and one with a fight; the
difference is play alone. NM_3DS: arm nm -S of the console's program. OUT: a file for ld --section-ordering-file.
Method: C3 (Ottoni and Maher), each function goes after the one that calls it most, in groups of up to a page."""
import bisect, collections, struct, subprocess, sys
exe, g0, g1, nm3, out = sys.argv[1:6]
second = sys.argv[6:]  # functions of the second core (the list translator), kept together after the game's
syms = sorted((int(p[0], 16), p[2]) for p in (l.split() for l in subprocess.check_output(['nm', exe], text=True).splitlines()) if len(p) == 3 and p[1] in 'tT')
at = [a for a, _ in syms]
name = lambda pc: syms[bisect.bisect_right(at, pc) - 1][1]
def arcs(p):
    d = open(p, 'rb').read(); assert d[:4] == b'gmon'; i = 20; r = collections.Counter()
    while i < len(d):
        t = d[i]; i += 1
        if t == 0: n = struct.unpack_from('<QQi', d, i)[2]; i += 40 + 2 * n
        elif t == 1:
            f, s, c = struct.unpack_from('<QQI', d, i); i += 20
            r[name(f) if f else '', name(s)] += c
        else: raise SystemExit('tag %d' % t)
    return r
a, b = arcs(g0), arcs(g1)
play = {k: v - a[k] for k, v in b.items() if v > a[k]}
size = {}
for l in open(nm3):
    p = l.split()
    if len(p) == 4 and p[2] in 'tT': size[p[3]] = int(p[1], 16)
calls = collections.Counter(); best = {}
for (f, s), c in play.items():
    if s not in size: continue
    calls[s] += c
    if f in size and f != s and c > best.get(s, (0, ''))[0]: best[s] = (c, f)
FRAMES = 1750  # game pictures between the two files
hot = [f for f in calls if calls[f] >= FRAMES // 8]
group = {f: [f] for f in hot}; gsize = {f: size[f] for f in hot}
for f in sorted(hot, key=lambda f: -calls[f] / max(size[f], 1)):
    c = best.get(f, (0, ''))[1]
    if c not in group or group[c] is group[f]: continue
    x, y = group[c], group[f]; n = sum(size[k] for k in x) + sum(size[k] for k in y)
    if n > 4096: continue
    x += y
    for k in y: group[k] = x
seen, order = set(), []
u = {id(g): g for g in group.values()}.values()
for g in sorted(u, key=lambda g: -sum(calls[k] for k in g) / sum(size[k] for k in g)):
    order += g
order = [f for f in order if f not in second] + [f for f in second if f in size]
with open(out, 'w') as o:  # (.crt0: the program's entry, must stay first)
    o.write('.text : {\n  *(.crt0)\n  *(.init)\n' + ''.join('  *(.text.%s)\n  *(.text.hot.%s)\n' % (f, f) for f in order) + '}\n')
tot = sum(size.values())
print('%d functions, %d run in play, %d hot: %d KB of %d KB' % (len(size), len(calls), len(order), sum(size[f] for f in order) // 1024, tot // 1024))
print('top:', ', '.join('%s %d/cuadro %dB' % (f, calls[f] // FRAMES, size[f]) for f in sorted(order, key=lambda f: -calls[f] * size[f])[:25]))
