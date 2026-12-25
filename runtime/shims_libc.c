/* shims_libc.c - host implementations of bionic libc imports.
 * Calling convention: AAPCS64 integer args in x0..x7, result in x0.
 * Guest pointers are host pointers, so most functions forward directly. */
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])

void imp_memcpy(Ctx *c)  { memcpy(P(0), P(1), (size_t)A(2)); }            /* returns x0 unchanged */
void imp_memmove(Ctx *c) { memmove(P(0), P(1), (size_t)A(2)); }
void imp_memset(Ctx *c)  { memset(P(0), (int)A(1), (size_t)A(2)); }
void imp_memcmp(Ctx *c)  { c->x[0] = (uint64_t)(int64_t)memcmp(P(0), P(1), (size_t)A(2)); }
void imp_strlen(Ctx *c)  { c->x[0] = strlen((const char *)P(0)); }
void imp_strcmp(Ctx *c)  { c->x[0] = (uint64_t)(int64_t)strcmp(P(0), P(1)); }
void imp_strncmp(Ctx *c) { c->x[0] = (uint64_t)(int64_t)strncmp(P(0), P(1), (size_t)A(2)); }
void imp_strcpy(Ctx *c)  { strcpy(P(0), P(1)); }
void imp_strchr(Ctx *c)  { c->x[0] = (uint64_t)(uintptr_t)strchr(P(0), (int)A(1)); }
void imp_abort(Ctx *c)   { fprintf(stderr, "[guest] abort() lr=%#llx\n", (unsigned long long)(c ? (c->x[30] - rt_img_base) : 0)); rt_report_caller(c, "abort"); fflush(stderr); abort(); }
/* fortified variants used by Android builds (_FORTIFY_SOURCE) */
void imp___memcpy_chk(Ctx *c) { memcpy(P(0), P(1), (size_t)A(2)); }
void imp___memmove_chk(Ctx *c) { memmove(P(0), P(1), (size_t)A(2)); }
void imp___memset_chk(Ctx *c) { memset(P(0), (int)A(1), (size_t)A(2)); }
void imp___strlen_chk(Ctx *c) { c->x[0] = strlen((const char *)P(0)); }

/* ---------------- guest heap ----------------
 * Every guest allocation carries a 32-byte header {magic, host pointer, size} right before it,
 * so free/realloc work for malloc, calloc and the aligned variants alike on Linux and Windows,
 * and double-frees or non-galloc frees never crash ntdll with STATUS_HEAP_CORRUPTION (0xc0000374). */
#define GALLOC_MAGIC 0x53414F47414C4C4FULL
#define GALLOC_FREED 0xDEAD53414F465245ULL

void *rt_galloc(size_t size, size_t align) {
    if (align < 16) align = 16;
    uint8_t *raw = malloc(size + align + 32);
    if (!raw) return NULL;
    uintptr_t p = ((uintptr_t)raw + 32 + align - 1) & ~(uintptr_t)(align - 1);
    ((uint64_t *)p)[-3] = GALLOC_MAGIC;
    ((void **)p)[-2] = raw;
    ((size_t *)p)[-1] = size;
    return (void *)p;
}
void rt_gfree(void *p) {
    if (!p) return;
    uint64_t m = ((uint64_t *)p)[-3];
    if (m == GALLOC_MAGIC) {
        ((uint64_t *)p)[-3] = GALLOC_FREED;
        void *raw = ((void **)p)[-2];
        ((void **)p)[-2] = NULL;
        free(raw);
    } else if (m == GALLOC_FREED) {
        static int nlog = 0;
        if (nlog < 10) { fprintf(stderr, "[heap] guarded double-free(%p)\n", p); nlog++; }
    } else {
        /* Fallback for pointers returned by host shims (e.g. strdup/malloc without galloc header) */
        static int nlog = 0;
        if (nlog < 10) { fprintf(stderr, "[heap] guarded non-galloc free(%p, hdr=%#llx)\n", p, (unsigned long long)m); nlog++; }
    }
}
size_t rt_gsize(void *p) {
    if (!p || ((uint64_t *)p)[-3] != GALLOC_MAGIC) return 0;
    return ((size_t *)p)[-1];
}
void imp_malloc(Ctx *c)  { c->x[0] = (uint64_t)(uintptr_t)rt_galloc((size_t)A(0), 16); }
void imp_calloc(Ctx *c)  { size_t n = (size_t)A(0) * (size_t)A(1); void *p = rt_galloc(n, 16); if (p) memset(p, 0, n); c->x[0] = (uint64_t)(uintptr_t)p; }
void imp_free(Ctx *c)    { rt_gfree(P(0)); }
void imp_realloc(Ctx *c) {
    void *old = P(0); size_t n = (size_t)A(1);
    if (!old) { c->x[0] = (uint64_t)(uintptr_t)rt_galloc(n, 16); return; }
    if (!n) { rt_gfree(old); c->x[0] = 0; return; }
    void *p = rt_galloc(n, 16); if (p) { size_t o = rt_gsize(old); memcpy(p, old, o < n ? o : n); rt_gfree(old); }
    c->x[0] = (uint64_t)(uintptr_t)p;
}
