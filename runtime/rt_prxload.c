/* Dynamic PSP PRX loader for Peace Walker (kjfs.prx, sound3.prx, zlibdec.prx, USRDIR/prx/*.prx).
 * Loads unencrypted ELF32 MIPS PRX modules into guest RAM, applies SHT_PSPREL relocations
 * (matching recomp/pspelf.py and PPSSPP's ElfReader::LoadRelocations), registers exports,
 * and patches import stubs to SYSCALL indices dispatched through HLE or loaded PRX exports. */
#include "rt_prxload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_interp.h"
#include "rt_kernel.h"
#include "rt_prx_nids.h"

#define MAX_PRX_MODS    64
#define MAX_PRX_EXPORTS 1024
#define MAX_PRX_SYSCALLS 2048

#define SHT_PSPREL 0x700000A0u
enum { R_MIPS_NONE = 0, R_MIPS_16 = 1, R_MIPS_32 = 2, R_MIPS_26 = 4, R_MIPS_HI16 = 5, R_MIPS_LO16 = 6, R_MIPS_GPREL16 = 7 };

typedef struct {
    int used;
    int is_hle;
    int uid;
    char name[36];
    char label[128];
    uint32_t base, size, gp;
    uint32_t start_entry, stop_entry;
    int host_alloc;
    void *host_raw;
} PrxMod;

typedef struct {
    int used;
    int mod_uid;
    char lib[36];
    uint32_t nid;
    uint32_t addr;
    uint32_t gp;
} PrxExport;

typedef struct {
    char lib[36];
    char name[64];
    uint32_t nid;
    void *hle_slot;
} PrxSyscall;

static PrxMod g_mods[MAX_PRX_MODS];
static PrxExport g_exports[MAX_PRX_EXPORTS];
static PrxSyscall g_syscalls[MAX_PRX_SYSCALLS];
static uint32_t g_nsyscalls = 1;  /* 0 reserved */
static uint32_t g_prx_gen = 1;
static uint64_t g_export_calls;
static char g_active_prx[128] = "-";

#ifdef RT_NATIVE_W00S01A
extern const uint32_t rt_prx_w00s01a_base, rt_prx_w00s01a_text_off, rt_prx_w00s01a_text_size;
extern const uint32_t rt_prx_w00s01a_crc, rt_prx_w00s01a_check_off, rt_prx_w00s01a_check_word;
extern const RtFuncEntry rt_prx_w00s01a_funcs[];
extern const size_t rt_prx_w00s01a_count;
#ifdef RT_NATIVE_SOUND3
extern const uint32_t rt_prx_sound3_base, rt_prx_sound3_text_off, rt_prx_sound3_text_size;
extern const uint32_t rt_prx_sound3_crc;
extern const RtFuncEntry rt_prx_sound3_funcs[];
extern const size_t rt_prx_sound3_count;
#endif
#ifdef RT_NATIVE_KJFS
extern const uint32_t rt_prx_kjfs_base, rt_prx_kjfs_text_off, rt_prx_kjfs_text_size;
extern const uint32_t rt_prx_kjfs_crc;
extern const RtFuncEntry rt_prx_kjfs_funcs[];
extern const size_t rt_prx_kjfs_count;
#endif
extern void rt_fast_add_native_prx(const RtFuncEntry *tbl, size_t n, uint32_t lo, uint32_t hi);
extern void rt_fast_remove_native_prx(uint32_t base);
static int g_w00s01a_pending;

static void try_activate_immediate_native(const char *name, uint32_t base, uint32_t text_off, uint32_t text_size,
                                          uint32_t expect_crc, const RtFuncEntry *funcs, size_t count) {
#ifdef __3DS__
    { extern int rt_cfg_native_prx; if (!rt_cfg_native_prx) return; }
#endif
    uint32_t crc = rt_crc32(rt_ptr(base + text_off), text_size);
    if (crc == expect_crc) {
        rt_fast_add_native_prx(funcs, count, base + text_off, base + text_off + text_size);
        rt_log("[prx] NATIVO activado para %s (%zu funcs, crc %08X OK)\n", name, count, crc);
#ifdef __3DS__
        { extern void rt_log_flush_now(void); rt_log_flush_now(); }
#endif
    } else {
        rt_log("[prx] %s crc %08X != %08X -> sigue en interprete\n", name, crc, expect_crc);
    }
}

void rt_prx_maybe_activate_native(uint32_t addr) {
    if (!g_w00s01a_pending) return;
    if (addr < rt_prx_w00s01a_base || addr >= rt_prx_w00s01a_base + rt_prx_w00s01a_text_off + rt_prx_w00s01a_text_size) return;
#ifdef __3DS__
    { extern int rt_cfg_native_prx; if (!rt_cfg_native_prx) { g_w00s01a_pending = 0; return; } }
#endif
    if (rt_r32(rt_prx_w00s01a_base + rt_prx_w00s01a_check_off) != rt_prx_w00s01a_check_word) return;
    uint32_t crc = rt_crc32(rt_ptr(rt_prx_w00s01a_base + rt_prx_w00s01a_text_off), rt_prx_w00s01a_text_size);
    g_w00s01a_pending = 0;
    if (crc == rt_prx_w00s01a_crc) {
        rt_fast_add_native_prx(rt_prx_w00s01a_funcs, rt_prx_w00s01a_count,
                               rt_prx_w00s01a_base + rt_prx_w00s01a_text_off,
                               rt_prx_w00s01a_base + rt_prx_w00s01a_text_off + rt_prx_w00s01a_text_size);
        rt_log("[prx] NATIVO activado para w00s01a.prx (%zu funcs, crc %08X OK)\n", rt_prx_w00s01a_count, crc);
#ifdef __3DS__
        { extern void rt_log_flush_now(void); rt_log_flush_now(); }
#endif
    } else {
        rt_log("[prx] w00s01a.prx crc %08X != %08X -> sigue en interprete\n", crc, rt_prx_w00s01a_crc);
    }
}
#endif

const char *rt_prx_active_label(void) { return g_active_prx; }

uint32_t rt_prx_generation(void) { return g_prx_gen; }

static uint16_t rd16(const uint8_t *p, size_t off) { uint16_t v; memcpy(&v, p + off, 2); return v; }
static uint32_t rd32(const uint8_t *p, size_t off) { uint32_t v; memcpy(&v, p + off, 4); return v; }

static const char *lookup_nid_name(uint32_t nid) {
    size_t lo = 0, hi = RT_PRX_NIDS_COUNT;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        uint32_t k = rt_prx_nids[mid].nid;
        if (k == nid) return rt_prx_nids[mid].name;
        if (k < nid) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

static uint32_t alloc_syscall(const char *lib, uint32_t nid) {
    for (uint32_t i = 1; i < g_nsyscalls; i++)
        if (g_syscalls[i].nid == nid && !strcmp(g_syscalls[i].lib, lib)) return i;
    if (g_nsyscalls >= MAX_PRX_SYSCALLS) rt_abort(RT_ABORT_HLE, nid, g_nsyscalls, "too many PRX import syscalls");
    uint32_t idx = g_nsyscalls++;
    PrxSyscall *sc = &g_syscalls[idx];
    memset(sc, 0, sizeof(*sc));
    strncpy(sc->lib, lib, sizeof(sc->lib) - 1);
    sc->nid = nid;
    const char *known = lookup_nid_name(nid);
    if (known) strncpy(sc->name, known, sizeof(sc->name) - 1);
    else snprintf(sc->name, sizeof(sc->name), "%s_%08X", lib, nid);
    return idx;
}

static void register_export(int mod_uid, const char *lib, uint32_t nid, uint32_t addr, uint32_t gp) {
    g_prx_gen++;
    for (int i = 0; i < MAX_PRX_EXPORTS; i++) {
        if (g_exports[i].used && g_exports[i].nid == nid && !strcmp(g_exports[i].lib, lib)) {
            g_exports[i].mod_uid = mod_uid;
            g_exports[i].addr = addr;
            g_exports[i].gp = gp;
            return;
        }
    }
    for (int i = 0; i < MAX_PRX_EXPORTS; i++) {
        if (!g_exports[i].used) {
            g_exports[i].used = 1;
            g_exports[i].mod_uid = mod_uid;
            strncpy(g_exports[i].lib, lib, sizeof(g_exports[i].lib) - 1);
            g_exports[i].nid = nid;
            g_exports[i].addr = addr;
            g_exports[i].gp = gp;
            return;
        }
    }
    rt_abort(RT_ABORT_HLE, nid, 0, "too many PRX exports");
}

static void unregister_mod_exports(int mod_uid) {
    g_prx_gen++;
    for (int i = 0; i < MAX_PRX_EXPORTS; i++)
        if (g_exports[i].used && g_exports[i].mod_uid == mod_uid) g_exports[i].used = 0;
}

uint32_t rt_prx_find_export(const char *lib, uint32_t nid, uint32_t *out_gp) {
    for (int i = 0; i < MAX_PRX_EXPORTS; i++) {
        if (g_exports[i].used && g_exports[i].nid == nid && (!lib || !strcmp(g_exports[i].lib, lib))) {
            g_export_calls++;
            if (out_gp) *out_gp = g_exports[i].gp;
            return g_exports[i].addr;
        }
    }
    return 0;
}

int rt_prx_contains(uint32_t addr) {
    uint32_t m = addr & RT_ADDR_MASK;
    for (int i = 0; i < MAX_PRX_MODS; i++) {
        if (g_mods[i].used && !g_mods[i].is_hle && m >= g_mods[i].base && m < g_mods[i].base + g_mods[i].size)
            return 1;
    }
    return 0;
}

int rt_prx_modid_by_addr(uint32_t addr) {
    uint32_t m = addr & RT_ADDR_MASK;
    for (int i = 0; i < MAX_PRX_MODS; i++) {
        if (g_mods[i].used && !g_mods[i].is_hle && m >= g_mods[i].base && m < g_mods[i].base + g_mods[i].size)
            return g_mods[i].uid;
    }
    return 1;
}

static PrxMod *alloc_mod_slot(void) {
    for (int i = 0; i < MAX_PRX_MODS; i++)
        if (!g_mods[i].used) { memset(&g_mods[i], 0, sizeof(PrxMod)); g_mods[i].used = 1; return &g_mods[i]; }
    return NULL;
}

static void prx_trace_flush(const char *step, const char *label) {
#ifdef __3DS__
    extern void rt_watch_mark(const char *phase);
    extern void rt_log_flush_now(void);
    rt_watch_mark(step);
    rt_log("[trace] %s: %s (libre %u KB, max %u KB)\n", step, label ? label : "-",
           (unsigned)(k_total_free() / 1024), (unsigned)(k_max_free() / 1024));
    rt_log_flush_now();
#else
    (void)step; (void)label;
#endif
}

int rt_prx_load_buf(const char *label, const uint8_t *data, size_t size, int high_mem) {
    PrxMod *m = alloc_mod_slot();
    if (!m) return (int)SCE_ERR_NO_MEMORY;
    strncpy(m->label, label ? label : "", sizeof(m->label) - 1);
    snprintf(g_active_prx, sizeof(g_active_prx), "%s", label ? label : "?");
    prx_trace_flush("prx_load_enter", m->label);

    /* Non-ELF (e.g. ~SCE Sony SDK modules like libfont.prx, psmf.prx): emulate via HLE */
    if (!data || size < 52 || memcmp(data, "\x7f" "ELF", 4) != 0 || data[4] != 1 || data[5] != 1) {
        m->is_hle = 1;
        m->uid = k_obj_new(OBJ_MODULE, m);
        rt_log("[prx] '%s': non-ELF/system module -> HLE stub (uid %d)\n", m->label, m->uid);
        return m->uid;
    }

    uint16_t e_machine = rd16(data, 0x12);
    if (e_machine != 8) { m->used = 0; return (int)0x80020148u; }
    uint32_t e_entry = rd32(data, 0x18);
    uint32_t e_phoff = rd32(data, 0x1C);
    uint32_t e_shoff = rd32(data, 0x20);
    uint16_t e_phentsize = rd16(data, 0x2A);
    uint16_t e_phnum = rd16(data, 0x2C);
    uint16_t e_shentsize = rd16(data, 0x2E);
    uint16_t e_shnum = rd16(data, 0x30);
    uint16_t e_shstrndx = rd16(data, 0x32);

    if (e_phnum == 0 || e_phnum > 16 || e_phoff + (size_t)e_phnum * e_phentsize > size) {
        m->used = 0;
        return (int)0x80020148u;
    }

    uint32_t seg_vaddr[16] = {0};
    uint32_t total_size = 0;
    for (uint16_t i = 0; i < e_phnum; i++) {
        size_t o = e_phoff + (size_t)i * e_phentsize;
        uint32_t p_type = rd32(data, o), p_vaddr = rd32(data, o + 8), p_memsz = rd32(data, o + 20);
        if (p_type == 1 && p_vaddr + p_memsz > total_size) total_size = p_vaddr + p_memsz;
    }
    if (!total_size) { m->used = 0; return (int)0x80020148u; }

    extern void k_dump_blocks(void);
    if (getenv("RT_DUMP_MEM")) { rt_log("[mem] before load %s (%u)\n", m->label, total_size); k_dump_blocks(); }
    uint32_t base = k_alloc(total_size, high_mem, 0x100);
    if (!base) base = k_alloc(total_size, !high_mem, 0x100);
#if defined(__3DS__) && defined(RT_IDENTITY_MEM) && defined(RT_PRX_LOADER)
    {
        extern int rt_cfg_prx_heap;
        if (!base && rt_cfg_prx_heap) {
            prx_trace_flush("prx_heap_try", m->label);
            void *raw = malloc((size_t)total_size + 0x100u);
            if (raw) {
                const uint32_t eb = ((uint32_t)(uintptr_t)raw + 0xFFu) & ~0xFFu;
                if (rt_ext_add(eb, eb + total_size)) {
                    base = eb; m->host_alloc = 1; m->host_raw = raw;
                    rt_log("[prx] '%s': sin hueco en RAM PSP; en heap de consola (%u bytes, %08X)\n", m->label, total_size, base);
                    { extern void rt_log_flush_now(void); rt_log_flush_now(); }
                } else {
                    rt_log("[prx] '%s': rt_ext_add fallo\n", m->label);
                    { extern void rt_log_flush_now(void); rt_log_flush_now(); }
                    free(raw);
                }
            } else {
                rt_log("[prx] '%s': malloc(%u) en heap consola fallo\n", m->label, total_size + 0x100u);
                { extern void rt_log_flush_now(void); rt_log_flush_now(); }
            }
        }
    }
#endif
    if (!base) {
        static int fails;
        if (fails++ < 2) {
            rt_log("[prx] '%s': out of guest RAM for %u bytes (max free %u, total free %u)\n", m->label, total_size, k_max_free(), k_total_free());
            k_dump_blocks();
            snprintf(g_active_prx, sizeof(g_active_prx), "%s (fallo)", m->label);
#ifdef __3DS__
            { extern void rt_log_flush_now(void); rt_log_flush_now(); }
#endif
        }
        m->used = 0;
        return (int)SCE_ERR_NO_MEMORY;
    }
    memset(rt_ptr(base), 0, total_size);

    for (uint16_t i = 0; i < e_phnum; i++) {
        size_t o = e_phoff + (size_t)i * e_phentsize;
        uint32_t p_type = rd32(data, o), p_off = rd32(data, o + 4), p_vaddr = rd32(data, o + 8), p_filesz = rd32(data, o + 16);
        seg_vaddr[i] = base + p_vaddr;
        if (p_type == 1 && p_filesz && p_off + p_filesz <= size)
            memcpy(rt_ptr(base + p_vaddr), data + p_off, p_filesz);
    }

    /* Apply SHT_PSPREL relocation sections (exact 2-pass algorithm from recomp/pspelf.py) */
    uint32_t shstr_off = (e_shnum && e_shstrndx < e_shnum) ? rd32(data, e_shoff + (size_t)e_shstrndx * e_shentsize + 16) : 0;
    uint32_t modinfo_vaddr = 0;
    int has_modinfo = 0;
    uint32_t reloc_count = 0;

    for (uint16_t s = 0; s < e_shnum; s++) {
        size_t so = e_shoff + (size_t)s * e_shentsize;
        if (so + 40 > size) break;
        uint32_t sh_name = rd32(data, so);
        uint32_t sh_type = rd32(data, so + 4);
        uint32_t sh_addr = rd32(data, so + 12);
        uint32_t sh_off = rd32(data, so + 16);
        uint32_t sh_size = rd32(data, so + 20);
        if (shstr_off && shstr_off + sh_name < size &&
            !strcmp((const char *)(data + shstr_off + sh_name), ".rodata.sceModuleInfo")) {
            modinfo_vaddr = base + sh_addr;
            has_modinfo = 1;
        }
        if (sh_type != SHT_PSPREL || !sh_size || sh_off + sh_size > size) continue;

        uint32_t n = sh_size / 8;
        uint32_t *targets = (uint32_t *)malloc(n * sizeof(uint32_t));
        uint32_t *ops = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!targets || !ops) {
            free(targets); free(ops);
#if defined(__3DS__) && defined(RT_IDENTITY_MEM) && defined(RT_PRX_LOADER)
            if (m->host_alloc) { rt_ext_remove(base); free(m->host_raw); m->host_raw = NULL; m->host_alloc = 0; } else
#endif
            k_free(base);
            m->used = 0; return (int)SCE_ERR_NO_MEMORY;
        }

        for (uint32_t r = 0; r < n; r++) {
            uint32_t off = rd32(data, sh_off + r * 8);
            uint32_t info = rd32(data, sh_off + r * 8 + 4);
            uint32_t rw = (info >> 8) & 0xFFu;
            uint32_t typ = info & 0xFu;
            uint32_t addr = rw < e_phnum ? off + seg_vaddr[rw] : 0;
            if (rw >= e_phnum || ((addr & 3u) && typ != R_MIPS_32) || addr < base || addr + 4 > base + total_size) {
                targets[r] = 0; ops[r] = 0;
            } else {
                targets[r] = addr; ops[r] = rt_r32(addr);
            }
        }
        for (uint32_t r = 0; r < n; r++) {
            uint32_t addr = targets[r];
            if (!addr) continue;
            uint32_t info = rd32(data, sh_off + r * 8 + 4);
            uint32_t typ = info & 0xFu;
            uint32_t rel = (info >> 16) & 0xFFu;
            uint32_t to = rel < e_phnum ? seg_vaddr[rel] : 0;
            uint32_t op = ops[r];
            if (typ == R_MIPS_32) {
                op += to;
            } else if (typ == R_MIPS_26) {
                op = (op & 0xFC000000u) | (((op & 0x03FFFFFFu) + (to >> 2)) & 0x03FFFFFFu);
            } else if (typ == R_MIPS_HI16) {
                uint32_t cur = (op & 0xFFFFu) << 16, hi = 0;
                for (uint32_t t = r + 1; t < n; t++) {
                    uint32_t t_type = rd32(data, sh_off + t * 8 + 4) & 0xFu;
                    if (t_type == R_MIPS_HI16) continue;
                    if ((t_type != R_MIPS_LO16 && t_type != R_MIPS_16) || !targets[t]) continue;
                    int32_t lo = (int16_t)(ops[t] & 0xFFFFu);
                    cur = cur + (uint32_t)lo + to;
                    hi = ((cur >> 16) + ((cur & 0x8000u) ? 1u : 0u)) & 0xFFFFu;
                    break;
                }
                op = (op & 0xFFFF0000u) | hi;
            } else if (typ == R_MIPS_LO16 || typ == R_MIPS_16) {
                op = (op & 0xFFFF0000u) | (((op & 0xFFFFu) + to) & 0xFFFFu);
            }
            rt_w32(addr, op);
            reloc_count++;
        }
        free(targets);
        free(ops);
    }

    m->base = base;
    m->size = total_size;
    m->start_entry = (e_entry != 0xFFFFFFFFu) ? (base + e_entry) : 0;
    m->uid = k_obj_new(OBJ_MODULE, m);

    int n_exports = 0, n_imports = 0;
    if (has_modinfo) {
        memcpy(m->name, rt_ptr(modinfo_vaddr + 4), 28);
        m->name[28] = 0;
        m->gp = rt_r32(modinfo_vaddr + 32);
        uint32_t ent_top = rt_r32(modinfo_vaddr + 36), ent_end = rt_r32(modinfo_vaddr + 40);
        uint32_t stub_top = rt_r32(modinfo_vaddr + 44), stub_end = rt_r32(modinfo_vaddr + 48);

        /* Exports */
        for (uint32_t a = ent_top; a && a < ent_end;) {
            uint32_t lname_p = rt_r32(a);
            uint8_t elen = (uint8_t)rt_r8(a + 8);
            uint8_t vcnt = (uint8_t)rt_r8(a + 9);
            uint16_t fcnt = (uint16_t)rt_r16(a + 10);
            uint32_t res_p = rt_r32(a + 12);
            if (elen < 4) break;
            const char *lname = lname_p ? (const char *)rt_ptr(lname_p) : NULL;
            for (uint16_t i = 0; i < fcnt; i++) {
                uint32_t nid = rt_r32(res_p + 4u * i);
                uint32_t fn = rt_r32(res_p + 4u * (fcnt + vcnt + i));
                if (!lname) {
                    if (nid == 0xD632ACDBu) m->start_entry = fn;
                    else if (nid == 0xCEE8593Cu) m->stop_entry = fn;
                } else {
                    register_export(m->uid, lname, nid, fn, m->gp);
                    n_exports++;
                }
            }
            a += (uint32_t)elen * 4u;
        }

        /* Imports: patch each 8-byte stub to jr $ra; syscall idx */
        for (uint32_t a = stub_top; a && a < stub_end;) {
            uint32_t lname_p = rt_r32(a);
            uint8_t elen = (uint8_t)rt_r8(a + 8);
            uint16_t fcnt = (uint16_t)rt_r16(a + 10);
            uint32_t nid_p = rt_r32(a + 12);
            uint32_t stub_p = rt_r32(a + 16);
            if (elen < 5) break;
            const char *lname = lname_p ? (const char *)rt_ptr(lname_p) : "?";
            for (uint16_t i = 0; i < fcnt; i++) {
                uint32_t nid = rt_r32(nid_p + 4u * i);
                uint32_t idx = alloc_syscall(lname, nid);
                rt_w32(stub_p + 8u * i, 0x03E00008u);                          /* jr $ra */
                rt_w32(stub_p + 8u * i + 4u, 0x0000000Cu | (idx << 6));        /* syscall idx */
                n_imports++;
            }
            a += (uint32_t)elen * 4u;
        }
    }

    rt_log("[prx] loaded '%s' (%s) uid %d at %08X+%X (entry %08X, gp %08X, %u relocs, %d exports, %d imports)\n",
           m->label, m->name[0] ? m->name : "?", m->uid, m->base, m->size, m->start_entry, m->gp,
           reloc_count, n_exports, n_imports);
#ifdef RT_NATIVE_W00S01A
    if (m->base == rt_prx_w00s01a_base && strstr(m->label, "w00s01a.prx")) {
        g_w00s01a_pending = 1;
        rt_fast_remove_native_prx(m->base);
    }
#ifdef RT_NATIVE_SOUND3
    if (m->base == rt_prx_sound3_base && strstr(m->label, "sound3.prx")) {
        try_activate_immediate_native("sound3.prx", rt_prx_sound3_base, rt_prx_sound3_text_off,
                                      rt_prx_sound3_text_size, rt_prx_sound3_crc,
                                      rt_prx_sound3_funcs, rt_prx_sound3_count);
    }
#endif
#ifdef RT_NATIVE_KJFS
    if (m->base == rt_prx_kjfs_base && strstr(m->label, "kjfs.prx")) {
        try_activate_immediate_native("kjfs.prx", rt_prx_kjfs_base, rt_prx_kjfs_text_off,
                                      rt_prx_kjfs_text_size, rt_prx_kjfs_crc,
                                      rt_prx_kjfs_funcs, rt_prx_kjfs_count);
    }
#endif
#endif
    prx_trace_flush("prx_load_ok", m->label);
    return m->uid;
}

int rt_prx_start(RtCtx *c, int modid, uint32_t argsize, uint32_t argp, uint32_t status_ptr) {
    PrxMod *m = (PrxMod *)k_obj_get(modid, OBJ_MODULE);
    if (!m) return modid;
    if (m->is_hle || !m->start_entry) {
        if (status_ptr) rt_w32(status_ptr, 0);
        return modid;
    }
    RtCtx saved = *c;
    c->r[4] = argsize;
    c->r[5] = argp;
    c->r[29] = (saved.r[29] - 0x40u) & ~0xFu;
    if (m->gp) c->r[28] = m->gp;
    rt_log("[prx] start '%s' uid %d entry %08X (argsize %u, argp %08X)\n", m->name, modid, m->start_entry, argsize, argp);
    prx_trace_flush("prx_start_enter", m->label);
    rt_interp_call(c, m->start_entry);
    uint32_t st = c->r[2];
    *c = saved;
    if (status_ptr) rt_w32(status_ptr, st);
    rt_log("[prx] start '%s' uid %d -> status %08X\n", m->name, modid, st);
#if !defined(__3DS__)
    if (getenv("RT_DUMP_PRX")) {
        const char *bn = strrchr(m->label, '/'); bn = bn ? bn + 1 : m->label;
        char dp[256];
        snprintf(dp, sizeof(dp), "%s/%s_%08X.bin", getenv("RT_DUMP_PRX"), bn, m->base);
        FILE *df = fopen(dp, "wb");
        if (df) { fwrite(rt_ptr(m->base), 1, m->size, df); fclose(df); printf("[dump] %s (%u bytes)\n", dp, m->size); }
    }
#endif
    prx_trace_flush("prx_start_ok", m->label);
    return modid;
}

int rt_prx_stop(RtCtx *c, int modid, uint32_t argsize, uint32_t argp, uint32_t status_ptr) {
    PrxMod *m = (PrxMod *)k_obj_get(modid, OBJ_MODULE);
    if (!m) return 0;
    if (!m->is_hle && m->stop_entry) {
        RtCtx saved = *c;
        c->r[4] = argsize;
        c->r[5] = argp;
        c->r[29] = (saved.r[29] - 0x40u) & ~0xFu;
        if (m->gp) c->r[28] = m->gp;
        rt_interp_call(c, m->stop_entry);
        uint32_t st = c->r[2];
        *c = saved;
        if (status_ptr) rt_w32(status_ptr, st);
    } else if (status_ptr) {
        rt_w32(status_ptr, 0);
    }
    return modid;
}

int rt_prx_unload(int modid) {
    PrxMod *m = (PrxMod *)k_obj_get(modid, OBJ_MODULE);
    if (!m) return 0;
    if (!m->is_hle) {
        rt_log("[prx] unload '%s' uid %d (%08X+%X)\n", m->name, modid, m->base, m->size);
#ifdef RT_NATIVE_W00S01A
        if (m->base == rt_prx_w00s01a_base) g_w00s01a_pending = 0;
        rt_fast_remove_native_prx(m->base);
#endif
        if (!strcmp(g_active_prx, m->label)) snprintf(g_active_prx, sizeof(g_active_prx), "-");
        unregister_mod_exports(modid);
#if defined(__3DS__) && defined(RT_IDENTITY_MEM) && defined(RT_PRX_LOADER)
        if (m->host_alloc) { rt_ext_remove(m->base); free(m->host_raw); m->host_raw = NULL; m->host_alloc = 0; } else
#endif
        k_free(m->base);
        prx_trace_flush("prx_unload_ok", m->label);
    }
    k_obj_free(modid);
    m->used = 0;
    return modid;
}

void rt_prx_syscall(RtCtx *c, uint32_t idx) {
    if (idx == 0 || idx >= g_nsyscalls) rt_trap(c, 0, idx, "invalid PRX syscall index");
    PrxSyscall *sc = &g_syscalls[idx];
    rt_hle_slot(c, sc->nid, sc->lib, sc->name, &sc->hle_slot);
}

void rt_prx_report(void) {
    int loaded = 0;
    for (int i = 0; i < MAX_PRX_MODS; i++) if (g_mods[i].used && !g_mods[i].is_hle) {
        loaded++;
#if !defined(__3DS__)
        if (getenv("RT_DUMP_PRX")) {
            const char *bn = strrchr(g_mods[i].label, '/'); bn = bn ? bn + 1 : g_mods[i].label;
            char dp[256];
            snprintf(dp, sizeof(dp), "%s/end_%s_%08X.bin", getenv("RT_DUMP_PRX"), bn, g_mods[i].base);
            FILE *df = fopen(dp, "wb");
            if (df) { fwrite(rt_ptr(g_mods[i].base), 1, g_mods[i].size, df); fclose(df); printf("[dump-end] %s (%u bytes)\n", dp, g_mods[i].size); }
        }
#endif
    }
    printf("[prx] %d ELF modules resident, %llu export calls, %llu interpreted insns\n",
           loaded, (unsigned long long)g_export_calls, (unsigned long long)rt_interp_insn_count());
}
