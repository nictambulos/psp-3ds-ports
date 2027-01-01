"""Peace Walker links its stage module w00s01a.prx to the main program by itself: besides the module's own relocations,
which a loader applies, the references to the main program (at 0x08804000) get that
address, or its data's, added. Which words those are
is not written in the module, so links_w00s01a.bin lists them: positions and kinds only, nothing of the game's.

    link_w00s01a.py PRX OUT    writes the module as the game has it in memory at 0x08DF3700 (code and constants)"""
import struct, sys, zlib
from pathlib import Path
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import pspelf

BASE, MAIN = 0x08DF3700, 0x08804000
TEXT_CRC = 0x9EF5D08D  # what runtime/rt_prxload.c asks for

DATA = 0x08B87440                    # where the main program's data starts
def apply(word, kind):
    if kind == 0: return (word & 0xFC000000) | ((word + (MAIN >> 2)) & 0x03FFFFFF)             # j, jal
    if kind == 1: return (word + DATA) & 0xFFFFFFFF                                             # a whole address
    if kind == 2: return (word + MAIN) & 0xFFFFFFFF
    add = {3: DATA & 0xFFFF, 4: MAIN & 0xFFFF,                                                  # low halves
           5: DATA >> 16, 6: (DATA >> 16) + 1, 7: (MAIN >> 16) + 1}[kind]                       # high ones, and with carry
    return (word & 0xFFFF0000) | ((word + add) & 0xFFFF)

def link(prx):
    m = pspelf.PspModule.parse(prx); m.load(BASE)
    img, at = bytearray(m.image), 0
    table = (HERE / "links_w00s01a.bin").read_bytes()
    for v in struct.unpack("<%dH" % (len(table) // 2), table):  # words since the last one, and the kind
        at += (v >> 4) * 4
        if v & 15 == 15: continue  # (only moves on)
        struct.pack_into("<I", img, at, apply(struct.unpack_from("<I", img, at)[0], v & 15))
    t = m.section(".text")
    if zlib.crc32(img[t.addr:t.addr + t.size]) != TEXT_CRC:
        sys.exit("w00s01a.prx: not the version this port knows (ULES01372)")
    return bytes(img)

if __name__ == "__main__":
    Path(sys.argv[2]).write_bytes(link(Path(sys.argv[1]).read_bytes()))
