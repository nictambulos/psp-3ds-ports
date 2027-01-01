/* PSP thread scheduler and kernel objects (ThreadManForUser, SysMemUserForUser,
 * Kernel_Library, UtilsForUser).
 *
 * Every PSP thread runs on its own fiber. Scheduling follows the PSP model: the ready
 * thread with the numerically lowest priority runs; equal priorities are FIFO; a thread
 * runs until it blocks, exits or readies a higher-priority thread. Time is virtual
 * (microseconds) and advances to the next timed wake-up when every thread is blocked,
 * which keeps runs deterministic. Semantics follow PPSSPP (Core/HLE/sceKernel*.cpp). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rt_kernel.h"

#define MAX_OBJ 4096
#ifdef __3DS__
#define FIBER_STACK (128u << 10)
#else
#define FIBER_STACK (16u << 20)
#endif
#define MAX_WAITERS 64

/* --- objects ---------------------------------------------------------------- */
static struct { ObjKind kind; void *p; } g_obj[MAX_OBJ];

int k_obj_new(ObjKind kind, void *p) {
    for (int i = 1; i < MAX_OBJ; i++)
        if (g_obj[i].kind == OBJ_FREE) { g_obj[i].kind = kind; g_obj[i].p = p; return i; }
    return (int)SCE_ERR_NO_MEMORY;
}
void *k_obj_get(int uid, ObjKind kind) {
    return (uid > 0 && uid < MAX_OBJ && g_obj[uid].kind == kind) ? g_obj[uid].p : NULL;
}
void k_obj_free(int uid) {
    if (uid > 0 && uid < MAX_OBJ) { g_obj[uid].kind = OBJ_FREE; g_obj[uid].p = NULL; }
}

/* The threads in uid order: the scheduler goes through them all the time */
#define MAX_THREADS 256
static KThread *g_thr[MAX_THREADS];
static int g_nthr, g_dead;
static void thr_add(KThread *t) {
    if (g_nthr == MAX_THREADS) rt_abort(RT_ABORT_HLE, 0, 0, "too many threads");
    int i = g_nthr++;
    for (; i > 0 && g_thr[i - 1]->uid > t->uid; i--) g_thr[i] = g_thr[i - 1];
    g_thr[i] = t;
}
static void thr_remove(KThread *t) {
    int i = 0;
    while (i < g_nthr && g_thr[i] != t) i++;
    if (i < g_nthr) { g_nthr--; for (; i < g_nthr; i++) g_thr[i] = g_thr[i + 1]; }
}

/* --- user memory partition (first fit, sorted blocks) ---------------------- */
typedef struct { uint32_t addr, size; } Blk;
static Blk g_blk[2048];
static int g_nblk;
static uint32_t g_mem_lo, g_mem_hi;

void k_mem_init(uint32_t lo, uint32_t hi) { g_mem_lo = (lo + 0xFF) & ~0xFFu; g_mem_hi = hi; g_nblk = 0; }

static int blk_insert(uint32_t addr, uint32_t size) {
    if (g_nblk >= (int)(sizeof(g_blk) / sizeof(g_blk[0]))) return 0;
    int i = g_nblk;
    while (i > 0 && g_blk[i - 1].addr > addr) { g_blk[i] = g_blk[i - 1]; i--; }
    g_blk[i].addr = addr; g_blk[i].size = size;
    g_nblk++;
    return 1;
}

uint32_t k_alloc(uint32_t size, int high, uint32_t align) {
    if (align < 0x100) align = 0x100;
    size = (size + 0xFF) & ~0xFFu;
    if (!size) size = 0x100;
    if (!high) {
        uint32_t cur = g_mem_lo;
        for (int i = 0; i <= g_nblk; i++) {
            uint32_t a = (cur + align - 1) & ~(align - 1);
            uint32_t gap_end = i < g_nblk ? g_blk[i].addr : g_mem_hi;
            if (a + size <= gap_end && a + size > a) return blk_insert(a, size) ? a : 0;
            if (i < g_nblk) cur = g_blk[i].addr + g_blk[i].size;
        }
    } else {
        uint32_t cur = g_mem_hi;
        for (int i = g_nblk - 1; i >= -1; i--) {
            uint32_t gap_start = i >= 0 ? g_blk[i].addr + g_blk[i].size : g_mem_lo;
            if (cur >= size) {
                uint32_t a = (cur - size) & ~(align - 1);
                if (a >= gap_start) return blk_insert(a, size) ? a : 0;
            }
            if (i >= 0) cur = g_blk[i].addr;
        }
    }
    return 0;
}

void k_free(uint32_t addr) {
    for (int i = 0; i < g_nblk; i++)
        if (g_blk[i].addr == addr) {
            memmove(&g_blk[i], &g_blk[i + 1], (size_t)(g_nblk - i - 1) * sizeof(Blk));
            g_nblk--;
            return;
        }
}

uint32_t k_max_free(void) {
    uint32_t best = 0, cur = g_mem_lo;
    for (int i = 0; i <= g_nblk; i++) {
        uint32_t end = i < g_nblk ? g_blk[i].addr : g_mem_hi;
        if (end > cur && end - cur > best) best = end - cur;
        if (i < g_nblk) cur = g_blk[i].addr + g_blk[i].size;
    }
    return best & ~0xFFu;
}

void k_dump_blocks(void) {
    for (int i = 0; i < g_nblk; i++) rt_log("[mem] blk %08X +%X\n", g_blk[i].addr, g_blk[i].size);
    rt_log("[mem] lo %08X hi %08X\n", g_mem_lo, g_mem_hi);
}

uint32_t k_total_free(void) {
    uint32_t used = 0;
    for (int i = 0; i < g_nblk; i++) used += g_blk[i].size;
    return g_mem_hi - g_mem_lo - used;
}

/* --- scheduler -------------------------------------------------------------- */
uint64_t k_now;
KThread *k_cur;
static RtFiber *g_sched;
static int64_t g_seq, g_front_seq;
static int g_dispatch_enabled = 1;
static int g_intr_off;  /* inside sceKernelCpuSuspendIntr: no other thread takes over */
static int g_stopping;
static uint64_t g_switches;
static uint64_t g_next_wake;   /* no timed wait ends before this (a lower bound) */
static uint64_t g_eat_paced;   /* virtual time k_eat last kept the window in step with */

static KThread *thread_at(int i) { return g_thr[i]; }

static KThread *pick_ready(void) {
    KThread *best = NULL;
    for (int i = 0; i < g_nthr; i++) {
        KThread *t = thread_at(i);
        if (!t || t->status != TS_READY) continue;
        if (!best || t->prio < best->prio || (t->prio == best->prio && t->ready_seq < best->ready_seq)) best = t;
    }
    return best;
}

static void to_scheduler(void) {
    KThread *t = k_cur;
    rt_fiber_switch(t->fiber, g_sched);
}

void k_wake(KThread *t, int32_t result) {
    if (t->timeout_ptr && t->wake_time != K_NO_TIMEOUT)
        rt_w32(t->timeout_ptr, t->wake_time > k_now ? (uint32_t)(t->wake_time - k_now) : 0);
    t->status = TS_READY;
    t->wait_type = WT_NONE;
    t->wait_result = result;
    t->wake_time = K_NO_TIMEOUT;
    t->timeout_ptr = 0;
    t->ready_seq = ++g_seq;
}

int32_t k_wait(int type, int id, uint64_t timeout_us) {
    KThread *t = k_cur;
    if (!t) rt_abort(RT_ABORT_HLE, (uint32_t)type, 0, "wait outside a thread");
    if (!g_dispatch_enabled) return (int32_t)SCE_ERR_CAN_NOT_WAIT;
    g_intr_off = 0;  /* (a wait lets the others run whatever happens) */
    t->status = TS_WAIT;
    t->wait_type = type;
    t->wait_id = id;
    t->wait_start = k_now;
    t->wake_time = timeout_us == K_NO_TIMEOUT ? K_NO_TIMEOUT : k_now + timeout_us;
    if (t->wake_time < g_next_wake) g_next_wake = t->wake_time;
    t->wait_result = 0;
    to_scheduler();
    return t->wait_result;
}

void k_check_preempt(void) {
    if (!k_cur || !g_dispatch_enabled || g_intr_off) return;
    KThread *best = pick_ready();
    if (best && best->prio < k_cur->prio) {
        k_cur->status = TS_READY;
        k_cur->ready_seq = --g_front_seq;  /* a preempted thread resumes first among its priority */
        to_scheduler();
    }
}

int k_waiters(int type, int id, int by_priority, KThread **out, int max) {
    int n = 0;
    for (int i = 0; i < g_nthr && n < max; i++) {
        KThread *t = thread_at(i);
        if (t && t->status == TS_WAIT && t->wait_type == type && t->wait_id == id) out[n++] = t;
    }
    for (int i = 1; i < n; i++)  /* insertion sort: by priority or by wait start (FIFO) */
        for (int j = i; j > 0; j--) {
            KThread *a = out[j - 1], *b = out[j];
            int swap = by_priority ? (b->prio < a->prio || (b->prio == a->prio && b->wait_start < a->wait_start))
                                   : (b->wait_start < a->wait_start || (b->wait_start == a->wait_start && b->uid < a->uid));
            if (!swap) break;
            out[j - 1] = b; out[j] = a;
        }
    return n;
}

uint32_t k_timeout_arg(uint32_t ptr) { return ptr ? rt_r32(ptr) : 0; }
static uint64_t timeout_us(uint32_t ptr) { return ptr ? (uint64_t)rt_r32(ptr) : K_NO_TIMEOUT; }

static void wake_due(void) {
    uint64_t next = K_NO_TIMEOUT;
    for (int i = 0; i < g_nthr; i++) {
        KThread *t = thread_at(i);
        if (!t || t->status != TS_WAIT || t->wake_time == K_NO_TIMEOUT) continue;
        if (t->wake_time > k_now) { if (t->wake_time < next) next = t->wake_time; continue; }
        int timed = t->wait_type == WT_DELAY || t->wait_type == WT_VBLANK || t->wait_type == WT_AUDIO || t->wait_type == WT_IO;
        k_wake(t, timed ? 0 : (int32_t)SCE_ERR_WAIT_TIMEOUT);
    }
    g_next_wake = next;
}

/* The running thread spends us of CPU time polling (PPSSPP's hleEatCycles + hleReSchedule):
 * virtual time moves on, threads whose wait has ended wake and a higher-priority one takes
 * over, and in the window the wall clock is kept in step, as when every thread waits. */
void k_eat(uint64_t us) {
    k_now += us;
    if (k_now >= g_next_wake) { wake_due(); k_check_preempt(); }
    if (k_idle_hook && k_now - g_eat_paced >= 1000) {
        g_eat_paced = k_now;
        if (k_idle_hook(k_now, k_now)) k_stop(RT_ABORT_HLE, 0, 0, "window closed");
    }
}

static void thread_release_waits_on(KThread *t, int32_t result) {
    KThread *w[MAX_WAITERS];
    int n = k_waiters(WT_THREADEND, t->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < n; i++) k_wake(w[i], result);
}

static void thread_free(KThread *t) {
    if (t->fiber && t != k_cur) { rt_fiber_delete(t->fiber); t->fiber = NULL; }
    if (t->stack_addr) k_free(t->stack_addr);
    k_obj_free(t->uid);
    thr_remove(t);
    free(t);
}

static void thread_exit(KThread *t, int32_t status, int del) {
    t->status = TS_DORMANT;
    t->exit_status = status;
    t->delete_on_exit = del;
    g_dead |= del;
    thread_release_waits_on(t, status);
    if (rt_hle_verbose || 1) rt_log("[thread] '%s' exited (status %08X)%s\n", t->name, (uint32_t)status, del ? ", deleted" : "");
    to_scheduler();  /* never resumed: a restart gets a new fiber */
    rt_abort(RT_ABORT_HLE, 0, 0, "dormant thread resumed");
}

static void thread_main(void *arg) {
    KThread *t = (KThread *)arg;
    rt_call(&t->ctx, t->entry);
    thread_exit(t, (int32_t)t->ctx.r[2], 0);
}

KThread *k_thread_create(const char *name, uint32_t entry, int prio, uint32_t stack_size, uint32_t attr) {
    KThread *t = (KThread *)calloc(1, sizeof(*t));
    if (name) strncpy(t->name, name, sizeof(t->name) - 1);
    t->entry = entry;
    t->prio = t->init_prio = prio;
    t->attr = attr;
    t->stack_size = (stack_size < 0x200 ? 0x200 : stack_size + 0xFF) & ~0xFFu;
    t->stack_addr = k_alloc(t->stack_size, 1, 0x100);
    if (!t->stack_addr) { free(t); return NULL; }
    if (!(attr & 0x00100000)) memset(rt_ptr(t->stack_addr), 0xFF, t->stack_size);  /* unless NO_FILLSTACK */
    t->gp = RT_GP;
    t->status = TS_DORMANT;
    t->wake_time = K_NO_TIMEOUT;
    t->uid = k_obj_new(OBJ_THREAD, t);
    thr_add(t);
    rt_w32(t->stack_addr, (uint32_t)t->uid);
    return t;
}

void k_thread_start(KThread *t, uint32_t argsize, uint32_t argp) {
    rt_ctx_init(&t->ctx);
    t->ctx.uid = (uint32_t)t->uid;
    /* PSP kernel stack layout (see PPSSPP FillStack): 256 bytes at the top hold the k0 block,
     * pointed to by $k0 ($26). Some games (Peace Walker) keep their per-thread TLS/canary there. */
    uint32_t top = t->stack_addr + t->stack_size;
    uint32_t sp = top - 0x100;
    t->ctx.r[26] = sp;
    memset(rt_ptr(sp), 0, 0x100);
    rt_w32(sp + 0xC0, (uint32_t)t->uid);
    rt_w32(sp + 0xC8, t->stack_addr);
    rt_w32(sp + 0xF8, 0xFFFFFFFFu);
    rt_w32(sp + 0xFC, 0xFFFFFFFFu);
    if (argsize && argp) {
        sp = (sp - argsize) & ~0xFu;
        memmove(rt_ptr(sp), rt_ptr(argp), argsize);
        t->ctx.r[5] = sp;
    }
    t->ctx.r[4] = argsize;
    t->ctx.r[28] = t->gp;
    t->ctx.r[29] = sp - 0x40;
    if (t->fiber) rt_fiber_delete(t->fiber);
    t->fiber = rt_fiber_create(FIBER_STACK, thread_main, t);
    t->exit_status = 0;
    t->status = TS_READY;
    t->ready_seq = ++g_seq;
}

void k_stop(int kind, uint32_t addr, uint32_t extra, const char *what) {
    rt_last_abort.kind = kind;
    rt_last_abort.addr = addr;
    rt_last_abort.extra = extra;
    rt_last_abort.what = what;
    g_stopping = 1;
    if (k_cur) { to_scheduler(); for (;;) to_scheduler(); }
}

static void abort_hook(int kind, uint32_t addr, uint32_t extra, const char *what) { k_stop(kind, addr, extra, what); }

static void report_threads(void) {
    static const char *wt[] = { "-", "sleep", "delay", "sema", "evf", "thread-end", "fpl", "io", "vblank", "audio", "lwmutex", "mpp-send", "mpp-recv" };
    for (int i = 0; i < g_nthr; i++) {
        KThread *t = thread_at(i);
        if (!t) continue;
        rt_log("  thread %3d %-24s prio %3d  %s%s%s\n", t->uid, t->name, t->prio,
               t->status == TS_READY ? "ready" : t->status == TS_WAIT ? "waiting on " : t->status == TS_DORMANT ? "dormant" : "running",
               t->status == TS_WAIT ? wt[t->wait_type] : "",
               t->status == TS_WAIT && t->wake_time != K_NO_TIMEOUT ? " (timed)" : "");
    }
}

int (*k_idle_hook)(uint64_t now_us, uint64_t next_us);
uint64_t k_idle_skip;

int k_run_scheduler(uint32_t cpu_ms_limit) {
    g_sched = rt_fiber_init_main();
    rt_abort_hook = abort_hook;
    clock_t start = clock();
    int result = 0;
    for (;;) {
        if (g_stopping) { result = rt_last_abort.kind; break; }
        KThread *t = pick_ready();
        if (!t) {
            uint64_t next = K_NO_TIMEOUT;
            for (int i = 0; i < g_nthr; i++) {
                KThread *w = thread_at(i);
                if (w && w->status == TS_WAIT && w->wake_time < next) next = w->wake_time;
            }
            if (next == K_NO_TIMEOUT) {
                rt_last_abort.kind = RT_ABORT_DEADLOCK;
                rt_last_abort.what = "every thread is blocked with no timeout (waiting for an event the runtime does not produce yet)";
                result = RT_ABORT_DEADLOCK;
                break;
            }
            if (k_idle_hook && next > k_now && k_idle_hook(k_now, next)) {
                rt_last_abort.kind = RT_ABORT_HLE;
                rt_last_abort.what = "window closed";
                result = RT_ABORT_HLE;
                break;
            }
            if (k_idle_skip) { next += k_idle_skip; k_idle_skip = 0; }
            if (next > k_now) k_now = next;
            wake_due();
            continue;
        }
        k_cur = t;
        t->status = TS_RUNNING;
        g_switches++;
        rt_fiber_switch(g_sched, t->fiber);
        { static int told;  /* a stack pointer that has left its stack: a mistake of the translation (tools/check_stack.py) */
          if (told < 5 && t->status != TS_DORMANT && t->ctx.r[29] - t->stack_addr > t->stack_size) { told++;
              printf("[pila] el hilo %s esta fuera de su pila: sp %08lX, pila %08lX+%lX\n", t->name, (unsigned long)t->ctx.r[29], (unsigned long)t->stack_addr, (unsigned long)t->stack_size); } }
        if (t->status == TS_RUNNING) t->status = TS_READY;  /* only via k_stop */
        k_cur = NULL;
        if (g_dead) {
            g_dead = 0;
            for (int i = g_nthr - 1; i >= 0; i--) {
                KThread *d = thread_at(i);
                if (d->status == TS_DORMANT && d->delete_on_exit) thread_free(d);
            }
        }
        if (k_now >= g_next_wake) wake_due();
        if (cpu_ms_limit != UINT32_MAX && !(g_switches & 63) &&
            (uint64_t)(clock() - start) * 1000 / CLOCKS_PER_SEC > cpu_ms_limit) {
            rt_last_abort.kind = RT_ABORT_BUDGET;
            rt_last_abort.what = "CPU time limit reached";
            result = RT_ABORT_BUDGET;
            break;
        }
    }
    rt_abort_hook = NULL;
    rt_log("[sched] stopped: %s (at %08X, extra %08X); virtual time %.3f s, %llu thread switches\n",
           rt_last_abort.what ? rt_last_abort.what : "?", rt_last_abort.addr, rt_last_abort.extra,
           (double)k_now / 1e6, (unsigned long long)g_switches);
    report_threads();
    return result;
}

/* --- ThreadManForUser: threads ---------------------------------------------- */
static KThread *thread_arg(uint32_t uid) { return uid == 0 ? k_cur : (KThread *)k_obj_get((int)uid, OBJ_THREAD); }

static void hle_CreateThread(RtCtx *c) {
    const char *name = A0 ? (const char *)rt_ptr(A0) : "";
    KThread *t = k_thread_create(name, A1, (int)A2, A3, T0);
    if (!t) RET(SCE_ERR_NO_MEMORY);
    rt_log("[thread] created '%s' entry %08X prio %d stack %X attr %08X -> uid %d\n", t->name, A1, (int)A2, A3, T0, t->uid);
    RET(t->uid);
}
static void hle_StartThread(RtCtx *c) {
    KThread *t = (KThread *)k_obj_get((int)A0, OBJ_THREAD);
    if (!t) RET(SCE_ERR_UNKNOWN_THID);
    if (t->status != TS_DORMANT) RET(SCE_ERR_NOT_DORMANT);
    k_thread_start(t, A1, A2);
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_ExitThread(RtCtx *c) { thread_exit(k_cur, (int32_t)A0, 0); }
static void hle_ExitDeleteThread(RtCtx *c) { thread_exit(k_cur, (int32_t)A0, 1); }
static void terminate(KThread *t) {
    t->status = TS_DORMANT;
    t->exit_status = (int32_t)0x800201ACu; /* SCE_KERNEL_ERROR_THREAD_TERMINATED */
    if (t->fiber) { rt_fiber_delete(t->fiber); t->fiber = NULL; }
    thread_release_waits_on(t, t->exit_status);
}
static void hle_TerminateThread(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t || t == k_cur) RET(SCE_ERR_UNKNOWN_THID);
    if (t->status != TS_DORMANT) terminate(t);
    RET(0);
}
static void hle_TerminateDeleteThread(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t || t == k_cur) RET(SCE_ERR_UNKNOWN_THID);
    if (t->status != TS_DORMANT) terminate(t);
    thread_free(t);
    RET(0);
}
static void hle_DeleteThread(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t || t == k_cur) RET(SCE_ERR_UNKNOWN_THID);
    if (t->status != TS_DORMANT) RET(SCE_ERR_NOT_DORMANT);
    thread_free(t);
    RET(0);
}
static void hle_WaitThreadEnd(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t) RET(SCE_ERR_UNKNOWN_THID);
    if (t->status == TS_DORMANT) RET(t->exit_status);
    k_cur->timeout_ptr = A1;
    RET(k_wait(WT_THREADEND, t->uid, timeout_us(A1)));
}
static void hle_GetThreadId(RtCtx *c) { RET(k_cur ? k_cur->uid : 0); }
static void hle_ReferThreadStatus(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t) RET(SCE_ERR_UNKNOWN_THID);
    if (!A1) RET(0x800200D3u);
    uint32_t size = rt_r32(A1);
    uint8_t info[0x68];
    memset(info, 0, sizeof(info));
    uint32_t v[] = { t->attr, (uint32_t)t->status, t->entry, t->stack_addr, t->stack_size, t->gp, (uint32_t)t->init_prio,
                     (uint32_t)t->prio, (uint32_t)t->wait_type, (uint32_t)t->wait_id, 0, (uint32_t)t->exit_status };
    memcpy(info, &size, 4);
    memcpy(info + 4, t->name, 32);
    memcpy(info + 36, v, sizeof(v));
    memcpy(rt_ptr(A1), info, size < sizeof(info) ? size : sizeof(info));
    RET(0);
}
static void hle_ChangeThreadPriority(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t) RET(SCE_ERR_UNKNOWN_THID);
    int prio = A1 ? (int)A1 : k_cur->prio;
    if (prio < 1 || prio > 127) RET(SCE_ERR_ILLEGAL_PRIORITY);
    t->prio = prio;
    if (t->status == TS_READY) t->ready_seq = ++g_seq;
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_DelayThread(RtCtx *c) {
    uint64_t us = A0 < 200 ? 210 : A0;
    k_wait(WT_DELAY, 0, us);
    RET(0);
}
static void hle_SleepThread(RtCtx *c) { RET(k_wait(WT_SLEEP, 0, K_NO_TIMEOUT)); }
/* sceKernelWakeupThread: wakes a thread sleeping in sceKernelSleepThread (WT_SLEEP). */
static void hle_WakeupThread(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t) RET(SCE_ERR_UNKNOWN_THID);
    if (t->status == TS_WAIT && t->wait_type == WT_SLEEP) k_wake(t, 0);
    RET(0);
}
static void hle_CancelWakeupThread(RtCtx *c) {
    KThread *t = thread_arg(A0);
    if (!t) RET(SCE_ERR_UNKNOWN_THID);
    RET(0);
}
static void hle_SuspendDispatchThread(RtCtx *c) { int old = g_dispatch_enabled; g_dispatch_enabled = 0; RET(old); }
static void hle_CpuSuspendIntr(RtCtx *c) { const int on = !g_intr_off; g_intr_off = 1; RET(on); }
static void hle_CpuResumeIntr(RtCtx *c) {
    if (A0) g_intr_off = 0;
    c->r[2] = 0;
    k_check_preempt();
}
static void hle_ResumeDispatchThread(RtCtx *c) {
    g_dispatch_enabled = A0 != 0;
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_CheckCallback(RtCtx *c) { RET(0); }
static void hle_CreateCallback(RtCtx *c) { RET(k_obj_new(OBJ_CALLBACK, NULL)); }
static void hle_DeleteCallback(RtCtx *c) { k_obj_free((int)A0); RET(0); }
static void hle_GetSystemTimeWide(RtCtx *c) { k_now++; RET64(k_now); }
static void hle_GetSystemTimeLow(RtCtx *c) { k_now++; RET((uint32_t)k_now); }

/* --- semaphores ------------------------------------------------------------- */
typedef struct { char name[32]; int32_t count, max; uint32_t attr; int uid; } Sema;

static void hle_CreateSema(RtCtx *c) {
    Sema *s = (Sema *)calloc(1, sizeof(*s));
    if (A0) strncpy(s->name, (const char *)rt_ptr(A0), sizeof(s->name) - 1);
    s->attr = A1; s->count = (int32_t)A2; s->max = (int32_t)A3;
    s->uid = k_obj_new(OBJ_SEMA, s);
    RET(s->uid);
}
static void sema_release(Sema *s) {
    KThread *w[MAX_WAITERS];
    int n = k_waiters(WT_SEMA, s->uid, (s->attr & 0x100) != 0, w, MAX_WAITERS);
    for (int i = 0; i < n; i++) {
        if (s->count < (int32_t)w[i]->wait_val) break;  /* waiters are served in order */
        s->count -= (int32_t)w[i]->wait_val;
        k_wake(w[i], 0);
    }
}
static void hle_DeleteSema(RtCtx *c) {
    Sema *s = (Sema *)k_obj_get((int)A0, OBJ_SEMA);
    if (!s) RET(SCE_ERR_UNKNOWN_SEMID);
    KThread *w[MAX_WAITERS];
    int n = k_waiters(WT_SEMA, s->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < n; i++) k_wake(w[i], (int32_t)SCE_ERR_WAIT_DELETE);
    k_obj_free(s->uid);
    free(s);
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_SignalSema(RtCtx *c) {
    Sema *s = (Sema *)k_obj_get((int)A0, OBJ_SEMA);
    if (!s) RET(SCE_ERR_UNKNOWN_SEMID);
    int32_t n = (int32_t)A1;
    if (s->count + n > s->max) RET(SCE_ERR_SEMA_OVF);
    s->count += n;
    sema_release(s);
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_WaitSema(RtCtx *c) {
    Sema *s = (Sema *)k_obj_get((int)A0, OBJ_SEMA);
    if (!s) RET(SCE_ERR_UNKNOWN_SEMID);
    int32_t n = (int32_t)A1;
    KThread *w[1];
    if (s->count >= n && k_waiters(WT_SEMA, s->uid, 0, w, 1) == 0) { s->count -= n; RET(0); }
    k_cur->wait_val = (uint32_t)n;
    k_cur->timeout_ptr = A2;
    RET(k_wait(WT_SEMA, s->uid, timeout_us(A2)));
}
static void hle_PollSema(RtCtx *c) {
    Sema *s = (Sema *)k_obj_get((int)A0, OBJ_SEMA);
    if (!s) RET(SCE_ERR_UNKNOWN_SEMID);
    if (s->count >= (int32_t)A1) { s->count -= (int32_t)A1; RET(0); }
    RET(SCE_ERR_SEMA_ZERO);
}
static void hle_ReferSemaStatus(RtCtx *c) {
    Sema *s = (Sema *)k_obj_get((int)A0, OBJ_SEMA);
    if (!s) RET(SCE_ERR_UNKNOWN_SEMID);
    KThread *w[MAX_WAITERS];
    uint32_t v[] = { s->attr, 0, (uint32_t)s->count, (uint32_t)s->max, (uint32_t)k_waiters(WT_SEMA, s->uid, 0, w, MAX_WAITERS) };
    memcpy(rt_ptr(A1 + 4), s->name, 32);
    memcpy(rt_ptr(A1 + 36), v, sizeof(v));
    RET(0);
}

/* --- event flags ------------------------------------------------------------ */
typedef struct { char name[32]; uint32_t bits, init, attr; int uid; } Evf;

static int evf_match(uint32_t bits, uint32_t pattern, uint32_t mode) {
    return (mode & 1) ? (bits & pattern) != 0 : (bits & pattern) == pattern;
}
static void evf_consume(Evf *e, uint32_t pattern, uint32_t mode, uint32_t out_ptr) {
    if (out_ptr) rt_w32(out_ptr, e->bits);
    if (mode & 0x10) e->bits = 0;
    else if (mode & 0x20) e->bits &= ~pattern;
}
static void hle_CreateEventFlag(RtCtx *c) {
    Evf *e = (Evf *)calloc(1, sizeof(*e));
    if (A0) strncpy(e->name, (const char *)rt_ptr(A0), sizeof(e->name) - 1);
    e->attr = A1; e->bits = e->init = A2;
    e->uid = k_obj_new(OBJ_EVF, e);
    RET(e->uid);
}
static void hle_DeleteEventFlag(RtCtx *c) {
    Evf *e = (Evf *)k_obj_get((int)A0, OBJ_EVF);
    if (!e) RET(SCE_ERR_UNKNOWN_EVFID);
    KThread *w[MAX_WAITERS];
    int n = k_waiters(WT_EVF, e->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < n; i++) k_wake(w[i], (int32_t)SCE_ERR_WAIT_DELETE);
    k_obj_free(e->uid);
    free(e);
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_SetEventFlag(RtCtx *c) {
    Evf *e = (Evf *)k_obj_get((int)A0, OBJ_EVF);
    if (!e) RET(SCE_ERR_UNKNOWN_EVFID);
    e->bits |= A1;
    KThread *w[MAX_WAITERS];
    int n = k_waiters(WT_EVF, e->uid, (e->attr & 0x100) != 0, w, MAX_WAITERS);
    for (int i = 0; i < n; i++)
        if (evf_match(e->bits, w[i]->wait_val, w[i]->wait_val2)) {
            evf_consume(e, w[i]->wait_val, w[i]->wait_val2, w[i]->wait_ptr);
            k_wake(w[i], 0);
        }
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_ClearEventFlag(RtCtx *c) {
    Evf *e = (Evf *)k_obj_get((int)A0, OBJ_EVF);
    if (!e) RET(SCE_ERR_UNKNOWN_EVFID);
    e->bits &= A1;
    RET(0);
}
static void hle_WaitEventFlag(RtCtx *c) {
    Evf *e = (Evf *)k_obj_get((int)A0, OBJ_EVF);
    if (!e) RET(SCE_ERR_UNKNOWN_EVFID);
    if (evf_match(e->bits, A1, A2)) { evf_consume(e, A1, A2, A3); RET(0); }
    KThread *w[1];
    if (!(e->attr & 0x200) && k_waiters(WT_EVF, e->uid, 0, w, 1) > 0) RET(SCE_ERR_EVF_MULTI);
    k_cur->wait_val = A1;
    k_cur->wait_val2 = A2;
    k_cur->wait_ptr = A3;
    k_cur->timeout_ptr = T0;
    int32_t r = k_wait(WT_EVF, e->uid, timeout_us(T0));
    if (r != 0 && A3) {
        Evf *still = (Evf *)k_obj_get((int)A0, OBJ_EVF);
        if (still) rt_w32(A3, still->bits);
    }
    RET(r);
}
static void hle_PollEventFlag(RtCtx *c) {
    Evf *e = (Evf *)k_obj_get((int)A0, OBJ_EVF);
    if (!e) RET(SCE_ERR_UNKNOWN_EVFID);
    if (evf_match(e->bits, A1, A2)) { evf_consume(e, A1, A2, A3); RET(0); }
    if (A3) rt_w32(A3, e->bits);
    RET(SCE_ERR_EVF_COND);
}
static void hle_ReferEventFlagStatus(RtCtx *c) {
    Evf *e = (Evf *)k_obj_get((int)A0, OBJ_EVF);
    if (!e) RET(SCE_ERR_UNKNOWN_EVFID);
    KThread *w[MAX_WAITERS];
    uint32_t v[] = { e->attr, e->init, e->bits, (uint32_t)k_waiters(WT_EVF, e->uid, 0, w, MAX_WAITERS) };
    memcpy(rt_ptr(A1 + 4), e->name, 32);
    memcpy(rt_ptr(A1 + 36), v, sizeof(v));
    RET(0);
}

/* --- fixed-size pools (FPL) ------------------------------------------------- */
typedef struct { char name[32]; uint32_t base, block, count, attr; uint8_t *used; int uid; } Fpl;

static void hle_CreateFpl(RtCtx *c) {
    Fpl *f = (Fpl *)calloc(1, sizeof(*f));
    if (A0) strncpy(f->name, (const char *)rt_ptr(A0), sizeof(f->name) - 1);
    f->attr = A2;
    f->block = (A3 + 3) & ~3u;
    f->count = T0;
    /* kjfs sizes its heap by what it believes it can read at once; on PC it never asks for more than 8192 nodes.
     * Larger pools (1.5 MB on the 3DS) starve the next module load, and the HLE loader reads the file itself. */
    if (f->block == 0x40 && f->count > 8192 && !strncmp(f->name, "kfs-heap", 8)) f->count = 8192;
    int high = (f->attr & 0x4000) != 0;
    if (!strncmp(f->name, "cache temp", 10)) high = 1;
    f->base = k_alloc(f->block * f->count, high, 0x100);
    if (!f->base || !f->count) { free(f); RET(SCE_ERR_NO_MEMORY); }
    f->used = (uint8_t *)calloc(f->count, 1);
    f->uid = k_obj_new(OBJ_FPL, f);
#ifndef __3DS__
    rt_log("[mem] FPL '%s': %u x %X bytes at %08X\n", f->name, f->count, f->block, f->base);
#endif
    RET(f->uid);
}
static int fpl_take(Fpl *f, uint32_t out_ptr) {
    for (uint32_t i = 0; i < f->count; i++)
        if (!f->used[i]) { f->used[i] = 1; if (out_ptr) rt_w32(out_ptr, f->base + i * f->block); return 1; }
    return 0;
}
static void hle_AllocateFpl(RtCtx *c) {
    Fpl *f = (Fpl *)k_obj_get((int)A0, OBJ_FPL);
    if (!f) RET(SCE_ERR_UNKNOWN_FPLID);
    if (fpl_take(f, A1)) RET(0);
    k_cur->wait_ptr = A1;
    k_cur->timeout_ptr = A2;
    RET(k_wait(WT_FPL, f->uid, timeout_us(A2)));
}
static void hle_TryAllocateFpl(RtCtx *c) {
    Fpl *f = (Fpl *)k_obj_get((int)A0, OBJ_FPL);
    if (!f) RET(SCE_ERR_UNKNOWN_FPLID);
    RET(fpl_take(f, A1) ? 0 : SCE_ERR_NO_MEMORY);
}
static void hle_FreeFpl(RtCtx *c) {
    Fpl *f = (Fpl *)k_obj_get((int)A0, OBJ_FPL);
    if (!f) RET(SCE_ERR_UNKNOWN_FPLID);
    if (A1 < f->base || (A1 - f->base) % f->block || (A1 - f->base) / f->block >= f->count) RET(0x800200D3u);
    f->used[(A1 - f->base) / f->block] = 0;
    KThread *w[1];
    if (k_waiters(WT_FPL, f->uid, (f->attr & 0x100) != 0, w, 1) && fpl_take(f, w[0]->wait_ptr)) k_wake(w[0], 0);
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static void hle_DeleteFpl(RtCtx *c) {
    Fpl *f = (Fpl *)k_obj_get((int)A0, OBJ_FPL);
    if (!f) RET(SCE_ERR_UNKNOWN_FPLID);
    KThread *w[MAX_WAITERS];
    int n = k_waiters(WT_FPL, f->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < n; i++) k_wake(w[i], (int32_t)SCE_ERR_WAIT_DELETE);
    k_free(f->base);
    k_obj_free(f->uid);
    free(f->used);
    free(f);
    RET(0);
}

/* --- message pipes (MsgPipe) ------------------------------------------------ */
typedef struct {
    char name[32];
    uint32_t attr, buf_size;
    uint8_t *buf;
    uint32_t head, used;
    int uid;
} MsgPipe;

static uint32_t mpp_write(MsgPipe *m, const uint8_t *src, uint32_t n) {
    uint32_t space = m->buf_size - m->used;
    if (n > space) n = space;
    for (uint32_t i = 0; i < n; i++) m->buf[(m->head + m->used + i) % m->buf_size] = src[i];
    m->used += n;
    return n;
}
static uint32_t mpp_read(MsgPipe *m, uint8_t *dst, uint32_t n) {
    if (n > m->used) n = m->used;
    for (uint32_t i = 0; i < n; i++) dst[i] = m->buf[(m->head + i) % m->buf_size];
    m->head = (m->head + n) % m->buf_size;
    m->used -= n;
    return n;
}
static void mpp_wake_waiters(MsgPipe *m, int wt, int by_prio) {
    KThread *w[MAX_WAITERS];
    int n = k_waiters(wt, m->uid, by_prio, w, MAX_WAITERS);
    for (int i = 0; i < n; i++) k_wake(w[i], 0);
}
static void hle_CreateMsgPipe(RtCtx *c) {
    MsgPipe *m = (MsgPipe *)calloc(1, sizeof(*m));
    if (A0) strncpy(m->name, (const char *)rt_ptr(A0), sizeof(m->name) - 1);
    m->attr = A2;
    m->buf_size = A3;
    if (m->buf_size) {
        m->buf = (uint8_t *)malloc(m->buf_size);
        if (!m->buf) { free(m); RET(SCE_ERR_NO_MEMORY); }
    }
    m->uid = k_obj_new(OBJ_MSGPIPE, m);
    RET(m->uid);
}
static void hle_DeleteMsgPipe(RtCtx *c) {
    MsgPipe *m = (MsgPipe *)k_obj_get((int)A0, OBJ_MSGPIPE);
    if (!m) RET(0x8002019Fu);
    KThread *w[MAX_WAITERS];
    int ns = k_waiters(WT_MPP_SEND, m->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < ns; i++) k_wake(w[i], (int32_t)SCE_ERR_WAIT_DELETE);
    int nr = k_waiters(WT_MPP_RECV, m->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < nr; i++) k_wake(w[i], (int32_t)SCE_ERR_WAIT_DELETE);
    k_obj_free(m->uid);
    free(m->buf);
    free(m);
    c->r[2] = 0;
    k_check_preempt();
    RET(0);
}
static int32_t mpp_send_common(RtCtx *c, int can_wait) {
    MsgPipe *m = (MsgPipe *)k_obj_get((int)A0, OBJ_MSGPIPE);
    if (!m) return (int32_t)0x8002019Fu;
    uint32_t src = A1, size = A2, mode = A3, res_ptr = T0, to_ptr = T1;
    uint32_t sent = 0;
    if (!size) { if (res_ptr) rt_w32(res_ptr, 0); return 0; }
    uint64_t deadline = to_ptr ? k_now + (uint64_t)rt_r32(to_ptr) : K_NO_TIMEOUT;
    for (;;) {
        if (m->buf_size > 0) {
            uint32_t n = mpp_write(m, rt_ptr(src + sent), size - sent);
            sent += n;
            if (n) mpp_wake_waiters(m, WT_MPP_RECV, (m->attr & 0x1000) != 0);
        } else {
            KThread *w[1];
            if (k_waiters(WT_MPP_RECV, m->uid, (m->attr & 0x1000) != 0, w, 1)) {
                uint32_t want = w[0]->wait_val;
                uint32_t n = (size - sent) < want ? (size - sent) : want;
                memcpy(rt_ptr(w[0]->wait_ptr), rt_ptr(src + sent), n);
                sent += n;
                w[0]->wait_val2 = n;
                k_wake(w[0], 0);
            }
        }
        if (sent == size || (mode == 1 && sent > 0)) {
            if (res_ptr) rt_w32(res_ptr, sent);
            c->r[2] = 0;
            k_check_preempt();
            return 0;
        }
        if (!can_wait) {
            if (res_ptr) rt_w32(res_ptr, sent);
            return (int32_t)0x800201B3u; /* SCE_KERNEL_ERROR_MPP_FULL */
        }
        uint64_t rem = deadline == K_NO_TIMEOUT ? K_NO_TIMEOUT : (deadline > k_now ? deadline - k_now : 0);
        if (deadline != K_NO_TIMEOUT && rem == 0) {
            if (res_ptr) rt_w32(res_ptr, sent);
            return (int32_t)SCE_ERR_WAIT_TIMEOUT;
        }
        k_cur->wait_ptr = src + sent;
        k_cur->wait_val = size - sent;
        k_cur->wait_val2 = 0;
        k_cur->timeout_ptr = to_ptr;
        int32_t r = k_wait(WT_MPP_SEND, m->uid, rem);
        if (r != 0) { if (res_ptr) rt_w32(res_ptr, sent); return r; }
        if (m->buf_size == 0) sent += k_cur->wait_val2;
        m = (MsgPipe *)k_obj_get((int)A0, OBJ_MSGPIPE);
        if (!m) return (int32_t)SCE_ERR_WAIT_DELETE;
    }
}
static int32_t mpp_recv_common(RtCtx *c, int can_wait) {
    MsgPipe *m = (MsgPipe *)k_obj_get((int)A0, OBJ_MSGPIPE);
    if (!m) return (int32_t)0x8002019Fu;
    uint32_t dst = A1, size = A2, mode = A3, res_ptr = T0, to_ptr = T1;
    uint32_t got = 0;
    if (!size) { if (res_ptr) rt_w32(res_ptr, 0); return 0; }
    uint64_t deadline = to_ptr ? k_now + (uint64_t)rt_r32(to_ptr) : K_NO_TIMEOUT;
    for (;;) {
        if (m->buf_size > 0) {
            uint32_t n = mpp_read(m, rt_ptr(dst + got), size - got);
            got += n;
            if (n) mpp_wake_waiters(m, WT_MPP_SEND, (m->attr & 0x100) != 0);
        } else {
            KThread *w[1];
            if (k_waiters(WT_MPP_SEND, m->uid, (m->attr & 0x100) != 0, w, 1)) {
                uint32_t avail = w[0]->wait_val;
                uint32_t n = (size - got) < avail ? (size - got) : avail;
                memcpy(rt_ptr(dst + got), rt_ptr(w[0]->wait_ptr), n);
                got += n;
                w[0]->wait_val2 = n;
                k_wake(w[0], 0);
            }
        }
        if (got == size || (mode == 1 && got > 0)) {
            if (res_ptr) rt_w32(res_ptr, got);
            c->r[2] = 0;
            k_check_preempt();
            return 0;
        }
        if (!can_wait) {
            if (res_ptr) rt_w32(res_ptr, got);
            return (int32_t)0x800201B4u; /* SCE_KERNEL_ERROR_MPP_EMPTY */
        }
        uint64_t rem = deadline == K_NO_TIMEOUT ? K_NO_TIMEOUT : (deadline > k_now ? deadline - k_now : 0);
        if (deadline != K_NO_TIMEOUT && rem == 0) {
            if (res_ptr) rt_w32(res_ptr, got);
            return (int32_t)SCE_ERR_WAIT_TIMEOUT;
        }
        k_cur->wait_ptr = dst + got;
        k_cur->wait_val = size - got;
        k_cur->wait_val2 = 0;
        k_cur->timeout_ptr = to_ptr;
        int32_t r = k_wait(WT_MPP_RECV, m->uid, rem);
        if (r != 0) { if (res_ptr) rt_w32(res_ptr, got); return r; }
        if (m->buf_size == 0) got += k_cur->wait_val2;
        m = (MsgPipe *)k_obj_get((int)A0, OBJ_MSGPIPE);
        if (!m) return (int32_t)SCE_ERR_WAIT_DELETE;
    }
}
static void hle_SendMsgPipe(RtCtx *c) { RET((uint32_t)mpp_send_common(c, 1)); }
static void hle_TrySendMsgPipe(RtCtx *c) { RET((uint32_t)mpp_send_common(c, 0)); }
static void hle_ReceiveMsgPipe(RtCtx *c) { RET((uint32_t)mpp_recv_common(c, 1)); }
static void hle_TryReceiveMsgPipe(RtCtx *c) { RET((uint32_t)mpp_recv_common(c, 0)); }
static void hle_CancelMsgPipe(RtCtx *c) {
    MsgPipe *m = (MsgPipe *)k_obj_get((int)A0, OBJ_MSGPIPE);
    if (!m) RET(0x8002019Fu);
    KThread *w[MAX_WAITERS];
    int ns = k_waiters(WT_MPP_SEND, m->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < ns; i++) k_wake(w[i], (int32_t)0x800201B6u);
    int nr = k_waiters(WT_MPP_RECV, m->uid, 0, w, MAX_WAITERS);
    for (int i = 0; i < nr; i++) k_wake(w[i], (int32_t)0x800201B6u);
    m->head = m->used = 0;
    if (A1) rt_w32(A1, (uint32_t)ns);
    if (A2) rt_w32(A2, (uint32_t)nr);
    RET(0);
}
static void hle_ReferMsgPipeStatus(RtCtx *c) {
    MsgPipe *m = (MsgPipe *)k_obj_get((int)A0, OBJ_MSGPIPE);
    if (!m || !A1) RET(0x8002019Fu);
    KThread *w[MAX_WAITERS];
    int ns = k_waiters(WT_MPP_SEND, m->uid, 0, w, MAX_WAITERS);
    int nr = k_waiters(WT_MPP_RECV, m->uid, 0, w, MAX_WAITERS);
    memset(rt_ptr(A1), 0, 56);
    rt_w32(A1 + 0, 56);
    memcpy(rt_ptr(A1 + 4), m->name, 32);
    rt_w32(A1 + 36, m->attr);
    rt_w32(A1 + 40, m->buf_size);
    rt_w32(A1 + 44, m->buf_size - m->used);
    rt_w32(A1 + 48, (uint32_t)ns);
    rt_w32(A1 + 52, (uint32_t)nr);
    RET(0);
}

/* --- lightweight mutexes (LwMutex) ------------------------------------------ */
typedef struct {
    int used;
    uint32_t workarea;
    char name[32];
    uint32_t attr;
    int32_t count;
    int owner_uid;
} LwMutex;
static LwMutex g_lwmutex[256];

static LwMutex *lwmutex_find(uint32_t workarea) {
    uint32_t wa = workarea & RT_ADDR_MASK;
    /* hle_CreateLwMutex writes (its own slot index + 1) at the workarea's first word; reading it
     * back turns the lock/unlock hot path (by far the busiest syscall in this game) from a scan
     * of up to 256 slots into one lookup, checked against the slot before it is trusted. */
    uint32_t idx = rt_r32(wa) - 1;
    if (idx < 256 && g_lwmutex[idx].used && g_lwmutex[idx].workarea == wa) return &g_lwmutex[idx];
    for (int i = 0; i < 256; i++)
        if (g_lwmutex[i].used && g_lwmutex[i].workarea == wa) return &g_lwmutex[i];
    return NULL;
}
static void hle_CreateLwMutex(RtCtx *c) {
    uint32_t wa = A0 & RT_ADDR_MASK;
    LwMutex *m = lwmutex_find(wa);
    if (!m) {
        for (int i = 0; i < 256; i++) if (!g_lwmutex[i].used) { m = &g_lwmutex[i]; break; }
    }
    if (!m) RET(SCE_ERR_NO_MEMORY);
    memset(m, 0, sizeof(*m));
    m->used = 1;
    m->workarea = wa;
    if (A1) strncpy(m->name, (const char *)rt_ptr(A1), sizeof(m->name) - 1);
    m->attr = A2;
    m->count = (int32_t)A3;
    m->owner_uid = m->count > 0 && k_cur ? k_cur->uid : 0;
    if (A0) {
        rt_w32(A0 + 0, (uint32_t)(m - g_lwmutex) + 1u);
        rt_w32(A0 + 4, (uint32_t)m->owner_uid);
        rt_w32(A0 + 8, (uint32_t)m->count);
        rt_w32(A0 + 12, m->attr);
    }
    RET(0);
}
static void hle_DeleteLwMutex(RtCtx *c) {
    LwMutex *m = lwmutex_find(A0);
    if (!m) RET(0);
    int wid = (int)(m - g_lwmutex) + 1;
    KThread *w[MAX_WAITERS];
    int n = k_waiters(WT_LWMUTEX, wid, 0, w, MAX_WAITERS);
    for (int i = 0; i < n; i++) k_wake(w[i], (int32_t)SCE_ERR_WAIT_DELETE);
    m->used = 0;
    RET(0);
}
static int lwmutex_try_acquire(LwMutex *m, int32_t count) {
    int cur = k_cur ? k_cur->uid : 1;
    if (m->count == 0) { m->owner_uid = cur; m->count = count; return 1; }
    if (m->owner_uid == cur && (m->attr & 0x200)) { m->count += count; return 1; }
    return 0;
}
static void hle_LockLwMutex(RtCtx *c) {
    LwMutex *m = lwmutex_find(A0);
    int32_t cnt = (int32_t)A1;
    if (!m || cnt <= 0) RET(0);
    if (lwmutex_try_acquire(m, cnt)) RET(0);
    int wid = (int)(m - g_lwmutex) + 1;
    k_cur->wait_val = (uint32_t)cnt;
    k_cur->timeout_ptr = A2;
    RET(k_wait(WT_LWMUTEX, wid, timeout_us(A2)));
}
static void hle_TryLockLwMutex(RtCtx *c) {
    LwMutex *m = lwmutex_find(A0);
    int32_t cnt = (int32_t)A1;
    if (!m || cnt <= 0) RET(0);
    RET(lwmutex_try_acquire(m, cnt) ? 0 : 0x800201C6u);  /* SCE_KERNEL_ERROR_LWMUTEX_LOCKED */
}
static void hle_UnlockLwMutex(RtCtx *c) {
    LwMutex *m = lwmutex_find(A0);
    int32_t cnt = (int32_t)A1;
    if (!m || cnt <= 0) RET(0);
    if (m->count > cnt) { m->count -= cnt; RET(0); }
    m->count = 0;
    m->owner_uid = 0;
    int wid = (int)(m - g_lwmutex) + 1;
    KThread *w[1];
    if (k_waiters(WT_LWMUTEX, wid, (m->attr & 0x100) != 0, w, 1)) {
        m->owner_uid = w[0]->uid;
        m->count = (int32_t)w[0]->wait_val;
        k_wake(w[0], 0);
        c->r[2] = 0;
        k_check_preempt();
    }
    RET(0);
}
static void hle_ReferLwMutexStatus(RtCtx *c) {
    LwMutex *m = lwmutex_find(A0);
    if (!m || !A1) RET(0x800201C2u);
    KThread *w[MAX_WAITERS];
    int nw = k_waiters(WT_LWMUTEX, (int)(m - g_lwmutex) + 1, 0, w, MAX_WAITERS);
    memset(rt_ptr(A1), 0, 56);
    rt_w32(A1 + 0, 56);
    memcpy(rt_ptr(A1 + 4), m->name, 32);
    rt_w32(A1 + 36, m->attr);
    rt_w32(A1 + 40, m->workarea);
    rt_w32(A1 + 44, (uint32_t)m->count);
    rt_w32(A1 + 48, (uint32_t)m->owner_uid);
    rt_w32(A1 + 52, (uint32_t)nw);
    RET(0);
}

/* --- SysMemUserForUser ------------------------------------------------------ */
typedef struct { uint32_t addr, size; char name[32]; } MemBlockObj;

static void hle_AllocPartitionMemory(RtCtx *c) {
    uint32_t type = A2, size = A3, arg = T0, addr = 0;
    if (type == 2) {  /* at a given address: approximate with a low allocation */
        addr = k_alloc(size, 0, 0x100);
    } else {
        uint32_t align = (type == 3 || type == 4) && arg ? arg : 0x100;
        addr = k_alloc(size, type == 1 || type == 4, align);
    }
    if (!addr) RET(0x800200D9u);
    MemBlockObj *b = (MemBlockObj *)calloc(1, sizeof(*b));
    b->addr = addr; b->size = size;
    if (A1) strncpy(b->name, (const char *)rt_ptr(A1), sizeof(b->name) - 1);
    int uid = k_obj_new(OBJ_BLOCK, b);
#ifndef __3DS__
    rt_log("[mem] partition block '%s' %X bytes at %08X (uid %d)\n", b->name, size, addr, uid);
#endif
    RET(uid);
}
static void hle_FreePartitionMemory(RtCtx *c) {
    MemBlockObj *b = (MemBlockObj *)k_obj_get((int)A0, OBJ_BLOCK);
    if (!b) RET(SCE_ERR_UNKNOWN_UID);
    k_free(b->addr);
    k_obj_free((int)A0);
    free(b);
    RET(0);
}
static void hle_GetBlockHeadAddr(RtCtx *c) {
    MemBlockObj *b = (MemBlockObj *)k_obj_get((int)A0, OBJ_BLOCK);
    RET(b ? b->addr : SCE_ERR_UNKNOWN_UID);
}
static void hle_MaxFreeMemSize(RtCtx *c) { RET(k_max_free()); }
static void hle_TotalFreeMemSize(RtCtx *c) { RET(k_total_free()); }
static void hle_Zero(RtCtx *c) { RET(0); }
static void hle_One(RtCtx *c) { RET(1); }
static void hle_RotateThreadReadyQueue(RtCtx *c) {
    if (k_cur) {
        int prio = (int)A0 ? (int)A0 : k_cur->prio;
        if (prio == k_cur->prio) {
            k_cur->status = TS_READY;
            k_cur->ready_seq = ++g_seq;
            to_scheduler();
        }
    }
    RET(0);
}
static void hle_ChangeCurrentThreadAttr(RtCtx *c) {
    if (k_cur) k_cur->attr = (k_cur->attr & ~A0) | A1;
    RET(0);
}
static void hle_Printf(RtCtx *c) { rt_log("[guest printf] %s\n", A0 ? (const char *)rt_ptr(A0) : ""); RET(0); }

/* --- Kernel_Library / UtilsForUser ------------------------------------------ */
static void hle_Memset(RtCtx *c) { memset(rt_ptr(A0), (int)(A1 & 0xFF), A2); RET(A0); }
static void hle_Memcpy(RtCtx *c) { memmove(rt_ptr(A0), rt_ptr(A1), A2); RET(A0); }
static void hle_LibcClock(RtCtx *c) { RET((uint32_t)k_now); }
/* the guest's wall clock follows virtual time (rt_wall_time_us), so replays see the same dates */
static void hle_LibcTime(RtCtx *c) { uint32_t t = (uint32_t)(rt_wall_time_us() / 1000000u); if (A0) rt_w32(A0, t); RET(t); }
static void hle_LibcGettimeofday(RtCtx *c) {
    uint64_t us = rt_wall_time_us();
    if (A0) { rt_w32(A0, (uint32_t)(us / 1000000u)); rt_w32(A0 + 4, (uint32_t)(us % 1000000u)); }
    RET(0);
}

const HleEntry rt_hle_kernel[] = {
    {"sceKernelCreateThread", hle_CreateThread}, {"sceKernelStartThread", hle_StartThread},
    {"sceKernelExitThread", hle_ExitThread}, {"sceKernelExitDeleteThread", hle_ExitDeleteThread},
    {"sceKernelTerminateThread", hle_TerminateThread}, {"sceKernelTerminateDeleteThread", hle_TerminateDeleteThread},
    {"sceKernelDeleteThread", hle_DeleteThread}, {"sceKernelWaitThreadEnd", hle_WaitThreadEnd},
    {"sceKernelWaitThreadEndCB", hle_WaitThreadEnd},
    {"sceKernelGetThreadId", hle_GetThreadId}, {"sceKernelReferThreadStatus", hle_ReferThreadStatus},
    {"sceKernelChangeThreadPriority", hle_ChangeThreadPriority},
    {"sceKernelRotateThreadReadyQueue", hle_RotateThreadReadyQueue},
    {"sceKernelChangeCurrentThreadAttr", hle_ChangeCurrentThreadAttr},
    {"sceKernelDelayThread", hle_DelayThread}, {"sceKernelDelayThreadCB", hle_DelayThread},
    {"sceKernelSleepThread", hle_SleepThread}, {"sceKernelSleepThreadCB", hle_SleepThread},
    {"sceKernelWakeupThread", hle_WakeupThread}, {"sceKernelCancelWakeupThread", hle_CancelWakeupThread},
    {"sceKernelSuspendDispatchThread", hle_SuspendDispatchThread},
    {"sceKernelResumeDispatchThread", hle_ResumeDispatchThread},
    {"sceKernelCheckCallback", hle_CheckCallback}, {"sceKernelCreateCallback", hle_CreateCallback},
    {"sceKernelDeleteCallback", hle_DeleteCallback},
    {"sceKernelGetSystemTimeWide", hle_GetSystemTimeWide}, {"sceKernelGetSystemTimeLow", hle_GetSystemTimeLow},
    {"sceKernelCreateSema", hle_CreateSema}, {"sceKernelDeleteSema", hle_DeleteSema},
    {"sceKernelSignalSema", hle_SignalSema}, {"sceKernelWaitSema", hle_WaitSema},
    {"sceKernelWaitSemaCB", hle_WaitSema}, {"sceKernelPollSema", hle_PollSema},
    {"sceKernelReferSemaStatus", hle_ReferSemaStatus},
    {"sceKernelCreateEventFlag", hle_CreateEventFlag}, {"sceKernelDeleteEventFlag", hle_DeleteEventFlag},
    {"sceKernelSetEventFlag", hle_SetEventFlag}, {"sceKernelClearEventFlag", hle_ClearEventFlag},
    {"sceKernelWaitEventFlag", hle_WaitEventFlag}, {"sceKernelWaitEventFlagCB", hle_WaitEventFlag},
    {"sceKernelPollEventFlag", hle_PollEventFlag}, {"sceKernelReferEventFlagStatus", hle_ReferEventFlagStatus},
    {"sceKernelCreateFpl", hle_CreateFpl}, {"sceKernelDeleteFpl", hle_DeleteFpl},
    {"sceKernelAllocateFpl", hle_AllocateFpl}, {"sceKernelAllocateFplCB", hle_AllocateFpl},
    {"sceKernelTryAllocateFpl", hle_TryAllocateFpl}, {"sceKernelFreeFpl", hle_FreeFpl},
    {"sceKernelAllocPartitionMemory", hle_AllocPartitionMemory}, {"sceKernelFreePartitionMemory", hle_FreePartitionMemory},
    {"sceKernelGetBlockHeadAddr", hle_GetBlockHeadAddr}, {"sceKernelMaxFreeMemSize", hle_MaxFreeMemSize},
    {"sceKernelTotalFreeMemSize", hle_TotalFreeMemSize},
    {"sceKernelCreateLwMutex", hle_CreateLwMutex}, {"sceKernelDeleteLwMutex", hle_DeleteLwMutex},
    {"sceKernelCreateMsgPipe", hle_CreateMsgPipe}, {"sceKernelDeleteMsgPipe", hle_DeleteMsgPipe},
    {"sceKernelSendMsgPipe", hle_SendMsgPipe}, {"sceKernelSendMsgPipeCB", hle_SendMsgPipe},
    {"sceKernelTrySendMsgPipe", hle_TrySendMsgPipe},
    {"sceKernelReceiveMsgPipe", hle_ReceiveMsgPipe}, {"sceKernelReceiveMsgPipeCB", hle_ReceiveMsgPipe},
    {"sceKernelTryReceiveMsgPipe", hle_TryReceiveMsgPipe},
    {"sceKernelCancelMsgPipe", hle_CancelMsgPipe}, {"sceKernelReferMsgPipeStatus", hle_ReferMsgPipeStatus},
    {"sceKernelLockLwMutex", hle_LockLwMutex}, {"sceKernelLockLwMutexCB", hle_LockLwMutex},
    {"sceKernelTryLockLwMutex", hle_TryLockLwMutex}, {"sceKernelTryLockLwMutex_600", hle_TryLockLwMutex},
    {"sceKernelUnlockLwMutex", hle_UnlockLwMutex}, {"sceKernelReferLwMutexStatus", hle_ReferLwMutexStatus},
    {"sceKernelReferLwMutexStatusByID", hle_ReferLwMutexStatus},
    {"sceKernelSetCompiledSdkVersion370", hle_Zero}, {"sceKernelSetCompiledSdkVersion500_505", hle_Zero},
    {"sceKernelSetCompiledSdkVersion603_605", hle_Zero}, {"sceKernelSetCompiledSdkVersion600_602", hle_Zero},
    {"sceKernelSetCompilerVersion", hle_Zero}, {"sceKernelPrintf", hle_Printf},
    {"sceKernelCpuSuspendIntr", hle_CpuSuspendIntr}, {"sceKernelCpuResumeIntr", hle_CpuResumeIntr}, {"sceKernelIsCpuIntrEnable", hle_One},
    {"sceKernelMemset", hle_Memset}, {"sceKernelMemcpy", hle_Memcpy},
    {"sceKernelDcacheWritebackAll", hle_Zero}, {"sceKernelDcacheWritebackInvalidateAll", hle_Zero},
    {"sceKernelDcacheWritebackRange", hle_Zero}, {"sceKernelDcacheWritebackInvalidateRange", hle_Zero},
    {"sceKernelDcacheInvalidateRange", hle_Zero}, {"sceKernelIcacheInvalidateRange", hle_Zero},
    {"sceKernelIcacheInvalidateAll", hle_Zero}, {"sceKernelGetGPI", hle_Zero},
    {"sceKernelLibcClock", hle_LibcClock}, {"sceKernelLibcTime", hle_LibcTime},
    {"sceKernelLibcGettimeofday", hle_LibcGettimeofday},
    {NULL, NULL},
};
