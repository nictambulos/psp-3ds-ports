/* Peace Walker's people. The game draws a person as some fifty lists of its model (material and strips), each after the
 * matrices of its bones: 87 rows, 160 matrices, 12 small textures for a soldier, and there are places with 15 of them.
 * The model never changes, and the matrices are the same 19 over and over. Here a person's calls are recognised by the
 * lists they name; the first time, all pieces are put together: one set of vertices that know their bones, one picture
 * with all textures. From then on a person is its bones and one to four draws.
 * Included by rt_ge3ds.c. */
#define NMODEL 24
#define CH_MATS 640
#define CH_CALLS 256
#define CH_PV 1536
#define CH_STRIDE 36
#define CH_OPS 8192
#define CH_INL 24   /* pieces written into the person's list itself: what the game moves by hand, hair and cloth */
typedef struct { uint32_t at; uint16_t nst, npi, nops; } CSet;  /* in Model.ops: calls of state lists, places in X.pv, words */
typedef struct { uint32_t vofs, iofs, n; CSet set; uint8_t nbones, tex, bone[24]; } CBatch;
typedef struct { uint32_t addr, bytes, sum; } CSum;
/* The form of a person's list from one piece to the next, learned when it was read word by word: afterwards only the ends
 * are looked at (the matrices are most of it, and hardly any are needed). len 0: not known, or written in place */
#define CH_PIECE 200
typedef struct { uint32_t H, first, last, base; uint16_t len, mat, pv, call, nmat, npv, ncall; uint8_t bone; } Piece;
typedef struct Model {
    uint32_t hash, seen, checked, uses, retry, texid;
    uint8_t state, fails, nid;   /* state 0: to be made, 1: ready, 2: not possible, 3: its picture is being made */
    struct Build *build;
    Piece *pc; uint16_t *moff, *poff, *coff; uint32_t *cbase; uint8_t *mslot, *cstate; uint16_t npc, nknown;
    uint16_t nmat, ncall, npv, nb, nlist, nrow, ntex, rows_all;
    CSet fin, inl[CH_INL];
    uint8_t ninl;
    uint8_t id[CH_MATS]; uint16_t rep[256];
    CBatch b[16];
    uint32_t *ops;
    CSum *list, *row, *texs;
    uint8_t *mem; uint32_t pa, bytes;
    Tex *tex;
    uint8_t has_clut;
} Model;
static Model *g_model[NMODEL];
static struct { const uint32_t *mat[CH_MATS]; uint8_t slot[CH_MATS]; uint32_t nmat, ncall, npv, hash, base, bone_n; const uint32_t *world;
    struct { const uint32_t *q; uint32_t mats, pv, base, state; const uint32_t *at; } call[CH_CALLS]; uint32_t pv[CH_PV]; const uint32_t *pvat[CH_PV];
    struct { const uint32_t *p; uint32_t H, base, len, bone; uint16_t mat, pv, call; uint8_t how; } pc[CH_PIECE + 1]; uint32_t npc, turn, nfast, slow_until;  /* how 0: read, 1: read, with a jump or drawn in place, 2: known */
    struct { const uint32_t *from, *end; uint32_t base, bone, mats, pv, calls; } inl[CH_INL]; uint32_t ninl; } X;
static uint32_t g_ch_draws, g_ch_rows, g_ch_n, g_ch_last[3], g_ch_made, g_ch_failed;
int g_no_chars;
static VF g_chvf;

static inline void cmd_set(uint32_t op) { const uint32_t c = op >> 24; if (ge.cmd[c] != op) { ge.cmd[c] = op; g_dirty |= g_dtab[c]; } }
static inline uint32_t rel_b(uint32_t base, uint32_t d) { return (ge.offset + ((base & 0x000F0000u) << 8 | d)) & 0x0FFFFFFFu; }

/* Lists that only set state (the lights) are made anew for each person: only that there is one counts. Lists of a model
 * stay (and are looked at in char_same), the others are read again in each frame. */
static struct { const uint32_t *q; uint32_t state, frame; } g_chk[256];
static __attribute__((noinline)) uint32_t call_kind(const uint32_t *q, uint32_t h) {
    uint32_t n = 0;
    while (q[n] >> 24 != GE_CMD_RET && q[n] >> 24 != GE_CMD_PRIM && n < 2000) n++;
    g_chk[h].q = q; g_chk[h].frame = g_frame_no;
    return g_chk[h].state = q[n] >> 24 == GE_CMD_RET;
}
static inline uint32_t call_state(const uint32_t *q) {
    const uint32_t h = ((uint32_t)q >> 4 ^ (uint32_t)q >> 12) & 255;
    if (g_chk[h].q == q && (!g_chk[h].state || g_chk[h].frame == g_frame_no)) return g_chk[h].state;
    return call_kind(q, h);
}

static const Model *tmpl_find(uint32_t j, uint32_t H) {
    for (int i = 0; i < NMODEL; i++) { const Model *m = g_model[i]; if (m && m->pc && m->state & 1 && j + 1 < m->npc && m->pc[j].H == H) return m; }
    return NULL;
}
/* Reads a person's list: its matrices, the lists it calls, the state in between. 0: it is something else. */
static __attribute__((hot, optimize("O3"))) int char_scan(const uint32_t *p) {
    /* most lists are something else, which shows soon */
    for (int i = 0;; i++) {
        const uint32_t c = p[i] >> 24;
        if (c == GE_CMD_CALL || c == GE_CMD_BONEMATRIXNUMBER) break;
        if (i == 40 || c == GE_CMD_VADDR || c == GE_CMD_PRIM || c == GE_CMD_RET || c == GE_CMD_JUMP) return 0;
    }
    uint32_t base = ge.cmd[GE_CMD_BASE], bone = ge.bone_n, nm = 0, nc = 0, np = 0, vt = ge.cmd[GE_CMD_VERTEXTYPE], H = 0x811C9DC5u;
    X.turn = X.turn * 1103515245u + 12345u;
    const int full = !(X.turn >> 16 & 7) || g_frame_no < X.slow_until;  /* now and then every word is read all the same */
    X.nfast = 0;
    const Model *T = NULL;
    X.world = NULL; X.ninl = 0;
    for (uint32_t j = 0; j < CH_PIECE; j++) {
        if (T && j + 1 < T->npc) {
            const Piece *t = &T->pc[j];
            if (t->len && p[t->len - 1] == t->last && !((p[0] ^ t->first) >> 24)) {
                const uint16_t *o = T->moff + t->mat;
                for (uint32_t i = 0; i < t->nmat; i++) X.mat[nm + i] = p + o[i];
                memcpy(X.slot + nm, T->mslot + t->mat, t->nmat);
                o = T->poff + t->pv;
                for (uint32_t i = 0; i < t->npv; i++) X.pv[np + i] = p[o[i]];
                o = T->coff + t->call;
                for (uint32_t i = 0; i < t->ncall; i++) {
                    X.call[nc + i].q = (const uint32_t *)gp(rel_b(T->cbase[t->call + i], p[o[i]] & 0xFFFFFC));
                    X.call[nc + i].state = T->cstate[t->call + i];
                }
                nm += t->nmat; np += t->npv; nc += t->ncall;
                base = t->base; bone = t->bone; H = t->H;
                X.pc[j].how = 2; X.nfast++;
                p += t->len;
                continue;
            }
            T = NULL;
        }
        const uint32_t *from = p;
        uint32_t h = 0x811C9DC5u, how = 0, steps = 0;
        X.pc[j].p = p; X.pc[j].mat = (uint16_t)nm; X.pc[j].pv = (uint16_t)np; X.pc[j].call = (uint16_t)nc;
        X.inl[X.ninl].from = p; X.inl[X.ninl].base = base; X.inl[X.ninl].bone = bone; X.inl[X.ninl].mats = nm; X.inl[X.ninl].pv = np; X.inl[X.ninl].calls = nc;
        for (;;) {
            if (++steps > 4000) return 0;
            const uint32_t op = *p++, c = op >> 24, d = op & 0xFFFFFF;
            if (c == GE_CMD_BONEMATRIXDATA) {
                if (bone % 12 || bone >= 96 || p[10] >> 24 != GE_CMD_BONEMATRIXDATA || nm == CH_MATS) return 0;
                X.mat[nm] = p - 1; X.slot[nm++] = (uint8_t)(bone / 12);
                bone += 12; p += 11;
                continue;
            }
            const int kind = g_kind[c];
            if (kind == K_NOP || kind == K_VADDR || kind == K_CLUT) continue;  /* (the last two for char_piece) */
            if (kind == K_STATE) {
                if (c == GE_CMD_BASE) { base = op; continue; }
                if (np == CH_PV) return 0;
                if (c == GE_CMD_VERTEXTYPE) vt = op;
                X.pvat[np] = p - 1; X.pv[np++] = op;
                h = (h ^ (c == GE_CMD_AMBIENTCOLOR || c == GE_CMD_AMBIENTALPHA ? c : op)) * 0x01000193u;
            } else if (kind == K_CALL) {
                const uint32_t *q = (const uint32_t *)gp(rel_b(base, d & 0xFFFFFC));
                if (nc == CH_CALLS) return 0;
                X.call[nc].q = q; X.call[nc].mats = nm; X.call[nc].pv = np; X.call[nc].base = base; X.call[nc].at = p - 1;
                const uint32_t state = X.call[nc++].state = call_state(q);
                h = (h ^ (state ? 1 : (uint32_t)q)) * 0x01000193u;
                if (!state) break;
            } else if (kind == K_JUMP) { p = (const uint32_t *)gp(rel_b(base, d & 0xFFFFFC)); how = 1; }
            else if (kind == K_MTXN) {
                if (c == GE_CMD_BONEMATRIXNUMBER) bone = d & 0x7F;
                else if (c == GE_CMD_WORLDMATRIXNUMBER && !(d & 15) && p[0] >> 24 == GE_CMD_WORLDMATRIXDATA && p[11] >> 24 == GE_CMD_WORLDMATRIXDATA) {
                    if (!X.world) X.world = p;
                    else if (memcmp(X.world, p, 48)) return 0;
                    p += 12;
                } else return 0;
            } else if (kind == K_PRIM) {
                const uint32_t nw = vt >> 9 & 3 ? (vt >> 14 & 7) + 1 : 0;
                while (p[0] >> 24 == GE_CMD_PRIM) p++;
                if (nm - X.inl[X.ninl].mats < nw || X.ninl == CH_INL - 1) return 0;
                X.inl[X.ninl].end = p;
                h = 0x5A000000u ^ nw ^ (np - X.inl[X.ninl].pv) << 8;  /* its addresses change all the time */
                X.ninl++;
                how = 1;
                break;
            } else if (kind == K_RET) {
                if (nm < 8 || nc < 6 || !X.world) return 0;
                X.nmat = nm; X.ncall = nc; X.npv = np; X.base = base; X.bone_n = bone; X.npc = j + 1;
                X.pc[j].how = 1; X.pc[j].H = 0;
                X.hash = ((H ^ h) * 0x01000193u ^ nm << 16 ^ nc) * 0x01000193u;
                return 1;
            } else return 0;
        }
        H = (H ^ h) * 0x01000193u;
        X.pc[j].H = H; X.pc[j].how = (uint8_t)how; X.pc[j].len = (uint32_t)(p - from); X.pc[j].base = base; X.pc[j].bone = bone;
        if (!full) T = tmpl_find(j, H);
    }
    return 0;
}
static void tmpl_free(Model *m) { free(m->pc); free(m->moff); free(m->cbase); m->pc = NULL; m->moff = NULL; m->cbase = NULL; m->npc = m->nknown = 0; }
static __attribute__((noinline)) void tmpl_learn(Model *m) {
    if (!m->pc) {
        const uint32_t all = X.nmat + X.npv + X.ncall;
        m->pc = calloc(X.npc, sizeof(Piece)); m->moff = malloc(all * 2 + X.nmat + X.ncall); m->cbase = malloc(X.ncall * 4);
        if (!m->pc || !m->moff || !m->cbase) { tmpl_free(m); return; }
        m->poff = m->moff + X.nmat; m->coff = m->poff + X.npv; m->mslot = (uint8_t *)(m->coff + X.ncall); m->cstate = m->mslot + X.nmat;
        m->npc = (uint16_t)X.npc;
    }
    for (uint32_t j = 0; j + 1 < X.npc; j++) {
        Piece *t = &m->pc[j];
        if (X.pc[j].how == 2 || t->len) continue;
        if (!t->H) { t->H = X.pc[j].H; if (X.pc[j].how == 1) continue; }
        if (X.pc[j].how || X.pc[j].len > 3000) continue;
        const uint32_t *p = X.pc[j].p;
        const uint32_t e_m = j + 1 < X.npc && X.pc[j + 1].how != 2 ? X.pc[j + 1].mat : 0xFFFF;
        if (e_m == 0xFFFF) continue;  /* (where it ends is known from the next one) */
        *t = (Piece){ .H = X.pc[j].H, .first = p[0], .last = p[X.pc[j].len - 1], .base = X.pc[j].base, .bone = (uint8_t)X.pc[j].bone, .mat = X.pc[j].mat, .pv = X.pc[j].pv, .call = X.pc[j].call,
            .nmat = (uint16_t)(X.pc[j + 1].mat - X.pc[j].mat), .npv = (uint16_t)(X.pc[j + 1].pv - X.pc[j].pv), .ncall = (uint16_t)(X.pc[j + 1].call - X.pc[j].call) };
        for (uint32_t i = 0; i < t->nmat; i++) { m->moff[t->mat + i] = (uint16_t)(X.mat[t->mat + i] - p); m->mslot[t->mat + i] = X.slot[t->mat + i]; }
        for (uint32_t i = 0; i < t->npv; i++) m->poff[t->pv + i] = (uint16_t)(X.pvat[t->pv + i] - p);
        for (uint32_t i = 0; i < t->ncall; i++) { m->coff[t->call + i] = (uint16_t)(X.call[t->call + i].at - p); m->cbase[t->call + i] = X.call[t->call + i].base; m->cstate[t->call + i] = (uint8_t)X.call[t->call + i].state; }
        t->len = (uint16_t)X.pc[j].len;
        m->nknown++;
    }
}

/* the state that makes no difference here, or is worked into the vertices */
static uint32_t g_chign[8];
static void char_init(void) {
    static const uint8_t ig[] = { GE_CMD_VERTEXTYPE, GE_CMD_BASE, GE_CMD_TEXSCALEU, GE_CMD_TEXSCALEV, GE_CMD_TEXOFFSETU, GE_CMD_TEXOFFSETV, GE_CMD_TEXADDR0, GE_CMD_TEXBUFWIDTH0,
        GE_CMD_CLUTADDR, GE_CMD_CLUTADDRUPPER, GE_CMD_TEXSIZE0, GE_CMD_TEXMODE, GE_CMD_TEXFORMAT, GE_CMD_CLUTFORMAT, GE_CMD_TEXWRAP, GE_CMD_TEXFILTER, GE_CMD_TEXMAPMODE,
        GE_CMD_TEXSHADELS, GE_CMD_VIEWPORTZCENTER, GE_CMD_MATERIALAMBIENT, GE_CMD_MATERIALALPHA, 0x57, 0x5B, GE_CMD_FOGENABLE, 0xC8 };
    for (size_t i = 0; i < sizeof(ig); i++) g_chign[ig[i] >> 5] |= 1u << (ig[i] & 31);
    VF *f = &g_chvf;
    f->vt = 0x02000000u; f->tc = 2; f->col = 7; f->pos = 3; f->opos = 12; f->otc = 24; f->ocol = 28; f->onrm = 32; f->nrm = 1; f->stride = CH_STRIDE; f->ok = 1;
#define A(type, count) ((uint32_t)(type) | ((uint32_t)(count) - 1) << 2)
    f->nattr = 6;
    f->fmt_lo = A(2, 4) | A(1, 4) << 4 | A(3, 3) << 8 | A(2, 2) << 12 | A(1, 4) << 16 | A(0, 4) << 20;
#undef A
    f->perm_lo = 4 | 5 << 4 | 0 << 8 | 3 << 12 | 2 << 16 | 1 << 20;
    f->fmt_hi = (0xFFFu << 6 & 0xFFFu) << 16 | 5u << 28;
    f->cfg1 = 0x76543210u & ((1u << 24) - 1);
    f->cfg2 = (uint32_t)CH_STRIDE << 16 | 6u << 28;
}

typedef struct { uint32_t addr, clut, w, h, cf, stride; uint8_t fmt, swz; uint16_t x, y; } CTex;
typedef struct Build { CTex t[64]; Tex s; int n, i, level, row, mips; uint32_t w, h, bytes; uint8_t *d; int type; uint64_t t0; } Build;
static void build_drop(Model *m) {
    if (!m->build) return;
    if (m->build->s.data) linearFree(m->build->s.data);
    if (m->build->d) linearFree(m->build->d);
    if (m->tex && m->tex->addr == m->texid && !m->tex->used) memset(m->tex, 0, sizeof(Tex));
    free(m->build);
    m->build = NULL; m->tex = NULL;
}
static void model_drop(Model *m) {
    build_drop(m);
    if (m->mem) { gpu_idle(); linearFree(m->mem); }
    if (m->tex && m->tex->addr == m->texid) { gpu_idle(); tex_free(m->tex); }
    free(m->ops); free(m->list); free(m->row); free(m->texs);
    m->mem = NULL; m->tex = NULL; m->ops = NULL; m->list = m->row = m->texs = NULL;
    m->nb = 0;
}
static int models_evict(uint32_t unseen) {
    for (int i = 0; i < NMODEL; i++) {
        Model *m = g_model[i];
        if (!m || (!m->mem && !m->build) || (unseen && m->seen + unseen >= g_frame_no)) continue;
        model_drop(m);
        m->state = 0;
        return 1;
    }
    return 0;
}
static void *char_linear(uint32_t bytes) {
    for (;;) {
        void *p = linearMemAlign(bytes, 128);
        if (p) return p;
        int k = -1;
        for (int i = 0; i < NMODEL; i++) if (g_model[i] && g_model[i]->mem && g_model[i]->seen + 120 < g_frame_no && (k < 0 || g_model[i]->seen < g_model[k]->seen)) k = i;
        if (k >= 0) { model_drop(g_model[k]); g_model[k]->state = 0; continue; }
        if (!tex_evict()) return NULL;
    }
}

typedef struct { uint32_t vaddr, vt; const uint32_t *w; float su, sv, ou, ov, zc; uint32_t mat; uint16_t n, nv, group; int16_t tex; uint8_t wrap, usecol; int16_t m[8]; } CRow;
typedef struct { uint32_t st[256]; uint8_t by[256]; uint16_t from[256]; } CGroup;

/* All textures of a model side by side. Their sides are powers of two: each lies at a multiple of its own size. */
static int atlas_place(CTex *t, int n, uint32_t aw, uint32_t ah) {
    static uint64_t used[128];  /* 8 x 8 texels each */
    memset(used, 0, sizeof(used));
    for (uint32_t size = 512 * 512; size >= 64; size >>= 1)
        for (int i = 0; i < n; i++) {
            const uint32_t w = t[i].w < 8 ? 8 : t[i].w, h = t[i].h < 8 ? 8 : t[i].h;
            if (w * h != size) continue;
            int ok = 0;
            for (uint32_t y = 0; y + h <= ah && !ok; y += h) for (uint32_t x = 0; x + w <= aw && !ok; x += w) {
                const uint64_t m = (w == 512 ? ~0ull : (1ull << (w / 8)) - 1) << (x / 8);
                uint64_t any = 0;
                for (uint32_t k = y / 8; k < (y + h) / 8; k++) any |= used[k] & m;
                if (any) continue;
                for (uint32_t k = y / 8; k < (y + h) / 8; k++) used[k] |= m;
                t[i].x = (uint16_t)x; t[i].y = (uint16_t)y; ok = 1;
            }
            if (!ok) return 0;
        }
    return 1;
}
static uint32_t tex_len(const CTex *t) { static const uint8_t bits[6] = { 16, 16, 16, 32, 4, 8 }; return t->stride * t->h * bits[t->fmt] / 8; }
static uint32_t clut_len(const CTex *t) { return (t->fmt == 4 ? 16u : 256u) * ((t->cf & 3) == 3 ? 4 : 2); }
/* The chip's own compression: 4 x 4 texels in 8 bytes, two halves with a colour each and steps of brightness from it. A
 * quarter of the memory (there is hardly any left) and of the reading. q: the texels as they lie in a tile, 16 bits. */
static const uint8_t g_etc_at[16] = { 0, 4, 1, 5, 8, 12, 9, 13, 2, 6, 3, 7, 10, 14, 11, 15 };  /* 4 x + y */
static __attribute__((optimize("O3"))) uint64_t etc_block(const uint16_t *q, int type, uint64_t *alpha) {
    static const uint8_t step[8][2] = { { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 }, { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
    int p[16][3], s[4][3] = { { 0 } };
    uint64_t al = 0;
    for (int i = 0; i < 16; i++) {
        const uint32_t v = q[i];
        int r, g, b, a = 15;
        if (type == GPU_RGB565) { r = (int)(v >> 11) << 3; g = (int)(v >> 5 & 63) << 2; b = (int)(v & 31) << 3; }
        else if (type == GPU_RGBA5551) { r = (int)(v >> 11) << 3; g = (int)(v >> 6 & 31) << 3; b = (int)(v >> 1 & 31) << 3; a = v & 1 ? 15 : 0; }
        else { r = (int)(v >> 12) * 17; g = (int)(v >> 8 & 15) * 17; b = (int)(v >> 4 & 15) * 17; a = (int)(v & 15); }
        if (type != GPU_RGBA4) { r |= r >> 5; g |= g >> (type == GPU_RGB565 ? 6 : 5); b |= b >> 5; }
        p[i][0] = r; p[i][1] = g; p[i][2] = b;
        s[i >> 2][0] += r; s[i >> 2][1] += g; s[i >> 2][2] += b;
        al |= (uint64_t)(uint32_t)a << (4 * g_etc_at[i]);
    }
    if (alpha) *alpha = al;
    int d0 = 0, d1 = 0;
    for (int k = 0; k < 3; k++) { d0 += abs(s[0][k] + s[2][k] - s[1][k] - s[3][k]); d1 += abs(s[0][k] + s[1][k] - s[2][k] - s[3][k]); }
    const int flip = d1 > d0;
    int c[2][3], base[2][3], diff = 1;
    for (int k = 0; k < 3; k++) {
        c[0][k] = flip ? s[0][k] + s[1][k] : s[0][k] + s[2][k]; c[1][k] = flip ? s[2][k] + s[3][k] : s[1][k] + s[3][k];
        const int a5 = (c[0][k] * 31 + 1020) / 2040, b5 = (c[1][k] * 31 + 1020) / 2040;
        if (b5 - a5 < -4 || b5 - a5 > 3) diff = 0;
    }
    uint32_t hi = (uint32_t)flip | (uint32_t)diff << 1;
    for (int k = 0; k < 3; k++) {
        const int at = 24 - k * 8;
        if (diff) {
            const int a5 = (c[0][k] * 31 + 1020) / 2040, b5 = (c[1][k] * 31 + 1020) / 2040;
            hi |= (uint32_t)(a5 << 3 | ((b5 - a5) & 7)) << at;
            base[0][k] = a5 << 3 | a5 >> 2; base[1][k] = b5 << 3 | b5 >> 2;
        } else {
            const int a4 = (c[0][k] * 15 + 1020) / 2040, b4 = (c[1][k] * 15 + 1020) / 2040;
            hi |= (uint32_t)(a4 << 4 | b4) << at;
            base[0][k] = a4 * 17; base[1][k] = b4 * 17;
        }
    }
    int d[16], m[2] = { 0, 0 };
    for (int i = 0; i < 16; i++) {
        const int h = flip ? i >> 3 : i >> 2 & 1;
        d[i] = (p[i][0] - base[h][0] + 2 * (p[i][1] - base[h][1]) + p[i][2] - base[h][2]) / 4;
        const int a = abs(d[i]);
        if (a > m[h]) m[h] = a;
    }
    int t[2];
    for (int h = 0; h < 2; h++) { t[h] = 0; while (t[h] < 7 && step[t[h]][1] + (step[t[h] + 1][1] - step[t[h]][1]) / 2 < m[h]) t[h]++; }
    hi |= (uint32_t)t[0] << 5 | (uint32_t)t[1] << 2;
    uint32_t lo = 0;
    for (int i = 0; i < 16; i++) {
        const int h = flip ? i >> 3 : i >> 2 & 1, a = abs(d[i]);
        if (a * 2 > step[t[h]][0] + step[t[h]][1]) lo |= 1u << g_etc_at[i];
        if (d[i] < 0) lo |= 0x10000u << g_etc_at[i];
    }
    return (uint64_t)hi << 32 | lo;
}
static int tex_clear(const CTex *t) {  /* whether some of it can be seen through */
    if (t->fmt == 0) return 0;
    if (t->fmt < 4) return 1;
    const int pf = t->cf & 3, n = t->fmt == 4 ? 16 : 256;
    const uint32_t shift = t->cf >> 2 & 31, mask = t->cf >> 8 & 255, start = (t->cf >> 16 & 31) << 4;
    const uint8_t *c = gp(t->clut);
    for (int i = 0; i < n; i++) {
        const uint32_t k = ((uint32_t)i >> shift & mask) | start;
        if ((pf == 3 ? ((const uint32_t *)c)[k & 255] : to8888(((const uint16_t *)c)[k & 511], pf)) >> 24 < 248) return 1;
    }
    return 0;
}
/* where each texture goes, and the room for all */
static int g_ch_full;
static int atlas_plan(Model *m, const CTex *t, int n) {
    static const uint16_t sz[6][2] = { { 128, 128 }, { 256, 128 }, { 256, 256 }, { 512, 256 }, { 512, 512 }, { 512, 1024 } };
    Build *b = m->build = calloc(1, sizeof(Build));
    if (!b) return 0;
    memcpy(b->t, t, (size_t)n * sizeof(CTex));
    b->n = n; b->type = GPU_ETC1; b->mips = 3; b->t0 = svcGetSystemTick();
    int k = 0;
    while (k < 6 && !atlas_place(b->t, n, sz[k][0], sz[k][1])) k++;
    if (k == 6) return 0;
    for (int i = 0; i < n; i++) {
        const uint32_t w = t[i].w < 8 ? 8 : t[i].w, h = t[i].h < 8 ? 8 : t[i].h, l = w < h ? w : h;
        if (tex_clear(&t[i])) b->type = GPU_ETC1A4;
        while (b->mips && l >> b->mips < 4) b->mips--;
    }
    b->w = sz[k][0]; b->h = sz[k][1];
    const uint32_t base = b->type == GPU_ETC1 ? b->w * b->h / 2 : b->w * b->h;
    b->bytes = base;
    for (int i = 1; i <= b->mips; i++) b->bytes += base >> i * 2;
    for (;;) {
        for (int i = 0; i < NTEX && !m->tex; i++) if (!g_tex[i].addr) m->tex = &g_tex[i];
        if (m->tex || !tex_evict()) break;
    }
    if (!m->tex) return 0;
    static uint32_t serial;
    m->texid = 0xF0000000u | (++serial << 4 & 0x0FFFFFF0u);
    m->tex->addr = m->texid; m->tex->dim = b->h | b->w << 16;  /* (taken) */
    if (!(b->d = char_linear(b->bytes))) { g_ch_full = 1; return 0; }
    memset(b->d, 0, b->bytes);
    return 1;
}
/* a little of it in each frame, so that nothing is felt. 1: finished, -1: no memory */
static __attribute__((optimize("O3"))) int atlas_step(Model *m, uint64_t until) {
    Build *b = m->build;
    const int unit = b->type == GPU_ETC1 ? 1 : 2;
    for (; b->i < b->n; b->i++) {
        const CTex *t = &b->t[b->i];
        if (!b->s.data) {
            if (svcGetSystemTick() > until) return 0;
            b->s = (Tex){ .addr = t->addr, .clut = t->clut };
            g_want_mips = 1;
            const int ok = tex_make(&b->s, t->w, t->h, t->fmt, t->swz, t->stride, t->cf);
            g_want_mips = 0;
            if (!ok) { b->s.data = NULL; return -1; }
            g_texbytes -= tex_bytes(&b->s);
            if (b->s.type == GPU_RGBA8) return -1;
        }
        const uint32_t w = b->s.dim >> 16, h = b->s.dim & 0xFFFF;
        for (; b->level <= b->mips; b->level++, b->row = 0) {
            const int l = b->level, own = l <= b->s.mips;
            uint64_t *d = (uint64_t *)b->d;
            const uint16_t *q = b->s.data;
            for (int i = 0; i < l; i++) d += (b->w * b->h >> i * 2) / 16 * (uint32_t)unit;
            for (int i = 0; i < (own ? l : l - 1); i++) q += w * h >> i * 2;
            const uint32_t bw = (w >> l) / 4, bh = (h >> l) / 4, x0 = (t->x >> l) / 4u, y0 = (t->y >> l) / 4u, tw = (b->w >> l) / 8;
            for (; b->row < (int)bh; b->row++) {
                if (svcGetSystemTick() > until) return 0;
                const uint32_t y = (uint32_t)b->row;
                for (uint32_t x = 0; x < bw; x++) {
                    uint16_t few[16];
                    const uint16_t *s = q + ((y / 2) * (bw / 2) + x / 2) * 64 + ((x & 1) + 2 * (y & 1)) * 16;
                    if (!own) {  /* four texels of the bigger one make one */
                        s = q + (y * ((w >> (l - 1)) / 8) + x) * 64;
                        const uint32_t c = b->s.type == GPU_RGB565 ? 0xF7DE : b->s.type == GPU_RGBA5551 ? 0xF7BC : 0xEEEE;
                        for (int i = 0; i < 16; i++, s += 4) {
                            const uint32_t e = (s[0] & s[1]) + ((s[0] ^ s[1]) & c) / 2, f = (s[2] & s[3]) + ((s[2] ^ s[3]) & c) / 2;
                            few[i] = (uint16_t)((e & f) + ((e ^ f) & c) / 2);
                        }
                        s = few;
                    }
                    const uint32_t bx = x0 + x, by = y0 + y;
                    uint64_t *o = d + (((by / 2) * tw + bx / 2) * 4 + (bx & 1) + 2 * (by & 1)) * (uint32_t)unit;
                    if (unit == 2) { o[1] = etc_block(s, b->s.type, &o[0]); } else o[0] = etc_block(s, b->s.type, NULL);
                }
            }
        }
        b->level = b->row = 0;
        linearFree(b->s.data); b->s.data = NULL;
    }
    GSPGPU_FlushDataCache(b->d, b->bytes);
    Tex *a = m->tex;
    a->type = (uint8_t)b->type; a->mips = (uint8_t)b->mips; a->data = b->d; a->pa = osConvertVirtToPhys(b->d); a->used = 1; a->seen = g_frame_no;
    Tex **c = &g_texh[(a->addr >> 4 ^ a->clut >> 5) & 255];
    a->next = *c; *c = a;
    g_texbytes += b->bytes;
    printf("[personajes] %08lX: lamina de %lu x %lu, %d texturas, %lu KB%s, en %.0f ms\n", (unsigned long)m->hash, (unsigned long)b->w, (unsigned long)b->h, b->n, (unsigned long)b->bytes / 1024, unit == 2 ? " con transparencia" : "", (double)(svcGetSystemTick() - b->t0) / 268112);
    b->d = NULL;
    free(b); m->build = NULL;
    return 1;
}

static uint32_t tex_sum(uint32_t a, uint32_t bytes) { return bytes <= 1024 ? whole_sum((const uint32_t *)a, bytes) : vertex_sum((const uint32_t *)a, bytes); }
/* it was only memory that was missing: soon tried again */
static int char_full(void) { g_ch_full = 1; return 0; }
static int char_fail(const char *why) { static int told; if (told < 40) { told++; printf("[personajes] %08lX: no se une (%s)\n", (unsigned long)X.hash, why); } return 0; }
/* what has to be set for this state: who said it last tells from where it comes */
static int set_make(Model *m, uint32_t *no, CSet *s, const uint32_t *st, const uint8_t *by, const uint16_t *from) {
    if (*no + 600 > CH_OPS) return 0;
    uint32_t *o = m->ops + *no, k = 0;
    s->at = *no; s->nst = s->npi = s->nops = 0;
    for (uint32_t i = 0; i < X.ncall; i++) {
        int any = 0;
        for (int c = 0; c < 256 && !any; c++) any = by[c] == 2 && from[c] == i;
        if (any && s->nst < 32) { o[k++] = i; s->nst++; }
    }
    for (int c = 0; c < 256; c++) if (by[c] == 1 && c != GE_CMD_BASE) { o[k++] = from[c]; s->npi++; }
    for (int c = 0; c < 256; c++) if (by[c] == 3 && c != GE_CMD_BASE) { o[k++] = st[c]; s->nops++; }
    *no += k;
    return 1;
}
static __attribute__((noinline)) int char_make_(Model *m, CRow *R, CGroup *G, CTex *T) {
    int nr = 0, ng = 0, nt = 0, nl = 0;
    static uint32_t st[256]; static uint8_t by[256]; static uint16_t from[256];
    int16_t cur[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    uint32_t mat = 0, pv = 0, clut = g_clut_addr, vaddr = 0;
    memcpy(st, ge.cmd, sizeof(st)); memset(by, 0, sizeof(by));
    m->has_clut = 0;
    m->list = calloc(X.ncall, sizeof(CSum)); m->ops = malloc(CH_OPS * 4);
    if (!m->list || !m->ops) return char_full();
    uint32_t no = 0, ii = 0;
    m->ninl = (uint8_t)X.ninl;
#define PV_TO(n) for (; pv < (n); pv++) { const uint32_t c = X.pv[pv] >> 24; st[c] = X.pv[pv]; by[c] = 1; from[c] = (uint16_t)pv; }
#define INL_TO(k) for (; ii < X.ninl && X.inl[ii].calls == (k); ii++) { PV_TO(X.inl[ii].pv) if (!set_make(m, &no, &m->inl[ii], st, by, from)) return char_fail("ordenes"); }
    for (uint32_t k = 0; k < X.ncall; k++) {
        INL_TO(k)
        for (; mat < X.call[k].mats; mat++) cur[X.slot[mat]] = (int16_t)mat;
        PV_TO(X.call[k].pv)
        const uint32_t *q = X.call[k].q;
        uint32_t n = 0, prims = 0, base = X.call[k].base;
        while (q[n] >> 24 != GE_CMD_RET) { if (q[n] >> 24 == GE_CMD_PRIM) prims = 1; if (++n == 2000) return char_fail("lista larga"); }
        if (!prims != (int)X.call[k].state) { memset(g_chk, 0, sizeof(g_chk)); return char_fail("lista cambiada"); }
        if (prims) {
            int i = 0;
            while (i < nl && m->list[i].addr != (uint32_t)q) i++;
            if (i == nl) m->list[nl++] = (CSum){ (uint32_t)q, (n + 1) * 4, whole_sum(q, (n + 1) * 4) };
        } else { const Leaf *l = leaf_get(q); if (!l || l->nrow) return char_fail("lista de estado"); }
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t op = q[i], c = op >> 24, d = op & 0xFFFFFF;
            const int kind = g_kind[c];
            if (kind == K_NOP) continue;
            if (c == GE_CMD_BASE) { base = op; st[c] = op; by[c] = 3; continue; }
            if (kind == K_STATE) { st[c] = op; by[c] = prims ? 3 : 2; from[c] = (uint16_t)k; continue; }
            if (kind == K_VADDR) { vaddr = rel_b(base, d); continue; }
            if (kind == K_CLUT) { clut = resolve(((st[GE_CMD_CLUTADDRUPPER] & 0x0F0000) << 8) | (st[GE_CMD_CLUTADDR] & 0xFFFFF0)); m->has_clut = 1; continue; }
            if (kind != K_PRIM) return char_fail("orden rara");
            uint32_t e = i, nv = 0;
            for (; q[e] >> 24 == GE_CMD_PRIM; e++) { if ((q[e] >> 16 & 7) != 4) return char_fail("no son tiras"); nv += q[e] & 0xFFFF; }
            if (nr == 400) return char_fail("muchas filas");
            CRow *r = &R[nr];
            const uint32_t vt = st[GE_CMD_VERTEXTYPE] & 0xFFFFFF;
            const VF *f = vformat(vt);
            *r = (CRow){ .vaddr = vaddr, .vt = vt, .w = q + i, .n = (uint16_t)(e - i), .nv = (uint16_t)nv, .tex = -1, .wrap = 0 };
            if (vt & 0x801800u || !f->ok || !f->nw || nv > 4000) return char_fail("formato de vertices");
            for (int j = 0; j < f->nw; j++) if ((r->m[j] = cur[j]) < 0) { printf("[personajes] llamada %lu de %lu, hueso %d de %d, matrices %lu\n", (unsigned long)k, (unsigned long)X.ncall, j, f->nw, (unsigned long)mat); return char_fail("hueso de antes"); }
            r->su = ge_float(st[GE_CMD_TEXSCALEU]); r->sv = ge_float(st[GE_CMD_TEXSCALEV]); r->ou = ge_float(st[GE_CMD_TEXOFFSETU]); r->ov = ge_float(st[GE_CMD_TEXOFFSETV]);
            r->zc = ge_float(st[GE_CMD_VIEWPORTZCENTER]);
            r->mat = (st[GE_CMD_MATERIALAMBIENT] & 0xFFFFFF) | st[GE_CMD_MATERIALALPHA] << 24;
            r->wrap = (uint8_t)((st[GE_CMD_TEXWRAP] & 1) | (st[GE_CMD_TEXWRAP] >> 7 & 2));
            r->usecol = f->col >= 4 && (!(st[GE_CMD_LIGHTINGENABLE] & 1) || st[GE_CMD_MATERIALUPDATE] & 1);
            if ((st[GE_CMD_TEXMAPMODE] & 3) == 2 && !(st[GE_CMD_ALPHABLENDENABLE] & 1)) return char_fail("reflejo");
            if ((st[GE_CMD_TEXMAPMODE] & 3) == 2) { vaddr += nv * f->stride; i = e - 1; continue; }  /* reflections are left out as before */
            if (st[GE_CMD_TEXTUREMAPENABLE] & 1) {
                const uint32_t ts = st[GE_CMD_TEXSIZE0];
                CTex t = { .addr = resolve((st[GE_CMD_TEXADDR0] & 0xFFFFF0) | ((st[GE_CMD_TEXBUFWIDTH0] & 0x0F0000) << 8)), .w = 1u << (ts & 15), .h = 1u << (ts >> 8 & 15),
                           .fmt = (uint8_t)(st[GE_CMD_TEXFORMAT] & 15), .swz = (uint8_t)(st[GE_CMD_TEXMODE] & 1), .stride = st[GE_CMD_TEXBUFWIDTH0] & 0x7FF, .cf = st[GE_CMD_CLUTFORMAT] & 0x1FFFFF };
                if (t.fmt > 5 || t.fmt == 3 || t.w > 512 || t.h > 512 || !t.stride) return char_fail("textura");
                if (t.fmt >= 4) t.clut = clut; else t.cf = 0;
                int j = 0;
                while (j < nt && !(T[j].addr == t.addr && (T[j].clut == t.clut || (T[j].cf == t.cf && T[j].fmt == t.fmt && t.fmt >= 4 && !memcmp(gp(T[j].clut), gp(t.clut), clut_len(&t)))) && T[j].w == t.w && T[j].h == t.h && T[j].fmt == t.fmt && T[j].cf == t.cf && T[j].swz == t.swz && T[j].stride == t.stride)) j++;
                if (j == nt) { if (nt == 64) return char_fail("muchas texturas"); T[nt++] = t; }
                r->tex = (int16_t)j;
            }
            int g = 0;
            for (; g < ng; g++) {
                int same = 1;
                for (int c2 = 0; c2 < 256 && same; c2++) if ((by[c2] || G[g].by[c2]) && !BIT(g_chign, c2) && G[g].st[c2] != st[c2]) same = 0;
                if (same) break;
            }
            if (g == ng) { if (ng == 12) return char_fail("muchos estados"); memcpy(G[ng].st, st, sizeof(st)); memcpy(G[ng].by, by, sizeof(by)); memcpy(G[ng++].from, from, sizeof(from)); }
            r->group = (uint16_t)g;
            nr++;
            vaddr += nv * f->stride;
            i = e - 1;
        }
    }
    if (!nr) return char_fail("vacio");
    INL_TO(X.ncall)
    PV_TO(X.npv)
    /* which matrices are the same: seen in this person, and corrected when another one differs */
    if (!m->nid) {
        for (uint32_t i = 0; i < X.nmat; i++) {
            int j = 0;
            while (j < m->nid && memcmp(X.mat[m->rep[j]], X.mat[i], 48)) j++;
            if (j == m->nid) { if (m->nid == 255) return char_fail("muchos huesos"); m->rep[m->nid++] = (uint16_t)i; }
            m->id[i] = (uint8_t)j;
        }
    }
    if (nt) { if (!atlas_plan(m, T, nt)) return g_ch_full ? 0 : char_fail("no caben las texturas"); memcpy(T, m->build->t, (size_t)nt * sizeof(CTex)); }
    uint32_t nv = 0, ni = 0;
    for (int i = 0; i < nr; i++) { nv += R[i].nv; for (uint32_t j = 0; j < R[i].n; j++) ni += (R[i].w[j] & 0xFFFF) + 3; }
    const uint32_t vbytes = (nv * CH_STRIDE + 17 * 32 + 127) & ~127u;
    m->bytes = (vbytes + ni * 2 + 127) & ~127u;
    m->mem = char_linear(m->bytes);
    m->row = calloc((size_t)nr, sizeof(CSum)); m->texs = calloc((size_t)nt * 2 + 1, sizeof(CSum));
    if (!m->mem || !m->row || !m->texs) return char_full();
    for (int i = 0; i < nt; i++) {
        const uint32_t len = tex_len(&T[i]);
        m->texs[m->ntex++] = (CSum){ (uint32_t)gp(T[i].addr), len, tex_sum((uint32_t)gp(T[i].addr), len) };
        if (T[i].fmt >= 4) { const uint32_t cl = (T[i].fmt == 4 ? 16u : 256u) * ((T[i].cf & 3) == 3 ? 4 : 2); m->texs[m->ntex++] = (CSum){ (uint32_t)gp(T[i].clut), cl, tex_sum((uint32_t)gp(T[i].clut), cl) }; }
    }
    uint32_t vo = 0, io = 0;
    const float aw = m->tex ? (float)(m->tex->dim >> 16) : 1, ah = m->tex ? (float)(m->tex->dim & 0xFFFF) : 1;
    m->nb = 0; m->nrow = 0;
    for (int g = 0; g < ng; g++) {
        CBatch *b = NULL;
        uint32_t bv = 0;
        float zmax = -1e30f;
        for (int i = 0; i < nr; i++) if (R[i].group == g && R[i].zc > zmax) zmax = R[i].zc;
        for (int pass = 0; pass < 2; pass++) for (int i = 0; i < nr; i++) {  /* what lies a little behind comes first */
            const CRow *r = &R[i];
            if (r->group != g || (r->zc < zmax) != !pass) continue;
            const VF *f = vformat(r->vt);
            uint8_t sl[8];
            for (;;) {
                if (!b) {
                    if (m->nb == 16) return char_fail("muchos grupos");
                    b = &m->b[m->nb++];
                    memset(b, 0, sizeof(*b));
                    vo = (vo + 31) & ~31u; b->vofs = vo; b->iofs = vbytes + io * 2; b->tex = G[g].st[GE_CMD_TEXTUREMAPENABLE] & 1;
                    if (!set_make(m, &no, &b->set, G[g].st, G[g].by, G[g].from)) return char_fail("ordenes");
                    const uint32_t extra[] = { (uint32_t)GE_CMD_MATERIALUPDATE << 24 | (G[g].st[GE_CMD_MATERIALUPDATE] & 0xFFFFFF) | 1, (uint32_t)GE_CMD_TEXMAPMODE << 24,
                        (uint32_t)GE_CMD_TEXSCALEU << 24 | 0x3F8000, (uint32_t)GE_CMD_TEXSCALEV << 24 | 0x3F8000, (uint32_t)GE_CMD_TEXOFFSETU << 24, (uint32_t)GE_CMD_TEXOFFSETV << 24,
                        (uint32_t)GE_CMD_TEXSIZE0 << 24 | 0x808 };
                    for (int e = 0; e < 7; e++) { m->ops[no++] = extra[e]; b->set.nops++; }
                    bv = 0;
                }
                const uint8_t nb0 = b->nbones;
                int ok = bv + r->nv < 0xFFF0 && b->n + r->nv + r->n * 3u < 0xFFF0;
                for (int j = 0; j < f->nw && ok; j++) {
                    const uint8_t id = m->id[r->m[j]];
                    int s = 0;
                    while (s < b->nbones && b->bone[s] != id) s++;
                    if (s == b->nbones) { if (s == 24) { ok = 0; break; } b->bone[b->nbones++] = id; }
                    sl[j] = (uint8_t)s;
                }
                if (ok) break;
                b->nbones = nb0;
                if (!b->n) return char_fail("fila demasiado grande");
                b = NULL;
            }
            const uint8_t *p = gp(r->vaddr);
            m->row[m->nrow++] = (CSum){ (uint32_t)p & ~3u, (((uint32_t)p & 3) + r->nv * f->stride + 3) & ~3u, whole_sum((const uint32_t *)((uint32_t)p & ~3u), (((uint32_t)p & 3) + r->nv * f->stride + 3) & ~3u) };
            const CTex *t = r->tex >= 0 ? &T[r->tex] : NULL;
            float du = 0, dv = 0, u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
#define UV(p, u, v) do { const uint8_t *q_ = (p) + f->otc; u = v = 0; \
                if (f->tc == 2) { u = ((const uint16_t *)q_)[0] * (1.0f / 32768); v = ((const uint16_t *)q_)[1] * (1.0f / 32768); } \
                else if (f->tc == 1) { u = q_[0] * (1.0f / 128); v = q_[1] * (1.0f / 128); } \
                else if (f->tc == 3) { u = ((const float *)q_)[0]; v = ((const float *)q_)[1]; } \
                u = u * r->su + r->ou; v = v * r->sv + r->ov; } while (0)
            if (t && r->wrap != 3) {
                for (uint32_t j = 0; j < r->nv; j++) { float u, v; UV(p + j * f->stride, u, v); if (u < u0) u0 = u; if (u > u1) u1 = u; if (v < v0) v0 = v; if (v > v1) v1 = v; }
                if (!(r->wrap & 1)) { du = floorf(u0 + 0.01f); if (u1 - du > 1.02f) return char_fail("textura repetida"); }
                if (!(r->wrap & 2)) { dv = floorf(v0 + 0.01f); if (v1 - dv > 1.02f) return char_fail("textura repetida"); }
            }
            uint8_t *o = m->mem + vo;
            for (uint32_t j = 0; j < r->nv; j++, p += f->stride, o += CH_STRIDE) {
                float w[8], sum = 0, best = 0;
                const uint8_t *q = p + f->owt;
                int ord[8];
                for (int k = 0; k < f->nw; k++) { const uint32_t wt = r->vt >> 9 & 3; w[k] = wt == 1 ? q[k] * (1.0f / 128) : wt == 2 ? ((const uint16_t *)q)[k] * (1.0f / 32768) : ((const float *)q)[k]; sum += w[k]; ord[k] = k; }
                for (int a = 0; a < f->nw && a < 4; a++) for (int c = a + 1; c < f->nw; c++) if (w[ord[c]] > w[ord[a]]) { const int x = ord[a]; ord[a] = ord[c]; ord[c] = x; }
                for (int k = 0; k < f->nw && k < 4; k++) best += w[ord[k]];
                const float scale = best > 1e-6f ? sum / best : 1;
                for (int k = 0; k < 4; k++) {
                    ((int16_t *)o)[k] = k < f->nw ? (int16_t)(w[ord[k]] * scale * 4096 + 0.5f) : 0;
                    o[8 + k] = k < f->nw ? (uint8_t)(sl[ord[k]] * 3) : 0;
                }
                float *x = (float *)(o + 12);
                const uint8_t *z = p + f->opos;
                for (int k = 0; k < 3; k++) x[k] = f->pos == 3 ? ((const float *)z)[k] : f->pos == 2 ? ((const int16_t *)z)[k] * (1.0f / 32768) : ((const int8_t *)z)[k] * (1.0f / 128);
                float u = 0, v = 0;
                if (t) {
                    UV(p, u, v);
                    u -= du; v -= dv;
                    const float hu = 0.5f / (float)t->w, hv = 0.5f / (float)t->h;
                    u = u < hu ? hu : u > 1 - hu ? 1 - hu : u; v = v < hv ? hv : v > 1 - hv ? 1 - hv : v;
                    if (!(u == u)) u = 0;
                    if (!(v == v)) v = 0;
                    u = ((float)t->x + u * (float)t->w) / aw; v = ((float)t->y + v * (float)t->h) / ah;
                }
                ((int16_t *)(o + 24))[0] = (int16_t)(u * 32767); ((int16_t *)(o + 24))[1] = (int16_t)(v * 32767);
                uint32_t c = r->mat;
                if (r->usecol && f->col == 7) c = *(const uint32_t *)(p + f->ocol);
                else if (r->usecol) c = to8888(*(const uint16_t *)(p + f->ocol), f->col - 4);
                memcpy(o + 28, &c, 4);
                if (f->nrm) {
                    const uint8_t *z = p + f->onrm;
                    for (int k = 0; k < 3; k++) { const float e = f->nrm == 1 ? (float)((const int8_t *)z)[k] : f->nrm == 2 ? (float)((const int16_t *)z)[k] / 256 : ((const float *)z)[k] * 127; o[32 + k] = (uint8_t)(int8_t)(e > 127 ? 127 : e < -127 ? -127 : e); }
                    o[35] = 0;
                } else memset(o + 32, 0, 4);
            }
#undef UV
            uint16_t *x = (uint16_t *)(m->mem + b->iofs) + b->n, *x0 = x;
            uint32_t first = bv;
            for (uint32_t j = 0; j < r->n; j++) {
                const uint32_t cnt = r->w[j] & 0xFFFF;
                if (cnt >= 3) {
                    if (x != (uint16_t *)(m->mem + b->iofs)) { const uint16_t l = x[-1]; const int odd = (x - (uint16_t *)(m->mem + b->iofs)) & 1; *x++ = l; *x++ = (uint16_t)first; if (odd) *x++ = (uint16_t)first; }
                    for (uint32_t k = 0; k < cnt; k++) *x++ = (uint16_t)(first + k);
                }
                first += cnt;
            }
            b->n += (uint32_t)(x - x0); io += (uint32_t)(x - x0);
            bv += r->nv; vo += (uint32_t)r->nv * CH_STRIDE;
        }
    }
    if (!set_make(m, &no, &m->fin, st, by, from)) return char_fail("ordenes");
    m->nlist = (uint16_t)nl; m->rows_all = (uint16_t)nr;
    GSPGPU_FlushDataCache(m->mem, m->bytes);
    m->pa = osConvertVirtToPhys(m->mem);
    uint32_t *less = realloc(m->ops, no * 4);
    if (less) m->ops = less;
    return 1;
}
static int char_make(Model *m) {
    CRow *R = malloc(400 * sizeof(CRow)); CGroup *G = malloc(12 * sizeof(CGroup)); CTex *T = malloc(64 * sizeof(CTex));
    const uint64_t t0 = svcGetSystemTick();
    g_chvf.bools = g_bool[B_PAL] | g_bool[B_W3];  /* (known since the shader was loaded) */
    model_drop(m);
    g_ch_full = 0;
    m->nrow = m->ntex = 0; m->uses = 0;
    const int ok = R && G && T && char_make_(m, R, G, T);
    free(R); free(G); free(T);
    if (!ok) { model_drop(m); g_ch_failed += !g_ch_full; return 0; }
    g_ch_made++;
    static int told;
    if (told < 60) { told++; printf("[personajes] %08lX: %u filas, %u huesos de %u, %u dibujos, %u directas, texturas %lu x %lu, %lu KB, %.1f ms\n", (unsigned long)m->hash, m->rows_all, m->nid, m->nmat, m->nb, m->ninl,
        m->tex ? (unsigned long)(m->tex->dim >> 16) : 0, m->tex ? (unsigned long)(m->tex->dim & 0xFFFF) : 0, (unsigned long)m->bytes / 1024, (double)(svcGetSystemTick() - t0) / 268112); }
    return 1;
}
/* Whether the model is still what it was made from: its lists, vertices and textures in turns. */
static int char_why(const char *what, uint32_t i) { static int told; if (told < 40) { told++; printf("[personajes] ha cambiado: %s %lu\n", what, (unsigned long)i); } return 0; }
static int char_same(const Model *m) {
    for (uint32_t i = g_frame_no & 3; i < m->nlist; i += 4) if (whole_sum((const uint32_t *)m->list[i].addr, m->list[i].bytes) != m->list[i].sum) return char_why("lista", i);
    for (uint32_t i = g_frame_no & 15; i < m->nrow; i += 16) if (whole_sum((const uint32_t *)m->row[i].addr, m->row[i].bytes) != m->row[i].sum) return char_why("vertices", i);
    if (m->ntex) { const CSum *t = &m->texs[g_frame_no % m->ntex]; if (tex_sum(t->addr, t->bytes) != t->sum) return char_why("textura", g_frame_no % m->ntex); }
    return 1;
}
static void set_apply(const Model *m, const CSet *s) {
    const uint32_t *o = m->ops + s->at;
    const uint32_t *before = NULL;
    for (uint32_t k = 0; k < s->nst; k++) {
        const uint32_t *q = X.call[*o++].q;
        if (q == before) continue;
        before = q;
        const Leaf *l = leaf_get(q);
        if (!l || l->nrow) continue;
        const uint32_t *w = g_lops + l->ops;
        for (uint32_t i = 0; i < l->nops; i++) cmd_set(w[i]);
    }
    for (uint32_t k = 0; k < s->npi; k++) cmd_set(X.pv[*o++]);
    for (uint32_t k = 0; k < s->nops; k++) cmd_set(*o++);
}
/* Matrices taken for the same bone that are not (two bones that only happened to lie alike before): 0 when some were */
static int char_bones(Model *m) {
    uint8_t was[256];
    const int first = m->nid;
    for (uint32_t i = 0; i < X.nmat; i++) {
        const uint32_t *a = X.mat[i];
        const uint8_t old = m->id[i];
        if (m->rep[old] == i || !memcmp(a, X.mat[m->rep[old]], 48)) continue;
        int j = first;
        while (j < m->nid && !(was[j] == old && !memcmp(a, X.mat[m->rep[j]], 48))) j++;
        if (j == m->nid) {
            if (m->nid == 255) { m->state = 2; m->retry = g_frame_no + 900; return 0; }
            was[j] = old; m->rep[m->nid++] = (uint16_t)i;
        }
        m->id[i] = (uint8_t)j;
    }
    if (m->nid != first && m->state == 1) char_why("huesos", m->nid);
    return m->nid == first;
}
/* a piece in the list itself, as run() would do it */
static __attribute__((optimize("O3"))) void char_piece(const Model *m, uint32_t i) {
    const uint32_t *p = X.inl[i].from;
    set_apply(m, &m->inl[i]);
    ge.cmd[GE_CMD_BASE] = X.inl[i].base; ge.bone_n = X.inl[i].bone;
    while (p != X.inl[i].end) {
        const uint32_t op = *p++, c = op >> 24, d = op & 0xFFFFFF;
        if (c == GE_CMD_BONEMATRIXDATA) { g_bone_src[ge.bone_n / 12] = p - 1; g_bone_dirty |= 1u << (ge.bone_n / 12); ge.bone_n += 12; p += 11; continue; }
        switch (g_kind[c]) {
        case K_STATE: if (g_npend) pend_flush(); cmd_set(op); break;
        case K_JUMP: p = (const uint32_t *)gp(rel_b(ge.cmd[GE_CMD_BASE], d & 0xFFFFFC)); break;
        case K_CALL: { Leaf *l = leaf_get((const uint32_t *)gp(rel_b(ge.cmd[GE_CMD_BASE], d & 0xFFFFFC))); if (l) pend_add(l); break; }
        case K_VADDR: ge.vaddr = rel_b(ge.cmd[GE_CMD_BASE], d); break;
        case K_CLUT: pend_flush(); g_clut_addr = resolve(((ge.cmd[GE_CMD_CLUTADDRUPPER] & 0x0F0000) << 8) | (ge.cmd[GE_CMD_CLUTADDR] & 0xFFFFF0)); g_dirty |= D_TEX; break;
        case K_MTXN: if (c == GE_CMD_BONEMATRIXNUMBER) ge.bone_n = d & 0x7F; else p += 12; break;  /* (the world is the same for all) */
        case K_PRIM: { pend_flush(); const uint32_t *q = d & 0xFFFF ? prim_run(p - 1) : p; if (q) p = q; else prim(op); break; }
        default: break;
        }
    }
    pend_flush();
}
static __attribute__((hot, optimize("O3"))) int char_call(const uint32_t *q) {
    if (g_no_chars || !g_lops) return 0;
    if (!char_scan(q)) return 0;
    Model *m = NULL;
    int slot = -1;
    for (int i = 0; i < NMODEL && !m; i++) {
        if (g_model[i] && g_model[i]->hash == X.hash && g_model[i]->nmat == X.nmat && g_model[i]->ncall == X.ncall && g_model[i]->npv == X.npv && (g_model[i]->state != 1 || g_model[i]->ninl == X.ninl)) m = g_model[i];
        else if (slot < 0 && !g_model[i]) slot = i;
    }
    if (!m) {
        if (slot < 0) {  /* the one not seen for the longest time goes */
            for (int i = 0; i < NMODEL; i++) if (g_model[i]->seen + 60 < g_frame_no && (slot < 0 || g_model[i]->seen < g_model[slot]->seen)) slot = i;
            if (slot < 0) return 0;
            model_drop(g_model[slot]); tmpl_free(g_model[slot]);
        } else if (!(g_model[slot] = malloc(sizeof(Model)))) return 0;
        m = g_model[slot];
        memset(m, 0, sizeof(*m));
        m->hash = X.hash; m->nmat = (uint16_t)X.nmat; m->ncall = (uint16_t)X.ncall; m->npv = (uint16_t)X.npv;
        m->seen = g_frame_no;
        return 0;  /* made when it is seen again */
    }
    if (m->state == 2) { if (g_frame_no < m->retry) { m->seen = g_frame_no; return 0; } m->state = 0; m->fails = 0; }
    if (m->nid && (m->state != 1 || m->uses < 200 || !((m->uses + g_frame_no) & 7)) && !char_bones(m) && m->state & 1) m->state = 0;
    if (m->state == 2) return 0;
    pend_flush();
    static uint64_t spent;
    static uint32_t spent_at;
    if (m->state == 3) {
        if (spent_at != g_frame_no) { spent_at = g_frame_no; spent = 0; }
        const uint64_t t0 = svcGetSystemTick();
        if (spent > 268112 * 5) return 0;
        const int k = m->build ? atlas_step(m, t0 + 268112 * 5 - spent) : -1;
        spent += svcGetSystemTick() - t0;
        m->seen = g_frame_no;
        if (k < 0) { model_drop(m); m->state = 2; m->retry = g_frame_no + 60; return 0; }
        if (!k) return 0;
        m->state = 1; m->checked = g_frame_no;
    }
    if (m->state == 1 && m->tex && (m->tex->addr != m->texid || !m->tex->used)) { char_why("lamina echada", 0); m->tex = NULL; m->state = 0; }
    if (m->state == 0) {
        if (X.nfast) { X.slow_until = g_frame_no + 3; return 0; }  /* (it takes all there is to know) */
        static uint32_t last;
        if (last == g_frame_no || m->seen == g_frame_no) return 0;  /* one in a frame */
        last = g_frame_no;
        m->seen = g_frame_no;
        if (!char_make(m)) { m->state = 2; m->retry = g_frame_no + (g_ch_full ? 20 : 900); return 0; }
        m->state = m->build ? 3 : 1; m->checked = g_frame_no;
        if (m->state == 3) return 0;
    }
    if (m->checked != g_frame_no) {
        m->checked = g_frame_no;
        if (!char_same(m)) { m->nid = 0; if (++m->fails > 4) { m->state = 2; m->retry = g_frame_no + 900; char_fail("cambia"); } else m->state = 0; return 0; }
        if (!(g_frame_no & 1023)) m->fails = 0;
    }
    m->uses++; m->seen = g_frame_no;
    if (m->nknown + 2u * m->ninl + 2 < X.npc && !(m->uses & 1)) tmpl_learn(m);
    if (m->tex) { m->tex->seen = g_frame_no; if (m->tex->steady < 255) m->tex->steady++; }
    float *w = ge.world;
    for (int i = 0; i < 12; i++) ((uint32_t *)w)[i] = X.world[i] << 8;
    ge.world_n = 12;
    g_dirty |= D_WORLD;
    g_who = 3;
    static const uint8_t mine[7] = { GE_CMD_MATERIALUPDATE, GE_CMD_TEXMAPMODE, GE_CMD_TEXSCALEU, GE_CMD_TEXSCALEV, GE_CMD_TEXOFFSETU, GE_CMD_TEXOFFSETV, GE_CMD_TEXSIZE0 };
    uint32_t keep[7];
    for (int i = 0; i < 7; i++) keep[i] = ge.cmd[mine[i]];
    for (int i = 0; i < m->nb; i++) {
        const CBatch *b = &m->b[i];
        set_apply(m, &b->set);
        if (b->tex) g_dirty &= ~(uint32_t)D_TEX;
        const int ready = state_ready(&g_chvf);
        if (ready) {
            for (uint32_t k = 0; k < b->nbones; k++) bone_up(k, X.mat[m->rep[b->bone[k]]]);
            if (b->tex) tex_bind(m->tex->dim, 6u | (m->tex->type == GPU_ETC1 ? 1u << 5 : 0), (uint32_t)m->tex->mips << 16 | (0x1FFF & -352), m->tex->pa, m->tex->type);
            draw(m->pa + b->vofs, m->pa + b->iofs, b->n, 1);
            g_ch_draws++;
        }
        g_dirty |= D_TEX;
    }
    g_ch_n++; g_ch_rows += m->rows_all;
    if (m->ninl) for (int i = 0; i < 8; i++) if (g_bone_src[i]) g_bone_dirty |= 1u << i;
    for (uint32_t i = 0; i < m->ninl; i++) char_piece(m, i);
    /* what the lists would have left behind */
    for (int i = 0; i < 7; i++) cmd_set((uint32_t)mine[i] << 24 | (keep[i] & 0xFFFFFF));
    set_apply(m, &m->fin);
    ge.cmd[GE_CMD_BASE] = X.base;
    if (m->has_clut) g_clut_addr = resolve(((ge.cmd[GE_CMD_CLUTADDRUPPER] & 0x0F0000) << 8) | (ge.cmd[GE_CMD_CLUTADDR] & 0xFFFFF0));
    g_dirty |= D_TEX;
    uint32_t got = 0;
    for (uint32_t i = X.nmat; i-- > 0 && got != 0xFF;) if (!(got >> X.slot[i] & 1)) { got |= 1u << X.slot[i]; g_bone_src[X.slot[i]] = X.mat[i]; }
    for (int i = 0; i < 8; i++) if (g_bone_src[i]) g_bone_dirty |= 1u << i;
    ge.bone_n = X.bone_n;
    return 1;
}
/* a frame that is not drawn leaves time for the pictures that are being made */
static void chars_idle(void) {
    const uint64_t until = svcGetSystemTick() + 268112 * 24;
    for (int i = 0; i < NMODEL; i++) {
        Model *m = g_model[i];
        if (!m || m->state != 3 || !m->build || m->seen + 30 < g_frame_no) continue;
        const int k = atlas_step(m, until);
        if (k < 0) { model_drop(m); m->state = 2; m->retry = g_frame_no + 60; }
        else if (k) m->state = 1;
        if (svcGetSystemTick() > until) return;
    }
}
