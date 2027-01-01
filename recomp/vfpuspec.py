"""Peace Walker: turns every call to the VFPU interpreter in generated C (rt_vfpu with a constant word and no pending
prefix) into a call of a function made for that word (rt_v_WORD, see the end of runtime/rt_vfpu.c).
Usage: vfpuspec.py GEN_DIR. Run it again after recomp.py; words from earlier runs are kept."""
import pathlib, re, sys
gen = pathlib.Path(sys.argv[1])
call = re.compile(r"rt_vfpu\(c, 0x([0-9A-F]{8})u, 0x[0-9A-F]{8}u\)")
words, changed = set(), 0
# the same with prefixes known beforehand (three constants written right before the call): rt_vq_WORD_S_T_D
pcall = re.compile(r"c->vctrl\[0\] = 0x([0-9A-F]+)u; c->vctrl\[1\] = 0x([0-9A-F]+)u; c->vctrl\[2\] = 0x([0-9A-F]+)u; rt_vfpu\(c, 0x([0-9A-F]{8})u, 0x[0-9A-F]{8}u\)")
pwords = set()
def pone(m):
    global changed
    if int(m[4], 16) >> 26 in (18, 50, 54, 55, 58, 62, 63): return m[0]
    pwords.add((m[4], m[1], m[2], m[3])); changed += 1
    return f"rt_vq_{m[4]}_{m[1]}_{m[2]}_{m[3]}(c)"
def one(m):
    global changed
    if int(m[1], 16) >> 26 in (18, 50, 54, 55, 58, 62, 63): return m[0]  # these use general registers or set prefixes
    words.add(m[1]); changed += 1
    return f"rt_v_{m[1]}(c)"
for f in gen.rglob("*.c"):
    text = f.read_text()
    lines, before = text.split("\n"), ""
    for k, l in enumerate(lines):
        if "rt_v_" in l: words.update(re.findall(r"rt_v_([0-9A-F]{8})\(c\)", l))
        if "rt_vq_" in l: pwords.update(re.findall(r"rt_vq_([0-9A-F]{8})_([0-9A-F]+)_([0-9A-F]+)_([0-9A-F]+)\(c\)", l))
        if "rt_vfpu(" in l and "vctrl[" in l: l = lines[k] = pcall.sub(pone, l)
        if "rt_vfpu(" in l and "vctrl[" not in l and "rt_vfpu(c, 0xD" + "C" not in before and "rt_vfpu(c, 0xDD" not in before and "rt_vfpu(c, 0xDE" not in before:
            lines[k] = call.sub(one, l)
        before = l
    new = "\n".join(lines)
    if new != text: f.write_text(new)
w = sorted(words)
(gen / "vfpu_spec.h").write_text("#pragma once\n" + "".join(f"void rt_v_{x}(RtCtx *c);\n" for x in w) + "".join("void rt_vq_%s_%s_%s_%s(RtCtx *c);\n" % x for x in sorted(pwords)))
(gen / "vfpu_spec.inc").write_text("".join(f"SPEC({x})\n" for x in w) + "".join("SPECQ(%s, %s, %s, %s)\n" % x for x in sorted(pwords)))
print(changed, "calls,", len(w), "functions")
