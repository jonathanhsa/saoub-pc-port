/* shims_misc.c - the remaining bionic imports: fortified string functions, fnmatch, basename,
 * process control (no child processes on this port), and networking (the game runs offline:
 * every network call fails cleanly, the way it does on a phone with no connection). */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <time.h>

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])
#define RET(v) (c->x[0] = (uint64_t)(int64_t)(v))
#define PTR(p) (c->x[0] = (uint64_t)(uintptr_t)(p))
#define FAIL(e) do { errno = (e); c->x[0] = ~0ull; return; } while (0)

/* ---------------- fortified string functions (the size checks already passed at compile time on a real device) ---------------- */
void imp___strcpy_chk(Ctx *c)  { strcpy(P(0), P(1)); }
void imp___strcat_chk(Ctx *c)  { strcat(P(0), P(1)); }
void imp___strncat_chk(Ctx *c) { strncat(P(0), P(1), (size_t)A(2)); }
void imp___strncpy_chk(Ctx *c) { strncpy(P(0), P(1), (size_t)A(2)); }
void imp___strncpy_chk2(Ctx *c){ strncpy(P(0), P(1), (size_t)A(2)); }
void imp___strchr_chk(Ctx *c)  { PTR(strchr(P(0), (int)A(1))); }
void imp___strrchr_chk(Ctx *c) { PTR(strrchr(P(0), (int)A(1))); }
void imp___memchr_chk(Ctx *c)  { PTR(memchr(P(0), (int)A(1), (size_t)A(2))); }
void imp___strlcpy_chk(Ctx *c) {
    char *d = P(0); const char *s = P(1); size_t n = (size_t)A(2), l = strlen(s);
    if (n) { size_t k = l < n - 1 ? l : n - 1; memcpy(d, s, k); d[k] = 0; }
    RET(l);
}
/* fd_set on arm64 is 1024 bits in 64-bit words */
void imp___FD_SET_chk(Ctx *c)   { int fd = (int)A(0); if (fd >= 0 && fd < 1024) st64(A(1) + 8 * (fd / 64), ld64(A(1) + 8 * (fd / 64)) | (1ull << (fd % 64))); }
void imp___FD_ISSET_chk(Ctx *c) { int fd = (int)A(0); RET(fd >= 0 && fd < 1024 ? (ld64(A(1) + 8 * (fd / 64)) >> (fd % 64)) & 1 : 0); }

void imp_strerror_r(Ctx *c) {   /* bionic exports the POSIX (int-returning) version */
    char *b = P(1); size_t n = (size_t)A(2);
    if (n) snprintf(b, n, "%s", strerror((int)A(0)));
    RET(0);
}
void imp_basename(Ctx *c) {     /* bionic basename does not modify its argument */
    static __thread char out[1024];
    const char *p = A(0) ? (const char *)P(0) : "";
    size_t l = strlen(p);
    while (l > 1 && p[l - 1] == '/') l--;
    size_t s = l; while (s > 0 && p[s - 1] != '/') s--;
    if (l == 0) snprintf(out, sizeof out, ".");
    else snprintf(out, sizeof out, "%.*s", (int)(l - s), p + s);
    PTR(out);
}
void imp_strtold_l(Ctx *c) {    /* long double is binary128 on arm64; return the double value widened */
    char *end = NULL; double d = strtod(P(0), &end); if (A(1)) st64(A(1), (uint64_t)(uintptr_t)end);
    /* binary128 encoding of a double: sign, exponent rebiased (+15360), mantissa shifted left 60 */
    uint64_t u = d2u(d), sign = u >> 63; int64_t e = (int64_t)((u >> 52) & 0x7ff); uint64_t m = u & ((1ull << 52) - 1);
    uint64_t hi, lo;
    if (e == 0 && m == 0) { hi = sign << 63; lo = 0; }
    else if (e == 0x7ff) { hi = (sign << 63) | (0x7fffull << 48) | (m >> 4); lo = m << 60; }
    else {
        if (e == 0) { while (!(m & (1ull << 52))) { m <<= 1; e--; } e++; m &= (1ull << 52) - 1; }   /* subnormal double: normalize */
        hi = (sign << 63) | ((uint64_t)(e + 15360) << 48) | (m >> 4); lo = m << 60;
    }
    c->v[0].d[0] = lo; c->v[0].d[1] = hi;
}

/* fnmatch(pattern, string, flags): *, ?, [...] with ranges and !/^ negation; FNM_NOESCAPE 2, FNM_PATHNAME 1, FNM_PERIOD 4, FNM_CASEFOLD 16 */
static int fnm(const char *p, const char *s, int flags, const char *start) {
    for (;;) {
        char pc = *p++;
        int fold = flags & 16;
        switch (pc) {
        case 0: return *s ? 1 : 0;
        case '?':
            if (!*s || ((flags & 1) && *s == '/')) return 1;
            if ((flags & 4) && *s == '.' && (s == start || ((flags & 1) && s[-1] == '/'))) return 1;
            s++; break;
        case '*':
            while (*p == '*') p++;
            if ((flags & 4) && *s == '.' && (s == start || ((flags & 1) && s[-1] == '/'))) return 1;
            if (!*p) return ((flags & 1) && strchr(s, '/')) ? 1 : 0;
            for (; *s; s++) { if (!fnm(p, s, flags, start)) return 0; if ((flags & 1) && *s == '/') break; }
            return fnm(p, s, flags, start);
        case '[': {
            if (!*s || ((flags & 1) && *s == '/')) return 1;
            int neg = (*p == '!' || *p == '^'); if (neg) p++;
            int ok = 0; unsigned char ch = (unsigned char)(fold ? tolower((unsigned char)*s) : *s);
            const char *q = p;
            do {
                unsigned char a = (unsigned char)*q++; if (!a) return 1;
                if (a == '\\' && !(flags & 2)) a = (unsigned char)*q++;
                unsigned char b = a;
                if (*q == '-' && q[1] && q[1] != ']') { b = (unsigned char)q[1]; q += 2; if (b == '\\' && !(flags & 2)) b = (unsigned char)*q++; }
                if (fold) { a = (unsigned char)tolower(a); b = (unsigned char)tolower(b); }
                if (ch >= a && ch <= b) ok = 1;
            } while (*q != ']');
            p = q + 1;
            if (ok == neg) return 1;
            s++; break; }
        case '\\':
            if (!(flags & 2) && *p) pc = *p++;
            /* fall through */
        default:
            if (fold ? tolower((unsigned char)pc) != tolower((unsigned char)*s) : pc != *s) return 1;
            s++;
        }
    }
}
void imp_fnmatch(Ctx *c) { RET(fnm(P(0), P(1), (int)A(2), P(1))); }

/* ---------------- processes: no child processes in this port ---------------- */
void imp_system(Ctx *c) { fprintf(stderr, "[rt] system(\"%s\") refused\n", A(0) ? (char *)P(0) : ""); RET(A(0) ? -1 : 0); }
void imp_popen(Ctx *c)  { fprintf(stderr, "[rt] popen(\"%s\") refused\n", (char *)P(0)); errno = LX_ENOSYS; PTR(NULL); }
void imp_pclose(Ctx *c) { RET(-1); }
void imp_waitpid(Ctx *c){ FAIL(10); }                     /* ECHILD */
void imp_clone(Ctx *c)  { fprintf(stderr, "[rt] clone() refused\n"); FAIL(LX_ENOSYS); }
void imp_ptrace(Ctx *c) { RET(0); }                        /* PTRACE_TRACEME and friends: "not being traced" */
void imp_setitimer(Ctx *c) { if (A(2)) memset(P(2), 0, 32); RET(0); }
void imp_getpwuid_r(Ctx *c) {   /* (uid, struct passwd *pw, char *buf, size_t n, struct passwd **result) */
    uint64_t pw = A(1), buf = A(2); size_t n = (size_t)A(3);
    const char *name = "u0_a100", *dir = "/data", *shell = "/system/bin/sh";
    size_t need = strlen(name) + strlen(dir) + strlen(shell) + 3;
    if (n < need) { st64(A(4), 0); RET(34); return; }      /* ERANGE */
    char *b = HP(buf);
    strcpy(b, name); strcpy(b + strlen(name) + 1, dir); strcpy(b + strlen(name) + strlen(dir) + 2, shell);
    /* bionic arm64 struct passwd: pw_name, pw_passwd, pw_uid(u32), pw_gid(u32), pw_dir, pw_shell */
    memset(HP(pw), 0, 40);
    st64(pw, buf); st64(pw + 8, 0); st32(pw + 16, (uint32_t)A(0)); st32(pw + 20, (uint32_t)A(0));
    st64(pw + 24, buf + strlen(name) + 1); st64(pw + 32, buf + strlen(name) + strlen(dir) + 2);
    st64(A(4), pw); RET(0);
}

/* ---------------- networking ----------------
 * Sockets, name resolution, poll/select and inet_pton/ntop are in shims_io.c (they share the descriptor table).
 * What is left here has no host equivalent worth using. */
void imp_gethostbyname(Ctx *c) { (void)c; PTR(NULL); }       /* libcurl resolves with getaddrinfo */
/* getifaddrs / freeifaddrs: shims_io.c (real interface list, needed for LAN play) */
void imp_if_nametoindex(Ctx *c) { RET(0); }
void imp_inet_addr(Ctx *c) {
    unsigned a, b, d, e; RET(sscanf(P(0), "%u.%u.%u.%u", &a, &b, &d, &e) == 4 && a < 256 && b < 256 && d < 256 && e < 256 ? (int64_t)(uint32_t)(a | b << 8 | d << 16 | e << 24) : (int64_t)0xffffffffu);
}
void imp_inet_ntoa(Ctx *c) { static __thread char b[16]; uint32_t v = (uint32_t)A(0); snprintf(b, sizeof b, "%u.%u.%u.%u", v & 255, v >> 8 & 255, v >> 16 & 255, v >> 24); PTR(b); }

/* ---------------- imports used by libzgslppm.so / libvmpc.so (extra modules) ---------------- */
void imp_isspace(Ctx *c)  { int ch = (int)A(0); RET(ch == ' ' || (ch >= 9 && ch <= 13)); }
void imp_tolower(Ctx *c)  { int ch = (int)A(0); RET(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch); }
void imp_setbuf(Ctx *c)   { (void)c; }                                   /* keep the host's buffering, as setvbuf */
void imp_getppid(Ctx *c)  { RET(1); }                                    /* the zygote-started app's parent: init-like */
void imp_chmod(Ctx *c)    { (void)c; RET(0); }                           /* permissions are not modelled on the host */
void imp_dladdr(Ctx *c) {   /* dladdr(addr, Dl_info*): name the module containing addr (protector uses it to self-locate) */
    uint64_t addr = A(0), ip = A(1);
    static char nm[4][256]; extern const char *const rt_guest_split_apk;
    for (int id = 0; id < 4; id++) {
        uint64_t base, size; const char *soname = 0;
        if (!rt_module_info(id, &base, &size, &soname)) continue;
        if (addr >= base && addr < base + size) {
            snprintf(nm[id], sizeof nm[id], "%s!/lib/arm64-v8a/%s", rt_guest_split_apk, soname ? soname : "lib.so");
            if (ip) { st64(ip, (uint64_t)(uintptr_t)nm[id]); st64(ip + 8, base); st64(ip + 16, 0); st64(ip + 24, 0); }
            RET(1); return;
        }
    }
    RET(0);
}
void imp___system_property_find_nth(Ctx *c) { PTR(NULL); }               /* no properties to enumerate */
void imp_tcgetattr(Ctx *c) { FAIL(25); }                                 /* ENOTTY: no terminal */
void imp_tcsetattr(Ctx *c) { FAIL(25); }
/* zlib: libzgslppm.so links zlib for HTTP content decoding (embedded libcurl). Not implemented yet: report the
 * stream as unusable (Z_STREAM_ERROR) and say so once, instead of returning wrong data. */
static void zlib_note(const char *fn) { static int said = 0; if (!said) { said = 1; fprintf(stderr, "[zlib] %s called: zlib is not implemented yet (Z_STREAM_ERROR)\n", fn); } }
void imp_zlibVersion(Ctx *c)   { static const char v[] = "1.2.13"; PTR(v); }
void imp_inflateInit_(Ctx *c)  { zlib_note("inflateInit_"); RET(-2); }
void imp_inflateInit2_(Ctx *c) { zlib_note("inflateInit2_"); RET(-2); }
void imp_inflate(Ctx *c)       { zlib_note("inflate"); RET(-2); }
void imp_inflateEnd(Ctx *c)    { RET(0); }
