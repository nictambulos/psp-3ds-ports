/* Disc and ms0 file I/O by a thread of their own (rt_read3ds.c) */
#pragma once
#include <stdint.h>
#include <stdio.h>
enum { JOB_DISC_READ = 0, JOB_FILE_WRITE = 1, JOB_FILE_READ = 2 };
typedef struct {
    int op;
    int need_seek;
    FILE *fp;
    uint64_t off;
    uint8_t *dst;
    const uint8_t *src;
    uint32_t len, got;
    volatile int busy;
} Job;
void reader_start(const char *path);
int reader_on(void);
Job *job_read(uint64_t off, uint8_t *dst, uint32_t len);
Job *job_write(FILE *fp, uint64_t off, int need_seek, const uint8_t *src, uint32_t len);
Job *job_fread(FILE *fp, uint64_t off, int need_seek, uint8_t *dst, uint32_t len);
void job_wait(Job *j);
void reader_report(void);
