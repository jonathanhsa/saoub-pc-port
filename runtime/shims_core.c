/* shims_core.c - C++ runtime hooks, logging, printf family with AArch64 varargs. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])

/* ---------------- guest argument sources ----------------
 * direct: a variadic call; first variadic GP arg is x[gr], FP arg v[vr], then the stack.
 * valist: an AArch64 va_list { void *stack; void *gr_top; void *vr_top; int gr_offs; int vr_offs; } */
typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVaList;
typedef struct { Ctx *c; int gr, vr; uint64_t stack; GVaList *va; } ArgSrc;

static uint64_t arg_int(ArgSrc *s) {
    if (s->va) {
        if (s->va->gr_offs < 0) { uint64_t v = ld64(s->va->gr_top + (int64_t)s->va->gr_offs); s->va->gr_offs += 8; return v; }
        uint64_t v = ld64(s->va->stack); s->va->stack += 8; return v;
    }
    if (s->gr < 8) return s->c->x[s->gr++];
    uint64_t v = ld64(s->stack); s->stack += 8; return v;
}
static double arg_dbl(ArgSrc *s) {
    if (s->va) {
        if (s->va->vr_offs < 0) { double v = u2d(ld64(s->va->vr_top + (int64_t)s->va->vr_offs)); s->va->vr_offs += 16; return v; }
        double v = u2d(ld64(s->va->stack)); s->va->stack += 8; return v;
    }
    if (s->vr < 8) return s->c->v[s->vr++].fd[0];
    double v = u2d(ld64(s->stack)); s->stack += 8; return v;
}

/* format into out (size n), returns length that would have been written (like vsnprintf) */
int rt_pname_on = 0;   /* set by the player-name hook (rt.c 0x143e508) when [game] player_name is used */
static int gformat(char *out, size_t n, const char *fmt, ArgSrc *as) {
    size_t len = 0; char spec[64], tmp[512];
    /* the game shows the player as "<name>(<id>/<device model>)"; with a name of your own just the name */
    if (rt_pname_on && fmt[0] == '%' && !strcmp(fmt, "%s(%s/%s)")) fmt = "%s";
#define EMIT(str, l) do { size_t l_ = (l); for (size_t q = 0; q < l_; q++) { if (len + 1 < n) out[len] = (str)[q]; len++; } } while (0)
    for (const char *p = fmt; *p; ) {
        if (*p != '%') { EMIT(p, 1); p++; continue; }
        const char *st = p++;
        if (*p == '%') { EMIT("%", 1); p++; continue; }
        size_t k = 0; spec[k++] = '%';
        int width = -1, prec = -1; int star_w = 0, star_p = 0;
        while (*p && strchr("-+ #0'", *p)) { if (k < 40) spec[k++] = *p; p++; }
        if (*p == '*') { star_w = 1; p++; width = (int)(int32_t)arg_int(as); }
        else while (*p >= '0' && *p <= '9') { if (k < 40) spec[k++] = *p; p++; }
        if (star_w) { k += (size_t)snprintf(spec + k, sizeof spec - k, "%d", width); }
        if (*p == '.') {
            spec[k++] = '.'; p++;
            if (*p == '*') { star_p = 1; p++; prec = (int)(int32_t)arg_int(as);
                if (prec >= 0) k += (size_t)snprintf(spec + k, sizeof spec - k, "%d", prec); else k--; /* negative precision = none */ }
            else while (*p >= '0' && *p <= '9') { if (k < 50) spec[k++] = *p; p++; }
        }
        (void)star_p;
        int lng = 0; /* 0 int, 1 long, 2 long long, -1 short, -2 char, 3 size/ptrdiff/intmax, 4 long double */
        for (;;) {
            if (*p == 'l') { lng = lng == 1 ? 2 : 1; p++; }
            else if (*p == 'h') { lng = lng == -1 ? -2 : -1; p++; }
            else if (*p == 'z' || *p == 't' || *p == 'j' || *p == 'q') { lng = 3; p++; }
            else if (*p == 'L') { lng = 4; p++; }
            else break;
        }
        char cv = *p ? *p++ : 0; int r = 0;
        switch (cv) {
        case 'd': case 'i': {
            int64_t v = (int64_t)arg_int(as);
            if (lng == 0) v = (int32_t)v; else if (lng == -1) v = (int16_t)v; else if (lng == -2) v = (int8_t)v;
            spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = cv; spec[k] = 0; r = snprintf(tmp, sizeof tmp, spec, (long long)v); break; }
        case 'u': case 'x': case 'X': case 'o': {
            uint64_t v = arg_int(as);
            if (lng == 0) v = (uint32_t)v; else if (lng == -1) v = (uint16_t)v; else if (lng == -2) v = (uint8_t)v;
            spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = cv; spec[k] = 0; r = snprintf(tmp, sizeof tmp, spec, (unsigned long long)v); break; }
        case 'c': { int v = (int)arg_int(as); spec[k++] = 'c'; spec[k] = 0; r = snprintf(tmp, sizeof tmp, spec, v); break; }
        case 'p': { uint64_t v = arg_int(as); spec[k++] = '#'; spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = 'x'; spec[k] = 0; r = snprintf(tmp, sizeof tmp, spec, (unsigned long long)v); break; }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            if (lng == 4) { /* long double is 128-bit quad on AArch64: passed in a q register; print its double approximation */
                rt_trap(as->c, 0, "printf %Lf (quad long double) not supported");
            }
            double v = arg_dbl(as); spec[k++] = cv; spec[k] = 0; r = snprintf(tmp, sizeof tmp, spec, v); break; }
        case 's': {
            const char *v = (const char *)(uintptr_t)arg_int(as);
            if (lng == 1) { /* wide string: Android wchar_t is 32-bit */
                char nb[1024]; size_t m = 0; const uint32_t *w = (const uint32_t *)v;
                while (w && *w && m + 1 < sizeof nb) { nb[m++] = *w < 128 ? (char)*w : '?'; w++; }
                nb[m] = 0; spec[k++] = 's'; spec[k] = 0; r = snprintf(tmp, sizeof tmp, spec, nb); break;
            }
            if (!v) v = "(null)";
            spec[k++] = 's'; spec[k] = 0;
            int need = snprintf(NULL, 0, spec, v);
            if ((size_t)need < sizeof tmp) r = snprintf(tmp, sizeof tmp, spec, v);
            else { char *big = malloc((size_t)need + 1); snprintf(big, (size_t)need + 1, spec, v); EMIT(big, (size_t)need); free(big); continue; }
            break; }
        case 'n': { (void)arg_int(as); continue; }
        default: EMIT(st, (size_t)(p - st)); continue;
        }
        if (r > 0) EMIT(tmp, (size_t)(r < (int)sizeof tmp ? r : (int)sizeof tmp - 1));
    }
    if (n) out[len < n ? len : n - 1] = 0;
#undef EMIT
    return (int)len;
}
static ArgSrc direct(Ctx *c, int first_gr) { ArgSrc s = { c, first_gr, 0, c->sp, NULL }; return s; }
static ArgSrc valist(Ctx *c, uint64_t vaptr) { ArgSrc s = { c, 8, 8, 0, (GVaList *)HP(vaptr) }; return s; }

/* format a guest variadic call: format string in x[fmtreg], arguments from x[fmtreg+1] */
int rt_guest_format(Ctx *c, char *out, size_t n, int fmtreg) { ArgSrc s = direct(c, fmtreg + 1); return gformat(out, n, (const char *)HP(c->x[fmtreg]), &s); }
void imp_snprintf(Ctx *c)   { ArgSrc s = direct(c, 3); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)A(1), P(2), &s); }
void imp_sprintf(Ctx *c)    { ArgSrc s = direct(c, 2); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)1 << 30, P(1), &s); }
void imp_vsnprintf(Ctx *c)  { GVaList cp = *(GVaList *)P(3); ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)A(1), P(2), &s); }
void imp_vsprintf(Ctx *c)   { GVaList cp = *(GVaList *)P(2); ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)1 << 30, P(1), &s); }
void imp___vsnprintf_chk(Ctx *c) { GVaList cp = *(GVaList *)P(5); ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)A(1), P(4), &s); }
void imp___vsprintf_chk(Ctx *c)  { GVaList cp = *(GVaList *)P(4); ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)A(2), P(3), &s); }
void imp___snprintf_chk(Ctx *c)  { ArgSrc s = direct(c, 5); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)A(1), P(4), &s); }
void imp___sprintf_chk(Ctx *c)   { ArgSrc s = direct(c, 4); c->x[0] = (uint64_t)(int64_t)gformat(P(0), (size_t)A(2), P(3), &s); }
void imp_printf(Ctx *c)     { char b[4096]; ArgSrc s = direct(c, 1); int n = gformat(b, sizeof b, P(0), &s); fputs(b, stdout); c->x[0] = (uint64_t)(int64_t)n; }
void imp_vprintf(Ctx *c)    { char b[4096]; GVaList cp = *(GVaList *)P(1); ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp); int n = gformat(b, sizeof b, P(0), &s); fputs(b, stdout); c->x[0] = (uint64_t)(int64_t)n; }

/* fprintf family: format in guest semantics, then write to the host FILE */
FILE *rt_host_file(uint64_t g);
static int out_file(FILE *f, char *small, size_t cap, const char *fmt, ArgSrc *s, ArgSrc *s2) {
    int n = gformat(small, cap, fmt, s);
    if (n >= 0 && (size_t)n >= cap) { char *big = malloc((size_t)n + 1); gformat(big, (size_t)n + 1, fmt, s2); fwrite(big, 1, (size_t)n, f); free(big); }
    else if (n > 0) fwrite(small, 1, (size_t)n, f);
    if (f == stdout || f == stderr) fflush(f);
    return n;
}
void imp_fprintf(Ctx *c)  { char b[4096]; ArgSrc s = direct(c, 2), s2 = direct(c, 2); c->x[0] = (uint64_t)(int64_t)out_file(rt_host_file(A(0)), b, sizeof b, P(1), &s, &s2); }
void imp_vfprintf(Ctx *c) {
    char b[4096]; GVaList cp = *(GVaList *)P(2), cp2 = cp;
    ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp), s2 = valist(c, (uint64_t)(uintptr_t)&cp2);
    c->x[0] = (uint64_t)(int64_t)out_file(rt_host_file(A(0)), b, sizeof b, P(1), &s, &s2);
}
void imp_vasprintf(Ctx *c) {   /* (char **out, fmt, va_list) - result is guest-heap memory */
    GVaList cp = *(GVaList *)P(2), cp2 = cp;
    ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp), s2 = valist(c, (uint64_t)(uintptr_t)&cp2);
    int n = gformat(NULL, 0, P(1), &s);
    char *d = rt_galloc((size_t)n + 1, 16); gformat(d, (size_t)n + 1, P(1), &s2);
    st64(A(0), (uint64_t)(uintptr_t)d); c->x[0] = (uint64_t)(int64_t)n;
}
void imp_swprintf(Ctx *c) { fprintf(stderr, "[rt] swprintf is not supported\n"); if (A(1)) st32(A(0), 0); c->x[0] = ~0ull; }

/* scanf family: every argument is a pointer, so collect them and let the host scanner do the work.
 * Integer conversions with l/z/j/t become ll (Android is LP64; Windows long is 32-bit). */
static int rewrite_scanf(const char *fmt, char *out, size_t cap) {
    size_t k = 0; int nargs = 0;
#define PUT(ch) do { if (k + 1 < cap) out[k++] = (ch); } while (0)
    for (const char *p = fmt; *p; ) {
        if (*p != '%') { PUT(*p++); continue; }
        PUT(*p++);
        if (*p == '%') { PUT(*p++); continue; }
        int suppress = 0;
        if (*p == '*') { suppress = 1; PUT(*p++); }
        while (*p >= '0' && *p <= '9') PUT(*p++);
        int longs = 0, h = 0;
        for (;;) {
            if (*p == 'l') { longs++; p++; } else if (*p == 'z' || *p == 'j' || *p == 't' || *p == 'q') { longs = 2; p++; }
            else if (*p == 'L') { longs = 3; p++; } else if (*p == 'h') { h++; p++; } else break;
        }
        char conv = *p;
        int isint = conv && strchr("diouxXn", conv);
        for (int i = 0; i < h; i++) PUT('h');
        if (isint && longs) { PUT('l'); PUT('l'); }
        else if (longs == 1) PUT('l');                 /* %lf, %lc, %ls */
        else if (longs >= 2) PUT('l');                 /* %Lf: guest long double is 128-bit; read a double */
        if (conv == '[') { PUT(*p++); if (*p == '^') PUT(*p++); if (*p == ']') PUT(*p++); while (*p && *p != ']') PUT(*p++); }
        if (*p) PUT(*p++);
        if (!suppress && conv) nargs++;
    }
    out[k] = 0;
#undef PUT
    return nargs;
}
static int do_scan(FILE *f, const char *str, const char *fmt, ArgSrc *s) {
    char f2[2048]; int n = rewrite_scanf(fmt, f2, sizeof f2);
    void *a[32] = {0}; if (n > 32) n = 32;
    for (int i = 0; i < n; i++) a[i] = (void *)(uintptr_t)arg_int(s);
#define AL a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9],a[10],a[11],a[12],a[13],a[14],a[15],a[16],a[17],a[18],a[19],a[20],a[21],a[22],a[23],a[24],a[25],a[26],a[27],a[28],a[29],a[30],a[31]
    return f ? fscanf(f, f2, AL) : sscanf(str, f2, AL);
#undef AL
}
void imp_sscanf(Ctx *c)  { ArgSrc s = direct(c, 2); c->x[0] = (uint64_t)(int64_t)do_scan(NULL, P(0), P(1), &s); }
void imp_vsscanf(Ctx *c) { GVaList cp = *(GVaList *)P(2); ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp); c->x[0] = (uint64_t)(int64_t)do_scan(NULL, P(0), P(1), &s); }
void imp_fscanf(Ctx *c)  { ArgSrc s = direct(c, 2); c->x[0] = (uint64_t)(int64_t)do_scan(rt_host_file(A(0)), NULL, P(1), &s); }

/* ---------------- Android log ---------------- */
static const char *prio_name(int p) { static const char *n[] = { "?", "?", "V", "D", "I", "W", "E", "F", "S" }; return (p >= 0 && p < 9) ? n[p] : "?"; }
FILE *rt_log_file;
static void logline(int prio, const char *tag, const char *msg) {
    FILE *f = rt_log_file ? rt_log_file : stderr;
    fprintf(f, "[%s/%s] %s\n", prio_name(prio), tag ? tag : "", msg); fflush(f);
}
void imp___android_log_print(Ctx *c)  { char b[4096]; ArgSrc s = direct(c, 3); gformat(b, sizeof b, P(2), &s); logline((int)A(0), P(1), b); c->x[0] = 1; }
void imp___android_log_vprint(Ctx *c) { char b[4096]; GVaList cp = *(GVaList *)P(3); ArgSrc s = valist(c, (uint64_t)(uintptr_t)&cp); gformat(b, sizeof b, P(2), &s); logline((int)A(0), P(1), b); c->x[0] = 1; }
void imp___android_log_write(Ctx *c)  { logline((int)A(0), P(1), P(2)); c->x[0] = 1; }
void imp___android_log_assert(Ctx *c) { char b[4096]; ArgSrc s = direct(c, 3); gformat(b, sizeof b, A(2) ? P(2) : "assert", &s); logline(7, P(1), b); fprintf(stderr, "[guest] __android_log_assert\n"); abort(); }

/* ---------------- C++ runtime ---------------- */
typedef struct { uint64_t fn, arg, dso; } AtExit;
static AtExit atexit_list[16384]; static int atexit_n;
void imp___cxa_atexit(Ctx *c) {
    if (atexit_n < 16384) { atexit_list[atexit_n].fn = A(0); atexit_list[atexit_n].arg = A(1); atexit_list[atexit_n].dso = A(2); atexit_n++; }
    c->x[0] = 0;
}
void imp___cxa_finalize(Ctx *c) { (void)c; /* run at process exit by rt_run_atexit */ }
void imp___cxa_thread_atexit_impl(Ctx *c) { (void)c; c->x[0] = 0; /* thread_local destructors: skipped (process lifetime) */ }
void rt_run_atexit(Ctx *c) {
    while (atexit_n > 0) { AtExit e = atexit_list[--atexit_n]; c->x[0] = e.arg; rt_call(c, e.fn); }
}
void imp___stack_chk_fail(Ctx *c) {   /* x30 = just after the failing function's call to here */
    extern const char *rt_describe_addr(uint64_t a);
    fprintf(stderr, "[guest] stack protector failure (failing function: called from guest 0x%llx %s)\n", (unsigned long long)c->x[30], rt_describe_addr(c->x[30]));
    fflush(stderr); abort();
}
void imp___register_atfork(Ctx *c) { c->x[0] = 0; }
void imp___errno(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)&errno; }
void imp_getenv(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)getenv((const char *)P(0)); }
/* System properties: one consistent stock-device profile (Samsung Galaxy S21, Android 14 / SDK 34, matching the
 * JNI getApiLevel()), user build, release keys, locked bootloader, verified boot green. Runtime-protection code
 * reads these to spot emulators, rooted or debuggable builds and mismatched identities; empty answers for keys a
 * real device always has read as an emulated environment. Every key asked for is logged ([prop]) with its caller. */
typedef struct { const char *k, *v; } RtProp;
static const RtProp rt_props[] = {
    {"ro.build.version.sdk", "34"}, {"ro.build.version.release", "14"}, {"ro.build.version.release_or_codename", "14"},
    {"ro.build.version.security_patch", "2024-10-01"}, {"ro.build.version.incremental", "G991BXXSBGXJ1"},
    {"ro.build.version.codename", "REL"}, {"ro.build.id", "UP1A.231005.007"},
    {"ro.build.display.id", "UP1A.231005.007.G991BXXSBGXJ1"},
    {"ro.build.fingerprint", "samsung/o1sxeea/o1s:14/UP1A.231005.007/G991BXXSBGXJ1:user/release-keys"},
    {"ro.vendor.build.fingerprint", "samsung/o1sxeea/o1s:14/UP1A.231005.007/G991BXXSBGXJ1:user/release-keys"},
    {"ro.build.type", "user"}, {"ro.build.tags", "release-keys"}, {"ro.build.user", "dpi"}, {"ro.build.host", "21DJBA16"},
    {"ro.product.manufacturer", "samsung"}, {"ro.product.brand", "samsung"}, {"ro.product.model", "SM-G991B"},
    {"ro.product.device", "o1s"}, {"ro.product.name", "o1sxeea"}, {"ro.product.board", "exynos2100"},
    {"ro.product.vendor.manufacturer", "samsung"}, {"ro.product.vendor.brand", "samsung"},
    {"ro.product.vendor.model", "SM-G991B"}, {"ro.product.vendor.device", "o1s"}, {"ro.product.vendor.name", "o1sxeea"},
    {"ro.product.system.model", "SM-G991B"}, {"ro.product.system.brand", "samsung"},
    {"ro.hardware", "exynos2100"}, {"ro.board.platform", "exynos2100"}, {"ro.boot.hardware", "exynos2100"},
    {"ro.product.cpu.abi", "arm64-v8a"}, {"ro.product.cpu.abilist", "arm64-v8a,armeabi-v7a,armeabi"},
    {"ro.product.cpu.abilist64", "arm64-v8a"}, {"ro.product.cpu.abilist32", "armeabi-v7a,armeabi"},
    {"ro.secure", "1"}, {"ro.debuggable", "0"}, {"ro.adb.secure", "1"}, {"ro.allow.mock.location", "0"},
    {"ro.boot.verifiedbootstate", "green"}, {"ro.boot.flash.locked", "1"}, {"ro.boot.vbmeta.device_state", "locked"},
    {"ro.boot.veritymode", "enforcing"}, {"ro.boot.warranty_bit", "0"}, {"ro.warranty_bit", "0"},
    {"ro.boot.selinux", "enforcing"}, {"ro.build.selinux", "1"}, {"ro.crypto.state", "encrypted"},
    {"ro.zygote", "zygote64_32"}, {"ro.dalvik.vm.native.bridge", "0"}, {"ro.kernel.android.checkjni", "0"},
    {"init.svc.adbd", "stopped"}, {"sys.usb.state", "mtp"}, {"persist.sys.usb.config", "mtp"},
    {"ro.sf.lcd_density", "420"}, {"ro.opengles.version", "196610"}, {"gsm.version.baseband", "G991BXXSBGXJ1"},
    {"ro.build.characteristics", "phone"}, {"ro.config.low_ram", "false"}, {"persist.sys.locale", "en-US"},
};
const char *rt_prop_value(const char *k) {
    for (size_t i = 0; i < sizeof rt_props / sizeof rt_props[0]; i++) if (!strcmp(rt_props[i].k, k)) return rt_props[i].v;
    return NULL;
}
const RtProp *rt_prop_entry(const char *k) {
    for (size_t i = 0; i < sizeof rt_props / sizeof rt_props[0]; i++) if (!strcmp(rt_props[i].k, k)) return &rt_props[i];
    return NULL;
}
size_t rt_prop_count(void) { return sizeof rt_props / sizeof rt_props[0]; }
const RtProp *rt_prop_at(size_t i) { return i < rt_prop_count() ? &rt_props[i] : NULL; }
void rt_prop_log(Ctx *c, const char *how, const char *k, const char *v) {
    static int n = 0; if (n >= 300) return; n++;
    fprintf(stderr, "[prop] %s %s -> %s%s%s (%s)\n", how, k ? k : "(null)", v ? "\"" : "", v ? v : "(absent)", v ? "\"" : "",
            rt_caller_is_protector(c) ? "protector" : "game");
}
void imp___system_property_get(Ctx *c) {
    const char *k = P(0); char *out = P(1);
    const char *v = k ? rt_prop_value(k) : NULL;
    rt_prop_log(c, "get", k, v);
    if (!v) v = "";
    strcpy(out, v); c->x[0] = strlen(v);
}

/* ---------------- data imports ---------------- */
/* bionic FILE objects: guest code only passes their addresses back to stdio functions */
/* bionic's __sF is FILE[3] with sizeof(FILE) == 152 on arm64: code that names stderr as &__sF[2]
 * (curl's default debug stream, for one) computes __sF + 304, so the fake array must use the same stride */
#define BIONIC_FILE_SIZE 152
uint8_t rt_fake_sF[3][BIONIC_FILE_SIZE] __attribute__((aligned(16)));
static uint64_t g_stdin, g_stdout, g_stderr;
/* bionic's ctype table: `extern const char *_ctype_` points at a 1 + 256 entry table (index 0 = EOF) that inlined
 * ctype macros read as (_ctype_ + 1)[c]. Code that passes a plain (signed) char reads up to 128 entries before the
 * table for bytes >= 0x80 (harmless inside bionic's libc data), so the table gets 128 zero bytes in front. */
static uint8_t g_ctype_buf[128 + 1 + 256];
#define g_ctype (g_ctype_buf + 128)
static uint64_t g_ctype_ptr;
FILE *rt_host_file(uint64_t g) {
    if (g == (uint64_t)(uintptr_t)rt_fake_sF[0]) return stdin;
    if (g == (uint64_t)(uintptr_t)rt_fake_sF[1]) return stdout;
    if (g == (uint64_t)(uintptr_t)rt_fake_sF[2]) return stderr;
    return (FILE *)(uintptr_t)g;
}
uint64_t rt_data_import(const char *name) {
    if (!strcmp(name, "__sF")) return (uint64_t)(uintptr_t)rt_fake_sF;
    if (!strcmp(name, "__stack_chk_guard")) {          /* the canary value itself (code reads it, compares at exit) */
        static uint64_t guard = 0x2f8a5c31e94d07b6ull; return (uint64_t)(uintptr_t)&guard;
    }
    if (!strcmp(name, "environ")) {                    /* char **environ: an empty environment */
        static uint64_t empty_env[1] = { 0 }; static uint64_t environ_v; environ_v = (uint64_t)(uintptr_t)empty_env;
        return (uint64_t)(uintptr_t)&environ_v;
    }
    if (!strcmp(name, "stdin"))  { g_stdin = (uint64_t)(uintptr_t)rt_fake_sF[0]; return (uint64_t)(uintptr_t)&g_stdin; }
    if (!strcmp(name, "stdout")) { g_stdout = (uint64_t)(uintptr_t)rt_fake_sF[1]; return (uint64_t)(uintptr_t)&g_stdout; }
    if (!strcmp(name, "stderr")) { g_stderr = (uint64_t)(uintptr_t)rt_fake_sF[2]; return (uint64_t)(uintptr_t)&g_stderr; }
    if (!strcmp(name, "_ctype_")) {
        /* bionic/BSD flags: _U 1 _L 2 _N 4 _S 8 _P 0x10 _C 0x20 _X 0x40 _B 0x80; index -1 is EOF */
        for (int ch = 0; ch < 128; ch++) {
            uint8_t f = 0;
            if (ch >= 'A' && ch <= 'Z') f |= 0x01;
            if (ch >= 'a' && ch <= 'z') f |= 0x02;
            if (ch >= '0' && ch <= '9') f |= 0x04;
            if (ch == ' ' || (ch >= 9 && ch <= 13)) f |= 0x08;
            if (ch > 32 && ch < 127 && !((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) f |= 0x10;
            if (ch < 32 || ch == 127) f |= 0x20;
            if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')) f |= 0x40;
            if (ch == ' ' || ch == '\t') f |= 0x80;
            g_ctype[1 + ch] = f;
        }
        /* the symbol is the pointer variable, not the table (the game loads _ctype_ through the GOT, then the table
         * address from it: reading the table's first bytes as that pointer crashed the match server) */
        g_ctype_ptr = (uint64_t)(uintptr_t)g_ctype;
        return (uint64_t)(uintptr_t)&g_ctype_ptr;
    }
    return 0;
}
