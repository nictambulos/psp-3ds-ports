"""Peace Walker: the camera keeps the game's normal directions (A looks right, Y left, X up, B down). In the tutorial's
confirm screens any camera button turns them round for good. Run it again after regenerating build/gen/ULES01372_fast."""
import os
p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..", "build/gen/ULES01372_fast/code_035.c")
s = open(p).read(); i = s.index("uint32_t f_08989868("); e = s.index("\n}\n", i); f = s[i:e]
a = "  if (t89898B4) goto L_089898C4;\n"                                  # sideways: always as with +72 set, the normal
b = "  if (t89898C8) goto L_089898D8;\n"                                  # up and down: the same with +76
if "gen_patch" not in f:
    assert f.count(a) == 1 and f.count(b) == 1
    f = f.replace(a, "  (void)t89898B4;  /* gen_patch.py */\n").replace(b, "  (void)t89898C8;\n")
    open(p, "w").write(s[:i] + f + s[e:])


# --- mistakes of the translation (tools/check_stack.py finds the first kind) ---
G = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..", "build/gen/ULES01372_fast/")
def sub(name, old, new):
    t = open(G + name).read()
    if new in t: return
    assert t.count(old) == 1, name
    open(G + name, "w").write(t.replace(old, new))

# 08813FE8 was cut in two at 08814000, and the first half lost its "sp -= 32": the main thread's stack rose 32 bytes a
# picture until it ran over the sound thread's (a freeze after some 7000 pictures).
sub("code_002.c", "uint32_t f_08813FE8(uint32_t r4) {\n    return f_08814000(r4);",
    "uint32_t f_08813FE8(uint32_t r4) {\n  c->r[29] = c->r[29] + 0xFFFFFFE0u;  /* gen_patch.py: 08814000 gives them back */\n    return f_08814000(r4);")

# 08EDB8EC (the tutorial's module): a jump table of 14 of which only one place was known; the others stopped the game.
S = "  *(uint32_t *)(h16 + 72) = %s; goto L_08EDB94C;"
cases = {"9BC": "2u", "9E8": "3u", "9DC": "4u", "96C": "7u", "994": "0xAu", "9A0": "0xCu", "9F4": "r6 ? 0xAu : 9u", "9C8": "r6 ? 0xCu : 0xBu"}
new = "switch (t8EDB934) { case 0x08EDB94Cu: goto L_08EDB94C;  /* gen_patch.py */\n"
new += "".join("    case 0x08EDB%su:%s\n" % (k, S % v) for k, v in cases.items())
new += "    case 0x08EDB93Cu: *(uint32_t *)(h16 + 72) = r6 ? 0xEu : 0xDu; if (r6) *(uint32_t *)(h16 + 336) = 0u; goto L_08EDB94C;\n"
new += "    case 0x08EDB9ACu: *(uint32_t *)(h16 + 72) = 0xEu; *(uint32_t *)(h16 + 336) = 0u; goto L_08EDB94C;\n    default:"
sub("prx_w00s01a/prx_w00s01a_014.c", "switch (t8EDB934) { case 0x08EDB94Cu: goto L_08EDB94C; default:", new)


# --- speed (all in the main program) ---
def whole(name):
    return open(G + name).read()
def head(name, func, attr, cut):
    """Marks a function as worth optimising, and lets rt_cut leave its part of the scene out (cut=N in pw_cfg.txt)."""
    t = whole(name); i = t.index("uint32_t f_%s(" % func); e = t.index("{\n", i) + 2
    if "rt_cut" in t[e:e + 90] or t[:i].endswith(HOT): return
    line = "  { extern int rt_cut; if (RT_UNLIKELY(rt_cut & %d)) return 0; }\n" % cut if cut else ""
    open(G + name, "w").write(t[:i] + (HOT if attr else "") + t[i:e] + line + t[e:])
HOT = '__attribute__((hot, optimize("O3"))) '
head("code_016.c", "08880EE8", 0, 4)
head("code_017.c", "0888A590", 1, 1)
head("code_017.c", "0888F1A0", 0, 2)
head("code_017.c", "0889016C", 1, 0)
head("code_017.c", "0889046C", 1, 0)
head("code_017.c", "08890E10", 0, 8)

# The clipping loop of 0888A590: its vector operations written out instead of called.
def inline(func, pairs):
    t = whole("code_017.c"); i = t.index("uint32_t f_%s(" % func); e = t.index("\n}\n", i); f = t[i:e]
    for old, new in pairs:
        if new in f: continue
        assert f.count(old) == 1, old
        f = f.replace(old, new)
    open(G + "code_017.c", "w").write(t[:i] + f + t[e:])
inline("0888A590", [
('  rt_v_D28F8094(c);\n',
"""  { const float sc_ = 1.0f / 32768.0f;
    c->v[80].f = (float)(int32_t)c->v[0].i * sc_; c->v[81].f = (float)(int32_t)c->v[1].i * sc_;
    c->v[82].f = (float)(int32_t)c->v[2].i * sc_; c->v[83].f = (float)(int32_t)c->v[3].i * sc_; }
"""),
('  rt_v_6E948184(c);\n',
"""  { for (int k_ = 0; k_ < 4; k_++) { float a_ = c->v[4 + k_].f - c->v[80 + k_].f; c->v[16 + k_].i = a_ > 0.0f ? 0x3F800000u : (a_ < 0.0f ? 0xBF800000u : 0u); } }
"""),
('  rt_vq_6F058580_A0050_FF_0(c);\n  rt_vq_6F058583_F00AA_FF_0(c);\n',
"""  { const float w_ = c->v[23].f, x_ = c->v[20].f, y_ = c->v[21].f;
    c->v[0].i = (x_ >= w_) ? 0x3F800000u : 0u; c->v[1].i = (-x_ >= w_) ? 0x3F800000u : 0u;
    c->v[2].i = (y_ >= w_) ? 0x3F800000u : 0u; c->v[3].i = (-y_ >= w_) ? 0x3F800000u : 0u;
    const uint32_t z_ = (-c->v[22].f >= w_) ? 0x3F800000u : 0u;
    c->v[12].i = c->v[13].i = c->v[14].i = c->v[15].i = z_; }
"""),
('  rt_v_D03D8080(c);\n  rt_vq_6F018181_A0050_FF_0(c);\n  rt_v_D03D83A0(c);\n  rt_v_D03D81C0(c);\n  rt_v_D03D84E0(c);\n',
"""  c->v[0].i = (c->v[0].i >> 24) | ((c->v[1].i >> 24) << 8) | ((c->v[2].i >> 24) << 16) | ((c->v[3].i >> 24) << 24);
  { const float w_ = c->v[7].f, x_ = c->v[4].f, y_ = c->v[5].f;
    c->v[4].i = (x_ >= w_) ? 0x3F800000u : 0u; c->v[5].i = (-x_ >= w_) ? 0x3F800000u : 0u;
    c->v[6].i = (y_ >= w_) ? 0x3F800000u : 0u; c->v[7].i = (-y_ >= w_) ? 0x3F800000u : 0u; }
  c->v[1].i = (c->v[12].i >> 24) | ((c->v[13].i >> 24) << 8) | ((c->v[14].i >> 24) << 16) | ((c->v[15].i >> 24) << 24);
  c->v[2].i = (c->v[4].i >> 24) | ((c->v[5].i >> 24) << 8) | ((c->v[6].i >> 24) << 16) | ((c->v[7].i >> 24) << 24);
  c->v[3].i = (c->v[16].i >> 24) | ((c->v[17].i >> 24) << 8) | ((c->v[18].i >> 24) << 16) | ((c->v[19].i >> 24) << 24);
  c->vctrl[0] = 0xE4u; c->vctrl[1] = 0xE4u; c->vctrl[2] = 0u;
"""),
])
