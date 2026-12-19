/* saoub_compat.c - Clean host compatibility layer & Stage 1 stubs for SAOUB:FORGE PC Port. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Settings stubs (used by shims_io.c / shims_libm_str.c / rt.c) ---- */
const char *rt_setting(const char *sec, const char *key, const char *def) {
    (void)sec; (void)key;
    return def;
}
int rt_setting_int(const char *sec, const char *key, int def) {
    (void)sec; (void)key;
    return def;
}
int rt_settings_gen(void) { return 0; }

/* ---- Logging flush ---- */
void rt_log_flush(void) { fflush(stderr); fflush(stdout); }

/* ---- Vulkan stubs (SAOUB uses OpenGL ES 2/3, not Vulkan) ---- */
int rt_vk_init(void) { return 0; }
uint64_t rt_vk_dlsym(const char *name) { (void)name; return 0; }
int rt_vk_probe_memory(uint64_t *total, uint64_t *avail, char *name, size_t n) {
    if (total) *total = 4ull << 30;
    if (avail) *avail = 4ull << 30;
    if (name && n) snprintf(name, n, "SAOUB-ANGLE-GPU");
    return 1;
}

/* ---- OpenSL ES Interface ID data symbols (Stage 1 placeholder, wired in Stage 4) ---- */
typedef struct { uint32_t d1; uint16_t d2, d3, d4; uint8_t d5[6]; } SLInterfaceID_;
static const SLInterfaceID_ g_sl_iid_engine  = { 0x8d97c260, 0x6d44, 0x11db, 0x97db, {0x00,0x02,0xa5,0xd5,0xc5,0x1b} };
static const SLInterfaceID_ g_sl_iid_play    = { 0xef0bd9c0, 0x731f, 0x11db, 0x896e, {0x00,0x02,0xa5,0xd5,0xc5,0x1b} };
static const SLInterfaceID_ g_sl_iid_volume  = { 0x09e8ede0, 0x7332, 0x11db, 0x96f6, {0x00,0x02,0xa5,0xd5,0xc5,0x1b} };
static const SLInterfaceID_ g_sl_iid_seek    = { 0xd43135a0, 0x7333, 0x11db, 0x8984, {0x00,0x02,0xa5,0xd5,0xc5,0x1b} };
static const SLInterfaceID_ g_sl_iid_sbq     = { 0x198e4940, 0xc5d7, 0x11df, 0xa2a6, {0x00,0x02,0xa5,0xd5,0xc5,0x1b} };
static const SLInterfaceID_ g_sl_iid_meta    = { 0xaa5b1f80, 0x7333, 0x11db, 0x97db, {0x00,0x02,0xa5,0xd5,0xc5,0x1b} };
static const SLInterfaceID_ g_sl_iid_pref    = { 0x2a41ee80, 0x7333, 0x11db, 0xa185, {0x00,0x02,0xa5,0xd5,0xc5,0x1b} };

static const void *g_sl_ptr_engine = &g_sl_iid_engine;
static const void *g_sl_ptr_play   = &g_sl_iid_play;
static const void *g_sl_ptr_volume = &g_sl_iid_volume;
static const void *g_sl_ptr_seek   = &g_sl_iid_seek;
static const void *g_sl_ptr_sbq    = &g_sl_iid_sbq;
static const void *g_sl_ptr_meta   = &g_sl_iid_meta;
static const void *g_sl_ptr_pref   = &g_sl_iid_pref;

/* Wrapper around rt_data_import to also resolve OpenSL ES IID data imports */
extern uint64_t rt_data_import(const char *name);
uint64_t saoub_data_import(const char *name) {
    if (!strcmp(name, "SL_IID_ENGINE"))                  return (uint64_t)(uintptr_t)&g_sl_ptr_engine;
    if (!strcmp(name, "SL_IID_PLAY"))                    return (uint64_t)(uintptr_t)&g_sl_ptr_play;
    if (!strcmp(name, "SL_IID_VOLUME"))                  return (uint64_t)(uintptr_t)&g_sl_ptr_volume;
    if (!strcmp(name, "SL_IID_SEEK"))                    return (uint64_t)(uintptr_t)&g_sl_ptr_seek;
    if (!strcmp(name, "SL_IID_ANDROIDSIMPLEBUFFERQUEUE"))return (uint64_t)(uintptr_t)&g_sl_ptr_sbq;
    if (!strcmp(name, "SL_IID_METADATAEXTRACTION"))      return (uint64_t)(uintptr_t)&g_sl_ptr_meta;
    if (!strcmp(name, "SL_IID_PREFETCHSTATUS"))          return (uint64_t)(uintptr_t)&g_sl_ptr_pref;
    return rt_data_import(name);
}

void saoub_set_apk_path(const char *p) { (void)p; }

/* Temporary C++ operator new/delete shims until elfmodel.py resolves self-PLT directly */
extern void *rt_galloc(size_t size, size_t align);
extern void rt_gfree(void *p);
void imp__Znwm(Ctx *c)  { size_t n = (size_t)c->x[0]; c->x[0] = (uint64_t)(uintptr_t)rt_galloc(n ? n : 1, 16); }
void imp__Znam(Ctx *c)  { size_t n = (size_t)c->x[0]; c->x[0] = (uint64_t)(uintptr_t)rt_galloc(n ? n : 1, 16); }
void imp__ZdlPv(Ctx *c) { rt_gfree((void *)(uintptr_t)c->x[0]); }
void imp__ZdaPv(Ctx *c) { rt_gfree((void *)(uintptr_t)c->x[0]); }

