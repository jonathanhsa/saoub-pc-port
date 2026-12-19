/* shims_android.c - the Android NDK APIs the game calls: ALooper, AAssetManager (read straight from
 * the APK files), AConfiguration, ANativeWindow, sensors (none), AAudio (no device yet), dl*, misc.
 *
 * Assets: the APKs are listed one per line in apk_paths.txt next to wzm.exe (written by the builder),
 * or in WZM_APKS separated by ';'. Every "assets/..." entry of every APK is indexed at first use. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])
#define RET(v) (c->x[0] = (uint64_t)(int64_t)(v))
#define PTR(p) (c->x[0] = (uint64_t)(uintptr_t)(p))

void rt_io_lock(void); void rt_io_unlock(void); void rt_io_signal(void); int rt_io_wait(int ms);
int rt_fd_ready(int fd, int want_read); int rt_fd_valid(int fd);
long long rt_inflate(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);
uint64_t rt_register_thunk(const char *name, void (*fn)(Ctx *));

/* =====================================================================================
 * ALooper
 * ===================================================================================== */
#define ALOOPER_POLL_WAKE (-1)
#define ALOOPER_POLL_CALLBACK (-2)
#define ALOOPER_POLL_TIMEOUT (-3)
#define ALOOPER_POLL_ERROR (-4)
typedef struct { int used, fd, ident, events; uint64_t cb, data; } LEnt;
typedef struct Looper { uint64_t magic; int wake; LEnt ent[64]; } Looper;
#define LMAGIC 0x52504f4f4c4b4146ull
static __thread Looper *cur_looper;
static Looper *new_looper(void) { Looper *l = calloc(1, sizeof *l); l->magic = LMAGIC; return l; }
Looper *rt_looper_prepare(void) { if (!cur_looper) cur_looper = new_looper(); return cur_looper; }
void imp_ALooper_prepare(Ctx *c) { PTR(rt_looper_prepare()); }
void imp_ALooper_forThread(Ctx *c) { PTR(cur_looper); }
void imp_ALooper_acquire(Ctx *c) { (void)c; }
void imp_ALooper_release(Ctx *c) { (void)c; }
void imp_ALooper_wake(Ctx *c) {
    Looper *l = P(0); if (!l || l->magic != LMAGIC) return;
    rt_io_lock(); l->wake = 1; rt_io_signal(); rt_io_unlock();
}
void imp_ALooper_addFd(Ctx *c) {
    Looper *l = P(0); if (!l || l->magic != LMAGIC) { RET(-1); return; }
    int fd = (int)A(1);
    rt_io_lock();
    LEnt *slot = NULL;
    for (int i = 0; i < 64; i++) if (l->ent[i].used && l->ent[i].fd == fd) slot = &l->ent[i];
    for (int i = 0; i < 64 && !slot; i++) if (!l->ent[i].used) slot = &l->ent[i];
    if (slot) { slot->used = 1; slot->fd = fd; slot->ident = A(4) ? ALOOPER_POLL_CALLBACK : (int)A(2); slot->events = (int)A(3); slot->cb = A(4); slot->data = A(5); }
    rt_io_signal(); rt_io_unlock();
    RET(slot ? 1 : -1);
}
void imp_ALooper_removeFd(Ctx *c) {
    Looper *l = P(0); if (!l || l->magic != LMAGIC) { RET(-1); return; }
    int fd = (int)A(1), r = 0;
    rt_io_lock();
    for (int i = 0; i < 64; i++) if (l->ent[i].used && l->ent[i].fd == fd) { l->ent[i].used = 0; r = 1; }
    rt_io_unlock();
    RET(r);
}
/* one poll step; returns ident / ALOOPER_POLL_* . `all` = pollAll (keep going after callbacks). */
static int looper_poll(Ctx *c, Looper *l, int timeout, uint64_t outFd, uint64_t outEv, uint64_t outData, int all) {
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    int ran_cb = 0;
    rt_io_lock();
    for (;;) {
        if (l->wake) { l->wake = 0; rt_io_unlock(); return ALOOPER_POLL_WAKE; }
        int hit = -1;
        for (int i = 0; i < 64; i++) {
            LEnt *e = &l->ent[i];
            if (!e->used) continue;
            if (!rt_fd_valid(e->fd)) { hit = i; break; }
            if (((e->events & 1) && rt_fd_ready(e->fd, 1)) || ((e->events & 2) && rt_fd_ready(e->fd, 0))) { hit = i; break; }
        }
        if (hit >= 0) {
            LEnt e = l->ent[hit];
            int ev = (rt_fd_valid(e.fd) ? ((e.events & 1) && rt_fd_ready(e.fd, 1) ? 1 : 0) | ((e.events & 2) && rt_fd_ready(e.fd, 0) ? 2 : 0) : 4);
            if (e.cb) {
                rt_io_unlock();
                uint64_t keep[3] = { outFd, outEv, outData };
                c->x[0] = (uint64_t)(int64_t)e.fd; c->x[1] = (uint64_t)ev; c->x[2] = e.data; c->x[30] = 0;
                rt_call(c, e.cb);
                int r = (int)c->x[0];
                outFd = keep[0]; outEv = keep[1]; outData = keep[2];
                rt_io_lock();
                if (r == 0) for (int i = 0; i < 64; i++) if (l->ent[i].used && l->ent[i].fd == e.fd && l->ent[i].cb == e.cb) l->ent[i].used = 0;
                ran_cb = 1;
                if (!all) { rt_io_unlock(); return ALOOPER_POLL_CALLBACK; }
                continue;
            }
            rt_io_unlock();
            if (outFd) st32(outFd, (uint32_t)e.fd);
            if (outEv) st32(outEv, (uint32_t)ev);
            if (outData) st64(outData, e.data);
            return e.ident;
        }
        if (ran_cb && timeout == 0) { rt_io_unlock(); return ALOOPER_POLL_CALLBACK; }
        int left = -1;
        if (timeout >= 0) {
            struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1);
            int64_t el = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
            if (el >= timeout) { rt_io_unlock(); return ran_cb ? ALOOPER_POLL_CALLBACK : ALOOPER_POLL_TIMEOUT; }
            left = (int)(timeout - el);
        }
        rt_wait_begin(c, "ALooper_poll"); rt_io_wait(left); rt_wait_end();
    }
}
void imp_ALooper_pollOnce(Ctx *c) {
    if (!cur_looper) { RET(ALOOPER_POLL_ERROR); return; }
    RET(looper_poll(c, cur_looper, (int)A(0), A(1), A(2), A(3), 0));
}
void imp_ALooper_pollAll(Ctx *c) {
    if (!cur_looper) { RET(ALOOPER_POLL_ERROR); return; }
    RET(looper_poll(c, cur_looper, (int)A(0), A(1), A(2), A(3), 1));
}
/* host side: the emulated Java main thread pumps its looper (callbacks only) */
int rt_looper_pump(Ctx *c, int timeout_ms) {
    if (!cur_looper) return ALOOPER_POLL_ERROR;
    return looper_poll(c, cur_looper, timeout_ms, 0, 0, 0, 1);
}

/* =====================================================================================
 * APK assets
 * ===================================================================================== */
typedef struct { char *name; int apk; uint64_t lho, csize, usize; int method; } ZEnt;
static FILE *apk_f[8]; static char *apk_name[8]; static int napk;
static pthread_mutex_t apk_mu = PTHREAD_MUTEX_INITIALIZER;
static ZEnt *zents; static size_t nz, capz;
static int assets_ready;

static int f_seek(FILE *f, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(f, (long long)off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}
static uint64_t f_size(FILE *f) {
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END); return (uint64_t)_ftelli64(f);
#else
    fseeko(f, 0, SEEK_END); return (uint64_t)ftello(f);
#endif
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static int zcmp(const void *a, const void *b) { return strcmp(((const ZEnt *)a)->name, ((const ZEnt *)b)->name); }

static void index_apk(const char *path) {
    if (napk >= 8) return;
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[asset] cannot open %s\n", path); return; }
    uint64_t size = f_size(f);
    size_t tail = size < 65557 ? (size_t)size : 65557;
    uint8_t *t = malloc(tail);
    f_seek(f, size - tail);
    if (fread(t, 1, tail, f) != tail) { free(t); fclose(f); return; }
    long eocd = -1;
    for (long i = (long)tail - 22; i >= 0; i--) if (le32(t + i) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) { fprintf(stderr, "[asset] %s: not a zip\n", path); free(t); fclose(f); return; }
    uint64_t cd_off = le32(t + eocd + 16), cd_size = le32(t + eocd + 12), count = le16(t + eocd + 10);
    if (eocd >= 20 && le32(t + eocd - 20) == 0x07064b50) {             /* ZIP64 locator */
        uint64_t z64 = le64(t + eocd - 20 + 8); uint8_t r[56];
        f_seek(f, z64);
        if (fread(r, 1, 56, f) == 56 && le32(r) == 0x06064b50) { count = le64(r + 32); cd_size = le64(r + 40); cd_off = le64(r + 48); }
    }
    free(t);
    uint8_t *cd = malloc(cd_size);
    f_seek(f, cd_off);
    if (fread(cd, 1, cd_size, f) != cd_size) { free(cd); fclose(f); return; }
    int id = napk++; apk_f[id] = f; apk_name[id] = strdup(path);
    size_t added = 0;
    for (uint64_t p = 0, k = 0; k < count && p + 46 <= cd_size; k++) {
        const uint8_t *e = cd + p;
        if (le32(e) != 0x02014b50) break;
        int method = le16(e + 10); uint64_t cs = le32(e + 20), us = le32(e + 24), lho = le32(e + 42);
        unsigned nl = le16(e + 28), xl = le16(e + 30), cl = le16(e + 32);
        const uint8_t *x = e + 46 + nl, *xe = x + xl;
        while (x + 4 <= xe) {                                           /* ZIP64 extra field */
            unsigned tag = le16(x), sz = le16(x + 2); const uint8_t *q = x + 4;
            if (tag == 1) {
                if (us == 0xffffffffu && q + 8 <= x + 4 + sz) { us = le64(q); q += 8; }
                if (cs == 0xffffffffu && q + 8 <= x + 4 + sz) { cs = le64(q); q += 8; }
                if (lho == 0xffffffffu && q + 8 <= x + 4 + sz) { lho = le64(q); q += 8; }
            }
            x += 4 + sz;
        }
        if (nl > 7 && !memcmp(e + 46, "assets/", 7) && e[46 + nl - 1] != '/') {
            if (nz == capz) { capz = capz ? capz * 2 : 4096; zents = realloc(zents, capz * sizeof *zents); }
            ZEnt *z = &zents[nz++];
            z->name = malloc(nl - 7 + 1); memcpy(z->name, e + 46 + 7, nl - 7); z->name[nl - 7] = 0;
            z->apk = id; z->lho = lho; z->csize = cs; z->usize = us; z->method = method; added++;
        }
        p += 46 + nl + xl + cl;
    }
    free(cd);
    fprintf(stderr, "[asset] %s: %zu assets\n", path, added);
}
/* Host path of the base APK (apk_name[0]), for the protector's self-verification open of /data/app/.../base.apk. */
static void assets_init(void);
const char *rt_base_apk_host(void) { assets_init(); return napk ? apk_name[0] : 0; }
static void assets_init(void) {
    pthread_mutex_lock(&apk_mu);
    if (!assets_ready) {
        const char *env = getenv("WZM_APKS");
        if (env && *env) {
            char *s = strdup(env);
            for (char *tok = strtok(s, ";"); tok; tok = strtok(NULL, ";")) index_apk(tok);
            free(s);
        } else {
            FILE *l = fopen("apk_paths.txt", "r");
            if (l) {
                char line[2048];
                while (fgets(line, sizeof line, l)) { line[strcspn(line, "\r\n")] = 0; if (line[0]) index_apk(line); }
                fclose(l);
            } else fprintf(stderr, "[asset] apk_paths.txt not found: the game will see no assets\n");
        }
        qsort(zents, nz, sizeof *zents, zcmp);
        FILE *lst = fopen("asset_list.txt", "w");          /* what the APKs contain, for reference */
        if (lst) {
            for (size_t i = 0; i < nz; i++)
                fprintf(lst, "%12llu %s%s  [%s]\n", (unsigned long long)zents[i].usize, zents[i].name, zents[i].method ? " (compressed)" : "",
                        strrchr(apk_name[zents[i].apk], '\\') ? strrchr(apk_name[zents[i].apk], '\\') + 1 :
                        strrchr(apk_name[zents[i].apk], '/') ? strrchr(apk_name[zents[i].apk], '/') + 1 : apk_name[zents[i].apk]);
            fclose(lst);
        }
        /* the same path in a later APK (asset pack) does not replace the base one: keep the first */
        fprintf(stderr, "[asset] %zu assets indexed from %d APK(s)\n", nz, napk);
        assets_ready = 1;
    }
    pthread_mutex_unlock(&apk_mu);
}
static ZEnt *find_asset(const char *name) {
    assets_init();
    while (name[0] == '/') name++;
    char clean[1024]; size_t k = 0;
    for (const char *p = name; *p && k < sizeof clean - 1; p++) {                /* drop "./" and duplicate slashes */
        if (*p == '/' && k && clean[k - 1] == '/') continue;
        if (*p == '.' && p[1] == '/' && (k == 0 || clean[k - 1] == '/')) { p++; continue; }
        clean[k++] = *p;
    }
    clean[k] = 0;
    ZEnt key = { clean, 0, 0, 0, 0, 0 };
    return bsearch(&key, zents, nz, sizeof *zents, zcmp);
}
/* AAsset: either fully in memory (deflated entries) or read from the APK on demand (stored entries) */
typedef struct { uint64_t magic; ZEnt *z; uint64_t data_off, pos; uint8_t *mem; } Asset;
#define AMAGIC 0x5445535341524557ull
static int asset_data_off(ZEnt *z, uint64_t *off) {
    uint8_t h[30];
    pthread_mutex_lock(&apk_mu);
    int ok = f_seek(apk_f[z->apk], z->lho) == 0 && fread(h, 1, 30, apk_f[z->apk]) == 30 && le32(h) == 0x04034b50;
    pthread_mutex_unlock(&apk_mu);
    if (!ok) return -1;
    *off = z->lho + 30 + le16(h + 26) + le16(h + 28);
    return 0;
}
static int64_t apk_read(ZEnt *z, uint64_t off, void *buf, size_t n) {
    pthread_mutex_lock(&apk_mu);
    int64_t r = f_seek(apk_f[z->apk], off) == 0 ? (int64_t)fread(buf, 1, n, apk_f[z->apk]) : -1;
    pthread_mutex_unlock(&apk_mu);
    return r;
}
/* Copy an APK asset to a guest file if that file does not exist yet (used for files the Java side of the game
 * puts in its data folder on first start). Returns 1 copied, 0 already there or asset missing, -1 error. */
int rt_asset_to_guest_file(const char *asset, const char *gpath) {
    extern int rt_guest_file_create(const char *, const void *, size_t);
    ZEnt *z = find_asset(asset); uint64_t off;
    if (!z || asset_data_off(z, &off)) return 0;
    uint8_t *data = malloc(z->usize ? z->usize : 1);
    int ok;
    if (z->method == 8) {
        uint8_t *src = malloc(z->csize ? z->csize : 1);
        ok = apk_read(z, off, src, z->csize) == (int64_t)z->csize && rt_inflate(src, z->csize, data, z->usize) == (long long)z->usize;
        free(src);
    } else ok = z->method == 0 && apk_read(z, off, data, z->usize) == (int64_t)z->usize;
    int r = ok ? rt_guest_file_create(gpath, data, z->usize) : -1;
    free(data);
    if (r == 1) fprintf(stderr, "[asset] %s copied to %s (%llu bytes)\n", asset, gpath, (unsigned long long)z->usize);
    return r;
}
static uint64_t g_asset_mgr_obj[4];
void imp_AAssetManager_fromJava(Ctx *c) { PTR(g_asset_mgr_obj); }
void imp_AAssetManager_open(Ctx *c) {
    const char *name = P(1);
    ZEnt *z = find_asset(name);
    if (!z) { if (getenv("WZM_IO_LOG")) fprintf(stderr, "[asset] open %s -> not found\n", name); PTR(NULL); return; }
    Asset *a = calloc(1, sizeof *a); a->magic = AMAGIC; a->z = z;
    if (asset_data_off(z, &a->data_off)) { free(a); PTR(NULL); return; }
    if (z->method == 8) {
        uint8_t *src = malloc(z->csize ? z->csize : 1); a->mem = malloc(z->usize ? z->usize : 1);
        if (apk_read(z, a->data_off, src, z->csize) != (int64_t)z->csize || rt_inflate(src, z->csize, a->mem, z->usize) != (long long)z->usize) {
            fprintf(stderr, "[asset] %s: bad compressed data\n", name); free(src); free(a->mem); free(a); PTR(NULL); return;
        }
        free(src);
    } else if (z->method != 0) { fprintf(stderr, "[asset] %s: compression method %d not supported\n", name, z->method); free(a); PTR(NULL); return; }
    if (getenv("WZM_IO_LOG")) fprintf(stderr, "[asset] open %s (%llu bytes)\n", name, (unsigned long long)z->usize);
    PTR(a);
}
static Asset *AS(Ctx *c) { Asset *a = P(0); return (a && a->magic == AMAGIC) ? a : NULL; }
void imp_AAsset_read(Ctx *c) {
    Asset *a = AS(c); if (!a) { static int nb = 0; if (nb < 20) { nb++; fprintf(stderr, "[asset] read on an invalid asset handle %p\n", P(0)); } RET(-1); return; }
    uint64_t left = a->z->usize - a->pos, n = A(2) < left ? A(2) : left;
    if (!n) { if (A(2)) { static int nz = 0; if (nz < 30) { nz++; fprintf(stderr, "[asset] read of %llu bytes at end (pos %llu of %llu)\n", (unsigned long long)A(2), (unsigned long long)a->pos, (unsigned long long)a->z->usize); } } RET(0); return; }
    if (a->mem) memcpy(P(1), a->mem + a->pos, n);
    else if (apk_read(a->z, a->data_off + a->pos, P(1), n) != (int64_t)n) {
        static int nfail = 0; if (nfail < 60) { nfail++; fprintf(stderr, "[asset] read FAILED: %llu bytes at %llu of %llu\n", (unsigned long long)n, (unsigned long long)a->pos, (unsigned long long)a->z->usize); }
        RET(-1); return;
    }
    a->pos += n; RET(n);
}
static void asset_seek(Ctx *c) {
    Asset *a = AS(c); if (!a) { RET(-1); return; }
    int64_t off = (int64_t)A(1), base = A(2) == 0 ? 0 : A(2) == 1 ? (int64_t)a->pos : (int64_t)a->z->usize;
    int64_t np = base + off;
    if (np < 0 || (uint64_t)np > a->z->usize) {
        static int nfail = 0; if (nfail < 60) { nfail++; fprintf(stderr, "[asset] seek FAILED: off %lld whence %d size %llu\n", (long long)off, (int)A(2), (unsigned long long)a->z->usize); }
        RET(-1); return;
    }
    a->pos = (uint64_t)np; RET(np);
}
void imp_AAsset_seek(Ctx *c) { c->x[1] = (uint64_t)(int64_t)(int32_t)A(1); asset_seek(c); }   /* off_t is 64-bit on arm64 anyway */
void imp_AAsset_seek64(Ctx *c) { asset_seek(c); }
void imp_AAsset_getLength(Ctx *c) { Asset *a = AS(c); RET(a ? (int64_t)a->z->usize : -1); }
void imp_AAsset_getLength64(Ctx *c) { Asset *a = AS(c); RET(a ? (int64_t)a->z->usize : -1); }
void imp_AAsset_getRemainingLength64(Ctx *c) { Asset *a = AS(c); RET(a ? (int64_t)(a->z->usize - a->pos) : -1); }
void imp_AAsset_getBuffer(Ctx *c) {
    Asset *a = AS(c);
    if (!a) { PTR(NULL); return; }
    if (!a->mem) {
        size_t sz = (size_t)a->z->usize;
        a->mem = malloc(sz ? sz : 1);
        if (!a->mem || (sz && apk_read(a->z, a->data_off, a->mem, sz) != (int64_t)sz)) {
            free(a->mem); a->mem = NULL; PTR(NULL); return;
        }
    }
    PTR(a->mem);
}
void imp_AAsset_close(Ctx *c) { Asset *a = AS(c); if (a) { a->magic = 0; free(a->mem); free(a); } }
/* AAssetDir: files directly inside the directory (subdirectories are not listed, as on Android) */
typedef struct { size_t i; char dir[512]; size_t dl; char cur[512]; } ADir;
void imp_AAssetManager_openDir(Ctx *c) {
    assets_init();
    ADir *d = calloc(1, sizeof *d);
    const char *n = P(1); while (*n == '/') n++;
    snprintf(d->dir, sizeof d->dir, "%s%s", n, (*n && n[strlen(n) - 1] != '/') ? "/" : "");
    d->dl = strlen(d->dir);
    ZEnt key = { d->dir, 0, 0, 0, 0, 0 };
    size_t lo = 0, hi = nz; while (lo < hi) { size_t m = (lo + hi) / 2; if (zcmp(&zents[m], &key) < 0) lo = m + 1; else hi = m; }
    d->i = lo;
    PTR(d);
}
void imp_AAssetDir_getNextFileName(Ctx *c) {
    ADir *d = P(0);
    while (d->i < nz && !strncmp(zents[d->i].name, d->dir, d->dl)) {
        const char *rest = zents[d->i++].name + d->dl;
        if (!strchr(rest, '/')) { snprintf(d->cur, sizeof d->cur, "%s", rest); PTR(d->cur); return; }
    }
    PTR(NULL);
}
void imp_AAssetDir_close(Ctx *c) { free(P(0)); }

/* =====================================================================================
 * AConfiguration
 * ===================================================================================== */
void imp_AConfiguration_new(Ctx *c) { PTR(calloc(1, 64)); }
void imp_AConfiguration_delete(Ctx *c) { free(P(0)); }
void imp_AConfiguration_fromAssetManager(Ctx *c) { (void)c; }
void imp_AConfiguration_getLanguage(Ctx *c) { if (A(1)) { st8(A(1), 'e'); st8(A(1) + 1, 'n'); } }
void imp_AConfiguration_getCountry(Ctx *c) { if (A(1)) { st8(A(1), 'U'); st8(A(1) + 1, 'S'); } }

/* =====================================================================================
 * ANativeWindow - a stand-in until the Win32 window exists
 * ===================================================================================== */
typedef struct { uint64_t magic; int refs, w, h; } NWin;
#define WMAGIC 0x574f444e49574e41ull
static NWin g_window = { WMAGIC, 1, 1600, 900 };
void *rt_native_window(void) { return &g_window; }
void rt_native_window_size(int w, int h) { g_window.w = w; g_window.h = h; }
void imp_ANativeWindow_fromSurface(Ctx *c) { g_window.refs++; PTR(&g_window); }
void imp_ANativeWindow_acquire(Ctx *c) { NWin *w = P(0); if (w && w->magic == WMAGIC) w->refs++; }
void imp_ANativeWindow_release(Ctx *c) { NWin *w = P(0); if (w && w->magic == WMAGIC) w->refs--; }
void imp_ANativeWindow_getWidth(Ctx *c) { NWin *w = P(0); RET(w && w->magic == WMAGIC ? w->w : -1); }
void imp_ANativeWindow_getHeight(Ctx *c) { NWin *w = P(0); RET(w && w->magic == WMAGIC ? w->h : -1); }
void imp_ANativeWindow_setFrameRate(Ctx *c) { (void)c; RET(0); }

/* =====================================================================================
 * Sensors: the PC has none
 * ===================================================================================== */
static uint64_t g_sensor_mgr[4], g_sensor_queue[4];
void imp_ASensorManager_getInstanceForPackage(Ctx *c) { PTR(g_sensor_mgr); }
void imp_ASensorManager_getInstance(Ctx *c) { PTR(g_sensor_mgr); }
void imp_ASensorManager_getDefaultSensor(Ctx *c) { PTR(NULL); }
void imp_ASensorManager_createEventQueue(Ctx *c) { PTR(g_sensor_queue); }
void imp_ASensorManager_destroyEventQueue(Ctx *c) { RET(0); }
void imp_ASensorEventQueue_enableSensor(Ctx *c) { RET(-1); }
void imp_ASensorEventQueue_disableSensor(Ctx *c) { RET(0); }
void imp_ASensorEventQueue_setEventRate(Ctx *c) { RET(0); }
void imp_ASensorEventQueue_getEvents(Ctx *c) { RET(0); }
void imp_ASensor_getMinDelay(Ctx *c) { RET(0); }
void imp_AMotionEvent_getAxisValue(Ctx *c) { c->v[0] = vS(0.0f); }

/* AAudio: shims_audio.c (WASAPI output) */

/* =====================================================================================
 * dynamic loading: the game's own image is the only library. Known system libraries get a
 * handle so dlsym can be answered from our import shims; everything else fails visibly.
 * ===================================================================================== */
typedef struct { uint64_t magic; char name[128]; } DlLib;
#define DMAGIC 0x42494c4c41444c44ull
static __thread char dl_err[256];
extern const struct { const char *name; void (*fn)(Ctx *); } rt_imp_table[];
extern const size_t rt_imp_count;
uint64_t rt_find_export(const char *);
void imp_dlopen(Ctx *c) {
    const char *n = A(0) ? (const char *)P(0) : "(self)";
    const char *base = strrchr(n, '/'); base = base ? base + 1 : n;
    static const char *known[] = { "(self)", "libgame.so", "libc.so", "libm.so", "libdl.so", "liblog.so", "libandroid.so", "libaaudio.so", "libOpenSLES.so", NULL };
    if (!strcmp(base, "libvulkan.so") || !strcmp(base, "libvulkan.so.1")) {
        extern int rt_vk_init(void);
        if (rt_vk_init()) {
            DlLib *d = calloc(1, sizeof *d); d->magic = DMAGIC; snprintf(d->name, sizeof d->name, "libvulkan.so");
            fprintf(stderr, "[dl] dlopen %s -> host Vulkan\n", n); PTR(d); return;
        }
    }
    {   /* the APK's other AArch64 libraries, translated into this build as extra modules */
        extern int rt_module_id(const char *); extern uint64_t rt_load_extra(Ctx *, const char *);
        int id = rt_module_id(base);
        if (id > 0) {
            uint64_t save[3] = { c->x[0], c->x[1], c->x[30] };
            uint64_t b = rt_load_extra(c, base);
            c->x[0] = save[0]; c->x[1] = save[1]; c->x[30] = save[2];
            if (b) {
                DlLib *d = calloc(1, sizeof *d); d->magic = DMAGIC; snprintf(d->name, sizeof d->name, "%s", base);
                fprintf(stderr, "[dl] dlopen %s -> translated module at %#llx\n", n, (unsigned long long)b); PTR(d); return;
            }
        }
    }
    for (int i = 0; known[i]; i++) if (!strcmp(base, known[i])) {
        DlLib *d = calloc(1, sizeof *d); d->magic = DMAGIC; snprintf(d->name, sizeof d->name, "%s", base);
        fprintf(stderr, "[dl] dlopen %s -> ok (handle %p)\n", n, (void *)d); PTR(d); return;
    }
    snprintf(dl_err, sizeof dl_err, "dlopen failed: library \"%s\" not found", n);
    fprintf(stderr, "[dl] dlopen %s -> not available\n", n);
    PTR(NULL);
}
void imp_dlsym(Ctx *c) {
    const char *s = P(1);
    DlLib *lib = P(0);
    if (lib && (uint64_t)(uintptr_t)lib > 0x10000 && lib->magic == DMAGIC && !strcmp(lib->name, "libOpenSLES.so")) {
        extern uint64_t saoub_opensles_dlsym(const char *);
        uint64_t r = saoub_opensles_dlsym(s);
        c->x[0] = r;
        fprintf(stderr, "[dl] dlsym libOpenSLES %s -> %s\n", s ? s : "?", r ? "ok" : "not available");
        return;
    }
    if (lib && (uint64_t)(uintptr_t)lib > 0x10000 && lib->magic == DMAGIC && !strcmp(lib->name, "libvulkan.so")) {
        extern uint64_t rt_vk_dlsym(const char *);
        c->x[0] = rt_vk_dlsym(s);
        fprintf(stderr, "[dl] dlsym libvulkan %s -> %s\n", s, c->x[0] ? "ok" : "not available");
        if (!c->x[0]) snprintf(dl_err, sizeof dl_err, "undefined symbol: %s", s);
        return;
    }
    extern int rt_module_id(const char *); extern uint64_t rt_module_export(int, const char *); extern uint64_t rt_any_export(const char *);
    int mid = (lib && (uint64_t)(uintptr_t)lib > 0x10000 && lib->magic == DMAGIC) ? rt_module_id(lib->name) : -1;
    uint64_t r = mid > 0 ? rt_module_export(mid, s) : rt_any_export(s);   /* exported by the game's libraries */
    if (!r) for (size_t i = 0; i < rt_imp_count; i++)      /* or one of our shims */
        if (rt_imp_table[i].fn && !strcmp(rt_imp_table[i].name, s)) { r = rt_register_thunk(rt_imp_table[i].name, rt_imp_table[i].fn); break; }
    if (!r) { snprintf(dl_err, sizeof dl_err, "undefined symbol: %s", s); fprintf(stderr, "[dl] dlsym %s -> not found\n", s); }
    else fprintf(stderr, "[dl] dlsym %s -> %#llx\n", s, (unsigned long long)r);
    c->x[0] = r;
}
void imp_dlclose(Ctx *c) { RET(0); }
void imp_dlerror(Ctx *c) { if (dl_err[0]) { static __thread char out[256]; memcpy(out, dl_err, sizeof out); dl_err[0] = 0; PTR(out); } else PTR(NULL); }
/* dl_iterate_phdr(cb, data): report EVERY loaded module, each with its own base/phdrs. The protector
 * (libzgslppm.so) walks these to find its own load base; reporting only libgame.so left it computing
 * pointers from a zero base (crash). */
void imp_dl_iterate_phdr(Ctx *c) {
    uint64_t cb = A(0), data = A(1);
    static char names[4][256]; extern const char *const rt_guest_split_apk;
    for (int id = 0; id < 4; id++) {
        uint64_t base, size; const char *soname = 0;
        if (!rt_module_info(id, &base, &size, &soname)) continue;
        /* bionic's realpath for a library mapped uncompressed from an APK: "<apk>!/lib/<abi>/<so>" (matches /proc/self/maps) */
        snprintf(names[id], sizeof names[id], "%s!/lib/arm64-v8a/%s", rt_guest_split_apk, soname ? soname : "lib.so");
        uint64_t info[8] = {0};
        info[0] = base;                                      /* dlpi_addr: load bias (image vaddr 0 at base) */
        info[1] = (uint64_t)(uintptr_t)names[id];            /* dlpi_name */
        info[2] = base + ld64(base + 32);                    /* dlpi_phdr = base + e_phoff */
        info[3] = ld16(base + 56);                           /* dlpi_phnum */
        c->x[0] = (uint64_t)(uintptr_t)info; c->x[1] = 64; c->x[2] = data; c->x[30] = 0;
        rt_call(c, cb);
        if ((int)c->x[0] != 0) return;                       /* callback asked to stop */
    }
    c->x[0] = 0;
}

/* =====================================================================================
 * misc Android libc
 * ===================================================================================== */
void imp_android_get_device_api_level(Ctx *c) { RET(34); }   /* = ro.build.version.sdk and JNI getApiLevel() */
void imp_android_get_application_target_sdk_version(Ctx *c) { RET(33); }
void imp_android_set_abort_message(Ctx *c) {
    fprintf(stderr, "[guest] abort message: %s (lr=0x%llx)\n", A(0) ? (char *)P(0) : "",
            (unsigned long long)(c->x[30] - rt_img_base));
    uint64_t fp = c->x[29];
    for (int i = 0; i < 12 && fp > 0x10000; i++) {
        uint64_t next_fp = ld64(fp), lr = ld64(fp + 8);
        fprintf(stderr, "  #%d lr=0x%llx\n", i, (unsigned long long)(lr - rt_img_base));
        if (next_fp <= fp || next_fp - fp > 0x100000) break;
        fp = next_fp;
    }
}
/* system properties: no property objects; __system_property_get (elsewhere) answers known keys */
/* system properties via the prop_info API: find() returns the profile entry itself as the opaque prop_info
 * (see shims_core.c rt_props); read_callback() calls back with (cookie, name, value, serial). */
typedef struct { const char *k, *v; } RtProp;
extern const RtProp *rt_prop_entry(const char *k); extern size_t rt_prop_count(void); extern const RtProp *rt_prop_at(size_t i);
extern void rt_prop_log(Ctx *c, const char *how, const char *k, const char *v);
static int rt_is_prop(uint64_t pi) {
    for (size_t i = 0; i < rt_prop_count(); i++) if ((uint64_t)(uintptr_t)rt_prop_at(i) == pi) return 1;
    return 0;
}
void imp___system_property_find(Ctx *c) {
    const char *k = (const char *)P(0); const RtProp *e = k ? rt_prop_entry(k) : NULL;
    rt_prop_log(c, "find", k, e ? e->v : NULL);
    PTR(e);
}
void imp___system_property_read_callback(Ctx *c) {   /* (pi, void (*cb)(void *cookie, const char *name, const char *value, uint32_t serial), cookie) */
    uint64_t pi = A(0), cb = A(1), cookie = A(2);
    if (!pi || !cb || !rt_is_prop(pi)) return;
    const RtProp *e = (const RtProp *)(uintptr_t)pi;
    uint64_t lr = c->x[30];
    c->x[0] = cookie; c->x[1] = (uint64_t)(uintptr_t)e->k; c->x[2] = (uint64_t)(uintptr_t)e->v; c->x[3] = 1; c->x[30] = 0;
    rt_call(c, cb);
    c->x[30] = lr;
}
void imp___system_property_foreach(Ctx *c) {         /* (void (*fn)(const prop_info *, void *cookie), cookie) */
    uint64_t fn = A(0), cookie = A(1), lr = c->x[30];
    for (size_t i = 0; i < rt_prop_count(); i++) { c->x[0] = (uint64_t)(uintptr_t)rt_prop_at(i); c->x[1] = cookie; c->x[30] = 0; rt_call(c, fn); }
    c->x[30] = lr; c->x[0] = 0;
}
