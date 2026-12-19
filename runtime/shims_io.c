/* shims_io.c - files, directories, pipes and poll for the recompiled game.
 *
 * Guest file descriptors are our own numbers. Each one is a host CRT file, one end of an in-process
 * pipe, or /dev/null. Pipes are implemented here (ring buffer + one global lock/condition), so
 * poll() and ALooper (shims_android.c) can wait on them the same way on Windows and Linux.
 *
 * Guest paths are Android paths. An absolute path "/x/y" maps to "<root>/x/y". The root is
 * WZM_ROOT or "fs" next to wzm.exe (Start WZM.bat runs from that folder). Relative paths stay relative.
 * struct stat and struct dirent are written in bionic's arm64 layout. */
#include "rt.h"
#ifndef _WIN32
#include "linux_compat.h"   /* the few Win32 calls used outside the _WIN32 blocks (native Linux build) */
#endif
#include "wzmnet.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#define h_open _open
#define h_read _read
#define h_write _write
#define h_close _close
#define h_lseek _lseeki64
#define h_mkdir(p, m) _mkdir(p)
#define h_rmdir _rmdir
#define h_unlink _unlink
#define h_access _access
#define h_fstat _fstat64
#define h_stat _stat64
typedef struct _stat64 hstat_t;
#define HOST_BINARY _O_BINARY
#else
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#define h_open open
#define h_read read
#define h_write write
#define h_close close
#define h_lseek lseek
#define h_mkdir(p, m) mkdir(p, m)
#define h_rmdir rmdir
#define h_unlink unlink
#define h_access access
#define h_fstat fstat
#define h_stat stat
typedef struct stat hstat_t;
#define HOST_BINARY 0
#endif

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])
#define RET(v) (c->x[0] = (uint64_t)(int64_t)(v))
#define FAIL(e) do { errno = (e); c->x[0] = ~0ull; return; } while (0)

FILE *rt_host_file(uint64_t g);
static int io_log = -1;
static int want_log(void) { if (io_log < 0) io_log = getenv("WZM_IO_LOG") ? 1 : 0; return io_log; }

/* ---------------- path mapping ---------------- */
static char fs_root[1024];
static void root_init(void) {
    if (fs_root[0]) return;
    const char *r = getenv("WZM_ROOT");
    snprintf(fs_root, sizeof fs_root, "%s", r && *r ? r : "fs");
}
/* create every missing directory above `path` (host form) */
static void make_parents(const char *path) {
    char tmp[2048]; snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) if (*p == '/' || *p == '\\') { char s = *p; *p = 0; h_mkdir(tmp, 0755); *p = s; }
}
/* guest path -> host path in `out` */
/* Genuine on-device layout: native libraries are mmap'd uncompressed straight out of the native split. */
const char *const rt_guest_split_apk = "/data/app/~~kFq0wZ6nQ==/com.activision.callofduty.wzm310x-1/split_config.arm64_v8a.apk";
const char *rt_orig_split_host(void) {           /* lab_original_split.apk next to wzm.exe, if the builder extracted it */
    static int state = -1;                        /* -1 unknown, 0 absent, 1 present */
    if (state < 0) { FILE *f = fopen("lab_original_split.apk", "rb"); state = f ? 1 : 0; if (f) fclose(f); }
    return state ? "lab_original_split.apk" : NULL;
}
/* Offset of lib/arm64-v8a/<soname>'s data inside the original split (local header + name + extra), 0 if unknown. */
uint64_t rt_split_lib_offset(const char *soname) {
    static struct { char name[64]; uint64_t off; } cache[8]; static int ncache = -1;
    if (!soname) return 0;
    if (ncache < 0) {
        ncache = 0;
        const char *h = rt_orig_split_host(); FILE *f = h ? fopen(h, "rb") : NULL;
        if (f) {
            uint8_t eocd[22]; long long sz;
            fseek(f, 0, SEEK_END); sz = ftell(f);
            if (sz > 22 && !fseek(f, sz - 22, SEEK_SET) && fread(eocd, 1, 22, f) == 22 && eocd[0] == 'P' && eocd[1] == 'K' && eocd[2] == 5 && eocd[3] == 6) {
                uint32_t cd_size = eocd[12] | eocd[13] << 8 | eocd[14] << 16 | (uint32_t)eocd[15] << 24;
                uint32_t cd_off  = eocd[16] | eocd[17] << 8 | eocd[18] << 16 | (uint32_t)eocd[19] << 24;
                uint8_t *cd = (uint8_t *)malloc(cd_size);
                if (cd && !fseek(f, cd_off, SEEK_SET) && fread(cd, 1, cd_size, f) == cd_size) {
                    for (uint32_t p = 0; p + 46 <= cd_size && ncache < 8; ) {
                        if (cd[p] != 'P' || cd[p+1] != 'K' || cd[p+2] != 1 || cd[p+3] != 2) break;
                        uint32_t nl = cd[p+28] | cd[p+29] << 8, el = cd[p+30] | cd[p+31] << 8, cl = cd[p+32] | cd[p+33] << 8;
                        uint32_t lho = cd[p+42] | cd[p+43] << 8 | cd[p+44] << 16 | (uint32_t)cd[p+45] << 24;
                        const char *nm = (const char *)cd + p + 46;
                        if (nl > 14 && !strncmp(nm, "lib/arm64-v8a/", 14) && nl - 14 < 63) {
                            uint8_t lh[30];
                            if (!fseek(f, lho, SEEK_SET) && fread(lh, 1, 30, f) == 30) {
                                uint32_t lnl = lh[26] | lh[27] << 8, lel = lh[28] | lh[29] << 8;
                                memcpy(cache[ncache].name, nm + 14, nl - 14); cache[ncache].name[nl - 14] = 0;
                                cache[ncache].off = (uint64_t)lho + 30 + lnl + lel; ncache++;
                            }
                        }
                        p += 46 + nl + el + cl;
                    }
                }
                free(cd);
            }
            fclose(f);
        }
    }
    for (int i = 0; i < ncache; i++) if (!strcmp(cache[i].name, soname)) return cache[i].off;
    return 0;
}
static volatile int proctask_dirty; static void proctask_sync(void);
const char *rt_host_path(const char *g, char *out, size_t n) {
    root_init();
    if (!g) { snprintf(out, n, "%s", ""); return out; }
    if (proctask_dirty && !strncmp(g, "/proc/", 6) && strstr(g, "/task")) proctask_sync();   /* thread listing on demand */
    {   /* Protector self-image check: libzgslppm finds the APK that backs its own code (via /proc/self/maps or
         * dladdr) and opens it to verify it. On a device the Lab mod serves it the ORIGINAL Activision-signed
         * native split (lib/arm64-v8a/liblab.original.so, extracted by builder.py as lab_original_split.apk);
         * the modded package reads as tampered and every protected function then kills the app. Do the same. */
        size_t gl = strlen(g);
        if (!strncmp(g, "/data/app/", 10) && ((gl >= 9 && !strcmp(g + gl - 9, "/base.apk")) ||
                                              (gl >= 27 && !strcmp(g + gl - 27, "/split_config.arm64_v8a.apk")))) {
            const char *o = rt_orig_split_host();
            if (o) { static int ns = 0; if (ns < 8) { ns++; fprintf(stderr, "[selfimage] %s -> %s (original native split)\n", g, o); }
                     snprintf(out, n, "%s", o); return out; }
        }
        if (gl >= 8 && !strcmp(g + gl - 8, "base.apk")) {
            extern const char *rt_base_apk_host(void);
            const char *h = rt_base_apk_host();
            if (h) { snprintf(out, n, "%s", h); return out; }
        }
    }
    if (!strncmp(g, "/sdcard/", 8)) snprintf(out, n, "%s/storage/emulated/0/%s", fs_root, g + 8);   /* same folder, as on Android */
    else if (!strcmp(g, "/sdcard")) snprintf(out, n, "%s/storage/emulated/0", fs_root);
    else if (g[0] == '/') snprintf(out, n, "%s%s", fs_root, g); else snprintf(out, n, "%s", g);
#ifdef _WIN32
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
#endif
    if (strstr(g, "cacerts")) {     /* certificate store lookups (TLS to the content CDN): always logged, briefly */
        static int nca = 0;
        if (nca < 60) { hstat_t st; nca++; fprintf(stderr, "[ca] %s -> %s\n", g, h_stat(out, &st) == 0 ? "found" : "not found"); }
    }
    return out;
}
/* Create a guest directory and its parents (Android creates the app's data folders at install time). */
void rt_guest_mkdirs(const char *gdir) {
    char hp[2048], sub[2100]; rt_host_path(gdir, hp, sizeof hp);
    snprintf(sub, sizeof sub, "%s/x", hp);
    make_parents(sub);
}
/* Write a guest file unless it already exists (parents created). 1 = written, 0 = already there, -1 = error. */
int rt_guest_file_create(const char *gpath, const void *data, size_t n) {
    char hp[2048]; rt_host_path(gpath, hp, sizeof hp);
    hstat_t st; if (h_stat(hp, &st) == 0) return 0;
    make_parents(hp);
    FILE *f = fopen(hp, "wb"); if (!f) return -1;
    size_t w = fwrite(data, 1, n, f); fclose(f);
    return w == n ? 1 : -1;
}

/* ---------------- pipes ---------------- */
#define PIPE_CAP (256 * 1024)
typedef struct Pipe { uint8_t *buf; size_t head, len; int readers, writers; } Pipe;
static pthread_mutex_t io_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t io_cv = PTHREAD_COND_INITIALIZER;   /* broadcast on any pipe/looper change */
void rt_io_lock(void) { pthread_mutex_lock(&io_mu); }
void rt_io_unlock(void) { pthread_mutex_unlock(&io_mu); }
void rt_io_signal(void) { pthread_cond_broadcast(&io_cv); }
/* wait for any change; ms < 0 = forever. Called with io_mu held. Returns 0 on timeout. */
int rt_io_wait(int ms) {
    if (ms < 0) { pthread_cond_wait(&io_cv, &io_mu); return 1; }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(&io_cv, &io_mu, &ts) == 0;
}

/* ---------------- descriptor table ---------------- */
/* random bytes for /dev/urandom (host CSPRNG) */
#ifdef _WIN32
#include <bcrypt.h>
static void rt_random_bytes(uint8_t *b, size_t n) {
    while (n) { ULONG k = n > 0x40000000u ? 0x40000000u : (ULONG)n;
        if (BCryptGenRandom(NULL, b, k, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) { for (ULONG i = 0; i < k; i++) b[i] = (uint8_t)rand(); }
        b += k; n -= k; }
}
#else
static void rt_random_bytes(uint8_t *b, size_t n) {
    FILE *f = fopen("/dev/urandom", "rb"); size_t got = f ? fread(b, 1, n, f) : 0; if (f) fclose(f);
    for (size_t i = got; i < n; i++) b[i] = (uint8_t)rand();
}
#endif
enum { FD_FREE = 0, FD_HOST, FD_PIPE_R, FD_PIPE_W, FD_NULL, FD_DIR, FD_NET, FD_RAND };   /* FD_RAND: /dev/urandom */
/* FD_NET: a host socket; `ref` counts guest descriptors sharing it (dup), the socket closes with the last one */
typedef struct { int kind, host, flags, cloexec; Pipe *pipe; char path[160]; uint64_t sock; int *ref; } Fd;
#define MAXFD 4096
static Fd fds[MAXFD];
static void fd_init(void) {
    static int done; if (done) return; done = 1;
    for (int i = 0; i < 3; i++) { fds[i].kind = FD_HOST; fds[i].host = i; }
#ifdef _WIN32
    /* the C runtime allows only 512 open files by default; the game's content system keeps many shard files open */
    int mx = _setmaxstdio(8192); if (mx < 0) mx = _setmaxstdio(2048);
    fprintf(stderr, "[io] host file limit %d\n", _getmaxstdio());
#endif
}
/* who holds the descriptors: printed once when the table or the host runs out (EMFILE) */
static void fd_census(const char *why) {   /* io_mu held */
    static int done; if (done) return; done = 1;
    int nk[8] = {0}; char top[8][160]; int tn[8] = {0}, nt = 0;
    for (int i = 0; i < MAXFD; i++) {
        if (fds[i].kind < 0 || fds[i].kind > 7) continue; nk[fds[i].kind]++;
        if (fds[i].kind != FD_HOST) continue;
        char d[160]; snprintf(d, sizeof d, "%s", fds[i].path); char *sl = strrchr(d, '/'); if (sl) *sl = 0;   /* by directory */
        int k; for (k = 0; k < nt; k++) if (!strcmp(top[k], d)) { tn[k]++; break; }
        if (k == nt && nt < 8) { snprintf(top[nt], 160, "%s", d); tn[nt++] = 1; }
    }
    fprintf(stderr, "[io] out of file descriptors (%s): files %d, sockets %d, pipes %d, dirs %d, null/random %d\n", why,
            nk[FD_HOST], nk[FD_NET], nk[FD_PIPE_R] + nk[FD_PIPE_W], nk[FD_DIR], nk[FD_NULL] + nk[FD_RAND]);
    for (int k = 0; k < nt; k++) fprintf(stderr, "[io]   %d open in %s\n", tn[k], top[k]);
}
static int fd_alloc(int from) {           /* io_mu held */
    fd_init();
    for (int i = from < 3 ? 3 : from; i < MAXFD; i++) if (fds[i].kind == FD_FREE) { memset(&fds[i], 0, sizeof fds[i]); return i; }
    fd_census("descriptor table full");
    return -1;
}
/* File descriptors are C ints: under AAPCS64 only the low 32 bits of the register are defined, and the game does pass
 * descriptors with junk above them (its POSIX file backend keeps "0x8000000000000000 | fd" handles and calls fstat on them). */
static Fd *fd_get(int64_t fd64) { int64_t fd = (int32_t)fd64; fd_init(); return (fd >= 0 && fd < MAXFD && fds[fd].kind != FD_FREE) ? &fds[fd] : NULL; }
static int net_ready(uint64_t s, int want_read);
/* readable / writable now? (io_mu held) */
int rt_fd_ready(int fd, int want_read) {
    Fd *f = fd_get(fd); if (!f) return 1;
    if (f->kind == FD_NET) return net_ready(f->sock, want_read);
    if (f->kind == FD_PIPE_R) return want_read ? (f->pipe->len > 0 || f->pipe->writers == 0) : 0;
    if (f->kind == FD_PIPE_W) return want_read ? 0 : (f->pipe->len < PIPE_CAP || f->pipe->readers == 0);
    return 1;
}
int rt_fd_valid(int fd) { return fd_get(fd) != NULL; }

/* ---------------- open / close / read / write ---------------- */
/* Linux arm64 open flags */
#define G_O_ACCMODE 3
#define G_O_CREAT 0100
#define G_O_EXCL 0200
#define G_O_TRUNC 01000
#define G_O_APPEND 02000
#define G_O_NONBLOCK 04000
#define G_O_DIRECTORY 040000
#define G_O_CLOEXEC 02000000

/* ---------------- sockets: host layer ----------------
 * Guest (Android/bionic, Linux numbering) <-> host (Winsock on Windows, BSD sockets on Linux).
 * Translated: address families, sockaddr, addrinfo layout and flags, socket options, message flags,
 * error codes, poll events. Network use can be switched off with WZM_OFFLINE=1. */
#ifdef _WIN32
typedef SOCKET hsock_t;
#define HS_BAD INVALID_SOCKET
#define hs_close closesocket
typedef WSAPOLLFD hpollfd_t;
#define hs_poll(a, n, t) WSAPoll((a), (ULONG)(n), (t))
static int hs_err(void) { return WSAGetLastError(); }
#else
typedef int hsock_t;
#define HS_BAD (-1)
#define hs_close close
typedef struct pollfd hpollfd_t;
#define hs_poll(a, n, t) poll((a), (nfds_t)(n), (t))
static int hs_err(void) { return errno; }
#endif
static pthread_once_t net_once = PTHREAD_ONCE_INIT;
static int net_off;
/* WZM_OFFLINE=1: no internet. Sockets still exist (loopback), name lookups fail for every host except the content
 * CDN, which resolves to loopback and is answered by the CDN cache (cdn_cache/) plus a local 404 responder for chunks
 * that were never saved. Connections to anything off this machine are refused. WZM_OFFLINE=hard: no sockets at all. */
static int net_offline;
static void net_init_once(void) {
    const char *ov = getenv("WZM_OFFLINE");
    int want_off = ov && *ov && strcmp(ov, "0");
    net_off = want_off && !strcmp(ov, "hard");
    net_offline = want_off && !net_off;
#ifdef _WIN32
    WSADATA w; if (WSAStartup(MAKEWORD(2, 2), &w)) { fprintf(stderr, "[net] WSAStartup failed: networking unavailable\n"); net_off = 1; }
#endif
    fprintf(stderr, net_off ? "[net] networking disabled (WZM_OFFLINE=hard)\n" : net_offline ? "[net] OFFLINE: no internet; the content CDN is served from cdn_cache/ on loopback\n"
            : "[net] networking enabled (set WZM_OFFLINE=1 to run without network)\n");
}
static int net_init(void) { pthread_once(&net_once, net_init_once); return !net_off; }
/* host socket error -> Linux errno */
static int lx_net(int e) {
#ifdef _WIN32
    switch (e) {
    case WSAEINTR: return 4; case WSAEBADF: return 9; case WSAEACCES: return 13; case WSAEFAULT: return 14;
    case WSAEINVAL: return 22; case WSAEMFILE: return 24; case WSAEWOULDBLOCK: return 11; case WSAEINPROGRESS: return 115;
    case WSAEALREADY: return 114; case WSAENOTSOCK: return 88; case WSAEDESTADDRREQ: return 89; case WSAEMSGSIZE: return 90;
    case WSAEPROTOTYPE: return 91; case WSAENOPROTOOPT: return 92; case WSAEPROTONOSUPPORT: return 93; case WSAEOPNOTSUPP: return 95;
    case WSAEAFNOSUPPORT: return 97; case WSAEADDRINUSE: return 98; case WSAEADDRNOTAVAIL: return 99; case WSAENETDOWN: return 100;
    case WSAENETUNREACH: return 101; case WSAECONNABORTED: return 103; case WSAECONNRESET: return 104; case WSAENOBUFS: return 105;
    case WSAEISCONN: return 106; case WSAENOTCONN: return 107; case WSAESHUTDOWN: return 108; case WSAETIMEDOUT: return 110;
    case WSAECONNREFUSED: return 111; case WSAEHOSTUNREACH: return 113; case 0: return 0;
    default: return 5;   /* EIO */
    }
#else
    return e;
#endif
}
static int cdn_pending(uint64_t s);
static int net_ready(uint64_t s, int want_read) {    /* 0-timeout poll of one socket */
    if (want_read && cdn_pending(s)) return 1;           /* CDN cache: a replayed response is waiting */
    hpollfd_t p; memset(&p, 0, sizeof p); p.fd = (hsock_t)s; p.events = want_read ? POLLIN : POLLOUT;
    if (hs_poll(&p, 1, 0) <= 0) return 0;
    return (p.revents & (want_read ? POLLIN : POLLOUT)) || (p.revents & (POLLERR | POLLHUP | POLLNVAL));
}
static void hs_set_nonblock(hsock_t s, int on) {
#ifdef _WIN32
    u_long m = on ? 1 : 0; ioctlsocket(s, FIONBIO, &m);
#else
    int fl = fcntl(s, F_GETFL); fcntl(s, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}
/* guest sockaddr (AF_INET 2 / AF_INET6 10, same field layout as the host) -> host. Returns host length, 0 for none, -1 bad. */
static int sa_in(uint64_t g, uint32_t glen, struct sockaddr_storage *h) {
    memset(h, 0, sizeof *h);
    if (!g || glen < 2) return 0;
    uint16_t fam = ld16(g);
    if (fam == 2) {
        if (glen < 16) return -1;
        struct sockaddr_in *a = (struct sockaddr_in *)h; a->sin_family = AF_INET;
        memcpy(&a->sin_port, HP(g + 2), 2); memcpy(&a->sin_addr, HP(g + 4), 4);
        return (int)sizeof *a;
    }
    if (fam == 10) {
        if (glen < 28) return -1;
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)h; a->sin6_family = AF_INET6;
        memcpy(&a->sin6_port, HP(g + 2), 2); memcpy(&a->sin6_flowinfo, HP(g + 4), 4);
        memcpy(&a->sin6_addr, HP(g + 8), 16); memcpy(&a->sin6_scope_id, HP(g + 24), 4);
        return (int)sizeof *a;
    }
    return -1;
}
/* host sockaddr -> guest buffer; *glen in = capacity, out = full length (as the C library does) */
static void sa_out(const struct sockaddr *h, uint64_t g, uint64_t glenp) {
    uint8_t b[28]; uint32_t len = 0; memset(b, 0, sizeof b);
    if (h->sa_family == AF_INET) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)h;
        b[0] = 2; memcpy(b + 2, &a->sin_port, 2); memcpy(b + 4, &a->sin_addr, 4); len = 16;
    } else if (h->sa_family == AF_INET6) {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)h;
        b[0] = 10; memcpy(b + 2, &a->sin6_port, 2); memcpy(b + 4, &a->sin6_flowinfo, 4);
        memcpy(b + 8, &a->sin6_addr, 16); memcpy(b + 24, &a->sin6_scope_id, 4); len = 28;
    }
    if (!glenp) return;
    uint32_t cap = ld32(glenp);
    if (g && len) memcpy(HP(g), b, cap < len ? cap : len);
    st32(glenp, len);
}
static const char *sa_text(const struct sockaddr *h, char *out, size_t n) {
    char ip[64] = "?"; int port = 0;
    if (h->sa_family == AF_INET) { const struct sockaddr_in *a = (const void *)h; inet_ntop(AF_INET, (void *)&a->sin_addr, ip, sizeof ip); port = ntohs(a->sin_port); snprintf(out, n, "%s:%d", ip, port); }
    else if (h->sa_family == AF_INET6) { const struct sockaddr_in6 *a = (const void *)h; inet_ntop(AF_INET6, (void *)&a->sin6_addr, ip, sizeof ip); port = ntohs(a->sin6_port); snprintf(out, n, "[%s]:%d", ip, port); }
    else snprintf(out, n, "(family %d)", h->sa_family);
    return out;
}
#ifdef _WIN32
/* Some content fastfiles (e.g. code_reloadable.ff) are not in the APK; the game expects them already installed from
 * the CDN. The game itself fetches hwc_override.ff from https://prod.cdni.callofduty.com/wzm/ff/<ver>/android/<name>;
 * when the game opens a missing zone/*.ff, fetch it the same way (WinHTTP = native TLS) and serve it. Downloaded
 * files are cached on disk, so this runs once per file. WZM_CDN_FETCH=0 disables; WZM_CDN_VER overrides the build id. */
static pthread_mutex_t cdn_mu = PTHREAD_MUTEX_INITIALIZER;
static char cdn_failed[128][64]; static int cdn_nfailed;
static int cdn_seen_failed(const char *name) {
    int r = 0; pthread_mutex_lock(&cdn_mu);
    for (int i = 0; i < cdn_nfailed; i++) if (!strcmp(cdn_failed[i], name)) { r = 1; break; }
    if (!r && cdn_nfailed < 128 && strlen(name) < 64) strcpy(cdn_failed[cdn_nfailed++], name);  /* reserve; cleared on success */
    pthread_mutex_unlock(&cdn_mu);
    return r;
}
static void cdn_clear_failed(const char *name) {
    pthread_mutex_lock(&cdn_mu);
    for (int i = 0; i < cdn_nfailed; i++) if (!strcmp(cdn_failed[i], name)) { cdn_failed[i][0] = 0; break; }
    pthread_mutex_unlock(&cdn_mu);
}
static int rt_cdn_fetch(const char *zonename, const char *hostpath) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("WZM_CDN_FETCH"); off = e && !strcmp(e, "0"); }
    if (off) return 0;
    const char *ver = getenv("WZM_CDN_VER"); if (!ver || !*ver) ver = "19854920";
    wchar_t wpath[600]; _snwprintf(wpath, 600, L"/wzm/ff/%hs/android/%hs", ver, zonename);
    HINTERNET s = WinHttpOpen(L"wzm-recomp", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return 0;
    int ok = 0;
    HINTERNET c = WinHttpConnect(s, L"prod.cdni.callofduty.com", 443, 0);
    if (c) {
        HINTERNET r = WinHttpOpenRequest(c, L"GET", wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (r) {
            if (WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, NULL)) {
                DWORD code = 0, len = sizeof code;
                WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
                if (code == 200) {
                    make_parents((char *)hostpath);
                    FILE *f = fopen(hostpath, "wb");
                    if (f) {
                        DWORD avail, got; static char buf[65536]; long long total = 0; ok = 1;
                        for (;;) {
                            if (!WinHttpQueryDataAvailable(r, &avail)) { ok = 0; break; }
                            if (avail == 0) break;
                            if (avail > sizeof buf) avail = sizeof buf;
                            if (!WinHttpReadData(r, buf, avail, &got)) { ok = 0; break; }
                            if (got == 0) break;
                            if (fwrite(buf, 1, got, f) != (size_t)got) { ok = 0; break; }
                            total += got;
                        }
                        fclose(f);
                        if (ok) fprintf(stderr, "[cdn] fetched %s -> %lld bytes\n", zonename, total);
                        else { remove(hostpath); fprintf(stderr, "[cdn] fetch %s failed mid-download\n", zonename); }
                    }
                } else fprintf(stderr, "[cdn] %s -> HTTP %lu (not on CDN)\n", zonename, (unsigned long)code);
            }
            WinHttpCloseHandle(r);
        }
        WinHttpCloseHandle(c);
    }
    WinHttpCloseHandle(s);
    return ok;
}
/* If gpath is a missing zone/<name>.ff opened read-only, try the CDN once; returns 1 if the file now exists on disk. */
static int rt_cdn_try(const char *gpath, const char *hp, int gflags) {
    if ((gflags & G_O_ACCMODE) != 0 || (gflags & G_O_CREAT)) return 0;
    if (!strstr(gpath, "/files/zone/")) return 0;
    const char *base = strrchr(gpath, '/'); base = base ? base + 1 : gpath;
    size_t bl = strlen(base);
    if (bl < 4 || bl >= 64 || strcmp(base + bl - 3, ".ff")) return 0;
    if (cdn_seen_failed(base)) return 0;             /* already attempted and failed */
    { extern int rt_net_is_offline(void); if (rt_net_is_offline()) return 0; }   /* WZM_OFFLINE: no downloads */
    if (rt_cdn_fetch(base, hp)) { cdn_clear_failed(base); return 1; }
    return 0;
}
#endif

/* Not-found cache (offline only): during boot the game probes the same missing content files thousands of times
 * (one shard path 651 times, 14k failed opens per boot), each costing two filesystem calls and a log line. A path
 * under .../files/ that was not found is remembered until anything is created, renamed or deleted through these
 * shims (neg_gen bump), so a file that appears later is found. Online it stays off: there a miss fetches content. */
#define NEG_SLOTS 8192
static uint64_t neg_hash[NEG_SLOTS]; static uint32_t neg_slot_gen[NEG_SLOTS]; static volatile uint32_t neg_gen = 1;
static __thread int neg_hit;           /* the last do_open answered from the cache: don't log it again */
static void neg_bump(void) { __atomic_add_fetch(&neg_gen, 1, __ATOMIC_RELEASE); }
static int neg_on(void) { static int on = -1; if (on < 0) { extern int rt_net_no_internet(void); const char *e = getenv("WZM_NEG_CACHE"); on = rt_net_no_internet() && !(e && !strcmp(e, "0")); } return on; }
static uint64_t neg_key(const char *p) { uint64_t h = 1469598103934665603ull; for (; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull; return h | 1; }
static int neg_lookup(uint64_t k) {
    uint32_t i = (uint32_t)(k >> 32) & (NEG_SLOTS - 1), g = __atomic_load_n(&neg_gen, __ATOMIC_ACQUIRE);
    for (int n = 0; n < 4; n++, i = (i + 1) & (NEG_SLOTS - 1))
        if (__atomic_load_n(&neg_hash[i], __ATOMIC_ACQUIRE) == k) return __atomic_load_n(&neg_slot_gen[i], __ATOMIC_ACQUIRE) == g;
    return 0;
}
static void neg_store(uint64_t k, uint32_t g) {
    uint32_t i = (uint32_t)(k >> 32) & (NEG_SLOTS - 1);
    for (int n = 0; n < 4; n++, i = (i + 1) & (NEG_SLOTS - 1)) {
        uint64_t cur = __atomic_load_n(&neg_hash[i], __ATOMIC_ACQUIRE);
        if (cur == k || cur == 0 || __atomic_load_n(&neg_slot_gen[i], __ATOMIC_ACQUIRE) != __atomic_load_n(&neg_gen, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&neg_slot_gen[i], 0, __ATOMIC_RELEASE); __atomic_store_n(&neg_hash[i], k, __ATOMIC_RELEASE);
            __atomic_store_n(&neg_slot_gen[i], g, __ATOMIC_RELEASE); return; }
    }
}
static int do_open_real(const char *gpath, int gflags, int mode);
extern volatile long long rt_hc_files;   /* [hitch] (rt.c) */
static int do_open(const char *gpath, int gflags, int mode) {
    __atomic_add_fetch(&rt_hc_files, 1, __ATOMIC_RELAXED);
    neg_hit = 0;
    if (gflags & G_O_CREAT) neg_bump();
    int cacheable = neg_on() && gpath && !(gflags & (G_O_CREAT | G_O_ACCMODE)) && strstr(gpath, "/files/");
    uint64_t k = 0; uint32_t g = 0;
    if (cacheable) { k = neg_key(gpath); g = __atomic_load_n(&neg_gen, __ATOMIC_ACQUIRE); if (neg_lookup(k)) { neg_hit = 1; errno = ENOENT; return -1; } }
    int r = do_open_real(gpath, gflags, mode);
    if (cacheable && r < 0 && errno == ENOENT) { int e = errno; neg_store(k, g); errno = e; }
    return r;
}
static int do_open_real(const char *gpath, int gflags, int mode) {
    char hp[2048]; rt_host_path(gpath, hp, sizeof hp);
    if (!strcmp(gpath, "/dev/null")) {
        pthread_mutex_lock(&io_mu); int fd = fd_alloc(3); if (fd >= 0) fds[fd].kind = FD_NULL; pthread_mutex_unlock(&io_mu);
        return fd;
    }
    if (!strcmp(gpath, "/dev/urandom") || !strcmp(gpath, "/dev/random")) {
        pthread_mutex_lock(&io_mu); int fd = fd_alloc(3); if (fd >= 0) fds[fd].kind = FD_RAND; pthread_mutex_unlock(&io_mu);
        return fd;
    }
    hstat_t st;
    if (h_stat(hp, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR) {
        if ((gflags & G_O_ACCMODE) != 0) { errno = EISDIR; return -1; }
        pthread_mutex_lock(&io_mu); int fd = fd_alloc(3); if (fd >= 0) fds[fd].kind = FD_DIR; pthread_mutex_unlock(&io_mu);
        return fd;
    }
    if (gflags & G_O_DIRECTORY) { errno = ENOTDIR; return -1; }
    int hf = HOST_BINARY;
    switch (gflags & G_O_ACCMODE) { case 0: hf |= O_RDONLY; break; case 1: hf |= O_WRONLY; break; default: hf |= O_RDWR; }
    if (gflags & G_O_CREAT) { hf |= O_CREAT; make_parents(hp); }
    if (gflags & G_O_EXCL) hf |= O_EXCL;
    if (gflags & G_O_TRUNC) hf |= O_TRUNC;
    if (gflags & G_O_APPEND) hf |= O_APPEND;
#ifdef _WIN32
    int h = h_open(hp, hf, _S_IREAD | _S_IWRITE);
#else
    int h = h_open(hp, hf, mode ? mode : 0644);
#endif
    (void)mode;
#ifdef _WIN32
    if (h < 0 && rt_cdn_try(gpath, hp, gflags)) h = h_open(hp, hf, _S_IREAD | _S_IWRITE);   /* fetch missing content from the CDN */
#endif
    if (h < 0) { if (errno == EMFILE) { int e = errno; pthread_mutex_lock(&io_mu); fd_census("host C runtime limit"); pthread_mutex_unlock(&io_mu); errno = e; } return -1; }
    pthread_mutex_lock(&io_mu);
    int fd = fd_alloc(3);
    if (fd >= 0) { fds[fd].kind = FD_HOST; fds[fd].host = h; fds[fd].flags = gflags; fds[fd].cloexec = !!(gflags & G_O_CLOEXEC); snprintf(fds[fd].path, sizeof fds[fd].path, "%s", gpath); }
    pthread_mutex_unlock(&io_mu);
    if (fd < 0) { h_close(h); errno = EMFILE; }
    return fd;
}
/* fastfiles (.ff) are few and are where content loading fails first: always trace their I/O */
static int is_ff(const char *p) { size_t l = p ? strlen(p) : 0; return (l > 3 && !strcmp(p + l - 3, ".ff")) || (p && strstr(p, "dcache")); }   /* + the stream disk cache */
static int ff_watched(int64_t fd) {
    fd = (int32_t)fd;
    if (fd < 0 || fd >= MAXFD) return 0;
    pthread_mutex_lock(&io_mu); int w = fds[fd].kind == FD_HOST && is_ff(fds[fd].path); pthread_mutex_unlock(&io_mu);
    return w;
}
/* diagnostic: every path the protector (libzgslppm) touches, with its caller offset, to find the failing check */
#define PIO(c, op, path) do { if (rt_caller_is_protector(c)) fprintf(stderr, "[pio] %s %s <- %s\n", (op), (path) ? (const char *)(path) : "(null)", rt_caller_desc(c)); } while (0)
static void log_open(const char *what, const char *p, int r, int gflags) {
    int e = errno;
    if (r >= 0 && is_ff(p)) fprintf(stderr, "[ff] %s %s -> fd %d\n", what, p, r);
    if (r < 0 && neg_hit && !want_log()) { errno = e; return; }       /* already logged when first missed */
    if (want_log() || (r < 0 && p && p[0] == '/')) {
        if (r < 0 && e != ENOENT) fprintf(stderr, "[io] %s %s -> %d (error %d, flags %#o)\n", what, p ? p : "(null)", r, e, gflags);
        else fprintf(stderr, "[io] %s %s -> %d%s\n", what, p ? p : "(null)", r, r < 0 ? " (not found)" : "");
    }
    errno = e;
}
/* open() statistics by area, reported with the periodic status line: the content threads open files constantly */
static const char *const io_area_name[5] = { "zone", "shard_cache", "xpak_cache", "files", "other" };
static volatile long long io_n[5], io_fail[5], io_us[5];
static int io_area(const char *p) {
    if (!p) return 4;
    if (strstr(p, "/files/zone/")) return 0;
    if (strstr(p, "/shard_cache/")) return 1;
    if (strstr(p, "/xpak_cache/")) return 2;
    if (strstr(p, "/files/")) return 3;
    return 4;
}
static int64_t io_now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
/* ---- Boot prefetch. On Windows the first open of each content file is slow (~36 ms on the dev PC, 55-75 ms on the
 * Ally: the virus scanner checks every file it has not seen yet), and the boot opens ~5,000 shards one after the other.
 * Each boot records the shards it opens until the main menu (boot_prefetch.txt next to wzm.exe); the next start opens
 * that list on [perf] prefetch_threads threads (default 16, 0 = off) in the background, so the files are already
 * checked when the game asks for them. Without a list (first start) the whole shard_cache folder is warmed. */
static volatile int pf_rec_on = 1; static pthread_mutex_t pf_mu = PTHREAD_MUTEX_INITIALIZER;
static char **pf_rec; static int pf_n, pf_cap; static uint64_t *pf_set; static int pf_setcap;
static void pf_record(const char *gpath) {
    if (!pf_rec_on) return;
    char hp[2048]; rt_host_path(gpath, hp, sizeof hp);
    uint64_t h = 1469598103934665603ull; for (const char *q = hp; *q; q++) h = (h ^ (uint8_t)*q) * 1099511628211ull; if (!h) h = 1;
    pthread_mutex_lock(&pf_mu);
    if (pf_rec_on && pf_n < 40000) {
        if (!pf_set) { pf_setcap = 1 << 17; pf_set = calloc((size_t)pf_setcap, sizeof *pf_set); }
        int dup = 0;
        if (pf_set) { for (uint32_t i = (uint32_t)h & (pf_setcap - 1);; i = (i + 1) & (pf_setcap - 1)) { if (pf_set[i] == h) { dup = 1; break; } if (!pf_set[i]) { pf_set[i] = h; break; } } }
        if (!dup) {
            if (pf_n == pf_cap) { int nc = pf_cap ? pf_cap * 2 : 4096; char **nr = realloc(pf_rec, (size_t)nc * sizeof *nr); if (nr) { pf_rec = nr; pf_cap = nc; } }
            if (pf_n < pf_cap) pf_rec[pf_n++] = strdup(hp);
        }
    }
    pthread_mutex_unlock(&pf_mu);
}
/* main menu reached (lab_offline.c): write the list for the next start and stop recording */
void rt_prefetch_boot_done(void) {
    pthread_mutex_lock(&pf_mu);
    if (!pf_rec_on) { pthread_mutex_unlock(&pf_mu); return; }
    pf_rec_on = 0;
    if (pf_n > 100) {
        FILE *f = fopen("boot_prefetch.txt.tmp", "wb");
        if (f) { for (int i = 0; i < pf_n; i++) { fputs(pf_rec[i], f); fputc('\n', f); } fclose(f); remove("boot_prefetch.txt"); rename("boot_prefetch.txt.tmp", "boot_prefetch.txt"); }
        fprintf(stderr, "[io] prefetch: boot opened %d content files; list saved for the next start\n", pf_n);
    }
    for (int i = 0; i < pf_n; i++) free(pf_rec[i]);
    free(pf_rec); pf_rec = NULL; pf_n = pf_cap = 0; free(pf_set); pf_set = NULL;
    pthread_mutex_unlock(&pf_mu);
}
#ifdef _WIN32
static char **pf_list; static int pf_total; static volatile long pf_next, pf_done, pf_left; static int64_t pf_t0;
static DWORD WINAPI pf_thread(LPVOID arg) {
    (void)arg; SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    static char buf_dummy[1]; (void)buf_dummy; char buf[4096];
    for (;;) {
        long i = InterlockedIncrement(&pf_next) - 1; if (i >= pf_total) break;
        HANDLE h = CreateFileA(pf_list[i], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (h != INVALID_HANDLE_VALUE) { DWORD got; ReadFile(h, buf, sizeof buf, &got, NULL); CloseHandle(h); InterlockedIncrement(&pf_done); }
    }
    if (InterlockedDecrement(&pf_left) == 0)
        fprintf(stderr, "[io] prefetch: %ld of %d content files opened in %lld ms\n", pf_done, pf_total, (long long)((io_now_us() - pf_t0) / 1000));
    return 0;
}
static void pf_add(const char *p, int *cap) {
    if (pf_total == *cap) { int nc = *cap ? *cap * 2 : 8192; char **nl = realloc(pf_list, (size_t)nc * sizeof *nl); if (!nl) return; pf_list = nl; *cap = nc; }
    pf_list[pf_total++] = strdup(p);
}
static void pf_scan(const char *dir, int depth, int *cap) {   /* shards sit in shard_cache\xxh64\... */
    char pat[2100], sub[2100]; snprintf(pat, sizeof pat, "%s\\*", dir);
    WIN32_FIND_DATAA fd; HANDLE fh = FindFirstFileA(pat, &fd); if (fh == INVALID_HANDLE_VALUE) return;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        snprintf(sub, sizeof sub, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (depth < 3) pf_scan(sub, depth + 1, cap); }
        else pf_add(sub, cap);
    } while (FindNextFileA(fh, &fd));
    FindClose(fh);
}
void rt_prefetch_start(void) {
    extern int rt_setting_int(const char *, const char *, int);
    int nt = rt_setting_int("perf", "prefetch_threads", 16); const char *e = getenv("WZM_PREFETCH"); if (e) nt = atoi(e);
    if (nt <= 0) return; if (nt > 64) nt = 64;
    int cap = 0; char line[2048];
    FILE *f = fopen("boot_prefetch.txt", "rb");
    if (f) { while (fgets(line, sizeof line, f)) { size_t l = strlen(line); while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0; if (l) pf_add(line, &cap); } fclose(f); }
    const char *how = "boot list";
    if (pf_total == 0) {   /* first start: every shard */
        char dir[2048]; rt_host_path("/storage/emulated/0/Android/data/com.activision.callofduty.wzm310x/files/shard_cache", dir, sizeof dir);
        pf_scan(dir, 0, &cap);
        how = "whole shard_cache folder";
    }
    if (pf_total == 0) return;
    pf_t0 = io_now_us(); pf_left = nt;
    fprintf(stderr, "[io] prefetch: opening %d content files (%s) on %d threads\n", pf_total, how, nt);
    for (int i = 0; i < nt; i++) { HANDLE t = CreateThread(NULL, 256 * 1024, pf_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL); if (t) CloseHandle(t); else InterlockedDecrement(&pf_left); }
}
#else
void rt_prefetch_start(void) {}
#endif
static int timed_open(const char *p, int fl, int mode) {
    int64_t t0 = io_now_us(); int r = do_open(p, fl, mode); int e = errno; int a = io_area(p);
    if (a == 1 && r >= 0 && pf_rec_on) pf_record(p);
    __atomic_add_fetch(&io_n[a], 1, __ATOMIC_RELAXED); if (r < 0) __atomic_add_fetch(&io_fail[a], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&io_us[a], io_now_us() - t0, __ATOMIC_RELAXED); errno = e; return r;
}
void rt_io_report(void) {
    char b[600]; int o = 0;
    for (int a = 0; a < 5; a++) if (io_n[a]) o += snprintf(b + o, sizeof b - o, " %s %lld (%lld failed, %lld ms)", io_area_name[a], io_n[a], io_fail[a], io_us[a] / 1000);
    if (o) fprintf(stderr, "[io] opens so far:%s\n", b);
}
void imp_open(Ctx *c)    { PIO(c,"open",P(0)); int r = timed_open(P(0), (int)A(1), (int)A(2)); log_open("open", P(0), r, (int)A(1)); RET(r); }
void imp___open_2(Ctx *c) { PIO(c,"open",P(0)); int r = timed_open(P(0), (int)A(1), 0); log_open("open", P(0), r, (int)A(1)); RET(r); }
void imp_openat(Ctx *c)  { PIO(c,"openat",P(1)); int r = timed_open(P(1), (int)A(2), (int)A(3)); log_open("openat", P(1), r, (int)A(2)); RET(r); }   /* dirfd ignored: absolute paths */

static void nst_close(uint64_t s);
static void fileno_drop_fd(int64_t fd);
static int do_close(int64_t fd) {
    fileno_drop_fd(fd);
    fd = (int32_t)fd;
    pthread_mutex_lock(&io_mu);
    Fd *f = fd_get(fd);
    if (!f) { pthread_mutex_unlock(&io_mu); errno = EBADF; return -1; }
    Fd copy = *f;
    if (fd >= 3) f->kind = FD_FREE;
    if (copy.kind == FD_PIPE_R) copy.pipe->readers--;
    if (copy.kind == FD_PIPE_W) copy.pipe->writers--;
    if ((copy.kind == FD_PIPE_R || copy.kind == FD_PIPE_W) && copy.pipe->readers <= 0 && copy.pipe->writers <= 0) { free(copy.pipe->buf); free(copy.pipe); }
    int last_ref = copy.kind == FD_NET && --*copy.ref == 0;
    rt_io_signal();
    pthread_mutex_unlock(&io_mu);
    if (copy.kind == FD_HOST && fd >= 3) h_close(copy.host);
    if (last_ref) { nst_close(copy.sock); hs_close((hsock_t)copy.sock); free(copy.ref); }
    return 0;
}
void imp_close(Ctx *c) { if (ff_watched((int64_t)A(0))) fprintf(stderr, "[ff] close fd %d\n", (int)A(0)); RET(do_close((int64_t)A(0))); }

static int64_t net_recv(uint64_t s, void *buf, size_t n, int hflags);
static int64_t net_send(uint64_t s, const void *buf, size_t n, int hflags);
static void nst_close(uint64_t s);
static int64_t do_read(int64_t fd, uint8_t *buf, size_t n) {
    pthread_mutex_lock(&io_mu);
    Fd *f = fd_get(fd);
    if (!f) { pthread_mutex_unlock(&io_mu); errno = EBADF; return -1; }
    if (f->kind == FD_NET) { uint64_t s = f->sock; pthread_mutex_unlock(&io_mu); return net_recv(s, buf, n, 0); }
    if (f->kind == FD_PIPE_R) {
        Pipe *p = f->pipe;
        while (p->len == 0 && p->writers > 0) {
            if (f->flags & G_O_NONBLOCK) { pthread_mutex_unlock(&io_mu); errno = EAGAIN; return -1; }
            rt_io_wait(-1);
        }
        size_t k = n < p->len ? n : p->len;
        for (size_t i = 0; i < k; i++) buf[i] = p->buf[(p->head + i) % PIPE_CAP];
        p->head = (p->head + k) % PIPE_CAP; p->len -= k;
        rt_io_signal(); pthread_mutex_unlock(&io_mu);
        return (int64_t)k;
    }
    int kind = f->kind, h = f->host;
    pthread_mutex_unlock(&io_mu);
    if (kind == FD_NULL) return 0;
    if (kind == FD_RAND) { rt_random_bytes(buf, n); return (int64_t)n; }
    if (kind == FD_DIR) { errno = EISDIR; return -1; }
    if (kind == FD_PIPE_W) { errno = EBADF; return -1; }
    int64_t total = 0;
    while (n > 0) {   /* host _read takes an unsigned int count */
        unsigned chunk = n > 0x40000000u ? 0x40000000u : (unsigned)n;
        int r = h_read(h, buf + total, chunk);
        if (r < 0) return total ? total : -1;
        if (r == 0) break;
        total += r; n -= (size_t)r;
        if ((unsigned)r < chunk) break;
    }
    return total;
}
static int64_t do_write(int64_t fd, const uint8_t *buf, size_t n) {
    pthread_mutex_lock(&io_mu);
    Fd *f = fd_get(fd);
    if (!f) { pthread_mutex_unlock(&io_mu); errno = EBADF; return -1; }
    if (f->kind == FD_NET) { uint64_t s = f->sock; pthread_mutex_unlock(&io_mu); return net_send(s, buf, n, 0); }
    if (f->kind == FD_PIPE_W) {
        Pipe *p = f->pipe; size_t done = 0;
        while (done < n) {
            if (p->readers <= 0) { pthread_mutex_unlock(&io_mu); errno = EPIPE; return done ? (int64_t)done : -1; }
            if (p->len == PIPE_CAP) {
                if (f->flags & G_O_NONBLOCK) break;
                rt_io_wait(-1); continue;
            }
            size_t room = PIPE_CAP - p->len, k = n - done < room ? n - done : room;
            for (size_t i = 0; i < k; i++) p->buf[(p->head + p->len + i) % PIPE_CAP] = buf[done + i];
            p->len += k; done += k; rt_io_signal();
        }
        pthread_mutex_unlock(&io_mu);
        if (!done && n) { errno = EAGAIN; return -1; }
        return (int64_t)done;
    }
    int kind = f->kind, h = f->host;
    pthread_mutex_unlock(&io_mu);
    if (kind == FD_NULL || kind == FD_RAND) return (int64_t)n;
    if (kind != FD_HOST) { errno = EBADF; return -1; }
    if (h == 1 || h == 2) { FILE *o = h == 1 ? stdout : stderr; size_t w = fwrite(buf, 1, n, o); fflush(o); return (int64_t)w; }
    int64_t total = 0;
    while (n > 0) {
        unsigned chunk = n > 0x40000000u ? 0x40000000u : (unsigned)n;
        int r = h_write(h, buf + total, chunk);
        if (r < 0) return total ? total : -1;
        total += r; n -= (size_t)r;
        if (r == 0) break;
    }
    return total;
}
void imp_read(Ctx *c)       {
    rt_wait_begin(c, "read"); int64_t r = do_read((int64_t)A(0), P(1), (size_t)A(2)); int e = errno; rt_wait_end();
    if (ff_watched((int64_t)A(0))) {
        char hx[3 * 16 + 1] = ""; const uint8_t *bb = P(1);
        for (int k = 0; k < 16 && k < r; k++) snprintf(hx + 3 * k, 4, " %02x", bb[k]);
        fprintf(stderr, "[ff] read fd %d, %llu bytes -> %lld%s%s\n", (int)A(0), (unsigned long long)A(2), (long long)r, r < 0 ? " (error)" : r > 0 ? ", first bytes" : "", hx);
    }
    errno = e; RET(r);
}
void imp___read_chk(Ctx *c) { imp_read(c); }   /* (fd, buf, count, buflen): same as read */
void imp_write(Ctx *c)      {
    int64_t r = do_write((int64_t)A(0), P(1), (size_t)A(2)); int e = errno;
    if (ff_watched((int64_t)A(0))) { static int n = 0; if (n < 400) { n++; fprintf(stderr, "[ff] write fd %d, %llu bytes -> %lld%s\n", (int)A(0), (unsigned long long)A(2), (long long)r, r < 0 ? " (error)" : ""); } }
    errno = e; RET(r);
}
void imp___write_chk(Ctx *c){ RET(do_write((int64_t)A(0), P(1), (size_t)A(2))); }

static int host_of(int64_t fd) {
    pthread_mutex_lock(&io_mu); Fd *f = fd_get(fd); int h = (f && f->kind == FD_HOST) ? f->host : -1; pthread_mutex_unlock(&io_mu);
    return h;
}
static int64_t do_lseek(int64_t fd, int64_t off, int whence) {
    int h = host_of(fd);
    if (h < 0) { Fd *f = fd_get(fd); if (f && (f->kind == FD_NULL || f->kind == FD_RAND)) return 0; errno = f ? ESPIPE : EBADF; return -1; }
    return (int64_t)h_lseek(h, off, whence);
}
void imp_lseek(Ctx *c)   {
    int64_t r = do_lseek((int64_t)A(0), (int64_t)A(1), (int)A(2)); int e = errno;
    if (ff_watched((int64_t)A(0))) fprintf(stderr, "[ff] lseek fd %d, %lld whence %d -> %lld\n", (int)A(0), (long long)A(1), (int)A(2), (long long)r);
    errno = e; RET(r);
}
void imp_lseek64(Ctx *c) { imp_lseek(c); }
static int64_t do_pread(int64_t fd, void *buf, size_t n, int64_t off) {
    int h = host_of(fd); if (h < 0) { errno = EBADF; return -1; }
#ifdef _WIN32
    HANDLE hh = (HANDLE)_get_osfhandle(h); OVERLAPPED ov; memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)((uint64_t)off >> 32);
    DWORD got = 0;
    if (!ReadFile(hh, buf, n > 0x7fffffff ? 0x7fffffff : (DWORD)n, &got, &ov)) { if (GetLastError() == ERROR_HANDLE_EOF) return 0; errno = EIO; return -1; }
    return (int64_t)got;
#else
    return (int64_t)pread(h, buf, n, off);
#endif
}
void imp_pread(Ctx *c)       {
    int64_t r = do_pread((int64_t)A(0), P(1), (size_t)A(2), (int64_t)A(3)); int e = errno;
    if (ff_watched((int64_t)A(0))) fprintf(stderr, "[ff] pread fd %d, %llu bytes at %lld -> %lld\n", (int)A(0), (unsigned long long)A(2), (long long)A(3), (long long)r);
    if (r <= 0 && A(2)) {   /* a failing read makes the shard FS retry forever: always log the first ones */
        static int nfail = 0;
        if (nfail < 60) { nfail++; pthread_mutex_lock(&io_mu); Fd *f = fd_get((int64_t)A(0)); const char *pth = (f && f->kind == FD_HOST) ? f->path : "(not a host file)";
            fprintf(stderr, "[io] pread FAILED fd %d (%s), %llu bytes at %lld -> %lld errno %d\n", (int)A(0), pth ? pth : "?", (unsigned long long)A(2), (long long)A(3), (long long)r, e);
            pthread_mutex_unlock(&io_mu); }
    }
    errno = e; RET(r);
}
void imp___pread_chk(Ctx *c) { imp_pread(c); }  /* (fd, buf, count, offset, buflen) */
void imp_fsync(Ctx *c) { (void)c; RET(0); }
void imp_ftruncate(Ctx *c) {
    int h = host_of((int64_t)A(0)); if (h < 0) FAIL(EBADF);
#ifdef _WIN32
    { int r = _chsize_s(h, (__int64)A(1)) == 0 ? 0 : -1;
      if (ff_watched((int64_t)A(0))) fprintf(stderr, "[ff] ftruncate fd %d to %lld -> %d\n", (int)A(0), (long long)A(1), r);
      RET(r); return; }
#else
    RET(ftruncate(h, (off_t)A(1)));
#endif
}

/* ---------------- pipe / fcntl / dup / poll ---------------- */
static int make_pipe(uint64_t out, int flags) {
    Pipe *p = calloc(1, sizeof *p); p->buf = malloc(PIPE_CAP); p->readers = 1; p->writers = 1;
    pthread_mutex_lock(&io_mu);
    int r = fd_alloc(3); if (r >= 0) fds[r].kind = FD_PIPE_R;
    int w = r >= 0 ? fd_alloc(r + 1) : -1;
    if (r < 0 || w < 0) { if (r >= 0) fds[r].kind = FD_FREE; pthread_mutex_unlock(&io_mu); free(p->buf); free(p); errno = EMFILE; return -1; }
    fds[r].pipe = p; fds[w].kind = FD_PIPE_W; fds[w].pipe = p;
    fds[r].flags = fds[w].flags = flags & G_O_NONBLOCK;
    pthread_mutex_unlock(&io_mu);
    st32(out, (uint32_t)r); st32(out + 4, (uint32_t)w);
    if (want_log()) fprintf(stderr, "[io] pipe -> %d,%d\n", r, w);
    return 0;
}
void imp_pipe(Ctx *c)  { RET(make_pipe(A(0), 0)); }
void imp_pipe2(Ctx *c) { RET(make_pipe(A(0), (int)A(1))); }
void imp_fcntl(Ctx *c) {
    int64_t fd = (int64_t)A(0); int cmd = (int)A(1); uint64_t arg = A(2);
    pthread_mutex_lock(&io_mu);
    Fd *f = fd_get(fd);
    if (!f) { pthread_mutex_unlock(&io_mu); FAIL(EBADF); }
    int64_t r = 0;
    switch (cmd) {
    case 0: case 1030: {                                 /* F_DUPFD, F_DUPFD_CLOEXEC */
        int n = fd_alloc((int)arg); if (n < 0) { r = -1; errno = EMFILE; break; }
        fds[n] = *f; if (f->kind == FD_PIPE_R) f->pipe->readers++; if (f->kind == FD_PIPE_W) f->pipe->writers++;
        if (f->kind == FD_NET) ++*f->ref;
        fds[n].cloexec = cmd == 1030;
        if (f->kind == FD_HOST && f->host > 2) {
#ifdef _WIN32
            fds[n].host = _dup(f->host);
#else
            fds[n].host = dup(f->host);
#endif
        }
        r = n; break; }
    case 1: r = f->cloexec ? 1 : 0; break;              /* F_GETFD */
    case 2: f->cloexec = (int)(arg & 1); break;         /* F_SETFD */
    case 3: r = f->flags; break;                         /* F_GETFL */
    case 4: f->flags = (f->flags & ~G_O_NONBLOCK) | ((int)arg & G_O_NONBLOCK);           /* F_SETFL */
        if (f->kind == FD_NET) hs_set_nonblock((hsock_t)f->sock, !!(f->flags & G_O_NONBLOCK));
        break;
    default: r = 0; break;                               /* locks etc.: pretend success */
    }
    pthread_mutex_unlock(&io_mu);
    RET(r);
}
void imp_dup(Ctx *c) { uint64_t fd = A(0); c->x[1] = 0; c->x[2] = 0; c->x[0] = fd; imp_fcntl(c); }
void imp_ioctl(Ctx *c) {
    int64_t fd = (int64_t)A(0); uint64_t req = A(1);
    if (req == 0x541B) {                                 /* FIONREAD */
        pthread_mutex_lock(&io_mu); Fd *f = fd_get(fd); int n = (f && f->kind == FD_PIPE_R) ? (int)f->pipe->len : 0;
        if (f && f->kind == FD_NET) {
#ifdef _WIN32
            u_long v = 0; ioctlsocket((hsock_t)f->sock, FIONREAD, &v); n = (int)v;
#else
            int v = 0; ioctl((hsock_t)f->sock, FIONREAD, &v); n = v;
#endif
        }
        pthread_mutex_unlock(&io_mu);
        st32(A(2), (uint32_t)n); RET(0); return;
    }
    if (req == 0x5421) {                                 /* FIONBIO */
        pthread_mutex_lock(&io_mu); Fd *f = fd_get(fd);
        if (f) f->flags = ld32(A(2)) ? (f->flags | G_O_NONBLOCK) : (f->flags & ~G_O_NONBLOCK);
        if (f && f->kind == FD_NET) hs_set_nonblock((hsock_t)f->sock, !!(f->flags & G_O_NONBLOCK));
        pthread_mutex_unlock(&io_mu); RET(0); return;
    }
    FAIL(ENOTTY);
}
/* struct pollfd { int fd; short events; short revents; }  POLLIN 1, POLLPRI 2, POLLOUT 4, POLLERR 8, POLLHUP 0x10, POLLNVAL 0x20
 * Pipes/files are checked under io_mu; sockets with the host poll. Without sockets the wait is the io condition
 * variable (no lost wake-ups: the check and the wait happen under the same lock). With sockets only, the host poll
 * waits for the whole time; with both, the host poll waits in 10 ms slices so pipe activity is seen promptly. */
static int64_t do_poll(uint64_t pfds, uint64_t n, int ms) {
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    hpollfd_t small[16], *hp = n <= 16 ? small : malloc(sizeof *hp * n);
    uint64_t sidx_small[16], *sidx = n <= 16 ? sidx_small : malloc(sizeof *sidx * n);
    int64_t result;
    for (;;) {
        int ready = 0, nsock = 0, nother = 0;
        pthread_mutex_lock(&io_mu);
        for (uint64_t i = 0; i < n; i++) {
            uint64_t e = pfds + 8 * i; int fd = (int)ld32(e); uint16_t ev = ld16(e + 4), rev = 0;
            if (fd < 0) { st16(e + 6, 0); continue; }
            Fd *f = fd_get(fd);
            if (!f) rev = 0x20;
            else if (f->kind == FD_NET && (ev & 1) && cdn_pending(f->sock)) {   /* CDN cache: replayed response queued */
                rev = 1 | ((ev & 4) ? 4 : 0);
            }
            else if (f->kind == FD_NET) {
                memset(&hp[nsock], 0, sizeof hp[nsock]); hp[nsock].fd = (hsock_t)f->sock;
                hp[nsock].events = (short)(((ev & 1) ? POLLIN : 0) | ((ev & 4) ? POLLOUT : 0));
                if (!hp[nsock].events) hp[nsock].events = POLLIN;     /* still learn about errors / hang-up */
                sidx[nsock++] = i; st16(e + 6, 0); continue;
            } else {
                nother++;
                if ((ev & 1) && rt_fd_ready(fd, 1)) rev |= 1;
                if ((ev & 4) && rt_fd_ready(fd, 0)) rev |= 4;
                if (f->kind == FD_PIPE_R && f->pipe->writers == 0) rev |= 0x10;
            }
            st16(e + 6, rev); if (rev) ready++;
        }
        int left = -1;
        if (ms >= 0) {
            struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1);
            int64_t el = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
            left = el >= ms ? 0 : (int)(ms - el);
        }
        if (!nsock) {
            if (ready || left == 0) { pthread_mutex_unlock(&io_mu); result = ready; break; }
            rt_io_wait(left);
            pthread_mutex_unlock(&io_mu);
            continue;
        }
        pthread_mutex_unlock(&io_mu);
        int wait_ms = ready ? 0 : (nother ? (left < 0 || left > 10 ? 10 : left) : left);
        int r = hs_poll(hp, nsock, wait_ms);
        if (r < 0) { int e = hs_err(); if (lx_net(e) != 4) { errno = lx_net(e); result = -1; break; } r = 0; }
        for (int k = 0; k < nsock && r > 0; k++) {
            short hr = hp[k].revents; if (!hr) continue;
            uint64_t e = pfds + 8 * sidx[k]; uint16_t ev = ld16(e + 4), rev = 0;
            if ((hr & POLLIN) && (ev & 1)) rev |= 1;
            if ((hr & POLLOUT) && (ev & 4)) rev |= 4;
            if (hr & POLLERR) rev |= 8;
            if (hr & POLLHUP) rev |= 0x10;
            if (hr & POLLNVAL) rev |= 0x20;
            st16(e + 6, rev); if (rev) ready++;
        }
        if (ready || left == 0) { result = ready; break; }
    }
    if (hp != small) free(hp);
    if (sidx != sidx_small) free(sidx);
    return result;
}
void imp_poll(Ctx *c)       { rt_wait_begin(c, "poll"); int64_t r = do_poll(A(0), A(1), (int)A(2)); rt_wait_end(); RET(r); }
void imp___poll_chk(Ctx *c) { RET(do_poll(A(0), A(1), (int)A(2))); }

/* ---------------- stat ---------------- */
/* bionic arm64 struct stat (128 bytes) */
static void put_stat(uint64_t g, const hstat_t *s) {
    memset(HP(g), 0, 128);
    st64(g + 0, 1); st64(g + 8, (uint64_t)s->st_ino);
    uint32_t mode = (uint32_t)s->st_mode & 0777;
    switch (s->st_mode & S_IFMT) { case S_IFDIR: mode |= 0040000; break; case S_IFREG: mode |= 0100000; break; default: mode |= 0020000; }
#ifdef _WIN32
    if ((mode & 0170000) == 0040000) mode |= 0755; else mode |= 0644;
#endif
    st32(g + 16, mode); st32(g + 20, 1); st32(g + 24, 10000); st32(g + 28, 10000);
    st64(g + 48, (uint64_t)s->st_size); st32(g + 56, 4096); st64(g + 64, ((uint64_t)s->st_size + 511) / 512);
    st64(g + 72, (uint64_t)s->st_atime); st64(g + 88, (uint64_t)s->st_mtime); st64(g + 104, (uint64_t)s->st_ctime);
}
static void put_fake_stat(uint64_t g, uint32_t mode, uint64_t size) {
    memset(HP(g), 0, 128); st64(g, 1); st32(g + 16, mode); st32(g + 20, 1); st64(g + 48, size); st32(g + 56, 4096);
}
/* Missing-file cache for stat/access (online too): the game polls some missing content files hundreds of times a
 * second (zone/mp_mgl_hardhat_base.ff ~800 stats/s in the menu), each one a filesystem call plus an unbuffered [ff]
 * log line (~20 % of the main thread). A path under .../files/ that was not found answers "not found" from here for
 * SM_TTL_MS, or until something is created/renamed/deleted through these shims (neg_gen). The short lifetime covers
 * files that appear without passing the shims (CDN downloads). The log prints the first SM_LOG_FIRST misses of a
 * path, then one summary line per SM_LOG_MS. WZM_STAT_CACHE=0 turns the cache off (the log limit stays). */
#define SM_SLOTS 1024
#define SM_TTL_MS 250
#define SM_LOG_FIRST 3
#define SM_LOG_MS 30000
static struct { uint64_t k, t, tlog; uint32_t gen, n, nlogged; } sm_tab[SM_SLOTS];
static pthread_mutex_t sm_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread uint64_t sm_last;      /* key of the path the last do_stat looked at (0 = not cacheable) */
static uint64_t sm_now(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}
static int sm_enabled(void) { static int on = -1; if (on < 0) { const char *e = getenv("WZM_STAT_CACHE"); on = !(e && !strcmp(e, "0")); } return on; }
static uint64_t sm_key(const char *gp) { return (gp && strstr(gp, "/files/")) ? neg_key(gp) : 0; }
static int sm_hit(uint64_t k) {        /* 1 = this path was missing a moment ago: skip the filesystem */
    if (!sm_enabled()) return 0;
    uint64_t now = sm_now(); uint32_t g = __atomic_load_n(&neg_gen, __ATOMIC_ACQUIRE); int hit;
    pthread_mutex_lock(&sm_mu);
    __typeof__(sm_tab[0]) *s = &sm_tab[(uint32_t)(k >> 32) & (SM_SLOTS - 1)];
    hit = s->k == k && s->gen == g && now - s->t < SM_TTL_MS;
    if (hit) s->n++;
    pthread_mutex_unlock(&sm_mu);
    return hit;
}
static void sm_store(uint64_t k, uint32_t g) {   /* a real lookup just said "not found" */
    uint64_t now = sm_now();
    pthread_mutex_lock(&sm_mu);
    __typeof__(sm_tab[0]) *s = &sm_tab[(uint32_t)(k >> 32) & (SM_SLOTS - 1)];
    if (s->k != k) { s->k = k; s->n = 0; s->nlogged = 0; s->tlog = now; }
    s->t = now; s->gen = g; s->n++;
    pthread_mutex_unlock(&sm_mu);
}
static int sm_log(uint64_t k, unsigned *rep) {   /* 1 = log this miss, 2 = log a summary of *rep misses, 0 = quiet */
    uint64_t now = sm_now(); int r = 1;
    pthread_mutex_lock(&sm_mu);
    __typeof__(sm_tab[0]) *s = &sm_tab[(uint32_t)(k >> 32) & (SM_SLOTS - 1)];
    if (s->k == k) {
        if (s->n <= SM_LOG_FIRST) { s->nlogged = s->n; r = 1; }
        else if (now - s->tlog >= SM_LOG_MS) { *rep = s->n - s->nlogged; s->nlogged = s->n; s->tlog = now; r = 2; }
        else r = 0;
    }
    pthread_mutex_unlock(&sm_mu);
    return r;
}
static int do_stat(const char *gp, uint64_t out) {
    if (!gp) { errno = EFAULT; return -1; }
    if (!strcmp(gp, "/dev/null")) { put_fake_stat(out, 0020666, 0); return 0; }
    char hp[2048]; rt_host_path(gp, hp, sizeof hp);
    size_t l = strlen(hp); while (l > 1 && (hp[l - 1] == '/' || hp[l - 1] == '\\')) hp[--l] = 0;   /* Windows stat rejects a trailing slash */
    uint64_t k = sm_key(gp); uint32_t g = __atomic_load_n(&neg_gen, __ATOMIC_ACQUIRE);
    sm_last = k;
    if (k && sm_hit(k)) { errno = ENOENT; return -1; }
    hstat_t s; if (h_stat(hp, &s) != 0) { int e = errno; if (want_log()) fprintf(stderr, "[io] stat %s -> not found\n", gp); if (k && e == ENOENT) sm_store(k, g); errno = e; return -1; }
    put_stat(out, &s); return 0;
}
/* who keeps asking for a missing fastfile: guest return address + the frame-pointer chain, with the first logged misses */
static __thread Ctx *sm_ctx;
static void sm_trace(const char *gp) {
#ifdef _WIN32
    Ctx *c = sm_ctx; if (!c) return;
    extern uint64_t rt_img_size_get(void); uint64_t isz = rt_img_size_get();
    char chain[400]; int o = 0; uint64_t fp = c->x[29]; chain[0] = 0;
    for (int q = 0; q < 14 && fp && !(fp & 7) && !IsBadReadPtr((void *)(uintptr_t)fp, 16); q++) {
        uint64_t lr2 = ((uint64_t *)(uintptr_t)fp)[1], nfp = ((uint64_t *)(uintptr_t)fp)[0];
        if (lr2 >= rt_img_base && lr2 < rt_img_base + isz) o += snprintf(chain + o, sizeof chain - o, " <- 0x%llx", (unsigned long long)(lr2 - rt_img_base));
        if (nfp <= fp || o > (int)sizeof chain - 24) break; fp = nfp;
    }
    fprintf(stderr, "[ff] missing-file check for %s comes from %s via%s\n", gp, rt_caller_desc(c), chain);
#else
    (void)gp;
#endif
}
static int do_stat_ff(const char *what, const char *gp, uint64_t out) {
    sm_last = 0;
    int r = do_stat(gp, out); int e = errno;
    if (is_ff(gp)) {
        unsigned rep = 0; int lg = (r < 0 && sm_last) ? sm_log(sm_last, &rep) : 1;
        if (lg == 1) fprintf(stderr, "[ff] %s %s -> %d, size %lld\n", what, gp, r, r == 0 ? (long long)ld64(out + 48) : -1LL);
        if (lg == 1 && r < 0 && sm_last) sm_trace(gp);
        else if (lg == 2) fprintf(stderr, "[ff] %s %s -> -1, still missing (%u more checks in the last %d s)\n", what, gp, rep, SM_LOG_MS / 1000);
    }
    errno = e; return r;
}
void imp_stat(Ctx *c)  { PIO(c,"stat",P(0)); sm_ctx = c; RET(do_stat_ff("stat", P(0), A(1))); }
void imp_lstat(Ctx *c) { PIO(c,"lstat",P(0)); sm_ctx = c; RET(do_stat_ff("lstat", P(0), A(1))); }
void imp_fstatat(Ctx *c) { PIO(c,"fstatat",P(1)); sm_ctx = c; RET(do_stat_ff("fstatat", P(1), A(2))); }
void imp_fstat(Ctx *c) {
    int64_t fd = (int64_t)A(0);
    pthread_mutex_lock(&io_mu); Fd *f = fd_get(fd); Fd copy = f ? *f : (Fd){0}; pthread_mutex_unlock(&io_mu);
    if (!f) FAIL(EBADF);
    if (copy.kind == FD_PIPE_R || copy.kind == FD_PIPE_W) { put_fake_stat(A(1), 0010600, 0); RET(0); return; }
    if (copy.kind == FD_NULL || copy.kind == FD_RAND) { put_fake_stat(A(1), 0020666, 0); RET(0); return; }
    if (copy.kind == FD_DIR) { put_fake_stat(A(1), 0040755, 4096); RET(0); return; }
    if (copy.kind == FD_NET) { put_fake_stat(A(1), 0140777, 0); RET(0); return; }
    hstat_t s; if (h_fstat(copy.host, &s) != 0) FAIL(EBADF);
    if (is_ff(copy.path)) fprintf(stderr, "[ff] fstat fd %d -> size %lld\n", (int)fd, (long long)s.st_size);
    put_stat(A(1), &s); RET(0);
}
void imp_access(Ctx *c) {
    PIO(c,"access",P(0));
    char hp[2048]; rt_host_path(P(0), hp, sizeof hp);
    size_t l = strlen(hp); while (l > 1 && (hp[l - 1] == '/' || hp[l - 1] == '\\')) hp[--l] = 0;
    uint64_t k = sm_key(P(0)); uint32_t g = __atomic_load_n(&neg_gen, __ATOMIC_ACQUIRE);
    if (k && sm_hit(k)) { errno = ENOENT; RET(-1); return; }
    int r = h_access(hp, 0);                             /* existence; permissions are not modelled */
    if (r != 0 && k && errno == ENOENT) { sm_store(k, g); errno = ENOENT; }
    if (want_log()) { int e = errno; fprintf(stderr, "[io] access %s -> %d\n", (char *)P(0), r); errno = e; }
    RET(r);
}
/* struct statfs / statvfs: report 64 GB free in 4 KB blocks */
void imp_statfs(Ctx *c)  { memset(P(1), 0, 120); st64(A(1), 0xEF53); st64(A(1) + 8, 4096); st64(A(1) + 16, 1ull << 24); st64(A(1) + 24, 1ull << 24); st64(A(1) + 32, 1ull << 24); RET(0); }
void imp_statvfs(Ctx *c) { memset(P(1), 0, 112); st64(A(1), 4096); st64(A(1) + 8, 4096); st64(A(1) + 16, 1ull << 24); st64(A(1) + 24, 1ull << 24); st64(A(1) + 32, 1ull << 24); RET(0); }
void imp_mkdir(Ctx *c) {
    neg_bump();
    char hp[2048]; rt_host_path(P(0), hp, sizeof hp); make_parents(hp);
    int r = h_mkdir(hp, (int)A(1)); RET(r);
}
void imp_rmdir(Ctx *c)  { neg_bump(); char hp[2048]; rt_host_path(P(0), hp, sizeof hp); RET(h_rmdir(hp)); }
void imp_unlink(Ctx *c) { neg_bump(); char hp[2048]; rt_host_path(P(0), hp, sizeof hp); RET(h_unlink(hp)); }
void imp_remove(Ctx *c) { neg_bump(); char hp[2048]; rt_host_path(P(0), hp, sizeof hp); RET(remove(hp) == 0 ? 0 : h_rmdir(hp)); }
void imp_rename(Ctx *c) {
    neg_bump();
    char a[2048], b[2048]; rt_host_path(P(0), a, sizeof a); rt_host_path(P(1), b, sizeof b);
#ifdef _WIN32
    RET(MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING) ? 0 : -1);
#else
    RET(rename(a, b));
#endif
}
void imp_fchmod(Ctx *c) { (void)c; RET(0); }
void imp_utime(Ctx *c)  { (void)c; RET(0); }

/* ---------------- directories ----------------
 * DIR* is a host object holding the whole listing; dirent is bionic arm64:
 * { u64 d_ino; s64 d_off; u16 d_reclen; u8 d_type; char d_name[256]; } (280 bytes) */
typedef struct { char **names; uint8_t *types; int n, pos; uint8_t ent[280] __attribute__((aligned(8))); } GDir;
static void dir_add(GDir *d, const char *name, int isdir) {
    d->names = realloc(d->names, sizeof(char *) * (d->n + 1)); d->types = realloc(d->types, d->n + 1);
    d->names[d->n] = strdup(name); d->types[d->n] = isdir ? 4 : 8; d->n++;
}
void imp_opendir(Ctx *c) {
    char hp[2048]; rt_host_path(P(0), hp, sizeof hp);
    GDir *d = calloc(1, sizeof *d);
#ifdef _WIN32
    char pat[2100]; snprintf(pat, sizeof pat, "%s\\*", hp);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { free(d); if (want_log()) fprintf(stderr, "[io] opendir %s -> not found\n", (char *)P(0)); errno = ENOENT; RET(0); return; }
    do dir_add(d, fd.cFileName, !!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)); while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *h = opendir(hp);
    if (!h) { free(d); errno = ENOENT; RET(0); return; }
    struct dirent *e; while ((e = readdir(h))) dir_add(d, e->d_name, e->d_type == DT_DIR);
    closedir(h);
#endif
    c->x[0] = (uint64_t)(uintptr_t)d;
}
void imp_readdir(Ctx *c) {
    GDir *d = P(0); if (!d || d->pos >= d->n) { RET(0); return; }
    uint64_t e = (uint64_t)(uintptr_t)d->ent; memset(d->ent, 0, sizeof d->ent);
    st64(e, (uint64_t)d->pos + 1); st64(e + 8, (uint64_t)d->pos + 1); st16(e + 16, 280); st8(e + 18, d->types[d->pos]);
    snprintf((char *)d->ent + 19, 256, "%s", d->names[d->pos]); d->pos++;
    c->x[0] = e;
}
void imp_closedir(Ctx *c) {
    GDir *d = P(0); if (d) { for (int i = 0; i < d->n; i++) free(d->names[i]); free(d->names); free(d->types); free(d); }
    RET(0);
}

/* ---------------- stdio FILE* ---------------- */
static FILE *F(Ctx *c, int i) { return rt_host_file(c->x[i]); }
void imp_fopen(Ctx *c) {
    PIO(c,"fopen",P(0));
    char hp[2048]; rt_host_path(P(0), hp, sizeof hp);
    char mode[16]; size_t k = 0;
    for (const char *m = P(1); *m && k < sizeof mode - 2; m++) if (*m != 'e' && *m != 'b') mode[k++] = *m;   /* 'e' = O_CLOEXEC */
    mode[k++] = 'b'; mode[k] = 0;
    if (strchr(mode, 'w') || strchr(mode, 'a')) make_parents(hp);
    if (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) neg_bump();
    FILE *f = fopen(hp, mode);
    if (want_log()) fprintf(stderr, "[io] fopen %s (%s) -> %s\n", (char *)P(0), (char *)P(1), f ? "ok" : "not found");
    c->x[0] = (uint64_t)(uintptr_t)f;
}
void imp_fdopen(Ctx *c) {
    int h = host_of((int64_t)A(0));
    if (h < 0) { errno = EBADF; RET(0); return; }
#ifdef _WIN32
    int d = _dup(h); FILE *f = _fdopen(d, P(1));
#else
    int d = dup(h); FILE *f = fdopen(d, P(1));
#endif
    c->x[0] = (uint64_t)(uintptr_t)f;
}
void imp_freopen(Ctx *c) { char hp[2048]; rt_host_path(P(0), hp, sizeof hp); c->x[0] = (uint64_t)(uintptr_t)freopen(hp, P(1), F(c, 2)); }
void imp_tmpfile(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)tmpfile(); }
/* fileno(): one guest descriptor per FILE, made on first use and closed with the FILE. (It used to make a new
 * descriptor on every call; the game calls fileno() for each read, so the 4096-entry table filled up after a few
 * minutes -- then every open failed, content stopped loading and std::random_device threw.) */
static struct { FILE *f; int fd; } fileno_map[1024]; static int nfileno_map;
static int do_close(int64_t fd);
static void fileno_forget(FILE *f) {   /* io_mu not held */
    int fd = -1;
    pthread_mutex_lock(&io_mu);
    for (int i = 0; i < nfileno_map; i++) if (fileno_map[i].f == f) { fd = fileno_map[i].fd; fileno_map[i] = fileno_map[--nfileno_map]; break; }
    pthread_mutex_unlock(&io_mu);
    if (fd >= 0) do_close(fd);
}
static void fileno_drop_fd(int64_t fd) {   /* the guest closed a fileno() descriptor itself */
    pthread_mutex_lock(&io_mu);
    for (int i = 0; i < nfileno_map; i++) if (fileno_map[i].fd == (int)fd) { fileno_map[i] = fileno_map[--nfileno_map]; break; }
    pthread_mutex_unlock(&io_mu);
}
/* fclose(NULL) (the game closes the result of a failed fopen of /proc/self/smaps_rollup at boot): EOF instead of the
 * CRT's invalid-parameter path, which the RenderDoc capture layer turns into a fatal crash dump. */
void imp_fclose(Ctx *c)  { FILE *f = F(c, 0); if (!f) { RET(-1); return; } if (f == stdout || f == stderr || f == stdin) { RET(0); return; } fileno_forget(f); RET(fclose(f)); }
void imp_fread(Ctx *c)   { RET(fread(P(0), (size_t)A(1), (size_t)A(2), F(c, 3))); }
void imp___fread_chk(Ctx *c) { RET(fread(P(0), (size_t)A(1), (size_t)A(2), F(c, 3))); }   /* bionic: (buf, size, count, fp, buf_size) */
void imp_fwrite(Ctx *c)  { RET(fwrite(P(0), (size_t)A(1), (size_t)A(2), F(c, 3))); }
void imp___fwrite_chk(Ctx *c) { RET(fwrite(P(0), (size_t)A(1), (size_t)A(2), F(c, 3))); }   /* bionic: (buf, size, count, fp, buf_size) */
void imp_fseek(Ctx *c)   {
#ifdef _WIN32
    RET(_fseeki64(F(c, 0), (int64_t)A(1), (int)A(2)));
#else
    RET(fseeko(F(c, 0), (off_t)A(1), (int)A(2)));
#endif
}
void imp_fseeko(Ctx *c)  { imp_fseek(c); }
void imp_ftell(Ctx *c)   {
#ifdef _WIN32
    RET(_ftelli64(F(c, 0)));
#else
    RET(ftello(F(c, 0)));
#endif
}
void imp_ftello(Ctx *c)  { imp_ftell(c); }
void imp_rewind(Ctx *c)  { rewind(F(c, 0)); }
void imp_fflush(Ctx *c)  { RET(fflush(c->x[0] ? F(c, 0) : NULL)); }
void imp_feof(Ctx *c)    { RET(feof(F(c, 0))); }
void imp_ferror(Ctx *c)  { RET(ferror(F(c, 0))); }
void imp_clearerr(Ctx *c){ clearerr(F(c, 0)); }
void imp_fileno(Ctx *c)  {   /* give the guest a descriptor that refers to the same host file */
    FILE *f = F(c, 0);
    if (f == stdin) { RET(0); return; } if (f == stdout) { RET(1); return; } if (f == stderr) { RET(2); return; }
    pthread_mutex_lock(&io_mu);
    for (int i = 0; i < nfileno_map; i++) if (fileno_map[i].f == f) { int fd = fileno_map[i].fd; pthread_mutex_unlock(&io_mu); RET(fd); return; }
#ifdef _WIN32
    int h = _dup(_fileno(f));
#else
    int h = dup(fileno(f));
#endif
    int fd = fd_alloc(3); if (fd >= 0) { fds[fd].kind = FD_HOST; fds[fd].host = h; snprintf(fds[fd].path, sizeof fds[fd].path, "(fileno)"); }
    if (fd >= 0 && nfileno_map < 1024) { fileno_map[nfileno_map].f = f; fileno_map[nfileno_map].fd = fd; nfileno_map++; }
    pthread_mutex_unlock(&io_mu);
    RET(fd);
}
void imp_fgetc(Ctx *c)   { RET(fgetc(F(c, 0))); }
void imp_getc(Ctx *c)    { RET(fgetc(F(c, 0))); }
void imp_ungetc(Ctx *c)  { RET(ungetc((int)A(0), F(c, 1))); }
void imp_fgets(Ctx *c)   { char *r = fgets(P(0), (int)A(1), F(c, 2)); c->x[0] = r ? A(0) : 0; }
void imp_fputc(Ctx *c)   { RET(fputc((int)A(0), F(c, 1))); }
void imp_fputs(Ctx *c)   { RET(fputs(P(0), F(c, 1))); }
void imp_puts(Ctx *c)    { RET(puts(P(0))); }
void imp_putchar(Ctx *c) { RET(putchar((int)A(0))); }
void imp_perror(Ctx *c)  { fprintf(stderr, "[guest] %s: %s\n", A(0) ? (char *)P(0) : "", strerror(errno)); }
void imp_setvbuf(Ctx *c) { (void)c; RET(0); }   /* keep the host's buffering */
void imp_mkstemp(Ctx *c) {
    char *t = P(0); size_t l = strlen(t);
    for (int tries = 0; tries < 100; tries++) {
        for (size_t i = l >= 6 ? l - 6 : 0; i < l; i++) t[i] = "abcdefghijklmnopqrstuvwxyz0123456789"[rand() % 36];
        int fd = do_open(t, 2 | G_O_CREAT | G_O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) { RET(fd); return; }
    }
    FAIL(EEXIST);
}

/* ---------------- memory mapping ----------------
 * Guest addresses are host addresses, so mappings are real host memory.
 * Linux: forwarded to the host (same flag values on x86-64). Windows: PROT_NONE reserves address space,
 * other protections reserve and commit; MAP_FIXED gives fresh zero pages at that address (decommit +
 * commit inside our reservation, or a new reservation if the range is free); mprotect commits;
 * munmap releases a whole reservation or decommits part of one. File mappings are private copies. */
#define G_PROT_NONE 0
#define G_MAP_SHARED 1
#define G_MAP_FIXED 0x10
#define G_MAP_ANON 0x20
static int mm_log(void) { static int v = -1; if (v < 0) v = getenv("WZM_MMAP_LOG") ? 1 : 0; return v; }
#ifdef _WIN32
/* commit [a, a+len) page by page region: each VirtualAlloc must stay inside one reservation */
static int win_commit(uint64_t a, uint64_t len, int fresh) {
    uint64_t end = a + len;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi)) return -1;
        uint64_t rend = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize, chunk_end = rend < end ? rend : end;
        if (mi.State == MEM_FREE) {
            /* not ours: reserve from the 64 KB boundary below, as far as the free region allows */
            uint64_t rb = a & ~0xffffull, re = (chunk_end + 0xffff) & ~0xffffull;
            if (rb < (uint64_t)(uintptr_t)mi.BaseAddress) rb = (uint64_t)(uintptr_t)mi.BaseAddress;
            if (re > rend) re = rend;
            if (!VirtualAlloc((void *)(uintptr_t)rb, re - rb, MEM_RESERVE, PAGE_NOACCESS)) return -1;
            continue;                                   /* query again: now reserved */
        }
        if (fresh && mi.State == MEM_COMMIT) VirtualFree((void *)(uintptr_t)a, chunk_end - a, MEM_DECOMMIT);
        if (!VirtualAlloc((void *)(uintptr_t)a, chunk_end - a, MEM_COMMIT, PAGE_READWRITE)) return -1;
        a = chunk_end;
    }
    return 0;
}
#endif
/* recent mappings, for diagnostics */
typedef struct { uint64_t base, len; int prot, flags; int64_t fd; char path[160]; } MapRec;
#define MAXMAPS 256
static MapRec maps[MAXMAPS]; static unsigned nmaps;
const char *rt_describe_addr(uint64_t a) {
    static char out[320];
    snprintf(out, sizeof out, "(not inside any mmap made by the game)");
    pthread_mutex_lock(&io_mu);
    unsigned n = nmaps < MAXMAPS ? nmaps : MAXMAPS;
    for (unsigned i = 0; i < n; i++) {
        MapRec *r = &maps[(nmaps - 1 - i) % MAXMAPS];
        if (a >= r->base && a < r->base + r->len) {
            snprintf(out, sizeof out, "(inside the game's mmap at %#llx+%#llx, prot %d, flags %#x%s%s)", (unsigned long long)r->base,
                     (unsigned long long)(a - r->base), r->prot, r->flags, r->path[0] ? ", file " : "", r->path);
            break;
        }
    }
    pthread_mutex_unlock(&io_mu);
    return out;
}
static uint64_t do_mmap(uint64_t addr, uint64_t len, int prot, int flags, int64_t fd, int64_t off) {
    if (!len) { errno = EINVAL; return ~0ull; }
    uint64_t plen = (len + 4095) & ~4095ull;
    int anon = (flags & G_MAP_ANON) || fd < 0;
#ifdef _WIN32
    uint64_t p;
    if (flags & G_MAP_FIXED) {
        if (addr & 4095) { errno = EINVAL; return ~0ull; }
        if (win_commit(addr, plen, 1)) { errno = ENOMEM; return ~0ull; }
        if (prot == G_PROT_NONE) VirtualFree((void *)(uintptr_t)addr, plen, MEM_DECOMMIT);   /* keep it reserved only */
        p = addr;
    } else {
        void *m = VirtualAlloc(NULL, plen, MEM_RESERVE | (prot == G_PROT_NONE ? 0 : MEM_COMMIT), prot == G_PROT_NONE ? PAGE_NOACCESS : PAGE_READWRITE);
        if (!m) { errno = ENOMEM; return ~0ull; }
        p = (uint64_t)(uintptr_t)m;
    }
#else
    int hf = (flags & G_MAP_FIXED ? MAP_FIXED : 0) | MAP_PRIVATE | MAP_ANONYMOUS | (flags & 0x4000 ? MAP_NORESERVE : 0);
    void *m = mmap(flags & G_MAP_FIXED ? (void *)(uintptr_t)addr : NULL, plen, prot == G_PROT_NONE ? PROT_NONE : PROT_READ | PROT_WRITE, hf, -1, 0);
    if (m == MAP_FAILED) return ~0ull;
    uint64_t p = (uint64_t)(uintptr_t)m;
#endif
    if (!anon) {                                         /* file mapping: copy the file contents in */
        if (prot == G_PROT_NONE) { errno = EINVAL; return ~0ull; }
        int64_t got = do_pread(fd, (void *)(uintptr_t)p, len, off);
        if (got < 0) { fprintf(stderr, "[mm] mmap of fd %lld failed to read\n", (long long)fd); return ~0ull; }
        if (flags & G_MAP_SHARED && (prot & 2)) fprintf(stderr, "[mm] writable shared file mapping is a private copy (fd %lld)\n", (long long)fd);
    }
    if (mm_log()) fprintf(stderr, "[mm] mmap(%#llx, %#llx, prot %d, flags %#x, fd %lld) -> %#llx\n", (unsigned long long)addr, (unsigned long long)len, prot, flags, (long long)fd, (unsigned long long)p);
    pthread_mutex_lock(&io_mu);
    MapRec *r = &maps[nmaps++ % MAXMAPS];
    r->base = p; r->len = plen; r->prot = prot; r->flags = flags; r->fd = fd; r->path[0] = 0;
    if (!anon) { Fd *f = fd_get(fd); if (f) snprintf(r->path, sizeof r->path, "%s", f->path); }
    pthread_mutex_unlock(&io_mu);
    return p;
}
void imp_mmap(Ctx *c)   {
    int64_t fd = (int64_t)(int32_t)A(4);
    uint64_t r = do_mmap(A(0), A(1), (int)A(2), (int)A(3), fd, (int64_t)A(5));
    if (ff_watched(fd)) fprintf(stderr, "[ff] mmap fd %d, %llu bytes at %lld prot %d flags %#x -> %#llx\n", (int)fd, (unsigned long long)A(1), (long long)A(5), (int)A(2), (int)A(3), (unsigned long long)r);
    c->x[0] = r;
}
void imp_mmap64(Ctx *c) { imp_mmap(c); }
void imp_munmap(Ctx *c) {
    uint64_t a = A(0), len = (A(1) + 4095) & ~4095ull;
    if (mm_log()) fprintf(stderr, "[mm] munmap(%#llx, %#llx)\n", (unsigned long long)a, (unsigned long long)len);
#ifdef _WIN32
    while (len) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || mi.State == MEM_FREE) break;
        uint64_t abase = (uint64_t)(uintptr_t)mi.AllocationBase;
        /* size of the whole reservation */
        uint64_t q = abase, rsize = 0;
        for (;;) {
            MEMORY_BASIC_INFORMATION m2;
            if (!VirtualQuery((void *)(uintptr_t)q, &m2, sizeof m2) || m2.AllocationBase != mi.AllocationBase) break;
            q += m2.RegionSize; rsize = q - abase;
        }
        uint64_t rend = abase + rsize, cend = a + len < rend ? a + len : rend;
        if (a == abase && cend == rend) VirtualFree((void *)(uintptr_t)abase, 0, MEM_RELEASE);
        else VirtualFree((void *)(uintptr_t)a, cend - a, MEM_DECOMMIT);
        len -= cend - a; a = cend;
    }
    RET(0);
#else
    RET(munmap(P(0), (size_t)len));
#endif
}
void imp_mprotect(Ctx *c) {
    uint64_t a = A(0) & ~4095ull, len = ((A(0) + A(1) + 4095) & ~4095ull) - a; int prot = (int)A(2);
#ifdef _WIN32
    if (prot != G_PROT_NONE) {                          /* make sure the pages exist; contents are kept */
        uint64_t x = a, end = a + len;
        while (x < end) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery((void *)(uintptr_t)x, &mi, sizeof mi)) break;
            uint64_t rend = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize, ce = rend < end ? rend : end;
            if (mi.State == MEM_RESERVE) VirtualAlloc((void *)(uintptr_t)x, ce - x, MEM_COMMIT, PAGE_READWRITE);
            x = ce;
        }
    }
    RET(0);   /* pages stay read-write: recompiled code never executes from guest memory */
#else
    RET(mprotect((void *)(uintptr_t)a, len, prot == G_PROT_NONE ? PROT_NONE : PROT_READ | PROT_WRITE));
#endif
}

/* ---------------- synthetic /proc ----------------
 * Written under the fs root at start-up so reads see what a phone with no debugger shows. */
extern uint64_t rt_img_base;
uint64_t rt_img_size_get(void);
static void put_file(const char *gpath, const char *text) {
    char hp[2048]; rt_host_path(gpath, hp, sizeof hp); make_parents(hp);
    FILE *f = fopen(hp, "wb"); if (f) { fputs(text, f); fclose(f); }
}
/* Regenerate /proc/self/maps from the currently loaded native modules. The protector reads this file to
 * verify its own library is mapped and that the package path matches; it must list libgame.so AND libzgslppm.so
 * (and libvmpc.so) under the real package, or the protector concludes the process was tampered with and exits.
 * Called at start-up and again each time a module is loaded (rt.c). */
void rt_write_procmaps(void) {
    char b[4096]; int o = 0;
    /* With extractNativeLibs=false the libraries are mmap'd straight from the uncompressed APK, so each code
     * region is backed by ".../base.apk" (not an extracted ".so"). The protector parses maps and checks that the
     * line backing its own code ends in ".apk"; an extracted ".so" path reads as tampered. Match the on-device
     * layout: back every module mapping with base.apk at a plausible in-APK offset. */
    extern const char *const rt_guest_split_apk; extern uint64_t rt_split_lib_offset(const char *);
    const char *apk = rt_guest_split_apk;
    unsigned long long apk_off = 0x4000000ull;             /* fallback when the original split is unavailable */
    for (int id = 0; id < 4; id++) {
        uint64_t base, size; const char *soname = 0;
        if (!rt_module_info(id, &base, &size, &soname)) continue;
        unsigned long long off = rt_split_lib_offset(soname); if (!off) off = apk_off;   /* real in-APK offset */
        unsigned long long lo = (unsigned long long)base, hi = lo + ((size + 4095) & ~4095ull);
        unsigned long long mid = lo + (((hi - lo) * 3 / 4) & ~4095ull);     /* text r-x, then rw- */
        o += snprintf(b + o, sizeof b - o, "%012llx-%012llx r-xp %08llx fd:05 %d %s\n", lo, mid, off, 4200, apk);
        o += snprintf(b + o, sizeof b - o, "%012llx-%012llx rw-p %08llx fd:05 %d %s\n", mid, hi, off + (mid - lo), 4200, apk);
        apk_off += 0x8000000ull;
    }
    /* a plausible heap/stack/anon so the map looks like a normal process */
    o += snprintf(b + o, sizeof b - o, "12c00000-12e00000 rw-p 00000000 00:00 0 [anon:libc_malloc]\n");
    o += snprintf(b + o, sizeof b - o, "7ff0000000-7ff0800000 rw-p 00000000 00:00 0 [stack]\n");
    put_file("/proc/self/maps", b); put_file("/proc/4242/maps", b);
}
/* /proc/self/task/<tid>/{status,comm,stat}: one entry per guest thread, as Linux lists them. Runtime-protection
 * code enumerates this directory (thread-name scans, per-thread TracerPid); a missing directory reads as a
 * tampered or sandboxed process. Regenerated whenever a thread registers or renames itself. */
/* Thread creation/exit only marks the listing stale; it is written when something looks at /proc/.../task
 * (rt_host_path -> proctask_sync). Writing ~4 files per live thread on every pthread_create made thread start-up
 * cost tens of milliseconds -- and the game starts and joins threads every frame (the menu ran at ~6 fps). */
static int proctask_written[1200]; static int nproctask_written;
static void proctask_unlink(int tid);
void rt_write_proctask(void) { proctask_dirty = 1; }
static void proctask_sync(void) {
    /* The files are written through rt_host_path, which calls back in here for /proc/.../task paths: a thread that
     * exits meanwhile sets proctask_dirty again, and the nested call then waited forever for the lock its own thread
     * held (seen as the "Database" thread spinning at 100% while the loading screen stopped). Nested calls return. */
    static __thread int inside;
    if (!proctask_dirty || inside) return;
    static volatile long lk = 0; while (__atomic_exchange_n(&lk, 1, __ATOMIC_ACQUIRE)) Sleep(0);
    if (!proctask_dirty) { __atomic_store_n(&lk, 0, __ATOMIC_RELEASE); return; }
    inside = 1;
    proctask_dirty = 0;
    extern int rt_thread_info(int i, int *tid, const char **name);
    for (int k = 0; k < nproctask_written; k++) {            /* threads that exited since the last listing */
        int t = proctask_written[k], alive = 0;
        for (int i = 0; i < 1100 && !alive; i++) { int tid; if (rt_thread_info(i, &tid, NULL) && tid == t) alive = 1; }
        if (!alive) { proctask_unlink(t); proctask_written[k--] = proctask_written[--nproctask_written]; }
    }
    extern int rt_thread_info(int i, int *tid, const char **name);
    int nthreads = 0; for (int i = 0; i < 4096; i++) { int t; if (rt_thread_info(i, &t, NULL)) nthreads++; }
    for (int i = 0; i < 4096; i++) {
        int tid; const char *nm; if (!rt_thread_info(i, &tid, &nm)) continue;
        char comm[16]; snprintf(comm, sizeof comm, "%s", (i == 0) ? "lofduty.wzm310x" : nm);
        char p[96], b[1400];
        snprintf(b, sizeof b, "Name:\t%s\nUmask:\t0077\nState:\tS (sleeping)\nTgid:\t4242\nNgid:\t0\nPid:\t%d\nPPid:\t1\nTracerPid:\t0\n"
                 "Uid:\t10123\t10123\t10123\t10123\nGid:\t10123\t10123\t10123\t10123\nFDSize:\t512\nThreads:\t%d\n"
                 "SigQ:\t0/31000\nSigPnd:\t0000000000000000\nShdPnd:\t0000000000000000\nSigBlk:\t0000000000000000\n"
                 "SigIgn:\t0000000000001000\nSigCgt:\t00000006400084f8\nCapInh:\t0000000000000000\nCapPrm:\t0000000000000000\n"
                 "CapEff:\t0000000000000000\nSeccomp:\t2\nCpus_allowed:\tff\nvoluntary_ctxt_switches:\t100\nnonvoluntary_ctxt_switches:\t10\n",
                 comm, tid, nthreads);
        snprintf(p, sizeof p, "/proc/self/task/%d/status", tid); put_file(p, b);
        snprintf(p, sizeof p, "/proc/4242/task/%d/status", tid); put_file(p, b);
        snprintf(b, sizeof b, "%s\n", comm);
        snprintf(p, sizeof p, "/proc/self/task/%d/comm", tid); put_file(p, b);
        snprintf(b, sizeof b, "%d (%s) S 1 4242 0 0 -1 1077952832 1000 0 0 0 50 20 0 0 20 0 %d 0 100 0 0 18446744073709551615 0 0 0 0 0 0 0 4612 1073775864 0 0 0 -1 0 0 0 0 0 0 0 0 0 0 0 0 0\n", tid, comm, nthreads);
        snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid); put_file(p, b);
        int known = 0; for (int k = 0; k < nproctask_written; k++) if (proctask_written[k] == tid) known = 1;
        if (!known && nproctask_written < 1200) proctask_written[nproctask_written++] = tid;
    }
    inside = 0;
    __atomic_store_n(&lk, 0, __ATOMIC_RELEASE);
}
/* A thread exited: its /proc/self/task/<tid> directory disappears, as on Linux; the others' Threads: count updates. */
static void proctask_unlink(int tid) {
    static const char *const fl[] = { "/proc/self/task/%d/status", "/proc/4242/task/%d/status", "/proc/self/task/%d/comm", "/proc/self/task/%d/stat" };
    char p[96], hp[2048];
    for (int k = 0; k < 4; k++) { snprintf(p, sizeof p, fl[k], tid); rt_host_path(p, hp, sizeof hp); remove(hp); }
    snprintf(p, sizeof p, "/proc/self/task/%d", tid); rt_host_path(p, hp, sizeof hp); h_rmdir(hp);
    snprintf(p, sizeof p, "/proc/4242/task/%d", tid); rt_host_path(p, hp, sizeof hp); h_rmdir(hp);
}
void rt_remove_proctask(int tid) { (void)tid; proctask_dirty = 1; }
void rt_prepare_procfs(void) {
    for (int tid = 4243; tid < 4242 + 1100; tid++) proctask_unlink(tid);   /* entries left by earlier runs */
    proctask_dirty = 1; proctask_sync();
    char b[4096];
    snprintf(b, sizeof b, "Name:\tlofduty.wzm310x\nUmask:\t0077\nState:\tS (sleeping)\nTgid:\t4242\nNgid:\t0\nPid:\t4242\nPPid:\t1\nTracerPid:\t0\n"
             "Uid:\t10123\t10123\t10123\t10123\nGid:\t10123\t10123\t10123\t10123\nFDSize:\t512\nThreads:\t32\n"
             "SigQ:\t0/31000\nSigPnd:\t0000000000000000\nShdPnd:\t0000000000000000\nSigBlk:\t0000000000000000\n"
             "SigIgn:\t0000000000001000\nSigCgt:\t00000006400084f8\nCapInh:\t0000000000000000\nCapPrm:\t0000000000000000\n"
             "CapEff:\t0000000000000000\nSeccomp:\t2\nCpus_allowed:\tff\nvoluntary_ctxt_switches:\t100\nnonvoluntary_ctxt_switches:\t10\n");
    put_file("/proc/self/status", b); put_file("/proc/4242/status", b);
    rt_write_procmaps();                                   /* lists every loaded native lib; regenerated as modules load */
    put_file("/proc/self/cmdline", "com.activision.callofduty.wzm310x");
    put_file("/proc/self/comm", "lofduty.wzm310x\n");   /* ART: last 15 chars of a dotted process name */
    put_file("/proc/self/mounts", "/dev/block/dm-5 /data ext4 rw,seclabel,nosuid,nodev,noatime 0 0\n");
    put_file("/proc/sys/kernel/random/boot_id", "4f1a2b3c-0d0e-4f10-8a11-121314151617\n");
    b[0] = 0;
    for (int i = 0; i < 8; i++) {
        char l[512];
        snprintf(l, sizeof l, "processor\t: %d\nBogoMIPS\t: 38.40\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm lrcpc dcpop asimddp\n"
                 "CPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0xd0d\nCPU revision\t: 0\n\n", i);
        strncat(b, l, sizeof b - strlen(b) - 1);
    }
    put_file("/proc/cpuinfo", b);
    put_file("/sys/devices/system/cpu/possible", "0-7\n"); put_file("/sys/devices/system/cpu/present", "0-7\n");
    put_file("/sys/devices/system/cpu/online", "0-7\n");
    for (int i = 0; i < 8; i++) {
        char g[128]; snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i); { /* WZM_CPU_EQUAL=1: every core reports the big cores' clock (default: 4 little + 4 big like the phone). Tested: the
         * engine's job system has exactly two workers (only "Worker0"/"Worker1" exist), the clocks do not change that. */
        const char *eq = getenv("WZM_CPU_EQUAL"); int equal = eq && !strcmp(eq, "1");   /* no effect on the worker count (2 fixed job workers) */
        put_file(g, (equal || i >= 4) ? "2850000\n" : "1800000\n"); }
    }
    /* /proc/meminfo: the game sizes its stream page pool (transient models) from it, live, at 0x247e6f8:
     * roughly MemTotal * fraction - (MemTotal - MemAvailable) - other subsystems (0x25f8700 parses MemAvailable).
     * With MemAvailable 5 of 8 GB the pool fell to ~85 MB in a match and big model loads failed with the fatal
     * "Memory Error: 12187" (map test 2026-11-26). Now: 8 GB total with 7 GB available, like the phone with nothing
     * else running. WZM_MEMAVAIL_MB overrides (5000 = the old value). */
    /* 2026-11-26 21:10: "Memory Error: 12187" came back in a Verdansk match once the streamed textures / models were
     * all local (more detail is loaded, so the pool runs out again). The reported phone now has [game] memory_mb
     * (default 12000, like a 12 GB phone) with all but 1 GB available. WZM_MEMAVAIL_MB still overrides "available". */
    { extern const char *rt_setting(const char *, const char *, const char *);
      /* 2026-12-05: with no memory_mb in the ini the size is capped to what the GPU can hold: all its heaps + 2 GB
       * (at least 6000). A player's 1792 MB VRAM + 2773 MB shared PC crashed with DEV ERROR 12158 after its GPU memory
       * ran out at 12000. Big GPUs and the Ally (6.5 + 3.2 GB heaps) keep 12000. memory_mb=<MB> sets it by hand. */
      const char *ms = rt_setting("game", "memory_mb", NULL); int by_hand = ms && atol(ms) > 0;
      long tot = by_hand ? atol(ms) : 12000;
      if (!by_hand) { extern int rt_vk_probe_memory(uint64_t *, uint64_t *, char *, size_t);
          uint64_t dl = 0, us = 0; char gn[256];
          if (rt_vk_probe_memory(&dl, &us, gn, sizeof gn) && us) {
              long cap = (long)us + 2000; if (cap < 6000) cap = 6000;
              fprintf(stderr, "[mem] GPU \"%s\": %llu MB device local, %llu MB in all its heaps%s\n", gn, (unsigned long long)dl,
                      (unsigned long long)us, cap < tot ? "" : ": no cap needed");
              if (cap < tot) { tot = cap; fprintf(stderr, "[mem] phone memory capped to %ld MB to fit this GPU ([game] memory_mb overrides)\n", tot); }
          } else fprintf(stderr, "[mem] GPU memory probe failed: keeping %ld MB\n", tot); }
      if (tot < 4000) tot = 4000;
      if (tot > 32000) tot = 32000;
      const char *e = getenv("WZM_MEMAVAIL_MB"); long av = e ? atol(e) : tot - 1000; if (av < 100) av = 100; if (av > tot - 200) av = tot - 200;
      char mi[200]; snprintf(mi, sizeof mi, "MemTotal:        %ld kB\nMemFree:         %ld kB\nMemAvailable:    %ld kB\n", tot * 1000, av * 1000 - 500000, av * 1000);
      put_file("/proc/meminfo", mi);
      fprintf(stderr, "[mem] reporting a %ld MB phone with %ld MB available (/proc/meminfo; [game] memory_mb)\n", tot, av); }
}

/* ---------------- sockets: guest API ---------------- */
static int net_note_once(const char *what) { static int said; if (!said++) fprintf(stderr, "[net] %s refused: running offline (WZM_OFFLINE)\n", what); return -1; }
static int net_add(hsock_t h, int nonblock, int cloexec) {      /* new guest descriptor for a host socket */
    int *ref = malloc(sizeof *ref); *ref = 1;
    pthread_mutex_lock(&io_mu);
    int fd = fd_alloc(3);
    if (fd >= 0) { fds[fd].kind = FD_NET; fds[fd].sock = (uint64_t)h; fds[fd].ref = ref; fds[fd].flags = nonblock ? G_O_NONBLOCK : 0; fds[fd].cloexec = cloexec; }
    pthread_mutex_unlock(&io_mu);
    if (fd < 0) { free(ref); errno = 24; }
    return fd;
}
static int net_get(int64_t fd, hsock_t *h) {
    pthread_mutex_lock(&io_mu);
    Fd *f = fd_get(fd); int k = f ? f->kind : -1; uint64_t s_ = f ? f->sock : 0;
    pthread_mutex_unlock(&io_mu);
    if (k < 0) { errno = 9; return -1; }
    if (k != FD_NET) { errno = 88; return -1; }      /* ENOTSOCK */
    *h = (hsock_t)s_; return 0;
}
#define NET_FAIL() do { errno = lx_net(hs_err()); c->x[0] = ~0ull; return; } while (0)
#define GET_SOCK(fdv, h) hsock_t h; if (net_get((int64_t)(fdv), &h)) { c->x[0] = ~0ull; return; }
static int msg_flags(int g) {   /* MSG_OOB 1, MSG_PEEK 2, MSG_DONTWAIT 0x40, MSG_WAITALL 0x100, MSG_NOSIGNAL 0x4000 */
    int h = 0;
    if (g & 1) h |= MSG_OOB;
    if (g & 2) h |= MSG_PEEK;
    if (g & 0x100) h |= MSG_WAITALL;
#ifndef _WIN32
    if (g & 0x40) h |= MSG_DONTWAIT;
    if (g & 0x4000) h |= MSG_NOSIGNAL;
#endif
    return h;      /* Windows: no SIGPIPE to suppress; MSG_DONTWAIT is not available (the game's sockets are non-blocking) */
}
/* per-connection accounting for the log: bytes each way, the first TLS record header in each direction
 * (record type + version only: 0x16 handshake, 0x15 alert, 0x17 data), last error, end of stream. */
typedef struct { uint64_t sock; char peer[80]; uint64_t sent, rcvd, last_sent, last_rcvd; uint8_t hs[3], hr[3]; int nhs, nhr, err, eof, used; } NetStat;
#define NSTAT 128
static NetStat nst[NSTAT]; static pthread_mutex_t nst_mu = PTHREAD_MUTEX_INITIALIZER;
static NetStat *nst_get(uint64_t s, int create) {
    NetStat *free_ = NULL;
    for (int i = 0; i < NSTAT; i++) { if (nst[i].used && nst[i].sock == s) return &nst[i]; if (!nst[i].used && !free_) free_ = &nst[i]; }
    if (!create || !free_) return NULL;
    memset(free_, 0, sizeof *free_); free_->used = 1; free_->sock = s; snprintf(free_->peer, sizeof free_->peer, "socket");
    return free_;
}
static const char *tls_kind(const uint8_t *h, int n) {
    if (n < 1) return "nothing";
    if (h[0] == 0x16) return "TLS handshake"; if (h[0] == 0x15) return "TLS alert"; if (h[0] == 0x17) return "TLS data";
    if (h[0] == 'H' || h[0] == 'G' || h[0] == 'P') return "plain HTTP";
    return "other";
}
static void nst_line(NetStat *t, const char *when) {
    fprintf(stderr, "[net] %s %s: sent %llu bytes (first: %s %02x%02x), received %llu bytes (first: %s %02x%02x)%s%s\n", when, t->peer,
            (unsigned long long)t->sent, tls_kind(t->hs, t->nhs), t->hs[1], t->hs[2], (unsigned long long)t->rcvd, tls_kind(t->hr, t->nhr),
            t->hr[1], t->hr[2], t->eof ? ", peer closed" : "", t->err ? (t->err == 11 ? "" : ", error") : "");
    if (t->err && t->err != 11) fprintf(stderr, "[net]   last error: errno %d\n", t->err);
}
static void nst_count(uint64_t s, const void *buf, int64_t r, int sending, int err) {
    pthread_mutex_lock(&nst_mu);
    NetStat *t = nst_get(s, 1);
    if (t) {
        if (r > 0) {
            uint8_t *h = sending ? t->hs : t->hr; int *nh = sending ? &t->nhs : &t->nhr;
            for (int64_t i = 0; i < r && *nh < 3; i++) h[(*nh)++] = ((const uint8_t *)buf)[i];
            if (sending) t->sent += (uint64_t)r; else t->rcvd += (uint64_t)r;
        } else if (r == 0 && !sending) t->eof = 1;
        else if (r < 0 && err != 11) t->err = err;
    }
    pthread_mutex_unlock(&nst_mu);
}
void rt_net_report(void) {      /* heartbeat: connections whose counters moved since the last report */
    pthread_mutex_lock(&nst_mu);
    for (int i = 0; i < NSTAT; i++) {
        NetStat *t = &nst[i];
        if (t->used && (t->sent != t->last_sent || t->rcvd != t->last_rcvd)) { nst_line(t, "open"); t->last_sent = t->sent; t->last_rcvd = t->rcvd; }
    }
    pthread_mutex_unlock(&nst_mu);
}
/* ---------------- CDN content cache ----------------
 * Streamed game content (images, sounds, models) comes from http://cod-assets.cdn.callofduty.com/android/wzm_*
 * as immutable, hash-named chunks over plain HTTP. Every chunk the game downloads is saved under cdn_cache/<url path>
 * next to wzm.exe, and every later request for a saved chunk is answered from disk with a synthesized 200 response,
 * without touching the network. This preserves the content while the CDN is still online and lets it be replayed
 * once it is gone. WZM_CDN_CACHE=0 disables it; WZM_CDN_CACHE=readonly serves saved chunks but saves nothing new. */
typedef struct { uint64_t s; int used; uint8_t *q; size_t qlen, qoff; int cap; char path[512]; uint8_t *cb; size_t clen, ccap; } CdnSt;
#define NCDN 128
static CdnSt cdn_st[NCDN];
static pthread_mutex_t cdn_st_mu = PTHREAD_MUTEX_INITIALIZER;
static int cdn_mode = -1;                                  /* 0 off, 1 save + serve, 2 serve only */
static volatile long cdn_hits, cdn_misses, cdn_saved; static volatile long long cdn_hit_bytes, cdn_saved_bytes;
static int cdn_cache_on(void) {
    if (cdn_mode < 0) { const char *e = getenv("WZM_CDN_CACHE"); cdn_mode = !e ? 1 : !strcmp(e, "0") ? 0 : !strcmp(e, "readonly") ? 2 : 1;
        fprintf(stderr, "[cdncache] %s\n", cdn_mode == 0 ? "off" : cdn_mode == 2 ? "serving saved chunks only" : "saving and serving CDN chunks (cdn_cache/)"); }
    return cdn_mode;
}
static CdnSt *cdn_find(uint64_t s, int create) {      /* cdn_st_mu held */
    CdnSt *fr = NULL;
    for (int i = 0; i < NCDN; i++) { if (cdn_st[i].used && cdn_st[i].s == s) return &cdn_st[i]; if (!cdn_st[i].used && !fr) fr = &cdn_st[i]; }
    if (!create || !fr) return NULL;
    memset(fr, 0, sizeof *fr); fr->used = 1; fr->s = s; return fr;
}
static void cdn_forget(uint64_t s) {
    pthread_mutex_lock(&cdn_st_mu);
    CdnSt *t = cdn_find(s, 0); if (t) { free(t->q); free(t->cb); memset(t, 0, sizeof *t); }
    pthread_mutex_unlock(&cdn_st_mu);
}
static int cdn_pending(uint64_t s) {
    if (cdn_mode <= 0) return 0;
    pthread_mutex_lock(&cdn_st_mu); CdnSt *t = cdn_find(s, 0); int r = t && t->q && t->qoff < t->qlen; pthread_mutex_unlock(&cdn_st_mu);
    return r;
}
static void cdn_stats(void) {
    long n = cdn_hits + cdn_saved;
    if (n && n % 250 == 0) fprintf(stderr, "[cdncache] %ld served from disk (%lld MB), %ld saved (%lld MB), %ld misses\n",
        (long)cdn_hits, cdn_hit_bytes >> 20, (long)cdn_saved, cdn_saved_bytes >> 20, (long)cdn_misses);
}
/* Texture download ([network] texture_dl: launcher > Game, PC SETTINGS > DETAIL; read again when a setting changes).
 * 0 = streamed texture / model chunks (cod-assets.cdn.callofduty.com) that are not saved yet are neither fetched by the
 * stream fill nor sent to the real CDN in online mode: the game gets a 404 and keeps the lower detail it already has.
 * Saved chunks are still used. The content installer's own files (prod.cdni) are not affected. */
static int texture_dl_on(void) {
    extern int rt_settings_gen(void); extern int rt_setting_int(const char *, const char *, int);
    static int gen = -1, on = 1;
    int g = rt_settings_gen();
    if (g != gen) { int was = on; gen = g; on = rt_setting_int("network", "texture_dl", 1) != 0;
        static int logged = 0; if (!logged || was != on) { logged = 1; fprintf(stderr, "[cdncache] texture download %s\n", on ? "on" : "off: streamed textures / models that are not saved yet are skipped"); } }
    return on;
}
/* URL path -> host file; only the content-addressed chunk namespace, no traversal */
static int cdn_file(const char *up, char *out, size_t n) {
    if (strncmp(up, "/android/wzm_", 13) || strstr(up, "..")) return 0;
    for (const char *p = up; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '/' || *p == '-' || *p == '.')) return 0;
    snprintf(out, n, "cdn_cache%s", up);
#ifdef _WIN32
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
#endif
    return 1;
}
/* An outgoing request: 1 = answered from the cache (do not send), 0 = send it (and capture the reply if cacheable). */
static int cdn_on_send(uint64_t s, const uint8_t *buf, size_t n) {
    if (cdn_cache_on() == 0 || n < 24 || n > 8000 || memcmp(buf, "GET /android/wzm_", 17)) return 0;
    char req[8192]; memcpy(req, buf, n); req[n] = 0;
    if (!strstr(req, "\r\n\r\n") || !strstr(req, "\r\nHost: cod-assets.cdn.callofduty.com") || strstr(req, "\r\nRange:")) return 0;
    char up[512]; const char *a = req + 4, *b = strstr(a, " HTTP/1.");
    if (!b || (size_t)(b - a) >= sizeof up) return 0;
    memcpy(up, a, (size_t)(b - a)); up[b - a] = 0;
    char hp[1024]; if (!cdn_file(up, hp, sizeof hp)) return 0;
    FILE *f = fopen(hp, "rb");
    if (f) {
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        char hdr[256]; int hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %ld\r\nAccept-Ranges: bytes\r\nConnection: keep-alive\r\n\r\n", sz);
        uint8_t *resp = malloc((size_t)hl + (size_t)(sz > 0 ? sz : 0));
        int ok = resp && sz >= 0 && (sz == 0 || fread(resp + hl, 1, (size_t)sz, f) == (size_t)sz);
        fclose(f);
        if (ok) {
            memcpy(resp, hdr, (size_t)hl);
            pthread_mutex_lock(&cdn_st_mu);
            CdnSt *t = cdn_find(s, 1);
            if (t) {
                size_t left = t->q ? t->qlen - t->qoff : 0;
                uint8_t *nq = malloc(left + (size_t)hl + (size_t)sz);
                if (nq) { if (left) memcpy(nq, t->q + t->qoff, left); memcpy(nq + left, resp, (size_t)hl + (size_t)sz);
                          free(t->q); t->q = nq; t->qlen = left + (size_t)hl + (size_t)sz; t->qoff = 0; t->cap = 0; }
                else t = NULL;
            }
            pthread_mutex_unlock(&cdn_st_mu);
            free(resp);
            if (t) { __atomic_add_fetch(&cdn_hits, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&cdn_hit_bytes, sz, __ATOMIC_RELAXED);
                     if (cdn_hits <= 3) fprintf(stderr, "[cdncache] served %s from disk (%ld bytes)\n", up, sz); cdn_stats(); rt_io_signal(); return 1; }
        } else free(resp);
    }
    __atomic_add_fetch(&cdn_misses, 1, __ATOMIC_RELAXED);
    if (!texture_dl_on()) {                                 /* Texture download off: answer 404 here, nothing goes out */
        static const char r404[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
        size_t rl = sizeof r404 - 1; int ok = 0;
        pthread_mutex_lock(&cdn_st_mu);
        CdnSt *t = cdn_find(s, 1);
        if (t) { size_t left = t->q ? t->qlen - t->qoff : 0; uint8_t *nq = malloc(left + rl);
            if (nq) { if (left) memcpy(nq, t->q + t->qoff, left); memcpy(nq + left, r404, rl); free(t->q); t->q = nq; t->qlen = left + rl; t->qoff = 0; t->cap = 0; ok = 1; } }
        pthread_mutex_unlock(&cdn_st_mu);
        if (ok) { static int n404 = 0; if (n404++ < 5) fprintf(stderr, "[cdncache] %s skipped (texture download off)\n", up); rt_io_signal(); return 1; }
    }
    if (cdn_mode == 1) {                                    /* forward it and capture the reply */
        pthread_mutex_lock(&cdn_st_mu);
        CdnSt *t = cdn_find(s, 1);
        if (t) { t->cap = 1; snprintf(t->path, sizeof t->path, "%s", hp); t->clen = 0; }
        pthread_mutex_unlock(&cdn_st_mu);
    }
    return 0;
}
/* Replayed bytes waiting for this socket: copy them out. -1 = nothing queued (do a real recv). */
static int64_t cdn_take(uint64_t s, void *buf, size_t n, int peek) {
    if (cdn_mode <= 0) return -1;
    pthread_mutex_lock(&cdn_st_mu);
    CdnSt *t = cdn_find(s, 0); int64_t r = -1;
    if (t && t->q && t->qoff < t->qlen) {
        size_t k = t->qlen - t->qoff; if (k > n) k = n;
        memcpy(buf, t->q + t->qoff, k);
        if (!peek) { t->qoff += k; if (t->qoff >= t->qlen) { free(t->q); t->q = NULL; t->qlen = t->qoff = 0; } }
        r = (int64_t)k;
    }
    pthread_mutex_unlock(&cdn_st_mu);
    return r;
}
static const uint8_t *cdn_memmem(const uint8_t *h, size_t hn, const char *nd) {
    size_t nn = strlen(nd); if (hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++) if (!memcmp(h + i, nd, nn)) return h + i;
    return NULL;
}
/* Bytes received from the real CDN while capturing: when the whole 200 reply is in, save its body. */
static void cdn_on_recv(uint64_t s, const uint8_t *buf, int64_t r) {
    if (cdn_mode != 1) return;
    pthread_mutex_lock(&cdn_st_mu);
    CdnSt *t = cdn_find(s, 0);
    if (!t || !t->cap) { pthread_mutex_unlock(&cdn_st_mu); return; }
    if (r <= 0) { t->cap = 0; t->clen = 0; pthread_mutex_unlock(&cdn_st_mu); return; }        /* peer closed mid-reply */
    if (t->clen + (size_t)r > t->ccap) { size_t nc = (t->clen + (size_t)r) * 2 + 65536; uint8_t *nb = realloc(t->cb, nc);
        if (!nb) { t->cap = 0; t->clen = 0; pthread_mutex_unlock(&cdn_st_mu); return; } t->cb = nb; t->ccap = nc; }
    memcpy(t->cb + t->clen, buf, (size_t)r); t->clen += (size_t)r;
    const uint8_t *he = cdn_memmem(t->cb, t->clen, "\r\n\r\n");
    if (!he) { if (t->clen > 65536) { t->cap = 0; t->clen = 0; } pthread_mutex_unlock(&cdn_st_mu); return; }
    size_t hl = (size_t)(he - t->cb) + 4;
    char hd[4096]; size_t hcopy = hl < sizeof hd - 1 ? hl : sizeof hd - 1; memcpy(hd, t->cb, hcopy); hd[hcopy] = 0;
    for (char *p = hd; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;                       /* header names are case-insensitive */
    const char *cl = strstr(hd, "\r\ncontent-length:");
    if (strncmp(hd, "http/1.1 200", 12) || !cl || strstr(hd, "transfer-encoding:") || strstr(hd, "content-encoding:")) {
        t->cap = 0; t->clen = 0; pthread_mutex_unlock(&cdn_st_mu); return; }                  /* not a plain full 200: do not cache */
    long long want = atoll(cl + 17);
    if (want < 0 || t->clen < hl + (size_t)want) { pthread_mutex_unlock(&cdn_st_mu); return; }   /* body still arriving */
    char path[512]; snprintf(path, sizeof path, "%s", t->path);
    size_t bl = (size_t)want; uint8_t *body = malloc(bl ? bl : 1);
    if (body) memcpy(body, t->cb + hl, bl);
    t->cap = 0; t->clen = 0;
    pthread_mutex_unlock(&cdn_st_mu);
    if (!body) return;
    char tmp[600]; snprintf(tmp, sizeof tmp, "%s.part", path);
    make_parents(path);
    FILE *f = fopen(tmp, "wb");
    int ok = f && fwrite(body, 1, bl, f) == bl; if (f) ok = (fclose(f) == 0) && ok;
    free(body);
    if (ok && rename(tmp, path) == 0) {
        __atomic_add_fetch(&cdn_saved, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&cdn_saved_bytes, (long long)bl, __ATOMIC_RELAXED);
        if (cdn_saved <= 3) fprintf(stderr, "[cdncache] saved %s (%zu bytes)\n", path, bl);
        cdn_stats();
    } else remove(tmp);
}
static void nst_close(uint64_t s) {
    cdn_forget(s);
    pthread_mutex_lock(&nst_mu);
    NetStat *t = nst_get(s, 0); if (t) { nst_line(t, "closed"); t->used = 0; }
    pthread_mutex_unlock(&nst_mu);
}
static void nst_peer(uint64_t s, const char *peer) {
    pthread_mutex_lock(&nst_mu); NetStat *t = nst_get(s, 1); if (t) snprintf(t->peer, sizeof t->peer, "%s", peer); pthread_mutex_unlock(&nst_mu);
}
static int64_t net_recv(uint64_t s, void *buf, size_t n, int hflags) {
    { int64_t q = cdn_take(s, buf, n, (hflags & MSG_PEEK) != 0); if (q >= 0) { if (!(hflags & MSG_PEEK)) nst_count(s, buf, q, 0, 0); return q; } }
#ifdef _WIN32
    int r = recv((hsock_t)s, buf, n > 0x7fffffff ? 0x7fffffff : (int)n, hflags);
#else
    ssize_t r = recv((hsock_t)s, buf, n, hflags);
#endif
    if (r < 0) { errno = lx_net(hs_err()); nst_count(s, buf, -1, 0, errno); return -1; }
    if (!(hflags & MSG_PEEK)) { nst_count(s, buf, r, 0, 0); cdn_on_recv(s, buf, r); }
    return r;
}
static int64_t net_send(uint64_t s, const void *buf, size_t n, int hflags) {
    if (cdn_on_send(s, buf, n)) { nst_count(s, buf, (int64_t)n, 1, 0); return (int64_t)n; }   /* answered from the CDN cache */
#ifdef _WIN32
    int r = send((hsock_t)s, buf, n > 0x7fffffff ? 0x7fffffff : (int)n, hflags);
#else
    ssize_t r = send((hsock_t)s, buf, n, hflags | MSG_NOSIGNAL);
#endif
    if (r < 0) { errno = lx_net(hs_err()); nst_count(s, buf, -1, 1, errno); return -1; }
    nst_count(s, buf, r, 1, 0);
    return r;
}
void imp_socket(Ctx *c) {
    int dom = (int)A(0), type = (int)A(1), proto = (int)A(2);
    if (!net_init()) { net_note_once("socket"); errno = 97; c->x[0] = ~0ull; return; }
    int nb = type & 04000, ce = type & 02000000; type &= 0xf;
    int hd = dom == 2 ? AF_INET : dom == 10 ? AF_INET6 : -1;
    if (hd < 0) { fprintf(stderr, "[net] socket family %d not supported\n", dom); errno = 97; c->x[0] = ~0ull; return; }
    hsock_t h = socket(hd, type, proto);
    if (h == HS_BAD) NET_FAIL();
    if (nb) hs_set_nonblock(h, 1);
    int fd = net_add(h, nb, ce);
    if (fd < 0) { hs_close(h); c->x[0] = ~0ull; return; }
    if (type == 2) { int one = 1; setsockopt(h, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one); }   /* LAN discovery broadcasts "getinfo" */
    if (type == 2) { static int nu = 0; if (nu < 40) { nu++; fprintf(stderr, "[net] udp socket fd %d (family %d, proto %d, nonblock %d) lr %#llx\n", fd, dom, proto, nb ? 1 : 0, (unsigned long long)(c->x[30] - rt_img_base)); } }
    RET(fd);
}
int rt_net_is_offline(void) { net_init(); return net_offline; }
int rt_net_no_internet(void) { net_init(); return net_offline || net_off; }   /* WZM_OFFLINE=1 or hard */
#define CDN_HOST "cod-assets.cdn.callofduty.com"
/* Offline CDN responder on 127.0.0.1:<port>. Saved content chunks never reach it (the CDN cache answers those inside
 * net_send). It serves the content installer's own files (CDNi: environment.config, manifests, hwc_override.ff, ...)
 * from cdn_cache/<host>/<path>, saved beforehand by WZM-Fetch-CDNi.bat; anything not saved gets 404 and is listed in
 * cdn_cache/_missing.txt so the fetcher can pick it up. dev.cdni always answers 403, like the real (non-public) one. */
static int cdn_srv_port;
static pthread_mutex_t cdn_miss_mu = PTHREAD_MUTEX_INITIALIZER;
static void cdn_srv_note_miss(const char *host, const char *path) {
    pthread_mutex_lock(&cdn_miss_mu);
    int seen = 0; FILE *f = fopen("cdn_cache/_missing.txt", "rb");
    if (f) { char l[1200], want[1200]; snprintf(want, sizeof want, "%s %s\n", host, path);
        while (fgets(l, sizeof l, f)) if (!strcmp(l, want)) { seen = 1; break; } fclose(f); }
    if (!seen && (f = fopen("cdn_cache/_missing.txt", "ab")) != NULL) { fprintf(f, "%s %s\n", host, path); fclose(f); }
    pthread_mutex_unlock(&cdn_miss_mu);
}
/* Stream fill: a streamed file (texture / model detail) that is not saved yet is fetched once from the game's own CDN,
 * stored in cdn_cache/ and served; from then on it is local, so the game stays offline for everything else and every
 * new map or skin fills the cache as it is first seen. Only the two content hosts are fetched. [network] cdn_fill=0 or
 * WZM_CDN_FILL=0 turns it off (then misses are only listed in _missing.txt for WZM-Fetch-Streams.bat). A path the
 * CDN answers with an error is not asked again in this session; after 3 network failures in a row (no internet)
 * fetching pauses for 2 minutes. */
static int cdn_fill_on(void) {
    static int on = -1;
    if (on < 0) { extern const char *rt_setting(const char *, const char *, const char *); const char *e = getenv("WZM_CDN_FILL");
        if (!e) e = rt_setting("network", "cdn_fill", "1"); on = strcmp(e, "0") != 0;
        fprintf(stderr, "[cdnsrv] stream fill %s\n", on ? "on: missing streamed files are fetched once from the CDN and saved" : "off"); }
    return on;
}
static pthread_mutex_t cdn_fill_mu = PTHREAD_MUTEX_INITIALIZER;
/* paths being fetched right now: the game asks for one content aggregate (~140 MB) in several parallel range requests,
 * and each used to start its own full download of the same file (player log 2026-12-03: 5 aggregates fetched several
 * times over; the losers' failed renames counted as network failures and paused the fill for 2 minutes). Now the first
 * request fetches and the others wait for it. */
static pthread_cond_t cdn_fill_cv = PTHREAD_COND_INITIALIZER;
static char cdn_fill_busy[32][1100]; static int cdn_fill_nbusy;
static char cdn_fill_bad[256][160]; static int cdn_fill_nbad, cdn_fill_netfail; static time_t cdn_fill_pause_until;
static long long cdn_fill_files, cdn_fill_bytes;
/* [cdnwhy] (2026-12-16, tickets #0080 #0082 #0083 #0090: "Connecting to the update server" for ever, and nothing in the log
 * said why) the last failed fetch, with its reason; "" once a fetch worked again. scene_watch prints it. */
static char cdn_why[400];
static void cdn_why_set(const char *host, const char *path, const char *what, long code) {
    static int n = 0; char t[sizeof cdn_why];
    snprintf(t, sizeof t, "%s%.200s: %s %ld", host, path, what, code);
    pthread_mutex_lock(&cdn_fill_mu); snprintf(cdn_why, sizeof cdn_why, "%s", t); int show = n < 40; n++; pthread_mutex_unlock(&cdn_fill_mu);
    if (show) fprintf(stderr, "[cdnsrv] stream fill failed: %s\n", t);
}
void rt_cdn_trouble(char *out, size_t n) { pthread_mutex_lock(&cdn_fill_mu); snprintf(out, n, "%s", cdn_why); pthread_mutex_unlock(&cdn_fill_mu); }
#ifdef _WIN32
static int cdn_fill_fetch(const char *host, const char *path, const char *dest) {   /* 1 = saved, 0 = CDN error, -1 = network */
    static HINTERNET ses;
    if (!ses) { pthread_mutex_lock(&cdn_fill_mu);
        if (!ses) { ses = WinHttpOpen(L"Dalvik/2.1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (ses) WinHttpSetTimeouts(ses, 10000, 10000, 20000, 30000); }
        pthread_mutex_unlock(&cdn_fill_mu); }
    if (!ses) return -1;
    wchar_t whost[256], wpath[1100];
    if (!MultiByteToWideChar(CP_UTF8, 0, host, -1, whost, 256) || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1100)) return 0;
    int res = -1;
    HINTERNET c = WinHttpConnect(ses, whost, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!c) return -1;
    HINTERNET r = WinHttpOpenRequest(c, L"GET", wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, NULL)) {
        DWORD code = 0, len = sizeof code;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
        if (code != 200) { cdn_why_set(host, path, "HTTP", (long)code); res = code >= 500 || code == 429 || code == 408 ? -1 : 0; }   /* a busy server is not "not on the CDN": ask again later */
        else {
            long long want = -1; wchar_t cl[32]; DWORD cll = sizeof cl;
            if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, cl, &cll, WINHTTP_NO_HEADER_INDEX)) want = _wtoi64(cl);
            char tmp[1500]; snprintf(tmp, sizeof tmp, "%s.fill%lu", dest, (unsigned long)GetCurrentThreadId());
            make_parents((char *)dest);
            FILE *f = fopen(tmp, "wb");
            if (f) {
                char *buf = malloc(65536); long long total = 0; int ok = buf != NULL;
                while (ok) {
                    DWORD avail = 0, got = 0;
                    if (!WinHttpQueryDataAvailable(r, &avail)) { ok = 0; break; }
                    if (avail == 0) break;
                    if (avail > 65536) avail = 65536;
                    if (!WinHttpReadData(r, buf, avail, &got)) { ok = 0; break; }
                    if (got == 0) break;
                    if (fwrite(buf, 1, got, f) != (size_t)got) { ok = 0; break; }
                    total += got;
                }
                free(buf);
                if (fclose(f) != 0) ok = 0;
                if (ok && want >= 0 && total != want) ok = 0;   /* cut off: never keep a short file */
                struct stat dst;
                if (ok && rename(tmp, dest) == 0) {
                    res = 1;
                    pthread_mutex_lock(&cdn_fill_mu); cdn_fill_files++; cdn_fill_bytes += total; pthread_mutex_unlock(&cdn_fill_mu);
                } else if (ok && !stat(dest, &dst) && (long long)dst.st_size == total) {
                    remove(tmp); res = 1;   /* another fetch saved the same file first (Windows rename does not replace): not a network failure */
                } else { cdn_why_set(host, path, ok ? "cannot save the file, error" : "cut off, Windows error", (long)GetLastError()); remove(tmp); res = -1; }
            } else cdn_why_set(host, path, "cannot write to cdn_cache, error", (long)errno);
        }
    } else cdn_why_set(host, path, "no connection, Windows error", (long)GetLastError());
    if (r) WinHttpCloseHandle(r);
    WinHttpCloseHandle(c);
    return res;
}
#else
/* Linux (2026-12-13): the same fetch through the system's curl (else wget), started with posix_spawn. The runtime has no
 * HTTP client of its own on Linux, and the stub that stood here made every stream fill a "network failure": in offline
 * mode the game's installer then waited forever for its mandatory content aggregates (tester log 2026-12-13: CDNI state
 * 0x1d, ag_..._mand_ts2_00N -> 404, "the CDN is not reachable (offline?)"). 1 = saved, 0 = CDN error, -1 = network. */
extern char **environ;
static int cdn_fill_find(const char *name, char *out, size_t n) {   /* name in $PATH -> its full path */
    const char *pe = getenv("PATH"); char dirs[4096], *save = NULL;
    snprintf(dirs, sizeof dirs, "%s", pe && *pe ? pe : "/usr/local/bin:/usr/bin:/bin");
    for (char *d = strtok_r(dirs, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        snprintf(out, n, "%s/%s", *d ? d : ".", name);
        if (access(out, X_OK) == 0) return 1;
    }
    return 0;
}
static int cdn_fill_tool(char *out, size_t n) {   /* 1 curl, 2 wget, 0 neither; out = its full path */
    static int tool = -1; static char path[512];
    pthread_mutex_lock(&cdn_fill_mu);
    if (tool < 0) {
        tool = cdn_fill_find("curl", path, sizeof path) ? 1 : cdn_fill_find("wget", path, sizeof path) ? 2 : 0;
        if (tool) fprintf(stderr, "[cdnsrv] stream fill fetches with %s\n", path);
        else fprintf(stderr, "[cdnsrv] stream fill: neither curl nor wget found - install curl, or the game cannot fetch missing content offline\n");
    }
    int t = tool; snprintf(out, n, "%s", path);
    pthread_mutex_unlock(&cdn_fill_mu);
    return t;
}
static int cdn_fill_fetch(const char *host, const char *path, const char *dest) {
    char exe[512]; int t = cdn_fill_tool(exe, sizeof exe);
    if (!t) return -1;
    char url[1400], tmp[1500], st[1520];
    snprintf(url, sizeof url, "https://%s%s", host, path);
    snprintf(tmp, sizeof tmp, "%s.fill%lx", dest, (unsigned long)pthread_self());
    snprintf(st, sizeof st, "%s.st", tmp);
    make_parents(dest);
    char *argv[32]; int n = 0;
    if (t == 1) {
        static char *const A[] = { "curl", "-sS", "-L", "--fail", "--connect-timeout", "10", "--speed-limit", "1024", "--speed-time", "30",
                                   "-A", "Dalvik/2.1.0", "-w", "%{http_code} %{size_download}\\n", "-o" };
        for (unsigned i = 0; i < sizeof A / sizeof A[0]; i++) argv[n++] = A[i];
    } else {
        static char *const A[] = { "wget", "-q", "-T", "30", "-t", "1", "-U", "Dalvik/2.1.0", "-O" };
        for (unsigned i = 0; i < sizeof A / sizeof A[0]; i++) argv[n++] = A[i];
    }
    argv[n++] = tmp; argv[n++] = url; argv[n] = NULL;
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, st, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid; int rc = posix_spawn(&pid, exe, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) { remove(st); return -1; }
    int status = 0, ex = -1;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) { status = -1; break; }
    if (status != -1 && WIFEXITED(status)) ex = WEXITSTATUS(status);
    int code = 0; long long got = -1;
    { FILE *f = fopen(st, "rb"); if (f) { if (fscanf(f, "%d %lld", &code, &got) < 1) code = 0; fclose(f); } remove(st); }
    struct stat ts;
    if (ex == 0 && !stat(tmp, &ts) && (got < 0 || ts.st_size == got)) {
        long long total = ts.st_size; struct stat dst;
        if (rename(tmp, dest) == 0) {
            pthread_mutex_lock(&cdn_fill_mu); cdn_fill_files++; cdn_fill_bytes += total; pthread_mutex_unlock(&cdn_fill_mu);
            return 1;
        }
        if (!stat(dest, &dst) && (long long)dst.st_size == total) { remove(tmp); return 1; }
        remove(tmp); return -1;
    }
    remove(tmp);
    if ((t == 1 && (ex == 22 || code >= 400)) || (t == 2 && ex == 8)) return 0;   /* the CDN answered with an error (404 ...) */
    return -1;   /* no connection, timeout, cut off */
}
#endif
static int cdn_fill(const char *host, const char *path, const char *dest) {   /* 1 if dest now exists */
    if (!cdn_fill_on()) return 0;
    if (strcmp(host, CDN_HOST) && !strstr(host, ".cdni.callofduty.com")) return 0;
    if (!strncmp(host, "dev.", 4)) return 0;
    if (!strcmp(host, CDN_HOST) && !texture_dl_on()) return 0;   /* Texture download off: streamed textures / models stay missing */
    char key[160]; snprintf(key, sizeof key, "%s", path);
    pthread_mutex_lock(&cdn_fill_mu);
    int skip = time(NULL) < cdn_fill_pause_until;
    for (int i = 0; i < cdn_fill_nbad && !skip; i++) if (!strcmp(cdn_fill_bad[i], key)) skip = 1;
    pthread_mutex_unlock(&cdn_fill_mu);
    if (skip) return 0;
    pthread_mutex_lock(&cdn_fill_mu);
    int waited = 0;
    for (;;) {   /* already being fetched by another request: wait for it, then use what it saved (no second try now) */
        int busy = 0; for (int i = 0; i < cdn_fill_nbusy; i++) if (!strcmp(cdn_fill_busy[i], dest)) { busy = 1; break; }
        if (!busy) break;
        if (!waited) { static int nw = 0; if (nw < 20) { nw++; fprintf(stderr, "[cdnsrv] stream fill: %s%s is being fetched already: waiting for it\n", host, path); } }
        waited = 1;
        pthread_cond_wait(&cdn_fill_cv, &cdn_fill_mu);
    }
    if (waited) { pthread_mutex_unlock(&cdn_fill_mu); struct stat st; return !stat(dest, &st) && (st.st_mode & S_IFMT) == S_IFREG; }
    int slot = -1;
    if (cdn_fill_nbusy < 32 && strlen(dest) < sizeof cdn_fill_busy[0]) { slot = cdn_fill_nbusy++; strcpy(cdn_fill_busy[slot], dest); }
    pthread_mutex_unlock(&cdn_fill_mu);
    int r = cdn_fill_fetch(host, path, dest);
    pthread_mutex_lock(&cdn_fill_mu);
    if (slot >= 0) {   /* off the busy list (swap the last entry in) and wake the waiting requests */
        for (int i = 0; i < cdn_fill_nbusy; i++) if (!strcmp(cdn_fill_busy[i], dest)) {
            if (i != cdn_fill_nbusy - 1) strcpy(cdn_fill_busy[i], cdn_fill_busy[cdn_fill_nbusy - 1]);
            cdn_fill_nbusy--; break; }
        pthread_cond_broadcast(&cdn_fill_cv);
    }
    if (r == 1) { cdn_fill_netfail = 0; cdn_why[0] = 0; }
    else if (r == 0) { snprintf(cdn_fill_bad[cdn_fill_nbad % 256], sizeof cdn_fill_bad[0], "%s", key); cdn_fill_nbad++; if (cdn_fill_nbad > 256) cdn_fill_nbad = 256; }
    else if (++cdn_fill_netfail >= 3) { cdn_fill_netfail = 0; cdn_fill_pause_until = time(NULL) + 120;
        fprintf(stderr, "[cdnsrv] stream fill: the CDN is not reachable (offline?): paused for 2 minutes\n"); }
    long long nf = cdn_fill_files, nb = cdn_fill_bytes;
    pthread_mutex_unlock(&cdn_fill_mu);
    static int nl = 0;
    if (r == 1 && (nl < 60 || nf % 100 == 0)) { nl++; fprintf(stderr, "[cdnsrv] stream fill: fetched and saved %s%s (%lld files, %.1f MB this session)\n", host, path, nf, nb / 1048576.0); }
    else if (r == 0 && nl < 60) { nl++; fprintf(stderr, "[cdnsrv] stream fill: %s%s is not on the CDN\n", host, path); }
    return r == 1;
}
/* [mfcheck] (2026-12-16) The content manifest and hwc_override.ff are fixed files of this game version. A damaged copy in
 * cdn_cache/ (crash or power cut while it was written, full disk) was served for ever and the game never left
 * "Connecting to the update server". Checked once per start; a wrong one is removed and fetched again. 1 = fine. */
static int cdn_file_ok(const char *path, const char *fn) {
    static const struct { const char *end; long long size; uint64_t fnv; } K[] = {
        { "/cdni_manifest_23701125.manifest.bb867be4", 1264784, 0x6177e5f79bba00c1ull }, { "/ff/19854920/android/hwc_override.ff", 5600, 0x172f9fc8c3272687ull } };
    static volatile int good[2]; size_t pl = strlen(path);
    for (int i = 0; i < 2; i++) { size_t el = strlen(K[i].end);
        if (pl < el || strcmp(path + pl - el, K[i].end)) continue;
        if (good[i]) return 1;
        FILE *f = fopen(fn, "rb"); if (!f) return 1;
        uint64_t h = 0xcbf29ce484222325ull; long long n = 0; unsigned char b[4096]; size_t g;
        while ((g = fread(b, 1, sizeof b, f)) > 0) { for (size_t j = 0; j < g; j++) h = (h ^ b[j]) * 0x100000001b3ull; n += (long long)g; }
        fclose(f);
        if (n == K[i].size && h == K[i].fnv) { good[i] = 1; return 1; }
        fprintf(stderr, "[cdnsrv] %s is damaged (%lld of %lld bytes, checksum %016llx): fetched again\n", fn, n, K[i].size, (unsigned long long)h);
        return 0; }
    return 1;
}
/* [mfcheck] the same manifest also lies in the content folder as the game's content index: use that copy when cdn_cache/ has
 * none (no internet needed). 1 = fn exists now. */
static int cdn_mf_from_index(const char *path, const char *fn) {
    static const char idx[] = "fs/storage/emulated/0/Android/data/com.activision.callofduty.wzm310x/files/shard_cache/abb52c86314bfe23h09d1370ab70f589d1682ec5";
    const char *sl = strrchr(path, '/'); if (!sl || strcmp(sl, "/cdni_manifest_23701125.manifest.bb867be4")) return 0;
    FILE *f = fopen(idx, "rb"); if (!f) return 0;
    char tmp[1500]; snprintf(tmp, sizeof tmp, "%s.idx%lu", fn, (unsigned long)(uintptr_t)pthread_self());
    char *b = malloc(1264785); size_t n = b ? fread(b, 1, 1264785, f) : 0; fclose(f);
    int ok = n == 1264784; FILE *o = NULL;
    if (ok) { make_parents((char *)fn); o = fopen(tmp, "wb"); ok = o != NULL; }
    if (o) { if (fwrite(b, 1, n, o) != n) ok = 0; if (fclose(o) != 0) ok = 0; }
    free(b);
    if (ok) ok = cdn_file_ok(path, tmp) && rename(tmp, fn) == 0;
    if (!ok) { if (o) remove(tmp); return 0; }
    fprintf(stderr, "[cdnsrv] %s restored from the content index\n", fn);
    return 1;
}
#include "cdn_agg.h"
static int cdn_srv_out(void *v, const uint8_t *b, size_t n) {   /* 0 = the game closed the connection */
    hsock_t k = (hsock_t)(uintptr_t)v;
    while (n) { int s = send(k, (const char *)b, (int)(n > 1 << 20 ? 1 << 20 : n), 0); if (s <= 0) return 0; b += s; n -= (size_t)s; }
    return 1;
}
/* [cdnagg] the game's speed test files (qos0..3, 100 MB): made up here; fetching them took the connection away from the
 * packages that the start is waiting for. */
static long long cdn_qos_size(const char *path) {
    static const char pre[] = "/wzm/shard_cdn/android/qos"; size_t n = sizeof pre - 1;
    return !strncmp(path, pre, n) && path[n] >= '0' && path[n] <= '3' && !path[n + 1] ? 104857600 : 0;
}
static int cdn_srv_answer(hsock_t k, char *req) {   /* 0 = close the connection */
    char method[8] = "", path[1024] = "", host[256] = "";
    if (sscanf(req, "%7s %1023s", method, path) != 2) method[0] = 0;
    const char *h = strstr(req, "\r\nHost: ");
    if (h) { h += 8; size_t n = strcspn(h, "\r\n:"); if (n >= sizeof host) n = sizeof host - 1; memcpy(host, h, n); host[n] = 0; }
    char *q = strchr(path, '?'); if (q) *q = 0;
    long long r0 = -1, r1 = -1; const char *rg = strstr(req, "\r\nRange: bytes=");
    if (rg) { if (sscanf(rg + 15, "%lld-%lld", &r0, &r1) < 1) r0 = r1 = -1; }
    int head = !strcmp(method, "HEAD"), get = !strcmp(method, "GET");
    char hdr[512];
    if (!strncmp(host, "dev.cdni.", 9)) {
        static const char r403[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
        send(k, r403, (int)sizeof r403 - 1, 0); return 1;
    }
    int safe = (head || get) && path[0] == '/' && host[0] && !strstr(path, "..") && !strchr(path, '\\') && !strchr(host, '/') && !strstr(host, "..");
    char fn[1400]; FILE *f = NULL; const AggPack *ap = NULL; long long qos = 0;
    if (safe) { if (strcmp(host, CDN_HOST)) snprintf(fn, sizeof fn, "cdn_cache/%s%s", host, path); else snprintf(fn, sizeof fn, "cdn_cache%s", path);
        struct stat st;
        if (!strcmp(path, "/wzm")) ;   /* the game's "is the CDN there" question: the CDN has no such file, so the answer is 404 without asking it (a slow or blocked connection held the boot up here) */
        else if (!stat(fn, &st) && (st.st_mode & S_IFMT) == S_IFREG && (cdn_file_ok(path, fn) || remove(fn) != 0)) f = fopen(fn, "rb");
        else if ((ap = agg_find(path)) != NULL || (qos = cdn_qos_size(path)) != 0) ;   /* [cdnagg] made here, see below */
        else if (agg_shard_file(path, fn)) f = fopen(fn, "rb");
        else if ((cdn_mf_from_index(path, fn) || cdn_fill(host, path, fn)) && !stat(fn, &st) && (st.st_mode & S_IFMT) == S_IFREG) f = fopen(fn, "rb"); }
    if (!f && !ap && !qos) {
        static const char r404[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
        send(k, r404, (int)sizeof r404 - 1, 0);
        if (safe) cdn_srv_note_miss(host, path);
        static int nm = 0; if (nm < 40) { nm++; fprintf(stderr, "[cdnsrv] %s %s%s -> 404 (not saved)\n", method, host, path); }
        return 1;
    }
    if (f) fseek(f, 0, SEEK_END);
    long long size = f ? ftell(f) : ap ? ap->size : qos, from = 0, to = size - 1;
    int partial = 0;
    if (r0 >= 0 && r0 < size) { from = r0; if (r1 >= r0 && r1 < size) to = r1; partial = 1; }
    long long len = size ? to - from + 1 : 0;
    if (partial) snprintf(hdr, sizeof hdr, "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\nContent-Range: bytes %lld-%lld/%lld\r\n"
                          "Content-Length: %lld\r\nAccept-Ranges: bytes\r\nConnection: keep-alive\r\n\r\n", from, to, size, len);
    else snprintf(hdr, sizeof hdr, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %lld\r\nAccept-Ranges: bytes\r\n"
                  "Connection: keep-alive\r\n\r\n", len);
    send(k, hdr, (int)strlen(hdr), 0);
    if (!f) {
        int ok = 1; long long net = 0; time_t t0 = time(NULL);
        if (get && ap) ok = agg_send(ap, host, path, from, to, cdn_srv_out, (void *)(uintptr_t)k, &net);
        else if (get) { uint8_t b[65536]; uint32_t x = 0x9e3779b9u; for (size_t i = 0; i < sizeof b; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; b[i] = (uint8_t)x; }
            for (long long left = len; left > 0 && ok; left -= (long long)sizeof b) ok = cdn_srv_out((void *)(uintptr_t)k, b, left < (long long)sizeof b ? (size_t)left : sizeof b); }
        static int na = 0; if (na < 300) { na++; fprintf(stderr, "[cdnsrv] %s %s%s -> %d (%lld bytes from %lld, %s, %lld from the CDN, %d s)%s\n", method, host, path, partial ? 206 : 200, len, from,
            ap ? "built from the content files" : "speed test", net, (int)(time(NULL) - t0), ok ? "" : ": NOT complete"); }
        return ok;
    }
    if (get) { fseek(f, (long)from, SEEK_SET); char b[65536]; long long left = len;
        while (left > 0) { size_t w = left > (long long)sizeof b ? sizeof b : (size_t)left; size_t g = fread(b, 1, w, f); if (!g) break;
            size_t o = 0; while (o < g) { int s2 = send(k, b + o, (int)(g - o), 0); if (s2 <= 0) { left = 0; break; } o += (size_t)s2; }
            left -= (long long)g; } }
    fclose(f);
    static int ns = 0; if (ns < 200) { ns++; fprintf(stderr, "[cdnsrv] %s %s%s -> %d (%lld bytes, saved)\n", method, host, path, partial ? 206 : 200, len); }
    return 1;
}
static void *cdn_srv_conn(void *arg) {
    hsock_t k = (hsock_t)(uintptr_t)arg; char buf[16384]; int have = 0;
    for (;;) {
        int r = recv(k, buf + have, (int)sizeof buf - have - 1, 0);
        if (r <= 0) break;
        have += r; buf[have] = 0;
        char *e; int go = 1;
        while (go && (e = strstr(buf, "\r\n\r\n")) != NULL) {
            e[2] = 0; go = cdn_srv_answer(k, buf); e[2] = '\r';
            int used = (int)(e + 4 - buf); memmove(buf, buf + used, (size_t)(have - used)); have -= used; buf[have] = 0;
        }
        if (!go || have >= (int)sizeof buf - 1) break;
    }
    hs_close(k); return NULL;
}
static void *cdn_srv_main(void *arg) {
    hsock_t l = (hsock_t)(uintptr_t)arg;
    for (;;) { hsock_t k = accept(l, NULL, NULL); if (k == HS_BAD) break;
        pthread_t t; if (pthread_create(&t, NULL, cdn_srv_conn, (void *)(uintptr_t)k) == 0) pthread_detach(t); else hs_close(k); }
    return NULL;
}
static pthread_once_t cdn_srv_once = PTHREAD_ONCE_INIT;
static void cdn_srv_init(void) {
    hsock_t l = socket(AF_INET, SOCK_STREAM, 0); if (l == HS_BAD) return;
    struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7f000001); a.sin_port = 0;
    socklen_t al = sizeof a;
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 64) || getsockname(l, (struct sockaddr *)&a, &al)) { hs_close(l); return; }
    pthread_t t; if (pthread_create(&t, NULL, cdn_srv_main, (void *)(uintptr_t)l)) { hs_close(l); return; }
    pthread_detach(t); cdn_srv_port = ntohs(a.sin_port);
    fprintf(stderr, "[net] offline CDN responder on 127.0.0.1:%d (saved chunks are served from cdn_cache/)\n", cdn_srv_port);
}
static int cdn_srv_get_port(void) { pthread_once(&cdn_srv_once, cdn_srv_init); return cdn_srv_port; }
/* Private / link-local addresses (10/8, 172.16/12, 192.168/16, 169.254/16, fc00::/7, fe80::/10). Offline mode still
 * lets the game reach these, so two PCs on one home network can play System Link. WZM_LAN=0 blocks them too. */
/* LAN GAME > JOIN BY IP (wzmGraphics.lua, lab_offline.c "lan:ip=a.b.c.d"): the address typed in, host byte order, 0 =
 * none. The LAN search's getinfo broadcasts are also sent straight to it (imp_sendto), so a host outside the broadcast
 * range (another subnet, a VPN) answers too; it is reachable offline like the private ranges. */
volatile uint32_t rt_lan_direct_ip = 0;
/* ONLINE play (PC main menu > ONLINE, lab_offline.c "lan:online=1"): while a game is hosted or joined by IP, players
 * that reach this PC from the internet (recvfrom, public addresses) may be answered too (net_is_lan), not only the
 * home network; off again with "lan:online=0". */
volatile int rt_net_online = 0;
static volatile uint32_t net_peers[32]; static volatile long net_peer_n = 0;
static int net_peer_known(uint32_t a) { for (int i = 0; i < 32; i++) if (net_peers[i] == a) return 1; return 0; }
static int ip4_private(uint32_t a) { return (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8 || (a >> 16) == 0xa9fe || (a >> 24) == 127; }
static void net_peer_add(uint32_t a) {
    if (!a || ip4_private(a) || net_peer_known(a)) return;
    long i = InterlockedIncrement(&net_peer_n) - 1; net_peers[i & 31] = a;
    fprintf(stderr, "[lan] online: player address %u.%u.%u.%u allowed\n", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255); fflush(stderr);
}
const char *rt_lan_my_ip(void);
/* joined by a public IP: the host's records carry its home-network address (Demonware's public-address lookup is
 * offline), which can't be reached from here; a private destination outside our own /24 goes to the typed IP instead */
static void net_redirect_join(struct sockaddr_storage *ss) {
    if (!rt_lan_direct_ip || ip4_private(rt_lan_direct_ip) || ss->ss_family != AF_INET || wzmnet_on()) return;   /* p2p: the host advertises its 10.77 address */
    uint32_t d = ntohl(((struct sockaddr_in *)ss)->sin_addr.s_addr);
    if (!ip4_private(d) || (d >> 24) == 127 || (d & 0xff) == 0xff || d == rt_lan_direct_ip) return;
    struct in_addr me; uint32_t m = 0; if (inet_pton(AF_INET, rt_lan_my_ip(), &me) == 1) m = ntohl(me.s_addr);
    if (m && (d >> 8) == (m >> 8)) return;   /* our own home network */
    ((struct sockaddr_in *)ss)->sin_addr.s_addr = htonl(rt_lan_direct_ip);
    static volatile long nr = 0;
    if (InterlockedIncrement(&nr) <= 40) { fprintf(stderr, "[lan] online: %u.%u.%u.%u (host's home address) -> the joined IP\n", d >> 24, (d >> 16) & 255, (d >> 8) & 255, d & 255); fflush(stderr); }
}
static int net_is_lan(const struct sockaddr *sa) {
    static int on = -1; if (on < 0) { const char *e = getenv("WZM_LAN"); on = !(e && !strcmp(e, "0")); }
    if (!on) return 0;
    if (sa->sa_family == AF_INET) {
        uint32_t a = ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr);
        if (rt_lan_direct_ip && a == rt_lan_direct_ip) return 1;
        if (rt_net_online && net_peer_known(a)) return 1;
        return (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8 || (a >> 16) == 0xa9fe;
    }
    if (sa->sa_family == AF_INET6) {
        const unsigned char *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
        return (b[0] & 0xfe) == 0xfc || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80);
    }
    return 0;
}
/* this PC's IPv4 address on the network (the interface a UDP socket would use towards a private address; connect()
 * on UDP sends nothing), for LAN GAME > HOST: the other players type it under JOIN BY IP */
const char *rt_lan_my_ip(void) {
    if (wzmnet_on()) {   /* online (virtual LAN): the HOST page shows the 10.77 address the others type in */
        static char vip[24]; uint32_t v = wzmnet_vip(); snprintf(vip, sizeof vip, "%u.%u.%u.%u", v >> 24, v >> 16 & 255, v >> 8 & 255, v & 255); return vip; }
    static char ip[48]; static int done = 0;
    if (done) return ip;
    done = 1; ip[0] = 0;
    static const char *const probe[] = {"192.168.0.1", "10.0.0.1", "172.16.0.1", "8.8.8.8"};
    for (int i = 0; i < 4 && !ip[0]; i++) {
        struct sockaddr_in to; memset(&to, 0, sizeof to); to.sin_family = AF_INET; to.sin_port = htons(9);
        if (inet_pton(AF_INET, probe[i], &to.sin_addr) != 1) continue;
#ifdef _WIN32
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (s == INVALID_SOCKET) continue;
#else
        int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (s < 0) continue;
#endif
        if (connect(s, (struct sockaddr *)&to, sizeof to) == 0) {
            struct sockaddr_in me; socklen_t ml = sizeof me; memset(&me, 0, sizeof me);
            if (getsockname(s, (struct sockaddr *)&me, &ml) == 0 && me.sin_addr.s_addr) inet_ntop(AF_INET, &me.sin_addr, ip, sizeof ip);
        }
#ifdef _WIN32
        closesocket(s);
#else
        close(s);
#endif
    }
    return ip;
}
/* online (virtual LAN, wzmnet.c): the game socket's own port (the peer answers to it), and UDP sockets connect()ed to
 * a 10.77.x.y address (send() then goes through wzmnet too) */
static uint16_t p2p_sock_port(hsock_t h) {
    struct sockaddr_storage me; socklen_t ml = sizeof me;
    if (getsockname(h, (struct sockaddr *)&me, &ml)) return 0;
    return me.ss_family == AF_INET ? ntohs(((struct sockaddr_in *)&me)->sin_port) : me.ss_family == AF_INET6 ? ntohs(((struct sockaddr_in6 *)&me)->sin6_port) : 0;
}
static struct { hsock_t h; uint32_t ip; uint16_t port; } p2p_conn[32]; static pthread_mutex_t p2p_conn_mu = PTHREAD_MUTEX_INITIALIZER;
static void p2p_conn_set(hsock_t h, uint32_t ip, uint16_t port) {
    pthread_mutex_lock(&p2p_conn_mu); int k, f = -1;
    for (k = 0; k < 32; k++) { if (p2p_conn[k].h == h && p2p_conn[k].ip) break; if (f < 0 && !p2p_conn[k].ip) f = k; }
    if (k == 32) k = f;
    if (k >= 0) { p2p_conn[k].h = h; p2p_conn[k].ip = ip; p2p_conn[k].port = port; }
    pthread_mutex_unlock(&p2p_conn_mu);
}
static int p2p_conn_get(hsock_t h, uint32_t *ip, uint16_t *port) {
    int hit = 0; pthread_mutex_lock(&p2p_conn_mu);
    for (int k = 0; k < 32; k++) if (p2p_conn[k].ip && p2p_conn[k].h == h) { *ip = p2p_conn[k].ip; *port = p2p_conn[k].port; hit = 1; break; }
    pthread_mutex_unlock(&p2p_conn_mu); return hit;
}
void imp_connect(Ctx *c) {
    GET_SOCK(A(0), h);
    struct sockaddr_storage ss; int l = sa_in(A(1), (uint32_t)A(2), &ss);
    if (l <= 0) { errno = 97; c->x[0] = ~0ull; return; }
    if (ss.ss_family == AF_INET && wzmnet_is_vip(ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr))) {   /* online: a player's 10.77 address */
        int ty = 0; socklen_t tl = sizeof ty; getsockopt(h, SOL_SOCKET, SO_TYPE, (char *)&ty, &tl);
        char t1[80]; fprintf(stderr, "[p2p] connect %s (%s)\n", sa_text((struct sockaddr *)&ss, t1, sizeof t1), ty == SOCK_DGRAM ? "udp: via peers" : "TCP is not carried yet");
        if (ty == SOCK_DGRAM) { p2p_conn_set(h, ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr), ntohs(((struct sockaddr_in *)&ss)->sin_port)); RET(0); return; }
        errno = 101; c->x[0] = ~0ull; return;
    }
    net_redirect_join(&ss);
    if (net_offline) {      /* only loopback is reachable; loopback port 80 is the CDN (see getaddrinfo) */
        int loop = (ss.ss_family == AF_INET && ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr) >> 24 == 127) ||
                   (ss.ss_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6 *)&ss)->sin6_addr)) ||
                   net_is_lan((struct sockaddr *)&ss);   /* LAN play (System Link): home-network addresses stay reachable */
        if (!loop) { char t0[80]; static int nr = 0; if (nr < 20) { nr++; fprintf(stderr, "[net] offline: connect %s refused\n", sa_text((struct sockaddr *)&ss, t0, sizeof t0)); }
            errno = 101; c->x[0] = ~0ull; return; }                                   /* ENETUNREACH */
        if (ss.ss_family == AF_INET && ntohs(((struct sockaddr_in *)&ss)->sin_port) == 80) {
            int p = cdn_srv_get_port(); if (p) ((struct sockaddr_in *)&ss)->sin_port = htons((uint16_t)p); }
    }
    char t[80]; fprintf(stderr, "[net] connect %s\n", sa_text((struct sockaddr *)&ss, t, sizeof t));
    nst_peer((uint64_t)h, t);
    rt_wait_begin(c, "connect");
    int r = connect(h, (struct sockaddr *)&ss, l);
    rt_wait_end();
    if (r == 0) { RET(0); return; }
    int e = hs_err();
#ifdef _WIN32
    if (e == WSAEWOULDBLOCK) { errno = 115; c->x[0] = ~0ull; return; }   /* non-blocking connect: EINPROGRESS, as on Linux */
#endif
    errno = lx_net(e); c->x[0] = ~0ull;
}
void imp_bind(Ctx *c) {
    GET_SOCK(A(0), h);
    struct sockaddr_storage ss; int l = sa_in(A(1), (uint32_t)A(2), &ss);
    if (l <= 0) { errno = 97; c->x[0] = ~0ull; return; }
    { char t0[80]; static int nb = 0; if (nb < 40) { nb++; fprintf(stderr, "[net] bind fd %d %s lr %#llx\n", (int)A(0), sa_text((struct sockaddr *)&ss, t0, sizeof t0), (unsigned long long)(c->x[30] - rt_img_base)); } }
    if (bind(h, (struct sockaddr *)&ss, l)) NET_FAIL();
    RET(0);
}
void imp_listen(Ctx *c) { GET_SOCK(A(0), h); if (listen(h, (int)A(1))) NET_FAIL(); RET(0); }
void imp_accept(Ctx *c) {
    GET_SOCK(A(0), h);
    struct sockaddr_storage ss; socklen_t l = sizeof ss;
    rt_wait_begin(c, "accept");
    hsock_t n = accept(h, (struct sockaddr *)&ss, &l);
    rt_wait_end();
    if (n == HS_BAD) NET_FAIL();
    hs_set_nonblock(n, 0);       /* Linux: an accepted socket starts blocking (Windows would inherit the listener's mode) */
    if (A(1)) sa_out((struct sockaddr *)&ss, A(1), A(2));
    int fd = net_add(n, 0, 0); if (fd < 0) { hs_close(n); c->x[0] = ~0ull; return; }
    RET(fd);
}
void imp_shutdown(Ctx *c) { GET_SOCK(A(0), h); if (shutdown(h, (int)A(1))) NET_FAIL(); RET(0); }
void imp_send(Ctx *c) {
    GET_SOCK(A(0), h);
    { uint32_t ip; uint16_t port; if (p2p_conn_get(h, &ip, &port) && wzmnet_route(ip, port, p2p_sock_port(h), P(1), (size_t)A(2))) { RET((int64_t)A(2)); return; } }
    RET(net_send((uint64_t)h, P(1), (size_t)A(2), msg_flags((int)A(3))));
}
void imp_recv(Ctx *c) {
    GET_SOCK(A(0), h);
    rt_wait_begin(c, "recv"); int64_t r = net_recv((uint64_t)h, P(1), (size_t)A(2), msg_flags((int)A(3))); rt_wait_end();
    RET(r);
}
void imp_sendto(Ctx *c) {
    GET_SOCK(A(0), h);
    if (!A(4)) { uint32_t ip; uint16_t port; if (p2p_conn_get(h, &ip, &port) && wzmnet_route(ip, port, p2p_sock_port(h), P(1), (size_t)A(2))) { RET((int64_t)A(2)); return; }
        RET(net_send((uint64_t)h, P(1), (size_t)A(2), msg_flags((int)A(3)))); return; }
    struct sockaddr_storage ss; int l = sa_in(A(4), (uint32_t)A(5), &ss);
    if (l <= 0) { errno = 97; c->x[0] = ~0ull; return; }
    if (ss.ss_family == AF_INET && wzmnet_route(ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr), ntohs(((struct sockaddr_in *)&ss)->sin_port), p2p_sock_port(h), P(1), (size_t)A(2))) {
        RET((int64_t)A(2)); return; }   /* online: to a 10.77 player, or a LAN broadcast (all players), via wzmnet; not the real network */
    if (ss.ss_family == AF_INET && wzmnet_on() && ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr) == wzmnet_vip())
        ((struct sockaddr_in *)&ss)->sin_addr.s_addr = htonl(0x7f000001);   /* online: to our own 10.77 address = this PC */
    net_redirect_join(&ss);
    size_t n = (size_t)A(2);
#ifdef _WIN32
    int r = sendto(h, P(1), n > 0x7fffffff ? 0x7fffffff : (int)n, msg_flags((int)A(3)), (struct sockaddr *)&ss, l);
#else
    ssize_t r = sendto(h, P(1), n, msg_flags((int)A(3)) | MSG_NOSIGNAL, (struct sockaddr *)&ss, l);
#endif
    if (rt_lan_direct_ip && ss.ss_family == AF_INET) {   /* JOIN BY IP: the search's getinfo broadcast also goes straight to that address */
        uint32_t d = ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr); unsigned port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        if ((d == 0xffffffffu || (d & 0xff) == 0xff) && port >= 26016 && port <= 26025 && d != rt_lan_direct_ip) {
            struct sockaddr_storage s2 = ss; ((struct sockaddr_in *)&s2)->sin_addr.s_addr = htonl(rt_lan_direct_ip);
#ifdef _WIN32
            int r2 = sendto(h, P(1), n > 0x7fffffff ? 0x7fffffff : (int)n, msg_flags((int)A(3)), (struct sockaddr *)&s2, l);
#else
            ssize_t r2 = sendto(h, P(1), n, msg_flags((int)A(3)) | MSG_NOSIGNAL, (struct sockaddr *)&s2, l);
#endif
            static volatile long nd = 0; char t2[80];
            if (InterlockedIncrement(&nd) <= 40) { fprintf(stderr, "[lan] join by ip: getinfo also sent to %s%s\n", sa_text((struct sockaddr *)&s2, t2, sizeof t2), r2 < 0 ? " (FAILED)" : ""); fflush(stderr); }
        }
    }
    { static volatile long ns = 0; char t0[80]; uint32_t ip4 = ss.ss_family == AF_INET ? ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr) : 0;
      int lanish = (ss.ss_family == AF_INET && (ip4 == 0xffffffffu || (ip4 & 0xff) == 0xff || net_is_lan((struct sockaddr *)&ss))) || ss.ss_family == AF_INET6;
      if (!lanish && ss.ss_family == AF_INET && ip4 >> 24 != 127 && net_offline) { static volatile long ni = 0; char t1[80];   /* offline, nothing should go to the internet */
          if (InterlockedIncrement(&ni) <= 40) fprintf(stderr, "[net] sendto fd %d %s: %d bytes to an internet address while offline\n", (int)A(0), sa_text((struct sockaddr *)&ss, t1, sizeof t1), (int)n); }
      if (lanish && InterlockedIncrement(&ns) <= 400) fprintf(stderr, "[net] sendto fd %d %s: %d bytes%s (first %02x%02x%02x%02x%02x%02x%02x%02x)\n", (int)A(0), sa_text((struct sockaddr *)&ss, t0, sizeof t0), (int)n,
          r < 0 ? " FAILED" : "", ((uint8_t *)P(1))[0], n > 1 ? ((uint8_t *)P(1))[1] : 0, n > 2 ? ((uint8_t *)P(1))[2] : 0, n > 3 ? ((uint8_t *)P(1))[3] : 0, n > 4 ? ((uint8_t *)P(1))[4] : 0, n > 5 ? ((uint8_t *)P(1))[5] : 0, n > 6 ? ((uint8_t *)P(1))[6] : 0, n > 7 ? ((uint8_t *)P(1))[7] : 0); }
    if (r < 0) NET_FAIL();
    RET(r);
}
void imp_recvfrom(Ctx *c) {
    GET_SOCK(A(0), h);
    if (!A(4)) {   /* no source address wanted: same as recv() (bionic's recv is recvfrom(..., NULL, NULL)) */
        rt_wait_begin(c, "recv"); int64_t r0 = net_recv((uint64_t)h, P(1), (size_t)A(2), msg_flags((int)A(3))); rt_wait_end();
        RET(r0); return; }
    struct sockaddr_storage ss; socklen_t l = sizeof ss; size_t n = (size_t)A(2);
    rt_wait_begin(c, "recvfrom");
#ifdef _WIN32
    int r = recvfrom(h, P(1), n > 0x7fffffff ? 0x7fffffff : (int)n, msg_flags((int)A(3)), (struct sockaddr *)&ss, &l);
#else
    ssize_t r = recvfrom(h, P(1), n, msg_flags((int)A(3)), (struct sockaddr *)&ss, &l);
#endif
    rt_wait_end();
    if (r < 0) NET_FAIL();
    if (ss.ss_family == AF_INET) {   /* online: a player's packet arrives from a loopback proxy; show the game its 10.77 address */
        uint32_t ip = ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr); uint16_t pt = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        if (wzmnet_map_src(&ip, &pt)) { ((struct sockaddr_in *)&ss)->sin_addr.s_addr = htonl(ip); ((struct sockaddr_in *)&ss)->sin_port = htons(pt); }
    }
    if ((ss.ss_family == AF_INET && ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr) >> 24 != 127) || ss.ss_family == AF_INET6) {   /* LAN play diagnostics */
        static volatile long nr = 0; char t0[80];
        if (InterlockedIncrement(&nr) <= 400) fprintf(stderr, "[net] recvfrom fd %d %s: %d bytes (first %02x%02x%02x%02x%02x%02x%02x%02x)\n", (int)A(0), sa_text((struct sockaddr *)&ss, t0, sizeof t0), (int)r,
            ((uint8_t *)P(1))[0], r > 1 ? ((uint8_t *)P(1))[1] : 0, r > 2 ? ((uint8_t *)P(1))[2] : 0, r > 3 ? ((uint8_t *)P(1))[3] : 0, r > 4 ? ((uint8_t *)P(1))[4] : 0, r > 5 ? ((uint8_t *)P(1))[5] : 0, r > 6 ? ((uint8_t *)P(1))[6] : 0, r > 7 ? ((uint8_t *)P(1))[7] : 0);
    }
    if (rt_net_online && ss.ss_family == AF_INET) net_peer_add(ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr));
    if (A(4)) sa_out((struct sockaddr *)&ss, A(4), A(5));
    RET(r);
}
/* sendmsg: bionic arm64 struct msghdr { void *name; u32 namelen; struct iovec *iov; size_t iovlen; void *control; size_t controllen; int flags }
 * The pieces are gathered and sent in one call; ancillary data is not supported. */
void imp_sendmsg(Ctx *c) {
    GET_SOCK(A(0), h);
    uint64_t m = A(1), iov = ld64(m + 16), niov = ld64(m + 24), total = 0;
    if (ld64(m + 40)) fprintf(stderr, "[net] sendmsg: ancillary data ignored\n");
    for (uint64_t i = 0; i < niov; i++) total += ld64(iov + 16 * i + 8);
    uint8_t *b = malloc(total ? total : 1); uint64_t o = 0;
    for (uint64_t i = 0; i < niov; i++) { uint64_t len = ld64(iov + 16 * i + 8); memcpy(b + o, HP(ld64(iov + 16 * i)), len); o += len; }
    Ctx t = *c; t.x[0] = A(0); t.x[1] = (uint64_t)(uintptr_t)b; t.x[2] = total; t.x[3] = A(2); t.x[4] = ld64(m); t.x[5] = ld32(m + 8);
    imp_sendto(&t);
    free(b);
    c->x[0] = t.x[0];
}
/* socket options: Linux numbers -> host. kind 0 int, 1 timeval, 2 linger, 3 error code (get only), -1 unknown */
static int opt_map(int lvl, int name, int *hl, int *hn) {
#ifdef _WIN32
    if (lvl == 1) {                       /* SOL_SOCKET */
        *hl = SOL_SOCKET;
        switch (name) {
        case 2: *hn = SO_REUSEADDR; return 0;  case 3: *hn = SO_TYPE; return 0;     case 4: *hn = SO_ERROR; return 3;
        case 6: *hn = SO_BROADCAST; return 0;  case 7: *hn = SO_SNDBUF; return 0;   case 8: *hn = SO_RCVBUF; return 0;
        case 9: *hn = SO_KEEPALIVE; return 0;  case 13: *hn = SO_LINGER; return 2;  case 20: *hn = SO_RCVTIMEO; return 1;
        case 21: *hn = SO_SNDTIMEO; return 1;
        }
        return -1;
    }
    if (lvl == 6) {                       /* IPPROTO_TCP */
        *hl = IPPROTO_TCP;
        switch (name) { case 1: *hn = TCP_NODELAY; return 0; case 4: *hn = 3; return 0; case 5: *hn = 17; return 0; case 6: *hn = 16; return 0; }
        return -1;                        /* 4/5/6: TCP_KEEPIDLE/INTVL/CNT = Windows 3/17/16 */
    }
    if (lvl == 0) { *hl = IPPROTO_IP; if (name == 1) { *hn = 3; return 0; } if (name == 2) { *hn = 4; return 0; } return -1; }   /* IP_TOS, IP_TTL */
    if (lvl == 41) { *hl = IPPROTO_IPV6; if (name == 26) { *hn = 27; return 0; } return -1; }                                       /* IPV6_V6ONLY */
    return -1;
#else
    *hl = lvl; *hn = name;                /* a Linux host uses the same numbers */
    return (lvl == 1 && (name == 20 || name == 21)) ? 1 : (lvl == 1 && name == 13) ? 2 : (lvl == 1 && name == 4) ? 3 : 0;
#endif
}
void imp_setsockopt(Ctx *c) {
    GET_SOCK(A(0), h);
    int hl, hn, kind = opt_map((int)A(1), (int)A(2), &hl, &hn);
    if (kind < 0) {
        static int said; if (said++ < 8) fprintf(stderr, "[net] setsockopt level %d option %d not mapped: accepted without effect\n", (int)A(1), (int)A(2));
        RET(0); return;
    }
    int r;
#ifdef _WIN32
    if (kind == 1) { DWORD ms = (DWORD)(ld64(A(3)) * 1000 + ld64(A(3) + 8) / 1000); r = setsockopt(h, hl, hn, (const char *)&ms, sizeof ms); }
    else if (kind == 2) { struct linger lg; lg.l_onoff = (u_short)ld32(A(3)); lg.l_linger = (u_short)ld32(A(3) + 4); r = setsockopt(h, hl, hn, (const char *)&lg, sizeof lg); }
    else { int v = (int)ld32(A(3)); r = setsockopt(h, hl, hn, (const char *)&v, sizeof v); }
#else
    r = setsockopt(h, hl, hn, P(3), (socklen_t)A(4));
#endif
    if (r) NET_FAIL();
    RET(0);
}
void imp_getsockopt(Ctx *c) {
    GET_SOCK(A(0), h);
    uint64_t out = A(3), lenp = A(4);
    int hl, hn, kind = opt_map((int)A(1), (int)A(2), &hl, &hn);
    if (kind < 0) { if (lenp && ld32(lenp) >= 4) { st32(out, 0); st32(lenp, 4); } RET(0); return; }
#ifdef _WIN32
    if (kind == 1) {
        DWORD ms = 0; int l = sizeof ms; if (getsockopt(h, hl, hn, (char *)&ms, &l)) NET_FAIL();
        st64(out, ms / 1000); st64(out + 8, (uint64_t)(ms % 1000) * 1000); st32(lenp, 16); RET(0); return;
    }
    if (kind == 2) {
        struct linger lg; int l = sizeof lg; if (getsockopt(h, hl, hn, (char *)&lg, &l)) NET_FAIL();
        st32(out, lg.l_onoff); st32(out + 4, lg.l_linger); st32(lenp, 8); RET(0); return;
    }
    int v = 0, l = sizeof v; if (getsockopt(h, hl, hn, (char *)&v, &l)) NET_FAIL();
    if (kind == 3) { v = lx_net(v); if (v) { fprintf(stderr, "[net] connection attempt failed: errno %d\n", v); nst_count((uint64_t)h, NULL, -1, 0, v); } }
    st32(out, (uint32_t)v); st32(lenp, 4); RET(0);
#else
    socklen_t l = lenp ? ld32(lenp) : 0;
    if (getsockopt(h, hl, hn, P(3), &l)) NET_FAIL();
    if (lenp) st32(lenp, l);
    RET(0);
#endif
}
void imp_getsockname(Ctx *c) {
    GET_SOCK(A(0), h);
    struct sockaddr_storage ss; socklen_t l = sizeof ss;
    if (getsockname(h, (struct sockaddr *)&ss, &l)) NET_FAIL();
    sa_out((struct sockaddr *)&ss, A(1), A(2)); RET(0);
}
void imp_getpeername(Ctx *c) {
    GET_SOCK(A(0), h);
    struct sockaddr_storage ss; socklen_t l = sizeof ss;
    if (getpeername(h, (struct sockaddr *)&ss, &l)) NET_FAIL();
    sa_out((struct sockaddr *)&ss, A(1), A(2)); RET(0);
}
/* socketpair (curl's wake-up channel): Linux host: real AF_UNIX pair. Windows: two TCP sockets joined over the loopback
 * interface; the accepted end is checked to be the one we connected. Returns guest descriptors in sv[0], sv[1]. */
void imp_socketpair(Ctx *c) {
    int type = (int)A(1); uint64_t sv = A(3);
    int nb = type & 04000, ce = type & 02000000; type &= 0xf;
    if (type != 1) { fprintf(stderr, "[net] socketpair type %d not supported\n", type); errno = 95; c->x[0] = ~0ull; return; }
    net_init();
    hsock_t a = HS_BAD, b = HS_BAD;
#ifdef _WIN32
    hsock_t lst = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in la; memset(&la, 0, sizeof la); la.sin_family = AF_INET; la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int ll = sizeof la;
    if (lst == HS_BAD || bind(lst, (struct sockaddr *)&la, sizeof la) || listen(lst, 1) || getsockname(lst, (struct sockaddr *)&la, &ll)) goto fail;
    a = socket(AF_INET, SOCK_STREAM, 0);
    if (a == HS_BAD || connect(a, (struct sockaddr *)&la, sizeof la)) goto fail;
    struct sockaddr_in pa, ca; int pl = sizeof pa, cl = sizeof ca;
    b = accept(lst, (struct sockaddr *)&pa, &pl);
    if (b == HS_BAD || getsockname(a, (struct sockaddr *)&ca, &cl) || pa.sin_port != ca.sin_port || pa.sin_addr.s_addr != ca.sin_addr.s_addr) goto fail;
    closesocket(lst);
    { int one = 1; setsockopt(a, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one); setsockopt(b, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one); }
#else
    int pr[2]; if (socketpair(AF_UNIX, SOCK_STREAM, 0, pr)) { errno = lx_net(errno); c->x[0] = ~0ull; return; }
    a = pr[0]; b = pr[1];
#endif
    if (nb) { hs_set_nonblock(a, 1); hs_set_nonblock(b, 1); }
    int fa = net_add(a, nb, ce), fb = fa >= 0 ? net_add(b, nb, ce) : -1;
    if (fa < 0 || fb < 0) { if (fa >= 0) do_close(fa); else hs_close(a); hs_close(b); c->x[0] = ~0ull; return; }
    st32(sv, (uint32_t)fa); st32(sv + 4, (uint32_t)fb); RET(0); return;
#ifdef _WIN32
fail:
    { int e = hs_err(); if (lst != HS_BAD) closesocket(lst); if (a != HS_BAD) closesocket(a); if (b != HS_BAD) closesocket(b);
      fprintf(stderr, "[net] socketpair over loopback failed (error %d)\n", e); errno = lx_net(e) ? lx_net(e) : 24; c->x[0] = ~0ull; }
#endif
}
/* select over guest fd_sets (bionic: 1024 bits in 16 x u64), implemented with do_poll */
void imp_select(Ctx *c) {
    int nfds = (int)A(0); uint64_t rs = A(1), ws = A(2), es = A(3), tv = A(4);
    if (nfds > 1024) nfds = 1024;
    int ms = tv ? (int)(ld64(tv) * 1000 + (ld64(tv + 8) + 999) / 1000) : -1;
    uint8_t *pf = malloc(8 * (size_t)(nfds ? nfds : 1)); int n = 0;
#define BIT(set, fd) ((set) && ((ld64((set) + 8 * ((fd) / 64)) >> ((fd) % 64)) & 1))
    for (int fd = 0; fd < nfds; fd++) {
        uint16_t ev = (BIT(rs, fd) ? 1 : 0) | (BIT(ws, fd) ? 4 : 0) | (BIT(es, fd) ? 2 : 0);
        if (!ev) continue;
        uint64_t e = (uint64_t)(uintptr_t)(pf + 8 * n++);
        st32(e, (uint32_t)fd); st16(e + 4, ev); st16(e + 6, 0);
    }
    rt_wait_begin(c, "select");
    int64_t r = n ? do_poll((uint64_t)(uintptr_t)pf, (uint64_t)n, ms) : 0;
    if (!n && ms > 0) {
#ifdef _WIN32
        Sleep((DWORD)ms);
#else
        struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&ts, NULL);
#endif
    }
    rt_wait_end();
    if (r < 0) { free(pf); c->x[0] = ~0ull; return; }
    if (rs) memset(HP(rs), 0, 128); if (ws) memset(HP(ws), 0, 128); if (es) memset(HP(es), 0, 128);
    int count = 0;
    for (int k = 0; k < n; k++) {
        uint64_t e = (uint64_t)(uintptr_t)(pf + 8 * k); int fd = (int)ld32(e); uint16_t ev = ld16(e + 4), rev = ld16(e + 6);
#define SETBIT(set) do { st64((set) + 8 * (uint64_t)(fd / 64), ld64((set) + 8 * (uint64_t)(fd / 64)) | (1ull << (fd % 64))); count++; } while (0)
        if (rs && (ev & 1) && (rev & (1 | 8 | 0x10))) SETBIT(rs);
        if (ws && (ev & 4) && (rev & (4 | 8))) SETBIT(ws);
        if (es && (ev & 2) && (rev & 2)) SETBIT(es);
#undef SETBIT
    }
#undef BIT
    free(pf);
    RET(count);
}
/* ---------------- name resolution ----------------
 * bionic struct addrinfo (48 bytes): ai_flags 0, ai_family 4, ai_socktype 8, ai_protocol 12, ai_addrlen 16 (u32),
 * ai_canonname 24, ai_addr 32, ai_next 40 (BSD field order). Flags use the BSD values. */
static int ai_flags_host(int g) {
    int h = 0;
    if (g & 1) h |= AI_PASSIVE;
    if (g & 2) h |= AI_CANONNAME;
    if (g & 4) h |= AI_NUMERICHOST;
    if (g & 8) h |= AI_NUMERICSERV;
    if (g & 0x100) h |= AI_ALL;
    if (g & 0x400) h |= AI_ADDRCONFIG;
    if (g & 0x800) h |= AI_V4MAPPED;
    return h;
}
static int eai_bionic(int e) {    /* host EAI_* -> bionic numbers */
    if (e == 0) return 0;
    if (e == EAI_AGAIN) return 2;
    if (e == EAI_BADFLAGS) return 3;
    if (e == EAI_FAIL) return 4;
    if (e == EAI_FAMILY) return 5;
    if (e == EAI_MEMORY) return 6;
    if (e == EAI_NONAME) return 8;
    if (e == EAI_SERVICE) return 9;
    if (e == EAI_SOCKTYPE) return 10;
    return 4;
}
void imp_getaddrinfo(Ctx *c) {
    const char *node = A(0) ? (const char *)P(0) : NULL, *serv = A(1) ? (const char *)P(1) : NULL;
    uint64_t out = A(3);
    if (out) st64(out, 0);
    if (!net_init()) { net_note_once("name lookup"); RET(2); return; }    /* EAI_AGAIN */
    /* A local preservation run should not reach the mod's own telemetry/phone-home host. Block it (and any extra
     * hosts in WZM_NET_BLOCK, comma-separated substrings) at name resolution: the lookup fails cleanly. Set
     * WZM_NET_BLOCK=- to disable the default block. */
    if (node) {
        const char *bl = getenv("WZM_NET_BLOCK");
        int block = 0;
        /* Networking is faithful by default (the protector's own telemetry/check-in to codefusion must work for the
         * game to proceed). WZM_NET_BLOCK=<substr,substr,...> blocks the named hosts for a fully offline run. */
        if (bl && strcmp(bl, "-")) { char buf[512]; snprintf(buf, sizeof buf, "%s", bl);
            for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) if (*t && strstr(node, t)) { block = 1; break; } }
        if (block) { fprintf(stderr, "[net] lookup %s -> blocked (WZM_NET_BLOCK)\n", node); RET(8); return; }  /* EAI_NONAME */
    }
    if (net_offline && node) {
        int loopname = !strcmp(node, "localhost") || !strncmp(node, "127.", 4) || !strcmp(node, "::1");
        if (!loopname) {   /* a numeric home-network address (LAN play) resolves as usual */
            struct sockaddr_in t4; memset(&t4, 0, sizeof t4); t4.sin_family = AF_INET;
            if (inet_pton(AF_INET, node, &t4.sin_addr) == 1 && net_is_lan((struct sockaddr *)&t4)) loopname = 1;
        }
        if (strstr(node, CDN_HOST) || strstr(node, "cdni.callofduty.com")) { static int nl = 0; if (nl < 3) { nl++; fprintf(stderr, "[net] offline: %s -> 127.0.0.1 (CDN cache)\n", node); } node = "127.0.0.1"; }
        else if (!loopname) { static int nl = 0; if (nl < 40) { nl++; fprintf(stderr, "[net] offline: lookup %s -> no network\n", node); } RET(2); return; }   /* EAI_AGAIN */
    }
    struct addrinfo hints, *hp = NULL, *res = NULL;
    memset(&hints, 0, sizeof hints);
    if (A(2)) {
        uint64_t g = A(2); int fam = (int)ld32(g + 4);
        hints.ai_flags = ai_flags_host((int)ld32(g)); hints.ai_family = fam == 2 ? AF_INET : fam == 10 ? AF_INET6 : AF_UNSPEC;
        hints.ai_socktype = (int)ld32(g + 8); hints.ai_protocol = (int)ld32(g + 12); hp = &hints;
    }
    int r = getaddrinfo(node, serv, hp, &res);
    if (r) {
        fprintf(stderr, "[net] lookup %s -> failed (%d)\n", node ? node : "(null)", eai_bionic(r));
        RET(eai_bionic(r)); return;
    }
    uint8_t *head = NULL, *prev = NULL; int count = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6) continue;
        uint8_t *g = calloc(1, 48 + 32);
        uint64_t ga = (uint64_t)(uintptr_t)g;
        st32(ga, (uint32_t)ai->ai_flags); st32(ga + 4, ai->ai_family == AF_INET ? 2 : 10);
        st32(ga + 8, (uint32_t)ai->ai_socktype); st32(ga + 12, (uint32_t)ai->ai_protocol);
        uint32_t cap = 32; uint64_t capp = (uint64_t)(uintptr_t)&cap;
        sa_out(ai->ai_addr, ga + 48, capp);
        st32(ga + 16, cap);
        if (ai->ai_canonname) st64(ga + 24, (uint64_t)(uintptr_t)strdup(ai->ai_canonname));
        st64(ga + 32, ga + 48);
        if (prev) st64((uint64_t)(uintptr_t)prev + 40, ga); else head = g;
        prev = g; count++;
    }
    freeaddrinfo(res);
    fprintf(stderr, "[net] lookup %s -> %d address(es)\n", node ? node : "(null)", count);
    if (!head) { RET(8); return; }
    st64(out, (uint64_t)(uintptr_t)head);
    RET(0);
}
void imp_freeaddrinfo(Ctx *c) {
    uint64_t g = A(0);
    while (g) { uint64_t nx = ld64(g + 40); void *cn = (void *)(uintptr_t)ld64(g + 24); free(cn); free((void *)(uintptr_t)g); g = nx; }
}
void imp_gai_strerror(Ctx *c) {
    static const char *m[] = { "Success", "Address family for hostname not supported", "Temporary failure in name resolution",
        "Invalid value for ai_flags", "Non-recoverable failure in name resolution", "ai_family not supported", "Memory allocation failure",
        "No address associated with hostname", "hostname nor servname provided, or not known", "servname not supported for ai_socktype",
        "ai_socktype not supported", "System error" };
    int e = (int)A(0); c->x[0] = (uint64_t)(uintptr_t)(e >= 0 && e < 12 ? m[e] : "Unknown error");
}
void imp_getnameinfo(Ctx *c) {   /* bionic NI_* use BSD values: NOFQDN 1, NUMERICHOST 2, NAMEREQD 4, NUMERICSERV 8, DGRAM 16 */
    struct sockaddr_storage ss; int l = sa_in(A(0), (uint32_t)A(1), &ss);
    if (l <= 0) { RET(5); return; }
    int g = (int)A(6), f = 0;
    if (g & 1) f |= NI_NOFQDN; if (g & 2) f |= NI_NUMERICHOST; if (g & 4) f |= NI_NAMEREQD; if (g & 8) f |= NI_NUMERICSERV; if (g & 16) f |= NI_DGRAM;
    net_init();
    int r = getnameinfo((struct sockaddr *)&ss, l, A(2) ? (char *)P(2) : NULL, (socklen_t)A(3), A(4) ? (char *)P(4) : NULL, (socklen_t)A(5), f);
    RET(eai_bionic(r));
}
void imp_inet_pton(Ctx *c) {
    int af = (int)A(0);
    if (af != 2 && af != 10) { errno = 97; c->x[0] = ~0ull; return; }
    net_init();
    RET(inet_pton(af == 2 ? AF_INET : AF_INET6, (const char *)P(1), P(2)) == 1 ? 1 : 0);
}
void imp_inet_ntop(Ctx *c) {
    int af = (int)A(0);
    if (af != 2 && af != 10) { errno = 97; c->x[0] = 0; return; }
    net_init();
    const char *r = inet_ntop(af == 2 ? AF_INET : AF_INET6, P(1), (char *)P(2), (socklen_t)A(3));
    if (!r) errno = 28;    /* ENOSPC */
    c->x[0] = r ? A(2) : 0;
}

/* getifaddrs: the network interfaces (bionic struct ifaddrs, 56 bytes: next, name, flags, addr, netmask, broadaddr, data;
 * Linux sockaddr_in). Demonware's bdNet takes the machine's own addresses from here and puts them in the host record a
 * LAN game advertises; with an empty list (the old stub) the record held garbage and other PCs could not connect.
 * Listed: loopback, then every IPv4 address of adapters that are up (Windows GetAdaptersAddresses), home-network ones
 * first. WZM_IFADDRS=0 gives the old empty list. */
#ifdef _WIN32
#include <iphlpapi.h>
#endif
typedef struct { uint64_t next, name; uint32_t flags, pad; uint64_t addr, mask, bcast, data; uint8_t sa[3][16]; char nm[24]; } lx_ifa;
static lx_ifa *ifa_new(lx_ifa *prev, const char *name, uint32_t ip, uint32_t mask, uint32_t flags) {   /* ip/mask host order */
    lx_ifa *f = calloc(1, sizeof *f); if (!f) return prev;
    snprintf(f->nm, sizeof f->nm, "%s", name); f->name = (uint64_t)(uintptr_t)f->nm; f->flags = flags;
    uint32_t v[3] = { ip, mask, (ip & mask) | ~mask };
    for (int k = 0; k < 3; k++) { f->sa[k][0] = 2; f->sa[k][1] = 0; uint32_t n = htonl(v[k]); memcpy(f->sa[k] + 4, &n, 4); }
    f->addr = (uint64_t)(uintptr_t)f->sa[0]; f->mask = (uint64_t)(uintptr_t)f->sa[1]; f->bcast = (flags & 2) ? (uint64_t)(uintptr_t)f->sa[2] : 0;
    if (prev) prev->next = (uint64_t)(uintptr_t)f;
    return f;
}
void imp_getifaddrs(Ctx *c) {
    const char *e = getenv("WZM_IFADDRS"); if (e && !strcmp(e, "0")) { st64(A(0), 0); RET(0); return; }
    lx_ifa *head = ifa_new(NULL, "lo", 0x7f000001u, 0xff000000u, 0x1 | 0x8 | 0x40), *tail = head;
    if (wzmnet_on()) {   /* online (virtual LAN): the game sees only its 10.77 address, so that is what it advertises */
        uint32_t v = wzmnet_vip(); ifa_new(tail, "wzm0", v, 0xffff0000u, 0x1 | 0x2 | 0x40 | 0x1000);
        static int said = 0; if (said++ < 4) fprintf(stderr, "[p2p] getifaddrs: wzm0 %u.%u.%u.%u/16 only\n", v >> 24, v >> 16 & 255, v >> 8 & 255, v & 255);
        st64(A(0), (uint64_t)(uintptr_t)head); RET(0); return;
    }
#ifdef _WIN32
    ULONG sz = 32768; IP_ADAPTER_ADDRESSES *aa = malloc(sz);
    if (aa && GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS, NULL, aa, &sz) == ERROR_BUFFER_OVERFLOW) { free(aa); aa = malloc(sz); }
    if (aa && GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS, NULL, aa, &sz) == NO_ERROR) {
        for (int pass = 0; pass < 2; pass++)   /* pass 0: adapters with a gateway (the real network), pass 1: the rest */
        for (IP_ADAPTER_ADDRESSES *a = aa; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if ((a->FirstGatewayAddress != NULL) != (pass == 0)) continue;
            int idx = 0;
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
                uint32_t ip = ntohl(((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr);
                uint32_t mask = u->OnLinkPrefixLength ? (0xffffffffu << (32 - u->OnLinkPrefixLength)) : 0xffffff00u;
                char nm[24]; snprintf(nm, sizeof nm, "eth%d", idx++ + (pass ? 10 : 0) + (int)(a->IfIndex % 100) * 0);
                tail = ifa_new(tail, nm, ip, mask, 0x1 | 0x2 | 0x40 | 0x1000);
                static int said = 0; if (said++ < 8) fprintf(stderr, "[net] interface %u.%u.%u.%u/%u (%s)\n", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, (unsigned)u->OnLinkPrefixLength, pass ? "no gateway" : "network");
            }
        }
    }
    free(aa);
#endif
    st64(A(0), (uint64_t)(uintptr_t)head); RET(0);
}
void imp_freeifaddrs(Ctx *c) {
    lx_ifa *f = (lx_ifa *)(uintptr_t)A(0);
    while (f) { lx_ifa *n = (lx_ifa *)(uintptr_t)f->next; free(f); f = n; }
}
