/* shims_gles.c - Complete EGL + OpenGL ES 2.0/3.0 shim via ANGLE (libEGL.dll + libGLESv2.dll).
 * Handles all 108 GL/EGL imports of SAOUB libapp.so with exact AAPCS64 calling convention:
 *   - Integer/pointer args 0..7 in c->x[0..7], 8th+ on guest stack ld64(c->sp + 8*(i-8))
 *   - Float args 0..7 in c->v[0..7].f[0]
 *   - Integer/pointer return in c->x[0]
 */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#endif

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef signed char GLbyte;
typedef short GLshort;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef unsigned short GLushort;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef float GLclampf;
typedef void GLvoid;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;
typedef char GLchar;

/* ---- Minimal EGL types & constants ---- */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef void *EGLNativeWindowType;
typedef void *EGLNativeDisplayType;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

#define EGL_DEFAULT_DISPLAY       ((EGLNativeDisplayType)0)
#define EGL_NO_DISPLAY            ((EGLDisplay)0)
#define EGL_NO_SURFACE            ((EGLSurface)0)
#define EGL_NO_CONTEXT            ((EGLContext)0)
#define EGL_NONE                  0x3038
#define EGL_SURFACE_TYPE          0x3033
#define EGL_WINDOW_BIT            0x0004
#define EGL_RENDERABLE_TYPE       0x3040
#define EGL_OPENGL_ES2_BIT        0x0004
#define EGL_OPENGL_ES3_BIT        0x0040
#define EGL_RED_SIZE              0x3024
#define EGL_GREEN_SIZE            0x3023
#define EGL_BLUE_SIZE             0x3022
#define EGL_ALPHA_SIZE            0x3021
#define EGL_DEPTH_SIZE            0x3025
#define EGL_STENCIL_SIZE          0x3026
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_OPENGL_ES_API         0x30A0

/* ---- Dynamic ANGLE loader ---- */
static HMODULE g_egl_mod = NULL;
static HMODULE g_gles_mod = NULL;
static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLContext g_ctx = EGL_NO_CONTEXT;

typedef EGLDisplay (__stdcall *PFN_eglGetDisplay)(EGLNativeDisplayType);
typedef EGLBoolean (__stdcall *PFN_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (__stdcall *PFN_eglBindAPI)(EGLenum);
typedef EGLBoolean (__stdcall *PFN_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLSurface (__stdcall *PFN_eglCreateWindowSurface)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
typedef EGLContext (__stdcall *PFN_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLBoolean (__stdcall *PFN_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLBoolean (__stdcall *PFN_eglSwapBuffers)(EGLDisplay, EGLSurface);
typedef EGLBoolean (__stdcall *PFN_eglSwapInterval)(EGLDisplay, EGLint);
typedef EGLint     (__stdcall *PFN_eglGetError)(void);
typedef void *     (__stdcall *PFN_eglGetProcAddress)(const char *);

static PFN_eglSwapBuffers p_eglSwapBuffers = NULL;
static PFN_eglGetProcAddress p_eglGetProcAddress = NULL;
extern void saoub_upscale_init(void *(*sym_loader)(const char *));
extern void saoub_upscale_set_sizes(int render_w, int render_h, int client_w, int client_h);
extern GLuint saoub_upscale_remap_fbo(GLuint fb);
extern void saoub_upscale_present(void);

static void *gl_sym(const char *name) {
    void *p = NULL;
    if (g_gles_mod) p = (void *)GetProcAddress(g_gles_mod, name);
    if (!p && p_eglGetProcAddress) p = p_eglGetProcAddress(name);
    return p;
}

int saoub_egl_init(void *hwnd) {
    g_egl_mod = LoadLibraryA("libEGL.dll");
    g_gles_mod = LoadLibraryA("libGLESv2.dll");
    if (!g_egl_mod || !g_gles_mod) {
        fprintf(stderr, "[egl] ERROR: failed to load libEGL.dll / libGLESv2.dll (err=%lu)\n", (unsigned long)GetLastError());
        return 0;
    }
    PFN_eglGetDisplay pGetDisplay = (PFN_eglGetDisplay)GetProcAddress(g_egl_mod, "eglGetDisplay");
    PFN_eglInitialize pInit = (PFN_eglInitialize)GetProcAddress(g_egl_mod, "eglInitialize");
    PFN_eglBindAPI pBindAPI = (PFN_eglBindAPI)GetProcAddress(g_egl_mod, "eglBindAPI");
    PFN_eglChooseConfig pChoose = (PFN_eglChooseConfig)GetProcAddress(g_egl_mod, "eglChooseConfig");
    PFN_eglCreateWindowSurface pCreateSurf = (PFN_eglCreateWindowSurface)GetProcAddress(g_egl_mod, "eglCreateWindowSurface");
    PFN_eglCreateContext pCreateCtx = (PFN_eglCreateContext)GetProcAddress(g_egl_mod, "eglCreateContext");
    PFN_eglMakeCurrent pMakeCurrent = (PFN_eglMakeCurrent)GetProcAddress(g_egl_mod, "eglMakeCurrent");
    PFN_eglSwapInterval pSwapInt = (PFN_eglSwapInterval)GetProcAddress(g_egl_mod, "eglSwapInterval");
    PFN_eglGetError pGetErr = (PFN_eglGetError)GetProcAddress(g_egl_mod, "eglGetError");
    p_eglSwapBuffers = (PFN_eglSwapBuffers)GetProcAddress(g_egl_mod, "eglSwapBuffers");
    p_eglGetProcAddress = (PFN_eglGetProcAddress)GetProcAddress(g_egl_mod, "eglGetProcAddress");

    g_dpy = pGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (!g_dpy || !pInit(g_dpy, &maj, &min)) {
        fprintf(stderr, "[egl] eglInitialize failed (err=0x%x)\n", pGetErr ? pGetErr() : 0);
        return 0;
    }
    pBindAPI(EGL_OPENGL_ES_API);

    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = NULL; EGLint ncfg = 0;
    if (!pChoose(g_dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        fprintf(stderr, "[egl] eglChooseConfig failed (err=0x%x)\n", pGetErr ? pGetErr() : 0);
        return 0;
    }
    g_surf = pCreateSurf(g_dpy, cfg, (EGLNativeWindowType)hwnd, NULL);
    if (!g_surf) {
        fprintf(stderr, "[egl] eglCreateWindowSurface failed (err=0x%x)\n", pGetErr ? pGetErr() : 0);
        return 0;
    }
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    g_ctx = pCreateCtx(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (!g_ctx) {
        const EGLint ctx2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
        g_ctx = pCreateCtx(g_dpy, cfg, EGL_NO_CONTEXT, ctx2);
    }
    if (!g_ctx || !pMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
        fprintf(stderr, "[egl] eglCreateContext/MakeCurrent failed (err=0x%x)\n", pGetErr ? pGetErr() : 0);
        return 0;
    }
    {
        const char *vs = getenv("SAOUB_VSYNC");
        const char *fg = getenv("SAOUB_FRAMEGEN");
        int vsync = vs ? atoi(vs) : 1;
        if (fg && atoi(fg) >= 2) vsync = 0; /* Unblock swap for 2X/3X optical-flow FrameGen */
        if (pSwapInt) pSwapInt(g_dpy, vsync ? 1 : 0);
    }

    typedef const GLubyte *(__stdcall *PFN_glGetString)(GLenum);
    PFN_glGetString pStr = (PFN_glGetString)gl_sym("glGetString");
    fprintf(stderr, "[egl] ANGLE initialized (EGL %d.%d) | Renderer: %s | Version: %s\n",
            maj, min,
            pStr ? (const char *)pStr(0x1F01) : "?",
            pStr ? (const char *)pStr(0x1F02) : "?");
    saoub_upscale_init(gl_sym);
    return 1;
}

void saoub_egl_swap_raw(void) {
    if (p_eglSwapBuffers && g_dpy && g_surf) p_eglSwapBuffers(g_dpy, g_surf);
}

void saoub_egl_swap(void) {
    saoub_upscale_present();
    if (p_eglSwapBuffers && g_dpy && g_surf) p_eglSwapBuffers(g_dpy, g_surf);
}

void saoub_dump_bmp(const char *path, int w, int h) {
    typedef void (__stdcall *PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
    PFN_glReadPixels pRead = (PFN_glReadPixels)gl_sym("glReadPixels");
    if (!pRead || w <= 0 || h <= 0) return;
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
    if (!rgba) return;
    pRead(0, 0, w, h, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, rgba);
    FILE *f = fopen(path, "wb");
    if (f) {
        uint32_t row = (uint32_t)(w * 3);
        uint32_t img_sz = row * (uint32_t)h;
        uint8_t hdr[54] = { 'B','M' };
        uint32_t fsz = 54 + img_sz;
        memcpy(hdr + 2, &fsz, 4);
        uint32_t off = 54; memcpy(hdr + 10, &off, 4);
        uint32_t dib = 40; memcpy(hdr + 14, &dib, 4);
        int32_t bw = w, bh = h; memcpy(hdr + 18, &bw, 4); memcpy(hdr + 22, &bh, 4);
        uint16_t pl = 1, bpp = 24; memcpy(hdr + 26, &pl, 2); memcpy(hdr + 28, &bpp, 2);
        memcpy(hdr + 34, &img_sz, 4);
        fwrite(hdr, 1, 54, f);
        uint8_t *line = (uint8_t *)malloc(row);
        if (line) {
            for (int y = 0; y < h; y++) {
                for (int x = 0; x < w; x++) {
                    size_t i = ((size_t)y * (size_t)w + (size_t)x) * 4;
                    line[x * 3 + 0] = rgba[i + 2]; /* B */
                    line[x * 3 + 1] = rgba[i + 1]; /* G */
                    line[x * 3 + 2] = rgba[i + 0]; /* R */
                }
                fwrite(line, 1, row, f);
            }
            free(line);
        }
        fclose(f);
        fprintf(stderr, "[gfx] saved framebuffer snapshot to %s (%dx%d)\n", path, w, h);
    }
    free(rgba);
}

/* ---- Helpers for AAPCS64 args ---- */
#define I(n) ((GLint)(int32_t)c->x[n])
#define U(n) ((GLuint)(uint32_t)c->x[n])
#define B(n) ((GLboolean)(c->x[n] & 0xff))
#define P(n) ((void *)(uintptr_t)c->x[n])
#define F(n) (c->v[n].f[0])
#define S(n) (ld64(c->sp + 8ull * (n)))

#define GL_PROC(ret, name, ...) \
    typedef ret (__stdcall *PFN_##name)(__VA_ARGS__); \
    static PFN_##name fn_##name = NULL; \
    if (!fn_##name) fn_##name = (PFN_##name)gl_sym(#name);

/* ---- GLES3 / OES extension shims returned by eglGetProcAddress ---- */
static void ext_glGenVertexArrays(Ctx *c) {
    typedef void (__stdcall *PFN)(GLsizei, GLuint *);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glGenVertexArrays");
    if (!fn) fn = (PFN)gl_sym("glGenVertexArraysOES");
    if (fn) fn(I(0), (GLuint *)P(1));
}
static void ext_glDeleteVertexArrays(Ctx *c) {
    typedef void (__stdcall *PFN)(GLsizei, const GLuint *);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glDeleteVertexArrays");
    if (!fn) fn = (PFN)gl_sym("glDeleteVertexArraysOES");
    if (fn) fn(I(0), (const GLuint *)P(1));
}
static void ext_glBindVertexArray(Ctx *c) {
    typedef void (__stdcall *PFN)(GLuint);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glBindVertexArray");
    if (!fn) fn = (PFN)gl_sym("glBindVertexArrayOES");
    if (fn) fn(U(0));
}
static void ext_glIsVertexArray(Ctx *c) {
    typedef GLboolean (__stdcall *PFN)(GLuint);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glIsVertexArray");
    if (!fn) fn = (PFN)gl_sym("glIsVertexArrayOES");
    c->x[0] = fn ? fn(U(0)) : 0;
}
static void ext_glDrawArraysInstanced(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLint, GLsizei, GLsizei);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glDrawArraysInstanced");
    if (fn) fn(U(0), I(1), I(2), I(3));
}
static void ext_glDrawElementsInstanced(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLsizei, GLenum, const void *, GLsizei);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glDrawElementsInstanced");
    if (fn) fn(U(0), I(1), U(2), P(3), I(4));
}
static void ext_glVertexAttribDivisor(Ctx *c) {
    typedef void (__stdcall *PFN)(GLuint, GLuint);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glVertexAttribDivisor");
    if (fn) fn(U(0), U(1));
}
static void ext_glMapBufferRange(Ctx *c) {
    typedef void *(__stdcall *PFN)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glMapBufferRange");
    c->x[0] = (uint64_t)(uintptr_t)(fn ? fn(U(0), (GLintptr)c->x[1], (GLsizeiptr)c->x[2], U(3)) : NULL);
}
static void ext_glUnmapBuffer(Ctx *c) {
    typedef GLboolean (__stdcall *PFN)(GLenum);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glUnmapBuffer");
    c->x[0] = fn ? fn(U(0)) : 0;
}
static void ext_glDiscardFramebufferEXT(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLsizei, const GLenum *);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glInvalidateFramebuffer");
    if (fn) fn(U(0), I(1), (const GLenum *)P(2));
}
static void ext_glBlitFramebuffer(Ctx *c) {
    typedef void (__stdcall *PFN)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glBlitFramebuffer");
    if (fn) fn(I(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7), (GLbitfield)S(0), (GLenum)S(1));
}
static void ext_glRenderbufferStorageMultisample(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glRenderbufferStorageMultisample");
    if (fn) fn(U(0), I(1), U(2), I(3), I(4));
}
static void ext_glGetStringi(Ctx *c) {
    typedef const GLubyte *(__stdcall *PFN)(GLenum, GLuint);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glGetStringi");
    c->x[0] = (uint64_t)(uintptr_t)(fn ? fn(U(0), U(1)) : NULL);
}
static void ext_glTexStorage2D(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glTexStorage2D");
    if (fn) fn(U(0), I(1), U(2), I(3), I(4));
}
static void ext_glDrawBuffers(Ctx *c) {
    typedef void (__stdcall *PFN)(GLsizei, const GLenum *);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glDrawBuffers");
    if (fn) fn(I(0), (const GLenum *)P(1));
}
static void ext_glReadBuffer(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glReadBuffer");
    if (fn) fn(U(0));
}
static void ext_glTexImage3D(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glTexImage3D");
    if (fn) fn(U(0), I(1), I(2), I(3), I(4), I(5), I(6), U(7), (GLenum)S(0), (const void *)(uintptr_t)S(1));
}
static void ext_glTexSubImage3D(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void *);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glTexSubImage3D");
    if (fn) fn(U(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7), (GLenum)S(0), (GLenum)S(1), (const void *)(uintptr_t)S(2));
}
static void ext_glFramebufferTextureLayer(Ctx *c) {
    typedef void (__stdcall *PFN)(GLenum, GLenum, GLuint, GLint, GLint);
    static PFN fn = NULL;
    if (!fn) fn = (PFN)gl_sym("glFramebufferTextureLayer");
    if (fn) fn(U(0), U(1), U(2), I(3), I(4));
}

extern void imp_glMapBufferOES(Ctx *c);
extern void imp_glUnmapBufferOES(Ctx *c);

static const struct { const char *name; void (*fn)(Ctx *); } g_gl_exts[] = {
    { "glGenVertexArrays",                   ext_glGenVertexArrays },
    { "glGenVertexArraysOES",                ext_glGenVertexArrays },
    { "glDeleteVertexArrays",                ext_glDeleteVertexArrays },
    { "glDeleteVertexArraysOES",             ext_glDeleteVertexArrays },
    { "glBindVertexArray",                   ext_glBindVertexArray },
    { "glBindVertexArrayOES",                ext_glBindVertexArray },
    { "glIsVertexArray",                     ext_glIsVertexArray },
    { "glIsVertexArrayOES",                  ext_glIsVertexArray },
    { "glMapBufferOES",                      imp_glMapBufferOES },
    { "glUnmapBufferOES",                    imp_glUnmapBufferOES },
    { "glMapBufferRange",                    ext_glMapBufferRange },
    { "glMapBufferRangeEXT",                 ext_glMapBufferRange },
    { "glUnmapBuffer",                       ext_glUnmapBuffer },
    { "glDrawArraysInstanced",               ext_glDrawArraysInstanced },
    { "glDrawArraysInstancedANGLE",          ext_glDrawArraysInstanced },
    { "glDrawArraysInstancedEXT",            ext_glDrawArraysInstanced },
    { "glDrawElementsInstanced",             ext_glDrawElementsInstanced },
    { "glDrawElementsInstancedANGLE",        ext_glDrawElementsInstanced },
    { "glDrawElementsInstancedEXT",          ext_glDrawElementsInstanced },
    { "glVertexAttribDivisor",               ext_glVertexAttribDivisor },
    { "glVertexAttribDivisorANGLE",          ext_glVertexAttribDivisor },
    { "glVertexAttribDivisorEXT",            ext_glVertexAttribDivisor },
    { "glDiscardFramebufferEXT",             ext_glDiscardFramebufferEXT },
    { "glInvalidateFramebuffer",             ext_glDiscardFramebufferEXT },
    { "glBlitFramebuffer",                   ext_glBlitFramebuffer },
    { "glBlitFramebufferANGLE",              ext_glBlitFramebuffer },
    { "glRenderbufferStorageMultisample",    ext_glRenderbufferStorageMultisample },
    { "glRenderbufferStorageMultisampleEXT", ext_glRenderbufferStorageMultisample },
    { "glGetStringi",                        ext_glGetStringi },
    { "glTexStorage2D",                      ext_glTexStorage2D },
    { "glTexStorage2DEXT",                   ext_glTexStorage2D },
    { "glDrawBuffers",                       ext_glDrawBuffers },
    { "glDrawBuffersEXT",                    ext_glDrawBuffers },
    { "glReadBuffer",                        ext_glReadBuffer },
    { "glTexImage3D",                        ext_glTexImage3D },
    { "glTexImage3DOES",                     ext_glTexImage3D },
    { "glTexSubImage3D",                     ext_glTexSubImage3D },
    { "glTexSubImage3DOES",                  ext_glTexSubImage3D },
    { "glFramebufferTextureLayer",           ext_glFramebufferTextureLayer },
};

extern uint64_t rt_register_thunk(const char *name, void (*fn)(Ctx *));
/* ---- eglGetProcAddress (returns a registered guest thunk if known, else 0) ---- */
void imp_eglGetProcAddress(Ctx *c) {
    const char *name = (const char *)P(0);
    if (!name) { c->x[0] = 0; return; }
    for (size_t i = 0; i < sizeof(g_gl_exts) / sizeof(g_gl_exts[0]); i++) {
        if (!strcmp(g_gl_exts[i].name, name)) {
            c->x[0] = rt_register_thunk(g_gl_exts[i].name, g_gl_exts[i].fn);
            return;
        }
    }
    /* Also check if it's in rt_imp_table (core GLES2 functions queried via eglGetProcAddress) */
    extern const struct { const char *name; void (*fn)(Ctx *); } rt_imp_table[];
    extern const size_t rt_imp_count;
    for (size_t i = 0; i < rt_imp_count; i++) {
        if (rt_imp_table[i].fn && !strcmp(rt_imp_table[i].name, name)) {
            c->x[0] = rt_register_thunk(rt_imp_table[i].name, rt_imp_table[i].fn);
            return;
        }
    }
    fprintf(stderr, "[egl] eglGetProcAddress(%s) -> 0 (unhandled)\n", name);
    c->x[0] = 0;
}

static int g_trace_gl = 0;
void saoub_gl_set_trace(int on) { g_trace_gl = on; }

/* ---- All 107 OpenGL ES 2.0/3.0 imports of libapp.so ---- */
void imp_glActiveTexture(Ctx *c) { GL_PROC(void, glActiveTexture, GLenum); if (fn_glActiveTexture) fn_glActiveTexture(U(0)); }
void imp_glAttachShader(Ctx *c) { GL_PROC(void, glAttachShader, GLuint, GLuint); if (fn_glAttachShader) fn_glAttachShader(U(0), U(1)); }
void imp_glBindAttribLocation(Ctx *c) { GL_PROC(void, glBindAttribLocation, GLuint, GLuint, const GLchar *); if (fn_glBindAttribLocation) fn_glBindAttribLocation(U(0), U(1), (const GLchar *)P(2)); }
void imp_glBindBuffer(Ctx *c) { GL_PROC(void, glBindBuffer, GLenum, GLuint); if (fn_glBindBuffer) fn_glBindBuffer(U(0), U(1)); }
void imp_glBindFramebuffer(Ctx *c) {
    GL_PROC(void, glBindFramebuffer, GLenum, GLuint);
    if (g_trace_gl) fprintf(stderr, "[gl-T] BindFBO(0x%x, %u)\n", U(0), U(1));
    if (fn_glBindFramebuffer) fn_glBindFramebuffer(U(0), saoub_upscale_remap_fbo(U(1)));
}
void imp_glBindRenderbuffer(Ctx *c) { GL_PROC(void, glBindRenderbuffer, GLenum, GLuint); if (fn_glBindRenderbuffer) fn_glBindRenderbuffer(U(0), U(1)); }
void imp_glBindTexture(Ctx *c) { GL_PROC(void, glBindTexture, GLenum, GLuint); if (fn_glBindTexture) fn_glBindTexture(U(0), U(1)); }
void imp_glBlendEquation(Ctx *c) { GL_PROC(void, glBlendEquation, GLenum); if (fn_glBlendEquation) fn_glBlendEquation(U(0)); }
void imp_glBlendEquationSeparate(Ctx *c) { GL_PROC(void, glBlendEquationSeparate, GLenum, GLenum); if (fn_glBlendEquationSeparate) fn_glBlendEquationSeparate(U(0), U(1)); }
void imp_glBlendFunc(Ctx *c) { GL_PROC(void, glBlendFunc, GLenum, GLenum); if (fn_glBlendFunc) fn_glBlendFunc(U(0), U(1)); }
void imp_glBlendFuncSeparate(Ctx *c) { GL_PROC(void, glBlendFuncSeparate, GLenum, GLenum, GLenum, GLenum); if (fn_glBlendFuncSeparate) fn_glBlendFuncSeparate(U(0), U(1), U(2), U(3)); }
void imp_glBufferData(Ctx *c) { GL_PROC(void, glBufferData, GLenum, GLsizeiptr, const void *, GLenum); if (fn_glBufferData) fn_glBufferData(U(0), (GLsizeiptr)c->x[1], P(2), U(3)); }
void imp_glBufferSubData(Ctx *c) { GL_PROC(void, glBufferSubData, GLenum, GLintptr, GLsizeiptr, const void *); if (fn_glBufferSubData) fn_glBufferSubData(U(0), (GLintptr)c->x[1], (GLsizeiptr)c->x[2], P(3)); }
void imp_glCheckFramebufferStatus(Ctx *c) {
    GL_PROC(GLenum, glCheckFramebufferStatus, GLenum);
    GLenum st = fn_glCheckFramebufferStatus ? fn_glCheckFramebufferStatus(U(0)) : 0x8CD5;
    if (st != 0x8CD5) fprintf(stderr, "[gl-ERR] CheckFramebufferStatus(0x%x) = 0x%x\n", U(0), st);
    c->x[0] = st;
}
void imp_glClear(Ctx *c) { GL_PROC(void, glClear, GLbitfield); if (fn_glClear) fn_glClear(U(0)); }
static float g_last_clear_alpha = 1.0f;
float saoub_gl_last_clear_alpha(void) { return g_last_clear_alpha; }
void imp_glClearColor(Ctx *c) {
    GL_PROC(void, glClearColor, GLfloat, GLfloat, GLfloat, GLfloat);
    g_last_clear_alpha = F(3);
    if (g_trace_gl) fprintf(stderr, "[gl-T] ClearColor(%.2f,%.2f,%.2f,%.2f)\n", F(0), F(1), F(2), F(3));
    if (fn_glClearColor) fn_glClearColor(F(0), F(1), F(2), F(3));
}
void imp_glClearDepthf(Ctx *c) { GL_PROC(void, glClearDepthf, GLfloat); if (fn_glClearDepthf) fn_glClearDepthf(F(0)); }
void imp_glClearStencil(Ctx *c) { GL_PROC(void, glClearStencil, GLint); if (fn_glClearStencil) fn_glClearStencil(I(0)); }
void imp_glColorMask(Ctx *c) { GL_PROC(void, glColorMask, GLboolean, GLboolean, GLboolean, GLboolean); if (fn_glColorMask) fn_glColorMask(B(0), B(1), B(2), B(3)); }
void imp_glCompileShader(Ctx *c) {
    GL_PROC(void, glCompileShader, GLuint);
    GL_PROC(void, glGetShaderiv, GLuint, GLenum, GLint *);
    GL_PROC(void, glGetShaderInfoLog, GLuint, GLsizei, GLsizei *, GLchar *);
    if (fn_glCompileShader) {
        fn_glCompileShader(U(0));
        if (fn_glGetShaderiv) {
            GLint ok = 1;
            fn_glGetShaderiv(U(0), 0x8B81 /* GL_COMPILE_STATUS */, &ok);
            if (!ok && fn_glGetShaderInfoLog) {
                char log[1024] = {0};
                fn_glGetShaderInfoLog(U(0), sizeof(log) - 1, NULL, log);
                fprintf(stderr, "[gl-ERR] CompileShader(%u) FAILED: %s\n", U(0), log);
            }
        }
    }
}
void imp_glCompressedTexImage2D(Ctx *c) {
    GL_PROC(void, glCompressedTexImage2D, GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *);
    GL_PROC(GLenum, glGetError, void);
    if (fn_glCompressedTexImage2D) {
        fn_glCompressedTexImage2D(U(0), I(1), U(2), I(3), I(4), I(5), I(6), P(7));
        GLenum err = fn_glGetError ? fn_glGetError() : 0;
        static int nlog = 0;
        if (err != 0 || nlog < 8) {
            fprintf(stderr, "[gl%s] CompressedTexImage2D fmt=0x%x %dx%d sz=%d err=0x%x\n",
                    err ? "-ERR" : "", U(2), I(3), I(4), I(6), err);
            if (!err) nlog++;
        }
    }
}
void imp_glCopyTexImage2D(Ctx *c) { GL_PROC(void, glCopyTexImage2D, GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint); if (fn_glCopyTexImage2D) fn_glCopyTexImage2D(U(0), I(1), U(2), I(3), I(4), I(5), I(6), I(7)); }
void imp_glCopyTexSubImage2D(Ctx *c) { GL_PROC(void, glCopyTexSubImage2D, GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei); if (fn_glCopyTexSubImage2D) fn_glCopyTexSubImage2D(U(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7)); }
void imp_glCreateProgram(Ctx *c) { GL_PROC(GLuint, glCreateProgram, void); c->x[0] = fn_glCreateProgram ? fn_glCreateProgram() : 0; }
void imp_glCreateShader(Ctx *c) { GL_PROC(GLuint, glCreateShader, GLenum); c->x[0] = fn_glCreateShader ? fn_glCreateShader(U(0)) : 0; }
void imp_glCullFace(Ctx *c) { GL_PROC(void, glCullFace, GLenum); if (fn_glCullFace) fn_glCullFace(U(0)); }
void imp_glDeleteBuffers(Ctx *c) { GL_PROC(void, glDeleteBuffers, GLsizei, const GLuint *); if (fn_glDeleteBuffers) fn_glDeleteBuffers(I(0), (const GLuint *)P(1)); }
void imp_glDeleteFramebuffers(Ctx *c) { GL_PROC(void, glDeleteFramebuffers, GLsizei, const GLuint *); if (fn_glDeleteFramebuffers) fn_glDeleteFramebuffers(I(0), (const GLuint *)P(1)); }
void imp_glDeleteProgram(Ctx *c) { GL_PROC(void, glDeleteProgram, GLuint); if (fn_glDeleteProgram) fn_glDeleteProgram(U(0)); }
void imp_glDeleteRenderbuffers(Ctx *c) { GL_PROC(void, glDeleteRenderbuffers, GLsizei, const GLuint *); if (fn_glDeleteRenderbuffers) fn_glDeleteRenderbuffers(I(0), (const GLuint *)P(1)); }
void imp_glDeleteShader(Ctx *c) { GL_PROC(void, glDeleteShader, GLuint); if (fn_glDeleteShader) fn_glDeleteShader(U(0)); }
void imp_glDeleteTextures(Ctx *c) { GL_PROC(void, glDeleteTextures, GLsizei, const GLuint *); if (fn_glDeleteTextures) fn_glDeleteTextures(I(0), (const GLuint *)P(1)); }
void imp_glDepthFunc(Ctx *c) { GL_PROC(void, glDepthFunc, GLenum); if (fn_glDepthFunc) fn_glDepthFunc(U(0)); }
void imp_glDepthMask(Ctx *c) { GL_PROC(void, glDepthMask, GLboolean); if (fn_glDepthMask) fn_glDepthMask(B(0)); }
void imp_glDisable(Ctx *c) { GL_PROC(void, glDisable, GLenum); if (fn_glDisable) fn_glDisable(U(0)); }
void imp_glDisableVertexAttribArray(Ctx *c) { GL_PROC(void, glDisableVertexAttribArray, GLuint); if (fn_glDisableVertexAttribArray) fn_glDisableVertexAttribArray(U(0)); }
static void trace_gl_state(const char *tag, GLenum mode, GLsizei cnt) {
    GL_PROC(void, glGetIntegerv, GLenum, GLint *);
    GL_PROC(GLboolean, glIsEnabled, GLenum);
    GLint prog = 0, tex = 0, srgb = 0, drgb = 0, sc[4] = {0};
    if (fn_glGetIntegerv) {
        fn_glGetIntegerv(0x8B8D, &prog);
        fn_glGetIntegerv(0x8069, &tex);
        fn_glGetIntegerv(0x80C9, &srgb);
        fn_glGetIntegerv(0x80C8, &drgb);
        fn_glGetIntegerv(0x0C10, sc);
    }
    int bl = fn_glIsEnabled ? fn_glIsEnabled(0x0BE2) : 0;
    int dp = fn_glIsEnabled ? fn_glIsEnabled(0x0B71) : 0;
    int st = fn_glIsEnabled ? fn_glIsEnabled(0x0B90) : 0;
    int sc_en = fn_glIsEnabled ? fn_glIsEnabled(0x0C11) : 0;
    int cu = fn_glIsEnabled ? fn_glIsEnabled(0x0B44) : 0;
    fprintf(stderr, "[gl-T] %s(m=%u,n=%d) prog=%d tex=%d bl=%d(%x,%x) dp=%d st=%d sc=%d(%d,%d,%d,%d) cu=%d\n",
            tag, mode, cnt, prog, tex, bl, srgb, drgb, dp, st, sc_en, sc[0], sc[1], sc[2], sc[3], cu);
}
void imp_glDrawArrays(Ctx *c) {
    GL_PROC(void, glDrawArrays, GLenum, GLint, GLsizei);
    if (g_trace_gl) trace_gl_state("DrawArrays", U(0), I(2));
    if (fn_glDrawArrays) fn_glDrawArrays(U(0), I(1), I(2));
}
void imp_glDrawElements(Ctx *c) {
    GL_PROC(void, glDrawElements, GLenum, GLsizei, GLenum, const void *);
    if (g_trace_gl) trace_gl_state("DrawElements", U(0), I(1));
    if (fn_glDrawElements) fn_glDrawElements(U(0), I(1), U(2), P(3));
}
void imp_glEnable(Ctx *c) { GL_PROC(void, glEnable, GLenum); if (fn_glEnable) fn_glEnable(U(0)); }
void imp_glEnableVertexAttribArray(Ctx *c) { GL_PROC(void, glEnableVertexAttribArray, GLuint); if (fn_glEnableVertexAttribArray) fn_glEnableVertexAttribArray(U(0)); }
void imp_glFramebufferRenderbuffer(Ctx *c) { GL_PROC(void, glFramebufferRenderbuffer, GLenum, GLenum, GLenum, GLuint); if (fn_glFramebufferRenderbuffer) fn_glFramebufferRenderbuffer(U(0), U(1), U(2), U(3)); }
void imp_glFramebufferTexture2D(Ctx *c) { GL_PROC(void, glFramebufferTexture2D, GLenum, GLenum, GLenum, GLuint, GLint); if (fn_glFramebufferTexture2D) fn_glFramebufferTexture2D(U(0), U(1), U(2), U(3), I(4)); }
void imp_glFrontFace(Ctx *c) { GL_PROC(void, glFrontFace, GLenum); if (fn_glFrontFace) fn_glFrontFace(U(0)); }
void imp_glGenBuffers(Ctx *c) { GL_PROC(void, glGenBuffers, GLsizei, GLuint *); if (fn_glGenBuffers) fn_glGenBuffers(I(0), (GLuint *)P(1)); }
void imp_glGenFramebuffers(Ctx *c) { GL_PROC(void, glGenFramebuffers, GLsizei, GLuint *); if (fn_glGenFramebuffers) fn_glGenFramebuffers(I(0), (GLuint *)P(1)); }
void imp_glGenRenderbuffers(Ctx *c) { GL_PROC(void, glGenRenderbuffers, GLsizei, GLuint *); if (fn_glGenRenderbuffers) fn_glGenRenderbuffers(I(0), (GLuint *)P(1)); }
void imp_glGenTextures(Ctx *c) { GL_PROC(void, glGenTextures, GLsizei, GLuint *); if (fn_glGenTextures) fn_glGenTextures(I(0), (GLuint *)P(1)); }
void imp_glGenerateMipmap(Ctx *c) { GL_PROC(void, glGenerateMipmap, GLenum); if (fn_glGenerateMipmap) fn_glGenerateMipmap(U(0)); }
void imp_glGetActiveAttrib(Ctx *c) { GL_PROC(void, glGetActiveAttrib, GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *); if (fn_glGetActiveAttrib) fn_glGetActiveAttrib(U(0), U(1), I(2), (GLsizei *)P(3), (GLint *)P(4), (GLenum *)P(5), (GLchar *)P(6)); }
void imp_glGetActiveUniform(Ctx *c) { GL_PROC(void, glGetActiveUniform, GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *); if (fn_glGetActiveUniform) fn_glGetActiveUniform(U(0), U(1), I(2), (GLsizei *)P(3), (GLint *)P(4), (GLenum *)P(5), (GLchar *)P(6)); }
void imp_glGetAttribLocation(Ctx *c) { GL_PROC(GLint, glGetAttribLocation, GLuint, const GLchar *); c->x[0] = (uint64_t)(int64_t)(fn_glGetAttribLocation ? fn_glGetAttribLocation(U(0), (const GLchar *)P(1)) : -1); }
void imp_glGetBooleanv(Ctx *c) { GL_PROC(void, glGetBooleanv, GLenum, GLboolean *); if (fn_glGetBooleanv) fn_glGetBooleanv(U(0), (GLboolean *)P(1)); }
void imp_glGetError(Ctx *c) { GL_PROC(GLenum, glGetError, void); c->x[0] = fn_glGetError ? fn_glGetError() : 0; }
void imp_glGetFloatv(Ctx *c) { GL_PROC(void, glGetFloatv, GLenum, GLfloat *); if (fn_glGetFloatv) fn_glGetFloatv(U(0), (GLfloat *)P(1)); }
void imp_glGetIntegerv(Ctx *c) { GL_PROC(void, glGetIntegerv, GLenum, GLint *); if (fn_glGetIntegerv) fn_glGetIntegerv(U(0), (GLint *)P(1)); }
void imp_glGetProgramInfoLog(Ctx *c) { GL_PROC(void, glGetProgramInfoLog, GLuint, GLsizei, GLsizei *, GLchar *); if (fn_glGetProgramInfoLog) fn_glGetProgramInfoLog(U(0), I(1), (GLsizei *)P(2), (GLchar *)P(3)); }
void imp_glGetProgramiv(Ctx *c) { GL_PROC(void, glGetProgramiv, GLuint, GLenum, GLint *); if (fn_glGetProgramiv) fn_glGetProgramiv(U(0), U(1), (GLint *)P(2)); }
void imp_glGetShaderInfoLog(Ctx *c) { GL_PROC(void, glGetShaderInfoLog, GLuint, GLsizei, GLsizei *, GLchar *); if (fn_glGetShaderInfoLog) fn_glGetShaderInfoLog(U(0), I(1), (GLsizei *)P(2), (GLchar *)P(3)); }
void imp_glGetShaderSource(Ctx *c) { GL_PROC(void, glGetShaderSource, GLuint, GLsizei, GLsizei *, GLchar *); if (fn_glGetShaderSource) fn_glGetShaderSource(U(0), I(1), (GLsizei *)P(2), (GLchar *)P(3)); }
void imp_glGetShaderiv(Ctx *c) { GL_PROC(void, glGetShaderiv, GLuint, GLenum, GLint *); if (fn_glGetShaderiv) fn_glGetShaderiv(U(0), U(1), (GLint *)P(2)); }
void imp_glGetString(Ctx *c) {
    GL_PROC(const GLubyte *, glGetString, GLenum);
    const GLubyte *s = fn_glGetString ? fn_glGetString(U(0)) : (const GLubyte *)"";
    if (U(0) == 0x1F03 && s) {
        static char ext_buf[16384];
        static int built = 0;
        if (!built) {
            built = 1;
            snprintf(ext_buf, sizeof ext_buf, "%s GL_OES_compressed_ETC1_RGB8_texture GL_OES_compressed_ETC2_RGB8_texture GL_OES_compressed_ETC2_RGBA8_texture", (const char *)s);
            fprintf(stderr, "[gl] EXTENSIONS patched with ETC1/ETC2 (orig has ETC=%d)\n", strstr((const char *)s, "ETC") != NULL);
        }
        c->x[0] = (uint64_t)(uintptr_t)ext_buf;
        return;
    }
    c->x[0] = (uint64_t)(uintptr_t)s;
}
void imp_glGetUniformLocation(Ctx *c) { GL_PROC(GLint, glGetUniformLocation, GLuint, const GLchar *); c->x[0] = (uint64_t)(int64_t)(fn_glGetUniformLocation ? fn_glGetUniformLocation(U(0), (const GLchar *)P(1)) : -1); }
void imp_glGetVertexAttribPointerv(Ctx *c) { GL_PROC(void, glGetVertexAttribPointerv, GLuint, GLenum, void **); if (fn_glGetVertexAttribPointerv) fn_glGetVertexAttribPointerv(U(0), U(1), (void **)P(2)); }
void imp_glGetVertexAttribiv(Ctx *c) { GL_PROC(void, glGetVertexAttribiv, GLuint, GLenum, GLint *); if (fn_glGetVertexAttribiv) fn_glGetVertexAttribiv(U(0), U(1), (GLint *)P(2)); }
void imp_glIsBuffer(Ctx *c) { GL_PROC(GLboolean, glIsBuffer, GLuint); c->x[0] = fn_glIsBuffer ? fn_glIsBuffer(U(0)) : 0; }
void imp_glIsEnabled(Ctx *c) { GL_PROC(GLboolean, glIsEnabled, GLenum); c->x[0] = fn_glIsEnabled ? fn_glIsEnabled(U(0)) : 0; }
void imp_glIsRenderbuffer(Ctx *c) { GL_PROC(GLboolean, glIsRenderbuffer, GLuint); c->x[0] = fn_glIsRenderbuffer ? fn_glIsRenderbuffer(U(0)) : 0; }
void imp_glLineWidth(Ctx *c) { GL_PROC(void, glLineWidth, GLfloat); if (fn_glLineWidth) fn_glLineWidth(F(0)); }
void imp_glLinkProgram(Ctx *c) {
    GL_PROC(void, glLinkProgram, GLuint);
    GL_PROC(void, glGetProgramiv, GLuint, GLenum, GLint *);
    GL_PROC(void, glGetProgramInfoLog, GLuint, GLsizei, GLsizei *, GLchar *);
    if (fn_glLinkProgram) {
        fn_glLinkProgram(U(0));
        if (fn_glGetProgramiv) {
            GLint ok = 1;
            fn_glGetProgramiv(U(0), 0x8B82 /* GL_LINK_STATUS */, &ok);
            if (!ok && fn_glGetProgramInfoLog) {
                char log[1024] = {0};
                fn_glGetProgramInfoLog(U(0), sizeof(log) - 1, NULL, log);
                fprintf(stderr, "[gl-ERR] LinkProgram(%u) FAILED: %s\n", U(0), log);
            }
        }
    }
}
void imp_glMapBufferOES(Ctx *c) { GL_PROC(void *, glMapBufferOES, GLenum, GLenum); c->x[0] = (uint64_t)(uintptr_t)(fn_glMapBufferOES ? fn_glMapBufferOES(U(0), U(1)) : NULL); }
void imp_glPixelStorei(Ctx *c) { GL_PROC(void, glPixelStorei, GLenum, GLint); if (fn_glPixelStorei) fn_glPixelStorei(U(0), I(1)); }
void imp_glReadPixels(Ctx *c) { GL_PROC(void, glReadPixels, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *); if (fn_glReadPixels) fn_glReadPixels(I(0), I(1), I(2), I(3), U(4), U(5), P(6)); }
void imp_glRenderbufferStorage(Ctx *c) { GL_PROC(void, glRenderbufferStorage, GLenum, GLenum, GLsizei, GLsizei); if (fn_glRenderbufferStorage) fn_glRenderbufferStorage(U(0), U(1), I(2), I(3)); }
void imp_glScissor(Ctx *c) { GL_PROC(void, glScissor, GLint, GLint, GLsizei, GLsizei); if (fn_glScissor) fn_glScissor(I(0), I(1), I(2), I(3)); }
void imp_glShaderSource(Ctx *c) { GL_PROC(void, glShaderSource, GLuint, GLsizei, const GLchar *const *, const GLint *); if (fn_glShaderSource) fn_glShaderSource(U(0), I(1), (const GLchar *const *)P(2), (const GLint *)P(3)); }
void imp_glStencilFunc(Ctx *c) { GL_PROC(void, glStencilFunc, GLenum, GLint, GLuint); if (fn_glStencilFunc) fn_glStencilFunc(U(0), I(1), U(2)); }
void imp_glStencilFuncSeparate(Ctx *c) { GL_PROC(void, glStencilFuncSeparate, GLenum, GLenum, GLint, GLuint); if (fn_glStencilFuncSeparate) fn_glStencilFuncSeparate(U(0), U(1), I(2), U(3)); }
void imp_glStencilMask(Ctx *c) { GL_PROC(void, glStencilMask, GLuint); if (fn_glStencilMask) fn_glStencilMask(U(0)); }
void imp_glStencilMaskSeparate(Ctx *c) { GL_PROC(void, glStencilMaskSeparate, GLenum, GLuint); if (fn_glStencilMaskSeparate) fn_glStencilMaskSeparate(U(0), U(1)); }
void imp_glStencilOp(Ctx *c) { GL_PROC(void, glStencilOp, GLenum, GLenum, GLenum); if (fn_glStencilOp) fn_glStencilOp(U(0), U(1), U(2)); }
void imp_glStencilOpSeparate(Ctx *c) { GL_PROC(void, glStencilOpSeparate, GLenum, GLenum, GLenum, GLenum); if (fn_glStencilOpSeparate) fn_glStencilOpSeparate(U(0), U(1), U(2), U(3)); }
void imp_glTexImage2D(Ctx *c) {
    GL_PROC(void, glTexImage2D, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    GL_PROC(GLenum, glGetError, void);
    if (fn_glTexImage2D) {
        const uint8_t *px = (const uint8_t *)(uintptr_t)S(0);
        fn_glTexImage2D(U(0), I(1), I(2), I(3), I(4), I(5), U(6), U(7), px);
        GLenum err = fn_glGetError ? fn_glGetError() : 0;
        static int nlog = 0;
        if (err != 0 || nlog < 8) {
            fprintf(stderr, "[gl%s] TexImage2D intfmt=0x%x %dx%d fmt=0x%x type=0x%x ptr=%p err=0x%x\n",
                    err ? "-ERR" : "", I(2), I(3), I(4), U(6), U(7), (const void *)px, err);
            if (!err) nlog++;
        }
    }
}
void imp_glTexParameterf(Ctx *c) { GL_PROC(void, glTexParameterf, GLenum, GLenum, GLfloat); if (fn_glTexParameterf) fn_glTexParameterf(U(0), U(1), F(0)); }
void imp_glTexParameteri(Ctx *c) {
    GL_PROC(void, glTexParameteri, GLenum, GLenum, GLint);
    GL_PROC(void, glTexParameterf, GLenum, GLenum, GLfloat);
    GL_PROC(void, glGetIntegerv, GLenum, GLint *);
    static int sharp = -1;
    if (sharp < 0) sharp = (getenv("SAOUB_SHARP_TEX") && atoi(getenv("SAOUB_SHARP_TEX")) == 0) ? 0 : 1;
    GLenum tgt = U(0), pname = U(1);
    GLint param = I(2);
    if (fn_glTexParameteri) {
        if (sharp && pname == 0x2801 /* GL_TEXTURE_MIN_FILTER */ && param == 0x2700 /* NEAREST_MIPMAP_NEAREST */)
            param = 0x2703 /* GL_LINEAR_MIPMAP_LINEAR */;
        fn_glTexParameteri(tgt, pname, param);
        /* Crisp anisotropic filtering for scaled PC displays */
        if (sharp && fn_glTexParameterf && tgt == 0x0DE1 /* GL_TEXTURE_2D */ && pname == 0x2800 /* GL_TEXTURE_MAG_FILTER */) {
            fn_glTexParameterf(tgt, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */, 8.0f);
        }
        if (getenv("SAOUB_TRACE_TEX")) {
            GLint bt = 0; if (fn_glGetIntegerv) fn_glGetIntegerv(0x8069, &bt);
            if (bt == 5) fprintf(stderr, "[gl-tex5] TexParameteri(0x%x, 0x%x, 0x%x)\n", tgt, pname, param);
        }
    }
}
void imp_glTexSubImage2D(Ctx *c) { GL_PROC(void, glTexSubImage2D, GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *); if (fn_glTexSubImage2D) fn_glTexSubImage2D(U(0), I(1), I(2), I(3), I(4), I(5), U(6), U(7), (const void *)(uintptr_t)S(0)); }
void imp_glUniform1f(Ctx *c) { GL_PROC(void, glUniform1f, GLint, GLfloat); if (fn_glUniform1f) fn_glUniform1f(I(0), F(0)); }
void imp_glUniform1fv(Ctx *c) { GL_PROC(void, glUniform1fv, GLint, GLsizei, const GLfloat *); if (fn_glUniform1fv) fn_glUniform1fv(I(0), I(1), (const GLfloat *)P(2)); }
void imp_glUniform1i(Ctx *c) { GL_PROC(void, glUniform1i, GLint, GLint); if (fn_glUniform1i) fn_glUniform1i(I(0), I(1)); }
void imp_glUniform2f(Ctx *c) { GL_PROC(void, glUniform2f, GLint, GLfloat, GLfloat); if (fn_glUniform2f) fn_glUniform2f(I(0), F(0), F(1)); }
void imp_glUniform2fv(Ctx *c) { GL_PROC(void, glUniform2fv, GLint, GLsizei, const GLfloat *); if (fn_glUniform2fv) fn_glUniform2fv(I(0), I(1), (const GLfloat *)P(2)); }
void imp_glUniform2i(Ctx *c) { GL_PROC(void, glUniform2i, GLint, GLint, GLint); if (fn_glUniform2i) fn_glUniform2i(I(0), I(1), I(2)); }
void imp_glUniform2iv(Ctx *c) { GL_PROC(void, glUniform2iv, GLint, GLsizei, const GLint *); if (fn_glUniform2iv) fn_glUniform2iv(I(0), I(1), (const GLint *)P(2)); }
void imp_glUniform3f(Ctx *c) { GL_PROC(void, glUniform3f, GLint, GLfloat, GLfloat, GLfloat); if (fn_glUniform3f) fn_glUniform3f(I(0), F(0), F(1), F(2)); }
void imp_glUniform3fv(Ctx *c) { GL_PROC(void, glUniform3fv, GLint, GLsizei, const GLfloat *); if (fn_glUniform3fv) fn_glUniform3fv(I(0), I(1), (const GLfloat *)P(2)); }
void imp_glUniform3i(Ctx *c) { GL_PROC(void, glUniform3i, GLint, GLint, GLint, GLint); if (fn_glUniform3i) fn_glUniform3i(I(0), I(1), I(2), I(3)); }
void imp_glUniform3iv(Ctx *c) { GL_PROC(void, glUniform3iv, GLint, GLsizei, const GLint *); if (fn_glUniform3iv) fn_glUniform3iv(I(0), I(1), (const GLint *)P(2)); }
void imp_glUniform4f(Ctx *c) { GL_PROC(void, glUniform4f, GLint, GLfloat, GLfloat, GLfloat, GLfloat); if (fn_glUniform4f) fn_glUniform4f(I(0), F(0), F(1), F(2), F(3)); }
void imp_glUniform4fv(Ctx *c) { GL_PROC(void, glUniform4fv, GLint, GLsizei, const GLfloat *); if (fn_glUniform4fv) fn_glUniform4fv(I(0), I(1), (const GLfloat *)P(2)); }
void imp_glUniform4i(Ctx *c) { GL_PROC(void, glUniform4i, GLint, GLint, GLint, GLint, GLint); if (fn_glUniform4i) fn_glUniform4i(I(0), I(1), I(2), I(3), I(4)); }
void imp_glUniform4iv(Ctx *c) { GL_PROC(void, glUniform4iv, GLint, GLsizei, const GLint *); if (fn_glUniform4iv) fn_glUniform4iv(I(0), I(1), (const GLint *)P(2)); }
void imp_glUniformMatrix2fv(Ctx *c) { GL_PROC(void, glUniformMatrix2fv, GLint, GLsizei, GLboolean, const GLfloat *); if (fn_glUniformMatrix2fv) fn_glUniformMatrix2fv(I(0), I(1), B(2), (const GLfloat *)P(3)); }
void imp_glUniformMatrix3fv(Ctx *c) { GL_PROC(void, glUniformMatrix3fv, GLint, GLsizei, GLboolean, const GLfloat *); if (fn_glUniformMatrix3fv) fn_glUniformMatrix3fv(I(0), I(1), B(2), (const GLfloat *)P(3)); }
void imp_glUniformMatrix4fv(Ctx *c) { GL_PROC(void, glUniformMatrix4fv, GLint, GLsizei, GLboolean, const GLfloat *); if (fn_glUniformMatrix4fv) fn_glUniformMatrix4fv(I(0), I(1), B(2), (const GLfloat *)P(3)); }
void imp_glUnmapBufferOES(Ctx *c) { GL_PROC(GLboolean, glUnmapBufferOES, GLenum); c->x[0] = fn_glUnmapBufferOES ? fn_glUnmapBufferOES(U(0)) : 0; }
void imp_glUseProgram(Ctx *c) { GL_PROC(void, glUseProgram, GLuint); if (fn_glUseProgram) fn_glUseProgram(U(0)); }
void imp_glVertexAttribPointer(Ctx *c) { GL_PROC(void, glVertexAttribPointer, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *); if (fn_glVertexAttribPointer) fn_glVertexAttribPointer(U(0), I(1), U(2), B(3), I(4), P(5)); }
void imp_glViewport(Ctx *c) {
    GL_PROC(void, glViewport, GLint, GLint, GLsizei, GLsizei);
    if (g_trace_gl) fprintf(stderr, "[gl-T] Viewport(%d,%d,%d,%d)\n", I(0), I(1), I(2), I(3));
    if (fn_glViewport) fn_glViewport(I(0), I(1), I(2), I(3));
}
