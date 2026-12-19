/* shims_libm_str.c - libm (FP args in v0/v1, result in v0), more string/ctype/stdlib, time, memory. */
#include "rt.h"
#include "rt_dev.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <stdio.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <pthread.h>
#else
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])
#define RET(v) (c->x[0] = (uint64_t)(int64_t)(v))
#define D0 (c->v[0].fd[0])
#define D1 (c->v[1].fd[0])
#define F0 (c->v[0].f[0])
#define F1 (c->v[1].f[0])

/* ---------------- libm ---------------- */
#define M1(n) void imp_##n(Ctx *c) { c->v[0] = vD(n(D0)); }
#define M2(n) void imp_##n(Ctx *c) { c->v[0] = vD(n(D0, D1)); }
#define M1F(n) void imp_##n(Ctx *c) { c->v[0] = vS(n(F0)); }
#define M2F(n) void imp_##n(Ctx *c) { c->v[0] = vS(n(F0, F1)); }
M1(sin) M1(cos) M1(tan) M1(asin) M1(acos) M1(atan) M1(sinh) M1(cosh) M1(tanh) M1(exp) M1(exp2) M1(log) M1(log2) M1(log10)
M2(atan2) M2(pow) M2(fmod)
M1F(acosf) M1F(sinf) M1F(cosf) M1F(tanf) M1F(asinf) M1F(atanf) M1F(sinhf) M1F(coshf) M1F(tanhf) M1F(expf) M1F(exp2f) M1F(logf) M1F(log2f) M1F(log10f) M1F(cbrtf)
M2F(atan2f) M2F(powf) M2F(fmodf)
void imp_ldexp(Ctx *c) { c->v[0] = vD(ldexp(D0, (int)(int32_t)A(0))); }
void imp_ldexpf(Ctx *c) { c->v[0] = vS(ldexpf(F0, (int)(int32_t)A(0))); }
void imp_frexp(Ctx *c) { int e; double r = frexp(D0, &e); st32(A(0), (uint32_t)e); c->v[0] = vD(r); }
void imp_modf(Ctx *c) { double ip; double r = modf(D0, &ip); st64(A(0), d2u(ip)); c->v[0] = vD(r); }
void imp_modff(Ctx *c) { float ip; float r = modff(F0, &ip); st32(A(0), f2u(ip)); c->v[0] = vS(r); }
void imp_sincos(Ctx *c) { double x = D0; st64(A(0), d2u(sin(x))); st64(A(1), d2u(cos(x))); }
void imp_sincosf(Ctx *c) { float x = F0; st32(A(0), f2u(sinf(x))); st32(A(1), f2u(cosf(x))); }

/* ---------------- strings ---------------- */
#define S2I(n, T) void imp_##n(Ctx *c) { RET((T)n(P(0), P(1))); }
void imp_strstr(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strstr(P(0), P(1)); }
void imp_strrchr(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strrchr(P(0), (int)A(1)); }
void imp_strpbrk(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strpbrk(P(0), P(1)); }
void imp_memchr(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)memchr(P(0), (int)A(1), (size_t)A(2)); }
void imp_memrchr(Ctx *c) { const uint8_t *p = P(0); size_t n = (size_t)A(2); uint8_t ch = (uint8_t)A(1); c->x[0] = 0; while (n--) if (p[n] == ch) { c->x[0] = (uint64_t)(uintptr_t)(p + n); break; } }
void imp_strcat(Ctx *c) { strcat(P(0), P(1)); }
void imp_strncat(Ctx *c) { strncat(P(0), P(1), (size_t)A(2)); }
void imp_strncpy(Ctx *c) { strncpy(P(0), P(1), (size_t)A(2)); }
void imp_strnlen(Ctx *c) { const char *s = P(0); size_t n = 0, m = (size_t)A(1); while (n < m && s[n]) n++; RET(n); }
void imp_strspn(Ctx *c) { RET(strspn(P(0), P(1))); }
void imp_strcspn(Ctx *c) { RET(strcspn(P(0), P(1))); }
void imp_strcasecmp(Ctx *c) { RET(strcasecmp(P(0), P(1))); }
void imp_strncasecmp(Ctx *c) { RET(strncasecmp(P(0), P(1), (size_t)A(2))); }
void imp_strdup(Ctx *c) { const char *s = P(0); size_t n = strlen(s) + 1; char *d = rt_galloc(n, 16); memcpy(d, s, n); c->x[0] = (uint64_t)(uintptr_t)d; }
void imp_strlcpy(Ctx *c) { char *d = P(0); const char *s = P(1); size_t n = (size_t)A(2), l = strlen(s); if (n) { size_t k = l < n - 1 ? l : n - 1; memcpy(d, s, k); d[k] = 0; } RET(l); }
void imp_strtok_r(Ctx *c) {
    char *s = P(0), **save = P(2); const char *delim = P(1);
    if (!s) s = *save;
    s += strspn(s, delim); if (!*s) { *save = s; c->x[0] = 0; return; }
    char *e = s + strcspn(s, delim); if (*e) { *e = 0; *save = e + 1; } else *save = e;
    c->x[0] = (uint64_t)(uintptr_t)s;
}
static char *strtok_state;
void imp_strtok(Ctx *c) { uint64_t save = (uint64_t)(uintptr_t)&strtok_state; c->x[2] = save; imp_strtok_r(c); }
void imp_strsep(Ctx *c) {
    char **sp = P(0), *s = *sp; const char *delim = P(1);
    if (!s) { c->x[0] = 0; return; }
    char *e = s + strcspn(s, delim); if (*e) { *e = 0; *sp = e + 1; } else *sp = NULL;
    c->x[0] = (uint64_t)(uintptr_t)s;
}
void imp_strtol(Ctx *c) { char *e; long long v = strtoll(P(0), &e, (int)A(2)); if (A(1)) st64(A(1), (uint64_t)(uintptr_t)e); RET(v); }
void imp_strtoll(Ctx *c) { imp_strtol(c); }
void imp_strtoul(Ctx *c) { char *e; unsigned long long v = strtoull(P(0), &e, (int)A(2)); if (A(1)) st64(A(1), (uint64_t)(uintptr_t)e); c->x[0] = v; }
void imp_strtoull(Ctx *c) { imp_strtoul(c); }
void imp_strtoll_l(Ctx *c) { imp_strtol(c); }
void imp_strtoull_l(Ctx *c) { imp_strtoul(c); }
void imp_strtod(Ctx *c) { char *e; double v = strtod(P(0), &e); if (A(1)) st64(A(1), (uint64_t)(uintptr_t)e); c->v[0] = vD(v); }
void imp_strtof(Ctx *c) { char *e; float v = strtof(P(0), &e); if (A(1)) st64(A(1), (uint64_t)(uintptr_t)e); c->v[0] = vS(v); }
void imp_atoi(Ctx *c) { RET((int32_t)atoi(P(0))); }
void imp_atol(Ctx *c) { RET(atoll(P(0))); }
void imp_atoll(Ctx *c) { RET(atoll(P(0))); }
void imp_atof(Ctx *c) { c->v[0] = vD(atof(P(0))); }
void imp_strerror(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strerror((int)A(0)); }
void imp_isdigit_l(Ctx *c) { RET(isdigit((int)A(0)) != 0); }
void imp_islower_l(Ctx *c) { RET(islower((int)A(0)) != 0); }
void imp_isupper_l(Ctx *c) { RET(isupper((int)A(0)) != 0); }
void imp_isxdigit_l(Ctx *c) { RET(isxdigit((int)A(0)) != 0); }
void imp_iswlower_l(Ctx *c) { uint32_t w = (uint32_t)A(0); RET(w < 128 && islower((int)w)); }
void imp___ctype_get_mb_cur_max(Ctx *c) { RET(1); }
/* Android wchar_t is 32-bit */
void imp_wcslen(Ctx *c) { const uint32_t *s = P(0); size_t n = 0; while (s[n]) n++; RET(n); }
void imp_wmemcpy(Ctx *c) { memcpy(P(0), P(1), (size_t)A(2) * 4); }
void imp_wmemmove(Ctx *c) { memmove(P(0), P(1), (size_t)A(2) * 4); }
void imp_wmemset(Ctx *c) { uint32_t *d = P(0); for (size_t i = 0; i < (size_t)A(2); i++) d[i] = (uint32_t)A(1); }
/* qsort / bsearch with guest comparators */
static __thread Ctx *qs_ctx; static __thread uint64_t qs_fn;
static int qs_cmp(const void *a, const void *b) {
    Ctx *c = qs_ctx; uint64_t x0 = c->x[0], x1 = c->x[1];
    c->x[0] = (uint64_t)(uintptr_t)a; c->x[1] = (uint64_t)(uintptr_t)b; rt_call(c, qs_fn);
    int r = (int)(int32_t)c->x[0]; c->x[0] = x0; c->x[1] = x1; return r;
}
void imp_qsort(Ctx *c) { Ctx *pc = qs_ctx; uint64_t pf = qs_fn; qs_ctx = c; qs_fn = A(3); qsort(P(0), (size_t)A(1), (size_t)A(2), qs_cmp); qs_ctx = pc; qs_fn = pf; }
void imp_bsearch(Ctx *c) { Ctx *pc = qs_ctx; uint64_t pf = qs_fn; qs_ctx = c; qs_fn = A(4);
    void *r = bsearch(P(0), P(1), (size_t)A(2), (size_t)A(3), qs_cmp); qs_ctx = pc; qs_fn = pf; c->x[0] = (uint64_t)(uintptr_t)r; }
void imp_rand(Ctx *c) { RET(rand() & 0x7fffffff); }
void imp_srand(Ctx *c) { srand((unsigned)A(0)); }
void imp_random(Ctx *c) { RET(rand() & 0x7fffffff); }
void imp_arc4random(Ctx *c) { RET((uint32_t)(((uint32_t)rand() << 16) ^ (uint32_t)rand())); }
void imp_lldiv(Ctx *c) { lldiv_t r = lldiv((long long)A(0), (long long)A(1)); c->x[0] = (uint64_t)r.quot; c->x[1] = (uint64_t)r.rem; }

/* ---------------- memory ---------------- */
void imp_memalign(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)rt_galloc((size_t)A(1), (size_t)A(0)); }
void imp_aligned_alloc(Ctx *c) { imp_memalign(c); }
void imp_posix_memalign(Ctx *c) { uint64_t out = A(0); c->x[0] = A(1); c->x[1] = A(2); imp_memalign(c); st64(out, c->x[0]); RET(c->x[0] ? 0 : ENOMEM); }
/* Linux arm64 mmap flags: PROT_READ 1 WRITE 2 EXEC 4; MAP_SHARED 1 PRIVATE 2 FIXED 0x10 ANONYMOUS 0x20 */
/* mmap / munmap / mprotect live in shims_io.c (they need guest file descriptors) */
void imp_madvise(Ctx *c) { RET(0); }
void imp_mlock(Ctx *c) { RET(0); }
void imp_getpagesize(Ctx *c) { RET(4096); }
/* sysconf: bionic arm64 numbering */
void imp_sysconf(Ctx *c) {
    switch ((int)A(0)) {
    case 0x27: RET(4096); break;         /* _SC_PAGESIZE (39) */
    case 0x28: RET(4096); break;         /* _SC_PAGE_SIZE */
    case 0x60: case 0x61: RET(8); break; /* _SC_NPROCESSORS_CONF / ONLN (96/97) */
    /* _SC_PHYS_PAGES: 4 GB (default). WZM_PHYS_MB overrides. 8 GB was tried for the map-test "Memory Error: 12187"
     * crash and did not fix it (Meat and Verdansk still crashed); the cause is the stream memory dvar, see settings.ini. */
    case 0x62: { const char *e = getenv("WZM_PHYS_MB"); long mb = e ? atol(e) : 4096; RET((uint64_t)mb * 256); } break;
    case 0x6: RET(100); break;           /* _SC_CLK_TCK */
    default: RET(-1); break;
    }
}

/* ---------------- time (guest timespec/timeval are 2x int64) ---------------- */
void imp_clock_gettime(Ctx *c) {
    struct timespec t; clockid_t id = (int)A(0) == 1 || (int)A(0) == 4 || (int)A(0) == 7 ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    int r = clock_gettime(id, &t); st64(A(1), (uint64_t)(int64_t)t.tv_sec); st64(A(1) + 8, (uint64_t)(int64_t)t.tv_nsec); RET(r);
}
void imp_gettimeofday(Ctx *c) {
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    if (A(0)) { st64(A(0), (uint64_t)(int64_t)t.tv_sec); st64(A(0) + 8, (uint64_t)(int64_t)(t.tv_nsec / 1000)); }
    RET(0);
}
void imp_time(Ctx *c) { time_t t = time(NULL); if (A(0)) st64(A(0), (uint64_t)(int64_t)t); RET((int64_t)t); }
void imp_clock(Ctx *c) { RET((int64_t)clock() * (1000000 / CLOCKS_PER_SEC)); }
/* Sleeps. Windows Sleep() takes whole milliseconds: usleep(500) used to become Sleep(0) (a yield, so the caller spins)
 * and usleep(1500) Sleep(1) (1-2 ms). [debug] precise_sleep (default 1, live): sleeps of the requested length on a
 * high-resolution waitable timer, as on Android. Counters per length class: rt_sleep_report(). */
static volatile long long sl_n[4], sl_ns[4];   /* < 0.1 ms, < 1 ms, < 5 ms, longer */
static volatile uint64_t sl_site[32]; static volatile long long sl_site_n[32];   /* callers of sleeps < 0.1 ms */
static void sl_note(uint64_t lr, long long ns) {   /* development builds only */
    if (!WZM_DEV || ns >= 100000) return;
    for (int i = 0; i < 32; i++) { uint64_t v = sl_site[i];
        if (v == lr) { __atomic_add_fetch(&sl_site_n[i], 1, __ATOMIC_RELAXED); return; }
        if (!v) { uint64_t z = 0; if (__atomic_compare_exchange_n(&sl_site[i], &z, lr, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || z == lr) { __atomic_add_fetch(&sl_site_n[i], 1, __ATOMIC_RELAXED); return; } } }
}
void rt_sleep_report(void) {
    if (!WZM_DEV) return;
    long long n[4], t[4]; for (int i = 0; i < 4; i++) { n[i] = __atomic_exchange_n(&sl_n[i], 0, __ATOMIC_RELAXED); t[i] = __atomic_exchange_n(&sl_ns[i], 0, __ATOMIC_RELAXED); }
    fprintf(stderr, "[sleep] since last report: %lld under 0.1 ms, %lld under 1 ms (%.0f ms asked), %lld under 5 ms (%.0f ms), %lld longer (%.0f ms)\n",
            n[0], n[1], t[1] / 1e6, n[2], t[2] / 1e6, n[3], t[3] / 1e6);
    for (int i = 0; i < 32 && sl_site[i]; i++) { long long k = __atomic_exchange_n(&sl_site_n[i], 0, __ATOMIC_RELAXED);
        if (k > 1000) fprintf(stderr, "[sleep]   %lld short sleeps, the sleep wrapper called from 0x%llx\n", k, (unsigned long long)(sl_site[i] - rt_img_base)); }
}
static void host_sleep_ns(long long ns) {
    if (WZM_DEV) { int k = ns < 100000 ? 0 : ns < 1000000 ? 1 : ns < 5000000 ? 2 : 3;
    __atomic_add_fetch(&sl_n[k], 1, __ATOMIC_RELAXED); __atomic_add_fetch(&sl_ns[k], ns, __ATOMIC_RELAXED); }
#ifdef _WIN32
    static int on = 1, gen = -1; extern int rt_settings_gen(void); extern const char *rt_setting(const char *, const char *, const char *);
    int g = rt_settings_gen();
    if (g != gen) { gen = g; const char *e = getenv("WZM_PRECISE_SLEEP"); int was = on; on = e ? atoi(e) != 0 : atoi(rt_setting("debug", "precise_sleep", "1")) != 0;
                    if (was != on) { fprintf(stderr, "[sleep] precise sleeps %s\n", on ? "on" : "off"); fflush(stderr); } }
    if (!on) { Sleep((DWORD)(ns / 1000000)); return; }
    if (ns <= 0) { SwitchToThread(); return; }
    static __thread HANDLE tm; static __thread int tried;
    if (!tm && !tried) { tried = 1; tm = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS); }
    if (!tm) { Sleep((DWORD)((ns + 999999) / 1000000)); return; }
    LARGE_INTEGER due; due.QuadPart = -(ns / 100 > 0 ? ns / 100 : 1);
    if (!SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE)) { Sleep((DWORD)(ns / 1000000)); return; }
    WaitForSingleObject(tm, INFINITE);
#else
    struct timespec t = { (time_t)(ns / 1000000000), (long)(ns % 1000000000) }; nanosleep(&t, NULL);
#endif
}
void imp_nanosleep(Ctx *c) {
    long long ns = (long long)(int64_t)ld64(A(0)) * 1000000000LL + (long long)(int64_t)ld64(A(0) + 8);
    rt_wait_begin(c, "nanosleep"); sl_note(c->x[29] ? ld64(c->x[29] + 8) : c->x[30], ns); host_sleep_ns(ns); rt_wait_end();
    RET(0);
}
void imp_usleep(Ctx *c) {
    rt_wait_begin(c, "usleep"); sl_note(c->x[29] ? ld64(c->x[29] + 8) : c->x[30], (long long)(uint32_t)A(0) * 1000LL); host_sleep_ns((long long)(uint32_t)A(0) * 1000LL); rt_wait_end();
    RET(0);
}
void imp_difftime(Ctx *c) { c->v[0] = vD((double)((int64_t)A(0) - (int64_t)A(1))); }
/* struct tm is 9 ints + long gmtoff + char* zone on bionic arm64 (56 bytes) */
static void put_tm(uint64_t g, const struct tm *t) {
    int32_t v[9] = { t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst };
    memcpy(HP(g), v, 36); st64(g + 40, 0); st64(g + 48, 0);
}
static void get_tm(uint64_t g, struct tm *t) {
    int32_t v[9]; memcpy(v, HP(g), 36); memset(t, 0, sizeof *t);
    t->tm_sec = v[0]; t->tm_min = v[1]; t->tm_hour = v[2]; t->tm_mday = v[3]; t->tm_mon = v[4]; t->tm_year = v[5]; t->tm_wday = v[6]; t->tm_yday = v[7]; t->tm_isdst = v[8];
}
static __thread uint8_t tm_buf[64];
void imp_gmtime_r(Ctx *c) { time_t t = (time_t)(int64_t)ld64(A(0)); struct tm r;
#ifdef _WIN32
    gmtime_s(&r, &t);
#else
    gmtime_r(&t, &r);
#endif
    put_tm(A(1), &r); c->x[0] = A(1); }
void imp_localtime_r(Ctx *c) { time_t t = (time_t)(int64_t)ld64(A(0)); struct tm r;
#ifdef _WIN32
    localtime_s(&r, &t);
#else
    localtime_r(&t, &r);
#endif
    put_tm(A(1), &r); c->x[0] = A(1); }
void imp_gmtime(Ctx *c) { c->x[1] = (uint64_t)(uintptr_t)tm_buf; imp_gmtime_r(c); }
void imp_localtime(Ctx *c) { c->x[1] = (uint64_t)(uintptr_t)tm_buf; imp_localtime_r(c); }
void imp_mktime(Ctx *c) { struct tm t; get_tm(A(0), &t); time_t r = mktime(&t); put_tm(A(0), &t); RET((int64_t)r); }
void imp_timegm(Ctx *c) { struct tm t; get_tm(A(0), &t);
#ifdef _WIN32
    RET((int64_t)_mkgmtime(&t));
#else
    RET((int64_t)timegm(&t));
#endif
}
void imp_strftime(Ctx *c) { struct tm t; get_tm(A(3), &t); RET(strftime(P(0), (size_t)A(1), P(2), &t)); }
void imp_strftime_l(Ctx *c) { imp_strftime(c); }
