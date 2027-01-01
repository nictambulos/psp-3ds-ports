"""elf3dsx.py IN.elf OUT.3dsx [ICON.smdh]: the last step of a homebrew build, for PSP-Recomp-3DS.exe (on Linux devkitPro's 3dsxtool does it).
Written from the format's description (3dbrew.org/wiki/3DSX_Format). The ELF has to be linked with --emit-relocs, from address 0 on:
a 3DSX is three segments (code, constants, data) and the places in them where an address is to be moved to where it is loaded."""
import struct, sys
from array import array
from pathlib import Path

PAGE = 0x1000
up = lambda n: (n + PAGE - 1) & -PAGE

def convert(elf, smdh=b""):
    if elf[:7] != b"\x7fELF\1\1\1" or struct.unpack_from("<H", elf, 18)[0] != 40: raise ValueError("not a 32-bit ARM ELF")
    phoff, shoff = struct.unpack_from("<II", elf, 28); phsize, phnum, shsize, shnum = struct.unpack_from("<4H", elf, 42)
    segs = []
    for i in range(phnum):
        kind, off, va, _, fsize, msize, flags, _ = struct.unpack_from("<8I", elf, phoff + i * phsize)
        if kind == 1 and msize: segs.append((va, off, fsize, msize, flags))
    segs.sort()
    if [s[4] & 7 for s in segs] != [5, 4, 6]: raise ValueError("code, constants and data were expected")
    base = segs[0][0]; at = base
    for va, _, _, msize, _ in segs:
        if va != at: raise ValueError("the segments do not follow one another")
        at = up(va + msize)
    top = at
    which = lambda a: 0 if a < segs[1][0] else 1 if a < segs[2][0] else 2
    data = [bytearray(elf[off:off + fsize]) for _, off, fsize, _, _ in segs]
    for d in data: d += bytes(-len(d) % 4)
    words = []
    for d in data:
        w = array("I"); w.frombytes(d); words.append(w)
    heads = [struct.unpack_from("<10I", elf, shoff + i * shsize) for i in range(shnum)]
    places = [[set(), set()] for _ in segs]  # (absolute, relative)
    for _, kind, _, _, off, size, link, info, _, _ in heads:
        if kind != 9 or not heads[info][2] & 2: continue  # REL, of something that is loaded
        symbols = heads[link][4]
        for a, i in struct.iter_unpack("<II", elf[off:off + size]):
            if not heads[info][3] <= a < heads[info][3] + heads[info][5]: continue  # left over from what the linker took out
            t = i & 255
            if t not in (2, 38, 3, 41, 42, 107): continue  # ABS32 and TARGET1; REL32, TARGET2, PREL31 and TLS_IE32
            _, value, _, sinfo, _, sect = struct.unpack_from("<IIIBBH", elf, symbols + (i >> 8) * 16)
            if sect == 0 and sinfo >> 4 == 2: continue  # weak, and nobody has it: stays at 0
            if sect == 0xFFF1 and not base <= value < top: continue
            s = which(a); o = a - segs[s][0]
            if o % 4: raise ValueError("an address is out of place at %#x" % a)
            if o // 4 >= len(words[s]): continue
            if t in (2, 38):
                to = words[s][o // 4]
                if base <= to <= top: words[s][o // 4] = to - base; places[s][0].add(o // 4)
                else: raise ValueError("the address at %#x points outside: %#x" % (a, to))
            elif o // 4 not in places[s][1]:
                to = words[s][o // 4]
                if t == 42: to = (to & 0x7FFFFFFF) - ((to & 0x40000000) << 1)  # 31 bits, signed
                to = (to + a) & 0xFFFFFFFF
                if base <= to < top and which(to) != s:  # (inside a segment nothing changes)
                    words[s][o // 4] = (to - base) | (1 << 28 if t == 42 else 0); places[s][1].add(o // 4)
    tables = []; counts = []
    for kinds in places:
        for p in kinds:  # runs of words to skip, then words to change, of at most 65535 each
            out = array("H"); last = 0; p = sorted(p); i = 0
            while i < len(p):
                j = i + 1
                while j < len(p) and p[j] == p[j - 1] + 1: j += 1
                skip, n = p[i] - last, j - i; last = p[j - 1] + 1; i = j
                while skip > 65535: out.extend((65535, 0)); skip -= 65535
                while n > 65535: out.extend((skip, 65535)); skip = 0; n -= 65535
                out.extend((skip, n))
            tables.append(out.tobytes()); counts.append(len(out) // 2)
    bss = ((segs[2][3] + 3) & -4) - len(data[2])
    head = 0x20 + (12 if smdh else 0)
    body = b"".join(w.tobytes() for w in words) + b"".join(tables)
    start = head + 24
    out = struct.pack("<4sHHIIIIII", b"3DSX", head, 8, 0, 0, len(data[0]), len(data[1]), len(data[2]) + bss, bss)
    if smdh: body += bytes(-(start + len(body)) % 4); out += struct.pack("<III", start + len(body), len(smdh), 0)
    return out + struct.pack("<6I", *counts) + body + smdh

if __name__ == "__main__":
    Path(sys.argv[2]).write_bytes(convert(Path(sys.argv[1]).read_bytes(), Path(sys.argv[3]).read_bytes() if sys.argv[3:] else b""))
