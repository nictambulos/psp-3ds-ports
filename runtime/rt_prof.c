#ifndef _WIN32
#define _GNU_SOURCE
#endif
/* Sampling profiler (--profile): a thread samples the main thread's instruction pointer
 * about once per millisecond; at exit the samples are attributed to functions through the
 * executable symbols (PDB/DbgHelp on Windows, ELF symbols on Linux) and the most frequent ones are printed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_prof.h"

static uint64_t g_armed_frame;
static int g_armed;
void rt_prof_arm(uint64_t frame) { g_armed_frame = frame; g_armed = frame != 0; }
void rt_prof_frame(uint64_t frame) {
    if (g_armed && frame >= g_armed_frame) { g_armed = 0; rt_prof_start(); }
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

#define SLOTS (1 << 16)
static struct { uint64_t pc; uint32_t n; } g_tab[SLOTS];
static volatile LONG g_stop;
static HANDLE g_target, g_sampler;
static uint64_t g_total, g_lost;

static void add(uint64_t pc) {
    uint32_t h = (uint32_t)((pc * 0x9E3779B97F4A7C15ull) >> 48) & (SLOTS - 1);
    for (int i = 0; i < 64; i++, h = (h + 1) & (SLOTS - 1)) {
        if (g_tab[h].pc == pc) { g_tab[h].n++; return; }
        if (!g_tab[h].pc) { g_tab[h].pc = pc; g_tab[h].n = 1; return; }
    }
    g_lost++;
}

static DWORD WINAPI sampler(LPVOID arg) {
    (void)arg;
    timeBeginPeriod(1);
    while (!g_stop) {
        Sleep(1);
        if (SuspendThread(g_target) == (DWORD)-1) continue;
        CONTEXT ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_target, &ctx)) { add(ctx.Rip); g_total++; }
        ResumeThread(g_target);
    }
    timeEndPeriod(1);
    return 0;
}

void rt_prof_start(void) {
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_target,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    g_sampler = CreateThread(NULL, 0, sampler, NULL, 0, NULL);
    SetThreadPriority(g_sampler, THREAD_PRIORITY_TIME_CRITICAL);
}

typedef struct { char name[96]; uint64_t n; } Fn;
static int by_count(const void *a, const void *b) {
    uint64_t x = ((const Fn *)a)->n, y = ((const Fn *)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}

void rt_prof_report(int top) {
    if (!g_sampler) return;
    InterlockedExchange(&g_stop, 1);
    WaitForSingleObject(g_sampler, INFINITE);
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, NULL, TRUE);
    static Fn fns[8192];
    int nf = 0;
    for (int i = 0; i < SLOTS; i++) {
        if (!g_tab[i].pc) continue;
        char buf[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
        memset(buf, 0, sizeof(buf));
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        char name[96];
        DWORD64 disp = 0;
        if (SymFromAddr(proc, g_tab[i].pc, &disp, si)) snprintf(name, sizeof(name), "%s", si->Name);
        else snprintf(name, sizeof(name), "?%llx", (unsigned long long)g_tab[i].pc);
        int j;
        for (j = 0; j < nf && strcmp(fns[j].name, name); j++) {}
        if (j == nf) {
            if (nf == (int)(sizeof(fns) / sizeof(fns[0]))) continue;
            memcpy(fns[nf].name, name, sizeof(name));
            fns[nf++].n = 0;
        }
        fns[j].n += g_tab[i].n;
    }
    qsort(fns, nf, sizeof(Fn), by_count);
    printf("[prof] %llu samples (%llu not recorded); top functions:\n", (unsigned long long)g_total, (unsigned long long)g_lost);
    for (int i = 0; i < nf && i < top; i++)
        printf("  %5.1f%%  %s\n", g_total ? 100.0 * fns[i].n / g_total : 0.0, fns[i].name);
    SymCleanup(proc);
}
#elif defined(__linux__)
#include <elf.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

/* Linux PC builds use the same one-millisecond instruction-pointer sampler as
 * the Windows build. SIGUSR2 is directed only at the emulation thread; the
 * handler records the interrupted PC and leaves symbol lookup to report time. */
#define SLOTS (1 << 16)
typedef struct { uintptr_t pc; uint32_t n; } Sample;
typedef struct { uint64_t value, size; const char *name; uint64_t n; } Symbol;
static Sample g_samples[SLOTS];
static volatile sig_atomic_t g_stop;
static pthread_t g_target, g_sampler;
static struct sigaction g_old_action;
static uint64_t g_total, g_lost;
static int g_started;
static size_t g_map_size;

static void collect_pc(int sig, siginfo_t *info, void *opaque) {
    (void)sig; (void)info;
    const ucontext_t *u = (const ucontext_t *)opaque;
#if defined(__x86_64__)
    const uintptr_t pc = (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
    const uintptr_t pc = (uintptr_t)u->uc_mcontext.pc;
#else
    (void)u;
    return;
#endif
    uint32_t h = (uint32_t)((pc * (uintptr_t)0x9E3779B97F4A7C15ull) >> 48) & (SLOTS - 1);
    for (int i = 0; i < 64; i++, h = (h + 1) & (SLOTS - 1)) {
        if (g_samples[h].pc == pc) { g_samples[h].n++; g_total++; return; }
        if (!g_samples[h].pc) { g_samples[h].pc = pc; g_samples[h].n = 1; g_total++; return; }
    }
    g_lost++;
}

static void *sample_thread(void *unused) {
    (void)unused;
    const struct timespec tick = { 0, 1000000 };
    while (!g_stop) {
        nanosleep(&tick, NULL);
        if (!g_stop) pthread_kill(g_target, SIGUSR2);
    }
    return NULL;
}

void rt_prof_start(void) {
#if !defined(__x86_64__) && !defined(__aarch64__)
    return;
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = collect_pc;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR2, &sa, &g_old_action)) return;
    g_target = pthread_self();
    g_stop = 0; g_total = g_lost = 0;
    memset(g_samples, 0, sizeof(g_samples));
    if (pthread_create(&g_sampler, NULL, sample_thread, NULL)) {
        sigaction(SIGUSR2, &g_old_action, NULL);
        return;
    }
    g_started = 1;
#endif
}

static int symbol_order(const void *a, const void *b) {
    const Symbol *x = (const Symbol *)a, *y = (const Symbol *)b;
    return x->value < y->value ? -1 : x->value > y->value ? 1 : 0;
}

static uint64_t read_symbols(Symbol **out, size_t *count, uintptr_t *base) {
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < (off_t)sizeof(Elf64_Ehdr)) { close(fd); return 0; }
    const uint8_t *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return 0;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)map;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_shentsize != sizeof(Elf64_Shdr) || eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > (uint64_t)st.st_size) {
        munmap((void *)map, (size_t)st.st_size); return 0;
    }
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(map + eh->e_shoff), *symtab = NULL, *strtab = NULL;
    for (int i = 0; i < eh->e_shnum; i++) if (sh[i].sh_type == SHT_SYMTAB && sh[i].sh_entsize == sizeof(Elf64_Sym) && sh[i].sh_link < eh->e_shnum) {
        symtab = &sh[i]; strtab = &sh[sh[i].sh_link]; break;
    }
    if (!symtab || !strtab || symtab->sh_offset + symtab->sh_size > (uint64_t)st.st_size || strtab->sh_offset + strtab->sh_size > (uint64_t)st.st_size) {
        munmap((void *)map, (size_t)st.st_size); return 0;
    }
    const Elf64_Sym *es = (const Elf64_Sym *)(map + symtab->sh_offset);
    const char *names = (const char *)(map + strtab->sh_offset);
    const size_t ne = (size_t)(symtab->sh_size / sizeof(*es));
    Symbol *syms = (Symbol *)malloc(ne * sizeof(*syms));
    if (!syms) { munmap((void *)map, (size_t)st.st_size); return 0; }
    size_t n = 0; uint64_t start = 0;
    for (size_t i = 0; i < ne; i++) {
        if (ELF64_ST_TYPE(es[i].st_info) != STT_FUNC || es[i].st_shndx == SHN_UNDEF || !es[i].st_value || es[i].st_name >= strtab->sh_size) continue;
        const char *name = names + es[i].st_name;
        if (!*name) continue;
        syms[n++] = (Symbol){ es[i].st_value, es[i].st_size, name, 0 };
        if (!strcmp(name, "rt_prof_start")) start = es[i].st_value;
    }
    if (!start || !n) { free(syms); munmap((void *)map, (size_t)st.st_size); return 0; }
    qsort(syms, n, sizeof(*syms), symbol_order);
    *base = (uintptr_t)&rt_prof_start - (uintptr_t)start;
    *out = syms; *count = n;
    g_map_size = (size_t)st.st_size;
    /* Keep the read-only ELF mapping alive: Symbol.name points into its string table. */
    return (uint64_t)(uintptr_t)map;
}

void rt_prof_report(int top) {
    if (!g_started) return;
    g_stop = 1;
    pthread_join(g_sampler, NULL);
    sigaction(SIGUSR2, &g_old_action, NULL);
    g_started = 0;
    Symbol *syms = NULL; size_t nsym = 0; uintptr_t base = 0;
    const uint64_t mapped = read_symbols(&syms, &nsym, &base);
    if (!mapped) { printf("[prof] %llu samples (%llu lost); ELF symbols unavailable\n", (unsigned long long)g_total, (unsigned long long)g_lost); return; }
    for (int i = 0; i < SLOTS; i++) if (g_samples[i].pc) {
        const uint64_t pc = g_samples[i].pc >= base ? (uint64_t)(g_samples[i].pc - base) : 0;
        size_t lo = 0, hi = nsym;
        while (lo < hi) { const size_t mid = lo + (hi - lo) / 2; if (syms[mid].value <= pc) lo = mid + 1; else hi = mid; }
        if (lo) {
            Symbol *s = &syms[lo - 1];
            if (!s->size || pc < s->value + s->size) s->n += g_samples[i].n;
            else g_lost += g_samples[i].n;
        } else g_lost += g_samples[i].n;
    }
    /* Sort a small array of references so symbol names stay attached to their counts. */
    Symbol **rank = (Symbol **)malloc(nsym * sizeof(*rank));
    size_t nr = 0;
    if (rank) {
        for (size_t i = 0; i < nsym; i++) if (syms[i].n) rank[nr++] = &syms[i];
        for (size_t i = 1; i < nr; i++) for (size_t j = i; j && rank[j]->n > rank[j - 1]->n; j--) { Symbol *t = rank[j]; rank[j] = rank[j - 1]; rank[j - 1] = t; }
        printf("[prof] %llu samples (%llu unresolved); top functions:\n", (unsigned long long)g_total, (unsigned long long)g_lost);
        for (size_t i = 0; i < nr && i < (size_t)top; i++) printf("  %5.1f%%  %s\n", g_total ? 100.0 * rank[i]->n / g_total : 0.0, rank[i]->name);
        printf("[prof] recompiled game functions:\n");
        size_t shown = 0;
        for (size_t i = 0; i < nr && shown < (size_t)top; i++) if (!strncmp(rank[i]->name, "f_", 2)) {
            printf("  %5.1f%%  %s\n", g_total ? 100.0 * rank[i]->n / g_total : 0.0, rank[i]->name);
            shown++;
        }
        if (!shown) printf("  no generated game function was sampled in this interval\n");
        free(rank);
    }
    free(syms);
    munmap((void *)(uintptr_t)mapped, g_map_size);
}
#else
void rt_prof_start(void) {}
void rt_prof_report(int top) { (void)top; }
#endif
