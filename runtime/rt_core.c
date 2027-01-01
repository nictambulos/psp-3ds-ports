/* Core runtime: guest memory, function lookup, aborts, image loading. */
#include "rt_internal.h"

#include <stdio.h>
#include <stdlib.h>
#if defined(__3DS__)
#include <3ds.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif

uint8_t *rt_mem;
#if defined(__3DS__) && defined(RT_IDENTITY_MEM) && defined(RT_PRX_LOADER)
uint32_t rt_ext_range[8][2];
int rt_ext_add(uint32_t lo, uint32_t hi) {
    for (int i = 0; i < 8; i++) if (!rt_ext_range[i][0]) {
        rt_ext_range[i][1] = hi;
        __dmb();
        rt_ext_range[i][0] = lo;
        __dmb();
        return 1;
    }
    return 0;
}
void rt_ext_remove(uint32_t lo) {
    for (int i = 0; i < 8; i++) if (rt_ext_range[i][0] == lo) {
        rt_ext_range[i][0] = 0;
        __dmb();
        rt_ext_range[i][1] = 0;
        return;
    }
}
#endif
#ifdef __3DS__
#ifdef RT_IDENTITY_MEM
/* The guest RAM sits at the address the game uses, so that a guest pointer is a host pointer. The heap that malloc
 * uses follows it; everything left is linear memory (textures, command buffers, screens). */
extern char *fake_heap_start, *fake_heap_end;
extern u32 __ctru_heap, __ctru_linear_heap;
u32 __ctru_heap_size, __ctru_linear_heap_size;
#define GUEST_AT 0x08400000u
#define APP_HEAP_AT 0x0A400000u  /* after the guest RAM (it ends at 0A214000) */
#ifdef RT_PRX_LOADER
#define APP_HEAP_SIZE (12u << 20)
#else
#define APP_HEAP_SIZE (7u << 20)
#endif
#if 1  /* (both games) */
/* The kernel maps 1 MB or 64 KB at a time where the virtual and the physical address agree in their low bits, and 4 KB
 * pages elsewhere. The ARM11 remembers 64 pages: with small ones, a game that goes through megabytes in every frame waits
 * for the page tables all the time. Which physical memory comes is the kernel's business, but memory taken before (and
 * given back after) moves it: the guest RAM is tried again with as much of it as makes its largest piece agree. */
static u32 __attribute__((naked, noinline)) page_pa(u32 va, u32 write) {
    (void)va; (void)write;
    __asm__ volatile("svc 0x90\n bx lr");  /* Luma3DS: svcConvertVAToPA */
}
int rt_arena_big[3] = { -1, -1, -1 };  /* % of the guest RAM in agreement, per try (for the log) */
static u32 g_left;
#define PAD_AT 0x0C000000u
static void heaps_undo(void) {
    u32 at;
    svcControlMemory(&at, __ctru_linear_heap, 0, __ctru_linear_heap_size, MEMOP_FREE, 0);
    svcControlMemory(&at, APP_HEAP_AT, 0, __ctru_heap_size, MEMOP_FREE, 0);
    svcControlMemory(&at, GUEST_AT, 0, RT_ARENA_SIZE, MEMOP_FREE, 0);
}
/* all three pieces, the guest RAM after pad pages: -1 when they do not fit so, else the % in agreement; *off: by how many
 * pages (of 256) most of it is off */
static int heaps_try(u32 pad, int luma, u32 *off) {
    static u16 hist[256];
    u32 at;
    int pct = 0;
    if (pad && R_FAILED(svcControlMemory(&at, PAD_AT, 0, pad << 12, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE))) return -1;
    const Result res = svcControlMemory(&at, GUEST_AT, 0, RT_ARENA_SIZE, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE);
    if (pad) svcControlMemory(&at, PAD_AT, 0, pad << 12, MEMOP_FREE, 0);
    if (R_FAILED(res)) return -1;
    if (luma) {
        u32 best = 0;
        for (int i = 0; i < 256; i++) hist[i] = 0;
        for (u32 va = GUEST_AT; va < GUEST_AT + RT_ARENA_SIZE; va += 0x1000) hist[((page_pa(va, 0) - va) >> 12) & 255]++;
        for (u32 i = 1; i < 256; i++) if (hist[i] > hist[best]) best = i;
        *off = best;
        pct = (int)(hist[0] * 100u / (RT_ARENA_SIZE >> 12));
    }
    if (R_FAILED(svcControlMemory(&__ctru_heap, APP_HEAP_AT, 0, __ctru_heap_size, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE))) {
        svcControlMemory(&at, GUEST_AT, 0, RT_ARENA_SIZE, MEMOP_FREE, 0);
        return -1;
    }
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE))) {
        svcControlMemory(&at, APP_HEAP_AT, 0, __ctru_heap_size, MEMOP_FREE, 0);
        svcControlMemory(&at, GUEST_AT, 0, RT_ARENA_SIZE, MEMOP_FREE, 0);
        return -1;
    }
    return pct;
}
void __system_allocateHeaps(void) {
    int64_t luma = 0;
    const int have = R_SUCCEEDED(svcGetSystemInfo(&luma, 0x10000, 0)) && luma;
    u32 off = 0, dummy;
    g_left = osGetMemRegionFree(MEMREGION_APPLICATION) & ~0xFFFu;
    __ctru_heap_size = APP_HEAP_SIZE;
    __ctru_linear_heap_size = (g_left - RT_ARENA_SIZE - APP_HEAP_SIZE) & ~0xFFFFFu;
    if (g_left < RT_ARENA_SIZE + APP_HEAP_SIZE + (3u << 20)) svcBreak(USERBREAK_PANIC);
    if (__ctru_linear_heap_size > 32u << 20) __ctru_linear_heap_size = 32u << 20;
    int got = rt_arena_big[0] = heaps_try(0, have, &off);
    if (have && got >= 0 && got < 60 && off) {
        for (int k = 1; k < 3 && got < 60; k++) {
            if (got >= 0) heaps_undo();
            got = rt_arena_big[k] = heaps_try(k == 1 ? 256 - off : off, 1, &dummy);
        }
        if (got < 60 && got <= rt_arena_big[0]) {  /* no better: as it was */
            if (got >= 0) heaps_undo();
            got = heaps_try(0, 0, &dummy);
        }
    }
    if (got < 0) svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
/* For the log: what a read costs when every one is in another page, against reads in one page, both from the cache */
static float page_test(const volatile u32 *at, u32 step) {
    u32 sum = 0;
    const u64 t0 = svcGetSystemTick();
    for (int k = 0; k < 64; k++) for (u32 i = 0; i < 128; i++) sum += at[i * step / 4];
    const u64 t = svcGetSystemTick() - t0;
    __asm__ volatile("" : : "r"(sum));
    return (float)t / (64 * 128);
}
void rt_page_report(void) {
    const volatile u32 *g = (const volatile u32 *)0x08900000, *l = (const volatile u32 *)__ctru_linear_heap;
    page_test(g, 32);
    const float a = page_test(g, 32), b = page_test(g, 4096 + 32), c = page_test(l, 4096 + 32), d = page_test((const volatile u32 *)0x00100000, 4096 + 32);
    printf("[3DS] paginas: memoria del juego alineada al %d%% (pruebas %d %d), ciclos por lectura: juntas %.1f, salteadas %.1f, lineal %.1f, codigo %.1f\n",
           rt_arena_big[0], rt_arena_big[1], rt_arena_big[2], (double)a, (double)b, (double)c, (double)d);
}
#else
void __system_allocateHeaps(void) {
    u32 left = osGetMemRegionFree(MEMREGION_APPLICATION) & ~0xFFFu, at;
    __ctru_heap_size = APP_HEAP_SIZE;
    __ctru_linear_heap_size = (left - RT_ARENA_SIZE - APP_HEAP_SIZE) & ~0xFFFFFu;
    if (left < RT_ARENA_SIZE + APP_HEAP_SIZE + (3u << 20)) svcBreak(USERBREAK_PANIC);
    if (__ctru_linear_heap_size > 32u << 20) __ctru_linear_heap_size = 32u << 20;
    if (R_FAILED(svcControlMemory(&at, GUEST_AT, 0, RT_ARENA_SIZE, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE))) svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_heap, APP_HEAP_AT, 0, __ctru_heap_size, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE))) svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE))) svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
#endif
#else
/* The guest RAM needs 30 MiB in one piece: linear memory gets what the screens use, the app heap the rest. */
u32 __ctru_linear_heap_size = 3u << 20;
#endif
#endif
jmp_buf *rt_abort_jmp;
void (*rt_abort_hook)(int kind, uint32_t addr, uint32_t extra, const char *what);
RtAbort rt_last_abort;
uint64_t rt_call_count;

void rt_mem_init(void) {
#if defined(__3DS__) && defined(RT_IDENTITY_MEM)
    rt_mem = (uint8_t *)GUEST_AT;  /* the system hands it out zeroed */
#elif defined(__3DS__)
    rt_mem = (uint8_t *)calloc(1, RT_ARENA_SIZE);
#elif defined(_WIN32)
    rt_mem = (uint8_t *)VirtualAlloc(NULL, RT_ARENA_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    rt_mem = (uint8_t *)mmap(NULL, RT_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (rt_mem == MAP_FAILED) rt_mem = NULL;
#endif
    if (!rt_mem) {
#ifdef __3DS__
        fprintf(stderr, "rt: cannot reserve %lu bytes of guest memory (app heap %lu)\n",
                (unsigned long)RT_ARENA_SIZE, (unsigned long)envGetHeapSize());
#else
        fprintf(stderr, "rt: cannot reserve %u bytes of guest memory\n", RT_ARENA_SIZE);
#endif
        exit(1);
    }
}

uint8_t *rt_read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc(n > 0 ? (size_t)n : 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (size) *size = (size_t)n;
    return buf;
}

int rt_load_image(const char *path, uint8_t **pristine) {
#ifdef RT_COMPACT_MEM
    if (!pristine) {  /* straight into guest memory: a second copy may not fit */
        FILE *f = fopen(path, "rb");
        size_t got = f ? fread(rt_ptr(RT_IMAGE_BASE), 1, RT_IMAGE_SIZE, f) : 0;
        if (f) fclose(f);
        if (got != RT_IMAGE_SIZE) fprintf(stderr, "rt: cannot read image %s (%lu of %lu bytes)\n", path, (unsigned long)got, (unsigned long)RT_IMAGE_SIZE);
        return got == RT_IMAGE_SIZE;
    }
#endif
    size_t n = 0;
    uint8_t *img = rt_read_file(path, &n);
    if (!img) { fprintf(stderr, "rt: cannot read image %s\n", path); return 0; }
    if (n != RT_IMAGE_SIZE) {
        fprintf(stderr, "rt: image %s is %zu bytes, build expects %u (regenerate with recomp.py)\n", path, n, RT_IMAGE_SIZE);
        free(img);
        return 0;
    }
    memcpy(rt_ptr(RT_IMAGE_BASE), img, n);
    if (pristine) *pristine = img; else free(img);
    return 1;
}

void rt_abort(int kind, uint32_t addr, uint32_t extra, const char *what) {
    rt_last_abort.kind = kind;
    rt_last_abort.addr = addr;
    rt_last_abort.extra = extra;
    rt_last_abort.what = what;
#ifdef __3DS__
    printf("[abort] kind %d addr %08X extra %08X: %s\n", kind, addr, extra, what ? what : "-");
    { extern void rt_log_flush_now(void); rt_log_flush_now(); }
#endif
    if (rt_abort_hook) rt_abort_hook(kind, addr, extra, what);
    if (rt_abort_jmp) longjmp(*rt_abort_jmp, kind);
    fprintf(stderr, "rt: fatal %s at %08X (%08X)\n", what ? what : "abort", addr, extra);
#ifdef __3DS__
    { extern void rt_log_flush_now(void); rt_log_flush_now(); }
#endif
    exit(2);
}

RtFunc rt_lookup(uint32_t addr) {
    size_t lo = 0, hi = rt_funcs_count;
    addr &= RT_ADDR_MASK;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        uint32_t a = rt_funcs[mid].addr & RT_ADDR_MASK;
        if (a == addr) return rt_funcs[mid].fn;
        if (a < addr) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

#ifndef RT_FAST  /* else in rt_fast.c */
void rt_call(RtCtx *c, uint32_t addr) {
    RtFunc f = rt_lookup(addr);
    rt_call_count++;
    if (!f) rt_abort(RT_ABORT_MISSING_FUNCTION, addr, c->r[31], "function not in this build");
    f(c);
}
#endif

/* Calls guest code from HLE (e.g. a game callback) with up to 8 arguments and returns its v0.
 * The caller's whole register state is restored afterwards. */
uint32_t rt_call_guest(RtCtx *c, uint32_t addr, int nargs, const uint32_t *args) {
    RtCtx saved = *c;
    for (int i = 0; i < nargs && i < 8; i++) c->r[4 + i] = args[i];
    rt_call(c, addr);
    uint32_t v0 = c->r[2];
    *c = saved;
    return v0;
}

void rt_bad_jump(RtCtx *c, uint32_t pc, uint32_t target) {
    (void)c;
    rt_abort(RT_ABORT_BAD_JUMP, pc, target, "jump-table target not in table");
}

void rt_trap(RtCtx *c, uint32_t pc, uint32_t word, const char *what) {
    /* the return address points into the caller (a game assert calls a function holding the break) */
    printf("[trap] %s at %08X (code %08X), ra %08X, a0..a3 %08X %08X %08X %08X\n", what, pc, word,
           c->r[31], c->r[4], c->r[5], c->r[6], c->r[7]);
    printf("[trap] stack at %08X:", c->r[29]);
    for (int i = 0; i < 24; i++) printf("%s%08X", i % 8 ? " " : "\n  ", rt_r32(c->r[29] + 4u * i));
    printf("\n");
    rt_abort(RT_ABORT_TRAP, pc, word, what);
}

/* zlib-compatible CRC-32, so test tooling can compare with zlib.crc32 */
uint32_t rt_crc32(const uint8_t *p, size_t n) {
    static uint32_t table[256];
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
