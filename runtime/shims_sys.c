/* shims_sys.c - Linux/AArch64 system call emulation (used by libc syscall() and raw `svc #0`).
 * Numbers are the AArch64 Linux syscall numbers. Core returns -errno on failure. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#include <pthread.h>
#else
#include <unistd.h>
#include <sys/syscall.h>
#include <sched.h>
#include <linux/futex.h>
#endif

void imp_pthread_gettid_np(Ctx *c);
void imp_mmap(Ctx *c); void imp_munmap(Ctx *c);

static int64_t do_futex(uint64_t uaddr, int op, uint32_t val, uint64_t timeout) {
    int cmd = op & 0x7f;                                  /* strip FUTEX_PRIVATE_FLAG / CLOCK_REALTIME */
#ifdef _WIN32
    if (cmd == 0 || cmd == 9) {                           /* WAIT / WAIT_BITSET */
        DWORD ms = INFINITE;
        if (timeout) ms = (DWORD)((int64_t)ld64(timeout) * 1000 + (int64_t)ld64(timeout + 8) / 1000000);
        if (__atomic_load_n((uint32_t *)HP(uaddr), __ATOMIC_SEQ_CST) != val) return -LX_EAGAIN;
        return WaitOnAddress(HP(uaddr), &val, 4, ms) ? 0 : -LX_ETIMEDOUT;
    }
    if (cmd == 1 || cmd == 10) {                          /* WAKE / WAKE_BITSET */
        if (val >= 0x7fffffff) WakeByAddressAll(HP(uaddr)); else for (uint32_t i = 0; i < val; i++) WakeByAddressSingle(HP(uaddr));
        return (int64_t)val;
    }
    return -LX_ENOSYS;
#else
    if (cmd == 0 || cmd == 9 || cmd == 1 || cmd == 10) {
        struct timespec ts, *tp = NULL;
        if (timeout && (cmd == 0 || cmd == 9)) { ts.tv_sec = (time_t)(int64_t)ld64(timeout); ts.tv_nsec = (long)(int64_t)ld64(timeout + 8); tp = &ts; }
        long r = syscall(SYS_futex, HP(uaddr), op, val, tp, NULL, cmd >= 9 ? 0xffffffffu : 0);
        return r < 0 ? -rt_lx_errno(errno) : r;
    }
    return -LX_ENOSYS;
#endif
}

void imp_openat(Ctx *c); void imp_close(Ctx *c); void imp_lseek(Ctx *c); void imp_read(Ctx *c); void imp_write(Ctx *c);
void imp_pread(Ctx *c); void imp_fstatat(Ctx *c); void imp_fstat(Ctx *c); void imp_access(Ctx *c); void imp_fcntl(Ctx *c);
void imp_ioctl(Ctx *c); void imp_mkdir(Ctx *c); void imp_rmdir(Ctx *c); void imp_unlink(Ctx *c); void imp_pipe2(Ctx *c);
void imp_poll(Ctx *c); void imp_uname(Ctx *c);
/* run an import shim with syscall arguments; -1 + errno becomes -errno (Linux numbering) */
static int64_t via(Ctx *c, void (*f)(Ctx *), uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    Ctx t = *c; t.x[0] = a0; t.x[1] = a1; t.x[2] = a2; t.x[3] = a3;
    errno = 0; f(&t);
    int64_t r = (int64_t)t.x[0];
    if (r == -1) return -(int64_t)rt_lx_errno(errno ? errno : 1);
    return r;
}
#define VIA(f, a, b, d, e) via(c, f, (a), (b), (d), (e))
static int64_t sys_core(Ctx *c, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    switch (nr) {
    case 178: { uint64_t s0 = c->x[0]; imp_pthread_gettid_np(c); int64_t r = (int64_t)c->x[0]; c->x[0] = s0; return r; } /* gettid */
    case 172: return 4242;                                /* getpid: same value as the getpid() import */
    case 173: return 1;                                   /* getppid */
    case 174: case 175: case 176: case 177: return 10123; /* getuid/geteuid/getgid/getegid, as the imports */
    /* file system calls made directly with svc go through the same layer as the imports */
    case 56:  return VIA(imp_openat, a0, a1, a2, a3);
    case 57:  return VIA(imp_close, a0, 0, 0, 0);
    case 62:  return VIA(imp_lseek, a0, a1, a2, 0);
    case 63:  { rt_wait_begin(c, "read (syscall)"); int64_t r = VIA(imp_read, a0, a1, a2, 0); rt_wait_end(); return r; }
    case 64:  return VIA(imp_write, a0, a1, a2, 0);
    case 67:  return VIA(imp_pread, a0, a1, a2, a3);
    case 79:  return VIA(imp_fstatat, a0, a1, a2, a3);
    case 80:  return VIA(imp_fstat, a0, a1, 0, 0);
    case 48:  return VIA(imp_access, a1, a2, 0, 0);     /* faccessat(dirfd, path, mode) */
    case 25:  return VIA(imp_fcntl, a0, a1, a2, 0);
    case 29:  return VIA(imp_ioctl, a0, a1, a2, 0);
    case 34:  return VIA(imp_mkdir, a1, a2, 0, 0);      /* mkdirat */
    case 35:  return VIA((a2 & 0x200) ? imp_rmdir : imp_unlink, a1, 0, 0, 0);   /* unlinkat, AT_REMOVEDIR */
    case 59:  return VIA(imp_pipe2, a0, a1, 0, 0);
    case 73: {                                            /* ppoll(fds, n, timespec*, sigmask) */
        int ms = a2 ? (int)((int64_t)ld64(a2) * 1000 + (int64_t)ld64(a2 + 8) / 1000000) : -1;
        rt_wait_begin(c, "ppoll (syscall)"); int64_t r = VIA(imp_poll, a0, a1, (uint64_t)(int64_t)ms, 0); rt_wait_end(); return r; }
    case 17: { const char *cwd = "/"; if (a1 < 2) return -34; memcpy(HP(a0), cwd, 2); return 2; }   /* getcwd */
    case 160: return VIA(imp_uname, a0, 0, 0, 0);
    case 117: return 0;                                   /* ptrace: not traced */
    case 129: case 131: return (a1 == 0 || (nr == 131 && a2 == 0)) ? 0 : -1;   /* kill/tgkill: existence probe ok, signals refused (EPERM) */
    case 134: return 0;                                   /* rt_sigaction: recorded nowhere, accepted */
    case 135: if (a2) memset(HP(a2), 0, 8); return 0;     /* rt_sigprocmask */
    case 220: case 435: return -LX_ENOSYS;                /* clone / clone3: no extra processes */
    case 260: return -10;                                 /* wait4: ECHILD */
    case 93: case 94: fflush(NULL); _Exit((int)a0);       /* exit / exit_group */
    case 98: { int w = ((int)a1 & 0x7f) == 0 || ((int)a1 & 0x7f) == 9; if (w) rt_wait_begin(c, "futex wait");
               int64_t r = do_futex(a0, (int)a1, (uint32_t)a2, a3); if (w) rt_wait_end(); return r; }
    case 278: { uint8_t *p = HP(a0); for (uint64_t i = 0; i < a1; i++) p[i] = (uint8_t)(rand() ^ (rand() >> 8)); return (int64_t)a1; } /* getrandom */
    case 124: /* sched_yield */
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
        return 0;
    case 283: return 0;                                   /* membarrier */
    case 167: return 0;                                   /* prctl */
    case 226: case 233: return 0;                          /* mprotect, madvise */
    case 222: { Ctx t = *c; t.x[0] = a0; t.x[1] = a1; t.x[2] = a2; t.x[3] = a3; t.x[4] = a4; t.x[5] = a5; imp_mmap(&t); return (int64_t)t.x[0]; }
    case 215: { Ctx t = *c; t.x[0] = a0; t.x[1] = a1; imp_munmap(&t); return (int64_t)t.x[0]; }
    case 113: { /* clock_gettime */
        struct timespec t; clock_gettime(a0 == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
        st64(a1, (uint64_t)(int64_t)t.tv_sec); st64(a1 + 8, (uint64_t)(int64_t)t.tv_nsec); return 0; }
    default:
        fprintf(stderr, "[rt] unemulated Linux syscall %llu (args %#llx %#llx %#llx)\n", (unsigned long long)nr,
                (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2);
        return -LX_ENOSYS;
    }
}
/* libc syscall(nr, ...): returns -1 + errno on failure */
void imp_syscall(Ctx *c) {
    int64_t r = sys_core(c, c->x[0], c->x[1], c->x[2], c->x[3], c->x[4], c->x[5], c->x[6]);
    if (r < 0 && r > -4096) { errno = (int)-r; c->x[0] = ~0ull; } else c->x[0] = (uint64_t)r;
}
/* raw svc #0: number in x8, args x0..x5, result (or -errno) in x0 */
static void svc_hook(Ctx *c, uint64_t at) { (void)at; c->x[0] = (uint64_t)sys_core(c, c->x[8], c->x[0], c->x[1], c->x[2], c->x[3], c->x[4], c->x[5]); }
void rt_install_syscalls(void) { extern void (*rt_syscall_hook)(Ctx *, uint64_t); rt_syscall_hook = svc_hook; }
