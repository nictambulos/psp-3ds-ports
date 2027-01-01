#ifdef __3DS__
/* A 256 KB read takes the card 50 ms and more. A thread does it, and the game goes on meanwhile, as on the PSP. */
#include <3ds.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include "rt_read3ds.h"
#define NJOB 16
static struct { Job job[NJOB]; volatile uint32_t in, out; int fd; LightEvent go, done; Thread th; uint32_t n, slowest; } B = { .fd = -1 };
static void reader(void *arg) {
    (void)arg;
    for (;;) {
        while (B.out == B.in) LightEvent_Wait(&B.go);
        __dmb();
        Job *j = &B.job[B.out % NJOB];
        const uint64_t t0 = svcGetSystemTick();
        uint32_t got = 0;
        if (j->op == JOB_DISC_READ) {
            for (int tries = 0; got < j->len && tries < 5;) {
                const int n = lseek(B.fd, (off_t)(j->off + got), SEEK_SET) < 0 ? -1 : (int)read(B.fd, j->dst + got, j->len - got);
                if (n > 0) got += (uint32_t)n; else { tries++; svcSleepThread(20000000); }
            }
        } else if (j->op == JOB_FILE_WRITE && j->fp) {
            if (j->need_seek) fseek(j->fp, (long)j->off, SEEK_SET);
            got = (uint32_t)fwrite(j->src, 1, j->len, j->fp);
        } else if (j->op == JOB_FILE_READ && j->fp) {
            if (j->need_seek) fseek(j->fp, (long)j->off, SEEK_SET);
            got = (uint32_t)fread(j->dst, 1, j->len, j->fp);
        }
        const uint32_t ms = (uint32_t)((svcGetSystemTick() - t0) / 268112);
        if (ms > B.slowest) B.slowest = ms;
        j->got = got;
        __dmb();
        j->busy = 0;
        B.out++;
        LightEvent_Signal(&B.done);
    }
}
void reader_start(const char *path) {
    int32_t prio = 0x30;
    if ((B.fd = open(path, O_RDONLY)) < 0) return;
    LightEvent_Init(&B.go, RESET_ONESHOT);
    LightEvent_Init(&B.done, RESET_ONESHOT);
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (!(B.th = threadCreate(reader, NULL, 8 << 10, prio - 1, -2, true))) { close(B.fd); B.fd = -1; }
    printf("[io] lecturas en segundo plano: %s\n", B.th ? "si" : "no");
}
void job_wait(Job *j) { while (j->busy) LightEvent_Wait(&B.done); }
static Job *job_submit(int op, FILE *fp, uint64_t off, int need_seek, uint8_t *dst, const uint8_t *src, uint32_t len) {
    Job *j = &B.job[B.in % NJOB];
    job_wait(j);
    j->op = op; j->need_seek = need_seek; j->fp = fp;
    j->off = off; j->dst = dst; j->src = src; j->len = len; j->got = 0; j->busy = 1;
    __dmb();
    B.in++; B.n++;
    LightEvent_Signal(&B.go);
    return j;
}
Job *job_read(uint64_t off, uint8_t *dst, uint32_t len) {
    return job_submit(JOB_DISC_READ, NULL, off, 0, dst, NULL, len);
}
Job *job_write(FILE *fp, uint64_t off, int need_seek, const uint8_t *src, uint32_t len) {
    return job_submit(JOB_FILE_WRITE, fp, off, need_seek, NULL, src, len);
}
Job *job_fread(FILE *fp, uint64_t off, int need_seek, uint8_t *dst, uint32_t len) {
    return job_submit(JOB_FILE_READ, fp, off, need_seek, dst, NULL, len);
}
int reader_on(void) { return B.th != NULL; }
void reader_report(void) { printf("[io] en segundo plano: %lu lecturas, la mas lenta %lu ms\n", (unsigned long)B.n, (unsigned long)B.slowest); }
#endif
