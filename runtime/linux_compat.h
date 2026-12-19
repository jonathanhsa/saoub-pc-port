/* linux_compat.h - the few Win32 calls the runtime uses outside its _WIN32 blocks, for the native Linux build.
 * Included by rt.c, shims_io.c, shims_vulkan.c and shims_window.c when _WIN32 is not defined (Windows uses the real ones).
 *   IsBadReadPtr / IsBadWritePtr  -> process_vm_readv / process_vm_writev on our own process (EFAULT = bad, no signal)
 *   VirtualAlloc / VirtualFree    -> mmap / mprotect / munmap (reserve = PROT_NONE, commit = read/write)
 *   VirtualQuery                  -> the region from /proc/self/maps
 *   Interlocked*, Sleep           -> GCC atomics, nanosleep */
#ifndef WZM_LINUX_COMPAT_H
#define WZM_LINUX_COMPAT_H
#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/types.h>
/* declared here: _GNU_SOURCE (which exposes them in <sys/uio.h>) comes too late once rt.h pulled in the libc headers */
extern ssize_t process_vm_readv(pid_t, const struct iovec *, unsigned long, const struct iovec *, unsigned long, unsigned long);
extern ssize_t process_vm_writev(pid_t, const struct iovec *, unsigned long, const struct iovec *, unsigned long, unsigned long);

typedef size_t SIZE_T;
typedef unsigned int DWORD;
typedef int BOOL;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#define MEM_COMMIT   0x00001000
#define MEM_RESERVE  0x00002000
#define MEM_DECOMMIT 0x00004000
#define MEM_RELEASE  0x00008000
#define MEM_FREE     0x00010000
#define PAGE_NOACCESS          0x01
#define PAGE_READONLY          0x02
#define PAGE_READWRITE         0x04
#define PAGE_EXECUTE           0x10
#define PAGE_EXECUTE_READ      0x20
#define PAGE_EXECUTE_READWRITE 0x40

typedef struct {
    void *BaseAddress, *AllocationBase; DWORD AllocationProtect; SIZE_T RegionSize; DWORD State, Protect, Type;
} MEMORY_BASIC_INFORMATION;

static inline size_t lc_page(void) { static size_t p; if (!p) { long v = sysconf(_SC_PAGESIZE); p = v > 0 ? (size_t)v : 4096; } return p; }

/* 1 = some byte of [p, p+n) cannot be read (Win32 semantics: nonzero = bad) */
static inline int IsBadReadPtr(const void *p, size_t n) {
    if (!p) return 1; if (!n) return 0;
    uintptr_t a = (uintptr_t)p, e = a + n, pg = lc_page();
    if (e < a) return 1;
    for (uintptr_t q = a; q < e; q = (q | (pg - 1)) + 1) {
        unsigned char b; struct iovec l = { &b, 1 }, r = { (void *)q, 1 };
        if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != 1) return 1;
    }
    return 0;
}
/* 1 = some byte of [p, p+n) cannot be written; each page's first byte is read and written back unchanged */
static inline int IsBadWritePtr(void *p, size_t n) {
    if (!p) return 1; if (!n) return 0;
    uintptr_t a = (uintptr_t)p, e = a + n, pg = lc_page();
    if (e < a) return 1;
    for (uintptr_t q = a; q < e; q = (q | (pg - 1)) + 1) {
        unsigned char b; struct iovec l = { &b, 1 }, r = { (void *)q, 1 };
        if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != 1) return 1;
        if (process_vm_writev(getpid(), &l, 1, &r, 1, 0) != 1) return 1;
    }
    return 0;
}

static inline int lc_prot(DWORD p) {
    switch (p & 0xff) {
    case PAGE_NOACCESS: return PROT_NONE;
    case PAGE_READONLY: return PROT_READ;
    case PAGE_EXECUTE: return PROT_EXEC;
    case PAGE_EXECUTE_READ: return PROT_READ | PROT_EXEC;
    case PAGE_EXECUTE_READWRITE: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return PROT_READ | PROT_WRITE;
    }
}
static inline void *VirtualAlloc(void *addr, SIZE_T size, DWORD type, DWORD prot) {
    if (!size) return NULL;
    size_t pg = lc_page(); uintptr_t a = (uintptr_t)addr & ~(uintptr_t)(pg - 1);
    size_t len = (size + ((uintptr_t)addr - a) + pg - 1) & ~(pg - 1);
    if (!(type & MEM_RESERVE) && addr)   /* commit inside an earlier reservation */
        return mprotect((void *)a, len, lc_prot(prot)) == 0 ? addr : NULL;
    int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
    if (addr) fl |= MAP_FIXED_NOREPLACE;
#endif
    void *m = mmap(addr ? (void *)a : NULL, len, (type & MEM_COMMIT) ? lc_prot(prot) : PROT_NONE, fl, -1, 0);
    if (m == MAP_FAILED) return NULL;
    if (addr && (uintptr_t)m != a) { munmap(m, len); return NULL; }
    return m;
}
static inline BOOL VirtualFree(void *addr, SIZE_T size, DWORD type) {
    if (!addr) return FALSE;
    if (type & MEM_DECOMMIT) return mprotect(addr, size, PROT_NONE) == 0 && madvise(addr, size, MADV_DONTNEED) == 0;
    /* MEM_RELEASE passes size 0 on Windows: the whole reservation; here the caller's mapping must be unmapped by
     * its length, so a 0 size releases what /proc/self/maps lists from addr on */
    if (!size) {
        FILE *f = fopen("/proc/self/maps", "r"); if (!f) return FALSE;
        char line[512]; uintptr_t lo, hi; size_t len = 0;
        while (fgets(line, sizeof line, f)) if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && lo == (uintptr_t)addr) { len = hi - lo; break; }
        fclose(f); if (!len) return FALSE; size = len;
    }
    return munmap(addr, size) == 0;
}
static inline SIZE_T VirtualQuery(const void *p, MEMORY_BASIC_INFORMATION *mi, SIZE_T sz) {
    if (!mi || sz < sizeof *mi) return 0;
    memset(mi, 0, sizeof *mi);
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)(lc_page() - 1), next = 0;
    FILE *f = fopen("/proc/self/maps", "r"); if (!f) return 0;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        uintptr_t lo, hi; char perm[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) != 3) continue;
        if (a >= lo && a < hi) {
            int r = perm[0] == 'r', w = perm[1] == 'w', x = perm[2] == 'x';
            mi->BaseAddress = (void *)a; mi->AllocationBase = (void *)lo; mi->RegionSize = hi - a;
            mi->Protect = mi->AllocationProtect = !r && !w && !x ? PAGE_NOACCESS : x ? (w ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ) : (w ? PAGE_READWRITE : PAGE_READONLY);
            mi->State = (!r && !w && !x) ? MEM_RESERVE : MEM_COMMIT; mi->Type = 0x20000;   /* MEM_PRIVATE */
            fclose(f); return sizeof *mi;
        }
        if (lo > a && (!next || lo < next)) next = lo;
    }
    fclose(f);
    mi->BaseAddress = (void *)a; mi->State = MEM_FREE; mi->Protect = PAGE_NOACCESS; mi->RegionSize = next ? next - a : lc_page();
    return sizeof *mi;
}

static inline void Sleep(DWORD ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; while (nanosleep(&t, &t) && errno == EINTR) {} }
#define InterlockedIncrement(p)            __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedDecrement(p)            __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedExchange(p, v)          __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedExchangeAdd(p, v)       __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedCompareExchange(p, v, c) __sync_val_compare_and_swap((p), (c), (v))
static inline DWORD GetTickCount(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (DWORD)(t.tv_sec * 1000ull + t.tv_nsec / 1000000); }
static inline uint64_t GetTickCount64(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000; }
static inline DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }
#endif
#endif
