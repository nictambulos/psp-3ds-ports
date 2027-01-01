/* 3DS entry point: starts the runtime with the files in sdmc:/3ds/gow-psp/. Everything printed goes to the
 * bottom screen and to log.txt there, written through at once so that it survives a crash. */
#include <3ds.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <unistd.h>

#include "rt_internal.h"
#include "rt_kernel.h"
#include "rt_ui3ds.h"
#include "rt_sd.h"

int rt_main_entry(int argc, char **argv);
char rt_active_disc_path[256];

static const devoptab_t *g_console;
static devoptab_t g_tee;
static int g_log = -1;

/* What is printed goes to memory, and a thread writes it to the card twice a second. The file is written over in place and
 * never cut or made longer (this card loses what is written to its free space): a line "=== FIN ===" ends what is new, and
 * at the end of the file it goes on from a quarter of it, so that the start of the run stays. */
static uint32_t g_log_at, g_log_cap;
static const char END_MARK[] = "\n=== FIN ===\n";
static char g_ring[32768];
static volatile uint32_t g_rin, g_rout;
static LightLock g_rlock;
static Thread g_logth;
static volatile int g_logstop;
int rt_ui_quiet;
/* only whole blocks at whole addresses: the card lost pieces of 512 bytes when they were written alone */
static char g_block[8192] __attribute__((aligned(4096)));
static void log_block(void) {
    const uint32_t in = g_log_at % sizeof(g_block), room = sizeof(g_block) - in, m = sizeof(END_MARK) - 1;
    memset(g_block + in, 0, room);
    memcpy(g_block + in, END_MARK, room < m ? room : m);
    lseek(g_log, (off_t)(g_log_at - in), SEEK_SET);
    write(g_log, g_block, sizeof(g_block));
}
static void log_flush(void) {
    static LightLock one = 1;
    LightLock_Lock(&one);
    int some = 0;
    while (g_log >= 0 && g_rout != g_rin) {
        const uint32_t at = g_rout % sizeof(g_ring), in = g_log_at % sizeof(g_block);
        uint32_t n = g_rin - g_rout;
        if (n > sizeof(g_ring) - at) n = sizeof(g_ring) - at;
        if (n > sizeof(g_block) - in) n = sizeof(g_block) - in;
        memcpy(g_block + in, g_ring + at, n);
        __dmb();
        g_rout += n;
        some = 1;
        if (in + n == sizeof(g_block)) {
            lseek(g_log, (off_t)(g_log_at - in), SEEK_SET);
            write(g_log, g_block, sizeof(g_block));
            some = 0;
        }
        g_log_at += n;
        if (g_log_cap && g_log_at + sizeof(g_block) > g_log_cap) g_log_at = g_log_cap / 4 & ~(uint32_t)(sizeof(g_block) - 1);
    }
    if (some) log_block();
    LightLock_Unlock(&one);
}
void rt_log_flush_now(void) { fflush(stdout); fflush(stderr); log_flush(); }

/* A crash is written to the log at once: which console, what failed and where (addresses are those of the .elf). Otherwise
 * the last seconds before it, which are not in the card yet, would be lost with it. */
static u8 g_crash_stack[16 << 10] __attribute__((aligned(8)));
static ERRF_ExceptionData g_crash_data;
static void ring_put(const char *b, uint32_t n) { for (uint32_t i = 0; i < n && g_rin - g_rout < sizeof(g_ring); i++) { g_ring[g_rin % sizeof(g_ring)] = b[i]; __dmb(); g_rin++; } }
static __attribute__((noreturn)) void crash_handler(ERRF_ExceptionInfo *x, CpuRegisters *r) {
    static char b[6000];
    static volatile int again;
    if (!again++) {
        static const char *const kind[4] = { "salto a memoria invalida", "lectura o escritura invalida", "instruccion desconocida", "coma flotante" };
        int n = snprintf(b, sizeof(b), "\n[CIERRE] %s, estado %08lX, direccion %08lX\n[CIERRE] pc %08lX lr %08lX sp %08lX cpsr %08lX nucleo %ld\n[CIERRE]",
                         x->type < 4 ? kind[x->type] : "?", (unsigned long)x->fsr, (unsigned long)x->far, (unsigned long)r->pc, (unsigned long)r->lr,
                         (unsigned long)r->sp, (unsigned long)r->cpsr, (long)svcGetProcessorID());
        for (int i = 0; i < 13; i++) n += snprintf(b + n, sizeof(b) - (size_t)n, " r%d=%08lX", i, (unsigned long)r->r[i]);
        /* return addresses: what looks like code in the stack */
        MemInfo mi; PageInfo pi;
        n += snprintf(b + n, sizeof(b) - (size_t)n, "\n[CIERRE] pila");
        if (!(r->sp & 3) && R_SUCCEEDED(svcQueryMemory(&mi, &pi, r->sp)) && mi.perm & MEMPERM_READ) {
            const u32 *p = (const u32 *)r->sp, *e = (const u32 *)(mi.base_addr + mi.size);
            MemInfo code; int k = 0;
            if (R_SUCCEEDED(svcQueryMemory(&code, &pi, (u32)crash_handler)))
                for (int i = 0; i < 512 && p < e && k < 16; i++, p++) if (*p - code.base_addr < code.size) { n += snprintf(b + n, sizeof(b) - (size_t)n, " %08lX", (unsigned long)*p); k++; }
        }
        n += snprintf(b + n, sizeof(b) - (size_t)n, "\n");
        ring_put(b, (uint32_t)n);
        log_flush();
#ifdef RT_IDENTITY_MEM
        /* then what the registers point to in the game's memory, and the game's own stack */
        n = 0;
        for (int i = 0; i < 14; i++) {
            const u32 at = (i < 13 ? r->r[i] : k_cur ? k_cur->ctx.r[29] : 0) & ~3u;
            int seen = i == 10;  /* (the processor's state) */
            for (int k = 0; k < i && i < 13; k++) seen |= (r->r[k] & ~3u) == at;
            if (seen || at - 0x08800000u >= 0x01800000u - 512) continue;
            n += snprintf(b + n, sizeof(b) - (size_t)n, i < 13 ? "[CIERRE] r%d" : "[CIERRE] pila del juego", i);
            for (int k = 0; k < (i < 13 ? 32 : 64); k++) n += snprintf(b + n, sizeof(b) - (size_t)n, " %lX", (unsigned long)((const u32 *)at)[k]);
            n += snprintf(b + n, sizeof(b) - (size_t)n, "\n");
        }
        ring_put(b, (uint32_t)n);
        log_flush();
#endif
    }
    ERRF_ExceptionHandler(x, r);
}
void rt_3ds_catch(void) { threadOnException((ExceptionHandler)crash_handler, g_crash_stack + sizeof(g_crash_stack), &g_crash_data); }  /* for the thread that calls it */
static void log_thread(void *arg) { (void)arg; for (int i = 0; !g_logstop; i++) { svcSleepThread(250000000); if (i % 20 == 19 || g_rin - g_rout > 8192) log_flush(); } }
static ssize_t tee_write(struct _reent *r, void *fd, const char *buf, size_t len) {
    if (g_log >= 0) {
        LightLock_Lock(&g_rlock);
        for (size_t i = 0; i < len;) {
            const uint32_t room = sizeof(g_ring) - (g_rin - g_rout), at = g_rin % sizeof(g_ring);
            uint32_t n = room < len - i ? room : (uint32_t)(len - i);
            if (!n) { log_flush(); continue; }
            if (n > sizeof(g_ring) - at) n = sizeof(g_ring) - at;
            memcpy(g_ring + at, buf + i, n);
            __dmb();
            g_rin += n;
            i += n;
        }
        LightLock_Unlock(&g_rlock);
    }
    return (rt_ui_quiet || !r) ? (ssize_t)len : g_console->write_r(r, fd, buf, len);
}

static volatile uint64_t g_watch_frame;
static volatile const char *g_watch_phase = "boot";
static Thread g_watchth;
static volatile int g_watch_over;  /* the game has ended */
int g_hang_test;  /* --cuelga F: tests, the game's thread stops at frame F */
int g_crash_test;
void rt_watch_frame(uint64_t f) { g_watch_frame = f; }
void rt_watch_mark(const char *phase) { g_watch_phase = phase ? phase : "-"; }

/* Going to the HOME menu, step by step (libctru's aptJumpToHomeMenu; these are linked with --wrap). Only the first
 * steps are ours: once the chip is given up (5) the menu has its turn, and standing still there is what should happen. */
volatile int rt_home_step;
int rt_home_test;
Result __real_GSPGPU_ImportDisplayCaptureInfo(GSPGPU_CaptureInfo *);
Result __real_GSPGPU_ReleaseRight(void); Result __real_GSPGPU_AcquireRight(u8);
Result __wrap_GSPGPU_ImportDisplayCaptureInfo(GSPGPU_CaptureInfo *i) { if (rt_home_step) rt_home_step = 3; Result e = __real_GSPGPU_ImportDisplayCaptureInfo(i); if (rt_home_step) rt_home_step = 4; return e; }
Result __wrap_GSPGPU_ReleaseRight(void) { Result e = __real_GSPGPU_ReleaseRight(); if (rt_home_step) rt_home_step = 5; return e; }
Result __wrap_GSPGPU_AcquireRight(u8 f) { rt_home_step = 0; return __real_GSPGPU_AcquireRight(f); }
/* New 3DS: the faster clock without the extra 2 MB cache, here and when libctru asks again after the HOME menu. The chip reads
 * the models from the game's own memory; a change not noticed at once soon leaves the small cache by itself, but
 * could stay in that one for seconds, and the chip would draw a mix of old and new. */
Result __real_PTMSYSM_ConfigureNew3DSCPU(u8 v);
Result __wrap_PTMSYSM_ConfigureNew3DSCPU(u8 v) { return __real_PTMSYSM_ConfigureNew3DSCPU(v & 1); }

static void watch_leave(const char *why) {
    extern void rt_ui_panel_end(void);
    tee_write(NULL, NULL, why, strlen(why));
    log_flush();
    rt_ui_panel_end();
    aptExit();
    svcExitProcess();
}

static void watch_thread(void *arg) {
    (void)arg;
    uint64_t last_f = 0;
    uint64_t last_calls = 0;
    int stuck_s = 0;
    int reported = 0;
    while (!g_logstop) {
        svcSleepThread(1000000000LL);
        if (g_logstop) break;
        if (g_watch_over) continue;
        const uint64_t cur_f = g_watch_frame;
        if (cur_f != last_f) {
            last_f = cur_f;
            last_calls = rt_call_count;
            stuck_s = 0;
            reported = 0;
            continue;
        }
        if (cur_f == 0) continue;  /* still in menu / boot before first frame */
        stuck_s++;
        {   /* on the way to the HOME menu */
            static int at, secs;
            const int st = rt_home_step;
            secs = st && st == at ? secs + 1 : 0;
            at = st;
            if (st && (secs == 2 || secs == 6)) {
                char m[80];
                snprintf(m, sizeof(m), "[home] paso %d desde hace %d s\n", st, secs);
                tee_write(NULL, NULL, m, strlen(m));
                log_flush();
            }
            if (st && st < 5 && secs >= 6) watch_leave("[home] la ida al menu no avanza: salida\n=== FIN ===\n");
        }
        /* the game stands still and HOME, which its thread looks after, does nothing: START + SELECT for two seconds leave */
        if (stuck_s >= 4) {
            static int held;
            hidScanInput();
            held = g_hang_test || (hidKeysHeld() & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT) ? held + 1 : 0;
            if (held >= (g_hang_test ? 9 : 2)) {
                watch_leave("[WATCHDOG] salida con START + SELECT\n=== FIN ===\n");
            }
        }
        if (stuck_s >= 5 && rt_home_step < 5 && (reported == 0 || stuck_s % 10 == 0)) {
            extern int rt_ge3ds_busy(void);
#ifdef RT_PRX_LOADER
            extern const char *rt_prx_active_label(void);
            extern volatile uint32_t rt_interp_last_pc;
            extern uint64_t rt_interp_insn_count(void);
            const char *prx = rt_prx_active_label();
            const uint32_t ipc = rt_interp_last_pc;
            const uint64_t iins = rt_interp_insn_count();
#else
            const char *prx = "-";
            const uint32_t ipc = 0;
            const uint64_t iins = 0;
#endif
            const char *ph = (const char *)g_watch_phase;
            const KThread *kt = k_cur;
            const char *tname = (kt && kt->name[0]) ? kt->name : "-";
            const uint64_t calls = rt_call_count;
            {
                /* where it stands: what it last asked of the system, and the return addresses on the game's stack */
                extern volatile int rt_ahead_wait __attribute__((weak));
                char w[300];
                int k = snprintf(w, sizeof(w), "[WATCHDOG] ultima llamada %s, espera voz %d, pila", rt_hle_last ? rt_hle_last : "-", &rt_ahead_wait ? rt_ahead_wait : 0);
                const uint32_t sp = kt ? kt->ctx.r[29] : 0;
                if (sp >= 0x08400000u && sp < 0x0A200000u)
                    for (uint32_t i = 0, n = 0; i < 160 && n < 12 && k < 280; i++) {
                        const uint32_t v = *(const volatile uint32_t *)((sp & ~3u) + i * 4);
                        if (v >= 0x08800000u && v < 0x08F00000u && !(v & 3)) { k += snprintf(w + k, sizeof(w) - (size_t)k, " %08lX", (unsigned long)v); n++; }
                    }
                w[k < 298 ? k : 298] = '\n'; w[k < 298 ? k + 1 : 299] = 0;
                tee_write(NULL, NULL, w, strlen(w));
            }
            char msg[320];
            int len = snprintf(msg, sizeof(msg),
                   "[WATCHDOG %ds] ATASCADO en cuadro %lu (t=%.2fs, fase=%s, hilo=%s, prx=%s, ipc=%08X, iins=%llu, calls=%llu(+%llu), ge_busy=%d, libre=%u KB, max=%u KB)\n",
                   stuck_s, (unsigned long)cur_f, (double)k_now / 1e6, ph ? ph : "-", tname, prx ? prx : "-",
                   ipc, (unsigned long long)iins, (unsigned long long)calls, (unsigned long long)(calls - last_calls),
                   rt_ge3ds_busy(), (unsigned)(k_total_free() / 1024), (unsigned)(k_max_free() / 1024));
            last_calls = calls;
            if (len > 0) {
                if ((size_t)len >= sizeof(msg)) len = (int)sizeof(msg) - 1;
                tee_write(NULL, NULL, msg, (size_t)len);
                log_flush();
            }
            reported++;
        }
    }
}
static void log_open(void) {
    g_log = open(RT_SD_DIR "/log.txt", O_WRONLY | O_CREAT | O_SYNC, 0666);
    if (g_log < 0) return;
    const off_t size = lseek(g_log, 0, SEEK_END);
    g_log_cap = size >= 131072 ? (uint32_t)size : 0;  /* (a small one, on another card, just grows) */
    if (!g_log_cap) ftruncate(g_log, 0);
    lseek(g_log, 0, SEEK_SET);
    int32_t prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    LightLock_Init(&g_rlock);
    /* Run below main game thread priority so O_SYNC SD writes never preempt active gameplay frames. */
    g_logth = threadCreate(log_thread, NULL, 8 << 10, prio + 3 > 0x3F ? 0x3F : prio + 3, -1, false);
    /* Watchdog runs ABOVE main thread so it still flushes diagnostics to SD if main hangs in a tight loop. */
    g_watchth = threadCreate(watch_thread, NULL, 16 << 10, prio > 0x1A ? prio - 2 : 0x18, -1, false);
}

/* More options for tests, separated by spaces or line ends, from args.txt */
static int extra_args(char **args, int n) {
    static char text[4096];
    FILE *f = fopen(RT_SD_DIR "/args.txt", "rb");
    if (!f) return n;
    text[fread(text, 1, sizeof(text) - 1, f)] = 0;
    fclose(f);
    for (char *p = strtok(text, " \t\r\n"); p && n < 63; p = strtok(NULL, " \t\r\n")) args[n++] = p;
    return n;
}

/* The game speaks the console's language, if it can (as a PSP would tell it); args.txt may say otherwise. */
static const char *console_language(void) {
    u8 l = CFG_LANGUAGE_EN;
    if (R_FAILED(cfguInit())) return "en";
    CFGU_GetSystemLanguage(&l);
    cfguExit();
    return l == CFG_LANGUAGE_ES ? "es" : l == CFG_LANGUAGE_FR ? "fr" : l == CFG_LANGUAGE_DE ? "de" : l == CFG_LANGUAGE_IT ? "it" : "en";
}

#ifdef RT_PRX_LOADER
int rt_cfg_skip_dlc = 0;
int rt_cfg_prx_heap = 1;
int rt_cfg_movies = 1;
int rt_cfg_audio = 1;
int rt_cfg_fast_gfx = 1;
int rt_cfg_native_prx = 1;
int rt_cfg_frameskip = 1;
int rt_cfg_time_skip = 0;
static void load_pw_cfg(void) {
    FILE *f = fopen(RT_SD_DIR "/pw_cfg.txt", "rb");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            int v = 0;
            if (sscanf(line, "skip_dlc=%d", &v) == 1) rt_cfg_skip_dlc = v != 0;
            else if (sscanf(line, "prx_heap=%d", &v) == 1) rt_cfg_prx_heap = v != 0;
            else if (sscanf(line, "movies=%d", &v) == 1) rt_cfg_movies = v != 0;
            else if (sscanf(line, "audio=%d", &v) == 1) rt_cfg_audio = v != 0;
            else if (sscanf(line, "fast_gfx=%d", &v) == 1) rt_cfg_fast_gfx = v != 0;
            else if (sscanf(line, "native_prx=%d", &v) == 1) rt_cfg_native_prx = v != 0;
            else if (sscanf(line, "frameskip=%d", &v) == 1) rt_cfg_frameskip = v != 0;
            else if (sscanf(line, "cut=%d", &v) == 1) { extern int rt_cut; rt_cut = v; }
            else if (sscanf(line, "time_skip=%d", &v) == 1) rt_cfg_time_skip = v != 0;
        }
        fclose(f);
    }
    printf("[cfg] skip_dlc=%d prx_heap=%d movies=%d audio=%d fast_gfx=%d native_prx=%d frameskip=%d time_skip=%d\n",
           rt_cfg_skip_dlc, rt_cfg_prx_heap, rt_cfg_movies, rt_cfg_audio, rt_cfg_fast_gfx, rt_cfg_native_prx, rt_cfg_frameskip, rt_cfg_time_skip);
}
#endif

/* 0 Old 3DS, 1 XL, 2 New 3DS, 3 Old 2DS, 4 New 3DS XL, 5 New 2DS XL, -1 not known */
int rt_3ds_model(void) {
    static int m = -2;
    if (m == -2) {
        u8 v = 0;
        m = -1;
        if (R_SUCCEEDED(cfguInit())) { if (R_SUCCEEDED(CFGU_GetSystemModel(&v))) m = v; cfguExit(); }
    }
    return m;
}

int main(void) {
    osSetSpeedupEnable(true);
    gfxInitDefault();
    gfxSetDoubleBuffering(GFX_BOTTOM, false);  /* a single buffer: the console text stops flickering on every line */
    consoleInit(GFX_BOTTOM, NULL);
    /* The log is written over, never cut: so it keeps its place on the card (one user's card loses what is written to its
     * free space). Readers skip the zeros. */
    log_open();
    g_console = devoptab_list[STD_OUT];
    g_tee = *g_console;
    g_tee.write_r = tee_write;
    devoptab_list[STD_OUT] = devoptab_list[STD_ERR] = &g_tee;
    setvbuf(stdout, NULL, _IOLBF, 1024);
    printf("PSP Recomp (Old 3DS) " RT_COMPAT_ID "\nbuild " __DATE__ " " __TIME__ "\n");
    printf("Salir: boton HOME. Registro: log.txt\n");
    {
        static const char *const model[] = { "Old 3DS", "Old 3DS XL", "New 3DS", "Old 2DS", "New 3DS XL", "New 2DS XL" };
        const int m = rt_3ds_model();
        printf("[3DS] consola: %s, abierto como %s, memoria de programas %lu KB (tipo %lu)\n", m >= 0 && m < 6 ? model[m] : "?", envIsHomebrew() ? "3dsx" : "cia",
               (unsigned long)osGetMemRegionSize(MEMREGION_APPLICATION) / 1024, (unsigned long)*(vu8 *)0x1FF80030);
    }
    rt_3ds_catch();
    { extern void rt_page_report(void); rt_page_report(); }
    printf("[3DS] heap %lu KB, lineal libre %lu KB\n", (unsigned long)envGetHeapSize() / 1024, (unsigned long)linearSpaceFree() / 1024);
#ifdef RT_PRX_LOADER
    load_pw_cfg();
    if (!rt_cfg_fast_gfx) { extern int g_width_fixed, g_detail_fixed; g_width_fixed = 400; g_detail_fixed = 0; }
#endif
    static char *args[64] = {
        "gow_rt", "--image", RT_SD_DIR "/image.bin",
        "--disc", RT_SD_DIR "/" RT_DISC_NAME,
#ifdef RT_PRX_LOADER
        "--ms0", RT_SD_DIR "/ms0", "--boot", "--renderer", "soft", "--fps", "60", "--language", "en"
#else
        "--ms0", RT_SD_DIR "/ms0", "--boot", "--renderer", "soft", "--fps", "30", "--language", "en"
#endif
    };
    /* Threads start with rounding toward zero here; the PSP rounds to nearest. Flush-to-zero and default NaN stay on
     * (without them the VFP11 stops for the system's help at every denormal number). */
    uint32_t fp;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fp));
    __asm__ volatile("vmsr fpscr, %0" : : "r"(0x03000000u));
    printf("[3DS] fpscr %08lX -> 03000000\n", (unsigned long)fp);
    int n = 0;
    while (args[n]) n++;
    args[n - 1] = (char *)console_language();
    printf("[3DS] idioma de la consola: %s\n", args[n - 1]);
    const int plain = n;
    n = extra_args(args, n);
    for (int i = plain; i + 1 < n; i++) if (!strcmp(args[i], "--ui-keys")) rt_ui_keys = args[i + 1];
    if (n == plain || rt_ui_keys) {  /* (tests go straight to the game) */
        const char *iso = rt_ui_pick_game();
        if (!iso) goto leave;
        snprintf(rt_active_disc_path, sizeof(rt_active_disc_path), "%s", iso);
        for (int i = 0; i + 1 < plain; i++) if (!strcmp(args[i], "--disc")) args[i + 1] = (char *)iso;
#ifdef RT_MULTI_GAME
        void rt_multi_select(const char *disc_id);
        const char *id = rt_ui_game_id();
        rt_multi_select(id);
        for (int i = 0; i + 1 < plain; i++) {
            if (!strcmp(args[i], "--image")) args[i + 1] = (char *)(!strcmp(id, "ULES01372") ? "sdmc:/3ds/pw-psp/image.bin" : "sdmc:/3ds/gow-psp/image.bin");
            if (!strcmp(args[i], "--ms0")) args[i + 1] = (char *)(!strcmp(id, "ULES01372") ? "sdmc:/3ds/pw-psp/ms0" : "sdmc:/3ds/gow-psp/ms0");
        }
#endif
        printf("[menu] %s\n", iso);
        rt_ui_panel();
        rt_ui_quiet = 1;
    }
    int result = rt_main_entry(n, args);
    { extern void rt_ui_panel_end(void); rt_ui_panel_end(); }
    g_watch_frame = 0; g_watch_over = 1;
    rt_ui_quiet = 0;
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    consoleInit(GFX_BOTTOM, NULL);
    printf("\nEmulador terminado: %d\nCausa: %s\nPulsa START para salir.\n", result, rt_last_abort.what ? rt_last_abort.what : "-");
    while (aptMainLoop()) { hidScanInput(); if (hidKeysDown() & KEY_START) break; gspWaitForVBlank(); }
leave:
    g_logstop = 1;
    if (g_watchth) { threadJoin(g_watchth, U64_MAX); threadFree(g_watchth); }
    if (g_logth) { threadJoin(g_logth, U64_MAX); threadFree(g_logth); }
    log_flush();
    if (g_log >= 0) close(g_log);
    g_log = -1;
    gfxExit();
    return 0;
}
