/* File I/O: the user's disc image (CHD via libchdr, or a plain ISO), ISO 9660, and the
 * IoFileMgrForUser / sceUmdUser HLE functions.
 *
 * Devices: disc0:/umd0:/umd1: read from the disc (including "sce_lbn0x<lba>_size0x<n>"
 * raw-sector paths); ms0: maps to a local folder (--ms0). Asynchronous calls complete
 * immediately; PollAsync/WaitAsync return the stored result, as on PPSSPP.
 *
 * PGD-encrypted files (Ghost of Sparta's disc check, amctrl.prx DRM) follow PPSSPP's sceIo: the game
 * passes its key with sceIoIoctl 0x04100001, after which reads and seeks see the decrypted data.
 * The KIRK/amctrl code is PPSSPP's ext/libkirk, downloaded at configure time (CMakeLists.txt). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define mkdir_host(p) _mkdir(p)
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#include <sys/stat.h>
#include <time.h>
#define mkdir_host(p) mkdir(p, 0755)
#define fseek64 fseeko
#define ftell64 ftello
#endif

#include <libchdr/chd.h>

#include "amctrl.h"  /* PPSSPP ext/libkirk: pgd_open, pgd_decrypt_block */
#include "rt_kernel.h"
#ifdef __3DS__
#include "rt_read3ds.h"
#endif
#include "rt_frames.h"

#define SECTOR 2048u
#define MAX_FD 64

/* --- disc image --------------------------------------------------------------- */
static FILE *g_iso;
static chd_file *g_chd;
static uint32_t g_hunk_bytes, g_cached_hunk = UINT32_MAX;
static uint8_t *g_hunk;
static uint64_t g_disc_size;
static char g_ms0[512] = "ms0";

int rt_io_open_disc(const char *path) {
    size_t n = strlen(path);
    if (n > 4 && (!strcmp(path + n - 4, ".chd") || !strcmp(path + n - 4, ".CHD"))) {
        chd_error err = chd_open(path, CHD_OPEN_READ, NULL, &g_chd);
        if (err != CHDERR_NONE) { fprintf(stderr, "rt: cannot open CHD %s (%s)\n", path, chd_error_string(err)); return 0; }
        const chd_header *h = chd_get_header(g_chd);
        g_hunk_bytes = h->hunkbytes;
        g_hunk = (uint8_t *)malloc(g_hunk_bytes);
        g_disc_size = h->logicalbytes;
    } else {
        g_iso = fopen(path, "rb");
        if (!g_iso) { fprintf(stderr, "rt: cannot open disc image %s\n", path); return 0; }
        setvbuf(g_iso, NULL, _IOFBF, 65536);
        fseek64(g_iso, 0, SEEK_END);
        g_disc_size = (uint64_t)ftell64(g_iso);
#ifdef __3DS__
        reader_start(path);
#endif
    }
    rt_log("[io] disc image %s: %.1f MB%s\n", path, (double)g_disc_size / (1 << 20), g_chd ? " (CHD)" : "");
    return 1;
}

void rt_io_set_ms0(const char *dir) { strncpy(g_ms0, dir, sizeof(g_ms0) - 1); }
const char *rt_io_ms0(void) { return g_ms0; }

static uint64_t host_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

static uint32_t disc_read_raw(uint64_t off, uint8_t *dst, uint32_t len);


/* Reads from the image. The game waits for nothing while the host reads, so a slow read
 * (an external drive waking up, say) is a stall in the window: those are logged. */
static uint32_t disc_read(uint64_t off, uint8_t *dst, uint32_t len) {
    uint64_t t0 = host_ms(), u0 = rt_frames_host_us();
    uint32_t got = disc_read_raw(off, dst, len);
    uint64_t ms = host_ms() - t0;
    rt_perf_us[RT_PERF_IO] += rt_frames_host_us() - u0;
    if (ms >= 250) rt_log("[io] slow disc read: %u bytes at sector 0x%llx took %llu ms of host time\n", len,
                         (unsigned long long)(off / SECTOR), (unsigned long long)ms);
    return got;
}

/* 8 x 32 KB (256 KB) aligned LRU cache for small synchronous ISO reads: avoids repeated
 * FAT32 seeks on Old 3DS SDMC during ISO lookups, kjfs directory scans, and headers. */
#define ISO_CACHE_SLOTS 8
#define ISO_CACHE_BLK   32768u
static struct {
    uint64_t blk;
    uint32_t age;
    uint32_t valid_len;
    uint8_t *data;
} g_iso_cache[ISO_CACHE_SLOTS];
static uint32_t g_iso_cache_tick;

static uint32_t disc_read_raw(uint64_t off, uint8_t *dst, uint32_t len) {
    if (off >= g_disc_size) return 0;
    if (off + len > g_disc_size) len = (uint32_t)(g_disc_size - off);
    if (g_iso) {
        if (len <= ISO_CACHE_BLK) {
            uint32_t done = 0;
            while (done < len) {
                uint64_t cur = off + done;
                uint64_t blk = cur & ~(uint64_t)(ISO_CACHE_BLK - 1);
                uint32_t in = (uint32_t)(cur - blk);
                uint32_t take = ISO_CACHE_BLK - in;
                if (take > len - done) take = len - done;
                int hit = -1, victim = 0;
                uint32_t best_age = UINT32_MAX;
                for (int i = 0; i < ISO_CACHE_SLOTS; i++) {
                    if (g_iso_cache[i].data && g_iso_cache[i].blk == blk && g_iso_cache[i].valid_len > 0) {
                        hit = i;
                        break;
                    }
                    if (!g_iso_cache[i].data || g_iso_cache[i].age < best_age) {
                        best_age = g_iso_cache[i].data ? g_iso_cache[i].age : 0;
                        victim = i;
                    }
                }
                if (hit < 0) {
                    hit = victim;
                    if (!g_iso_cache[hit].data) g_iso_cache[hit].data = (uint8_t *)malloc(ISO_CACHE_BLK);
                    if (!g_iso_cache[hit].data) {
                        fseek64(g_iso, (int64_t)off, SEEK_SET);
                        return (uint32_t)fread(dst, 1, len, g_iso);
                    }
                    uint32_t want = ISO_CACHE_BLK;
                    if (blk + want > g_disc_size) want = (uint32_t)(g_disc_size - blk);
                    fseek64(g_iso, (int64_t)blk, SEEK_SET);
                    g_iso_cache[hit].valid_len = (uint32_t)fread(g_iso_cache[hit].data, 1, want, g_iso);
                    g_iso_cache[hit].blk = blk;
                }
                g_iso_cache[hit].age = ++g_iso_cache_tick;
                if (in >= g_iso_cache[hit].valid_len) break;
                if (in + take > g_iso_cache[hit].valid_len) take = g_iso_cache[hit].valid_len - in;
                memcpy(dst + done, g_iso_cache[hit].data + in, take);
                done += take;
            }
            return done;
        }
        fseek64(g_iso, (int64_t)off, SEEK_SET);
        return (uint32_t)fread(dst, 1, len, g_iso);
    }
    if (!g_chd) return 0;
    uint32_t done = 0;
    while (done < len) {
        uint32_t hunk = (uint32_t)((off + done) / g_hunk_bytes), in = (uint32_t)((off + done) % g_hunk_bytes);
        if (hunk != g_cached_hunk) {
            if (chd_read(g_chd, hunk, g_hunk) != CHDERR_NONE) break;
            g_cached_hunk = hunk;
        }
        uint32_t n = g_hunk_bytes - in < len - done ? g_hunk_bytes - in : len - done;
        memcpy(dst + done, g_hunk + in, n);
        done += n;
    }
    return done;
}

/* --- ISO 9660 ----------------------------------------------------------------- */
typedef struct { uint32_t lba, size; int is_dir; char name[256]; } IsoEntry;

static int iso_root(IsoEntry *root) {
    uint8_t pvd[SECTOR];
    if (disc_read(16ull * SECTOR, pvd, SECTOR) != SECTOR || memcmp(pvd + 1, "CD001", 5)) return 0;
    const uint8_t *r = pvd + 156;
    memcpy(&root->lba, r + 2, 4);
    memcpy(&root->size, r + 10, 4);
    root->is_dir = 1;
    strcpy(root->name, "");
    return 1;
}

/* Calls fn for every entry of a directory; stops early when fn returns nonzero. */
static int iso_list(const IsoEntry *dir, int (*fn)(const IsoEntry *, void *), void *arg) {
    uint8_t *buf = (uint8_t *)malloc(dir->size ? dir->size : SECTOR);
    uint32_t n = disc_read((uint64_t)dir->lba * SECTOR, buf, dir->size);
    int stop = 0;
    for (uint32_t pos = 0; pos < n && !stop;) {
        uint8_t len = buf[pos];
        if (len == 0) { pos = (pos / SECTOR + 1) * SECTOR; continue; }
        const uint8_t *r = buf + pos;
        uint8_t nlen = r[32];
        if (!(nlen == 1 && (r[33] == 0 || r[33] == 1))) {
            IsoEntry e;
            memcpy(&e.lba, r + 2, 4);
            memcpy(&e.size, r + 10, 4);
            e.is_dir = (r[25] & 2) != 0;
            memcpy(e.name, r + 33, nlen);
            e.name[nlen] = 0;
            char *semi = strchr(e.name, ';');
            if (semi) *semi = 0;
            stop = fn(&e, arg);
        }
        pos += len;
    }
    free(buf);
    return stop;
}

typedef struct { const char *want; IsoEntry found; int ok; } FindArg;
static int find_cb(const IsoEntry *e, void *p) {
    FindArg *f = (FindArg *)p;
#ifdef _WIN32
    if (!_stricmp(e->name, f->want)) { f->found = *e; f->ok = 1; return 1; }
#else
    if (!strcasecmp(e->name, f->want)) { f->found = *e; f->ok = 1; return 1; }
#endif
    return 0;
}

/* path: components below the disc root, '/'-separated, already normalized */
static int iso_lookup(const char *path, IsoEntry *out) {
    IsoEntry cur;
    if (!iso_root(&cur)) return 0;
    char tmp[512];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = 0;
    for (char *tok = strtok(tmp, "/"); tok; tok = strtok(NULL, "/")) {
        if (!cur.is_dir) return 0;
        FindArg f = { tok, {0}, 0 };
        iso_list(&cur, find_cb, &f);
        if (!f.ok) return 0;
        cur = f.found;
    }
    *out = cur;
    return 1;
}

/* --- paths -------------------------------------------------------------------- */
static char g_cwd[512] = "disc0:/";
enum { DEV_NONE, DEV_DISC, DEV_MS0 };

/* Splits "dev:/a/b" (or a cwd-relative path) into a device and a normalized path below it. */
static int resolve(const char *in, char *out, size_t outsz) {
    char full[1024];
    if (strchr(in, ':')) snprintf(full, sizeof(full), "%s", in);
    else snprintf(full, sizeof(full), "%s/%s", g_cwd, in);
    char *colon = strchr(full, ':');
    *colon = 0;
    const char *dev = full, *rest = colon + 1;
    int kind = !strncmp(dev, "disc", 4) || !strncmp(dev, "umd", 3) ? DEV_DISC : !strncmp(dev, "ms", 2) || !strncmp(dev, "ef", 2) ? DEV_MS0 : DEV_NONE;
    /* normalize: collapse separators, resolve "." and ".." */
    char parts[64][128];
    int np = 0;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", rest);
    for (char *p = tmp; *p; p++) if (*p == '\\') *p = '/';
    for (char *tok = strtok(tmp, "/"); tok && np < 64; tok = strtok(NULL, "/")) {
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) { if (np) np--; continue; }
        snprintf(parts[np++], sizeof(parts[0]), "%s", tok);
    }
    out[0] = 0;
    for (int i = 0; i < np; i++) {
        strncat(out, parts[i], outsz - strlen(out) - 1);
        if (i + 1 < np) strncat(out, "/", outsz - strlen(out) - 1);
    }
    return kind;
}

static int parse_lbn(const char *path, uint32_t *lba, uint32_t *size) {
    const char *p = strstr(path, "sce_lbn");
    if (!p) return 0;
    unsigned a = 0, b = 0;
    if (sscanf(p, "sce_lbn0x%x_size0x%x", &a, &b) != 2 && sscanf(p, "sce_lbn%x_size%x", &a, &b) != 2) return 0;
    *lba = a; *size = b;
    return 1;
}

static int print_entry_cb(const IsoEntry *e, void *p) {
    (void)p;
    printf("  %-24s %s lbn 0x%05x size 0x%08x (%u bytes)\n", e->name, e->is_dir ? "dir " : "file", e->lba, e->size, e->size);
    return 0;
}

/* Copies a file from the disc to the host (--extract, for checking decoders against other tools).
 * Takes a path or an sce_lbn0x..._size0x... name; a directory is listed with its files' sectors. */
int rt_io_extract(const char *disc_path, const char *out) {
    char rel[512];
    IsoEntry e;
    memset(&e, 0, sizeof(e));
    if (resolve(disc_path, rel, sizeof(rel)) != DEV_DISC) e.is_dir = 2;
    else if (!parse_lbn(rel, &e.lba, &e.size) && !iso_lookup(rel, &e)) e.is_dir = 2;
    if (e.is_dir == 1) {
        printf("[io] %s:\n", disc_path);
        iso_list(&e, print_entry_cb, NULL);
        return 1;
    }
    if (e.is_dir) {
        fprintf(stderr, "rt: %s not found on the disc\n", disc_path);
        return 0;
    }
    uint8_t *buf = (uint8_t *)malloc(e.size ? e.size : 1);
    uint32_t got = disc_read((uint64_t)e.lba * SECTOR, buf, e.size);
    FILE *f = fopen(out, "wb");
    int ok = f && got == e.size && fwrite(buf, 1, got, f) == got;
    if (f) fclose(f);
    free(buf);
    if (ok) printf("[io] extracted %s (%u bytes) to %s\n", disc_path, got, out);
    else fprintf(stderr, "rt: cannot extract %s to %s\n", disc_path, out);
    return ok;
}

/* --- file descriptors ----------------------------------------------------------- */
typedef struct {
    int used, is_dir, close_pending;
    uint32_t lba;
    uint64_t size, pos, host_pos;
    FILE *host;
    int host_dirty;
    int has_async;
    int64_t async_result;
#ifdef __3DS__
    Job *job;             /* the read under way */
#endif
    IsoEntry *ents;
    int nents, dirpos;
    PGD_DESC *pgd;        /* set by sceIoIoctl 0x04100001: reads and seeks see the decrypted data */
    uint32_t pgd_offset;  /* where the PGD header starts (0x90 in an EDAT file) */
    char path[256];
} Fd;
static Fd g_fd[MAX_FD];

static int fd_alloc(void) {
    for (int i = 3; i < MAX_FD; i++) if (!g_fd[i].used) { memset(&g_fd[i], 0, sizeof(Fd)); g_fd[i].used = 1; return i; }
    return -1;
}
static Fd *fd_get(uint32_t fd) { return fd < MAX_FD && g_fd[fd].used ? &g_fd[fd] : NULL; }
static void fd_free(int fd) {
    Fd *f = &g_fd[fd];
#ifdef __3DS__
    if (f->job) job_wait(f->job);
#endif
    if (f->host) fclose(f->host);
    if (f->pgd) pgd_close(f->pgd);
    free(f->ents);
    memset(f, 0, sizeof(*f));
}

static void host_path(const char *rel, char *out, size_t n) { snprintf(out, n, "%s/%s", g_ms0, rel); }

/* Peace Walker Data Install writes exact byte-for-byte copies of ISO archives (BGM.PDT,
 * VOICEBF.PDT, VOICERT.PDT, VOICEPS.PDT, BRIEFING.DAT, STAGEDAT.PDT, VOICE.PDT, WMP*.PDT,
 * VEP*.PDT) under ms0:/PSP/SAVEDATA/ULES01372* /. Serving missing read-only copies straight
 * from disc0:/PSP_GAME/USRDIR/ gives the full Data Install experience (codec voices, zero
 * install prompts) with 0 MB wasted on the SD card. */
static int ms0_to_disc_fallback(const char *rel, IsoEntry *out) {
    const char *fname = NULL;
    char disc_rel[256];
    if (!strncasecmp(rel, "PSP/SAVEDATA/ULES01372DAT/", 26)) {
        fname = rel + 26;
        if (strchr(fname, '/') || !strncasecmp(fname, "TEMP", 4) || !strcasecmp(fname, "DATA0000.SYS") ||
            !strcasecmp(fname, "PARAM.SFO") || !strcasecmp(fname, "ICON0.PNG") || !strcasecmp(fname, "PIC1.PNG"))
            return 0;
        snprintf(disc_rel, sizeof(disc_rel), "PSP_GAME/USRDIR/%s", fname);
        return iso_lookup(disc_rel, out) && !out->is_dir;
    }
    if (!strncasecmp(rel, "PSP/SAVEDATA/ULES01372DLC", 25)) {
        const char *slash = strchr(rel + 25, '/');
        if (!slash) return 0;
        fname = slash + 1;
        if (strchr(fname, '/') || !strncasecmp(fname, "TEMP", 4) || !strcasecmp(fname, "DATA0000.SYS") ||
            !strcasecmp(fname, "TDLSFILE.SYS") || !strcasecmp(fname, "PARAM.SFO") ||
            !strcasecmp(fname, "ICON0.PNG") || !strcasecmp(fname, "PIC1.PNG"))
            return 0;
        snprintf(disc_rel, sizeof(disc_rel), "PSP_GAME/USRDIR/dlc/%s", fname);
        return iso_lookup(disc_rel, out) && !out->is_dir;
    }
    return 0;
}

/* Returns fd (>= 3) or a negative PSP error */
static int32_t io_open(const char *path, uint32_t flags) {
    char rel[512];
    int dev = resolve(path, rel, sizeof(rel));
    int fd = fd_alloc();
    if (fd < 0) return (int32_t)0x80020320u;  /* too many open files */
    Fd *f = &g_fd[fd];
    snprintf(f->path, sizeof(f->path), "%s", path);
    if (dev == DEV_DISC) {
        uint32_t lba, size;
        IsoEntry e;
        if (parse_lbn(rel, &lba, &size)) { f->lba = lba; f->size = size; }
        else if (iso_lookup(rel, &e) && !e.is_dir) { f->lba = e.lba; f->size = e.size; }
        else { fd_free(fd); return (int32_t)SCE_ERR_FILE_NOT_FOUND; }
        return fd;
    }
    if (dev == DEV_MS0) {
#if defined(__3DS__) && defined(RT_PRX_LOADER)
        {
            extern int rt_cfg_skip_dlc;
            if (rt_cfg_skip_dlc && strstr(rel, "ULES01372DLC")) {
                fd_free(fd);
                return (int32_t)SCE_ERR_FILE_NOT_FOUND;
            }
        }
#endif
        const int creating = (flags & (0x0100u | 0x0200u | 0x0400u)) != 0;
        if (!creating && !(flags & 0x0002u)) {
            IsoEntry e;
            if (ms0_to_disc_fallback(rel, &e)) {
                f->lba = e.lba;
                f->size = e.size;
                return fd;
            }
        }
        char hp[1024];
        host_path(rel, hp, sizeof(hp));
        const char *mode = (flags & 0x0200) ? ((flags & 0x0002) ? "w+b" : "wb") : (flags & 0x0002) ? "r+b" : "rb";
        f->host = fopen(hp, mode);
        if (!f->host && (flags & 0x0200)) f->host = fopen(hp, "w+b");
        if (!f->host) { fd_free(fd); return (int32_t)SCE_ERR_FILE_NOT_FOUND; }
        setvbuf(f->host, NULL, _IOFBF, 65536);
        fseek(f->host, 0, SEEK_END);
        f->size = (uint64_t)ftell(f->host);
        if (flags & 0x0100) { f->pos = f->size; f->host_pos = f->size; }  /* append */
        else { fseek(f->host, 0, SEEK_SET); f->pos = 0; f->host_pos = 0; }
        f->host_dirty = 0;
        return fd;
    }
    fd_free(fd);
    return (int32_t)SCE_ERR_FILE_NOT_FOUND;
}

/* Reads the file's stored bytes at pos (no decryption, the position is left alone). */
static uint32_t fd_read_raw(Fd *f, uint64_t pos, uint8_t *dst, uint32_t len) {
    if (pos >= f->size) return 0;
    if (pos + len > f->size) len = (uint32_t)(f->size - pos);
    if (f->host) {
#ifdef __3DS__
        if (f->job) { job_wait(f->job); f->job = NULL; }
#endif
        if (f->host_dirty || f->host_pos != pos) fseek(f->host, (long)pos, SEEK_SET);
        uint32_t got = (uint32_t)fread(dst, 1, len, f->host);
        f->host_pos = pos + got;
        f->host_dirty = 0;
        return got;
    }
    return disc_read((uint64_t)f->lba * SECTOR + pos, dst, len);
}

uint8_t *rt_io_read_fd_buf(int fd, size_t *out_size, char *out_name, size_t name_cap) {
    Fd *f = fd_get((uint32_t)fd);
    if (!f || f->is_dir || f->size > (32u << 20)) return NULL;
    if (out_name && name_cap) { strncpy(out_name, f->path, name_cap - 1); out_name[name_cap - 1] = 0; }
    size_t sz = (size_t)f->size;
    uint8_t *buf = (uint8_t *)malloc(sz ? sz : 1);
    if (!buf) return NULL;
    uint32_t got = fd_read_raw(f, 0, buf, (uint32_t)sz);
    if (out_size) *out_size = got;
    return buf;
}

uint8_t *rt_io_read_path_buf(const char *path, size_t *out_size) {
    int32_t fd = io_open(path, 0);
    if (fd < 0) return NULL;
    uint8_t *buf = rt_io_read_fd_buf(fd, out_size, NULL, 0);
    fd_free(fd);
    return buf;
}

/* --- PGD (amctrl.prx DRM) ------------------------------------------------------------ */
#define PGD_ERR_INVALID_HEADER 0x80510204u
static KirkState g_kirk;
static int g_kirk_ready;
static uint64_t g_pgd_opens, g_pgd_blocks;

static KirkState *kirk(void) {
    if (!g_kirk_ready) { kirk_init(&g_kirk); g_kirk_ready = 1; }
    return &g_kirk;
}

/* Like PPSSPP's npdrmRead, block by block through the descriptor's one-block cache; reads stop
 * at the end of the data (PPSSPP only caps one read at the data size). */
static int64_t pgd_read(Fd *f, uint8_t *dst, uint32_t len) {
    PGD_DESC *p = f->pgd;
    if (p->file_offset >= p->data_size) return 0;
    if (len > p->data_size - p->file_offset) len = p->data_size - p->file_offset;
    for (uint32_t done = 0; done < len;) {
        uint32_t block = p->file_offset / p->block_size, off = p->file_offset % p->block_size;
        if (p->current_block != block) {
            memset(p->block_buf, 0, p->block_size);
            fd_read_raw(f, (uint64_t)p->data_offset + (uint64_t)block * p->block_size, p->block_buf, p->block_size);
            pgd_decrypt_block(kirk(), p, (int)block);
            p->current_block = block;
            g_pgd_blocks++;
        }
        uint32_t n = p->block_size - off < len - done ? p->block_size - off : len - done;
        memcpy(dst + done, p->block_buf + off, n);
        done += n;
        p->file_offset += n;
    }
    return len;
}

static int32_t pgd_ioctl(Fd *f, int fd, uint32_t cmd, uint32_t in, uint32_t inlen) {
    if (cmd == 0x04100002) { f->pgd_offset = in; return 0; }  /* header offset (sceNpDrmEdataSetupKey) */
    if (cmd == 0x04100010) return f->pgd ? (int32_t)f->pgd->data_size : (int32_t)f->size;  /* data size */
    /* 0x04100001: open with the game's 16-byte key, or with none (the key then comes from the header) */
    uint8_t hdr[0x90], key[16];
    memset(hdr, 0, sizeof(hdr));
    int have_key = in && inlen == 16;
    if (have_key) memcpy(key, rt_ptr(in), 16);
    fd_read_raw(f, f->pgd_offset, hdr, sizeof(hdr));
    if (f->pgd) { pgd_close(f->pgd); f->pgd = NULL; }
    f->pgd = pgd_open(kirk(), hdr, 2, have_key ? key : NULL);
    if (!f->pgd) {
        f->pgd_offset = 0;
        f->pos = 0;
        if (!memcmp(hdr, "\0PGD", 4)) {
            rt_log("[io] PGD fd %d \"%s\": the header does not match the key\n", fd, f->path);
            return (int32_t)PGD_ERR_INVALID_HEADER;
        }
        rt_log("[io] PGD fd %d \"%s\": not encrypted, read as is\n", fd, f->path);
        return 0;
    }
    f->pgd->data_offset += f->pgd_offset;
    g_pgd_opens++;
    if (g_pgd_opens <= 8 || (g_pgd_opens & (g_pgd_opens - 1)) == 0)
        rt_log("[io] PGD fd %d \"%s\": %u bytes in blocks of %u, DRM type %u, key index %u, %s key (open #%llu)\n", fd,
               f->path, f->pgd->data_size, f->pgd->block_size, f->pgd->drm_type, f->pgd->key_index,
               have_key ? "the game's" : "the header's", (unsigned long long)g_pgd_opens);
    return 0;
}

static int64_t io_read(Fd *f, uint32_t buf, uint32_t len) {
    if (f->is_dir) return (int32_t)SCE_ERR_BADF;
    if (f->pgd) return pgd_read(f, rt_ptr(buf), len);
    uint32_t got = fd_read_raw(f, f->pos, rt_ptr(buf), len);
    f->pos += got;
    return got;
}

static int64_t io_seek(Fd *f, int64_t off, uint32_t whence) {
#ifdef __3DS__
    if (f->job) { job_wait(f->job); f->job = NULL; }
#endif
    if (f->pgd) {  /* positions in the decrypted data, which a seek may not pass (PPSSPP's npdrmLseek) */
        int64_t base = whence == 1 ? (int64_t)f->pgd->file_offset : whence == 2 ? (int64_t)f->pgd->data_size : 0;
        if (base + off < 0 || base + off > (int64_t)f->pgd->data_size) return (int32_t)0x80010016u;
        f->pgd->file_offset = (uint32_t)(base + off);
        return base + off;
    }
    int64_t base = whence == 1 ? (int64_t)f->pos : whence == 2 ? (int64_t)f->size : 0;
    if (base + off < 0) return (int32_t)0x80010016u;  /* EINVAL */
    f->pos = (uint64_t)(base + off);
    return (int64_t)f->pos;
}

/* --- IoFileMgrForUser ------------------------------------------------------------- */
static uint64_t g_opens, g_reads, g_read_bytes;

static void hle_IoOpen(RtCtx *c) {
    const char *path = A0 ? (const char *)rt_ptr(A0) : "";
    int32_t fd = io_open(path, A1);
    g_opens++;
    if (fd >= 0) rt_log("[io] open \"%s\" -> fd %d (%llu bytes)\n", path, fd, (unsigned long long)g_fd[fd].size);
    else rt_log("[io] open \"%s\" -> not found\n", path);
    RET((uint32_t)fd);
}
static void hle_IoOpenAsync(RtCtx *c) {
    const char *path = A0 ? (const char *)rt_ptr(A0) : "";
    int32_t r = io_open(path, A1);
    g_opens++;
    int fd = r;
    if (r < 0) {  /* like the PSP, hand out a descriptor that reports the error */
        fd = fd_alloc();
        if (fd < 0) RET(0x80020320u);
        g_fd[fd].close_pending = 1;
        rt_log("[io] open async \"%s\" -> not found (fd %d)\n", path, fd);
    } else {
        rt_log("[io] open async \"%s\" -> fd %d (%llu bytes)\n", path, fd, (unsigned long long)g_fd[fd].size);
    }
    g_fd[fd].has_async = 1;
    g_fd[fd].async_result = r < 0 ? r : fd;
    RET((uint32_t)fd);
}
static void hle_IoClose(RtCtx *c) {
    if (!fd_get(A0)) RET(SCE_ERR_BADF);
    fd_free((int)A0);
    RET(0);
}
static void hle_IoCloseAsync(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
#ifdef __3DS__
    if (f->job) { job_wait(f->job); f->job = NULL; }
#endif
    f->has_async = 1; f->async_result = 0; f->close_pending = 1;
    RET(0);
}
static void hle_IoRead(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
#ifdef __3DS__
    if (reader_on() && !f->is_dir && !f->pgd && A2 >= 8192 && f->pos < f->size) {
        const uint32_t n = A2 < f->size - f->pos ? A2 : (uint32_t)(f->size - f->pos), fd = A0;
        if (f->job) { job_wait(f->job); f->job = NULL; }
        Job *j;
        if (f->host) {
            int need_seek = f->host_dirty || f->host_pos != f->pos;
            j = job_fread(f->host, f->pos, need_seek, rt_ptr(A1), n);
            f->host_pos = f->pos + n;
            f->host_dirty = 0;
        } else {
            j = job_read((uint64_t)f->lba * SECTOR + f->pos, rt_ptr(A1), n);
        }
        f->pos += n;
        f->job = j;
        while (j->busy) if (k_wait(WT_IO, 0, 1000) < 0) job_wait(j);  /* the game's other threads run */
        if ((f = fd_get(fd)) && f->job == j) {
            if (f->host && j->got < n) f->host_pos -= (n - j->got);
            f->job = NULL;
        }
        g_reads++; g_read_bytes += j->got;
        RET(j->got);
    }
#endif
    int64_t r = io_read(f, A1, A2);
    g_reads++; if (r > 0) g_read_bytes += (uint64_t)r;
    RET((uint32_t)r);
}
static void hle_IoReadAsync(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
#ifdef __3DS__
    if (reader_on() && !f->is_dir && !f->pgd && f->pos < f->size && A2) {
        const uint32_t n = A2 < f->size - f->pos ? A2 : (uint32_t)(f->size - f->pos);
        if (f->job) { job_wait(f->job); f->job = NULL; }
        if (f->host) {
            int need_seek = f->host_dirty || f->host_pos != f->pos;
            f->job = job_fread(f->host, f->pos, need_seek, rt_ptr(A1), n);
            f->host_pos = f->pos + n;
            f->host_dirty = 0;
        } else {
            f->job = job_read((uint64_t)f->lba * SECTOR + f->pos, rt_ptr(A1), n);
        }
        f->pos += n;
        f->async_result = n;
        f->has_async = 1;
        g_reads++; g_read_bytes += n;
        RET(0);
    }
#endif
    f->async_result = io_read(f, A1, A2);
    f->has_async = 1;
    g_reads++; if (f->async_result > 0) g_read_bytes += (uint64_t)f->async_result;
    RET(0);
}
static void hle_IoWrite(RtCtx *c) {
    if (A0 == 1 || A0 == 2) {
        fwrite(rt_ptr(A1), 1, A2, stdout);
        RET(A2);
    }
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
    if (!f->host) RET(0x8001000Du);  /* read-only medium */
#ifdef __3DS__
    if (f->job) { job_wait(f->job); f->job = NULL; }
    if (reader_on() && A2 >= 8192) {
        const uint32_t n = A2, fd = A0;
        int need_seek = (!f->host_dirty) || (f->host_pos != f->pos);
        Job *j = job_write(f->host, f->pos, need_seek, rt_ptr(A1), n);
        f->pos += n;
        f->host_pos = f->pos;
        f->host_dirty = 1;
        if (f->pos > f->size) f->size = f->pos;
        f->job = j;
        while (j->busy) if (k_wait(WT_IO, 0, 1000) < 0) job_wait(j);
        if ((f = fd_get(fd)) && f->job == j) f->job = NULL;
        RET(j->got);
    }
#endif
    if (!f->host_dirty || f->host_pos != f->pos) fseek(f->host, (long)f->pos, SEEK_SET);
    uint32_t n = (uint32_t)fwrite(rt_ptr(A1), 1, A2, f->host);
    f->pos += n;
    f->host_pos = f->pos;
    f->host_dirty = 1;
    if (f->pos > f->size) f->size = f->pos;
    RET(n);
}
static void hle_IoWriteAsync(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
#ifdef __3DS__
    if (reader_on() && f->host && A2) {
        const uint32_t n = A2;
        if (f->job) { job_wait(f->job); f->job = NULL; }
        int need_seek = (!f->host_dirty) || (f->host_pos != f->pos);
        f->job = job_write(f->host, f->pos, need_seek, rt_ptr(A1), n);
        f->pos += n;
        f->host_pos = f->pos;
        f->host_dirty = 1;
        if (f->pos > f->size) f->size = f->pos;
        f->async_result = n;
        f->has_async = 1;
        RET(0);
    }
#endif
    hle_IoWrite(c);
    f->has_async = 1;
    f->async_result = (int32_t)c->r[2];
    RET(0);
}
static void hle_IoLseek(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET64((int64_t)(int32_t)SCE_ERR_BADF);
    int64_t off = (int64_t)(((uint64_t)A3 << 32) | A2);
    RET64(io_seek(f, off, T0));
}
static void hle_IoLseekAsync(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
    int64_t off = (int64_t)(((uint64_t)A3 << 32) | A2);
    f->async_result = io_seek(f, off, T0);
    f->has_async = 1;
    RET(0);
}
static void async_result(RtCtx *c, int wait) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
    if (!f->has_async) RET(SCE_ERR_NOASYNC);
#ifdef __3DS__
    if (f->job) {
        Job *j = f->job;
        const uint32_t fd = A0;
        if (!wait && j->busy) RET(1);  /* not yet */
        while (j->busy) if (k_wait(WT_IO, 0, 1000) < 0) job_wait(j);
        if ((f = fd_get(fd)) && f->job == j) { f->job = NULL; f->async_result = j->got; }
        wait = 0;
    }
#endif
    if (wait) k_wait(WT_IO, 0, 100);  /* let other threads run, as real I/O would */
    f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
    if (A1) { rt_w32(A1, (uint32_t)f->async_result); rt_w32(A1 + 4, (uint32_t)((uint64_t)f->async_result >> 32)); }
    f->has_async = 0;
    if (f->close_pending) fd_free((int)A0);
    RET(0);
}
static void hle_IoPollAsync(RtCtx *c) { async_result(c, 0); }
static void hle_IoWaitAsync(RtCtx *c) { async_result(c, 1); }

static void fill_stat_time(uint32_t p, time_t t) {
    if (t <= 0) t = 1798500000;
    struct tm *tm = localtime(&t);
    uint16_t v[6] = {
        (uint16_t)(tm ? tm->tm_year + 1900 : 2026),
        (uint16_t)(tm ? tm->tm_mon + 1 : 12),
        (uint16_t)(tm ? tm->tm_mday : 29),
        (uint16_t)(tm ? tm->tm_hour : 0),
        (uint16_t)(tm ? tm->tm_min : 0),
        (uint16_t)(tm ? tm->tm_sec : 0)
    };
    memcpy(rt_ptr(p + 16), v, sizeof(v));
    memcpy(rt_ptr(p + 32), v, sizeof(v));
    memcpy(rt_ptr(p + 48), v, sizeof(v));
}
static void fill_stat(uint32_t p, int is_dir, uint64_t size, uint32_t lba) {
    memset(rt_ptr(p), 0, 0x58);
    rt_w32(p, is_dir ? 0x11FFu : 0x21FFu);  /* FIO_S_IFDIR/IFREG | 0777 */
    rt_w32(p + 4, is_dir ? 0x10u : 0x20u);
    rt_w32(p + 8, (uint32_t)size);
    rt_w32(p + 12, (uint32_t)(size >> 32));
    fill_stat_time(p, 1798500000);
    rt_w32(p + 64, lba);                    /* st_private[0]: start sector, as on PPSSPP */
}
static void hle_IoGetstat(RtCtx *c) {
    char rel[512];
    const char *path = A0 ? (const char *)rt_ptr(A0) : "";
    int dev = resolve(path, rel, sizeof(rel));
    if (dev == DEV_DISC) {
        IsoEntry e;
        if (!iso_lookup(rel, &e)) RET(SCE_ERR_FILE_NOT_FOUND);
        fill_stat(A1, e.is_dir, e.size, e.lba);
        RET(0);
    }
    if (dev == DEV_MS0) {
        IsoEntry e;
        if (ms0_to_disc_fallback(rel, &e)) {
            fill_stat(A1, e.is_dir, e.size, e.lba);
            RET(0);
        }
        char hp[1024];
        host_path(rel, hp, sizeof(hp));
        struct stat st;
        if (stat(hp, &st) == 0) {
            int is_dir = S_ISDIR(st.st_mode) != 0;
            fill_stat(A1, is_dir, is_dir ? 0 : (uint64_t)st.st_size, 0);
            if (st.st_mtime > 0) fill_stat_time(A1, st.st_mtime);
            RET(0);
        }
        RET(SCE_ERR_FILE_NOT_FOUND);
    }
    RET(SCE_ERR_FILE_NOT_FOUND);
}
static void hle_IoChdir(RtCtx *c) {
    char rel[512];
    const char *path = A0 ? (const char *)rt_ptr(A0) : "";
    int dev = resolve(path, rel, sizeof(rel));
    const char *colon = strchr(path, ':');
    if (colon) snprintf(g_cwd, sizeof(g_cwd), "%.*s:/%s", (int)(colon - path), path, rel);
    else snprintf(g_cwd, sizeof(g_cwd), "%s", rel);
    rt_log("[io] chdir \"%s\" -> cwd %s%s\n", path, g_cwd, dev == DEV_NONE ? " (unknown device)" : "");
    RET(0);
}

typedef struct { IsoEntry *ents; int n, cap; } ListArg;
static int collect_cb(const IsoEntry *e, void *p) {
    ListArg *l = (ListArg *)p;
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 32; l->ents = (IsoEntry *)realloc(l->ents, (size_t)l->cap * sizeof(IsoEntry)); }
    l->ents[l->n++] = *e;
    return 0;
}
static void hle_IoDopen(RtCtx *c) {
    char rel[512];
    const char *path = A0 ? (const char *)rt_ptr(A0) : "";
    IsoEntry dir;
    if (resolve(path, rel, sizeof(rel)) != DEV_DISC || !iso_lookup(rel, &dir) || !dir.is_dir) {
        rt_log("[io] dopen \"%s\" -> not found\n", path);
        RET(SCE_ERR_FILE_NOT_FOUND);
    }
    int fd = fd_alloc();
    if (fd < 0) RET(0x80020320u);
    ListArg l = { NULL, 0, 0 };
    iso_list(&dir, collect_cb, &l);
    g_fd[fd].is_dir = 1;
    g_fd[fd].ents = l.ents;
    g_fd[fd].nents = l.n;
    rt_log("[io] dopen \"%s\" -> fd %d (%d entries)\n", path, fd, l.n);
    RET(fd);
}
static void hle_IoDread(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f || !f->is_dir) RET(SCE_ERR_BADF);
    if (f->dirpos >= f->nents) RET(0);
    IsoEntry *e = &f->ents[f->dirpos++];
    fill_stat(A1, e->is_dir, e->size, e->lba);
    snprintf((char *)rt_ptr(A1 + 0x58), 256, "%s", e->name);
    RET(1);
}
static void hle_IoDclose(RtCtx *c) { if (!fd_get(A0)) RET(SCE_ERR_BADF); fd_free((int)A0); RET(0); }
static void hle_IoMkdir(RtCtx *c) {
    char rel[512], hp[1024];
    if (resolve((const char *)rt_ptr(A0), rel, sizeof(rel)) != DEV_MS0) RET(0x8001000Du);
    host_path(rel, hp, sizeof(hp));
    mkdir_host(hp);
    RET(0);
}
static void hle_IoRemove(RtCtx *c) {
    char rel[512], hp[1024];
    if (resolve((const char *)rt_ptr(A0), rel, sizeof(rel)) != DEV_MS0) RET(0x8001000Du);
    host_path(rel, hp, sizeof(hp));
    RET(remove(hp) == 0 ? 0 : SCE_ERR_FILE_NOT_FOUND);
}
static void hle_IoRename(RtCtx *c) {
    char rel1[512], rel2[512], hp1[1024], hp2[1024];
    const char *p1 = A0 ? (const char *)rt_ptr(A0) : "";
    const char *p2 = A1 ? (const char *)rt_ptr(A1) : "";
    if (resolve(p1, rel1, sizeof(rel1)) != DEV_MS0) {
        rt_log("[io] rename \"%s\" -> \"%s\" (src not ms0)\n", p1, p2);
        RET(0x8001000Du);
    }
    if (strchr(p2, ':')) {
        if (resolve(p2, rel2, sizeof(rel2)) != DEV_MS0) {
            rt_log("[io] rename \"%s\" -> \"%s\" (dst not ms0)\n", p1, p2);
            RET(0x8001000Du);
        }
    } else if (strchr(p2, '/') || strchr(p2, '\\')) {
        char tmp[600];
        snprintf(tmp, sizeof(tmp), "ms0:/%s", p2);
        resolve(tmp, rel2, sizeof(rel2));
    } else {
        /* PSP sceIoRename allows a bare filename in the same directory as oldname */
        const char *slash = strrchr(rel1, '/');
        if (slash) snprintf(rel2, sizeof(rel2), "%.*s/%s", (int)(slash - rel1), rel1, p2);
        else snprintf(rel2, sizeof(rel2), "%s", p2);
    }
    host_path(rel1, hp1, sizeof(hp1));
    host_path(rel2, hp2, sizeof(hp2));
    remove(hp2);
    int ok = rename(hp1, hp2) == 0;
    rt_log("[io] rename \"%s\" -> \"%s\" (%s)\n", rel1, rel2, ok ? "ok" : "failed");
    RET(ok ? 0 : SCE_ERR_FILE_NOT_FOUND);
}
static void hle_IoIoctl(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
    switch (A1) {
    case 0x04100001: case 0x04100002: case 0x04100010: RET(pgd_ioctl(f, (int)A0, A1, A2, A3));
    case 0x01020003:  /* sector size */
        if (!T0 || T1 < 4) RET(0x80010016u);
        rt_w32(T0, SECTOR);
        RET(0);
    case 0x01020004:  /* position in the file */
        if (!T0 || T1 < 4) RET(0x80010016u);
        rt_w32(T0, (uint32_t)f->pos);
        RET(0);
    }
    rt_log("[io] ioctl fd %d cmd %08X in %08X/%u out %08X/%u (not implemented, returns 0)\n", (int)A0, A1, A2, A3, T0, T1);
    RET(0);
}
static void hle_IoIoctlAsync(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
    hle_IoIoctl(c);
    f->has_async = 1;
    f->async_result = (int32_t)c->r[2];
    RET(0);
}

static void hle_IoDevctl(RtCtx *c) {
    const char *dev = A0 ? (const char *)rt_ptr(A0) : "";
    uint32_t cmd = A1, indata = A2, inlen = A3, outdata = T0, outlen = T1;
    switch (cmd) {
    case 0x02425823u: /* mscmhc0: check Memory Stick inserted (1 = inserted) */
        if (outdata && outlen >= 4) rt_w32(outdata, 1);
        RET(0);
    case 0x02425824u: /* ms0: check Memory Stick write-protected (0 = writable) */
        if (outdata && outlen >= 4) rt_w32(outdata, 0);
        RET(0);
    case 0x02415821u: /* mscmhc0: register MS insert/eject callback */
    case 0x02415822u: /* mscmhc0: unregister MS callback */
        RET(0);
    case 0x02425818u: /* ms0: get free space (indata points to pointer to 5x u32 struct) */
        if (indata && inlen >= 4) {
            uint32_t st = rt_r32(indata);
            if (st) {
                rt_w32(st + 0, 131072u); /* maxClusters (2 GB at 16 KB/cluster) */
                rt_w32(st + 4, 65536u);  /* freeClusters (1 GB at 16 KB/cluster) */
                rt_w32(st + 8, 65536u);  /* maxSectors */
                rt_w32(st + 12, 512u);   /* sectorSize */
                rt_w32(st + 16, 32u);    /* sectorCount */
            }
        }
        RET(0);
    case 0x02415823u: /* fatms0: set MS callback */
    case 0x0240D81Eu: /* fatms0: sync */
        RET(0);
    }
    rt_log("[io] devctl \"%s\" cmd %08X in %08X/%u out %08X/%u (not implemented, returns 0)\n",
           dev, cmd, indata, inlen, outdata, outlen);
    RET(0);
}

/* Peace Walker's kjfs.prx wraps its file handles around the same UMD filesystem.
 * These four exports are the subset used by the game while reading TITLEID.BIN
 * and its data archives. kjfs_read writes file bytes directly at A1; the first
 * word of TITLEID.BIN is itself a size field that the caller reads afterwards. */
static void hle_KjfsOpen(RtCtx *c) {
    const char *path = A0 ? (const char *)rt_ptr(A0) : "";
    int32_t fd = io_open(path, 0); /* kjfs mode 1 is read-only */
    if (fd < 0) rt_log("[kjfs] open \"%s\" -> not found\n", path);
    else rt_log("[kjfs] open \"%s\" -> fd %d (%llu bytes)\n", path, fd,
                (unsigned long long)g_fd[fd].size);
    RET((uint32_t)fd);
}
static void hle_KjfsGetSize(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f || !A1) RET(SCE_ERR_BADF);
    rt_w32(A1, (uint32_t)f->size);
    RET(0);
}
static void hle_KjfsRead(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f || !A1) RET(SCE_ERR_BADF);
    uint32_t len = A2;
    if (len > 0x100000u) RET(0x80010016u);
    int64_t got = io_read(f, A1, len);
    if (got < 0) RET((uint32_t)got);
    RET((uint32_t)got);
}
static void hle_KjfsClose(RtCtx *c) {
    if (!fd_get(A0)) RET(SCE_ERR_BADF);
    fd_free((int)A0);
    RET(0);
}

/* --- scePspNpDrm_user (PPSSPP's scePspNpDrm_user.cpp) ---------------------------------- */
static int g_licensee_set;
static void hle_NpDrmSetLicenseeKey(RtCtx *c) {
    if (!A0) RET(0x80550902u);  /* SCE_NPDRM_ERROR_INVALID_FILE */
    g_licensee_set = 1;         /* the PGD keys come from the files themselves */
    RET(0);
}
static void hle_NpDrmClearLicenseeKey(RtCtx *c) { g_licensee_set = 0; RET(0); }
static void hle_NpDrmEdataSetupKey(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(0xFFFFFFFFu);
    uint8_t magic[8] = {0};
    fd_read_raw(f, 0, magic, 8);
    if (memcmp(magic, "\0PSPEDAT", 8)) RET(0);  /* not encrypted */
    if (!g_licensee_set) RET(0x80550901u);       /* SCE_NPDRM_ERROR_NO_K_LICENSEE_SET */
    pgd_ioctl(f, (int)A0, 0x04100002, 0x90, 0);
    RET(pgd_ioctl(f, (int)A0, 0x04100001, 0, 0));
}
static void hle_NpDrmEdataGetDataSize(RtCtx *c) {
    Fd *f = fd_get(A0);
    if (!f) RET(SCE_ERR_BADF);
    RET(pgd_ioctl(f, (int)A0, 0x04100010, 0, 0));
}
static void hle_Zero(RtCtx *c) { RET(0); }
static void hle_One(RtCtx *c) { RET(1); }
/* PSP_UMD_PRESENT | PSP_UMD_READY | PSP_UMD_READABLE: what sceUmdActivate() leaves behind once the
 * drive has spun up (pspautotests expects 0x32). Peace Walker polls this before doing anything else. */
static void hle_UmdGetDriveStat(RtCtx *c) { RET(0x32u); }

void rt_io_report(void) {
#ifdef __3DS__
    reader_report();
#endif
    printf("[io] %llu opens, %llu reads, %.1f MB read from disc\n", (unsigned long long)g_opens, (unsigned long long)g_reads,
           (double)g_read_bytes / (1 << 20));
    if (g_pgd_opens)
        printf("[io] %llu PGD files decrypted, %llu blocks\n", (unsigned long long)g_pgd_opens, (unsigned long long)g_pgd_blocks);
}

const HleEntry rt_hle_io[] = {
    {"sceIoOpen", hle_IoOpen}, {"sceIoOpenAsync", hle_IoOpenAsync}, {"sceIoClose", hle_IoClose},
    {"sceIoCloseAsync", hle_IoCloseAsync}, {"sceIoRead", hle_IoRead}, {"sceIoReadAsync", hle_IoReadAsync},
    {"sceIoWrite", hle_IoWrite}, {"sceIoWriteAsync", hle_IoWriteAsync}, {"sceIoLseek", hle_IoLseek}, {"sceIoLseekAsync", hle_IoLseekAsync},
    {"sceIoPollAsync", hle_IoPollAsync}, {"sceIoWaitAsync", hle_IoWaitAsync}, {"sceIoWaitAsyncCB", hle_IoWaitAsync},
    {"sceIoChangeAsyncPriority", hle_Zero}, {"sceIoGetstat", hle_IoGetstat}, {"sceIoChdir", hle_IoChdir},
    {"sceIoDopen", hle_IoDopen}, {"sceIoDread", hle_IoDread}, {"sceIoDclose", hle_IoDclose},
    {"sceIoMkdir", hle_IoMkdir}, {"sceIoRmdir", hle_IoRemove}, {"sceIoRemove", hle_IoRemove},
    {"sceIoRename", hle_IoRename}, {"sceIoIoctl", hle_IoIoctl}, {"sceIoIoctlAsync", hle_IoIoctlAsync},
    {"sceIoDevctl", hle_IoDevctl},
#ifndef RT_PRX_LOADER
    {"kjfs_87AE0285", hle_KjfsOpen}, {"kjfs_0B4EDE89", hle_KjfsGetSize},
    {"kjfs_432F631B", hle_KjfsRead}, {"kjfs_2B9B31B4", hle_KjfsClose},
#endif
    {"sceUmdCheckMedium", hle_One}, {"sceUmdActivate", hle_Zero}, {"sceUmdWaitDriveStatWithTimer", hle_Zero},
    {"sceUmdWaitDriveStat", hle_Zero}, {"sceUmdGetDriveStat", hle_UmdGetDriveStat}, {"sceUmdWaitDriveStatCB", hle_Zero},
    {"sceNpDrmSetLicenseeKey", hle_NpDrmSetLicenseeKey}, {"sceNpDrmClearLicenseeKey", hle_NpDrmClearLicenseeKey},
    {"sceNpDrmEdataSetupKey", hle_NpDrmEdataSetupKey}, {"sceNpDrmEdataGetDataSize", hle_NpDrmEdataGetDataSize},
    {NULL, NULL},
};
