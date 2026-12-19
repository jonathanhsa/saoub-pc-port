/* rt.h - runtime support for statically recompiled AArch64 code.
 *
 * Model: guest addresses == host addresses. The ELF image is mapped at a host
 * address (img_base) and every guest pointer is a real host pointer, so guest
 * loads/stores are plain memory accesses. Only code is translated.
 *
 * Every recompiled function has the signature  void f_<vaddr>(Ctx *c).
 * Inside a function, guest registers are cached in C locals; they are written
 * back to the Ctx before any call/return and reloaded after any call.
 */
#ifndef RT_H
#define RT_H
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <float.h>

#if defined(_MSC_VER) && !defined(__clang__)
#error "Use clang (clang-cl) or gcc: GNU extensions (__int128, builtins) are required"
#endif

typedef unsigned __int128 u128;
typedef __int128 s128;

typedef union V128 {
    uint8_t  b[16]; int8_t  sb[16];
    uint16_t h[8];  int16_t sh[8];
    uint32_t s[4];  int32_t ss[4];
    uint64_t d[2];  int64_t sd[2];
    float    f[4];  double  fd[2];
    u128     q;
} V128;

typedef struct Ctx {
    uint64_t x[31];
    uint64_t sp;
    V128     v[32];
    uint32_t nzcv;          /* bit3=N bit2=Z bit1=C bit0=V */
    uint32_t fpcr, fpsr;
    uint64_t tpidr;         /* TPIDR_EL0 (bionic TLS pointer) */
    /* exclusive monitor for ldxr/stxr emulation */
    uint64_t mon_addr; u128 mon_val; uint32_t mon_size; uint32_t mon_valid;
    void    *thread;        /* runtime-private */
} Ctx;

/* Non-local unwinds done in guest code (see arm64rec.py i_bl): used after every guest call in the recompiled
 * functions, where SP is the function's local copy of the guest sp as it was at the call. */
void rt_unwind_note(Ctx *c, uint64_t expected_sp);   /* rt.c: logs the first few */
#define RT_UNWIND_CHECK() do { if (__builtin_expect(c->sp != SP, 0)) { rt_unwind_note(c, SP); return; } } while (0)

/* ---------------- setjmp/longjmp support ----------------
 * A guest setjmp call site is translated inline: the guest register state is
 * snapshotted and a host __builtin_setjmp is taken in the recompiled function. */
/* Host setjmp used by the recompiled code. On Windows clang's __builtin_setjmp is unusable: it stores the frame
 * base in the buffer, but on x64 Windows the frame pointer register sits at an offset from that base
 * (.seh_setframe), so __builtin_longjmp lands with a wrong rbp and every spilled local (the Ctx pointer first)
 * is read from the wrong slot. There a small assembly setjmp/longjmp (rt.c) that saves every callee-saved
 * register is used instead. Buffer layout (both): word 2 = host stack pointer at the setjmp. */
/* (2026-12-13) Linux x86-64 uses the same pair (System V version in rt.c): with __builtin_setjmp the LUI reset
 * longjmp (0x1cae2cc -> setjmp at 0x1cb8508, after the CommonPopups SetupCancelButton error on every start)
 * landed with a wrong frame on Bazzite/clang (guest sp 0, read of 0xffffffffffffffe0). The Linux rt_hsetjmp marks
 * the buffer (word 4), so a longjmp into code still compiled with __builtin_setjmp takes __builtin_longjmp. */
#if defined(_WIN32) || (defined(__x86_64__) && defined(__linux__))
int rt_hsetjmp(void **buf) __attribute__((returns_twice, nothrow));
__attribute__((noreturn)) void rt_hlongjmp(void **buf, int val);
#define RT_SETJMP(b)  rt_hsetjmp(b)
#define RT_LONGJMP(b) rt_hlongjmp((b), 1)
#else
#define RT_SETJMP(b)  __builtin_setjmp(b)
#define RT_LONGJMP(b) __builtin_longjmp((b), 1)
#endif
typedef struct RtJmp { void *hb[32]; Ctx snap; uint64_t val; } RtJmp;
RtJmp *rt_setjmp_prepare(Ctx *c, uint64_t guest_buf);
void rt_setjmp_resume(Ctx *c, RtJmp *j);

/* guest heap (shims_libc.c): allocations carry a header so free() works for every kind */
void *rt_galloc(size_t size, size_t align);
void rt_gfree(void *p);

/* ---------------- runtime entry points (rt.c) ---------------- */
extern uint64_t rt_img_base;
extern uint64_t rt_mod_base[];
int rt_module_info(int id, uint64_t *base, uint64_t *size, const char **soname);
void rt_write_procmaps(void);  /* (re)generate synthetic /proc/self/maps from loaded modules */  /* 1 if module id is loaded */        /* per-module load bases: [0] = libgame.so, [1] = libzgslppm.so, [2] = libvmpc.so */
void     rt_call(Ctx *c, uint64_t target);              /* indirect call by host address */
void     rt_callset_bad(Ctx *c, uint64_t at, int reg);   /* translator verify mode: a callee changed a register outside its call set */
void     rt_report_caller(Ctx *c, const char *what);    /* diagnostic: log the guest lr's module+offset */
const char *rt_caller_desc(Ctx *c);                     /* diagnostic: caller module+offset string */
int      rt_caller_is_protector(Ctx *c);                /* 1 if the caller (guest lr) is in libzgslppm (module 1) */
void     rt_trap(Ctx *c, uint64_t vaddr, const char *what) __attribute__((noreturn));
void     rt_svc(Ctx *c, uint64_t vaddr);               /* Linux AArch64 syscall in x8 */
uint64_t rt_mrs(Ctx *c, const char *reg);
void     rt_msr(Ctx *c, const char *reg, uint64_t v);
void     rt_brk(Ctx *c, uint64_t vaddr, uint32_t imm);
void     rt_encrypted_call(Ctx *c, uint64_t fn, uint64_t entry);
/* thread status for the heartbeat report: blocking shims bracket their wait with these */
void     rt_wait_begin(Ctx *c, const char *what);
void     rt_wait_end(void);
void     rt_set_thread_name(const char *name);
void     rt_dump_threads(void);
void     rt_sample_threads(int ms);
void     rt_install_crash_reporter(void);
/* Linux errno numbers for values handed back to guest code. 1..34 are the same on Windows and Linux;
 * the POSIX-supplement values above that differ under mingw (ETIMEDOUT 138 vs 110, ...). */
#define LX_EAGAIN 11
#define LX_ENOSYS 38
#define LX_EOPNOTSUPP 95
#define LX_EAFNOSUPPORT 97
#define LX_ENETUNREACH 101
#define LX_ECONNREFUSED 111
#define LX_ETIMEDOUT 110
#define LX_EINPROGRESS 115
static inline int rt_lx_errno(int e) {
#ifdef _WIN32
    switch (e) {
    case 138: return 110;   /* ETIMEDOUT */
    case 40:  return 38;    /* ENOSYS */
    case 36:  return 35;    /* EDEADLK */
    case 38:  return 36;    /* ENAMETOOLONG */
    case 39:  return 37;    /* ENOLCK */
    case 41:  return 39;    /* ENOTEMPTY */
    case 42:  return 84;    /* EILSEQ */
    case 130: return 95;    /* EOPNOTSUPP */
    case 140: return 11;    /* EWOULDBLOCK */
    case 102: return 97;    /* EAFNOSUPPORT */
    case 107: return 111;   /* ECONNREFUSED */
    case 112: return 115;   /* EINPROGRESS */
    case 118: return 101;   /* ENETUNREACH */
    case 132: return 75;    /* EOVERFLOW */
    default: return e;
    }
#else
    return e;
#endif
}
void     rt_indirect_jump_miss(Ctx *c, uint64_t vaddr, uint64_t target) __attribute__((noreturn));

#define IMG(a) (rt_img_base + (uint64_t)(a))
#define RT_INLINE static inline __attribute__((always_inline))
#ifdef __clang__
#define RT_OPTNONE __attribute__((optnone, noinline))
#else
#define RT_OPTNONE __attribute__((optimize("O0"), noinline))
#endif

/* ---------------- memory ---------------- */
#define HP(a) ((void *)(uintptr_t)(a))
#define DEF_LD(n, T) RT_INLINE T n(uint64_t a) { T v; memcpy(&v, HP(a), sizeof v); return v; }
#define DEF_ST(n, T) RT_INLINE void n(uint64_t a, T v) { memcpy(HP(a), &v, sizeof v); }
DEF_LD(ld8, uint8_t)  DEF_LD(ld16, uint16_t) DEF_LD(ld32, uint32_t) DEF_LD(ld64, uint64_t)
DEF_LD(lds8, int8_t)  DEF_LD(lds16, int16_t) DEF_LD(lds32, int32_t)
DEF_LD(ld128, V128)
DEF_ST(st8, uint8_t)  DEF_ST(st16, uint16_t) DEF_ST(st32, uint32_t) DEF_ST(st64, uint64_t)
DEF_ST(st128, V128)

/* ---------------- flags ---------------- */
typedef struct { uint8_t n, z, c, v; } Flags;
RT_INLINE uint32_t flags_pack(Flags f) { return (f.n << 3) | (f.z << 2) | (f.c << 1) | f.v; }
RT_INLINE Flags flags_unpack(uint32_t p) { Flags f = { (p >> 3) & 1, (p >> 2) & 1, (p >> 1) & 1, p & 1 }; return f; }

/* AddWithCarry, 64- and 32-bit */
RT_INLINE uint64_t awc64(uint64_t a, uint64_t b, unsigned cin, Flags *f) {
    u128 u = (u128)a + b + cin; uint64_t r = (uint64_t)u;
    f->n = r >> 63; f->z = r == 0; f->c = (uint8_t)(u >> 64);
    f->v = (uint8_t)((((a ^ r) & (b ^ r)) >> 63) & 1); return r;
}
RT_INLINE uint32_t awc32(uint32_t a, uint32_t b, unsigned cin, Flags *f) {
    uint64_t u = (uint64_t)a + b + cin; uint32_t r = (uint32_t)u;
    f->n = r >> 31; f->z = r == 0; f->c = (uint8_t)(u >> 32);
    f->v = (uint8_t)((((a ^ r) & (b ^ r)) >> 31) & 1); return r;
}
RT_INLINE void nz64(uint64_t r, Flags *f) { f->n = r >> 63; f->z = r == 0; f->c = 0; f->v = 0; }
RT_INLINE void nz32(uint32_t r, Flags *f) { f->n = r >> 31; f->z = r == 0; f->c = 0; f->v = 0; }

#define C_EQ(f) ((f).z)
#define C_NE(f) (!(f).z)
#define C_HS(f) ((f).c)
#define C_LO(f) (!(f).c)
#define C_MI(f) ((f).n)
#define C_PL(f) (!(f).n)
#define C_VS(f) ((f).v)
#define C_VC(f) (!(f).v)
#define C_HI(f) ((f).c && !(f).z)
#define C_LS(f) (!((f).c && !(f).z))
#define C_GE(f) ((f).n == (f).v)
#define C_LT(f) ((f).n != (f).v)
#define C_GT(f) (!(f).z && (f).n == (f).v)
#define C_LE(f) (!(!(f).z && (f).n == (f).v))
#define C_AL(f) 1
#define C_NV(f) 1

/* ---------------- integer helpers ---------------- */
RT_INLINE uint64_t ror64(uint64_t x, unsigned s) { s &= 63; return s ? (x >> s) | (x << (64 - s)) : x; }
RT_INLINE uint32_t ror32(uint32_t x, unsigned s) { s &= 31; return s ? (x >> s) | (x << (32 - s)) : x; }
RT_INLINE uint64_t mask64(unsigned w) { return w >= 64 ? ~0ull : ((1ull << w) - 1); }
RT_INLINE int64_t sext64(uint64_t x, unsigned w) { return w >= 64 ? (int64_t)x : (int64_t)(x << (64 - w)) >> (64 - w); }
RT_INLINE uint64_t udiv64(uint64_t a, uint64_t b) { return b ? a / b : 0; }
RT_INLINE uint32_t udiv32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
RT_INLINE int64_t sdiv64(int64_t a, int64_t b) { return b == 0 ? 0 : (a == INT64_MIN && b == -1) ? INT64_MIN : a / b; }
RT_INLINE int32_t sdiv32(int32_t a, int32_t b) { return b == 0 ? 0 : (a == INT32_MIN && b == -1) ? INT32_MIN : a / b; }
RT_INLINE uint64_t clz64(uint64_t x) { return x ? (uint64_t)__builtin_clzll(x) : 64; }
RT_INLINE uint32_t clz32(uint32_t x) { return x ? (uint32_t)__builtin_clz(x) : 32; }
RT_INLINE uint64_t cls64(uint64_t x) { return clz64(x ^ (uint64_t)((int64_t)x >> 1)) - 1; }
RT_INLINE uint32_t cls32(uint32_t x) { return clz32(x ^ (uint32_t)((int32_t)x >> 1)) - 1; }
RT_INLINE uint64_t rbit64(uint64_t x) {
    x = ((x >> 1) & 0x5555555555555555ull) | ((x & 0x5555555555555555ull) << 1);
    x = ((x >> 2) & 0x3333333333333333ull) | ((x & 0x3333333333333333ull) << 2);
    x = ((x >> 4) & 0x0F0F0F0F0F0F0F0Full) | ((x & 0x0F0F0F0F0F0F0F0Full) << 4);
    return __builtin_bswap64(x);
}
RT_INLINE uint32_t rbit32(uint32_t x) { return (uint32_t)(rbit64(x) >> 32); }
RT_INLINE uint64_t rev16_64(uint64_t x) { return ((x >> 8) & 0x00FF00FF00FF00FFull) | ((x & 0x00FF00FF00FF00FFull) << 8); }
RT_INLINE uint32_t rev16_32(uint32_t x) { return ((x >> 8) & 0x00FF00FFu) | ((x & 0x00FF00FFu) << 8); }
RT_INLINE uint64_t rev32_64(uint64_t x) { return ((uint64_t)__builtin_bswap32((uint32_t)(x >> 32)) << 32) | __builtin_bswap32((uint32_t)x); }
RT_INLINE uint64_t umulh64(uint64_t a, uint64_t b) { return (uint64_t)(((u128)a * b) >> 64); }
RT_INLINE uint64_t smulh64(int64_t a, int64_t b) { return (uint64_t)(((s128)a * b) >> 64); }
/* bitfield move helpers (decoded forms) */
RT_INLINE uint64_t bfins(uint64_t d, uint64_t s, unsigned lsb, unsigned w) { uint64_t m = mask64(w) << lsb; return (d & ~m) | ((s << lsb) & m); }

/* ---------------- floating point ---------------- */
RT_INLINE uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
RT_INLINE float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
RT_INLINE uint64_t d2u(double f) { uint64_t u; memcpy(&u, &f, 8); return u; }
RT_INLINE double u2d(uint64_t u) { double f; memcpy(&f, &u, 8); return f; }

/* scalar FP registers live in the low bits of V regs; writes zero the rest */
RT_INLINE V128 vS(float f) { V128 r; r.q = 0; r.f[0] = f; return r; }
RT_INLINE V128 vD(double f) { V128 r; r.q = 0; r.fd[0] = f; return r; }
RT_INLINE V128 vU32(uint32_t u) { V128 r; r.q = 0; r.s[0] = u; return r; }
RT_INLINE V128 vU64(uint64_t u) { V128 r; r.q = 0; r.d[0] = u; return r; }
RT_INLINE V128 vU16(uint16_t u) { V128 r; r.q = 0; r.h[0] = u; return r; }
RT_INLINE V128 vU8(uint8_t u) { V128 r; r.q = 0; r.b[0] = u; return r; }
RT_INLINE V128 vlo(V128 a) { a.d[1] = 0; return a; }   /* zero upper 64 bits */

/* ARM default-NaN-off behaviour: NaN operands propagate (quieted). x86 SSE does the
 * same for single NaN; for two NaNs ARM returns the first, x86 the first too for
 * addss/mulss (dest operand). We implement ARM rules explicitly where it matters. */
RT_INLINE int isnan_f(float a) { return a != a; }
RT_INLINE int isnan_d(double a) { return a != a; }
RT_INLINE int issnan_f(float a) { uint32_t u = f2u(a); return ((u & 0x7f800000u) == 0x7f800000u) && (u & 0x7fffffu) && !(u & 0x400000u); }
RT_INLINE int issnan_d(double a) { uint64_t u = d2u(a); return ((u & 0x7ff0000000000000ull) == 0x7ff0000000000000ull) && (u & 0xfffffffffffffull) && !(u & 0x8000000000000ull); }
RT_INLINE float quiet_f(float a) { return u2f(f2u(a) | 0x400000u); }
RT_INLINE double quiet_d(double a) { return u2d(d2u(a) | 0x8000000000000ull); }
/* FPProcessNaNs: sNaN first (op order), then qNaN (op order) */
RT_INLINE int nan2_f(float a, float b, float *r) {
    if (issnan_f(a)) { *r = quiet_f(a); return 1; } if (issnan_f(b)) { *r = quiet_f(b); return 1; }
    if (isnan_f(a)) { *r = a; return 1; } if (isnan_f(b)) { *r = b; return 1; } return 0;
}
RT_INLINE int nan2_d(double a, double b, double *r) {
    if (issnan_d(a)) { *r = quiet_d(a); return 1; } if (issnan_d(b)) { *r = quiet_d(b); return 1; }
    if (isnan_d(a)) { *r = a; return 1; } if (isnan_d(b)) { *r = b; return 1; } return 0;
}
RT_INLINE int nan3_f(float a, float b, float c, float *r) {
    if (issnan_f(a)) { *r = quiet_f(a); return 1; } if (issnan_f(b)) { *r = quiet_f(b); return 1; } if (issnan_f(c)) { *r = quiet_f(c); return 1; }
    if (isnan_f(a)) { *r = a; return 1; } if (isnan_f(b)) { *r = b; return 1; } if (isnan_f(c)) { *r = c; return 1; } return 0;
}
RT_INLINE int nan3_d(double a, double b, double c, double *r) {
    if (issnan_d(a)) { *r = quiet_d(a); return 1; } if (issnan_d(b)) { *r = quiet_d(b); return 1; } if (issnan_d(c)) { *r = quiet_d(c); return 1; }
    if (isnan_d(a)) { *r = a; return 1; } if (isnan_d(b)) { *r = b; return 1; } if (isnan_d(c)) { *r = c; return 1; } return 0;
}
/* Arm NaN rules, with the common case first: a result that is not a NaN means no operand was a NaN either, so it is
 * the answer; only a NaN result takes the out-of-line path (operand NaN propagation, else the default NaN). Same
 * results as checking the operands first, a fraction of the code (and compile time) in every translated function. */
#define DEF_FBIN(name, T, sfx, expr) \
static __attribute__((noinline, cold, unused)) T name##_##sfx##_nan(T a, T b) { T r; if (nan2_##sfx(a, b, &r)) return r; { T res = (expr); if (res != res) return sfx##_defnan(); return res; } } \
RT_INLINE T name##_##sfx(T a, T b) { T res = (expr); if (__builtin_expect(res == res, 1)) return res; return name##_##sfx##_nan(a, b); }
RT_INLINE float f_defnan(void) { return u2f(0x7fc00000u); }
RT_INLINE double d_defnan(void) { return u2d(0x7ff8000000000000ull); }
DEF_FBIN(fadd, float, f, a + b)   DEF_FBIN(fadd, double, d, a + b)
DEF_FBIN(fsub, float, f, a - b)   DEF_FBIN(fsub, double, d, a - b)
DEF_FBIN(fmul, float, f, a * b)   DEF_FBIN(fmul, double, d, a * b)
DEF_FBIN(fdiv, float, f, a / b)   DEF_FBIN(fdiv, double, d, a / b)
/* fmax/fmin: NaN propagates; -0 < +0 */
#define DEF_FMAXMIN(T, sfx, FA) \
static __attribute__((noinline, cold, unused)) T fmax_##sfx##_nan(T a, T b) { T r; nan2_##sfx(a, b, &r); return r; } \
RT_INLINE T fmax_##sfx(T a, T b) { if (__builtin_expect(a != a || b != b, 0)) return fmax_##sfx##_nan(a, b); if (a == 0 && b == 0) return signbit(a) ? b : a; return a > b ? a : b; } \
RT_INLINE T fmin_##sfx(T a, T b) { if (__builtin_expect(a != a || b != b, 0)) return fmax_##sfx##_nan(a, b); if (a == 0 && b == 0) return signbit(a) ? a : b; return a < b ? a : b; } \
RT_INLINE T fmaxnm_##sfx(T a, T b) { if (isnan_##sfx(a) && !issnan_##sfx(a) && !isnan_##sfx(b)) return b; if (isnan_##sfx(b) && !issnan_##sfx(b) && !isnan_##sfx(a)) return a; return fmax_##sfx(a, b); } \
RT_INLINE T fminnm_##sfx(T a, T b) { if (isnan_##sfx(a) && !issnan_##sfx(a) && !isnan_##sfx(b)) return b; if (isnan_##sfx(b) && !issnan_##sfx(b) && !isnan_##sfx(a)) return a; return fmin_##sfx(a, b); }
DEF_FMAXMIN(float, f, fabsf)
DEF_FMAXMIN(double, d, fabs)
RT_INLINE float fsqrt_f(float a) { if (__builtin_expect(a >= 0, 1)) return sqrtf(a); if (isnan_f(a)) return issnan_f(a) ? quiet_f(a) : a; return f_defnan(); }
RT_INLINE double fsqrt_d(double a) { if (__builtin_expect(a >= 0, 1)) return sqrt(a); if (isnan_d(a)) return issnan_d(a) ? quiet_d(a) : a; return d_defnan(); }
RT_INLINE float fneg_f(float a) { return u2f(f2u(a) ^ 0x80000000u); }
RT_INLINE double fneg_d(double a) { return u2d(d2u(a) ^ 0x8000000000000000ull); }
RT_INLINE float fabs_f(float a) { return u2f(f2u(a) & 0x7fffffffu); }
RT_INLINE double fabs_d(double a) { return u2d(d2u(a) & 0x7fffffffffffffffull); }
/* FABD = FPAbs(FPSub(a, b)): the absolute value is applied even to a NaN result */
RT_INLINE float fabd_f(float a, float b) { return fabs_f(fsub_f(a, b)); }
RT_INLINE double fabd_d(double a, double b) { return fabs_d(fsub_d(a, b)); }
RT_INLINE float fnmul_f(float a, float b) { return fneg_f(fmul_f(a, b)); }
RT_INLINE double fnmul_d(double a, double b) { return fneg_d(fmul_d(a, b)); }
/* FPMulAdd(addend, op1, op2) = addend + op1*op2, fused, Arm NaN rules */
static __attribute__((noinline, cold, unused)) float fmuladd_f_nan(float a, float n, float m) {
    int inf0 = (isinf(n) && m == 0) || (n == 0 && isinf(m));
    if (isnan_f(a) && !issnan_f(a) && inf0) return f_defnan();
    float r; if (nan3_f(a, n, m, &r)) return r;
    r = fmaf(n, m, a); return r != r ? f_defnan() : r;
}
static __attribute__((noinline, cold, unused)) double fmuladd_d_nan(double a, double n, double m) {
    int inf0 = (isinf(n) && m == 0) || (n == 0 && isinf(m));
    if (isnan_d(a) && !issnan_d(a) && inf0) return d_defnan();
    double r; if (nan3_d(a, n, m, &r)) return r;
    r = fma(n, m, a); return r != r ? d_defnan() : r;
}
/* a non-NaN fused result means no NaN operand and no inf*0: it is the answer (generated code is built with FMA
 * instructions, -march=x86-64-v3, so fmaf/fma are single instructions there) */
RT_INLINE float fmuladd_f(float a, float n, float m) { float r = fmaf(n, m, a); if (__builtin_expect(r == r, 1)) return r; return fmuladd_f_nan(a, n, m); }
RT_INLINE double fmuladd_d(double a, double n, double m) { double r = fma(n, m, a); if (__builtin_expect(r == r, 1)) return r; return fmuladd_d_nan(a, n, m); }
/* scalar forms: FMADD Rd = Ra + Rn*Rm etc. (args n, m, a as in the instruction) */
#define fmadd_f(n, m, a)  fmuladd_f((a), (n), (m))
#define fmadd_d(n, m, a)  fmuladd_d((a), (n), (m))
#define fmsub_f(n, m, a)  fmuladd_f((a), fneg_f(n), (m))
#define fmsub_d(n, m, a)  fmuladd_d((a), fneg_d(n), (m))
#define fnmadd_f(n, m, a) fmuladd_f(fneg_f(a), fneg_f(n), (m))
#define fnmadd_d(n, m, a) fmuladd_d(fneg_d(a), fneg_d(n), (m))
#define fnmsub_f(n, m, a) fmuladd_f(fneg_f(a), (n), (m))
#define fnmsub_d(n, m, a) fmuladd_d(fneg_d(a), (n), (m))

/* FCMP -> NZCV */
RT_INLINE Flags fcmp_f(float a, float b) { Flags f = {0,0,0,0}; if (a != a || b != b) { f.c = 1; f.v = 1; } else if (a == b) { f.z = 1; f.c = 1; } else if (a < b) { f.n = 1; } else { f.c = 1; } return f; }
RT_INLINE Flags fcmp_d(double a, double b) { Flags f = {0,0,0,0}; if (a != a || b != b) { f.c = 1; f.v = 1; } else if (a == b) { f.z = 1; f.c = 1; } else if (a < b) { f.n = 1; } else { f.c = 1; } return f; }

/* rounding: 0=nearest-even 1=+inf 2=-inf 3=zero 4=nearest-away */
RT_INLINE double rnd_d(double x, int m) {
    switch (m) { case 0: return nearbyint(x); case 1: return ceil(x); case 2: return floor(x); case 3: return trunc(x); default: return round(x); }
}
RT_INLINE float rnd_f(float x, int m) {
    switch (m) { case 0: return nearbyintf(x); case 1: return ceilf(x); case 2: return floorf(x); case 3: return truncf(x); default: return roundf(x); }
}
RT_INLINE float frint_f(float x, int m) { if (isnan_f(x)) return issnan_f(x) ? quiet_f(x) : x; return rnd_f(x, m); }
RT_INLINE double frint_d(double x, int m) { if (isnan_d(x)) return issnan_d(x) ? quiet_d(x) : x; return rnd_d(x, m); }
/* float -> int, saturating, NaN -> 0 (ARM semantics; C casts are UB here) */
RT_INLINE int64_t cvt_d_s64(double x, int m) { if (x != x) return 0; x = rnd_d(x, m); if (x >= 9223372036854775808.0) return INT64_MAX; if (x < -9223372036854775808.0) return INT64_MIN; return (int64_t)x; }
RT_INLINE uint64_t cvt_d_u64(double x, int m) { if (x != x) return 0; x = rnd_d(x, m); if (x >= 18446744073709551616.0) return UINT64_MAX; if (x <= 0) return 0; return (uint64_t)x; }
RT_INLINE int32_t cvt_d_s32(double x, int m) { if (x != x) return 0; x = rnd_d(x, m); if (x >= 2147483648.0) return INT32_MAX; if (x < -2147483648.0) return INT32_MIN; return (int32_t)x; }
RT_INLINE uint32_t cvt_d_u32(double x, int m) { if (x != x) return 0; x = rnd_d(x, m); if (x >= 4294967296.0) return UINT32_MAX; if (x <= 0) return 0; return (uint32_t)x; }
/* float source: widen exactly to double first (float->double is exact) */
#define cvt_f_s64(x, m) cvt_d_s64((double)(x), m)
#define cvt_f_u64(x, m) cvt_d_u64((double)(x), m)
#define cvt_f_s32(x, m) cvt_d_s32((double)(x), m)
#define cvt_f_u32(x, m) cvt_d_u32((double)(x), m)
/* fixed-point (fbits) conversions: scale by 2^fbits exactly */
RT_INLINE double ldexp_d(double x, int e) { return ldexp(x, e); }

RT_INLINE double fcvt_f_d(float a) { if (issnan_f(a)) return quiet_d((double)a); return (double)a; }
RT_INLINE float fcvt_d_f(double a) { if (issnan_d(a)) return quiet_f((float)a); return (float)a; }
/* half precision */
RT_INLINE float h2f(uint16_t h) { _Float16 x; memcpy(&x, &h, 2); return (float)x; }
RT_INLINE uint16_t f2h(float f) { _Float16 x = (_Float16)f; uint16_t h; memcpy(&h, &x, 2); return h; }
RT_INLINE uint16_t d2h(double f) { _Float16 x = (_Float16)f; uint16_t h; memcpy(&h, &x, 2); return h; }

/* FPRecipEstimate / FPRSqrtEstimate (Arm ARM pseudocode, FPCR.RMode=RN, FZ=0) */
RT_INLINE uint32_t recip_est_frac(uint32_t a /* 9 bit, 256..511 */) {
    a = a * 2 + 1; uint32_t b = (1u << 19) / a; return (b + 1) / 2; /* 256..511 */
}
RT_INLINE uint32_t rsqrt_est_frac(uint32_t a /* 9 bit 128..511 */) {
    if (a < 256) a = a * 2 + 1; else { a = (a >> 1) << 1; a = (a + 1) * 2; }
    uint32_t b = 512; while (a * (b + 1) * (b + 1) < (1u << 28)) b++;
    return (b + 1) / 2;
}
float frecpe_f(float x); double frecpe_d(double x);
float frsqrte_f(float x); double frsqrte_d(double x);
/* FPRecipStepFused / FPRSqrtStepFused: op1 is negated before NaN processing */
RT_INLINE float frecps_f(float a, float b) { float r; a = fneg_f(a); if (nan2_f(a, b, &r)) return r; if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 2.0f; return fmaf(a, b, 2.0f); }
RT_INLINE double frecps_d(double a, double b) { double r; a = fneg_d(a); if (nan2_d(a, b, &r)) return r; if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 2.0; return fma(a, b, 2.0); }
RT_INLINE float frsqrts_f(float a, float b) { float r; a = fneg_f(a); if (nan2_f(a, b, &r)) return r; if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 1.5f; return fmaf(a, b, 3.0f) * 0.5f; }
RT_INLINE double frsqrts_d(double a, double b) { double r; a = fneg_d(a); if (nan2_d(a, b, &r)) return r; if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 1.5; return fma(a, b, 3.0) * 0.5; }

/* ---------------- exclusive monitor / atomics ---------------- */
RT_INLINE uint64_t ldx(Ctx *c, uint64_t a, unsigned sz, int acq) {
    uint64_t v = 0; int mo = acq ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED;
    switch (sz) { case 1: v = __atomic_load_n((uint8_t *)HP(a), mo); break; case 2: v = __atomic_load_n((uint16_t *)HP(a), mo); break;
                  case 4: v = __atomic_load_n((uint32_t *)HP(a), mo); break; default: v = __atomic_load_n((uint64_t *)HP(a), mo); }
    c->mon_addr = a; c->mon_val = v; c->mon_size = sz; c->mon_valid = 1; return v;
}
RT_INLINE uint32_t stx(Ctx *c, uint64_t a, uint64_t v, unsigned sz, int rel) {
    if (!c->mon_valid || c->mon_addr != a || c->mon_size != sz) { c->mon_valid = 0; return 1; }
    c->mon_valid = 0; int ok; int mo = rel ? __ATOMIC_SEQ_CST : __ATOMIC_RELAXED;
    switch (sz) {
    case 1: { uint8_t e = (uint8_t)c->mon_val; ok = __atomic_compare_exchange_n((uint8_t *)HP(a), &e, (uint8_t)v, 0, mo, __ATOMIC_RELAXED); break; }
    case 2: { uint16_t e = (uint16_t)c->mon_val; ok = __atomic_compare_exchange_n((uint16_t *)HP(a), &e, (uint16_t)v, 0, mo, __ATOMIC_RELAXED); break; }
    case 4: { uint32_t e = (uint32_t)c->mon_val; ok = __atomic_compare_exchange_n((uint32_t *)HP(a), &e, (uint32_t)v, 0, mo, __ATOMIC_RELAXED); break; }
    default: { uint64_t e = (uint64_t)c->mon_val; ok = __atomic_compare_exchange_n((uint64_t *)HP(a), &e, v, 0, mo, __ATOMIC_RELAXED); break; }
    }
    return ok ? 0 : 1;
}
/* pair (ldxp/stxp) on 2x64 or 2x32 */
RT_INLINE void ldxp64(Ctx *c, uint64_t a, uint64_t *lo, uint64_t *hi, int acq) {
    u128 v = __atomic_load_n((u128 *)HP(a), acq ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED);
    *lo = (uint64_t)v; *hi = (uint64_t)(v >> 64); c->mon_addr = a; c->mon_val = v; c->mon_size = 16; c->mon_valid = 1;
}
RT_INLINE uint32_t stxp64(Ctx *c, uint64_t a, uint64_t lo, uint64_t hi, int rel) {
    if (!c->mon_valid || c->mon_addr != a || c->mon_size != 16) { c->mon_valid = 0; return 1; }
    c->mon_valid = 0; u128 e = c->mon_val, n = ((u128)hi << 64) | lo;
    return __atomic_compare_exchange_n((u128 *)HP(a), &e, n, 0, rel ? __ATOMIC_SEQ_CST : __ATOMIC_RELAXED, __ATOMIC_RELAXED) ? 0 : 1;
}
RT_INLINE void ldxp32(Ctx *c, uint64_t a, uint32_t *lo, uint32_t *hi, int acq) {
    uint64_t v = ldx(c, a, 8, acq); *lo = (uint32_t)v; *hi = (uint32_t)(v >> 32);
}
RT_INLINE uint32_t stxp32(Ctx *c, uint64_t a, uint32_t lo, uint32_t hi, int rel) { return stx(c, a, ((uint64_t)hi << 32) | lo, 8, rel); }
#define FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)

/* ---------------- NEON helpers ---------------- */
RT_INLINE V128 vzero(void) { V128 r; r.q = 0; return r; }
/* signed saturation */
RT_INLINE int64_t sat_s(int64_t x, unsigned bits) { int64_t mx = (bits == 64) ? INT64_MAX : (int64_t)((1ull << (bits - 1)) - 1); int64_t mn = -mx - 1; return x > mx ? mx : x < mn ? mn : x; }
RT_INLINE uint64_t sat_u(int64_t x, unsigned bits) { uint64_t mx = mask64(bits); return x < 0 ? 0 : (uint64_t)x > mx ? mx : (uint64_t)x; }
RT_INLINE uint64_t sat_uu(uint64_t x, unsigned bits) { uint64_t mx = mask64(bits); return x > mx ? mx : x; }
RT_INLINE int64_t  sqadd64(int64_t a, int64_t b) { int64_t r; return __builtin_add_overflow(a, b, &r) ? (b < 0 ? INT64_MIN : INT64_MAX) : r; }
RT_INLINE int64_t  sqsub64(int64_t a, int64_t b) { int64_t r; return __builtin_sub_overflow(a, b, &r) ? (b < 0 ? INT64_MAX : INT64_MIN) : r; }
RT_INLINE uint64_t uqadd64(uint64_t a, uint64_t b) { uint64_t r; return __builtin_add_overflow(a, b, &r) ? UINT64_MAX : r; }
RT_INLINE unsigned popcnt8(uint8_t x) { return (unsigned)__builtin_popcount(x); }


/* broadcast one lane to all lanes (for by-element forms) */
RT_INLINE V128 vdupl_8(V128 v, int i)  { V128 r; for (int k = 0; k < 16; k++) r.b[k] = v.b[i]; return r; }
RT_INLINE V128 vdupl_16(V128 v, int i) { V128 r; for (int k = 0; k < 8; k++) r.h[k] = v.h[i]; return r; }
RT_INLINE V128 vdupl_32(V128 v, int i) { V128 r; for (int k = 0; k < 4; k++) r.s[k] = v.s[i]; return r; }
RT_INLINE V128 vdupl_64(V128 v, int i) { V128 r; r.d[0] = r.d[1] = v.d[i]; return r; }
/* register-controlled shifts (USHL/SSHL/URSHL/SRSHL/UQSHL/SQSHL): shift = signed low byte */
RT_INLINE uint64_t vshl_u(uint64_t x, int8_t s, unsigned es) {
    x &= mask64(es);
    if (s >= 0) return s >= (int)es ? 0 : (x << s) & mask64(es);
    int n = -s; return n >= (int)es ? 0 : x >> n;
}
RT_INLINE uint64_t vshl_s(int64_t x, int8_t s, unsigned es) {
    if (s >= 0) return s >= (int)es ? 0 : ((uint64_t)x << s) & mask64(es);
    int n = -s; if (n >= (int)es) n = es - 1; return (uint64_t)(x >> n) & mask64(es);
}
RT_INLINE uint64_t vrshl_u(uint64_t x, int8_t s, unsigned es) {
    x &= mask64(es);
    if (s >= 0) return vshl_u(x, s, es);
    int n = -s; if (n > (int)es) return 0;
    return (uint64_t)((((u128)x) + ((u128)1 << (n - 1))) >> n) & mask64(es);
}
RT_INLINE uint64_t vrshl_s(int64_t x, int8_t s, unsigned es) {
    if (s >= 0) return vshl_s(x, s, es);
    int n = -s; if (n > (int)es) return 0;
    return (uint64_t)(int64_t)((((s128)x) + ((s128)1 << (n - 1))) >> n) & mask64(es);
}
RT_INLINE uint64_t vqshl_u(uint64_t x, int8_t s, unsigned es) {
    x &= mask64(es);
    if (s < 0) { int n = -s; return n >= (int)es ? 0 : x >> n; }
    if (x == 0) return 0;
    if (s >= (int)es) return mask64(es);
    u128 r = (u128)x << s; return r > mask64(es) ? mask64(es) : (uint64_t)r;
}
RT_INLINE uint64_t vqshl_s(int64_t x, int8_t s, unsigned es) {
    int64_t mx = (int64_t)(mask64(es) >> 1), mn = -mx - 1;
    if (s < 0) { int n = -s; if (n >= (int)es) n = es - 1; return (uint64_t)(x >> n) & mask64(es); }
    if (x == 0) return 0;
    if (s >= (int)es) return (uint64_t)(x < 0 ? mn : mx) & mask64(es);
    s128 r = (s128)x * ((s128)1 << s);
    if (r > mx) r = mx; if (r < mn) r = mn;
    return (uint64_t)(int64_t)r & mask64(es);
}
RT_INLINE uint64_t vqshlu_s(int64_t x, int sh, unsigned es) {
    if (x <= 0) return 0;
    u128 r = (u128)(uint64_t)x << sh; return r > mask64(es) ? mask64(es) : (uint64_t)r;
}
RT_INLINE uint64_t vclz(uint64_t x, unsigned es) { x &= mask64(es); return x ? (uint64_t)__builtin_clzll(x) - (64 - es) : es; }
RT_INLINE uint64_t vcls(int64_t x, unsigned es) { uint64_t y = ((uint64_t)x ^ (uint64_t)(x >> 1)) & mask64(es); return vclz(y, es) - 1; }
RT_INLINE uint8_t pmul8(uint8_t a, uint8_t b) { uint8_t r = 0; for (int i = 0; i < 8; i++) if (b >> i & 1) r ^= (uint8_t)(a << i); return r; }

/* AES helpers */
void aes_sub_shift(V128 *s, int inv);   /* SubBytes+ShiftRows (or inverse) */
void aes_mix(V128 *s, int inv);         /* MixColumns (or inverse) */
V128 sha256h(V128 x, V128 y, V128 w, int part2);
V128 sha256su0(V128 d, V128 n);
V128 sha256su1(V128 d, V128 n, V128 m);
V128 sha1op(V128 x, uint32_t y, V128 w, int op);
V128 sha1su0(V128 d, V128 n, V128 m);
V128 sha1su1(V128 d, V128 n);
V128 sha512h(V128 d, V128 n, V128 m);
V128 sha512h2(V128 d, V128 n, V128 m);
V128 sha512su0(V128 d, V128 n);
V128 sha512su1(V128 d, V128 n, V128 m);
uint64_t pmull64(uint64_t a, uint64_t b, uint64_t *hi);
uint32_t crc32_upd(uint32_t crc, uint64_t v, unsigned bytes, int castagnoli);

/* diagnostics hooks: called at entry of guest functions listed in tools/hooks.txt */
int rt_fn_hook(Ctx *c, uint64_t off);
uint64_t rt_emutls(Ctx *c, uint64_t k);   /* bl __emutls_get_address fast path (arm64rec.py) */   /* non-zero: the hook answered for the function (result in x0) */
uint64_t rt_sl_translate(uint64_t p);   /* sl_pool.c: script-string text address (node + 0x14 or its external copy) */
int rt_sl_pool_hook(Ctx *c, uint64_t off);
int rt_guest_format(Ctx *c, char *out, size_t n, int fmtreg);
#endif
