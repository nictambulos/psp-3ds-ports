#!/usr/bin/env python3
"""Recompile a post-relocation live PSP PRX dump into fast native C linked alongside the EBOOT."""
from __future__ import annotations

import argparse
import re
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "recomp"))

import pspelf
import recomp as rc
import emitfast as ef
from allegrex import decode, BRANCH, JUMP, CALL, JALR, JR, TRAP
from emitc import Program


def load_eboot_table(eboot_dir: Path) -> set[int]:
    addrs: set[int] = set()
    tbl = (eboot_dir / "table.c").read_text(encoding="utf-8")
    for m in re.finditer(r"\{0x([0-9A-Fa-f]+)u,\s*\(RtFunc\)f_([0-9A-Fa-f]+)\}", tbl):
        addrs.add(int(m.group(1), 16))
    return addrs


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True)
    ap.add_argument("--live", required=True)
    ap.add_argument("--base", required=True)
    ap.add_argument("--name", required=True)
    ap.add_argument("--eboot-dir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--nids", default=str(ROOT / "re" / "out" / "psp_nids_ppsspp.tsv"))
    ap.add_argument("--chunks", type=int, default=16)
    args = ap.parse_args()

    base = int(args.base, 16)
    mod = pspelf.PspModule.parse(Path(args.elf).read_bytes())
    mod.load(base)
    live = Path(args.live).read_bytes()
    assert len(live) == len(mod.image), f"live size {len(live)} != image size {len(mod.image)}"
    mod.image = bytearray(live)

    text_sec = mod.section(".text")
    text_lo = base + text_sec.addr
    text_size = text_sec.size
    text_crc = zlib.crc32(live[text_sec.addr : text_sec.addr + text_size]) & 0xFFFFFFFF

    # Pick a verification word in .text (prefer a patched jal into EBOOT, else first non-zero word)
    check_off = text_sec.addr
    check_word = struct.unpack_from("<I", live, check_off)[0]
    for off in range(text_sec.addr, min(text_sec.addr + text_size, text_sec.addr + 0x2000), 4):
        w = struct.unpack_from("<I", live, off)[0]
        if (w >> 26) == 3:
            t = (w & 0x03FFFFFF) << 2
            if 0x08804000 <= t < 0x08D643C0:
                check_off = off
                check_word = w
                break

    nids = rc.load_nids(Path(args.nids)) if args.nids and Path(args.nids).exists() else {}
    imp_by_addr: dict[int, tuple[str, int, str]] = {}
    try:
        for imp in mod.imports():
            nm = nids.get(imp.nid, f"{imp.library}_{imp.nid:08X}")
            imp_by_addr[imp.stub] = (imp.library, imp.nid, nm)
    except Exception:
        pass

    eboot_funcs = load_eboot_table(Path(args.eboot_dir))
    fninfos, jumptables = rc.auto_analyze(mod)

    # Complete function bodies (exact same CFG walk as recomp.py)
    code = rc.code_sections(mod)
    def in_code(a: int) -> bool:
        return any(lo <= a < hi for lo, hi in code)

    for e, fi in fninfos.items():
        body, work = set(fi.addrs), [e]
        seen = set()
        while work:
            pc = work.pop()
            if pc in seen or not in_code(pc) or (pc != e and pc in fninfos):
                continue
            seen.add(pc)
            i = fi.insns.get(pc) or decode(mod.u32(pc), pc)
            if i.op == "invalid":
                continue
            body.add(pc)
            if i.has_delay_slot:
                body.add(pc + 4)
                if i.flow == BRANCH:
                    work += [i.target, pc + 8]
                elif i.flow == JUMP:
                    work.append(i.target)
                elif i.flow in (CALL, JALR):
                    work.append(pc + 8)
                elif i.flow == JR and i.rs != 31:
                    work += jumptables.get(pc, [])
            elif i.flow != TRAP:
                work.append(pc + 4)
        if len(body) > len(fi.addrs):
            for pc in body - set(fi.addrs):
                i = decode(mod.u32(pc), pc)
                fi.insns[pc] = i
                fi.has_vfpu |= i.is_vfpu
                fi.has_jalr |= i.flow == JALR
                fi.has_indirect_jr |= i.flow == JR and i.rs != 31
            fi.addrs = sorted(body)

    prog = Program(mod.u32, fninfos, jumptables, {}, set(fninfos))
    funcs: dict[int, ef.Func] = {}
    for e, fi in fninfos.items():
        f = ef.build(fi, prog)
        f.taken = True  # uniform RtFast signature so EBOOT/interpreter can call any function
        funcs[e] = f

    ef.noreturn(funcs)

    # Collect all external call/tail targets (EBOOT functions or other modules)
    ext_targets = sorted({
        t
        for f in list(funcs.values())
        for b in f.blocks.values()
        for t in [it.g for it in b.items if it.k == "call"] + ([b.term[1]] if b.term[0] == "tail" else [])
        if t not in funcs
    })
    eboot_hits = 0
    for e in ext_targets:
        f = ef.Func(e, "ext")
        f.taken = True
        f.livein = ef.ARGS
        f.maydef = ef.CLOB
        f.gives = ef.RET
        f.nosp = False
        f.runtime = "EXT"
        funcs[e] = f
        if e in eboot_funcs:
            eboot_hits += 1

    print(
        f"[{args.name}] {len(funcs) - len(ext_targets)} PRX funcs, {len(ext_targets)} external targets "
        f"({eboot_hits} direct EBOOT), text={text_lo:#010x}+{text_size:#x}, crc={text_crc:#010x}, "
        f"check +{check_off:#x}={check_word:#010x}"
    )

    an = ef.Analysis(funcs)
    em = ef.Emitter(an, prog)

    orig_proto = em.proto
    orig_call = em.call

    def custom_proto(f):
        if f.runtime == "EXT":
            p = [f"uint32_t r{r}" for r in ef.NAT_I] + [f"float F{r - 32}" for r in ef.NAT_F]
            return f"uint32_t prx_{args.name}_ext_{f.entry:08X}({', '.join(p)})"
        return orig_proto(f)

    def custom_call(g, it_undef, live_after, ra, tail=False):
        gf = em.funcs[g]
        if gf.runtime == "EXT":
            out = []
            for r in ef.bits(ef.ARGS & ~it_undef):
                if r in ef.NAT_I or r in ef.NAT_F:
                    continue
                if (em.f.ldefs >> r) & 1 or (ef.SAVED >> r) & 1:
                    out.append(f"{ef.cname(r)} = {ef.rname(r)};")
                    em.note(ef.bit(r))
            em.note(ef.mask(ef.NAT_I + ef.NAT_F))
            a = ", ".join(ef.rname(r) for r in ef.NAT_I + ef.NAT_F)
            return " ".join(out), f"prx_{args.name}_ext_{g:08X}({a})"
        return orig_call(g, it_undef, live_after, ra, tail=tail)

    em.proto = custom_proto
    em.call = custom_call

    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    for old in out_dir.glob("*.c"):
        old.unlink()
    for old in out_dir.glob("*.h"):
        old.unlink()

    prx_entries = sorted(e for e, f in funcs.items() if f.runtime != "EXT" and not f.stub)

    hdr = ["#pragma once", '#include "psp_fast.h"', ""]
    for e in ext_targets:
        p = [f"uint32_t r{r}" for r in ef.NAT_I] + [f"float F{r - 32}" for r in ef.NAT_F]
        a = [f"r{r}" for r in ef.NAT_I] + [f"F{r - 32}" for r in ef.NAT_F]
        if e in imp_by_addr:
            lib, nid, nm = imp_by_addr[e]
            hdr.append(
                f"static inline uint32_t prx_{args.name}_ext_{e:08X}({', '.join(p)}) "
                f'{{ RT_STUB(0x{nid:08X}u, "{lib}", "{nm}"); }}'
            )
        elif e in eboot_funcs:
            hdr.append(f"extern void f_{e:08X}(void);")
            hdr.append(
                f"static inline uint32_t prx_{args.name}_ext_{e:08X}({', '.join(p)}) "
                f"{{ return ((RtFast)(void *)f_{e:08X})({', '.join(a)}); }}"
            )
        else:
            hdr.append(
                f"static inline uint32_t prx_{args.name}_ext_{e:08X}({', '.join(p)}) "
                f"{{ return RT_FN(0x{e:08X}u)({', '.join(a)}); }}"
            )
    hdr.append("")
    for e in prx_entries:
        hdr.append(f"{em.proto(funcs[e])};")
    (out_dir / f"prx_{args.name}_funcs.h").write_text("\n".join(hdr) + "\n", encoding="utf-8")

    n_chunks = max(1, min(args.chunks, len(prx_entries)))
    per = (len(prx_entries) + n_chunks - 1) // n_chunks
    for ci in range(n_chunks):
        chunk = prx_entries[ci * per : (ci + 1) * per]
        if not chunk:
            continue
        lines = [f'#include "prx_{args.name}_funcs.h"', ""]
        for e in chunk:
            lines.append(f"/* {funcs[e].name} */")
            lines.append(em.emit(funcs[e]))
        (out_dir / f"prx_{args.name}_{ci:03d}.c").write_text("\n".join(lines), encoding="utf-8")

    tbl = [
        f'#include "prx_{args.name}_funcs.h"',
        "",
        f"const uint32_t rt_prx_{args.name}_base = 0x{base:08X}u;",
        f"const uint32_t rt_prx_{args.name}_text_off = 0x{text_sec.addr:08X}u;",
        f"const uint32_t rt_prx_{args.name}_text_size = 0x{text_size:08X}u;",
        f"const uint32_t rt_prx_{args.name}_crc = 0x{text_crc:08X}u;",
        f"const uint32_t rt_prx_{args.name}_check_off = 0x{check_off:08X}u;",
        f"const uint32_t rt_prx_{args.name}_check_word = 0x{check_word:08X}u;",
        f"const RtFuncEntry rt_prx_{args.name}_funcs[] = {{",
    ]
    for e in prx_entries:
        tbl.append(f"  {{0x{e:08X}u, (RtFunc)f_{e:08X}}},")
    tbl.append("};")
    tbl.append(f"const size_t rt_prx_{args.name}_count = {len(prx_entries)};")
    (out_dir / f"prx_{args.name}_table.c").write_text("\n".join(tbl) + "\n", encoding="utf-8")
    print(f"[{args.name}] wrote {n_chunks} chunks + table to {out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
