/* rt.c - loader, dispatcher and helpers for recompiled AArch64 code */
#include "rt.h"
#ifndef _WIN32
#include "linux_compat.h"   /* the few Win32 calls used outside the _WIN32 blocks (native Linux build) */
#endif
#include "rt_dev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#endif
#ifdef _WIN32   /* a dev trigger file exists (output\\WZM\\<name>.flag) */
#define RT_FLAG_FILE(f) (GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES)
#else
#define RT_FLAG_FILE(f) (access((f), 0) == 0)
#endif

uint64_t rt_img_base;
static uint64_t rt_img_size;
static uint64_t rt_text_end = ~0ull;
uint64_t rt_img_size_get(void) { return rt_img_size; }

typedef struct { uint64_t va; void (*fn)(Ctx *); } FnEnt;
extern const FnEnt rt_fn_table[];
extern const size_t rt_fn_count;

typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; } Phdr;
typedef struct { uint64_t r_offset, r_info; int64_t r_addend; } Rela;
typedef struct { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; } Sym;
typedef struct { int64_t d_tag; uint64_t d_val; } Dyn;
/* ---------------- modules ----------------
 * Module 0 is libgame.so (rt_img_base). Further AArch64 libraries shipped in the APK (libvmpc.so, libzgslppm.so) are
 * translated the same way into their own tables (rt_fn_table_m<N>) and loaded at their own bases. */
typedef struct {
    const char *soname; uint64_t base, size; Sym *symtab; const char *strtab; uint32_t nsyms;
    const FnEnt *tab; size_t ntab; int loaded; uint64_t init[256]; size_t ninit;
} Module;
#define RT_MAX_MODS 4
uint64_t rt_mod_base[RT_MAX_MODS];
static Module mods[RT_MAX_MODS];
extern const FnEnt rt_fn_table_m1[] __attribute__((weak)); extern const size_t rt_fn_count_m1 __attribute__((weak));
extern const FnEnt rt_fn_table_m2[] __attribute__((weak)); extern const size_t rt_fn_count_m2 __attribute__((weak));
static const char *const mod_sonames[RT_MAX_MODS] = { "libgame.so", "libzgslppm.so", "libvmpc.so", NULL };
typedef struct { const char *name; void (*fn)(Ctx *); } ImpEnt;
extern const ImpEnt rt_imp_table[];
extern const size_t rt_imp_count;

/* ---------------- diagnostics ---------------- */
static __attribute__((noreturn)) void rt_die(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[rt] fatal: "); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n");
    va_end(ap); fflush(stderr); abort();
}
void rt_trap(Ctx *c, uint64_t at, const char *what) {
    rt_die("unsupported instruction at guest 0x%llx: %s (lr=0x%llx)", (unsigned long long)(at - rt_img_base), what,
           (unsigned long long)(c->x[30] - rt_img_base));
}
void rt_brk(Ctx *c, uint64_t at, uint32_t imm) {
    rt_die("guest brk #0x%x at 0x%llx (guest assert/abort), lr=0x%llx", imm, (unsigned long long)(at - rt_img_base),
           (unsigned long long)(c->x[30] - rt_img_base));
}
void rt_indirect_jump_miss(Ctx *c, uint64_t at, uint64_t target) {
    (void)c; rt_die("indirect jump at 0x%llx to unknown target 0x%llx", (unsigned long long)(at - rt_img_base), (unsigned long long)target);
}

/* ---------------- host thunks (imports and host callbacks) ----------------
 * Each import / host function gets a unique fake address inside a reserved
 * block. Guest code may store and call these addresses like real pointers. */
#define RT_MAX_THUNKS 65536
static uint8_t rt_thunk_area[RT_MAX_THUNKS * 4] __attribute__((aligned(16)));
static void (*rt_thunk_fn[RT_MAX_THUNKS])(Ctx *);
static const char *rt_thunk_name[RT_MAX_THUNKS];
static int rt_thunk_n;
static void *rt_thunk_user[RT_MAX_THUNKS];
static __thread void *rt_cur_user;
static __thread const char *rt_cur_thunk;
static volatile int rt_thunk_lock;
static void tl_lock(void) { while (__atomic_exchange_n(&rt_thunk_lock, 1, __ATOMIC_ACQUIRE)) { } }
static void tl_unlock(void) { __atomic_store_n(&rt_thunk_lock, 0, __ATOMIC_RELEASE); }
/* a thunk with its own user pointer (always a new slot): one handler can serve many host functions */
uint64_t rt_register_thunk_user(const char *name, void (*fn)(Ctx *), void *user) {
    tl_lock();
    int n = rt_thunk_n;
    if (n >= RT_MAX_THUNKS) { tl_unlock(); rt_die("too many thunks"); }
    rt_thunk_fn[n] = fn; rt_thunk_name[n] = name; rt_thunk_user[n] = user;
    __atomic_store_n(&rt_thunk_n, n + 1, __ATOMIC_RELEASE);
    tl_unlock();
    return (uint64_t)(uintptr_t)&rt_thunk_area[4 * n];
}
void *rt_current_thunk_user(void) { return rt_cur_user; }

uint64_t rt_register_thunk(const char *name, void (*fn)(Ctx *)) {
    tl_lock();
    int n = rt_thunk_n;
    for (int i = 0; i < n; i++) if (rt_thunk_fn[i] == fn && rt_thunk_name[i] == name && !rt_thunk_user[i]) { tl_unlock(); return (uint64_t)(uintptr_t)&rt_thunk_area[i * 4]; }
    if (n >= RT_MAX_THUNKS) { tl_unlock(); rt_die("too many thunks"); }
    rt_thunk_fn[n] = fn; rt_thunk_name[n] = name; rt_thunk_user[n] = NULL;
    __atomic_store_n(&rt_thunk_n, n + 1, __ATOMIC_RELEASE);   /* publish after the slot is filled */
    tl_unlock();
    return (uint64_t)(uintptr_t)&rt_thunk_area[4 * n];
}

extern const ImpEnt rt_imp_table_m1[] __attribute__((weak)); extern const size_t rt_imp_count_m1 __attribute__((weak));
extern const ImpEnt rt_imp_table_m2[] __attribute__((weak)); extern const size_t rt_imp_count_m2 __attribute__((weak));
static void (*rt_lookup_import(const char *name))(Ctx *) {
    /* libgame.so's imports, then those of the extra modules: one host shim per name, whichever table lists it */
    const ImpEnt *tabs[3] = { rt_imp_table, rt_imp_table_m1, rt_imp_table_m2 };
    size_t counts[3] = { rt_imp_count, &rt_imp_count_m1 ? rt_imp_count_m1 : 0, &rt_imp_count_m2 ? rt_imp_count_m2 : 0 };
    for (int t = 0; t < 3; t++)
        for (size_t i = 0; tabs[t] && i < counts[t]; i++)
            if (tabs[t][i].name && tabs[t][i].fn && !strcmp(tabs[t][i].name, name)) return tabs[t][i].fn;
    return NULL;
}

/* import profile (WZM_PROFILE=1): time spent inside each host shim, summed over all threads. Shows whether a
 * thread that looks busy is really waiting in the OS (file opens, reads, sleeps, waits). */
#define RT_IMP_PROF_MAX RT_MAX_THUNKS
static int64_t rt_imp_ns[RT_IMP_PROF_MAX], rt_imp_calls[RT_IMP_PROF_MAX]; static int rt_imp_prof_on;
static int64_t rt_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
void rt_imp_prof_init(void) {   /* timing every import call costs two clock reads per call (memcpy, strlen, math...):
                                  * only with WZM_PROFILE=2 or WZM_PROFILE_IMPORTS=1; WZM_PROFILE=1 keeps the thread sampling */
    const char *e = getenv("WZM_PROFILE"), *i = getenv("WZM_PROFILE_IMPORTS");
    rt_imp_prof_on = (e && !strcmp(e, "2")) || (i && *i && strcmp(i, "0"));
}
void rt_imp_prof_report(void) {
    if (!rt_imp_prof_on) return;
    int n = __atomic_load_n(&rt_thunk_n, __ATOMIC_ACQUIRE); if (n > RT_IMP_PROF_MAX) n = RT_IMP_PROF_MAX;
    int top[16]; int nt = 0;
    for (int i = 0; i < n; i++) {   /* keep the 16 largest, sorted (top[] is only read where it was written) */
        if (!rt_imp_ns[i]) continue;
        int k;
        if (nt < 16) k = nt++;
        else { if (rt_imp_ns[i] <= rt_imp_ns[top[15]]) continue; k = 15; }
        top[k] = i; while (k > 0 && rt_imp_ns[top[k]] > rt_imp_ns[top[k - 1]]) { int t = top[k]; top[k] = top[k - 1]; top[k - 1] = t; k--; }
    }
    char b[2000]; int o = 0;
    for (int k = 0; k < nt && o < (int)sizeof b - 100; k++) { int i = top[k];
        o += snprintf(b + o, sizeof b - o, " %s %.1fs/%lld", rt_thunk_name[i] ? rt_thunk_name[i] : "?", rt_imp_ns[i] / 1e9, (long long)rt_imp_calls[i]); }
    fprintf(stderr, "[profile] time inside imports (all threads, since start):%s\n", b);
}
/* ---------------- dispatcher ---------------- */
/* page index over the sorted function table: entries [idx[p], idx[p+1]) start in 4 KB page p. Turns the ~18-step
 * binary search of every indirect call (virtual calls, function pointers, rt_call) into a few steps within a page.
 * Built once on first use; a racing second builder just discards its copy. */
static uint32_t *volatile rt_fn_pidx; static size_t rt_fn_npages;
static uint32_t *rt_fn_page_index(void) {
    uint32_t *ix = rt_fn_pidx; if (ix) return ix;
    if (!rt_fn_count) return NULL;
    size_t np = (size_t)(rt_fn_table[rt_fn_count - 1].va >> 12) + 2;
    ix = malloc(np * sizeof *ix); if (!ix) return NULL;
    size_t k = 0;
    for (size_t pg = 0; pg < np; pg++) { while (k < rt_fn_count && rt_fn_table[k].va < ((uint64_t)pg << 12)) k++; ix[pg] = (uint32_t)k; }
    rt_fn_npages = np;
    uint32_t *expect = NULL;
    if (!__atomic_compare_exchange_n(&rt_fn_pidx, &expect, ix, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { free(ix); return expect; }
    return ix;
}
static void (*rt_find_fn(uint64_t va))(Ctx *) {
    uint32_t *ix = rt_fn_page_index(); size_t pg = (size_t)(va >> 12);
    if (ix && pg + 1 < rt_fn_npages) {
        size_t lo = ix[pg], hi = ix[pg + 1];
        while (lo < hi) { size_t mid = (lo + hi) / 2; if (rt_fn_table[mid].va < va) lo = mid + 1; else hi = mid; }
        return (lo < rt_fn_count && rt_fn_table[lo].va == va) ? rt_fn_table[lo].fn : NULL;
    }
    size_t lo = 0, hi = rt_fn_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (rt_fn_table[mid].va < va) lo = mid + 1; else hi = mid;
    }
    if (lo < rt_fn_count && rt_fn_table[lo].va == va) return rt_fn_table[lo].fn;
    return NULL;
}

/* A call to an address that is neither recompiled code nor a host thunk: usually machine code the game
 * wrote into memory at run time, or a pointer into a system library it located by itself. Describe it
 * (who made that memory, its first instruction words) so the cause can be found from the log.
 * WZM_UNKNOWN_CALL=skip returns 0 to the caller instead of stopping. */
const char *rt_describe_addr(uint64_t a);   /* shims_io.c: which mmap / allocation this lies in */
static void rt_unknown_call(Ctx *c, uint64_t target) {
    unsigned long long lr = c->x[30] - rt_img_base;
    fprintf(stderr, "[rt] call to unknown address %#llx (lr=0x%llx) %s\n", (unsigned long long)target, lr, rt_describe_addr(target));
    int readable = 0;
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery((void *)(uintptr_t)(target & ~3ull), &mi, sizeof mi)) {
        readable = mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
        fprintf(stderr, "[rt]   memory: state %#lx protect %#lx, region base %p size %#llx, allocation base %p\n", (unsigned long)mi.State,
                (unsigned long)mi.Protect, mi.BaseAddress, (unsigned long long)mi.RegionSize, mi.AllocationBase);
    }
#else
    readable = getenv("WZM_DUMP_UNSAFE") != NULL;
#endif
    if (readable && !(target & 3)) {
        fprintf(stderr, "[rt]   first words:");
        for (int i = 0; i < 8; i++) fprintf(stderr, " %08x", ld32(target + 4 * i));
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[rt]   x0=%#llx x1=%#llx x2=%#llx x8=%#llx x16=%#llx x17=%#llx\n", (unsigned long long)c->x[0], (unsigned long long)c->x[1],
            (unsigned long long)c->x[2], (unsigned long long)c->x[8], (unsigned long long)c->x[16], (unsigned long long)c->x[17]);
    const char *m = getenv("WZM_UNKNOWN_CALL");
    if (m && !strcmp(m, "skip")) { c->x[0] = 0; c->v[0] = vzero(); return; }
    rt_die("call to unknown address %#llx (lr=0x%llx)", (unsigned long long)target, lr);
}
/* A jump or call into the game's code at an address the translator did not make an entry point (typically a
 * jump-table target it could not resolve statically). The address is appended to missing_entries.txt; the next
 * build adds it (builder.py -> known_entries.txt -> translator). WZM_UNKNOWN_CALL=skip keeps the run going. */
uint64_t rt_load_extra(Ctx *c, const char *soname);
uint64_t rt_module_export(int id, const char *name);
/* DRM defeat: when the engine calls into the protector (via the resolver below) we take a setjmp here; if the
 * protector then calls exit() we longjmp back and return 0 to the engine, so its anti-tamper call "passes". */
__thread void *rt_prot_jb[32];
__thread void *rt_zone_jb[32];
__thread volatile int rt_zone_active;   /* set while a survivable zone load runs; crash_veh longjmps here on an arena fault */
__thread int rt_prot_active = 0;
__thread int rt_prot_idx = -1; __thread uint64_t rt_prot_site = 0; __thread int rt_prot_streamops = 0;
const char *rt_cur_thread_name(void);
static void rt_missing_entry(Ctx *c, uint64_t target) {
    static uint64_t seen[256]; static int nseen; static volatile int lk;
    uint64_t off = target - rt_img_base; int fresh = 1;
    /* 0xee48000..0xee485c0: the protector's resolver, shipped in the file. It dlopen()s libzgslppm.so (packaged in
     * the APK) and jumps to the export named in its table at +0x200 (8-byte slots, index in x14). */
    if (off >= rt_text_end || (off >= 0xee48000 && off < 0xee485c0)) {
        /* not code in the file: the protector's run-time area right after the image. Its stubs
         * ("mov x14, #index; adrp x15, <end of image>; br x15") route protected functions through it. */
        static uint32_t said[4]; uint64_t idx = c->x[14];
        /* do what the resolver does: dlopen("libzgslppm.so", RTLD_NOW | RTLD_GLOBAL), dlsym(the name for this index),
         * remember it, and continue in that function with every register as the caller left it (a tail jump) */
        static uint64_t resolved[120]; static pthread_mutex_t res_mu = PTHREAD_MUTEX_INITIALIZER;
        if (idx < 120 && (off >= 0xee48000 && off < 0xee485c0)) {
            /* WZM_PROT_SKIP="9,.." : return 0 for these anti-tamper functions without running the protector's
             * virtualized code (sanctioned bypass). Used for ones whose VM mis-executes under recompilation. */
            static int skip_done; static uint64_t skip_mask;
            if (!skip_done) { skip_done = 1; const char *e = getenv("WZM_PROT_SKIP");
                for (; e && *e; ) { char *end; unsigned long v = strtoul(e, &end, 0); if (end == e) break; if (v < 64) skip_mask |= 1ull << v; e = (*end == ',') ? end + 1 : end; } }
            if (idx < 64 && (skip_mask & (1ull << idx))) {
                static uint32_t said2[2];
                if (!(said2[idx / 32] & (1u << (idx % 32)))) { said2[idx / 32] |= 1u << (idx % 32);
                    fprintf(stderr, "[drm] protected function #%llu skipped (WZM_PROT_SKIP) -> returning 0\n", (unsigned long long)idx); }
                c->x[0] = 0; c->v[0] = vzero(); return;
            }
            uint64_t t = __atomic_load_n(&resolved[idx], __ATOMIC_ACQUIRE);
            if (!t) {
                pthread_mutex_lock(&res_mu);
                if (!(t = resolved[idx])) {
                    char name[9]; memcpy(name, (const char *)HP(rt_img_base + 0xee48200 + idx * 8), 8); name[8] = 0;
                    if (rt_load_extra(c, "libzgslppm.so")) t = rt_module_export(1, name);
                    fprintf(stderr, "[enc] protected function #%llu = libzgslppm.so!%s -> %s\n", (unsigned long long)idx, name, t ? "resolved" : "NOT FOUND");
                    if (t) __atomic_store_n(&resolved[idx], t, __ATOMIC_RELEASE);
                }
                pthread_mutex_unlock(&res_mu);
            }
            if (t) {
                if (getenv("WZM_NO_EXIT")) {
                    void *prev_jb[32]; int prev_active = rt_prot_active;
                    if (prev_active) memcpy(prev_jb, rt_prot_jb, sizeof prev_jb);
                    Ctx saved = *c;
                    /* Snapshot the libgame memory-scope subsystem (its scope-stack pointers live in
                     * [0xe053000, 0xe05d000)). When the protector aborts via longjmp below, any scope the
                     * protector pushed through libgame has its matching pop skipped by the unwind, so the
                     * scope-stack pointers drift; later scope-enters then read garbage cookies (Havok/float
                     * bytes from beyond the array) and crash during mp_frontend_mgl. Restoring this region on
                     * abort undoes exactly the aborted call's scope changes (nothing it did should persist). */
                    enum { SCOPE_OFF = 0xe053000, SCOPE_LEN = 0xa000, STAT_LEN = 0x400, NODETAB_LEN = 0x80 };
                    static int scope_restore = -1; if (scope_restore < 0) scope_restore = getenv("WZM_SCOPE_RESTORE") ? 1 : 0;
                    uint8_t sb[SCOPE_LEN]; uint8_t stat_sb[STAT_LEN]; uint64_t stat_root = 0;
                    uint8_t nodetab_sb[NODETAB_LEN]; static __thread uint8_t node_sb[16][0x6020]; uint64_t node_sv[16] = {0};
                    if (scope_restore) {
                        memcpy(sb, HP(rt_img_base + SCOPE_OFF), SCOPE_LEN);
                        /* The real arena bump pointer and bookkeeping live in the stat-root struct on the heap
                         * (stat_root[0x100] = bump), NOT in the image region above. The protector's calls bump-
                         * allocate from this arena; its longjmp skips their frees, so the arena overflows past its
                         * end into an adjacent read-only Havok mmap -> later scope reads get tagfile bytes. Snapshot
                         * the arena bookkeeping and restore it on abort to undo the protector's net allocations. */
                        stat_root = ld64(rt_img_base + 0x56613a8);
                        if (stat_root > 0x10000 && !IsBadReadPtr((void*)(uintptr_t)stat_root, STAT_LEN)) memcpy(stat_sb, HP(stat_root), STAT_LEN);
                        else stat_root = 0;
                        memcpy(nodetab_sb, HP(rt_img_base + 0xbf3b1d8), NODETAB_LEN);       /* 16 category node pointers */
                        for (int ni = 0; ni < 16; ni++) { uint64_t nd = ld64(rt_img_base + 0xbf3b1d8 + ni * 8);
                            node_sv[ni] = nd;
                            if (nd > 0x10000 && !IsBadReadPtr((void*)(uintptr_t)nd, 0x6020) && !IsBadWritePtr((void*)(uintptr_t)nd, 0x20)) memcpy(node_sb[ni], HP(nd), 0x6020);
                            else node_sv[ni] = 0; }
                    }
                    /* DIAGNOSTIC: which protected fn corrupts the scope cookie? (WZM_SCOPEDIAG) */
                    static int scopediag = -1; if (scopediag < 0) scopediag = getenv("WZM_SCOPEDIAG") ? 1 : 0;
                    uint64_t base_before = 0, ck_before = 0;
                    if (scopediag) { base_before = ld64(rt_img_base + 0xe0568f8);
                        uint64_t pp = ld64(rt_img_base + 0xe053ac0);
                        if (pp > 0x10000 && !IsBadReadPtr((void*)(uintptr_t)pp, 8)) ck_before = ld64(pp); }
                    int prev_idx = rt_prot_idx; uint64_t prev_site = rt_prot_site; int prev_ops = rt_prot_streamops;
                    rt_prot_idx = (int)idx; rt_prot_site = saved.x[30] - rt_img_base; rt_prot_streamops = 0;
                    int jv_ = RT_SETJMP(rt_prot_jb);
                    if (jv_ == 0) {
                        rt_prot_active = 1;
                        rt_call(c, t);
                    } else {
                        *c = saved; c->x[0] = 0; c->v[0] = vzero();
                        if (scope_restore) { memcpy(HP(rt_img_base + SCOPE_OFF), sb, SCOPE_LEN);
                            if (stat_root && !IsBadWritePtr((void*)(uintptr_t)stat_root, STAT_LEN)) memcpy(HP(stat_root), stat_sb, STAT_LEN);
                            memcpy(HP(rt_img_base + 0xbf3b1d8), nodetab_sb, NODETAB_LEN);
                            for (int ni = 0; ni < 16; ni++) if (node_sv[ni] && !IsBadWritePtr((void*)(uintptr_t)node_sv[ni], 0x6020)) memcpy(HP(node_sv[ni]), node_sb[ni], 0x6020); }   /* undo leaked arena allocations */
                        if (jv_ == 2) fprintf(stderr, "[drm] an anti-tamper check faulted -> aborted its call (scope state restored), returning 0 to the engine\n");
                        else fprintf(stderr, "[drm] protector tried to exit -> aborted its call (scope state restored), returning 0 to the engine\n");
                    }
                    if (scopediag) { static int dn = 0; if (dn < 100) {
                        uint64_t base_after = ld64(rt_img_base + 0xe0568f8), ck_after = 0;
                        uint64_t pp = ld64(rt_img_base + 0xe053ac0);
                        if (pp > 0x10000 && !IsBadReadPtr((void*)(uintptr_t)pp, 8)) ck_after = ld64(pp);
                        int bad = (ck_after >= 0x2000000000ull && ck_after <= 0xFFFFFFFFFFFFFFFCull);
                        if (base_after != base_before || ck_before != ck_after || bad) { dn++;
                            fprintf(stderr, "[scopediag] prot#%llu base %#llx->%#llx cookie[ac0] %#llx->%#llx%s\n",
                                (unsigned long long)idx, (unsigned long long)base_before, (unsigned long long)base_after,
                                (unsigned long long)ck_before, (unsigned long long)ck_after, bad ? "  *** BAD ***" : ""); fflush(stderr); } } }
                    if (jv_ != 0 || rt_prot_streamops) { static int n = 0; if (n < 40) { n++;
                        fprintf(stderr, "[loaddiag] wrapped call #%d from %#llx on thread %s: %s, %d zone-stream ops ran inside it\n", rt_prot_idx,
                            (unsigned long long)rt_prot_site, rt_cur_thread_name(), jv_ ? "ABORTED" : "returned", rt_prot_streamops); fflush(stderr); } }
                    rt_prot_idx = prev_idx; rt_prot_site = prev_site; rt_prot_streamops = prev_ops;
                    rt_prot_active = prev_active;
                    if (prev_active) memcpy(rt_prot_jb, prev_jb, sizeof prev_jb);
                    return;
                }
                rt_call(c, t); return;
            }
        }
        int first = idx < 128 && !(said[idx / 32] & (1u << (idx % 32)));
        if (idx < 128) said[idx / 32] |= 1u << (idx % 32);
        if (first || idx >= 128)
            fprintf(stderr, "[enc] protected function #%llu (libzgslppm.so export \"%.8s\") called through the protector's resolver (0x%llx), lr=0x%llx%s\n",
                    (unsigned long long)idx, idx < 120 ? (const char *)HP(rt_img_base + 0xee48200 + idx * 8) : "?",
                    (unsigned long long)off, (unsigned long long)(c->x[30] - rt_img_base),
                    getenv("WZM_UNKNOWN_CALL") ? " -> returning 0" : "");
        const char *m = getenv("WZM_UNKNOWN_CALL");
        if (m && !strcmp(m, "skip")) { c->x[0] = 0; c->v[0] = vzero(); return; }
        rt_die("protected function #%llu needs the protector's run-time code, which is not part of the file", (unsigned long long)idx);
    }
    /* FORGE code cave hook at 0xc5c7c0: Sprite::create wrapper -> forward to 0x2842390 */
    if (off == 0xc5c7c0) {
        rt_call(c, IMG(0x2842390));
        return;
    }
    /* LuaJIT lj_vm_modi(int32_t a, int32_t b) at 0x2383fe4 (floor modulo) */
    if (off == 0x2383fe4) {
        int32_t a = (int32_t)c->x[0], b = (int32_t)c->x[1];
        int32_t r = b ? (a % b) : 0;
        if (r != 0 && ((a ^ b) < 0)) r += b;
        c->x[0] = (uint32_t)r;
        return;
    }
    /* LuaJIT VM GC-step helper at 0x2383ed8 (called when allocating Lua objects in heavy scenes/chapters) */
    if (off == 0x2383ed8) {
        uint64_t x1 = c->x[19] + c->x[28];
        uint64_t sv_x27 = c->x[30];
        st64(c->x[23] + 0x20, c->x[19]);
        st64(c->x[23] + 0x28, x1);
        st64(c->sp + 0xa8, c->x[21]);
        c->x[0] = c->x[23];
        rt_call(c, IMG(0x23853b0));
        c->x[19] = ld64(c->x[23] + 0x20);
        c->x[1]  = ld64(c->x[23] + 0x28);
        c->x[2]  = ld64(c->x[19] - 0x10) & 0x7fffffffffffULL;
        c->x[28] = c->x[1] - c->x[19];
        c->x[27] = sv_x27;
        c->x[30] = sv_x27;
        return;
    }
    /* FORGE code cave hook at 0x387c488: check 0x1f47544(x0); if nz return 0; else sub sp,#0x70; b 0x1f457f4 */
    if (off == 0x387c488) {
        uint64_t sv_x0 = c->x[0];
        rt_call(c, IMG(0x1f47544));
        if ((uint32_t)c->x[0] != 0) { c->x[0] = 0; return; }
        c->x[0] = sv_x0;
        c->sp -= 0x70;
        rt_call(c, IMG(0x1f457f4));
        return;
    }
    /* FORGE code cave hook at 0x387cd60 */
    if (off == 0x387cd60) {
        c->x[0] = ld64(c->x[24]);
        rt_call(c, IMG(0x1cfcd30));
        if (c->x[0] & 1) {
            c->x[8] = ld64(c->x[24]);
            rt_call(c, IMG(0x16072b0));
        } else {
            rt_call(c, IMG(0x16073f0));
        }
        return;
    }
    /* FORGE code cave hook at 0x387cd80 */
    if (off == 0x387cd80) {
        if ((int32_t)c->x[22] != -1) {
            rt_call(c, IMG(0x1d01474));
        } else {
            c->x[0] = ld64(c->x[21]);
            rt_call(c, IMG(0x1cfcd30));
            rt_call(c, IMG(0x1d0145c));
        }
        return;
    }
    /* FORGE code cave hook at 0x387cf20: return (ld64(x0 + 0x48) != 0) */
    if (off == 0x387cf20) {
        c->x[0] = (c->x[0] && ld64(c->x[0] + 0x48) != 0) ? 1 : 0;
        return;
    }
    /* FORGE code cave hook at 0x387c2f0: strb w9,[x0,#0x82]; ldr x8,[x1,#8]; ldr w8,[x8,#0x438]; str w8,[x23,#0xa8]; b 0x1d27ee0 */
    if (off == 0x387c2f0) {
        st8(c->x[0] + 0x82, (uint8_t)c->x[9]);
        uint64_t x8 = ld64(c->x[1] + 8);
        uint32_t w8 = ld32(x8 + 0x438);
        st32(c->x[23] + 0xa8, w8);
        c->x[8] = w8;
        rt_call(c, IMG(0x1d27ee0));
        return;
    }
    /* PLT stub at 0xc4dfc0 -> __android_log_print (called from battle code at 0x2673564) */
    if (off == 0xc4dfc0) {
        c->x[0] = 0;
        return;
    }
    /* FORGE code cave hook at 0x387ce60: ldr x8,[x19,#0x448]; ldr w9,[x19,#0x438]; str w9,[x8]; strb wzr,[x19,#0x431]; b 0x17221b0 */
    if (off == 0x387ce60) {
        uint64_t x8 = ld64(c->x[19] + 0x448);
        uint32_t w9 = ld32(c->x[19] + 0x438);
        if (x8) st32(x8, w9);
        st8(c->x[19] + 0x431, 0);
        c->x[8] = x8; c->x[9] = w9;
        rt_call(c, IMG(0x17221b0));
        return;
    }
    /* FORGE code cave hook at 0x387ce80: if (ld64(x0+0x468)==0) ret else { stp/sub sp; b 0x17e7cf4 } */
    if (off == 0x387ce80) {
        uint64_t x8 = c->x[0] ? ld64(c->x[0] + 0x468) : 0;
        c->x[8] = x8;
        if (!x8) { c->x[0] = 0; return; }
        c->sp -= 0x20;
        st64(c->sp, c->x[19]);
        rt_call(c, IMG(0x17e7cf4));
        return;
    }
    /* FORGE code cave hook at 0x387cd40 */
    if (off == 0x387cd40) {
        c->x[19] = c->x[0];
        rt_call(c, IMG(0x1d00274));
        c->x[24] = ld64(c->x[0]);
        c->x[25] = ld64(c->x[0] + 8);
        c->x[0] = c->x[19];
        rt_call(c, IMG(0x1607250));
        return;
    }
    /* FORGE code cave hook at 0x387c500: curl_easy_setopt(curl, opt, val) with ForgeBridge URL redirect */
    if (off == 0x387c500) {
        if (c->x[1] == 10002 && c->x[2]) {
            static __thread char forge_url_buf[1024];
            const char *u = (const char *)(uintptr_t)c->x[2];
            fprintf(stderr, "[forge-curl] CURLOPT_URL: %s\n", u);
            if (strstr(u, "api.saoab-") || strstr(u, "wfs.games") || strstr(u, "manifestenc")) {
                const char *p = strstr(u, "://");
                const char *path = p ? strchr(p + 3, '/') : NULL;
                int port = getenv("FORGE_BRIDGE_PORT") ? atoi(getenv("FORGE_BRIDGE_PORT")) : 28080;
                snprintf(forge_url_buf, sizeof forge_url_buf, "http://127.0.0.1:%d%s", port, path ? path : "/");
                c->x[2] = (uint64_t)(uintptr_t)forge_url_buf;
                fprintf(stderr, "[forge-curl]   -> redirected to %s\n", forge_url_buf);
            }
        }
        rt_call(c, IMG(0x23a5f20));
        return;
    }
    while (__atomic_exchange_n(&lk, 1, __ATOMIC_ACQUIRE)) { }
    for (int i = 0; i < nseen; i++) if (seen[i] == off) fresh = 0;
    if (fresh && nseen < 256) seen[nseen++] = off;
    if (fresh) { FILE *f = fopen("missing_entries.txt", "a"); if (f) { fprintf(f, "%llx\n", (unsigned long long)off); fclose(f); } }
    __atomic_store_n(&lk, 0, __ATOMIC_RELEASE);
    fprintf(stderr, "[rt] call to guest 0x%llx which is not a known function entry (lr=0x%llx)%s\n", (unsigned long long)off,
            (unsigned long long)(c->x[30] - rt_img_base), fresh ? ": recorded in missing_entries.txt for the next build" : "");
    const char *m = getenv("WZM_UNKNOWN_CALL");
    if (m && !strcmp(m, "skip")) { c->x[0] = 0; c->v[0] = vzero(); return; }
    rt_die("call to guest 0x%llx which is not a known function entry", (unsigned long long)off);
}
static void (*mod_find_fn(const Module *m, uint64_t va))(Ctx *) {
    size_t lo = 0, hi = m->ntab;
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (m->tab[mid].va < va) lo = mid + 1; else hi = mid; }
    return lo < m->ntab && m->tab[lo].va == va ? m->tab[lo].fn : NULL;
}
/* diagnostic: describe the caller's module+offset (guest lr), and whether it is the protector (module 1) */
const char *rt_caller_desc(Ctx *c) {
    static __thread char buf[72];
    uint64_t lr = c->x[30];
    if (lr >= rt_img_base && lr < rt_img_base + rt_img_size) { snprintf(buf, sizeof buf, "libgame.so+0x%llx", (unsigned long long)(lr - rt_img_base)); return buf; }
    for (int i = 1; i < RT_MAX_MODS; i++)
        if (mods[i].loaded && lr >= mods[i].base && lr < mods[i].base + mods[i].size) {
            snprintf(buf, sizeof buf, "%s+0x%llx", mods[i].soname, (unsigned long long)(lr - mods[i].base)); return buf;
        }
    snprintf(buf, sizeof buf, "lr=%#llx", (unsigned long long)lr); return buf;
}
int rt_caller_is_protector(Ctx *c) {
    uint64_t lr = c->x[30];
    return mods[1].loaded && lr >= mods[1].base && lr < mods[1].base + mods[1].size;
}
/* diagnostic: print which module/offset the caller (guest lr) is in, so a decision site can be located statically */
void rt_report_caller(Ctx *c, const char *what) {
    uint64_t lr = c->x[30];
    if (lr >= rt_img_base && lr < rt_img_base + rt_img_size)
        fprintf(stderr, "[who] %s called from libgame.so+0x%llx\n", what, (unsigned long long)(lr - rt_img_base));
    else {
        for (int i = 1; i < RT_MAX_MODS; i++)
            if (mods[i].loaded && lr >= mods[i].base && lr < mods[i].base + mods[i].size) {
                fprintf(stderr, "[who] %s called from %s+0x%llx\n", what, mods[i].soname, (unsigned long long)(lr - mods[i].base));
                return;
            }
        fprintf(stderr, "[who] %s called from lr=%#llx (outside known modules)\n", what, (unsigned long long)lr);
    }
}
/* WZM_VERIFY_CALLSETS=1 translation: after a call with a reduced register sync, every register the caller keeps in
 * host locals is compared with the guest state; a difference means the call-set analysis was wrong for that call. */
void rt_callset_bad(Ctx *c, uint64_t at, int reg) {
    static uint64_t seen[256]; static int nseen; static volatile int lk;
    while (__atomic_exchange_n(&lk, 1, __ATOMIC_ACQUIRE)) { }
    int fresh = 1; for (int i = 0; i < nseen; i++) if (seen[i] == (at << 8 | (unsigned)reg)) fresh = 0;
    if (fresh && nseen < 256) seen[nseen++] = at << 8 | (unsigned)reg;
    __atomic_store_n(&lk, 0, __ATOMIC_RELEASE);
    if (!fresh) return;
    fprintf(stderr, "[callset] VIOLATION: the call at 0x%llx changed %s%d (callee outside its call set)\n",
            (unsigned long long)(at - rt_img_base), reg >= 32 ? "v" : "x", reg >= 32 ? reg - 32 : reg);
    fflush(stderr); (void)c;
}
static __thread struct { uint64_t t; void (*fn)(Ctx *); } rt_call_cache[1024];   /* indirect-call targets seen by this thread */
/* [callfast] (2026-12-12): the cache hit is a compare and a jump. With the slow path in the same function the compiler
 * set up its whole frame (8 pushes, 0x88 bytes) before the compare, on every indirect call. */
static __attribute__((noinline)) void rt_call_slow(Ctx *c, uint64_t target, unsigned ci);
void rt_call(Ctx *c, uint64_t target) {
    unsigned ci = (unsigned)(target >> 2) & 1023;
    if (__builtin_expect(rt_call_cache[ci].t == target, 1)) { rt_call_cache[ci].fn(c); return; }
    rt_call_slow(c, target, ci);
}
static __attribute__((noinline)) void rt_call_slow(Ctx *c, uint64_t target, unsigned ci) {
    if (target >= rt_img_base && target < rt_img_base + rt_img_size) {
        void (*fn)(Ctx *) = rt_find_fn(target - rt_img_base);
        if (fn) { rt_call_cache[ci].t = target; rt_call_cache[ci].fn = fn; fn(c); return; }
        rt_missing_entry(c, target);
        return;
    }
    for (int i = 1; i < RT_MAX_MODS; i++) {
        const Module *m = &mods[i];
        if (m->loaded && target >= m->base && target < m->base + m->size) {
            void (*fn)(Ctx *) = mod_find_fn(m, target - m->base);
            if (fn) { fn(c); return; }
            /* as for libgame.so: remember the address for the next build ("m<N> <hex>" in missing_entries.txt) */
            static uint64_t seen_m[256]; static int nseen_m; static volatile int lk_m; int fresh = 1;
            uint64_t off = target - m->base, key = ((uint64_t)i << 56) | off;
            while (__atomic_exchange_n(&lk_m, 1, __ATOMIC_ACQUIRE)) { }
            for (int k = 0; k < nseen_m; k++) if (seen_m[k] == key) fresh = 0;
            if (fresh && nseen_m < 256) seen_m[nseen_m++] = key;
            if (fresh) { FILE *f = fopen("missing_entries.txt", "a"); if (f) { fprintf(f, "m%d %llx\n", i, (unsigned long long)off); fclose(f); } }
            __atomic_store_n(&lk_m, 0, __ATOMIC_RELEASE);
            fprintf(stderr, "[rt] call into %s at +0x%llx, which is not a known function entry (lr=%#llx)%s\n", m->soname,
                    (unsigned long long)off, (unsigned long long)c->x[30], fresh ? ": recorded in missing_entries.txt for the next build" : "");
            const char *mm = getenv("WZM_UNKNOWN_CALL");
            if (mm && !strcmp(mm, "skip")) { c->x[0] = 0; c->v[0] = vzero(); return; }
            rt_die("call into %s at +0x%llx: not a function entry", m->soname, (unsigned long long)off);
        }
    }
    uint64_t ta = (uint64_t)(uintptr_t)rt_thunk_area;
    if (target >= ta && target < ta + sizeof rt_thunk_area) {
        size_t i = (target - ta) / 4;
        if ((target - ta) % 4 == 0 && i < (size_t)__atomic_load_n(&rt_thunk_n, __ATOMIC_ACQUIRE)) {
            rt_cur_thunk = rt_thunk_name[i]; rt_cur_user = rt_thunk_user[i];
            /* WZM_PROT_TRACE: log every import call the protector (libzgslppm) makes -- name, args, result, call site */
            static int pt = -1; if (pt < 0) pt = getenv("WZM_PROT_TRACE") ? 1 : 0;
            static volatile int ptn = 0;
            if (pt && ptn < 6000 && mods[1].loaded && c->x[30] >= mods[1].base && c->x[30] < mods[1].base + mods[1].size) {
                uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], lr = c->x[30] - mods[1].base;
                const char *nm = rt_thunk_name[i] ? rt_thunk_name[i] : "?";
                rt_thunk_fn[i](c);
                if (ptn < 6000) { ptn++;
                    char sa[48] = ""; if (a0 > 0x10000 && (!strcmp(nm, "strcmp") || !strncmp(nm, "str", 3) || strstr(nm, "open") || !strcmp(nm, "stat") || !strcmp(nm, "access") || !strcmp(nm, "dlsym") || !strcmp(nm, "__system_property_get") || !strcmp(nm, "getenv")) && !IsBadReadPtr((void *)(uintptr_t)a0, 1)) { snprintf(sa, sizeof sa, " \"%.40s\"", (const char *)(uintptr_t)a0); }
                    fprintf(stderr, "[ptrace] %s(%#llx,%#llx,%#llx)%s -> %#llx  @+%#llx %s\n", nm, (unsigned long long)a0, (unsigned long long)a1,
                            (unsigned long long)a2, sa, (unsigned long long)c->x[0], (unsigned long long)lr, rt_cur_thread_name()); }
                return;
            }
            if (rt_imp_prof_on) { int64_t t0 = rt_now_ns(); rt_thunk_fn[i](c); int64_t dt = rt_now_ns() - t0;
                __atomic_add_fetch(&rt_imp_ns[i], dt, __ATOMIC_RELAXED); __atomic_add_fetch(&rt_imp_calls[i], 1, __ATOMIC_RELAXED); return; }
            rt_thunk_fn[i](c); return;
        }
    }
    rt_unknown_call(c, target);
}

/* ---------------- ELF loader ---------------- */

/* data imports (objects, not functions) are resolved by this hook */
uint64_t (*rt_resolve_data_import)(const char *name) = NULL;
static void missing_import(Ctx *c);
static const char *rt_missing_names[4096]; static int rt_missing_n;


static uint64_t module_export(const Module *m, const char *name) {
    if (!m->loaded || !m->symtab) return 0;
    for (uint32_t i = 0; i < m->nsyms; i++)
        if (m->symtab[i].st_shndx != 0 && m->symtab[i].st_value && !strcmp(m->strtab + m->symtab[i].st_name, name)) return m->base + m->symtab[i].st_value;
    return 0;
}
uint64_t rt_find_export(const char *name) { return module_export(&mods[0], name); }
/* a symbol defined by any loaded module (libgame first), as the dynamic linker would find it */
uint64_t rt_any_export(const char *name) {
    for (int i = 0; i < RT_MAX_MODS; i++) { uint64_t v = module_export(&mods[i], name); if (v) return v; }
    return 0;
}
int rt_module_id(const char *soname) {
    const char *b = strrchr(soname, '/'); b = b ? b + 1 : soname;
    for (int i = 0; i < RT_MAX_MODS && mod_sonames[i]; i++) if (!strcmp(b, mod_sonames[i])) return i;
    return -1;
}
int rt_module_loaded(int id) { return id >= 0 && id < RT_MAX_MODS && mods[id].loaded; }
int rt_module_info(int id, uint64_t *base, uint64_t *size, const char **soname) {
    if (id < 0 || id >= RT_MAX_MODS || !mods[id].loaded) return 0;
    if (base) *base = mods[id].base; if (size) *size = mods[id].size; if (soname) *soname = mods[id].soname;
    return 1;
}
uint64_t rt_module_export(int id, const char *name) { return id >= 0 && id < RT_MAX_MODS ? module_export(&mods[id], name) : 0; }

/* number of dynamic symbols from DT_GNU_HASH (libraries without DT_HASH) */
static uint32_t gnu_hash_nsyms(const uint32_t *gh) {
    uint32_t nbuckets = gh[0], symoffset = gh[1], bloom_size = gh[2];
    const uint32_t *buckets = gh + 4 + bloom_size * 2, *chain = buckets + nbuckets;
    uint32_t last = 0;
    for (uint32_t i = 0; i < nbuckets; i++) if (buckets[i] > last) last = buckets[i];
    if (last < symoffset) return symoffset;
    while (!(chain[last - symoffset] & 1)) last++;
    return last + 1;
}

static uint64_t load_module(int id, const char *path, uint64_t *init_array, size_t *init_count, size_t init_max) {
    Module *m = &mods[id];
    FILE *f = fopen(path, "rb");
    if (!f) rt_die("cannot open %s", path);
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *file = malloc((size_t)n);
    if (fread(file, 1, (size_t)n, f) != (size_t)n) rt_die("read %s", path);
    fclose(f);
    if (memcmp(file, "\x7f" "ELF", 4) || file[4] != 2 || *(uint16_t *)(file + 0x12) != 183) rt_die("%s: not an AArch64 ELF64", path);
    uint64_t phoff = *(uint64_t *)(file + 0x20); uint16_t phnum = *(uint16_t *)(file + 0x38);
    Phdr *ph = (Phdr *)(file + phoff);
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < phnum; i++) if (ph[i].p_type == 1) {
        if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
        if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
    if (lo != 0) rt_die("%s: image does not start at vaddr 0", path);
    uint64_t size = (hi + 0xffff) & ~0xffffull;
#ifdef _WIN32
    uint8_t *base = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    uint8_t *base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) base = NULL;
#endif
    if (!base) rt_die("cannot reserve %llu bytes for %s", (unsigned long long)size, path);
    m->soname = mod_sonames[id]; m->base = (uint64_t)(uintptr_t)base; m->size = size; rt_mod_base[id] = m->base;
    if (id == 0) { rt_img_base = m->base; rt_img_size = size; rt_text_end = hi; }  /* past the last loaded byte */
    if (id == 1) { m->tab = rt_fn_table_m1; m->ntab = &rt_fn_count_m1 ? rt_fn_count_m1 : 0; }
    if (id == 2) { m->tab = rt_fn_table_m2; m->ntab = &rt_fn_count_m2 ? rt_fn_count_m2 : 0; }
    Dyn *dyn = NULL;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type == 1) memcpy(base + ph[i].p_vaddr, file + ph[i].p_offset, ph[i].p_filesz);
        if (ph[i].p_type == 2) dyn = (Dyn *)(base + ph[i].p_vaddr);
    }
    Rela *rela = NULL, *jmprel = NULL; uint64_t relasz = 0, pltrelsz = 0; Sym *symtab = NULL; const char *strtab = NULL;
    uint64_t init_arr = 0, init_arrsz = 0; uint32_t nsyms = 0; const uint32_t *gnuhash = NULL;
    for (Dyn *d = dyn; d && d->d_tag; d++) {
        switch (d->d_tag) {
        case 7: rela = (Rela *)(base + d->d_val); break;      /* DT_RELA */
        case 8: relasz = d->d_val; break;                      /* DT_RELASZ */
        case 23: jmprel = (Rela *)(base + d->d_val); break;    /* DT_JMPREL */
        case 2: pltrelsz = d->d_val; break;                    /* DT_PLTRELSZ */
        case 6: symtab = (Sym *)(base + d->d_val); break;      /* DT_SYMTAB */
        case 5: strtab = (const char *)(base + d->d_val); break; /* DT_STRTAB */
        case 25: init_arr = d->d_val; break;                   /* DT_INIT_ARRAY */
        case 27: init_arrsz = d->d_val; break;                 /* DT_INIT_ARRAYSZ */
        case 4: nsyms = ((uint32_t *)(base + d->d_val))[1]; break;   /* DT_HASH: nchain = number of symbols */
        case 0x6ffffef5: gnuhash = (const uint32_t *)(base + d->d_val); break;   /* DT_GNU_HASH */
        }
    }
    if (!nsyms && gnuhash) nsyms = gnu_hash_nsyms(gnuhash);
    m->symtab = symtab; m->strtab = strtab; m->nsyms = nsyms;
    m->loaded = 1;      /* its own exports are visible from here on (self references) */
    for (int pass = 0; pass < 2; pass++) {
        Rela *r = pass ? jmprel : rela; uint64_t cnt = (pass ? pltrelsz : relasz) / sizeof(Rela);
        for (uint64_t i = 0; r && i < cnt; i++) {
            uint32_t type = (uint32_t)r[i].r_info, si = (uint32_t)(r[i].r_info >> 32);
            uint64_t *where = (uint64_t *)(base + r[i].r_offset);
            if (type == 1027) { *where = m->base + (uint64_t)r[i].r_addend; continue; }          /* RELATIVE */
            if (type == 257 || type == 1025 || type == 1026) {                                    /* ABS64 GLOB_DAT JUMP_SLOT */
                Sym *sy = &symtab[si]; const char *name = strtab + sy->st_name; uint64_t val = 0;
                if (sy->st_shndx != 0) val = m->base + sy->st_value;
                else if (id != 0 && (val = rt_any_export(name)) != 0) { }                        /* defined by another module */
                else if ((sy->st_info & 0xf) == 1 /* OBJECT */ ) {
                    val = rt_resolve_data_import ? rt_resolve_data_import(name) : 0;
                    if (!val) { fprintf(stderr, "[rt] warning: %s: unresolved data import %s\n", mod_sonames[id], name); }
                } else {
                    void (*fn)(Ctx *) = rt_lookup_import(name);
                    if (!fn && (sy->st_info >> 4) == 2) val = 0;              /* weak import with no host implementation: absent */
                    else {
                        if (!fn) { fn = missing_import; if (rt_missing_n < 4096) rt_missing_names[rt_missing_n++] = name; }
                        val = rt_register_thunk(name, fn);
                    }
                }
                *where = val + (type == 1026 ? 0 : (uint64_t)r[i].r_addend);
                continue;
            }
            if (type == 0) continue;
            rt_die("%s: unsupported relocation type %u at 0x%llx", mod_sonames[id], type, (unsigned long long)r[i].r_offset);
        }
    }
    size_t k = 0;
    for (uint64_t i = 0; init_arr && i < init_arrsz / 8 && k < 256; i++) {
        uint64_t p = *(uint64_t *)(base + init_arr + i * 8);
        if (p != 0 && p != ~0ull) m->init[k++] = p;
    }
    m->ninit = k;
    if (init_array && init_count) {
        size_t j = 0;
        for (uint64_t i = 0; init_arr && i < init_arrsz / 8 && j < init_max; i++) {
            uint64_t p = *(uint64_t *)(base + init_arr + i * 8);
            if (p != 0 && p != ~0ull) init_array[j++] = p;
        }
        *init_count = j;
    }
    free(file);
    if (id) fprintf(stderr, "[rt] loaded %s at %#llx (%llu bytes, %zu functions, %u symbols, %zu initialisers)\n", mod_sonames[id],
                    (unsigned long long)m->base, (unsigned long long)size, m->ntab, nsyms, m->ninit);
    { extern void rt_write_procmaps(void); rt_write_procmaps(); }   /* refresh /proc/self/maps so it lists this lib too */
    return m->base;
}
uint64_t rt_load_image(const char *path, uint64_t *init_array, size_t *init_count, size_t init_max) {
    return load_module(0, path, init_array, init_count, init_max);
}
/* Load an extra library (as the dynamic linker would for dlopen / System.loadLibrary) and run its initialisers
 * on the calling context. Returns its base, or 0 if it is not one of the translated modules or its file is missing. */
uint64_t rt_load_extra(Ctx *c, const char *soname) {
    int id = rt_module_id(soname);
    if (id <= 0) return 0;
    if (mods[id].loaded) return mods[id].base;
    if (!(id == 1 ? (const void *)rt_fn_table_m1 : (const void *)rt_fn_table_m2)) {
        fprintf(stderr, "[rt] %s was not translated into this build\n", mod_sonames[id]); return 0;
    }
    char path[1024]; snprintf(path, sizeof path, "%s", mod_sonames[id]);
    FILE *t = fopen(path, "rb"); if (!t) { fprintf(stderr, "[rt] %s not found next to wzm.exe\n", path); return 0; } fclose(t);
    load_module(id, path, NULL, NULL, 0);
    Module *m = &mods[id];
    uint64_t save_lr = c->x[30], save_x0 = c->x[0], save_x1 = c->x[1], save_x2 = c->x[2];
    for (size_t i = 0; i < m->ninit; i++) {
        c->x[0] = 0; c->x[1] = 0; c->x[2] = 0; c->x[30] = 0;
        rt_call(c, m->init[i]);
    }
    c->x[30] = save_lr; c->x[0] = save_x0; c->x[1] = save_x1; c->x[2] = save_x2;
    return m->base;
}

static void missing_import(Ctx *c) {
    rt_die("import '%s' (called through a pointer) has no host implementation yet (lr=0x%llx)", rt_cur_thunk ? rt_cur_thunk : "?",
           (unsigned long long)(c->x[30] - rt_img_base));
}
void rt_import_missing(Ctx *c, const char *name) {
    /* Self-interposed ELF PLT calls (shared libraries compiled without -Bsymbolic):
     * if libapp.so itself exports this symbol, dispatch directly to its recompiled function! */
    static struct { const char *k; uint64_t v; } scache[8192];
    uintptr_t h = ((uintptr_t)name >> 3) * 2654435761u;
    for (int probe = 0; probe < 16; probe++) {
        size_t i = (h + (size_t)probe) & 8191;
        if (scache[i].k == name) {
            if (scache[i].v) { rt_call(c, scache[i].v); return; }
            break;
        }
        if (!scache[i].k) {
            uint64_t exp = rt_find_export(name);
            scache[i].v = exp;
            __atomic_store_n(&scache[i].k, name, __ATOMIC_RELEASE);
            if (exp) { rt_call(c, exp); return; }
            break;
        }
    }
    uint64_t exp = rt_find_export(name);
    if (exp) { rt_call(c, exp); return; }
    rt_die("import '%s' has no host implementation yet (called from guest 0x%llx)", name, (unsigned long long)(c->x[30] - rt_img_base));
}

/* ---------------- system registers / syscalls ---------------- */
uint64_t rt_mrs(Ctx *c, const char *reg) {
    if (!strcmp(reg, "FPCR")) return c->fpcr;
    if (!strcmp(reg, "FPSR")) return c->fpsr;
    if (!strcmp(reg, "CNTFRQ_EL0")) return 1000000000ull;
    if (!strcmp(reg, "CNTVCT_EL0")) {
#ifdef _WIN32
        LARGE_INTEGER q, fr; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&fr);
        return (uint64_t)((double)q.QuadPart * 1e9 / (double)fr.QuadPart);
#else
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
    }
    if (!strcmp(reg, "MIDR_EL1")) return 0x410fd080ull; /* Cortex-A72 */
    if (!strcmp(reg, "DCZID_EL0")) return 4;            /* 64-byte DC ZVA */
    if (!strcmp(reg, "CTR_EL0")) return 0x8444c004ull;
    rt_die("mrs of unsupported system register %s", reg);
    return 0;
}
void rt_msr(Ctx *c, const char *reg, uint64_t v) {
    if (!strcmp(reg, "FPCR")) { c->fpcr = (uint32_t)v; return; }
    if (!strcmp(reg, "FPSR")) { c->fpsr = (uint32_t)v; return; }
    rt_die("msr to unsupported system register %s", reg);
}
void (*rt_syscall_hook)(Ctx *c, uint64_t at) = NULL;
void rt_svc(Ctx *c, uint64_t at) {
    if (rt_syscall_hook) { rt_syscall_hook(c, at); return; }
    rt_die("guest syscall %llu at 0x%llx (no syscall layer installed)", (unsigned long long)c->x[8], (unsigned long long)(at - rt_img_base));
}

/* ---------------- FP estimates (Arm ARM FPRecipEstimate / FPRSqrtEstimate) ---------------- */
static uint64_t recip_est_calc(uint64_t a) { a = a * 2 + 1; uint64_t b = (1ull << 19) / a; return (b + 1) / 2; }
static uint64_t rsqrt_est_calc(uint64_t a) {
    if (a < 256) a = a * 2 + 1; else { a = (a >> 1) << 1; a = (a + 1) * 2; }
    uint64_t b = 512; while (a * (b + 1) * (b + 1) < (1ull << 28)) b++;   /* up to ~500 steps: never at run time */
    return (b + 1) / 2;
}
/* The estimates depend only on a 9-bit input (recip 256..511, rsqrt 128..511): tables built once at start-up from
 * the reference definitions above, so results are bit-identical. FRSQRTE emulation was ~11 % of the main thread
 * and both job workers in a match (the linear search above ran on every instruction). */
static uint16_t rsqrt_tab[512], recip_tab[512];
__attribute__((constructor)) static void fp_est_tables(void) {
    for (uint64_t a = 128; a < 512; a++) rsqrt_tab[a] = (uint16_t)rsqrt_est_calc(a);
    for (uint64_t a = 256; a < 512; a++) recip_tab[a] = (uint16_t)recip_est_calc(a);
}
static inline uint64_t recip_est(uint64_t a) { return recip_tab[a & 511]; }
static inline uint64_t rsqrt_est(uint64_t a) { return rsqrt_tab[a & 511]; }
/* generic over N=32/64: E exponent bits, F fraction bits */
static uint64_t recpe_bits(uint64_t op, int N) {
    int E = N == 32 ? 8 : 11, F = N == 32 ? 23 : 52;
    uint64_t sign = op >> (N - 1), expmax = (1ull << E) - 1;
    int64_t exp = (int64_t)((op >> F) & expmax); uint64_t frac = op & ((1ull << F) - 1);
    if (exp == (int64_t)expmax && frac) return op | (1ull << (F - 1));                     /* NaN -> quiet */
    if (exp == (int64_t)expmax) return sign << (N - 1);                                    /* inf -> 0 */
    if (exp == 0 && frac == 0) return (sign << (N - 1)) | (expmax << F);                   /* 0 -> inf */
    uint64_t fr52 = frac << (52 - F);
    /* tiny: |x| < 2^-(bias+1)  -> overflow to inf (round to nearest) */
    if (exp == 0 && (fr52 >> 50) == 0) return (sign << (N - 1)) | (expmax << F);
    if (exp == 0) {
        if (!((fr52 >> 51) & 1)) { exp = -1; fr52 = (fr52 & ((1ull << 50) - 1)) << 2; }
        else { fr52 = (fr52 & ((1ull << 51) - 1)) << 1; }
    }
    uint64_t scaled = (1ull << 8) | ((fr52 >> 44) & 0xff);
    int64_t rexp = (N == 32 ? 253 : 2045) - exp;
    uint64_t est = recip_est(scaled);
    uint64_t rf = (est & 0xff) << 44;
    if (rexp == 0) rf = (1ull << 51) | (rf >> 1);
    else if (rexp == -1) { rf = (1ull << 50) | (rf >> 2); rexp = 0; }
    return (sign << (N - 1)) | ((uint64_t)rexp << F) | (rf >> (52 - F));
}
static uint64_t rsqrte_bits(uint64_t op, int N) {
    int E = N == 32 ? 8 : 11, F = N == 32 ? 23 : 52;
    uint64_t sign = op >> (N - 1), expmax = (1ull << E) - 1;
    int64_t exp = (int64_t)((op >> F) & expmax); uint64_t frac = op & ((1ull << F) - 1);
    if (exp == (int64_t)expmax && frac) return op | (1ull << (F - 1));
    if (exp == 0 && frac == 0) return (sign << (N - 1)) | (expmax << F);
    if (sign) return N == 32 ? 0x7fc00000ull : 0x7ff8000000000000ull;
    if (exp == (int64_t)expmax) return 0;
    uint64_t fr52 = frac << (52 - F);
    if (exp == 0) {
        while (!((fr52 >> 51) & 1)) { fr52 = (fr52 << 1) & ((1ull << 52) - 1); exp--; }
        fr52 = (fr52 << 1) & ((1ull << 52) - 1);
    }
    uint64_t scaled = (exp & 1) == 0 ? ((1ull << 8) | ((fr52 >> 44) & 0xff)) : ((1ull << 7) | ((fr52 >> 45) & 0x7f));
    int64_t num = (N == 32 ? 380 : 3068) - exp;
    int64_t rexp = num >= 0 ? num / 2 : -((-num + 1) / 2);
    uint64_t est = rsqrt_est(scaled);
    return ((uint64_t)rexp << F) | (((est & 0xff) << 44) >> (52 - F));
}
float frecpe_f(float x) { return u2f((uint32_t)recpe_bits(f2u(x), 32)); }
double frecpe_d(double x) { return u2d(recpe_bits(d2u(x), 64)); }
float frsqrte_f(float x) { return u2f((uint32_t)rsqrte_bits(f2u(x), 32)); }
double frsqrte_d(double x) { return u2d(rsqrte_bits(d2u(x), 64)); }

/* ---------------- crypto ---------------- */
static const uint8_t SBOX[256] = {
0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
static uint8_t INV_SBOX[256]; static int inv_ready;
static uint8_t xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static uint8_t gmul(uint8_t a, uint8_t b) { uint8_t r = 0; while (b) { if (b & 1) r ^= a; a = xt(a); b >>= 1; } return r; }
void aes_sub_shift(V128 *s, int inv) {
    if (!inv_ready) { for (int i = 0; i < 256; i++) INV_SBOX[SBOX[i]] = (uint8_t)i; inv_ready = 1; }
    uint8_t o[16];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) {
        if (!inv) o[r + 4 * c] = SBOX[s->b[r + 4 * ((c + r) % 4)]];
        else o[r + 4 * c] = INV_SBOX[s->b[r + 4 * ((c - r + 4) % 4)]];
    }
    memcpy(s->b, o, 16);
}
void aes_mix(V128 *s, int inv) {
    for (int c = 0; c < 4; c++) {
        uint8_t *p = &s->b[4 * c], a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        if (!inv) {
            p[0] = gmul(a0, 2) ^ gmul(a1, 3) ^ a2 ^ a3; p[1] = a0 ^ gmul(a1, 2) ^ gmul(a2, 3) ^ a3;
            p[2] = a0 ^ a1 ^ gmul(a2, 2) ^ gmul(a3, 3); p[3] = gmul(a0, 3) ^ a1 ^ a2 ^ gmul(a3, 2);
        } else {
            p[0] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9); p[1] = gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
            p[2] = gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11); p[3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14);
        }
    }
}
static uint32_t r32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint32_t l32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static uint64_t r64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }
V128 sha256h(V128 X, V128 Y, V128 W, int part2) {
    for (int e = 0; e < 4; e++) {
        uint32_t chs = ((Y.s[1] ^ Y.s[2]) & Y.s[0]) ^ Y.s[2];
        uint32_t maj = (X.s[0] & X.s[1]) | ((X.s[0] | X.s[1]) & X.s[2]);
        uint32_t t = Y.s[3] + (r32(Y.s[0], 6) ^ r32(Y.s[0], 11) ^ r32(Y.s[0], 25)) + chs + W.s[e];
        X.s[3] = t + X.s[3];
        Y.s[3] = t + (r32(X.s[0], 2) ^ r32(X.s[0], 13) ^ r32(X.s[0], 22)) + maj;
        /* <Y, X> = ROL(Y:X, 32) */
        uint32_t ytop = Y.s[3], xtop = X.s[3];
        X.s[3] = X.s[2]; X.s[2] = X.s[1]; X.s[1] = X.s[0]; X.s[0] = ytop;
        Y.s[3] = Y.s[2]; Y.s[2] = Y.s[1]; Y.s[1] = Y.s[0]; Y.s[0] = xtop;
    }
    return part2 ? Y : X;
}
V128 sha256su0(V128 d, V128 n) {
    uint32_t T[4] = { d.s[1], d.s[2], d.s[3], n.s[0] }; V128 r;
    for (int e = 0; e < 4; e++) r.s[e] = (r32(T[e], 7) ^ r32(T[e], 18) ^ (T[e] >> 3)) + d.s[e];
    return r;
}
V128 sha256su1(V128 d, V128 n, V128 m) {
    uint32_t T0[4] = { n.s[1], n.s[2], n.s[3], m.s[0] }; V128 r;
    for (int e = 0; e < 2; e++) { uint32_t x = m.s[2 + e]; r.s[e] = (r32(x, 17) ^ r32(x, 19) ^ (x >> 10)) + d.s[e] + T0[e]; }
    for (int e = 2; e < 4; e++) { uint32_t x = r.s[e - 2]; r.s[e] = (r32(x, 17) ^ r32(x, 19) ^ (x >> 10)) + d.s[e] + T0[e]; }
    return r;
}
V128 sha1op(V128 X, uint32_t Y, V128 W, int op) {
    for (int e = 0; e < 4; e++) {
        uint32_t x = X.s[1], y = X.s[2], z = X.s[3], t;
        if (op == 0) t = ((y ^ z) & x) ^ z; else if (op == 1) t = x ^ y ^ z; else t = (x & y) | ((x | y) & z);
        Y = Y + l32(X.s[0], 5) + t + W.s[e];
        X.s[1] = l32(X.s[1], 30);
        /* <Y, X> = ROL(Y:X, 32) on 160 bits */
        uint32_t top = X.s[3];
        X.s[3] = X.s[2]; X.s[2] = X.s[1]; X.s[1] = X.s[0]; X.s[0] = Y; Y = top;
    }
    return X;
}
V128 sha1su0(V128 d, V128 n, V128 m) { V128 r; r.d[0] = d.d[1]; r.d[1] = n.d[0]; r.q ^= d.q ^ m.q; return r; }
V128 sha1su1(V128 d, V128 n) {
    V128 T; T.q = d.q ^ (n.q >> 32); V128 r;
    r.s[0] = l32(T.s[0], 1); r.s[1] = l32(T.s[1], 1); r.s[2] = l32(T.s[2], 1); r.s[3] = l32(T.s[3], 1) ^ l32(T.s[0], 2);
    return r;
}
V128 sha512h(V128 W, V128 X, V128 Y) {
    V128 v; uint64_t s1 = r64(Y.d[1], 14) ^ r64(Y.d[1], 18) ^ r64(Y.d[1], 41);
    v.d[1] = (Y.d[1] & X.d[0]) ^ (~Y.d[1] & X.d[1]);
    v.d[1] = v.d[1] + s1 + W.d[1];
    uint64_t tmp = v.d[1] + Y.d[0];
    s1 = r64(tmp, 14) ^ r64(tmp, 18) ^ r64(tmp, 41);
    v.d[0] = (tmp & Y.d[1]) ^ (~tmp & X.d[0]);
    v.d[0] = v.d[0] + s1 + W.d[0];
    return v;
}
V128 sha512h2(V128 W, V128 X, V128 Y) {
    V128 v; uint64_t s0 = r64(Y.d[0], 28) ^ r64(Y.d[0], 34) ^ r64(Y.d[0], 39);
    v.d[1] = (X.d[0] & Y.d[1]) ^ (X.d[0] & Y.d[0]) ^ (Y.d[1] & Y.d[0]);
    v.d[1] = v.d[1] + s0 + W.d[1];
    s0 = r64(v.d[1], 28) ^ r64(v.d[1], 34) ^ r64(v.d[1], 39);
    v.d[0] = (v.d[1] & Y.d[0]) ^ (v.d[1] & Y.d[1]) ^ (Y.d[1] & Y.d[0]);
    v.d[0] = v.d[0] + s0 + W.d[0];
    return v;
}
V128 sha512su0(V128 W, V128 X) {
    V128 v; uint64_t s = r64(W.d[1], 1) ^ r64(W.d[1], 8) ^ (W.d[1] >> 7); v.d[0] = W.d[0] + s;
    s = r64(X.d[0], 1) ^ r64(X.d[0], 8) ^ (X.d[0] >> 7); v.d[1] = W.d[1] + s; return v;
}
V128 sha512su1(V128 W, V128 X, V128 Y) {
    V128 v; uint64_t s = r64(X.d[1], 19) ^ r64(X.d[1], 61) ^ (X.d[1] >> 6); v.d[1] = W.d[1] + s + Y.d[1];
    s = r64(X.d[0], 19) ^ r64(X.d[0], 61) ^ (X.d[0] >> 6); v.d[0] = W.d[0] + s + Y.d[0]; return v;
}
uint64_t pmull64(uint64_t a, uint64_t b, uint64_t *hi) {
    u128 r = 0; for (int i = 0; i < 64; i++) if (b >> i & 1) r ^= (u128)a << i;
    *hi = (uint64_t)(r >> 64); return (uint64_t)r;
}
uint32_t crc32_upd(uint32_t crc, uint64_t v, unsigned bytes, int castagnoli) {
    uint32_t poly = castagnoli ? 0x82F63B78u : 0xEDB88320u;
    for (unsigned i = 0; i < bytes; i++) {
        crc ^= (uint8_t)(v >> (8 * i));
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ ((crc & 1) ? poly : 0);
    }
    return crc;
}

/* ---------------- per-thread guest state ---------------- */
#define GUEST_STACK (8u << 20)
#define TLS_SIZE 0x10000

/* ---------------- guest thread registry (for status reports) ---------------- */
typedef struct { Ctx *volatile c; const char *volatile wait; volatile uint64_t wait_lr; char name[32]; int id; void *stack, *tls, *hthread; uint64_t cpu_prev; } RtThread;
#define RT_MAX_THREADS 1024
static RtThread rt_threads[RT_MAX_THREADS]; static int rt_nthreads;
static volatile long rt_threads_lk;   /* guards slot allocation / release */
static __thread RtThread *rt_me;
void rt_wait_begin(Ctx *c, const char *what) { if (rt_me) { rt_me->wait_lr = c->x[30]; rt_me->wait = what; } }
void rt_wait_end(void) { if (rt_me) rt_me->wait = NULL; }
const char *rt_cur_thread_name(void) { return rt_me ? rt_me->name : "?"; }
void rt_set_thread_name(const char *name) {
    if (rt_me && name) { snprintf(rt_me->name, sizeof rt_me->name, "%s", name); extern void rt_write_proctask(void); rt_write_proctask(); }
#ifdef _WIN32
    /* [svprio] the game's server thread ("Server": bots, scripts, snapshots) above the render / job threads, so a busy CPU
     * delays the snapshots less (late server frames = "feels like high ping"). The game's own setpriority /
     * pthread_setschedparam calls are no-ops here. [perf] server_priority: 0 off (default; not shown to help yet: the server kept 50 ms frames on the dev PC), 1 above
     * normal, 2 highest. */
    if (name && !strcmp(name, "Server")) {
        extern const char *rt_setting(const char *, const char *, const char *);
        const char *v = rt_setting("perf", "server_priority", "0"); int lv = v ? atoi(v) : 0;
        if (lv > 0) { BOOL ok = SetThreadPriority(GetCurrentThread(), lv >= 2 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL);
            fprintf(stderr, "[perf] server thread priority %s%s\n", lv >= 2 ? "highest" : "above normal", ok ? "" : " (failed)"); fflush(stderr); }
    }
#endif
}
/* Linux thread ids: the process's first thread has tid == pid (4242); the others follow it. Used by gettid() and
 * by the /proc/self/task listing so both agree, as on a real device. */
int rt_cur_thread_tid(void) { return rt_me ? 4242 + rt_me->id : 0; }
int rt_thread_info(int i, int *tid, const char **name) {
    int n = __atomic_load_n(&rt_nthreads, __ATOMIC_ACQUIRE); if (n > RT_MAX_THREADS) n = RT_MAX_THREADS;
    if (i < 0 || i >= n || !rt_threads[i].c) return 0;
    if (tid) *tid = 4242 + rt_threads[i].id; if (name) *name = rt_threads[i].name; return 1;
}
void rt_dump_threads(void) {
    int n = __atomic_load_n(&rt_nthreads, __ATOMIC_ACQUIRE); if (n > RT_MAX_THREADS) n = RT_MAX_THREADS;
    fprintf(stderr, "[threads] %d guest threads:\n", n);
    for (int i = 0; i < n; i++) {
        RtThread *t = &rt_threads[i]; const char *w = t->wait; if (!t->c) continue;
        if (w) {
            /* guest call chain from the frame-pointer records (x29 -> {prev x29, lr}): who is waiting, and why */
            char chain[400]; int o = 0; uint64_t fp = t->c ? t->c->x[29] : 0;
            for (int k = 0; k < 10 && fp && !(fp & 7); k++) {
#ifdef _WIN32
                if (IsBadReadPtr((void *)(uintptr_t)fp, 16)) break;
#endif
                uint64_t lr = ((uint64_t *)(uintptr_t)fp)[1], nfp = ((uint64_t *)(uintptr_t)fp)[0];
                if (lr >= rt_img_base && lr < rt_img_base + rt_img_size) o += snprintf(chain + o, sizeof chain - o, " <- 0x%llx", (unsigned long long)(lr - rt_img_base));
                if (nfp <= fp) break; fp = nfp;
            }
            chain[o] = 0;
            fprintf(stderr, "[threads]   #%d %-16s waiting in %s (called from 0x%llx)%s\n", t->id, t->name[0] ? t->name : "?", w,
                       (unsigned long long)(t->wait_lr - rt_img_base), chain);
        }
        else fprintf(stderr, "[threads]   #%d %-16s running guest code\n", t->id, t->name[0] ? t->name : "?");
    }
}
/* Sampling profiler for busy threads: the recompiled code stores the return address (x30) into the
 * context at every call, so sampling c->x[30] from another thread shows where a thread keeps calling. */
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
/* Sampling profiler. Windows: every guest thread is suspended briefly and its host instruction pointer read; hot spots
 * are printed as offsets into wzm.exe ("wzm+0x..."), which tools/symbolize.py maps to recompiled functions (f_<guest
 * address>) with the link map. Also each thread's CPU use over the sample window (is the work really spread over cores?).
 * Elsewhere: the guest return address (x30) is sampled instead. */
#ifdef _WIN32
/* "ntdll.dll!NtCreateFile+0x14" for an address in a system DLL: module from the address, nearest export below it */
static void host_symbol(uint64_t a, char *out, size_t n) {
    HMODULE m = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)a, &m) || !m) {
        snprintf(out, n, "%#llx", (unsigned long long)a); return; }
    char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof path); const char *bn = strrchr(path, '\\'); bn = bn ? bn + 1 : path;
    uint8_t *b = (uint8_t *)m; uint32_t rva = (uint32_t)(a - (uint64_t)(uintptr_t)m), best = 0; const char *bname = NULL;
    IMAGE_DOS_HEADER *dh = (IMAGE_DOS_HEADER *)b; IMAGE_NT_HEADERS64 *nh = (IMAGE_NT_HEADERS64 *)(b + dh->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nh->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dd.VirtualAddress) {
        IMAGE_EXPORT_DIRECTORY *ed = (IMAGE_EXPORT_DIRECTORY *)(b + dd.VirtualAddress);
        uint32_t *fns = (uint32_t *)(b + ed->AddressOfFunctions), *names = (uint32_t *)(b + ed->AddressOfNames); uint16_t *ords = (uint16_t *)(b + ed->AddressOfNameOrdinals);
        for (uint32_t i = 0; i < ed->NumberOfNames; i++) { uint32_t f = fns[ords[i]]; if (f <= rva && f > best) { best = f; bname = (const char *)(b + names[i]); } }
    }
    if (bname) snprintf(out, n, "%s!%s+0x%x", bn, bname, rva - best); else snprintf(out, n, "%s+0x%x", bn, rva);
}
#endif
void rt_sample_threads(int ms) {
    int n = __atomic_load_n(&rt_nthreads, __ATOMIC_ACQUIRE); if (n > RT_MAX_THREADS) n = RT_MAX_THREADS;
    enum { S = 2000 };
    int nt = n < 64 ? n : 64, k = 0;
    static uint64_t buf[64][S];
#ifdef _WIN32
    uint64_t base = (uint64_t)(uintptr_t)GetModuleHandleA(NULL);
    static int stk_on = -1; static const char *stk_name; static FILE *stk_f; static uint64_t stk_fr[64];
    if (stk_on < 0) { stk_name = getenv("WZM_PROFILE_STACKS"); stk_on = WZM_DEV && stk_name && *stk_name && strcmp(stk_name, "0");
                      if (stk_on) stk_f = fopen("profile_stacks.txt", "ab"); if (!stk_f) stk_on = 0; }
    uint64_t cpu0[64]; double w0; { LARGE_INTEGER f, q; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&q); w0 = (double)q.QuadPart / f.QuadPart; }
    for (int i = 0; i < nt; i++) { FILETIME a_, b_, kt, ut; cpu0[i] = 0;
        if (rt_threads[i].c && rt_threads[i].hthread && GetThreadTimes(rt_threads[i].hthread, &a_, &b_, &kt, &ut))
            cpu0[i] = ((uint64_t)kt.dwHighDateTime << 32 | kt.dwLowDateTime) + ((uint64_t)ut.dwHighDateTime << 32 | ut.dwLowDateTime); }
    for (; k < S && k < ms; k++) {
        for (int i = 0; i < nt; i++) {
            buf[i][k] = 0; HANDLE h = rt_threads[i].hthread;
            if (!rt_threads[i].c || !h || rt_threads[i].wait) continue;
            if (GetThreadId(h) == GetCurrentThreadId()) continue;          /* never suspend ourselves (the sampler runs on a guest thread) */
            if (SuspendThread(h) == (DWORD)-1) continue;
            CONTEXT ctx; memset(&ctx, 0, sizeof ctx); ctx.ContextFlags = CONTEXT_CONTROL;
            int want_stk = stk_on && rt_threads[i].name && strstr(rt_threads[i].name, stk_name) != NULL;
            if (want_stk) ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            int nf = 0;
            if (GetThreadContext(h, &ctx)) {
                buf[i][k] = ctx.Rip;
                /* WZM_PROFILE_STACKS=<thread name part>: host call stack of that thread (translated functions call each
                 * other as C functions, so it is the guest call stack); no allocation while the thread is suspended */
                if (want_stk) {
                    for (; nf < 64; nf++) {
                        uint64_t ip = ctx.Rip; if (!ip) break;
                        stk_fr[nf] = ip;
                        DWORD64 ib = 0; PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ip, &ib, NULL);
                        if (!rf) { ctx.Rip = *(DWORD64 *)(uintptr_t)ctx.Rsp; ctx.Rsp += 8; continue; }   /* leaf */
                        void *hd = NULL; DWORD64 ef = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, ip, rf, &ctx, &hd, &ef, NULL);
                        if (ctx.Rip < 0x10000) break;
                    }
                }
            }
            ResumeThread(h);
            if (nf && stk_f) {
                fprintf(stk_f, "%s", rt_threads[i].name);
                for (int q = 0; q < nf; q++) { uint64_t a = stk_fr[q];
                    if (a >= base && a < base + 0x60000000ull) fprintf(stk_f, "\t%llx", (unsigned long long)(a - base));
                    else { char hs[200]; host_symbol(a, hs, sizeof hs); char *pl = strchr(hs, '+'); if (pl) *pl = 0; fprintf(stk_f, "\t@%s", hs); } }
                fputc('\n', stk_f);
            }
        }
        Sleep(1);
    }
    if (stk_f) fflush(stk_f);
    double w1; { LARGE_INTEGER f, q; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&q); w1 = (double)q.QuadPart / f.QuadPart; }
    double total_cpu = 0;
#else
    uint64_t base = rt_img_base;
    for (; k < S && k < ms * 2; k++) {
        for (int i = 0; i < nt; i++) { Ctx *cc = rt_threads[i].c; buf[i][k] = (!cc || rt_threads[i].wait) ? 0 : cc->x[30]; }
        struct timespec ts = { 0, 500000 }; nanosleep(&ts, NULL);
    }
#endif
    for (int i = 0; i < nt; i++) {
        if (!rt_threads[i].c) continue;
        double cpu_pct = 0;
#ifdef _WIN32
        { FILETIME a_, b_, kt, ut; if (rt_threads[i].hthread && cpu0[i] && GetThreadTimes(rt_threads[i].hthread, &a_, &b_, &kt, &ut)) {
            uint64_t c1 = ((uint64_t)kt.dwHighDateTime << 32 | kt.dwLowDateTime) + ((uint64_t)ut.dwHighDateTime << 32 | ut.dwLowDateTime);
            cpu_pct = (double)(c1 - cpu0[i]) / 1e7 / (w1 - w0) * 100.0; total_cpu += cpu_pct; } }
#endif
        {   /* WZM_PROFILE_DUMP=1: every sample in wzm.exe appended to profile_samples.txt ("<thread name>\t<hex offset>"),
             * for per-function totals (tools/profagg.py with the link map) */
            static int dump = -1; static FILE *df;
            if (dump < 0) { const char *e = getenv("WZM_PROFILE_DUMP"); dump = WZM_DEV && e && !strcmp(e, "1"); if (dump) df = fopen("profile_samples.txt", "ab"); }
            if (dump && df) {
                for (int s2 = 0; s2 < k; s2++) { uint64_t a = buf[i][s2]; if (a >= base && a < base + 0x60000000ull) fprintf(df, "%s\t%llx\n", rt_threads[i].name, (unsigned long long)(a - base)); }
                fflush(df);
            }
        }
        qsort(buf[i], k, 8, cmp_u64);
        uint64_t top[8] = {0}; int cnt[8] = {0}, busy = 0;
        for (int a = 0; a < k; ) {
            int b = a; while (b < k && buf[i][b] == buf[i][a]) b++;
            if (buf[i][a]) {
                busy += b - a;
                for (int s = 0; s < 8; s++) if (b - a > cnt[s]) { for (int m = 7; m > s; m--) { cnt[m] = cnt[m - 1]; top[m] = top[m - 1]; } cnt[s] = b - a; top[s] = buf[i][a]; break; }
            }
            a = b;
        }
        if (cpu_pct < 5 && busy * 100 / (k ? k : 1) < 5) continue;
        char line[2400]; int o = snprintf(line, sizeof line, "[profile] #%d %s: CPU %.0f%%; hot spots:", rt_threads[i].id, rt_threads[i].name, cpu_pct);
        for (int s = 0; s < 8 && cnt[s]; s++) {
            uint64_t a = top[s];
            if (a >= base && a < base + 0x60000000ull) o += snprintf(line + o, sizeof line - o, " wzm+0x%llx(%d%%)", (unsigned long long)(a - base), cnt[s] * 100 / k);
            else {
#ifdef _WIN32
                char hs[200]; host_symbol(a, hs, sizeof hs); o += snprintf(line + o, sizeof line - o, " %s(%d%%)", hs, cnt[s] * 100 / k);
#else
                o += snprintf(line + o, sizeof line - o, " %#llx(%d%%)", (unsigned long long)a, cnt[s] * 100 / k);
#endif
            }
        }
        fprintf(stderr, "%s\n", line);
    }
#ifdef _WIN32
    fprintf(stderr, "[profile] all guest threads together: CPU %.0f%% (100%% = one core)\n", total_cpu);
#endif
}
/* ===== [hitch] frame hitch probe (dev builds; WZM_HITCH=1 or [debug] hitch=1; [debug] hitch_ms, default 40) =====
 * A sampler thread records, every ~1 ms, the host call stack (or the wait the thread is blocked in) of the threads that
 * make a frame: WZM_Main, Backend, Server, Present. rt_hitch_frame() is called at every present; a frame slower than
 * hitch_ms writes the samples of its time window to hitch_stacks.txt ("H<n>\t<ms>\t<thread>\t<age ms>\t<frames>" with
 * wzm.exe offsets, or "W:<wait>@<guest lr>" for a blocked thread) and a one-line summary with the per-frame counters
 * (rt_hc_*) to the log. Use tools/profagg.py-style aggregation with the link map. */
volatile long long rt_hc_wait_us, rt_hc_uploads, rt_hc_astc_us, rt_hc_submits, rt_hc_files;
#ifdef _WIN32
enum { HS_T = 64, HS_N = 1024, HS_F = 20 };
typedef struct { double t; int nf; uint64_t lr; const char *wait; uint64_t fr[HS_F]; } HSamp;
static HSamp (*hs_ring)[HS_N]; static volatile unsigned hs_pos[HS_T];
static SRWLOCK hs_lock = SRWLOCK_INIT;
static double hs_now(void) { static double f; LARGE_INTEGER q; if (!f) { LARGE_INTEGER fr; QueryPerformanceFrequency(&fr); f = (double)fr.QuadPart; } QueryPerformanceCounter(&q); return q.QuadPart / f; }
/* (2026-12-10) the sampled thread's stack range (TEB NT_TIB StackLimit..StackBase): the unwind below stops when rsp
 * leaves it. Without it a frame without unwind data (driver / system code) sent the "*(rsp)" fallback into reserved,
 * uncommitted stack memory and the SAMPLER crashed the game (0xC0000005 on a host thread, 2026-12-07 and 12-10). */
static int hs_stack(HANDLE h, uint64_t *lo, uint64_t *hi) {
    typedef LONG (WINAPI *NQIT)(HANDLE, int, PVOID, ULONG, PULONG); static NQIT q;
    if (!q) q = (NQIT)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    struct { LONG st; PVOID teb; PVOID cid[2]; ULONG_PTR aff; LONG pri, bpri; } tbi; memset(&tbi, 0, sizeof tbi);
    if (!q || q(h, 0, &tbi, sizeof tbi, NULL) < 0 || !tbi.teb) return 0;
    *hi = ((uint64_t *)tbi.teb)[1]; *lo = ((uint64_t *)tbi.teb)[2];
    return *hi > *lo;
}
/* every guest thread (rt_threads index < 64), not only the frame threads: a stall can sit in a loader / stream thread */
static DWORD WINAPI hs_thread(LPVOID unused) {
    (void)unused;
    for (;;) {
        int n = __atomic_load_n(&rt_nthreads, __ATOMIC_ACQUIRE); if (n > HS_T) n = HS_T;
        for (int k = 0; k < n; k++) {
            RtThread *t = &rt_threads[k]; if (!t->c || !t->hthread) continue;
            if (GetThreadId(t->hthread) == GetCurrentThreadId()) continue;
            HSamp sm; memset(&sm, 0, sizeof sm); sm.t = hs_now();
            const char *w = t->wait;
            if (w) { sm.wait = w; sm.lr = t->wait_lr; }
            else {
                HANDLE h = t->hthread;
                static uint64_t slo[HS_T], shi[HS_T];
                if (!shi[k] && !hs_stack(h, &slo[k], &shi[k])) continue;
                if (SuspendThread(h) == (DWORD)-1) continue;
                CONTEXT ctx; memset(&ctx, 0, sizeof ctx); ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                if (GetThreadContext(h, &ctx)) {
                    for (; sm.nf < HS_F; sm.nf++) {
                        uint64_t ip = ctx.Rip; if (ip < 0x10000) break;
                        if (ctx.Rsp < slo[k] || ctx.Rsp + 64 > shi[k]) break;   /* left the thread's committed stack */
                        sm.fr[sm.nf] = ip;
                        DWORD64 ib = 0; PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ip, &ib, NULL);
                        if (!rf) { ctx.Rip = *(DWORD64 *)(uintptr_t)ctx.Rsp; ctx.Rsp += 8; continue; }
                        void *hd = NULL; DWORD64 ef = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, ip, rf, &ctx, &hd, &ef, NULL);
                    }
                }
                ResumeThread(h);
            }
            AcquireSRWLockExclusive(&hs_lock);
            hs_ring[k][hs_pos[k]++ % HS_N] = sm;
            ReleaseSRWLockExclusive(&hs_lock);
        }
        Sleep(1);
    }
    return 0;
}
static int hitch_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("WZM_HITCH"); extern const char *rt_setting(const char *, const char *, const char *);
        on = WZM_DEV ? (e && atoi(e) ? atoi(e) : atoi(rt_setting("debug", "hitch", "0"))) : 0;
        /* hitch=2 (WZM_HITCH=2): frame-time counters and the per-minute summary only, no stack sampler thread (the
         * sampler is suspected of the 0xC0000005 crashes on a host thread in long dev runs) */
        if (on == 1) { hs_ring = calloc(HS_T, sizeof *hs_ring); if (!hs_ring) on = 2; }
        if (on == 1) CreateThread(NULL, 0, hs_thread, NULL, 0, NULL);
        if (on) { fprintf(stderr, "[hitch] probe on (threshold %s ms%s)\n", rt_setting("debug", "hitch_ms", "40"), on == 1 ? ", stack sampler" : ", counters only"); fflush(stderr); } }
    return on;
}
void rt_hitch_frame(void) {
    if (!hitch_on()) return;
    static double last; static int thr = -1, nh; static FILE *f; static long long frames;
    extern const char *rt_setting(const char *, const char *, const char *);
    if (thr < 0) thr = atoi(rt_setting("debug", "hitch_ms", "40"));
    double now = hs_now(); double dt = last ? (now - last) * 1000.0 : 0; double t0 = last; last = now; frames++;
    long long wu = __atomic_exchange_n(&rt_hc_wait_us, 0, __ATOMIC_RELAXED), up = __atomic_exchange_n(&rt_hc_uploads, 0, __ATOMIC_RELAXED),
              au = __atomic_exchange_n(&rt_hc_astc_us, 0, __ATOMIC_RELAXED), sb = __atomic_exchange_n(&rt_hc_submits, 0, __ATOMIC_RELAXED),
              fo = __atomic_exchange_n(&rt_hc_files, 0, __ATOMIC_RELAXED);
    {   /* a minute's summary: frame times and the per-frame counters of all frames, not only the slow ones */
        static double m_t0, m_sum, m_wait, m_astc; static long long m_n, m_up, m_sb, m_fo, m_b20, m_b33, m_b50, m_b100;
        if (!m_t0) m_t0 = now;
        if (t0) { m_n++; m_sum += dt; m_wait += wu / 1000.0; m_astc += au / 1000.0; m_up += up; m_sb += sb; m_fo += fo;
                  if (dt > 20) m_b20++; if (dt > 33) m_b33++; if (dt > 50) m_b50++; if (dt > 100) m_b100++; }
        extern int rt_setting_int(const char *, const char *, int); int sum_s = rt_setting_int("debug", "hitch_sum", 60);   /* seconds per summary */
        if (now - m_t0 >= sum_s) {
            fprintf(stderr, "[hitch] last %d s: %lld frames (%.0f fps, avg %.2f ms), >20 ms %lld, >33 ms %lld, >50 ms %lld, >100 ms %lld | per frame: waitidle %.2f ms, astc %.2f ms, submits %.1f, uploads %.1f, file opens %.2f\n",
                    sum_s, m_n, m_n / (now - m_t0), m_n ? m_sum / m_n : 0, m_b20, m_b33, m_b50, m_b100, m_n ? m_wait / m_n : 0, m_n ? m_astc / m_n : 0,
                    m_n ? (double)m_sb / m_n : 0, m_n ? (double)m_up / m_n : 0, m_n ? (double)m_fo / m_n : 0);
            fflush(stderr); m_t0 = now; m_sum = m_wait = m_astc = 0; m_n = m_up = m_sb = m_fo = m_b20 = m_b33 = m_b50 = m_b100 = 0;
        }
    }
    if (!t0 || dt < thr || nh >= 2000) return;
    nh++;
    if (!hs_ring) { fprintf(stderr, "[hitch] H%d frame %lld: %.0f ms | waitidle %.1f ms, uploads %lld, astc %.1f ms, submits %lld, file opens %lld\n",
                            nh, frames, dt, wu / 1000.0, up, au / 1000.0, sb, fo); fflush(stderr); return; }
    if (!f) f = fopen("hitch_stacks.txt", "ab");
    uint64_t base = (uint64_t)(uintptr_t)GetModuleHandleA(NULL);
    char sum[1400]; int so = 0;
    AcquireSRWLockShared(&hs_lock);
    int nthr = __atomic_load_n(&rt_nthreads, __ATOMIC_ACQUIRE); if (nthr > HS_T) nthr = HS_T;
    for (int k = 0; k < nthr; k++) {
        const char *tn = rt_threads[k].name[0] ? rt_threads[k].name : "?";
        int busy = 0, waits = 0; const char *topw = NULL; int topwn = 0; uint64_t toplr = 0;
        unsigned p = hs_pos[k], cnt = p < HS_N ? p : HS_N;
        for (unsigned j = 0; j < cnt; j++) {
            HSamp *sm = &hs_ring[k][(p - 1 - j) % HS_N];
            if (sm->t < t0) break; if (sm->t > now) continue;
            if (sm->wait) { waits++; if (!topw || sm->wait == topw) { topw = sm->wait; toplr = sm->lr; topwn++; } }
            else busy++;
            if (f && !sm->wait) {   /* busy samples of every thread; waits only for the frame threads */
                fprintf(f, "H%d\t%.0f\t%s\t%.0f", nh, dt, tn, (now - sm->t) * 1000.0);
                for (int q = 0; q < sm->nf; q++) { uint64_t a = sm->fr[q];
                    if (a >= base && a < base + 0x60000000ull) fprintf(f, "\t%llx", (unsigned long long)(a - base)); else fprintf(f, "\t@%llx", (unsigned long long)a); }
                fputc('\n', f);
            } else if (f && (!strcmp(tn, "WZM_Main") || !strcmp(tn, "Backend") || !strcmp(tn, "Server") || !strcmp(tn, "Present")))
                fprintf(f, "H%d\t%.0f\t%s\t%.0f\tW:%s@%llx\n", nh, dt, tn, (now - sm->t) * 1000.0, sm->wait, (unsigned long long)sm->lr);
        }
        int key = !strcmp(tn, "WZM_Main") || !strcmp(tn, "Backend") || !strcmp(tn, "Server");
        if ((key || busy * 2 > busy + waits) && busy + waits && so < (int)sizeof sum - 120) {
            int w2 = snprintf(sum + so, sizeof sum - so, " %s %d busy/%d wait", tn, busy, waits); if (w2 > 0) so += w2;
            if (topw && key && so < (int)sizeof sum - 120) { w2 = snprintf(sum + so, sizeof sum - so, " (%s@%llx)", topw, (unsigned long long)toplr); if (w2 > 0) so += w2; }
            if (so > (int)sizeof sum - 1) so = (int)sizeof sum - 1;
        }
    }
    ReleaseSRWLockShared(&hs_lock);
    if (f) fflush(f);
    fprintf(stderr, "[hitch] H%d frame %lld: %.0f ms | waitidle %.1f ms, uploads %lld, astc %.1f ms, submits %lld, file opens %lld |%s\n",
            nh, frames, dt, wu / 1000.0, up, au / 1000.0, sb, fo, sum);
    fflush(stderr);
}
#else
void rt_hitch_frame(void) {}
#endif
Ctx *rt_new_thread_ctx(void) {
    Ctx *c = calloc(1, sizeof *c);
    uint8_t *stack = malloc(GUEST_STACK);
    uint8_t *tls = calloc(1, TLS_SIZE);
    c->sp = ((uint64_t)(uintptr_t)(stack + GUEST_STACK) - 64) & ~15ull;
    c->tpidr = (uint64_t)(uintptr_t)(tls + TLS_SIZE / 2);           /* bionic TLS slots live around TPIDR_EL0 */
    uint64_t canary = 0x5a3c9e1d7b2f4801ull;                       /* TLS_SLOT_STACK_GUARD (slot 5) */
    memcpy(tls + TLS_SIZE / 2 + 5 * 8, &canary, 8);
    /* Registry slot: reuse the slot of a thread that has exited (Linux reuses tids too), else append. Short-lived
     * threads are common (curl starts one per name lookup), so slots and their memory must be recycled. */
    while (__atomic_exchange_n(&rt_threads_lk, 1, __ATOMIC_ACQUIRE)) { }
    int n = rt_nthreads, id = -1;
    for (int i = 1; i < n && i < RT_MAX_THREADS; i++) if (!rt_threads[i].c) { id = i; break; }
    if (id < 0) id = n < RT_MAX_THREADS ? n : -1;
    if (id >= 0) { RtThread *t = &rt_threads[id]; t->wait = NULL; t->wait_lr = 0; t->id = id; t->stack = stack; t->tls = tls; t->cpu_prev = 0;
#ifdef _WIN32
        t->hthread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
#endif
        snprintf(t->name, sizeof t->name, id == 0 ? "main" : "thread-%d", id); __atomic_store_n(&t->c, c, __ATOMIC_RELEASE);
        if (id == n) __atomic_store_n(&rt_nthreads, n + 1, __ATOMIC_RELEASE);
        rt_me = t; }
    __atomic_store_n(&rt_threads_lk, 0, __ATOMIC_RELEASE);
    if (id >= 0) { extern void rt_write_proctask(void); rt_write_proctask(); }
    return c;
}
/* A guest thread is finished (its start routine returned or it called pthread_exit, after the key destructors ran):
 * free its guest stack, TLS block and context and release its registry slot / /proc/self/task entry. Without this
 * every thread leaked ~8 MB, and offline (where telemetry lookups fail and retry constantly) the game ran out of
 * memory after ~600 resolver threads. */
void rt_release_thread_ctx(Ctx *c) {
    RtThread *t = rt_me; if (!t || t->c != c || t->id == 0) return;
    int tid = 4242 + t->id; void *stack = t->stack, *tls = t->tls;
    while (__atomic_exchange_n(&rt_threads_lk, 1, __ATOMIC_ACQUIRE)) { }
    __atomic_store_n(&t->c, NULL, __ATOMIC_RELEASE); t->stack = t->tls = NULL; t->wait = NULL;
#ifdef _WIN32
    if (t->hthread) { CloseHandle(t->hthread); t->hthread = NULL; }
#endif
    __atomic_store_n(&rt_threads_lk, 0, __ATOMIC_RELEASE);
    rt_me = NULL;
    extern void rt_remove_proctask(int tid); rt_remove_proctask(tid);
    free(stack); free(tls); free(c);
}


/* ---------------- setjmp / longjmp ----------------
 * guest jmp_buf (bionic arm64: 32 x u64): word0 = host RtJmp*, word1 = magic */
#if defined(_WIN32)
/* x64 Windows setjmp/longjmp without unwinding (see rt.h). Buffer: 0 rbx, 1 rbp, 2 rsp after return,
 * 3 return address, 4 rdi, 5 rsi, 6-9 r12-r15, 10 mxcsr | x87 control word, bytes 96..255 xmm6-xmm15.
 * Both are leaf functions that never move rsp before the final jump, so they need no unwind data. */
__asm__(
    ".text\n.globl rt_hsetjmp\n.def rt_hsetjmp; .scl 2; .type 32; .endef\n.p2align 4\nrt_hsetjmp:\n"
    "  movq %rbx, 0(%rcx)\n  movq %rbp, 8(%rcx)\n  leaq 8(%rsp), %rdx\n  movq %rdx, 16(%rcx)\n"
    "  movq (%rsp), %rdx\n  movq %rdx, 24(%rcx)\n  movq %rdi, 32(%rcx)\n  movq %rsi, 40(%rcx)\n"
    "  movq %r12, 48(%rcx)\n  movq %r13, 56(%rcx)\n  movq %r14, 64(%rcx)\n  movq %r15, 72(%rcx)\n"
    "  stmxcsr 80(%rcx)\n  fnstcw 84(%rcx)\n"
    "  movdqu %xmm6, 96(%rcx)\n  movdqu %xmm7, 112(%rcx)\n  movdqu %xmm8, 128(%rcx)\n  movdqu %xmm9, 144(%rcx)\n"
    "  movdqu %xmm10, 160(%rcx)\n  movdqu %xmm11, 176(%rcx)\n  movdqu %xmm12, 192(%rcx)\n  movdqu %xmm13, 208(%rcx)\n"
    "  movdqu %xmm14, 224(%rcx)\n  movdqu %xmm15, 240(%rcx)\n"
    "  xorl %eax, %eax\n  ret\n"
    ".globl rt_hlongjmp\n.def rt_hlongjmp; .scl 2; .type 32; .endef\n.p2align 4\nrt_hlongjmp:\n"
    "  movl %edx, %eax\n  testl %eax, %eax\n  jnz 1f\n  movl $1, %eax\n1:\n"
    "  movq 0(%rcx), %rbx\n  movq 8(%rcx), %rbp\n  movq 32(%rcx), %rdi\n  movq 40(%rcx), %rsi\n"
    "  movq 48(%rcx), %r12\n  movq 56(%rcx), %r13\n  movq 64(%rcx), %r14\n  movq 72(%rcx), %r15\n"
    "  ldmxcsr 80(%rcx)\n  fldcw 84(%rcx)\n"
    "  movdqu 96(%rcx), %xmm6\n  movdqu 112(%rcx), %xmm7\n  movdqu 128(%rcx), %xmm8\n  movdqu 144(%rcx), %xmm9\n"
    "  movdqu 160(%rcx), %xmm10\n  movdqu 176(%rcx), %xmm11\n  movdqu 192(%rcx), %xmm12\n  movdqu 208(%rcx), %xmm13\n"
    "  movdqu 224(%rcx), %xmm14\n  movdqu 240(%rcx), %xmm15\n"
    "  movq 16(%rcx), %rsp\n  jmpq *24(%rcx)\n");
#elif defined(__x86_64__) && defined(__linux__)
/* System V x86-64 version (see rt.h): same layout. Callee-saved: rbx, rbp, r12-r15 (no xmm), mxcsr / x87 cw.
 * Buffer: 0 rbx, 1 rbp, 2 rsp after return, 3 return address, 4 RT_HSJ_MAGIC, 6-9 r12-r15, 10 mxcsr|fcw. */
#define RT_HSJ_MAGIC 0x4a53485f4d5a5752ull
__asm__(
    ".pushsection .text\n.globl rt_hsetjmp\n.type rt_hsetjmp, @function\n.p2align 4\nrt_hsetjmp:\n"
    "  movq %rbx, 0(%rdi)\n  movq %rbp, 8(%rdi)\n  leaq 8(%rsp), %rdx\n  movq %rdx, 16(%rdi)\n"
    "  movq (%rsp), %rdx\n  movq %rdx, 24(%rdi)\n  movabsq $0x4a53485f4d5a5752, %rdx\n  movq %rdx, 32(%rdi)\n"
    "  movq %r12, 48(%rdi)\n  movq %r13, 56(%rdi)\n  movq %r14, 64(%rdi)\n  movq %r15, 72(%rdi)\n"
    "  stmxcsr 80(%rdi)\n  fnstcw 84(%rdi)\n"
    "  xorl %eax, %eax\n  ret\n.size rt_hsetjmp, .-rt_hsetjmp\n"
    ".globl rt_hlongjmp\n.type rt_hlongjmp, @function\n.p2align 4\nrt_hlongjmp:\n"
    "  movl %esi, %eax\n  testl %eax, %eax\n  jnz 1f\n  movl $1, %eax\n1:\n"
    "  movq 0(%rdi), %rbx\n  movq 8(%rdi), %rbp\n"
    "  movq 48(%rdi), %r12\n  movq 56(%rdi), %r13\n  movq 64(%rdi), %r14\n  movq 72(%rdi), %r15\n"
    "  ldmxcsr 80(%rdi)\n  fldcw 84(%rdi)\n"
    "  movq 16(%rdi), %rsp\n  jmpq *24(%rdi)\n.size rt_hlongjmp, .-rt_hlongjmp\n.popsection\n");
#endif
#define JMP_MAGIC 0x524543534a4d5021ull
RtJmp *rt_setjmp_prepare(Ctx *c, uint64_t gbuf) {
    RtJmp *j = NULL;
    if (ld64(gbuf + 8) == JMP_MAGIC) j = (RtJmp *)(uintptr_t)ld64(gbuf);
    if (!j) { j = calloc(1, sizeof *j); st64(gbuf, (uint64_t)(uintptr_t)j); st64(gbuf + 8, JMP_MAGIC); }
#if defined(__x86_64__) && defined(__linux__)
    j->hb[4] = 0;               /* rt_hsetjmp sets its mark again; __builtin_setjmp leaves it 0 */
#endif
    j->snap = *c;               /* guest registers at the setjmp call (callee-saved ones are what matter) */
    return j;
}
void rt_setjmp_resume(Ctx *c, RtJmp *j) {
    /* called after the host setjmp returned a second time: restore guest callee-saved state, return value */
    for (int i = 19; i <= 30; i++) c->x[i] = j->snap.x[i];
    c->sp = j->snap.sp;
    for (int i = 8; i <= 15; i++) c->v[i] = j->snap.v[i];
    c->x[0] = j->val;
}
static void do_longjmp(Ctx *c, uint64_t gbuf, uint64_t val) {
    if (ld64(gbuf + 8) != JMP_MAGIC) rt_die("longjmp to a jmp_buf that was never set (buffer %#llx, lr=%#llx)",
                                            (unsigned long long)gbuf, (unsigned long long)(c->x[30] - rt_img_base));
    RtJmp *j = (RtJmp *)(uintptr_t)ld64(gbuf);
    j->val = (uint32_t)val ? (uint32_t)val : 1;
    /* the host setjmp keeps the host stack pointer in hb[2]: if it is below the current one, the C frame that ran
     * the setjmp has already returned and jumping there would crash. Say so instead. */
    uintptr_t here = (uintptr_t)__builtin_frame_address(0), saved = (uintptr_t)j->hb[2];
    static int nlog = 0;
    if (nlog < 20 || saved < here) {
        nlog++;
        fprintf(stderr, "[rt] longjmp(buffer %#llx, %d) from guest lr %#llx to the setjmp at %#llx (thread %s)%s\n",
                (unsigned long long)gbuf, (int)j->val, (unsigned long long)(c->x[30] - rt_img_base),
                (unsigned long long)(j->snap.x[30] - rt_img_base), rt_me ? rt_me->name : "?",
                saved < here ? ": that setjmp's frame has already returned" : "");
    }
    if (c->x[30] - rt_img_base == 0x1443970) {   /* the engine's error-drop handler: its message buffer (printed at 0x1443924) */
        static int ne = 0;
        if (ne++ < 40) { char m[600]; const char *src = (const char *)(uintptr_t)(rt_img_base + 0x639ac58); size_t k = 0;
                         for (; k < sizeof m - 1 && src[k]; k++) m[k] = (src[k] >= 32 && src[k] < 127) ? src[k] : ' ';
                         m[k] = 0; fprintf(stderr, "[engine error] error drop: \"%s\"\n", m);
            {   /* who raised it: the guest call chain from the frame-pointer records */
                char chain[400]; int o = 0; uint64_t fp = c->x[29];
                for (int q = 0; q < 12 && fp && !(fp & 7) && !IsBadReadPtr((void *)(uintptr_t)fp, 16); q++) {
                    uint64_t lr2 = ((uint64_t *)(uintptr_t)fp)[1], nfp = ((uint64_t *)(uintptr_t)fp)[0];
                    if (lr2 >= rt_img_base && lr2 < rt_img_base + rt_img_size) o += snprintf(chain + o, sizeof chain - o, " <- 0x%llx", (unsigned long long)(lr2 - rt_img_base));
                    if (nfp <= fp || o > (int)sizeof chain - 24) break; fp = nfp;
                }
                chain[o] = 0; fprintf(stderr, "[engine error]   raised on thread %s via%s\n", rt_me ? rt_me->name : "?", chain);
            }
            /* the client connection the frontend scene needs (0x20ec9c0 drops when it is not in states 3..5) and the
             * online-service socket router that creates it (0x17f5b48: [dw+0x258]) */
            #define RD(a) ((a) && !IsBadReadPtr((void *)(uintptr_t)(a), 8) ? *(uint64_t *)(uintptr_t)(a) : 0)
            uint64_t dw = RD(rt_img_base + 0x5f94c08), router = dw ? RD(dw + 0x258) : 0;
            uint32_t dws = dw && !IsBadReadPtr((void *)(uintptr_t)(dw + 0x5ba0), 4) ? *(uint32_t *)(uintptr_t)(dw + 0x5ba0) : 0xffffffffu;
            uint64_t cl = RD(RD(rt_img_base + 0x56579f8)), conn = cl ? RD(cl + 0x20438) : 0, inner = RD(conn), st = inner ? RD(inner + 0x138) : 0;
            uint32_t sv = st && !IsBadReadPtr((void *)(uintptr_t)(st + 0x28), 4) ? *(uint32_t *)(uintptr_t)(st + 0x28) : 0xffffffffu;
            fprintf(stderr, "[engine error]   online service %#llx (status %d), socket router %#llx; client connection %#llx -> %#llx -> state obj %#llx = %d\n",
                    (unsigned long long)dw, (int)dws, (unsigned long long)router, (unsigned long long)conn, (unsigned long long)inner, (unsigned long long)st, (int)sv);
            #undef RD
        }
    }
    if (saved < here) rt_die("longjmp into a function that has already returned (setjmp at guest %#llx)", (unsigned long long)(j->snap.x[30] - rt_img_base));
#if defined(__x86_64__) && defined(__linux__)
    /* a recompiled file built before the Linux rt_hsetjmp still holds a __builtin_setjmp buffer (no mark) */
    if (j->hb[4] != (void *)(uintptr_t)RT_HSJ_MAGIC) __builtin_longjmp(j->hb, 1);
#endif
    RT_LONGJMP(j->hb);
}
void imp_longjmp(Ctx *c) { do_longjmp(c, c->x[0], c->x[1]); }
void imp_siglongjmp(Ctx *c) { do_longjmp(c, c->x[0], c->x[1]); }
void imp__longjmp(Ctx *c) { do_longjmp(c, c->x[0], c->x[1]); }

/* ---------------- encrypted functions ----------------
 * Functions stored encrypted on disk are compiled as a guard that lands here. Every distinct function
 * is reported once (with the function that called it) on stderr and in encrypted_calls.txt, so we know
 * which ones the game really needs. WZM_ENCRYPTED=stop ends the run at the first one; the default
 * "skip" returns 0 to the caller and keeps going, which is enough to map what gets reached. */
#define ENC_SLOTS 8192
static uint64_t enc_seen[ENC_SLOTS]; static uint32_t enc_hits[ENC_SLOTS];
static volatile int enc_lock; static int enc_mode = -1, enc_distinct; static FILE *enc_file;
void rt_encrypted_call(Ctx *c, uint64_t fn, uint64_t entry) {
    if (enc_mode < 0) { const char *m = getenv("WZM_ENCRYPTED"); enc_mode = (m && !strcmp(m, "stop")) ? 1 : 0; }
    uint64_t lr = c->x[30];
    while (__atomic_exchange_n(&enc_lock, 1, __ATOMIC_ACQUIRE)) { }
    unsigned h = (unsigned)((entry >> 2) * 2654435761u) % ENC_SLOTS; int fresh = 0;
    for (int i = 0; i < ENC_SLOTS; i++, h = (h + 1) % ENC_SLOTS) {
        if (enc_seen[h] == entry) break;
        if (!enc_seen[h]) { enc_seen[h] = entry; fresh = 1; enc_distinct++; break; }
    }
    enc_hits[h]++;
    if (fresh) {
        if (!enc_file) enc_file = fopen("encrypted_calls.txt", "w");
        unsigned long long f = fn - rt_img_base, e = entry - rt_img_base, l = lr - rt_img_base;
        fprintf(stderr, "[enc] call #%d into encrypted function 0x%llx%s (called from 0x%llx)%s\n", enc_distinct, f,
                e != f ? " (secondary entry)" : "", l, enc_mode ? "" : " -> returning 0");
        if (enc_file) { fprintf(enc_file, "%llx entry=%llx caller=%llx\n", f, e, l); fflush(enc_file); }
    }
    __atomic_store_n(&enc_lock, 0, __ATOMIC_RELEASE);
    if (enc_mode) rt_die("stopped at encrypted function 0x%llx (WZM_ENCRYPTED=stop)", (unsigned long long)(fn - rt_img_base));
    c->x[0] = 0; c->v[0] = vzero();
}

/* ---------------- crash reporter ----------------
 * On a hardware fault (access violation, illegal instruction, ...) print what was running: the faulting host
 * address, the recompiled game function it lies in (nearest function start below it), the guest return address
 * of the faulting thread, and every thread's state. Then the process ends as it would have. */
/* Find the translated function (any module) whose host code starts nearest below pc, and name it by module +
 * guest va. Used by the crash reporter and the anti-tamper fault path to pinpoint the faulting guest instruction. */
static const char *rt_locate(uint64_t pc) {
    static char out[128]; const Module *bm = NULL; uint64_t bfn = 0, bva = 0;
    for (int mi = 0; mi < RT_MAX_MODS; mi++) {
        const Module *m = &mods[mi]; if (!m->loaded || !m->tab) continue;
        for (size_t i = 0; i < m->ntab; i++) { uint64_t f = (uint64_t)(uintptr_t)m->tab[i].fn;
            if (f <= pc && f > bfn) { bfn = f; bva = m->tab[i].va; bm = m; } }
    }
    if (bm && pc - bfn < (1u << 22)) snprintf(out, sizeof out, "%s!0x%llx (host +0x%llx)", bm->soname, (unsigned long long)bva, (unsigned long long)(pc - bfn));
    else snprintf(out, sizeof out, "0x%llx (no translated function)", (unsigned long long)pc);
    return out;
}
static void (*nearest_fn(uint64_t pc, uint64_t *va_out))(Ctx *) {
    void (*best)(Ctx *) = NULL; uint64_t bva = 0, bfn = 0;
    for (size_t i = 0; i < rt_fn_count; i++) {
        uint64_t f = (uint64_t)(uintptr_t)rt_fn_table[i].fn;
        if (f <= pc && f > bfn) { bfn = f; best = rt_fn_table[i].fn; bva = rt_fn_table[i].va; }
    }
    if (va_out) *va_out = bva;
    return (best && pc - bfn < (1u << 22)) ? best : NULL;   /* within 4 MB: generated functions are not larger */
}
const char *rt_locate_pub(uint64_t pc) {   /* libgame first (nearest_fn), then the other modules */
    static char o[96]; uint64_t g = 0;
    if (nearest_fn(pc, &g)) { snprintf(o, sizeof o, "libgame!0x%llx", (unsigned long long)g); return o; }
    return rt_locate(pc);
}
int rt_stream_trace;
FILE *rt_strace_file(void) { static FILE *f; if (!f) f = fopen("stream_trace.txt", "w"); return f; }
#ifdef _WIN32
static volatile uint64_t rt_hwbp_addr;
void rt_arm_hwbp(uint64_t addr) {   /* set a write data-breakpoint (DR0, 8 bytes) on the current thread */
    rt_hwbp_addr = addr;
    CONTEXT ctx; memset(&ctx, 0, sizeof ctx); ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    HANDLE t = GetCurrentThread();
    if (!GetThreadContext(t, &ctx)) { fprintf(stderr, "[hwbp] GetThreadContext failed\n"); return; }
    ctx.Dr0 = addr;
    ctx.Dr7 &= ~((DWORD64)0xf << 16);          /* clear RW0/LEN0 */
    ctx.Dr7 |= (DWORD64)1 << 0;                /* L0 enable */
    ctx.Dr7 |= (DWORD64)1 << 16;               /* RW0 = 01 (write) */
    ctx.Dr7 |= (DWORD64)3 << 18;               /* LEN0 = 11 (8 bytes) */
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!SetThreadContext(t, &ctx)) fprintf(stderr, "[hwbp] SetThreadContext failed %lu\n", GetLastError());
    else fprintf(stderr, "[hwbp] armed DR0 on stat_root+0x100 = %#llx (thread %s)\n", (unsigned long long)addr, rt_me ? rt_me->name : "?");
}
#endif
static volatile int crash_once;
static void crash_report(const char *what, uint64_t pc, uint64_t addr) {
    if (__atomic_exchange_n(&crash_once, 1, __ATOMIC_ACQ_REL)) return;
    fprintf(stderr, "\n[crash] %s at host pc %#llx (accessing %#llx)\n", what, (unsigned long long)pc, (unsigned long long)addr);
    uint64_t gva = 0;
    if (nearest_fn(pc, &gva)) fprintf(stderr, "[crash] in (or inlined into) the recompiled game function 0x%llx; the guest return address below shows the active call\n", (unsigned long long)gva);
    else fprintf(stderr, "[crash] not inside recompiled game code (runtime, C library or a driver)\n");
    fprintf(stderr, "[crash] nearest translated function: %s\n", rt_locate(pc));
#ifdef _WIN32
    {   MEMORY_BASIC_INFORMATION mi; memset(&mi, 0, sizeof mi);
        if (VirtualQuery((void *)(uintptr_t)addr, &mi, sizeof mi))
            fprintf(stderr, "[crash] fault address: state %s, protect %#lx, alloc base %p, region %p+%#llx %s\n",
                mi.State == MEM_COMMIT ? "COMMIT" : mi.State == MEM_RESERVE ? "RESERVE(not committed)" : "FREE",
                (unsigned long)mi.Protect, mi.AllocationBase, mi.BaseAddress, (unsigned long long)mi.RegionSize, rt_describe_addr(addr));
    }
#endif
    if (rt_me && rt_me->c) {
        Ctx *c = rt_me->c;
        fprintf(stderr, "[crash] thread #%d %s, guest return address 0x%llx, guest sp %#llx\n", rt_me->id, rt_me->name,
                (unsigned long long)(c->x[30] >= rt_img_base && c->x[30] < rt_img_base + rt_img_size ? c->x[30] - rt_img_base : c->x[30]),
                (unsigned long long)c->sp);
        fprintf(stderr, "[crash] x0=%#llx x1=%#llx x2=%#llx x19=%#llx x20=%#llx\n", (unsigned long long)c->x[0], (unsigned long long)c->x[1],
                (unsigned long long)c->x[2], (unsigned long long)c->x[19], (unsigned long long)c->x[20]);
        for (int i = 3; i <= 28; i++) if (i < 19 || i > 20) fprintf(stderr, "%sx%d=%#llx%s", (i == 3 || i == 21) ? "[crash] " : " ", i, (unsigned long long)c->x[i], (i == 18 || i == 28) ? "\n" : "");
#ifdef _WIN32
        {   /* pseudo-backtrace: values on the guest stack that point into the game's code */
            int hits = 0; fprintf(stderr, "[crash] guest stack code pointers:");
            for (uint64_t p = c->sp & ~7ull; p < (c->sp & ~7ull) + 0x4000 && hits < 48; p += 8) {
                if (IsBadReadPtr((void *)(uintptr_t)p, 8)) break;
                uint64_t v = *(uint64_t *)(uintptr_t)p;
                if (v >= rt_img_base + 0xec4000 && v < rt_img_base + 0x550e9c4 && !(v & 3)) { fprintf(stderr, " %#llx", (unsigned long long)(v - rt_img_base)); hits++; }
            }
            fprintf(stderr, "\n");
        }
#endif
    } else fprintf(stderr, "[crash] on a host thread without guest state\n");
    rt_dump_threads();
    fflush(stderr);
}
#ifdef _WIN32
static int rt_keep_going_on_drm_fault;
static LONG WINAPI crash_veh(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP && rt_hwbp_addr && (ep->ContextRecord->Dr6 & 1)) {
        /* write-watch on the zone loader's stream position: keep a ring of recent writes and, when the
           position first leaves writable memory, dump the ring and a symbolized backtrace of the writer. */
        static uint64_t ring_v[64], ring_pc[64]; static unsigned ring_n; static uint64_t prev; static int dumps;
        uint64_t pc = ep->ContextRecord->Rip, val = 0;
        if (!IsBadReadPtr((void *)(uintptr_t)rt_hwbp_addr, 8)) val = *(volatile uint64_t *)(uintptr_t)rt_hwbp_addr;
        int bad = val > 0x10000 && IsBadWritePtr((void *)(uintptr_t)val, 8);
        int prevbad = prev > 0x10000 && IsBadWritePtr((void *)(uintptr_t)prev, 8);
        if (bad && !prevbad && dumps < 3) { dumps++;
            fprintf(stderr, "[hwbp] ===== stream position left writable memory: %#llx -> %#llx (delta %#llx) =====\n",
                (unsigned long long)prev, (unsigned long long)val, (unsigned long long)(val - prev));
            { MEMORY_BASIC_INFORMATION mi; if (VirtualQuery((void *)(uintptr_t)val, &mi, sizeof mi))
                fprintf(stderr, "[hwbp]   target: state %#lx protect %#lx allocbase %p regionsize %#llx\n", mi.State, mi.Protect, mi.AllocationBase, (unsigned long long)mi.RegionSize);
              if (VirtualQuery((void *)(uintptr_t)prev, &mi, sizeof mi))
                fprintf(stderr, "[hwbp]   prev:   state %#lx protect %#lx allocbase %p base %p regionsize %#llx\n", mi.State, mi.Protect, mi.AllocationBase, mi.BaseAddress, (unsigned long long)mi.RegionSize); }
            unsigned cnt = ring_n < 64 ? ring_n : 64;
            for (unsigned k = 0; k < cnt; k++) { unsigned ix = (ring_n - cnt + k) & 63; uint64_t g = 0;
                if (nearest_fn(ring_pc[ix], &g)) fprintf(stderr, "[hwbp]   ring[-%02u] pos=%#llx by libgame 0x%llx\n", cnt - k, (unsigned long long)ring_v[ix], (unsigned long long)g);
                else fprintf(stderr, "[hwbp]   ring[-%02u] pos=%#llx by %s\n", cnt - k, (unsigned long long)ring_v[ix], rt_locate(ring_pc[ix])); }
            { void *fr[62]; USHORT nf = RtlCaptureStackBackTrace(0, 62, fr, NULL);
              fprintf(stderr, "[hwbp]   writer host pc %#llx; backtrace:\n", (unsigned long long)pc);
              for (USHORT fi = 0; fi < nf; fi++) { uint64_t fpc = (uint64_t)(uintptr_t)fr[fi]; uint64_t g = 0;
                  if (nearest_fn(fpc, &g)) fprintf(stderr, "[hwbp]     [%02d] libgame guest 0x%llx (host %#llx)\n", fi, (unsigned long long)g, (unsigned long long)fpc);
                  else fprintf(stderr, "[hwbp]     [%02d] %s (host %#llx)\n", fi, rt_locate(fpc), (unsigned long long)fpc); } }
            fflush(stderr); }
        ring_v[ring_n & 63] = val; ring_pc[ring_n & 63] = pc; ring_n++; prev = val;
        ep->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const char *w = code == EXCEPTION_ACCESS_VIOLATION ? "access violation" : code == EXCEPTION_ILLEGAL_INSTRUCTION ? "illegal instruction" :
                    code == EXCEPTION_INT_DIVIDE_BY_ZERO ? "integer divide by zero" : code == EXCEPTION_STACK_OVERFLOW ? "stack overflow" :
                    code == EXCEPTION_IN_PAGE_ERROR ? "in-page error" : code == 0xC0000374u ? "heap corruption" : NULL;
    if (!w) return EXCEPTION_CONTINUE_SEARCH;          /* C++/debug exceptions etc. are not ours */
    /* A fault inside a resolved anti-tamper function of libzgslppm.so: abort that call and hand the engine 0, the
     * same outcome the protector's own exit() gets (defeating the mod's tamper checks is sanctioned here). Only
     * while the engine asked us to keep going. rt_prot_active/rt_prot_jb are set around each such call. */
    extern __thread int rt_prot_active; extern __thread void *rt_prot_jb[32];
    if (rt_keep_going_on_drm_fault && rt_prot_active) {
        static volatile int nabort;
        if (nabort < 40) { nabort++;
            uint64_t faddr = ep->ExceptionRecord->NumberParameters >= 2 ? (uint64_t)ep->ExceptionRecord->ExceptionInformation[1] : 0;
            fprintf(stderr, "[drm] fault (%s accessing %#llx) in %s -> aborting its call\n", w, (unsigned long long)faddr,
                    rt_locate((uint64_t)(uintptr_t)ep->ExceptionRecord->ExceptionAddress));
            Ctx *cc = rt_me && rt_me->c ? rt_me->c : NULL;
            if (cc) { fprintf(stderr, "[drm]  ");
                for (int gi = 0; gi < 31; gi++) fprintf(stderr, " x%d=%#llx", gi, (unsigned long long)cc->x[gi]);
                fprintf(stderr, " sp=%#llx\n", (unsigned long long)cc->sp); }
            /* host backtrace: which libzgslppm guest fn / runtime helper is faulting and who called it */
            { void *fr[32]; USHORT nf = RtlCaptureStackBackTrace(0, 32, fr, NULL);
              uint64_t ib, isz; const char *so;
              fprintf(stderr, "[drm]   host backtrace:\n");
              for (USHORT fi = 0; fi < nf; fi++) { uint64_t pc = (uint64_t)(uintptr_t)fr[fi];
                  uint64_t gva = 0; (void)ib; (void)isz; (void)so;
                  const char *loc = rt_locate(pc);
                  if (nearest_fn(pc, &gva)) fprintf(stderr, "[drm]     [%02d] %#llx  libgame guest 0x%llx\n", fi, (unsigned long long)pc, (unsigned long long)gva);
                  else fprintf(stderr, "[drm]     [%02d] %#llx  %s\n", fi, (unsigned long long)pc, loc); }
            }
            fflush(stderr); }
        ep->ContextRecord->Rip = (DWORD64)(uintptr_t)rt_hlongjmp;   /* resume as if rt_hlongjmp(rt_prot_jb, 2) was called */
        ep->ContextRecord->Rcx = (DWORD64)(uintptr_t)rt_prot_jb;
        ep->ContextRecord->Rdx = 2;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    { extern __thread volatile int rt_zone_active; extern __thread void *rt_zone_jb[32];
      if (rt_zone_active && !rt_prot_active && code == EXCEPTION_ACCESS_VIOLATION) {
        static volatile int zn = 0; if (zn < 8) { zn++;
            uint64_t fa = ep->ExceptionRecord->NumberParameters >= 2 ? (uint64_t)ep->ExceptionRecord->ExceptionInformation[1] : 0;
            fprintf(stderr, "[zonesurvive] %s accessing %#llx in %s -> aborting this zone load, continuing\n", w, (unsigned long long)fa,
                rt_locate((uint64_t)(uintptr_t)ep->ExceptionRecord->ExceptionAddress)); fflush(stderr); }
        rt_zone_active = 0;
        ep->ContextRecord->Rip = (DWORD64)(uintptr_t)rt_hlongjmp;
        ep->ContextRecord->Rcx = (DWORD64)(uintptr_t)rt_zone_jb;
        ep->ContextRecord->Rdx = 1;
        return EXCEPTION_CONTINUE_EXECUTION;
      } }
    uint64_t addr = ep->ExceptionRecord->NumberParameters >= 2 ? (uint64_t)ep->ExceptionRecord->ExceptionInformation[1] : 0;
    crash_report(w, (uint64_t)(uintptr_t)ep->ExceptionRecord->ExceptionAddress, addr);
    {   /* [hostcrash] which host module faulted, and the host return addresses on its stack that point into modules */
        static volatile int hc; if (!__atomic_exchange_n(&hc, 1, __ATOMIC_ACQ_REL)) {
            char hs[200]; host_symbol((uint64_t)(uintptr_t)ep->ExceptionRecord->ExceptionAddress, hs, sizeof hs);
            fprintf(stderr, "[crash] host pc: %s\n", hs);
            uint64_t *sp = (uint64_t *)(uintptr_t)ep->ContextRecord->Rsp; int nf = 0;
            MEMORY_BASIC_INFORMATION mi; uint64_t lim = (uint64_t)(uintptr_t)sp + 0x4000;
            if (VirtualQuery(sp, &mi, sizeof mi)) { uint64_t e = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize; if (e < lim) lim = e; }
            for (uint64_t *q = sp; (uint64_t)(uintptr_t)q < lim && nf < 16; q++) {
                HMODULE m = NULL; uint64_t v = *q;
                if (v < 0x10000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)v, &m) || !m) continue;
                host_symbol(v, hs, sizeof hs); fprintf(stderr, "[crash] host stack +%#llx: %s\n", (unsigned long long)((uint64_t)(uintptr_t)q - (uint64_t)(uintptr_t)sp), hs); nf++; }
            fflush(stderr); } }
    { extern void rt_log_flush(void); rt_log_flush(); }
    return EXCEPTION_CONTINUE_SEARCH;
}
void rt_install_crash_reporter(void) {
    ULONG stack_guard = 65536;
    SetThreadStackGuarantee(&stack_guard);
    const char *da = getenv("WZM_DRM_ABORT");   /* abort a faulting anti-tamper call and return 0 (default on; =0 to get a full crash report) */
    rt_keep_going_on_drm_fault = getenv("WZM_NO_EXIT") && !(da && !strcmp(da, "0")) ? 1 : 0;
    AddVectoredExceptionHandler(1, crash_veh);
}
#else
#include <signal.h>
#include <ucontext.h>
static void crash_sig(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_; uint64_t pc = 0;
#if defined(__x86_64__)
    pc = (uint64_t)uc->uc_mcontext.gregs[16];          /* REG_RIP in the x86-64 Linux ABI */
#elif defined(__aarch64__)
    pc = (uint64_t)uc->uc_mcontext.pc;
#endif
    crash_report(sig == SIGSEGV ? "access violation" : sig == SIGILL ? "illegal instruction" : sig == SIGFPE ? "arithmetic fault" : "bus error",
                 pc, (uint64_t)(uintptr_t)si->si_addr);
    signal(sig, SIG_DFL); raise(sig);
}
void rt_install_crash_reporter(void) {
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = crash_sig; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    static uint8_t altstack[1 << 16]; stack_t ss = { altstack, 0, sizeof altstack }; sigaltstack(&ss, NULL);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGFPE, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
}
#endif


/* Minimal SAOUB hooks & helpers (stripped WZM-specific hooks) */
void rt_unwind_note(Ctx *c, uint64_t expected_sp) {
    static volatile int n = 0;
    if (n < 60) {
        n++;
        fprintf(stderr, "[unwind] host frame left: guest sp %#llx (was %#llx at the call), guest lr %#llx\n",
                (unsigned long long)c->sp, (unsigned long long)expected_sp,
                (unsigned long long)(c->x[30] - rt_img_base));
    }
}

uint64_t rt_emutls(Ctx *c, uint64_t k) {
    (void)c; (void)k;
    return 0;
}

int rt_fn_hook(Ctx *c, uint64_t off) {
    (void)c; (void)off;
    return 0;
}

/* ---------------- profile-guided build (build.py --pgo gen, pgo.txt) ----------------
 * An instrumented build counts how often each piece of game code runs. The counts are written to
 * wzm-pgo-<pid>.profraw next to wzm.exe: every minute and when the game ends (it ends with ExitProcess /
 * TerminateProcess, which skip the compiler runtime's own exit handler). The next normal build merges them. */
#ifdef WZM_PGO_GEN
int __llvm_profile_write_file(void);
void __llvm_profile_set_filename(const char *);
#endif
void rt_pgo_start(void) {
#ifdef WZM_PGO_GEN
    __llvm_profile_set_filename("wzm-pgo-%p.profraw");
    fprintf(stderr, "[pgo] instrumented build: counts go to wzm-pgo-<pid>.profraw\n");
#endif
}
void rt_pgo_flush(const char *why) {
#ifdef WZM_PGO_GEN
    static volatile int lk; while (__atomic_exchange_n(&lk, 1, __ATOMIC_ACQUIRE)) { }
    int r = __llvm_profile_write_file();
    fprintf(stderr, "[pgo] profile written (%s): %s\n", why, r == 0 ? "ok" : "FAILED"); fflush(stderr);
    __atomic_store_n(&lk, 0, __ATOMIC_RELEASE);
#else
    (void)why;
#endif
}
