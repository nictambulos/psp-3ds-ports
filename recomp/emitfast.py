"""Whole-program C emitter for slow targets (recomp.py --fast).

emitc.py keeps every guest register in RtCtx; here they are C locals, and a function becomes close to
what a compiler would have made of the original source:

* Callee-saved registers whose prologue save / epilogue restore can be proven are plain locals: the save,
  the restore and (when nothing else needs the guest stack) the stack adjustment disappear. Registers a
  function does not provably preserve ("dirty") go through RtCtx around calls.
* a0-a3 and f12-f19 are passed and v0 is returned natively; other registers a callee needs or returns go
  through RtCtx, only where whole-program liveness says that they matter.
* A register that a callee may change, other than v0 v1 f0 f1, holds nothing after the call: the code that
  seems to read one does it on paths that never run (checked: no function reads one on every path).
* The guest stack pointer lives in RtCtx (written through on every change); RtCtx itself is in a fixed
  host register (`c`, see psp_fast.h).
* A pointer is translated to a host address once per base register and definition (hN next to rN).
* VFPU instructions are C on the register file, with prefixes resolved statically; rare ones still call
  the interpreter (rt_vfpu).

Assumption beyond the code itself: indirectly called functions follow the ABI (caller-saved registers
are dead after the call, except the return registers; callee-saved ones are preserved).
"""
from __future__ import annotations

import json
import os
import struct
import sys
import traceback
from collections import Counter, defaultdict
from pathlib import Path

from allegrex import BRANCH, CALL, JALR, JR, JUMP, TRAP, Insn, decode
from emitc import FCMP, Untranslatable

# --- register numbering ---------------------------------------------------------------------------
F0, HI, LO, FCC = 32, 64, 65, 66
NREG = 67
ANY_CALLED = True  # False: only the functions in generate()'s `taken` are called indirectly (no modules at run time)


def bit(n: int) -> int:
    return 1 << n


def mask(it) -> int:
    m = 0
    for n in it:
        m |= 1 << n
    return m


def bits(m: int):
    while m:
        b = m & -m
        yield b.bit_length() - 1
        m ^= b


ALL = (1 << NREG) - 2  # without r0
SP, FP, RA = bit(29), bit(30), bit(31)
# Callee-saved (gp is constant). Of the floats only the even ones: the game's functions don't restore the odd ones
SAVED = mask(range(16, 24)) | FP | RA | mask(range(F0 + 20, F0 + 32, 2))
ARGS = mask(range(4, 12)) | mask(range(F0 + 12, F0 + 20))
RET = bit(2) | bit(3) | bit(F0) | bit(F0 + 1)
CLOB = ALL & ~SAVED & ~SP & ~bit(28) & ~bit(26) & ~bit(27)  # caller-saved
NAT_I = [4, 5, 6, 7]                       # passed natively
NAT_F = [F0 + n for n in range(12, 20)]
SOFT = 128                                 # bit offset of "maybe an argument" liveness

R3 = {"sllv", "srlv", "srav", "rotrv", "add", "addu", "sub", "subu", "and", "or", "xor", "nor", "slt", "sltu", "max", "min"}
SHI = {"sll", "srl", "sra", "rotr", "wsbh", "wsbw", "seb", "seh", "bitrev"}
IMM = {"addi", "addiu", "slti", "sltiu", "andi", "ori", "xori"}
LOADS = {"lb", "lbu", "lh", "lhu", "lw", "ll"}
STORES = {"sb", "sh", "sw", "swl", "swr"}
FP2 = {"add.s", "sub.s", "mul.s", "div.s"}
FP1 = {"sqrt.s", "abs.s", "mov.s", "neg.s", "round.w.s", "trunc.w.s", "ceil.w.s", "floor.w.s", "cvt.w.s", "cvt.s.w"}
TRAPC = {"teq", "tne", "tge", "tgeu", "tlt", "tltu"}


def usedef(i: Insn) -> tuple[int, int]:
    op = i.op
    rs, rt, rd = bit(i.rs), bit(i.rt), bit(i.rd)
    fs, ft, fd = bit(F0 + i.rd), bit(F0 + i.rt), bit(F0 + i.sa)
    if i.word == 0: u, d = 0, 0
    elif op in R3: u, d = rs | rt, rd
    elif op in SHI: u, d = rt, rd
    elif op in IMM: u, d = rs, rt
    elif op in LOADS: u, d = rs, rt
    elif op in STORES: u, d = rs | rt, 0
    elif op in ("lwl", "lwr", "ins", "sc"): u, d = rs | rt, rt
    elif op == "lui": u, d = 0, rt
    elif op in ("movz", "movn"): u, d = rs | rt | rd, rd
    elif op == "lwc1": u, d = rs, ft
    elif op == "swc1": u, d = rs | ft, 0
    elif op in FP2: u, d = fs | ft, fd
    elif op in FP1: u, d = fs, fd
    elif op.startswith("c.") and op.endswith(".s"): u, d = fs | ft, bit(FCC)
    elif op == "mfc1": u, d = fs, rt
    elif op == "mtc1": u, d = rt, fs
    elif op == "cfc1": u, d = bit(FCC), rt
    elif op == "ctc1": u, d = rt, bit(FCC)
    elif op == "mfhi": u, d = bit(HI), rd
    elif op == "mflo": u, d = bit(LO), rd
    elif op == "mthi": u, d = rs, bit(HI)
    elif op == "mtlo": u, d = rs, bit(LO)
    elif op in ("mult", "multu", "div", "divu"): u, d = rs | rt, bit(HI) | bit(LO)
    elif op in ("madd", "maddu", "msub", "msubu"): u, d = rs | rt | bit(HI) | bit(LO), bit(HI) | bit(LO)
    elif op in ("clz", "clo"): u, d = rs, rd
    elif op == "ext": u, d = rs, rt
    elif op in TRAPC: u, d = rs | rt, 0
    elif op == "mfic": u, d = 0, rt
    elif op == "mtic": u, d = rt, 0
    elif op in ("break", "syscall", "halt", "cop0", "sync", "cache"): u, d = 0, 0
    elif op == "vfpu":
        o = i.word >> 26
        if o == 18: u, d = (0, rt) if i.rs == 3 else (rt, 0)
        elif o in (50, 58, 54, 62): u, d = rs, 0
        else: u, d = 0, 0
    else:
        raise Untranslatable(f"{op} at {i.pc:#x} ({i.word:08x})")
    return u & ALL, d & ALL


def branch_uses(i: Insn) -> int:
    if i.op.startswith("bc1"): return bit(FCC)
    if i.op.startswith("bv"): return 0
    u = bit(i.rs)
    if i.op.rstrip("l") in ("beq", "bne"): u |= bit(i.rt)
    return u & ALL


# --- control-flow graph ---------------------------------------------------------------------------
class Item:
    """One step of a block: an instruction ("i"), a captured branch condition ("cond") or jump register
    ("cap"), a direct call ("call") or an indirect one ("icall")."""
    __slots__ = ("k", "i", "u", "d", "g", "elide", "undef", "ra")

    def __init__(self, k, i=None, u=0, d=0, g=0, ra=0):
        self.k, self.i, self.u, self.d, self.g, self.ra = k, i, u, d, g, ra
        self.elide = False
        self.undef = 0


class Block:
    __slots__ = ("key", "items", "term", "succ", "live_out", "state")

    def __init__(self, key):
        self.key, self.items, self.term, self.succ = key, [], None, []
        self.live_out = 0
        self.state = None


class Func:
    def __init__(self, entry, name):
        self.entry, self.name = entry, name
        self.blocks: dict = {}
        self.order: list = []
        self.rin = 0          # callee-saved registers whose value at entry the function uses
        self.out = 0          # callee-saved registers it doesn't restore (the compiler allocated across functions)
        self.livein = 0       # needed at entry (hard, and soft << SOFT)
        self.retlive = 0      # caller-saved registers some caller reads after a call
        self.maydef = 0       # registers that may differ after a call
        self.taken = False    # address taken
        self.stub = None
        self.runtime = None   # C text the runtime provides
        self.callers = set()
        self.nosp = False
        self.badsp = False
        self.kept = 0
        self.odd = False      # may use pointers outside the main RAM (odd_pointers.json)
        self.gives = RET      # v0 v1 f0 f1: those it sets on every path to an exit, so that may be its results
        self.vret = None


def always(i: Insn) -> bool:
    return i.op in ("beq", "beql") and i.rs == i.rt


def build(fn, prog) -> Func:
    """Basic blocks reachable from the entry. Keys are guest addresses; synthetic blocks (delay slots of
    likely branches, tail calls) have string keys."""
    f = Func(fn.entry, fn.name)
    inset = set(fn.addrs)
    dec = fn.insns

    def at(pc):
        return dec[pc] if pc in dec else decode(prog.read_u32(pc), pc)

    def ins(i):
        if i.op == "invalid":
            raise Untranslatable(f"invalid at {i.pc:#x}")
        u, d = usedef(i)
        return Item("i", i, u, d)

    leaders, seen, work = {fn.entry}, set(), [fn.entry]
    while work:
        pc = work.pop()
        while pc in inset and pc not in seen:
            seen.add(pc)
            i = at(pc)
            if i.op in ("break", "halt"): break
            if not i.has_delay_slot:
                pc += 4
                continue
            t = []
            if always(i): t = [i.target]
            elif i.flow == BRANCH: t = ([i.target] if not i.link else []) + [pc + 8]
            elif i.flow == JUMP: t = [i.target]
            elif i.flow == JR and i.rs != 31: t = prog.jumptables.get(pc, [])
            elif i.flow in (CALL, JALR):
                pc += 8
                continue
            for x in t:
                if x in inset:
                    leaders.add(x)
                    work.append(x)
            break

    def edge(target, pre=None, tag=""):
        """Block key for a transfer to target, with an optional instruction executed on the way."""
        if target in inset and pre is None:
            return target
        k = f"{tag}_{target:08X}"
        if k not in f.blocks:
            b = Block(k)
            if pre is not None: b.items.append(ins(pre))
            b.term = ("jmp",) if target in inset else ("tail", target)
            b.succ = [target] if target in inset else []
            f.blocks[k] = b
            f.order.append(k)
        return k

    for pc0 in sorted(leaders):
        b = Block(pc0)
        f.blocks[pc0] = b
        f.order.append(pc0)
        pc = pc0
        while True:
            if pc != pc0 and pc in leaders:
                b.term, b.succ = ("jmp",), [pc]
                break
            if pc not in inset:
                b.term = ("tail", pc)
                break
            i = at(pc)
            if i.op in ("break", "halt"):
                b.items.append(ins(i))
                b.term = ("trap",)
                break
            if not i.has_delay_slot:
                b.items.append(ins(i))
                pc += 4
                continue
            ds = at(pc + 4)
            if ds.has_delay_slot:
                raise Untranslatable(f"control flow in delay slot at {pc + 4:#x}")
            if i.flow == CALL:
                b.items.append(ins(ds))
                b.items.append(Item("call", i, g=i.target, ra=pc + 8))
                pc += 8
                continue
            if i.flow == JALR:
                b.items.append(Item("cap", i, u=bit(i.rs) & ALL))
                b.items.append(ins(ds))
                b.items.append(Item("icall", i, ra=pc + 8))
                pc += 8
                continue
            if i.flow == BRANCH and not always(i):
                b.items.append(Item("cond", i, u=branch_uses(i)))
                if not i.likely: b.items.append(ins(ds))
                fall = edge(pc + 8, tag=f"x{pc:X}")
                if i.link:
                    k = f"l{pc:X}"
                    n = Block(k)
                    if i.likely: n.items.append(ins(ds))
                    n.items.append(Item("call", i, g=i.target, ra=pc + 8))
                    n.term, n.succ = ("jmp",), [fall]
                    f.blocks[k] = n
                    f.order.append(k)
                    taken = k
                else:
                    taken = edge(i.target, ds if i.likely else None, tag=f"t{pc:X}")
                b.term, b.succ = ("br", i), [taken, fall]
            elif i.flow in (JUMP, BRANCH):
                b.items.append(ins(ds))
                t = edge(i.target, tag=f"j{pc:X}")
                b.term, b.succ = ("jmp",), [t]
            else:  # JR
                if i.rs == 31:
                    b.items.append(ins(ds))
                    b.term = ("ret",)
                else:
                    b.items.append(Item("cap", i, u=bit(i.rs)))
                    b.items.append(ins(ds))
                    tg = prog.jumptables.get(pc, [])
                    # Jump tables can mix local labels with function entries (Poseidon's gate).
                    # Keep local targets in this function and make external targets tail-call blocks.
                    if tg:
                        edges = [(x, edge(x, tag=f"jr{pc:X}")) for x in sorted(set(tg))]
                        if all(x in inset for x, _ in edges):
                            b.term, b.succ = ("switch", i, [x for x, _ in edges]), [k for _, k in edges]
                        else:
                            b.term, b.succ = ("switch_edges", i, edges), [k for _, k in edges]
                    else:
                        b.term = ("itail", i)
            break
    return f


# --- phase A: which callee-saved registers does each function preserve? ------------------------------
class SaveState:
    __slots__ = ("e", "off", "slots")

    def __init__(self, e, off, slots):
        self.e, self.off, self.slots = e, off, slots

    def key(self):
        return self.e, tuple(sorted(self.off.items())), tuple(sorted(self.slots.items()))


def merge_state(a, b):
    if a is None: return SaveState(b.e, dict(b.off), dict(b.slots))
    return SaveState(a.e & b.e, {k: v for k, v in a.off.items() if b.off.get(k) == v},
                     {k: v for k, v in a.slots.items() if b.slots.get(k) == v})


def walk_saves(f: Func, b: Block, s: SaveState, funcs, mark: bool):
    """Runs block b from state s; returns (state, rin, out). With mark, flags elidable items.
    An exit with a moved stack pointer is not real (it follows a call that never returns)."""
    rin = out = 0
    e, off, slots = s.e, dict(s.off), dict(s.slots)

    def call(g):
        nonlocal e, rin
        gf = funcs[g]
        rin |= gf.rin & e
        e &= ~gf.out

    for it in b.items:
        i = it.i
        if it.k == "i":
            op = i.op
            o = off.get(i.rs) if op in ("sw", "lw", "swc1", "lwc1") else None
            if o is not None and op in ("sw", "swc1"):
                r = i.rt if op == "sw" else F0 + i.rt
                o += i.imm
                if (e >> r) & 1:
                    slots[o] = r
                    if mark and not (f.dirty >> r) & 1: it.elide = True
                else:
                    slots.pop(o, None)
                continue
            if o is not None:
                r = i.rt if op == "lw" else F0 + i.rt
                o += i.imm
                h = slots.get(o)
                if h == r:
                    e |= bit(r)
                    if mark and not (f.dirty >> r) & 1: it.elide = True
                    off.pop(r, None)
                    continue
                if h is not None:
                    rin |= bit(h)
            rin |= it.u & e & SAVED
            if it.d:
                e &= ~it.d
                if op == "addiu" and i.rs in off and i.rt in (29, 30):
                    off[i.rt] = off[i.rs] + i.imm
                elif op in ("addu", "or") and i.rd in (29, 30) and i.rt == 0 and i.rs in off:
                    off[i.rd] = off[i.rs]
                elif op in ("addu", "or") and i.rd in (29, 30) and i.rs == 0 and i.rt in off:
                    off[i.rd] = off[i.rt]
                else:
                    if it.d & SP: off.pop(29, None)
                    if it.d & FP: off.pop(30, None)
        elif it.k in ("cond", "cap"):
            rin |= it.u & e & SAVED
        elif it.k == "call":
            call(it.g)
            e &= ~RA
        elif it.k == "icall":
            e &= ~RA
    t = b.term
    if t[0] == "tail":
        gf = funcs[t[1]]
        if off.get(29) == 0:
            rin |= gf.rin & e
            out |= (SAVED & ~RA & ~e) | (gf.out & ~RA)
        else: f.badsp = True
    elif t[0] in ("ret", "itail"):
        if off.get(29) == 0: out |= SAVED & ~RA & ~e
        else: f.badsp = True
    return SaveState(e, off, slots), rin, out


def analyse_saves(f: Func, funcs, mark=False):
    for b in f.blocks.values(): b.state = None
    f.blocks[f.entry].state = SaveState(SAVED, {29: 0}, {})
    work, rin, out = [f.entry], 0, 0
    while work:
        k = work.pop()
        b = f.blocks[k]
        s, _, _ = walk_saves(f, b, b.state, funcs, False)
        for n in b.succ:
            t = f.blocks[n]
            m = merge_state(t.state, s)
            if t.state is None or m.key() != t.state.key():
                t.state = m
                work.append(n)
    for b in f.blocks.values():
        if b.state is None: continue
        _, i, o = walk_saves(f, b, b.state, funcs, mark)
        rin |= i
        out |= o
    return rin, out


# --- phase B: liveness across functions ---------------------------------------------------------------
def local_defs(f: Func) -> int:
    d = 0
    for b in f.blocks.values():
        for it in b.items:
            if it.k == "i" and not it.elide: d |= it.d
    return d


def analyse_undef(f: Func):
    """At every indirect call: argument registers that the last call clobbered and nothing set since."""
    st = {f.entry: 0}
    work = [f.entry]

    def run(b, u, store):
        for it in b.items:
            if it.k in ("call", "icall"):
                if store: it.undef = u
                u |= CLOB & ~RET
            elif it.d:
                u &= ~it.d
        return u
    while work:
        k = work.pop()
        b = f.blocks[k]
        u = run(b, st[k], False)
        for n in b.succ:
            m = u if n not in st else st[n] & u
            if n not in st or m != st[n]:
                st[n] = m
                work.append(n)
    f.end_undef = {}
    for k, u in st.items():
        f.end_undef[k] = run(f.blocks[k], u, True)


def exit_live(f: Func) -> int:
    return f.retlive


HARD = (1 << SOFT) - 1


def call_uses(gf, undef):
    return (gf.livein & HARD) | ((gf.livein >> SOFT) & ~undef) << SOFT


def live_before_call(live, uses, md):
    return (live & ~md & ~(md << SOFT)) | uses


def analyse_live(f: Func, funcs, on_ret):
    """Backward liveness; on_ret(callee, registers read after the call). Sets block.live_out."""
    ex = exit_live(f)
    inn = {k: 0 for k in f.blocks}
    preds = defaultdict(list)
    for k, b in f.blocks.items():
        for n in b.succ: preds[n].append(k)
    work = list(f.order)
    inwork = set(work)
    while work:
        k = work.pop()
        inwork.discard(k)
        b = f.blocks[k]
        live = 0
        for n in b.succ: live |= inn[n]
        t = b.term
        if t[0] == "ret": live = ex
        elif t[0] == "tail":
            g = funcs[t[1]]
            r = ex & g.maydef & g.gives
            if r: on_ret(t[1], r)
            live = live_before_call(ex, call_uses(g, f.end_undef.get(k, 0)), g.maydef)
        elif t[0] == "itail":
            live = live_before_call(ex, (ARGS & ~f.end_undef.get(k, 0)) << SOFT, CLOB)
        b.live_out = live
        for it in reversed(b.items):
            if it.k == "call":
                g = funcs[it.g]
                r = live & HARD & g.maydef & g.gives
                if r: on_ret(it.g, r)
                live = live_before_call(live, call_uses(g, it.undef), g.maydef)
            elif it.k == "icall":
                live = live_before_call(live, (ARGS & ~it.undef) << SOFT, CLOB)
            elif not it.elide:
                live = (live & ~it.d & ~(it.d << SOFT)) | it.u
        if live != inn[k]:
            inn[k] = live
            for p in preds[k]:
                if p not in inwork:
                    inwork.add(p)
                    work.append(p)
    return inn[f.entry]


# --- driver of the analyses -----------------------------------------------------------------------------
class Analysis:
    def __init__(self, funcs: dict[int, Func], verbose=True):
        self.funcs = funcs
        for f in funcs.values():
            for b in f.blocks.values():
                for it in b.items:
                    if it.k == "call": funcs[it.g].callers.add(f.entry)
                if b.term[0] == "tail": funcs[b.term[1]].callers.add(f.entry)
        self.maydefs()
        self.saves()
        self.results()
        self.liveness()
        if verbose: self.report()

    def fix(self, step, seed):
        work, inw = list(seed), set(seed)
        n = 0
        while work:
            e = work.pop()
            inw.discard(e)
            n += 1
            if step(self.funcs[e]):
                for p in self.funcs[e].callers:
                    if p not in inw:
                        inw.add(p)
                        work.append(p)
        return n

    def maydefs(self):
        real = [e for e, f in self.funcs.items() if f.blocks]
        for e in real:
            f = self.funcs[e]
            f.ldefs = local_defs(f)
            f.icalls = any(it.k == "icall" for b in f.blocks.values() for it in b.items) or \
                any(b.term[0] == "itail" for b in f.blocks.values())
            f.gs = {it.g for b in f.blocks.values() for it in b.items if it.k == "call"} | \
                {b.term[1] for b in f.blocks.values() if b.term[0] == "tail"}

        def step(f):
            m = f.ldefs | (CLOB if f.icalls else 0)
            for g in f.gs: m |= self.funcs[g].maydef
            m &= ~SAVED | f.out
            if m == f.maydef: return False
            f.maydef = m
            return True
        self.fix(step, real)

    def saves(self):
        real = [e for e, f in self.funcs.items() if f.blocks]

        def step(f):
            o = analyse_saves(f, self.funcs)[1] | f.out
            if o == f.out: return False
            f.out = o
            return True

        def step2(f):
            i = analyse_saves(f, self.funcs)[0] | f.rin
            if i == f.rin: return False
            f.rin = i
            return True
        self.fix(step, real)
        self.fix(step2, real)
        for e in real:
            f = self.funcs[e]
            analyse_saves(f, self.funcs, mark=True)
            sp_used = False
            for b in f.blocks.values():
                if b.state is None: continue
                for it in b.items:
                    if it.elide or it.k != "i": continue
                    adj = it.i.op == "addiu" and it.i.rs == 29 and it.i.rt == 29
                    if (it.u | it.d) & SP and not adj: sp_used = True
            f.nosp = not sp_used
            # a saved register that may be read before it is written: not an input, or it would be in rin
            f.kept = SAVED & ~f.dirty & mask(r for b in f.blocks.values() for it in b.items if it.elide for r in bits(it.u & SAVED))
            if f.nosp:
                for b in f.blocks.values():
                    for it in b.items:
                        if it.k == "i" and it.d & SP: it.elide = True
            f.ldefs = local_defs(f)
        self.maydefs()

    def results(self):
        real = [e for e, f in self.funcs.items() if f.blocks]
        for f in self.funcs.values():
            if f.stub or f.runtime: f.gives = f.maydef & RET

        def step(f):
            have, work = {f.entry: 0}, [f.entry]
            res = RET
            while work:
                k = work.pop()
                b = f.blocks[k]
                a = have[k]
                for it in b.items:
                    if it.k == "call": a = a & ~self.funcs[it.g].maydef | self.funcs[it.g].gives
                    elif it.k == "icall": a = RET
                    elif it.k == "i": a |= it.d & RET
                for n in b.succ:
                    m = a if n not in have else a & have[n]
                    if n not in have or m != have[n]:
                        have[n] = m
                        work.append(n)
            for k, a in have.items():
                b = f.blocks[k]
                if b.term[0] not in ("ret", "tail"): continue
                for it in b.items:
                    if it.k == "call": a = a & ~self.funcs[it.g].maydef | self.funcs[it.g].gives
                    elif it.k == "icall": a = RET
                    elif it.k == "i": a |= it.d & RET
                if b.term[0] == "tail": a = a & ~self.funcs[b.term[1]].maydef | self.funcs[b.term[1]].gives
                res &= a
            res = (res | bit(2)) & f.gives  # v0 costs nothing
            if res == f.gives: return False
            f.gives = res
            return True
        self.fix(step, real)
        for e in real:
            if self.funcs[e].taken: self.funcs[e].retlive = self.funcs[e].gives & self.funcs[e].maydef

    def liveness(self):
        real = [e for e, f in self.funcs.items() if f.blocks]
        for e in real: analyse_undef(self.funcs[e])
        grew = set()

        def on_ret(g, r):
            gf = self.funcs[g]
            if r & ~gf.retlive:
                gf.retlive |= r
                grew.add(g)

        def step(f):
            l = analyse_live(f, self.funcs, on_ret)
            l &= ~(SP | SP << SOFT | f.kept | RET | RET << SOFT)
            s = (l >> SOFT) & ~(l & HARD)
            l = (l & HARD) | s << SOFT
            if l == f.livein: return False
            f.livein = l
            return True
        seed = real
        while seed:
            self.fix(step, seed)
            seed = [g for g in grew if self.funcs[g].blocks]
            grew.clear()

    def report(self):
        real = [f for f in self.funcs.values() if f.blocks]
        c = Counter()
        for f in real:
            c["functions"] += 1
            c["address taken"] += f.taken
            if f.out: c["doesn't restore"] += 1
            if f.rin & ~RA: c["reads callee-saved"] += 1
            if f.badsp: c["exits with a moved sp"] += 1
            if f.rin & RA: c["reads ra"] += 1
            if f.taken and f.out: c["doesn't restore and address taken"] += 1
            if f.taken and f.rin: c["reads callee-saved and address taken"] += 1
            if f.taken and (f.livein & HARD) & ~ARGS & ~bit(28):
                c["address taken with odd inputs"] += 1
            if f.retlive & ~RET: c["odd results"] += 1
            if f.nosp: c["no guest stack"] += 1
            for b in f.blocks.values():
                for it in b.items:
                    c["items"] += 1
                    c["elided"] += it.elide
        print("fast emitter:", dict(c))


Func.dirty = property(lambda self: self.rin | self.out)


# --- VFPU ------------------------------------------------------------------------------------------------
KCONST = ["0.f", "1.f", "2.f", "0.5f", "3.f", "(1.f / 3.f)", "0.25f", "(1.f / 6.f)"]
PFX_ID = 0xE4


def vlen(op): return (((op >> 7) & 1) | ((op >> 14) & 2)) + 1


def vidx(reg, n, i):
    mtx, col = (reg >> 2) & 7, reg & 3
    if n == 1: return mtx * 16 + col * 4 + ((reg >> 5) & 3)
    row = (reg >> 6) & 1 if n == 3 else (reg >> 5) & 2
    if (reg >> 5) & 1: return mtx * 16 + col + ((row + i) & 3) * 4
    return mtx * 16 + col * 4 + ((row + i) & 3)


def midx(reg, side, j, i):
    mtx, col, tr = (reg >> 2) & 7, reg & 3, (reg >> 5) & 1
    row = (reg >> 6) & 1 if side == 3 else (reg >> 5) & 2
    if tr: return mtx * 16 + ((row + i) & 3) * 4 + ((col + j) & 3)
    return mtx * 16 + ((col + j) & 3) * 4 + ((row + i) & 3)


class VState:
    """Statically known prefixes inside a block (None: unknown, the interpreter has to do it)."""

    def __init__(self): self.reset()

    def reset(self): self.s, self.t, self.d, self.touched = PFX_ID, PFX_ID, 0, False


class Vfpu:
    """Emits one VFPU instruction as C; V(n) names an element of the register file."""

    def __init__(self, st: VState): self.st = st

    @staticmethod
    def V(n): return f"c->v[{n}].f"

    def src(self, regs, pfx):
        """Elements regs (C expressions) after an S/T prefix."""
        if pfx == PFX_ID: return regs
        out = []
        n = len(regs)
        for i in range(n):
            r, ab, cst, neg = (pfx >> (i * 2)) & 3, (pfx >> (8 + i)) & 1, (pfx >> (12 + i)) & 1, (pfx >> (16 + i)) & 1
            if cst: x = KCONST[r + (ab << 2)]
            else:
                if r >= n: return None
                x = regs[r]
                if ab: x = f"fabsf({x})"
            out.append(f"-({x})" if neg else x)
        return out

    def emit(self, i: Insn) -> str | None:
        """C text, or None when the interpreter must run it."""
        st, op, V = self.st, i.word, self.V
        o = op >> 26
        vd, vs, vt, n = op & 0x7F, (op >> 8) & 0x7F, (op >> 16) & 0x7F, vlen(op)
        s3 = (op >> 23) & 7
        if o == 55 and s3 <= 5:
            which, data = (op >> 24) & 3, op & 0xFFFFF
            if which == 0: st.s = data
            elif which == 1: st.t = data
            else: st.d = data & 0xFFF
            st.touched = True
            return ""
        s, t, d = st.s, st.t, st.d
        S = [V(vidx(vs, n, k)) for k in range(n)]
        T = [V(vidx(vt, n, k)) for k in range(n)]
        plain = s == PFX_ID and t == PFX_ID and d == 0
        res = None
        if o == 50: return f"c->v[{vidx(((op >> 16) & 0x1F) | ((op & 3) << 5), 1, 0)}].f = RT_RF(@);"
        if o == 58: return f"RT_WF(@, c->v[{vidx(((op >> 16) & 0x1F) | ((op & 3) << 5), 1, 0)}].f);"
        if o == 54:
            if d: return None
            q = ((op >> 16) & 0x1F) | ((op & 1) << 5)
            return "{ const float *q_ = (const float *)(@); " + " ".join(f"{V(vidx(q, 4, k))} = q_[{k}];" for k in range(4)) + " }"
        if o == 62:
            q = ((op >> 16) & 0x1F) | ((op & 1) << 5)
            return "{ float *q_ = (float *)(@); " + " ".join(f"q_[{k}] = {V(vidx(q, 4, k))};" for k in range(4)) + " }"
        if o == 18:
            imm = op & 0xFF
            if imm >= 128: return None
            if i.rs == 3: return f"r{i.rt} = c->v[{vidx(imm, 1, 0)}].i;" if i.rt else ""
            return f"c->v[{vidx(imm, 1, 0)}].i = {'r%d' % i.rt if i.rt else '0u'};"
        # consumers of the prefixes from here on
        if o in (24, 25, 27, 52) and s3 != 7 or o == 25:
            pass
        if o == 24 and s3 in (0, 1) or o == 25 and s3 == 0 or o == 27 and s3 in (2, 3):
            a, b = self.src(S, s), self.src(T, t)
            if a is None or b is None: return None
            if o == 27:
                fn = "rt_vmin" if s3 == 2 else "rt_vmax"
                res = [f"{fn}({x}, {y})" for x, y in zip(a, b)]
            else:
                c = "*" if o == 25 else "+-"[s3]
                res = [f"{x} {c} {y}" for x, y in zip(a, b)]
        elif o == 24 and s3 == 7 and plain:
            res = [f"{x} / {y}" for x, y in zip(S, T)]
        elif o == 25 and s3 == 1:
            a, b = self.src(S, s), self.src(T, t)
            if a is None or b is None or (n < 4 and (s | t) != PFX_ID): return None
            e = " + ".join(f"{x} * {y}" for x, y in zip(a, b))
            return self.write([vidx(vd, 1, 0)], [e], d)
        elif o == 25 and s3 == 2:
            if t != PFX_ID: return None
            a = self.src(S, s)
            if a is None: return None
            k = V(vidx(vt, 1, 0))
            return self.write([vidx(vd, n, j) for j in range(n)], [f"{x} * k_" for x in a], d, pre=f"const float k_ = {k}; ")
        elif o == 27 and s3 == 0:
            a, b = self.src(S, s), self.src(T, t)
            cond = op & 15
            cmp = {0: "0", 1: "{a} == {b}", 2: "{a} < {b}", 3: "{a} <= {b}", 4: "1", 5: "{a} != {b}", 6: "{a} >= {b}",
                   7: "{a} > {b}", 8: "{a} == 0.f", 12: "{a} != 0.f"}.get(cond)
            if a is None or b is None or cmp is None: return None
            e = " ".join(f"const uint32_t t{k} = {cmp.format(a='(' + a[k] + ')', b='(' + b[k] + ')')};" for k in range(n))
            names = [f"t{k}" for k in range(n)]
            cc = " | ".join(f"t{k} << {k}" for k in range(n))
            aff = 0x30 | ((1 << n) - 1)
            st.reset()
            return (f"{{ {e} c->vctrl[3] = (c->vctrl[3] & 0x{~aff & 0xFFFFFFFF:X}u) | {cc} | ({' | '.join(names)}) << 4 | "
                    f"({' & '.join(names)}) << 5; }}")
        elif o == 52:
            sub, tt = (op >> 21) & 0x1F, (op >> 16) & 0x1F
            if sub == 0:
                D = [vidx(vd, n, k) for k in range(n)]
                if tt in (0, 1, 2):
                    if tt and s != PFX_ID: return None
                    a = self.src(S, s)
                    if a is None: return None
                    res = [x if tt == 0 else f"fabsf({x})" if tt == 1 else f"-({x})" for x in a]
                elif tt == 3 and plain:
                    m = 3 if n >= 3 else 1
                    res = ["1.f" if (vd & m) == (k & m) else "0.f" for k in range(n)]
                elif tt in (6, 7) and plain:
                    res = ["1.f" if tt == 7 else "0.f"] * n
                elif tt in (16, 17, 18, 19, 22, 23) and (n == 1 or plain):
                    a = self.src(S, s)
                    if a is None: return None
                    fn = {16: "1.f / ({})", 17: "rt_vrsq({})", 18: "rt_vsin({})", 19: "rt_vcos({})", 22: "rt_vsqrt({})",
                          23: "rt_vasin({})"}[tt]
                    res = [fn.format(x) for x in a]
                else: return None
                return self.write(D, res, d)
            if sub == 21 and plain:  # vcmov
                tf, imm3 = (op >> 19) & 1, (op >> 16) & 7
                if imm3 > 6: return None
                D = [vidx(vd, n, k) for k in range(n)]
                out = [f"if ({'!' if tf else ''}((c->vctrl[3] >> {k if imm3 == 6 else imm3}) & 1)) {V(D[k])} = s{k}_;" for k in range(n)]
                st.reset()
                return "{ " + " ".join(f"const float s{k}_ = {S[k]};" for k in range(n)) + " " + " ".join(out) + " }"
            return None
        elif o == 55:  # viim / vfim
            u = op & 0xFFFF
            if s3 == 6: v = float(u - 0x10000 if u & 0x8000 else u)
            else: v = struct.unpack("<e", struct.pack("<H", u))[0]
            w = struct.unpack("<I", struct.pack("<f", v))[0]
            if d or (u & 0x7C00) == 0x7C00 and s3 == 7: return None
            st.reset()
            return f"c->v[{vidx(vt, 1, 0)}].i = 0x{w:X}u;"
        elif o == 60 and plain:
            sub = (op >> 21) & 0x1F
            if sub <= 3:
                e, D = [], []
                for a in range(n):
                    for b in range(n):
                        e.append(" + ".join(f"{V(midx(vs, n, b, k))} * {V(midx(vt, n, a, k))}" for k in range(n)))
                        D.append(midx(vd, n, a, b))
                return self.write(D, e, 0)
            if sub <= 15:
                ins = (op >> 23) & 3
                if n != ins + 1: return None
                e = [" + ".join(f"{V(midx(vs, n, j, k))} * {V(vidx(vt, n, k))}" for k in range(n)) for j in range(n)]
                return self.write([vidx(vd, n, j) for j in range(n)], e, 0)
            if 20 <= sub <= 23 and n == 3:
                e = [f"{S[1]} * {T[2]} - {S[2]} * {T[1]}", f"{S[2]} * {T[0]} - {S[0]} * {T[2]}", f"{S[0]} * {T[1]} - {S[1]} * {T[0]}"]
                return self.write([vidx(vd, 3, j) for j in range(3)], e, 0)
            if sub == 28:
                k = (op >> 16) & 15
                D = [(midx(vd, n, j, q), j, q) for j in range(n) for q in range(n)]
                if k == 0: return self.write([x[0] for x in D], [V(midx(vs, n, j, q)) for _, j, q in D], 0)
                if k in (3, 6, 7):
                    return self.write([x[0] for x in D], ["1.f" if k == 7 or (k == 3 and j == q) else "0.f" for _, j, q in D], 0)
            return None
        elif o == 63:
            if (op & 0xFFFF0000) != 0xFFFF0000: st.reset()
            return ""
        if res is None: return None
        return self.write([vidx(vd, n, k) for k in range(n)], res, d)

    def write(self, D, exprs, d, pre=""):
        """Assigns all expressions at once (sources may overlap), with the D prefix."""
        self.st.reset()
        out = []
        for k, e in enumerate(exprs):
            sat = (d >> (k * 2)) & 3 if k < 4 else 0
            if sat == 1: e = f"rt_vsat0({e})"
            elif sat == 3: e = f"rt_vsat1({e})"
            out.append(f"const float x{k} = {e};")
        w = [f"{self.V(D[k])} = x{k};" for k in range(len(exprs)) if k >= 4 or not (d >> (8 + k)) & 1]
        return "{ " + pre + " ".join(out) + " " + " ".join(w) + " }"


# --- emission ----------------------------------------------------------------------------------------------
def rname(n: int) -> str:
    if n < 32: return f"r{n}"
    if n < 64: return f"F{n - 32}"
    return {HI: "hi", LO: "lo", FCC: "fcc"}[n]


def cname(n: int) -> str:
    if n < 32: return f"c->r[{n}]"
    if n < 64: return f"c->fpr[{n - 32}].f"
    return {HI: "c->hi", LO: "c->lo", FCC: "c->fpcond"}[n]


def R(n): return "0u" if n == 0 else f"r{n}"
def SR(n): return "0" if n == 0 else f"(int32_t)r{n}"


class Emitter:
    def __init__(self, an: Analysis, prog):
        self.an, self.funcs, self.prog = an, an.funcs, prog
        self.stats = Counter()

    # signatures
    def params(self, f: Func):
        l = (f.livein | f.livein >> SOFT) & HARD
        ni = max((k + 1 for k, r in enumerate(NAT_I) if (l >> r) & 1), default=0)
        nf = max((k + 1 for k, r in enumerate(NAT_F) if (l >> r) & 1), default=0)
        return ni, nf

    def rettype(self, f: Func):
        if f.stub or f.runtime: return "uint32_t"
        # With modules loaded at run time (ANY_CALLED) every function has to be callable through the same RtFast pointer
        # type. A function that never writes v0 returns its incoming v0 (see the r2 initialization in emit()).
        if ANY_CALLED: return "uint32_t"
        return "uint32_t" if (exit_live(f) & f.maydef) & bit(2) else "void"

    def proto(self, f: Func) -> str:
        if f.stub or f.runtime:
            ni, nf = 4, 0
        else:
            ni, nf = self.params(f)
        p = [f"uint32_t r{r}" for r in NAT_I[:ni]] + [f"float F{r - 32}" for r in NAT_F[:nf]]
        return f"{self.rettype(f)} f_{f.entry:08X}({', '.join(p) or 'void'})"

    # calls
    def call(self, g: int, it_undef: int, live_after: int, ra: int, tail=False) -> tuple[str, int]:
        """C text of a direct call and the registers it changed."""
        gf = self.funcs[g]
        u = call_uses(gf, it_undef)
        uses = (u | u >> SOFT) & HARD
        ni, nf = (4, 0) if (gf.stub or gf.runtime) else self.params(gf)
        out = []
        for r in bits(uses & ~SP):
            if r in NAT_I[:ni] or r in NAT_F[:nf]: continue
            if r == 31: out.append(f"c->r[31] = 0x{ra:08X}u;")
            elif (self.f.ldefs >> r) & 1 or (SAVED >> r) & 1:
                out.append(f"{cname(r)} = {rname(r)};")
                self.note(bit(r))
        a = [rname(r) for r in NAT_I[:ni] + NAT_F[:nf]]
        self.note(mask(NAT_I[:ni] + NAT_F[:nf]))
        return " ".join(out), f"f_{g:08X}({', '.join(a)})"

    def after(self, expr: str, live: int, md: int, returns: bool) -> str:
        """md: the registers that may hold results."""
        out = []
        back = live & HARD & md
        if back & bit(2) and returns:
            out.append(f"r2 = {expr};")
            back &= ~bit(2)
            self.note(bit(2))
        else: out.append(f"{expr};")
        for r in bits(back):
            out.append(f"{rname(r)} = {cname(r)};")
            self.note(bit(r))
        return " ".join(out)

    def icall(self, target: str, undef: int, live: int) -> tuple[str, str]:
        out = []
        for r in bits(ARGS & ~undef):
            if r in NAT_I or r in NAT_F: continue
            if (self.f.ldefs >> r) & 1:
                out.append(f"{cname(r)} = {rname(r)};")
                self.note(bit(r))
        self.note(mask(NAT_I + NAT_F))
        a = ", ".join(rname(r) for r in NAT_I + NAT_F)
        return " ".join(out), f"RT_FN({target})({a})"

    def note(self, m): self.vars |= m

    # host pointers
    def ptr(self, base: int, imm: int) -> str:
        """Host address of guest r[base] + imm."""
        P = "RT_P" if self.f.odd else "RT_Q"
        if base == 0: return f"{P}(0x{imm & 0xFFFFFFFF:X}u)"
        o = f" + {imm}" if imm > 0 else f" - {-imm}" if imm < 0 else ""
        if base == 29: return f"(h29{o})"
        if not (self.havail >> base) & 1:
            self.havail |= bit(base)
            self.hvars |= bit(base)
            self.pre.append(f"h{base} = {P}(r{base});")
        return f"(h{base}{o})"

    def emit(self, f: Func) -> str:
        if f.runtime or f.stub: raise AssertionError
        self.f = f
        self.calls = f.icalls or bool(f.gs)
        self.vars = 0
        self.hvars = 0
        lin = (f.livein | f.livein >> SOFT) & HARD
        ni, nf = self.params(f)
        native = set(NAT_I[:ni] + NAT_F[:nf])
        hin = self.host_avail(f)
        body, labels = [], set()
        order = [f.entry] + [k for k in f.order if k != f.entry]
        order = [k for k in order if k == f.entry or self.reach(f, k)]
        pos = {k: n for n, k in enumerate(order)}
        for n, k in enumerate(order):
            b = f.blocks[k]
            self.next = order[n + 1] if n + 1 < len(order) else None
            self.labels = labels
            self.havail = hin.get(k, 0)
            body.append((k, self.block(b)))
        rets = self.rettype(f) != "void"
        out = [f"{self.proto(f)} {{"]
        dv = self.vars & ~mask(native) & ~SP & ~1
        iv = [rname(r) for r in bits(dv) if r < 32 or r in (HI, LO, FCC)]
        fv = [rname(r) for r in bits(dv) if 32 <= r < 64]
        if iv: out.append(f"  uint32_t {', '.join(iv)};")
        if fv: out.append(f"  float {', '.join(fv)};")
        hv = [f"*h{r}" for r in bits(self.hvars & ~SP)]
        if hv: out.append(f"  uint8_t {', '.join(hv)};")
        # A function that may be entered indirectly must still return the guest v0. Paths that never write
        # it keep its incoming value, as on hardware; the compiler drops this load when r2 is set anyway.
        if ANY_CALLED and self.rettype(f) != "void" and (dv & bit(2)):
            out.append("  r2 = c->r[2];")
        if not f.nosp and self.uses_sp(f):
            out.append("  uint32_t r29 = c->r[29]; uint8_t *h29 = RT_SP(r29); (void)h29;")
        for r in bits(lin & self.vars & ~mask(native) & ~SP):
            out.append(f"  {rname(r)} = {cname(r)};")
        for k, lines in body:
            if k in labels: out.append(f"L_{k if isinstance(k, str) else format(k, '08X')}:;")
            out += ["  " + l for l in lines if l]
        out.append("}")
        return "\n".join(out) + "\n"

    def uses_sp(self, f):
        return any((it.u | it.d) & SP and not it.elide for b in f.blocks.values() for it in b.items)

    def reach(self, f, k):
        if not hasattr(f, "reachset"):
            s, w = {f.entry}, [f.entry]
            while w:
                for n in f.blocks[w.pop()].succ:
                    if n not in s:
                        s.add(n)
                        w.append(n)
            f.reachset = s
        return k in f.reachset

    # availability of host pointers at block entries (must analysis), using the same transfer as emission
    def host_step(self, it: Item, a: int) -> int:
        if it.k == "call": return a & ~self.funcs[it.g].maydef
        if it.k == "icall": return a & ~CLOB
        if it.k != "i" or it.elide: return a
        i = it.i
        op = i.op
        if op in LOADS or op in STORES or op in ("lwl", "lwr", "sc", "lwc1", "swc1") or \
                (op == "vfpu" and (i.word >> 26) in (50, 54, 58, 62)):
            if i.rs not in (0, 29): a |= bit(i.rs)
        g = self.derive(i, a)
        a &= ~it.d
        if g: a |= it.d
        return a & ~1

    @staticmethod
    def derive(i: Insn, a: int):
        """hD follows from another host pointer: (source, offset)."""
        if i.op == "addiu" and i.rt != 29 and i.rt and (i.rs == 29 or (a >> i.rs) & 1 and i.rs): return i.rs, i.imm
        if i.op in ("addu", "or") and i.rd and i.rd != 29:
            if i.rt == 0 and i.rs and (i.rs == 29 or (a >> i.rs) & 1): return i.rs, 0
            if i.rs == 0 and i.rt and (i.rt == 29 or (a >> i.rt) & 1): return i.rt, 0
        return None

    def host_avail(self, f: Func) -> dict:
        inn = {f.entry: 0}
        work = [f.entry]
        while work:
            k = work.pop()
            b = f.blocks[k]
            a = inn[k]
            for it in b.items: a = self.host_step(it, a)
            for n in b.succ:
                m = a if n not in inn else inn[n] & a
                if n not in inn or m != inn[n]:
                    inn[n] = m
                    work.append(n)
        return inn

    def goto(self, k):
        if k == self.next: return ""
        self.labels.add(k)
        return f"goto L_{k if isinstance(k, str) else format(k, '08X')};"

    def block(self, b: Block) -> list[str]:
        out = []
        v = VState()
        vf = Vfpu(v)
        # live registers after each item, for the registers to read back after calls
        live = b.live_out
        after = []
        for it in reversed(b.items):
            after.append(live)
            if it.k == "call":
                g = self.funcs[it.g]
                live = live_before_call(live, call_uses(g, it.undef), g.maydef)
            elif it.k == "icall": live = live_before_call(live, (ARGS & ~it.undef) << SOFT, CLOB)
            elif not it.elide: live = (live & ~it.d & ~(it.d << SOFT)) | it.u
        after.reverse()
        for it, la in zip(b.items, after):
            self.pre = []
            if it.k == "i":
                if it.elide: continue
                i = it.i
                der = self.derive(i, self.havail)
                text = self.insn(i, vf, v)
                self.note((it.u | it.d) & ~SP)
                if it.d & SP: text += (" c->r[29] = r29;" if self.calls else "") + " h29 = RT_SP(r29);"
                if der:
                    src, off = der
                    dst = next(bits(it.d))
                    text = f"h{dst} = h{src} + {off}; " + text if off else (f"h{dst} = h{src}; " + text if src != dst else text)
                    self.hvars |= bit(dst)
                self.havail = (self.havail & ~it.d) | (it.d if der else 0)
                out += self.pre
                out.append(text)
            elif it.k == "cond":
                self.note(it.u)
                out.append(f"const int t{it.i.pc:X} = {self.cond(it.i)};")
            elif it.k == "cap":
                self.note(it.u)
                out.append(f"const uint32_t t{it.i.pc:X} = {R(it.i.rs)};")
            elif it.k == "call":
                g = self.funcs[it.g]
                pre, e = self.call(it.g, it.undef, la, it.ra)
                out.append((pre + " " if pre else "") + self.after(e, la, g.maydef & g.gives, self.rettype(g) != "void"))
                self.havail &= ~g.maydef
            elif it.k == "icall":
                pre, e = self.icall(f"t{it.i.pc:X}", it.undef, la)
                out.append((pre + " " if pre else "") + self.after(e, la, RET, True))
                self.havail &= ~CLOB
        if v.touched and (v.s, v.t, v.d) != (PFX_ID, PFX_ID, 0):
            raise Untranslatable("VFPU prefix crosses a block")
        # terminator. Conditions are declared in the block: braces keep gotos legal
        t = b.term
        if t[0] == "jmp": out.append(self.goto(b.succ[0]))
        elif t[0] == "br":
            c = f"t{t[1].pc:X}"
            if b.succ[0] == self.next:
                out.append(f"if (!{c}) {self.goto(b.succ[1]) or ';'}")
            else:
                out.append(f"if ({c}) {self.goto(b.succ[0])}")
                out.append(self.goto(b.succ[1]))
        elif t[0] == "switch":
            cs = " ".join(f"case 0x{x:08X}u: {self.jump(x)}" for x in t[2])
            out.append(f"switch (t{t[1].pc:X}) {{ {cs} default: rt_bad_jump(c, 0x{t[1].pc:08X}u, t{t[1].pc:X}); __builtin_unreachable(); }}")
        elif t[0] == "switch_edges":
            def case_jump(k):
                self.labels.add(k)
                name = k if isinstance(k, str) else format(k, "08X")
                return f"goto L_{name};"
            cs = " ".join(f"case 0x{x:08X}u: {case_jump(k)}" for x, k in t[2])
            out.append(f"switch (t{t[1].pc:X}) {{ {cs} default: rt_bad_jump(c, 0x{t[1].pc:08X}u, t{t[1].pc:X}); __builtin_unreachable(); }}")
        elif t[0] == "trap": out.append("__builtin_unreachable();")
        elif t[0] == "ret": out.append(self.ret())
        elif t[0] == "tail": out.append(self.tail(b, t[1]))
        elif t[0] == "itail":
            pre, e = self.icall(f"t{t[1].pc:X}", self.f.end_undef.get(b.key, 0), 0)
            ex = exit_live(self.f) & self.f.maydef
            st = self.store(ex & ~CLOB)
            out.append(f"{st} {pre} " + (f"return {e};" if self.rettype(self.f) != "void" else f"{e}; return;"))
        return ["{"] + out + ["}"] if any(x.startswith("const ") for x in out) else out

    def jump(self, k):
        self.labels.add(k)
        return f"goto L_{k:08X};"

    def store(self, m: int) -> str:
        self.note(m)
        return " ".join(f"{cname(r)} = {rname(r)};" for r in bits(m & ~SP))

    def ret(self) -> str:
        ex = exit_live(self.f) & self.f.maydef & ~SP
        st = self.store(ex & ~bit(2))
        if self.rettype(self.f) != "void":
            self.note(bit(2))
            return f"{st} return r2;"
        return f"{st} return;"

    def tail(self, b: Block, g: int) -> str:
        gf = self.funcs[g]
        ex = exit_live(self.f) & self.f.maydef & ~SP
        keep = ex & ~gf.maydef
        pre, e = self.call(g, self.f.end_undef.get(b.key, 0), 0, 0)
        st = self.store(keep & ~bit(2))
        if self.f.dirty & RA and gf.dirty & RA: pre = pre.replace("c->r[31] = 0x00000000u;", "")
        if self.rettype(self.f) == "void": return f"{st} {pre} {e}; return;"
        if keep & bit(2) or self.rettype(gf) == "void":
            self.note(bit(2))
            return f"{st} {pre} {e}; return r2;"
        return f"{st} {pre} return {e};"

    def cond(self, i: Insn) -> str:
        if i.op.startswith("bv"):
            cc = (i.word >> 18) & 7
            return ("" if i.op.startswith("bvt") else "!") + f"((c->vctrl[3] >> {cc}) & 1)"
        base = {"bltzal": "bltz", "bgezal": "bgez", "bltzall": "bltz", "bgezall": "bgez"}.get(i.op) or i.op.rstrip("l")
        rs, rt = i.rs, i.rt
        return {
            "beq": f"{R(rs)} == {R(rt)}", "bne": f"{R(rs)} != {R(rt)}", "blez": f"{SR(rs)} <= 0", "bgtz": f"{SR(rs)} > 0",
            "bltz": f"{SR(rs)} < 0", "bgez": f"{SR(rs)} >= 0", "bc1f": "!fcc", "bc1t": "fcc",
        }[base]

    def insn(self, i: Insn, vf: Vfpu, v: VState) -> str:
        op, rs, rt, rd, sa = i.op, i.rs, i.rt, i.rd, i.sa
        if i.word == 0 or op in ("sync", "cache"): return ""
        D, T = f"r{rd} = ", f"r{rt} = "
        imm = f"0x{i.imm & 0xFFFFFFFF:X}u"
        fd, fs, ft = f"F{sa}", f"F{rd}", f"F{rt}"

        def g(n, text): return "" if n == 0 else text
        if op == "sll": return g(rd, f"{D}{R(rt)} << {sa};")
        if op == "srl": return g(rd, f"{D}{R(rt)} >> {sa};")
        if op == "sra": return g(rd, f"{D}(uint32_t)({SR(rt)} >> {sa});")
        if op == "rotr": return g(rd, f"{D}rt_rotr({R(rt)}, {sa});")
        if op == "sllv": return g(rd, f"{D}{R(rt)} << ({R(rs)} & 31);")
        if op == "srlv": return g(rd, f"{D}{R(rt)} >> ({R(rs)} & 31);")
        if op == "srav": return g(rd, f"{D}(uint32_t)({SR(rt)} >> ({R(rs)} & 31));")
        if op == "rotrv": return g(rd, f"{D}rt_rotr({R(rt)}, {R(rs)} & 31);")
        if op == "movz": return g(rd, f"if ({R(rt)} == 0) {D}{R(rs)};")
        if op == "movn": return g(rd, f"if ({R(rt)} != 0) {D}{R(rs)};")
        if op == "mfhi": return g(rd, f"{D}hi;")
        if op == "mflo": return g(rd, f"{D}lo;")
        if op == "mthi": return f"hi = {R(rs)};"
        if op == "mtlo": return f"lo = {R(rs)};"
        if op == "clz": return g(rd, f"{D}RT_CLZ({R(rs)});")
        if op == "clo": return g(rd, f"{D}RT_CLZ(~{R(rs)});")
        if op == "mult": return f"RT_HILO((int64_t){SR(rs)} * {SR(rt)});"
        if op == "multu": return f"RT_HILO((uint64_t){R(rs)} * {R(rt)});"
        if op == "madd": return f"RT_HILO((int64_t)RT_HL + (int64_t){SR(rs)} * {SR(rt)});"
        if op == "maddu": return f"RT_HILO(RT_HL + (uint64_t){R(rs)} * {R(rt)});"
        if op == "msub": return f"RT_HILO((int64_t)RT_HL - (int64_t){SR(rs)} * {SR(rt)});"
        if op == "msubu": return f"RT_HILO(RT_HL - (uint64_t){R(rs)} * {R(rt)});"
        if op == "div": return f"RT_DIV({R(rs)}, {R(rt)});"
        if op == "divu": return f"RT_DIVU({R(rs)}, {R(rt)});"
        if op in ("add", "addu"):
            if rs == 0 or rt == 0: return g(rd, f"{D}{R(rs or rt)};")
            return g(rd, f"{D}{R(rs)} + {R(rt)};")
        if op in ("sub", "subu"): return g(rd, f"{D}{R(rs)} - {R(rt)};")
        if op == "and": return g(rd, f"{D}{R(rs)} & {R(rt)};")
        if op == "or":
            if rs == 0 or rt == 0: return g(rd, f"{D}{R(rs or rt)};")
            return g(rd, f"{D}{R(rs)} | {R(rt)};")
        if op == "xor": return g(rd, f"{D}{R(rs)} ^ {R(rt)};")
        if op == "nor": return g(rd, f"{D}~({R(rs)} | {R(rt)});")
        if op == "slt": return g(rd, f"{D}({SR(rs)} < {SR(rt)});")
        if op == "sltu": return g(rd, f"{D}({R(rs)} < {R(rt)});")
        if op == "max": return g(rd, f"{D}({SR(rs)} > {SR(rt)}) ? {R(rs)} : {R(rt)};")
        if op == "min": return g(rd, f"{D}({SR(rs)} < {SR(rt)}) ? {R(rs)} : {R(rt)};")
        if op in ("addi", "addiu"): return g(rt, f"{T}{imm};" if rs == 0 else f"{T}{R(rs)} + {imm};")
        if op == "slti": return g(rt, f"{T}({SR(rs)} < {i.imm});")
        if op == "sltiu": return g(rt, f"{T}({R(rs)} < {imm});")
        if op == "andi": return g(rt, f"{T}{R(rs)} & 0x{i.uimm:X}u;")
        if op == "ori": return g(rt, f"{T}{R(rs)} | 0x{i.uimm:X}u;")
        if op == "xori": return g(rt, f"{T}{R(rs)} ^ 0x{i.uimm:X}u;")
        if op == "lui": return g(rt, f"{T}0x{i.uimm << 16:X}u;")
        if op in LOADS or op in STORES or op in ("lwl", "lwr", "sc", "lwc1", "swc1"):
            a = self.ptr(rs, i.imm)
            if op == "lb": return g(rt, f"{T}(uint32_t)(int32_t)*(int8_t *){a};")
            if op == "lbu": return g(rt, f"{T}*{a};")
            if op == "lh": return g(rt, f"{T}(uint32_t)(int32_t)*(int16_t *){a};")
            if op == "lhu": return g(rt, f"{T}*(uint16_t *){a};")
            if op in ("lw", "ll"): return g(rt, f"{T}*(uint32_t *){a};")
            if op == "lwl": return g(rt, f"{T}rt_lwl_p({a}, {R(rt)});")
            if op == "lwr": return g(rt, f"{T}rt_lwr_p({a}, {R(rt)});")
            if op == "sb": return f"*{a} = (uint8_t){R(rt)};"
            if op == "sh": return f"*(uint16_t *){a} = (uint16_t){R(rt)};"
            if op == "sw": return f"*(uint32_t *){a} = {R(rt)};"
            if op == "sc": return f"*(uint32_t *){a} = {R(rt)}; " + g(rt, f"{T}1;")
            if op == "swl": return f"rt_swl_p({a}, {R(rt)});"
            if op == "swr": return f"rt_swr_p({a}, {R(rt)});"
            if op == "lwc1": return f"{ft} = *(float *){a};"
            return f"*(float *){a} = {ft};"
        if op == "mfc1": return g(rt, f"{T}RT_F2U({fs});")
        if op == "mtc1": return f"{fs} = {'0.f' if rt == 0 else f'RT_U2F({R(rt)})'};"
        if op == "cfc1": return g(rt, f"c->fpcond = fcc; {T}rt_cfc1(c, {rd});")
        if op == "ctc1": return f"rt_ctc1(c, {rd}, {R(rt)}); fcc = c->fpcond;"
        if op in FP2: return f"{fd} = {fs} {dict(add='+', sub='-', mul='*', div='/')[op[:3]]} {ft};"
        if op == "sqrt.s": return f"{fd} = sqrtf({fs});"
        if op == "abs.s": return f"{fd} = fabsf({fs});"
        if op == "mov.s": return f"{fd} = {fs};"
        if op == "neg.s": return f"{fd} = -{fs};"
        if op in ("round.w.s", "trunc.w.s", "ceil.w.s", "floor.w.s"): return f"{fd} = RT_U2F(RT_{op[:-4].upper()}_W({fs}));"
        if op == "cvt.w.s": return f"{fd} = RT_U2F(RT_CVT(c, {fs}));"
        if op == "cvt.s.w": return f"{fd} = (float)(int32_t)RT_F2U({fs});"
        if op.startswith("c.") and op.endswith(".s"):
            return f"{{ const float a = {fs}, b = {ft}; (void)a; (void)b; fcc = {FCMP[op[2:-2]]}; }}"
        if op == "ext": return g(rt, f"{T}({R(rs)} >> {sa}) & 0x{(0xFFFFFFFF >> (31 - rd)):X}u;")
        if op == "ins":
            size = rd + 1 - sa
            if size <= 0: raise Untranslatable(f"ins with size {size} at {i.pc:#x}")
            m = (0xFFFFFFFF >> (32 - size)) << sa
            return g(rt, f"{T}({R(rt)} & 0x{~m & 0xFFFFFFFF:X}u) | (({R(rs)} << {sa}) & 0x{m:X}u);")
        if op == "wsbh": return g(rd, f"{D}(({R(rt)} & 0xFF00FF00u) >> 8) | (({R(rt)} & 0x00FF00FFu) << 8);")
        if op == "wsbw": return g(rd, f"{D}__builtin_bswap32({R(rt)});")
        if op == "seb": return g(rd, f"{D}(uint32_t)(int32_t)(int8_t){R(rt)};")
        if op == "seh": return g(rd, f"{D}(uint32_t)(int32_t)(int16_t){R(rt)};")
        if op == "bitrev": return g(rd, f"{D}rt_bitrev({R(rt)});")
        if op == "mfic": return g(rt, f"{T}c->ic;")
        if op == "mtic": return f"c->ic = {R(rt)};"
        if op in TRAPC:
            cmp = {"teq": f"{R(rs)} == {R(rt)}", "tne": f"{R(rs)} != {R(rt)}", "tge": f"{SR(rs)} >= {SR(rt)}",
                   "tgeu": f"{R(rs)} >= {R(rt)}", "tlt": f"{SR(rs)} < {SR(rt)}", "tltu": f"{R(rs)} < {R(rt)}"}[op]
            return f"if (RT_UNLIKELY({cmp})) rt_trap_fast(0x{i.pc:08X}u, 0x{i.word:08X}u);"
        if op in ("break", "syscall", "halt", "cop0"): return f"rt_trap_fast(0x{i.pc:08X}u, 0x{i.word:08X}u);"
        if op == "vfpu":
            save = (v.s, v.t, v.d)
            text = vf.emit(i)
            if text is not None:
                self.stats["vfpu inline"] += 1
                if "@" in text:
                    a = i.imm & ~3
                    text = text.replace("@", self.ptr(rs, a))
                return text
            self.stats["vfpu interpreted"] += 1
            v.reset()
            pfx = "" if save == (PFX_ID, PFX_ID, 0) else f"c->vctrl[0] = 0x{save[0]:X}u; c->vctrl[1] = 0x{save[1]:X}u; c->vctrl[2] = 0x{save[2]:X}u; "
            o = i.word >> 26
            if o == 18:
                if i.rs == 3: return f"{pfx}rt_vfpu(c, 0x{i.word:08X}u, 0x{i.pc:08X}u); " + g(rt, f"{T}c->r[{rt}];")
                return f"{pfx}" + g(rt, f"c->r[{rt}] = r{rt}; ") + f"rt_vfpu(c, 0x{i.word:08X}u, 0x{i.pc:08X}u);"
            if o == 54: return f"{pfx}c->r[{rs}] = {R(rs)}; rt_vfpu(c, 0x{i.word:08X}u, 0x{i.pc:08X}u);"
            return f"{pfx}rt_vfpu(c, 0x{i.word:08X}u, 0x{i.pc:08X}u);"
        raise Untranslatable(f"{op} at {i.pc:#x} ({i.word:08x})")


NORETURN = {"sceKernelExitThread", "sceKernelExitDeleteThread"}


def noreturn(funcs):
    """Finds the functions that never return (asserts, thread exits) and ends the blocks that call them:
    what follows such a call is not reached, and often is the next function."""
    done = {e for e, f in funcs.items() if f.stub and f.stub[2] in NORETURN}
    users = defaultdict(set)
    for e, f in funcs.items():
        for b in f.blocks.values():
            for it in b.items:
                if it.k == "call": users[it.g].add(e)
            if b.term[0] == "tail": users[b.term[1]].add(e)

    def cut(f):
        """Ends blocks at calls of functions in done; True when no path returns."""
        seen, work, returns = {f.entry}, [f.entry], False
        while work:
            b = f.blocks[work.pop()]
            for n, it in enumerate(b.items):
                if it.k == "call" and it.g in done:
                    del b.items[n + 1:]
                    b.term, b.succ = ("trap",), []
                    break
            if b.term[0] in ("ret", "itail") or b.term[0] == "tail" and b.term[1] not in done: returns = True
            for n in b.succ:
                if n not in seen:
                    seen.add(n)
                    work.append(n)
        f.blocks = {k: b for k, b in f.blocks.items() if k in seen}
        f.order = [k for k in f.order if k in seen]
        return not returns
    work = [e for e, f in funcs.items() if f.blocks]
    while work:
        e = work.pop()
        if e not in done and funcs[e].blocks and cut(funcs[e]):
            done.add(e)
            work += users[e]
    print(f"fast emitter: {len(done)} functions never return")


def mark_odd(funcs, runtime_funcs, game_id):
    """Functions whose pointers need translation: listed in odd_pointers.json, or building such an address."""
    all_cfg = json.loads((Path(__file__).parent / "odd_pointers.json").read_text(encoding="utf-8"))
    # Profiles are per game. Unknown games still get the instruction-based pointer scan below;
    # do not silently apply Ghost of Sparta's address ranges to another PSP title.
    cfg = all_cfg.get(game_id)
    if cfg is None:
        cfg = {"ranges": [], "functions": []}
    ranges = [(int(a, 16), int(b, 16)) for a, b in cfg["ranges"]]
    listed = {int(a, 16) for a in cfg["functions"]}
    n = 0
    for e, f in funcs.items():
        if not f.blocks: continue
        f.odd = e in listed or any(a <= e < b for a, b in ranges) or any(
            it.k == "i" and it.i.op == "lui" and (it.i.uimm in (0x4000, 1) or it.i.uimm & 0xBFE0 == 0x0400 and it.i.uimm & 0x1F < 0x20)
            for b in f.blocks.values() for it in b.items)
        n += f.odd
    print(f"fast emitter: {n} functions translate their pointers")


def generate(out, put, fninfos, prog, stubs, runtime_funcs, taken, chunk, checks=None):
    global ANY_CALLED
    ANY_CALLED = len(taken) >= len(fninfos)
    """Writes code_*.c, stubs.c, table.c and funcs.h for the fast runtime. Returns the emitter's statistics."""
    funcs: dict[int, Func] = {}
    for e, fi in fninfos.items():
        if e in runtime_funcs:
            f = Func(e, fi.name)
            f.runtime = runtime_funcs[e]
            f.livein = bit(4) | bit(5) | RA
            f.rin = RA
            f.maydef = CLOB
        else:
            f = build(fi, prog)
        f.taken = e in taken
        funcs[e] = f
    for s, (nid, lib, name) in stubs.items():
        f = Func(s, name)
        f.stub = (nid, lib, name)
        f.livein = (ARGS & mask(range(4, 12))) << SOFT
        f.maydef = bit(2) | bit(3) | bit(F0)
        funcs[s] = f
    noreturn(funcs)
    mark_odd(funcs, runtime_funcs, Path(out).name.removesuffix("_fast"))
    # calls of address 0 (weak symbols): the program checks before it calls
    for e in {t for f in list(funcs.values()) for b in f.blocks.values()
              for t in [it.g for it in b.items if it.k == "call"] + ([b.term[1]] if b.term[0] == "tail" else []) if t not in funcs}:
        f = Func(e, "missing")
        f.runtime = "rt_fast_missing()"
        f.maydef = bit(2)
        funcs[e] = f
        print(f"fast emitter: call of missing function {e:08X}")
    an = Analysis(funcs)
    em = Emitter(an, prog)
    gen = sorted(e for e, f in funcs.items() if not f.stub)

    def text(e):
        f = funcs[e]
        if f.runtime: return f"/* provided by the runtime */\n{em.proto(f)} {{ c->r[4] = r4; c->r[5] = r5; {f.runtime}; return c->r[2]; }}\n"
        t = f"/* {f.name} */\n" + em.emit(f)
        for old, new in (checks or {}).get(e, []):  # (runtime_funcs.json, "<game>_checks")
            if t.count(old) != 1: raise SystemExit(f"fast emitter: the check of {e:08X} has no place: {old}")
            t = t.replace(old, new)
        return t
    put("funcs.h", "#pragma once\n#include \"psp_fast.h\"\n" + "".join(em.proto(funcs[e]) + ";\n" for e in gen)
        + "".join(f"{em.proto(funcs[s])}; /* {v[1]}::{v[2]} */\n" for s, v in sorted(stubs.items())))
    names = {f"code_{n // chunk:03d}.c": gen[n:n + chunk] for n in range(0, len(gen), chunk)}

    def part(k, of):
        for name in list(names)[k::of]:
            put(name, "/* Generated by recomp.py --fast from the user's own game dump - personal use only. */\n#include \"funcs.h\"\n\n"
                + "\n".join(text(e) for e in names[name]))
    if hasattr(os, "fork"):  # the analysis is shared: only the writing is split
        n, kids = min(6, os.cpu_count() or 1), []
        for k in range(n):
            pid = os.fork()
            if pid == 0:
                code = 1
                try:
                    part(k, n)
                    code = 0
                except BaseException:
                    traceback.print_exc()
                finally:
                    sys.stdout.flush()
                    sys.stderr.flush()
                    os._exit(code)
            kids.append(pid)
        if any([os.waitpid(p, 0)[1] for p in kids]): raise SystemExit("fast emitter: writing the code failed")
    else:
        part(0, 1)
    for old in out.glob("code_*.c"):
        if old.name not in names: old.unlink()
    inline = {"sceKernelGetThreadId": "return c->uid;", "sceKernelIsCpuIntrEnable": "return 1;", "sceKernelCpuSuspendIntr": "return 1;",
              "sceKernelCpuResumeIntr": "return 0;", "sceKernelDcacheWritebackAll": "return 0;"}
    put("stubs.c", "#include \"funcs.h\"\n\n" + "".join(
        f"{em.proto(funcs[s])} {{ {inline[name]} }}\n" if name in inline else
        f"{em.proto(funcs[s])} {{ RT_STUB(0x{nid:08X}u, \"{lib}\", \"{name}\"); }}\n" for s, (nid, lib, name) in sorted(stubs.items())))
    tab = sorted(e for e, f in funcs.items() if e and (f.taken or f.stub or f.runtime))
    put("table.c", "#include \"funcs.h\"\n\nconst RtFuncEntry rt_funcs[] = {\n"
        + "".join(f"  {{0x{a:08X}u, (RtFunc)f_{a:08X}}},\n" for a in tab)
        + f"}};\nconst size_t rt_funcs_count = {len(tab)};\n")
    print(f"fast emitter: {len(tab)} callable indirectly")
    return an
