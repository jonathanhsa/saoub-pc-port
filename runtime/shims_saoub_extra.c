/* shims_saoub_extra.c - Remaining standard libc, libm, ctype, AAsset, and Stage 3 OpenSL ES stub
 * imports needed by SAOUB libapp.so. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <wctype.h>
#include <wchar.h>
#include <time.h>
#include <locale.h>
#include <direct.h>

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define D0 (c->v[0].fd[0])
#define D1 (c->v[1].fd[0])
#define F0 (c->v[0].f[0])
#define F1 (c->v[1].f[0])
#define RETD(val) do { double _r = (double)(val); c->v[0] = vzero(); c->v[0].fd[0] = _r; } while (0)
#define RETF(val) do { float _r = (float)(val); c->v[0] = vzero(); c->v[0].f[0] = _r; } while (0)

/* ---- libm extras not in shims_libm_str.c ---- */
void imp_frexpf(Ctx *c) { int e = 0; float r = frexpf(F0, &e); if (A(0)) st32(A(0), (uint32_t)e); RETF(r); }

/* ---- ctype / wctype ---- */
void imp_isalnum(Ctx *c)  { RET(isalnum((int)A(0) & 0xff)); }
void imp_isalpha(Ctx *c)  { RET(isalpha((int)A(0) & 0xff)); }
void imp_isgraph(Ctx *c)  { RET(isgraph((int)A(0) & 0xff)); }
void imp_islower(Ctx *c)  { RET(islower((int)A(0) & 0xff)); }
void imp_isprint(Ctx *c)  { RET(isprint((int)A(0) & 0xff)); }
void imp_isupper(Ctx *c)  { RET(isupper((int)A(0) & 0xff)); }
void imp_isxdigit(Ctx *c) { RET(isxdigit((int)A(0) & 0xff)); }
void imp_toupper(Ctx *c)  { RET(toupper((int)A(0) & 0xff)); }

void imp_iswalpha(Ctx *c)  { RET(iswalpha((wint_t)A(0))); }
void imp_iswblank(Ctx *c)  { RET(iswblank((wint_t)A(0))); }
void imp_iswcntrl(Ctx *c)  { RET(iswcntrl((wint_t)A(0))); }
void imp_iswdigit(Ctx *c)  { RET(iswdigit((wint_t)A(0))); }
void imp_iswlower(Ctx *c)  { RET(iswlower((wint_t)A(0))); }
void imp_iswprint(Ctx *c)  { RET(iswprint((wint_t)A(0))); }
void imp_iswpunct(Ctx *c)  { RET(iswpunct((wint_t)A(0))); }
void imp_iswspace(Ctx *c)  { RET(iswspace((wint_t)A(0))); }
void imp_iswupper(Ctx *c)  { RET(iswupper((wint_t)A(0))); }
void imp_iswxdigit(Ctx *c) { RET(iswxdigit((wint_t)A(0))); }
void imp_towlower(Ctx *c)  { RET(towlower((wint_t)A(0))); }
void imp_towupper(Ctx *c)  { RET(towupper((wint_t)A(0))); }
void imp_btowc(Ctx *c)     { RET(btowc((int)A(0))); }
void imp_wctob(Ctx *c)     { RET(wctob((wint_t)A(0))); }

/* ---- 32-bit Android wchar_t memory helpers ---- */
void imp_wmemchr(Ctx *c) {
    const uint32_t *s = (const uint32_t *)P(0); uint32_t ch = (uint32_t)A(1); size_t n = (size_t)A(2);
    for (size_t i = 0; i < n; i++) if (s[i] == ch) { RET((uintptr_t)&s[i]); return; }
    RET(0);
}
void imp_wmemcmp(Ctx *c) {
    const uint32_t *a = (const uint32_t *)P(0), *b = (const uint32_t *)P(1); size_t n = (size_t)A(2);
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) { RET(a[i] < b[i] ? (uint64_t)-1 : 1); return; }
    RET(0);
}

/* ---- POSIX / env / locale / process ---- */
void imp_setenv(Ctx *c) {
    const char *k = (const char *)P(0), *v = (const char *)P(1); int ov = (int)A(2);
    if (!k || !v) { RET(-1); return; }
    if (!ov && getenv(k)) { RET(0); return; }
    RET(_putenv_s(k, v) == 0 ? 0 : -1);
}
void imp_tzset(Ctx *c) { (void)c; _tzset(); }
void imp_strptime(Ctx *c) {
    const char *s = (const char *)P(0), *fmt = (const char *)P(1);
    struct tm *tm = (struct tm *)P(2);
    if (!s || !fmt || !tm) { RET(0); return; }
    memset(tm, 0, sizeof *tm);
    int Y = 2026, M = 1, D = 1, h = 0, m = 0, sec = 0;
    if (sscanf(s, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &sec) >= 3 ||
        sscanf(s, "%d/%d/%d %d:%d:%d", &Y, &M, &D, &h, &m, &sec) >= 3 ||
        sscanf(s, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) >= 3) {
        tm->tm_year = Y - 1900; tm->tm_mon = M - 1; tm->tm_mday = D;
        tm->tm_hour = h; tm->tm_min = m; tm->tm_sec = sec;
        RET((uintptr_t)(s + strlen(s)));
        return;
    }
    RET(0);
}
void imp_getcwd(Ctx *c) {
    char *buf = (char *)P(0); size_t sz = (size_t)A(1);
    if (!buf) { buf = malloc(512); sz = 512; }
    snprintf(buf, sz, "/data/user/0/net.wrightflyer.saoub/files");
    RET((uintptr_t)buf);
}
void imp_realpath(Ctx *c) {
    const char *path = (const char *)P(0); char *out = (char *)P(1);
    if (!path) { RET(0); return; }
    if (!out) out = malloc(1024);
    snprintf(out, 1024, "%s", path);
    RET((uintptr_t)out);
}
void imp_strcoll(Ctx *c) { RET((int64_t)strcmp((const char *)P(0), (const char *)P(1))); }
void imp_strxfrm(Ctx *c) {
    char *dst = (char *)P(0); const char *src = (const char *)P(1); size_t n = (size_t)A(2);
    size_t l = strlen(src);
    if (dst && n > 0) { size_t cp = l < n - 1 ? l : n - 1; memcpy(dst, src, cp); dst[cp] = 0; }
    RET(l);
}
void imp_localeconv(Ctx *c) { RET((uintptr_t)localeconv()); }
void imp_fdatasync(Ctx *c) { (void)c; RET(0); }
void imp_alarm(Ctx *c) { (void)c; RET(0); }
void imp_kill(Ctx *c) { (void)c; RET(0); }
void imp_fork(Ctx *c) { (void)c; RET((uint64_t)-1); }
void imp_execl(Ctx *c) { (void)c; RET((uint64_t)-1); }
void imp_dup2(Ctx *c) { (void)c; RET((uint64_t)-1); }
void imp__exit(Ctx *c) { fprintf(stderr, "[guest] _exit(%d)\n", (int)A(0)); fflush(NULL); exit((int)A(0)); }
void imp___FD_CLR_chk(Ctx *c) { (void)c; }

/* ---- AAsset missing helpers (AAsset_getBuffer is implemented in shims_android.c) ---- */
void imp_AAsset_openFileDescriptor(Ctx *c) {
    /* Not needed for memory-backed assets; return -1 so caller falls back to AAsset_read/getBuffer */
    RET((uint64_t)-1);
}

/* OpenSL ES is now implemented in shims_opensles.c */
