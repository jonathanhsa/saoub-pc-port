/* shims_proc.c - process/user/system information (answers like a generic Android arm64 device) */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])
#define RET(v) (c->x[0] = (uint64_t)(int64_t)(v))
void imp_getpriority(Ctx *c) { RET(0); }
void imp_setpriority(Ctx *c) { RET(0); }
void imp_getuid(Ctx *c) { RET(10123); }
void imp_geteuid(Ctx *c) { RET(10123); }
void imp_getgid(Ctx *c) { RET(10123); }
void imp_getegid(Ctx *c) { RET(10123); }
void imp_getpid(Ctx *c) { RET(4242); }
void imp_prctl(Ctx *c) { if ((int)A(0) == 15) rt_set_thread_name(P(1)); RET(0); }   /* PR_SET_NAME */
/* exit(): the game calls it while its other threads are still running. A host exit() would tear down the C runtime
 * (stdio, heap state) under those threads; end the process at once instead, after flushing the logs.
 * The game's own atexit destructors are not run (they are not needed to quit). */
void imp_exit(Ctx *c) {
    int code = (int)A(0);
    rt_report_caller(c, "exit");
    extern __thread int rt_prot_active; extern __thread void *rt_prot_jb[32];
    if (getenv("WZM_NO_EXIT") && rt_prot_active && rt_caller_is_protector(c)) {
        static int er = -1; if (er < 0) er = getenv("WZM_EXIT_RETURN") ? 1 : 0;   /* default: longjmp (return path is unsafe) */
        static int n = 0;
        if (er) {   /* let the protector's guest code continue past its exit() call, so a memory/arena function it
                     * was in the middle of finalises instead of being abandoned mid-operation by the unwind. */
            if (n < 20) { fprintf(stderr, "[boot] protector called exit(%d) -> ignored (returning to its guest code)\n", code); fflush(NULL); }
            if (++n == 20) fprintf(stderr, "[boot] (further protector exit() calls silenced)\n");
            RET(0); return;
        }
        if (n < 20) { fprintf(stderr, "[boot] protector called exit(%d) -> longjmp out of its call, engine continues\n", code); fflush(NULL); }
        if (++n == 20) fprintf(stderr, "[boot] (further protector exit() calls silenced)\n");
        RT_LONGJMP(rt_prot_jb);   /* unwind back to the engine's call site in rt_missing_entry */
    }
    fprintf(stderr, "[boot] the game called exit(%d)\n", code); fflush(NULL);
#ifdef _WIN32
    { extern void rt_log_flush(void); rt_log_flush(); }
    TerminateProcess(GetCurrentProcess(), (UINT)code);
#endif
    _exit(code);
}
/* struct utsname: 6 fields of 65 chars */
void imp_uname(Ctx *c) {
    char *u = P(0); memset(u, 0, 65 * 6);
    strcpy(u, "Linux"); strcpy(u + 65, "localhost"); strcpy(u + 130, "4.19.0"); strcpy(u + 195, "#1 SMP PREEMPT"); strcpy(u + 260, "aarch64");
    RET(0);
}
void imp_gethostname(Ctx *c) { strncpy(P(0), "localhost", (size_t)A(1)); RET(0); }
/* getauxval: AT_HWCAP(16) = fp|asimd|aes|pmull|sha1|sha2|crc32|atomics ; AT_HWCAP2(26) = 0 ; AT_PAGESZ(6) */
void imp_getauxval(Ctx *c) {
    switch (A(0)) { case 16: RET(0x1 | 0x2 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100); break; case 6: RET(4096); break; default: RET(0); }
}
void imp_getentropy(Ctx *c) { uint8_t *p = P(0); for (uint64_t i = 0; i < A(1); i++) p[i] = (uint8_t)rand(); RET(0); }
void imp_sigemptyset(Ctx *c) { memset(P(0), 0, 8); RET(0); }
void imp_sigfillset(Ctx *c) { memset(P(0), 0xff, 8); RET(0); }
void imp_sigaddset(Ctx *c) { uint64_t m = ld64(A(0)); m |= 1ull << ((A(1) - 1) & 63); st64(A(0), m); RET(0); }
void imp_sigdelset(Ctx *c) { uint64_t m = ld64(A(0)); m &= ~(1ull << ((A(1) - 1) & 63)); st64(A(0), m); RET(0); }
void imp_sigprocmask(Ctx *c) { if (A(2)) st64(A(2), 0); RET(0); }
void imp_setlocale(Ctx *c) { static char cl[] = "C"; c->x[0] = (uint64_t)(uintptr_t)cl; }
void imp_newlocale(Ctx *c) { static uint64_t loc = 1; c->x[0] = (uint64_t)(uintptr_t)&loc; }
void imp_uselocale(Ctx *c) { static uint64_t loc = 1; c->x[0] = (uint64_t)(uintptr_t)&loc; }
void imp_freelocale(Ctx *c) { (void)c; }
void imp___assert2(Ctx *c) { fprintf(stderr, "[guest] assertion failed: %s:%d %s: %s\n", (char *)P(0), (int)A(1), (char *)P(2), (char *)P(3)); abort(); }
void imp_openlog(Ctx *c) { (void)c; }
void imp_closelog(Ctx *c) { (void)c; }
void imp_syslog(Ctx *c) { (void)c; }
/* signal handlers are recorded (bionic LP64 struct sigaction: flags(int,+pad), handler, mask(8), restorer); raise() delivers them */
static uint8_t sig_saved[65][32];
void imp_sigaction(Ctx *c) {
    int s = (int)A(0);
    if (s <= 0 || s > 64) { RET(-1); return; }
    if (A(2)) memcpy(P(2), sig_saved[s], 32);
    if (A(1)) memcpy(sig_saved[s], P(1), 32);
    RET(0);
}
/* bionic LP64 struct sigaction: { int sa_flags; (pad); handler @8; sa_mask @16; sa_restorer @24 }. signal() is
 * sigaction() with flags 0, so it stores the handler in the same slot. */
void imp_signal(Ctx *c) { int s = (int)A(0); uint64_t old = 0; if (s > 0 && s <= 64) { memcpy(&old, sig_saved[s] + 8, 8); memset(sig_saved[s], 0, 8); memcpy(sig_saved[s] + 8, &c->x[1], 8); } c->x[0] = old; }
static int sig_in_module(uint64_t a) {
    extern int rt_module_info(int id, uint64_t *base, uint64_t *size, const char **soname);
    for (int id = 0; id < 4; id++) { uint64_t b, sz; if (rt_module_info(id, &b, &sz, NULL) && a >= b && a < b + sz) return 1; }
    return 0;
}
/* raise(sig): deliver synchronously to the registered handler, as the kernel does for a signal a thread sends
 * itself. Runtime-protection code raises SIGTRAP with its own handler installed and checks the handler ran: a
 * signal that silently vanishes is what a debugger intercepting breakpoints looks like (and trips the kill path). */
void imp_raise(Ctx *c) {
    int s = (int)A(0); uint64_t h = 0; int flags = 0;
    if (s > 0 && s <= 64) {
        uint64_t h8, h0; memcpy(&h8, sig_saved[s] + 8, 8); memcpy(&h0, sig_saved[s], 8); memcpy(&flags, sig_saved[s], 4);
        if (sig_in_module(h8)) h = h8; else if (sig_in_module(h0)) { h = h0; flags = 0; }
    }
    static int nlog = 0;
    if (!h) { if (nlog < 20) { nlog++; fprintf(stderr, "[sig] raise(%d): no handler installed -> ignored\n", s); } RET(0); return; }
    if (nlog < 20) { nlog++; fprintf(stderr, "[sig] raise(%d) -> handler %#llx (flags %#x)\n", s, (unsigned long long)h, flags); }
    static __thread uint8_t si[128]; static __thread uint8_t uc[4608];
    memset(si, 0, sizeof si); memset(uc, 0, sizeof uc);
    int32_t signo = s, code = -6 /* SI_TKILL */, pid = 4242, uid = 10123;
    memcpy(si + 0, &signo, 4); memcpy(si + 8, &code, 4); memcpy(si + 16, &pid, 4); memcpy(si + 20, &uid, 4);
    uint64_t lr = c->x[30];
    c->x[0] = (uint64_t)s; c->x[1] = (uint64_t)(uintptr_t)si; c->x[2] = (uint64_t)(uintptr_t)uc; c->x[30] = 0;
    rt_call(c, h);
    c->x[30] = lr;
    RET(0);
}
void imp_sigaltstack(Ctx *c) { RET(0); }
/* ---------------- multibyte <-> 32-bit wchar (UTF-8), Android semantics ---------------- */
static int u8dec(const uint8_t *s, size_t n, uint32_t *out) {
    if (!n) return -2;
    uint8_t b = s[0];
    if (b < 0x80) { *out = b; return b ? 1 : 0; }
    int len = (b & 0xe0) == 0xc0 ? 2 : (b & 0xf0) == 0xe0 ? 3 : (b & 0xf8) == 0xf0 ? 4 : -1;
    if (len < 0) return -1;
    if ((size_t)len > n) return -2;
    uint32_t v = b & (0x7f >> len);
    for (int i = 1; i < len; i++) { if ((s[i] & 0xc0) != 0x80) return -1; v = (v << 6) | (s[i] & 0x3f); }
    *out = v; return len;
}
static int u8enc(uint32_t w, uint8_t *o) {
    if (w < 0x80) { o[0] = (uint8_t)w; return 1; }
    if (w < 0x800) { o[0] = (uint8_t)(0xc0 | (w >> 6)); o[1] = (uint8_t)(0x80 | (w & 0x3f)); return 2; }
    if (w < 0x10000) { o[0] = (uint8_t)(0xe0 | (w >> 12)); o[1] = (uint8_t)(0x80 | ((w >> 6) & 0x3f)); o[2] = (uint8_t)(0x80 | (w & 0x3f)); return 3; }
    if (w < 0x110000) { o[0] = (uint8_t)(0xf0 | (w >> 18)); o[1] = (uint8_t)(0x80 | ((w >> 12) & 0x3f)); o[2] = (uint8_t)(0x80 | ((w >> 6) & 0x3f)); o[3] = (uint8_t)(0x80 | (w & 0x3f)); return 4; }
    return -1;
}
void imp_mbtowc(Ctx *c) {
    if (!A(1)) { RET(0); return; }
    uint32_t w; int r = u8dec(P(1), (size_t)A(2), &w);
    if (r < 0) { errno = EILSEQ; RET(-1); return; }
    if (A(0)) st32(A(0), w); RET(r);
}
void imp_mbrtowc(Ctx *c) {
    if (!A(1)) { RET(0); return; }
    uint32_t w; int r = u8dec(P(1), (size_t)A(2), &w);
    if (r == -2) { c->x[0] = (uint64_t)-2; return; }
    if (r < 0) { errno = EILSEQ; c->x[0] = (uint64_t)-1; return; }
    if (A(0)) st32(A(0), w); RET(r);
}
void imp_mbrlen(Ctx *c) { c->x[3] = c->x[2]; c->x[2] = c->x[1]; c->x[1] = c->x[0]; c->x[0] = 0; imp_mbrtowc(c); }
void imp_wcrtomb(Ctx *c) {
    uint8_t tmp[4]; if (!A(0)) { RET(1); return; }
    int r = u8enc((uint32_t)A(1), tmp); if (r < 0) { errno = EILSEQ; c->x[0] = (uint64_t)-1; return; }
    memcpy(P(0), tmp, (size_t)r); RET(r);
}
/* mbsnrtowcs(dst, const char **src, nms, len, ps) / mbsrtowcs(dst, src, len, ps) */
static void mbs2wcs(Ctx *c, uint64_t dst, uint64_t srcpp, size_t nms, size_t len) {
    const uint8_t *s = (const uint8_t *)(uintptr_t)ld64(srcpp); size_t n = 0, used = 0;
    while (dst == 0 || n < len) {
        uint32_t w; int r = u8dec(s + used, nms - used, &w);
        if (r == -2) break;
        if (r < 0) { errno = EILSEQ; c->x[0] = (uint64_t)-1; if (dst) st64(srcpp, (uint64_t)(uintptr_t)(s + used)); return; }
        if (dst) st32(dst + 4 * n, w);
        if (r == 0) { if (dst) st64(srcpp, 0); c->x[0] = n; return; }
        used += (size_t)r; n++;
    }
    if (dst) st64(srcpp, (uint64_t)(uintptr_t)(s + used));
    c->x[0] = n;
}
void imp_mbsnrtowcs(Ctx *c) { mbs2wcs(c, A(0), A(1), (size_t)A(2), (size_t)A(3)); }
void imp_mbsrtowcs(Ctx *c) { mbs2wcs(c, A(0), A(1), (size_t)-1, (size_t)A(2)); }
/* wcsnrtombs(dst, const wchar_t **src, nwc, len, ps) */
void imp_wcsnrtombs(Ctx *c) {
    uint64_t dst = A(0), srcpp = A(1); size_t nwc = (size_t)A(2), len = (size_t)A(3);
    const uint32_t *s = (const uint32_t *)(uintptr_t)ld64(srcpp); size_t out = 0, i = 0;
    for (; i < nwc; i++) {
        uint8_t tmp[4]; int r = u8enc(s[i], tmp);
        if (r < 0) { errno = EILSEQ; c->x[0] = (uint64_t)-1; return; }
        if (s[i] == 0) { if (dst) { st64(srcpp, 0); } c->x[0] = out; return; }
        if (dst) { if (out + (size_t)r > len) break; memcpy(HP(dst + out), tmp, (size_t)r); }
        out += (size_t)r;
    }
    if (dst) st64(srcpp, (uint64_t)(uintptr_t)(s + i));
    c->x[0] = out;
}
