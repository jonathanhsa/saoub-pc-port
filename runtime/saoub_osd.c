/* saoub_osd.c - Full RivaTuner (RTSS)-style in-game GLES 2.0 Performance OSD Overlay.
 * Displays GPU model, CPU %, RAM (process MB + system %), FPS, Frame Latency (ms),
 * Resolution, Upscaler, and Frame Generation multiplier.
 * Toggleable via Settings -> Show FPS or in-game F10 hotkey.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;
typedef unsigned char GLubyte;

#define GL_TEXTURE_2D           0x0DE1
#define GL_TEXTURE0             0x84C0
#define GL_RGBA                 0x1908
#define GL_UNSIGNED_BYTE        0x1401
#define GL_TEXTURE_MIN_FILTER   0x2801
#define GL_TEXTURE_MAG_FILTER   0x2800
#define GL_TEXTURE_WRAP_S       0x2802
#define GL_TEXTURE_WRAP_T       0x2803
#define GL_NEAREST              0x2600
#define GL_CLAMP_TO_EDGE        0x812F
#define GL_VERTEX_SHADER        0x8B31
#define GL_FRAGMENT_SHADER      0x8B30
#define GL_ARRAY_BUFFER         0x8892
#define GL_STATIC_DRAW          0x88E4
#define GL_TRIANGLE_STRIP       0x0005
#define GL_FLOAT                0x1406
#define GL_FALSE                0
#define GL_BLEND                0x0BE2
#define GL_SRC_ALPHA            0x0302
#define GL_ONE_MINUS_SRC_ALPHA  0x0303
#define GL_DEPTH_TEST           0x0B71
#define GL_SCISSOR_TEST         0x0C11
#define GL_CULL_FACE            0x0B44
#define GL_CURRENT_PROGRAM      0x8B8D
#define GL_ACTIVE_TEXTURE       0x84E0
#define GL_TEXTURE_BINDING_2D   0x8069
#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_VIEWPORT             0x0BA2
#define GL_FRAMEBUFFER          0x8D40
#define GL_FRAMEBUFFER_BINDING  0x8CA6
#define GL_UNPACK_ALIGNMENT     0x0CF5
#define GL_RENDERER             0x1F01

#define OSD_W 300
#define OSD_H 94

static uint32_t g_osd_px[OSD_W * OSD_H];
static int g_osd_dirty = 0;
static int g_osd_has_data = 0;
static char g_gpu_name[64] = "D3D11 GPU";

/* Crisp 5x7 pixel font */
static const uint8_t *glyph5x7(char ch) {
    static const uint8_t sp[7]   = {0,0,0,0,0,0,0};
    static const uint8_t dot[7]  = {0,0,0,0,0,0x0C,0x0C};
    static const uint8_t col[7]  = {0,0x0C,0x0C,0,0x0C,0x0C,0};
    static const uint8_t bar[7]  = {0x04,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t slh[7]  = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
    static const uint8_t pct[7]  = {0x19,0x19,0x02,0x04,0x08,0x13,0x13};
    static const uint8_t dsh[7]  = {0,0,0,0x1F,0,0,0};
    static const uint8_t lp[7]   = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
    static const uint8_t rp[7]   = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
    static const uint8_t d0[7]   = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
    static const uint8_t d1[7]   = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t d2[7]   = {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F};
    static const uint8_t d3[7]   = {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E};
    static const uint8_t d4[7]   = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
    static const uint8_t d5[7]   = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
    static const uint8_t d6[7]   = {0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E};
    static const uint8_t d7[7]   = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
    static const uint8_t d8[7]   = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
    static const uint8_t d9[7]   = {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E};
    static const uint8_t cA[7]   = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t cB[7]   = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
    static const uint8_t cC[7]   = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
    static const uint8_t cD[7]   = {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E};
    static const uint8_t cE[7]   = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
    static const uint8_t cF[7]   = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t cG[7]   = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F};
    static const uint8_t cH[7]   = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t cI[7]   = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t cJ[7]   = {0x07,0x02,0x02,0x02,0x12,0x12,0x0C};
    static const uint8_t cK[7]   = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t cL[7]   = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
    static const uint8_t cM[7]   = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t cN[7]   = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
    static const uint8_t cO[7]   = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t cP[7]   = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t cQ[7]   = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
    static const uint8_t cR[7]   = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t cS[7]   = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t cT[7]   = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t cU[7]   = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t cV[7]   = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
    static const uint8_t cW[7]   = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
    static const uint8_t cX[7]   = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    static const uint8_t cY[7]   = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
    static const uint8_t cZ[7]   = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    switch (ch) {
        case '0': return d0; case '1': return d1; case '2': return d2; case '3': return d3; case '4': return d4;
        case '5': return d5; case '6': return d6; case '7': return d7; case '8': return d8; case '9': return d9;
        case 'A': return cA; case 'B': return cB; case 'C': return cC; case 'D': return cD; case 'E': return cE;
        case 'F': return cF; case 'G': return cG; case 'H': return cH; case 'I': return cI; case 'J': return cJ;
        case 'K': return cK; case 'L': return cL; case 'M': return cM; case 'N': return cN; case 'O': return cO;
        case 'P': return cP; case 'Q': return cQ; case 'R': return cR; case 'S': return cS; case 'T': return cT;
        case 'U': return cU; case 'V': return cV; case 'W': return cW; case 'X': return cX; case 'Y': return cY;
        case 'Z': return cZ;
        case '.': return dot; case ':': return col; case '|': return bar; case '/': return slh;
        case '%': return pct; case '-': return dsh; case '(': return lp;  case ')': return rp;
        default: return sp;
    }
}

static uint32_t rgba_u32(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static void draw_str(int x, int y, int scale, const char *s, uint32_t col, uint32_t shadow) {
    for (; *s; s++, x += 6 * scale) {
        const uint8_t *g = glyph5x7(*s);
        for (int row = 0; row < 7; row++) {
            uint8_t bits = g[row];
            for (int c = 0; c < 5; c++) {
                if (!(bits & (1 << (4 - c)))) continue;
                for (int sy = 0; sy < scale; sy++) {
                    for (int sx = 0; sx < scale; sx++) {
                        int px = x + c * scale + sx;
                        int py = y + row * scale + sy;
                        if (px + 1 >= 0 && px + 1 < OSD_W && py + 1 >= 0 && py + 1 < OSD_H)
                            g_osd_px[(py + 1) * OSD_W + (px + 1)] = shadow;
                        if (px >= 0 && px < OSD_W && py >= 0 && py < OSD_H)
                            g_osd_px[py * OSD_W + px] = col;
                    }
                }
            }
        }
    }
}

/* Parse ANGLE GL_RENDERER like "ANGLE (AMD, AMD Radeon RX Vega Graphics (0x15E7) Direct3D11...)" -> "AMD RADEON RX VEGA" */
static void parse_gpu_name(const char *renderer) {
    if (!renderer || !renderer[0]) return;
    const char *s = renderer;
    if (strncmp(s, "ANGLE (", 7) == 0) {
        const char *comma = strchr(s + 7, ',');
        if (comma) {
            s = comma + 1;
            while (*s == ' ') s++;
        }
    }
    char out[64];
    int o = 0;
    for (; *s && o < 38; s++) {
        if (*s == '(' || strncmp(s, "Direct3D", 8) == 0 || strncmp(s, "Graphics", 8) == 0) break;
        if (*s == ' ' && o > 0 && out[o - 1] == ' ') continue;
        out[o++] = *s;
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = '\0';
    if (o > 2) snprintf(g_gpu_name, sizeof g_gpu_name, "%s", out);
}

#ifdef _WIN32
static int sample_cpu_percent(void) {
    static ULONGLONG prev_idle = 0, prev_kern = 0, prev_user = 0;
    static int have_prev = 0;
    FILETIME fi, fk, fu;
    if (!GetSystemTimes(&fi, &fk, &fu)) return 0;
    ULONGLONG idle = ((ULONGLONG)fi.dwHighDateTime << 32) | fi.dwLowDateTime;
    ULONGLONG kern = ((ULONGLONG)fk.dwHighDateTime << 32) | fk.dwLowDateTime;
    ULONGLONG user = ((ULONGLONG)fu.dwHighDateTime << 32) | fu.dwLowDateTime;
    int pct = 0;
    if (have_prev) {
        ULONGLONG di = idle - prev_idle;
        ULONGLONG dt = (kern - prev_kern) + (user - prev_user);
        if (dt > 0 && dt >= di) pct = (int)(((dt - di) * 100ULL) / dt);
    }
    prev_idle = idle; prev_kern = kern; prev_user = user;
    have_prev = 1;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static void sample_ram(unsigned *proc_mb, unsigned *sys_pct, unsigned *sys_used_gb, unsigned *sys_tot_gb) {
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof pmc);
    *proc_mb = 0;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) {
        *proc_mb = (unsigned)(pmc.WorkingSetSize / (1024ULL * 1024ULL));
    }
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    *sys_pct = 0; *sys_used_gb = 0; *sys_tot_gb = 0;
    if (GlobalMemoryStatusEx(&ms)) {
        *sys_pct = (unsigned)ms.dwMemoryLoad;
        *sys_tot_gb = (unsigned)((ms.ullTotalPhys + (512ULL * 1024ULL * 1024ULL)) / (1024ULL * 1024ULL * 1024ULL));
        *sys_used_gb = (unsigned)(((ms.ullTotalPhys - ms.ullAvailPhys) + (512ULL * 1024ULL * 1024ULL)) / (1024ULL * 1024ULL * 1024ULL));
    }
}
#endif

void saoub_osd_update(double fps, double ms, int rw, int rh, const char *upscaler, int fg_mult) {
    uint32_t bg     = rgba_u32(7, 11, 18, 206);
    uint32_t border = rgba_u32(44, 229, 212, 175);
    uint32_t edge   = rgba_u32(44, 229, 212, 65);
    uint32_t amber  = rgba_u32(255, 168, 48, 255);  /* RTSS classic amber */
    uint32_t cyan   = rgba_u32(44, 229, 212, 255);  /* SAO Cardinal cyan */
    uint32_t green  = rgba_u32(94, 234, 150, 255);  /* CPU/RAM green */
    uint32_t violet = rgba_u32(180, 148, 255, 255); /* FrameGen violet */
    uint32_t subcol = rgba_u32(204, 220, 236, 240);
    uint32_t shad   = rgba_u32(0, 0, 0, 225);

    for (int y = 0; y < OSD_H; y++) {
        for (int x = 0; x < OSD_W; x++) {
            if (y == 0 || y == 1) g_osd_px[y * OSD_W + x] = border;
            else if (x == 0 || x == OSD_W - 1 || y == OSD_H - 1) g_osd_px[y * OSD_W + x] = edge;
            else g_osd_px[y * OSD_W + x] = bg;
        }
    }

    int cpu_pct = 0;
    unsigned proc_mb = 0, sys_pct = 0, sys_used = 0, sys_tot = 0;
#ifdef _WIN32
    cpu_pct = sample_cpu_percent();
    sample_ram(&proc_mb, &sys_pct, &sys_used, &sys_tot);
#endif

    double out_fps = (fg_mult >= 2) ? (fps * (double)fg_mult) : fps;

    /* Row 1: Big RTSS FPS + Latency */
    char fps_num[16], lat_str[32];
    snprintf(fps_num, sizeof fps_num, "%3.0f", out_fps);
    snprintf(lat_str, sizeof lat_str, "FPS  LAT %4.1fMS", ms);
    draw_str(10, 7, 2, fps_num, amber, shad);
    draw_str(10 + 4 * 12, 7, 1, "FPS", cyan, shad);
    draw_str(10 + 4 * 12, 16, 1, fg_mult >= 2 ? (fg_mult == 3 ? "FG 3X" : "FG 2X") : "NATIVE",
             fg_mult >= 2 ? violet : subcol, shad);
    snprintf(lat_str, sizeof lat_str, "LAT %4.1f MS", ms);
    draw_str(116, 10, 2, lat_str, cyan, shad);

    /* Row 2: GPU model */
    char gpu_line[64];
    snprintf(gpu_line, sizeof gpu_line, "GPU: %s", g_gpu_name);
    draw_str(10, 34, 1, gpu_line, amber, shad);

    /* Row 3: CPU % + Process/System RAM */
    char sys_line[64];
    snprintf(sys_line, sizeof sys_line, "CPU: %2d%%   RAM: %uMB (%u/%uGB %u%%)",
             cpu_pct, proc_mb, sys_used, sys_tot, sys_pct);
    draw_str(10, 50, 1, sys_line, green, shad);

    /* Row 4: Renderer, Resolution, Upscaler, FrameGen */
    char mode_line[64];
    snprintf(mode_line, sizeof mode_line, "D3D11 %dX%d  UP:%s  FG:%s",
             rw, rh,
             (upscaler && upscaler[0]) ? upscaler : "OFF",
             fg_mult == 3 ? "3X" : (fg_mult == 2 ? "2X" : "OFF"));
    draw_str(10, 66, 1, mode_line, subcol, shad);

    /* Row 5: Hint */
    draw_str(10, 80, 1, "F10: TOGGLE OSD   F11: FULLSCREEN", rgba_u32(130, 155, 180, 200), shad);

    g_osd_dirty = 1;
    g_osd_has_data = 1;
}

/* ---- GLES 2.0 Quad Renderer ---- */
static void *osd_gl_proc(const char *name) {
#ifdef _WIN32
    static HMODULE gles = NULL;
    if (!gles) gles = GetModuleHandleA("libGLESv2.dll");
    return gles ? (void *)GetProcAddress(gles, name) : NULL;
#else
    (void)name; return NULL;
#endif
}

typedef const GLubyte *(*p_glGetString)(GLenum);
typedef void (*p_glGenTextures)(GLsizei, GLuint *);
typedef void (*p_glBindTexture)(GLenum, GLuint);
typedef void (*p_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
typedef void (*p_glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
typedef void (*p_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (*p_glActiveTexture)(GLenum);
typedef GLuint (*p_glCreateShader)(GLenum);
typedef void (*p_glShaderSource)(GLuint, GLsizei, const GLchar **, const GLint *);
typedef void (*p_glCompileShader)(GLuint);
typedef GLuint (*p_glCreateProgram)(void);
typedef void (*p_glAttachShader)(GLuint, GLuint);
typedef void (*p_glLinkProgram)(GLuint);
typedef void (*p_glUseProgram)(GLuint);
typedef GLint (*p_glGetAttribLocation)(GLuint, const GLchar *);
typedef GLint (*p_glGetUniformLocation)(GLuint, const GLchar *);
typedef void (*p_glUniform1i)(GLint, GLint);
typedef void (*p_glGenBuffers)(GLsizei, GLuint *);
typedef void (*p_glBindBuffer)(GLenum, GLuint);
typedef void (*p_glBindFramebuffer)(GLenum, GLuint);
typedef void (*p_glBufferData)(GLenum, ptrdiff_t, const void *, GLenum);
typedef void (*p_glEnableVertexAttribArray)(GLuint);
typedef void (*p_glDisableVertexAttribArray)(GLuint);
typedef void (*p_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (*p_glDrawArrays)(GLenum, GLint, GLsizei);
typedef void (*p_glDisable)(GLenum);
typedef void (*p_glEnable)(GLenum);
typedef void (*p_glBlendFunc)(GLenum, GLenum);
typedef GLboolean (*p_glIsEnabled)(GLenum);
typedef void (*p_glGetIntegerv)(GLenum, GLint *);
typedef void (*p_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*p_glPixelStorei)(GLenum, GLint);

static struct {
    int init;
    GLuint prog, tex, vbo;
    GLint a_pos, a_uv, u_tex;
    p_glGetString GetString;
    p_glGenTextures GenTextures;
    p_glBindTexture BindTexture;
    p_glTexImage2D TexImage2D;
    p_glTexSubImage2D TexSubImage2D;
    p_glTexParameteri TexParameteri;
    p_glActiveTexture ActiveTexture;
    p_glCreateShader CreateShader;
    p_glShaderSource ShaderSource;
    p_glCompileShader CompileShader;
    p_glCreateProgram CreateProgram;
    p_glAttachShader AttachShader;
    p_glLinkProgram LinkProgram;
    p_glUseProgram UseProgram;
    p_glGetAttribLocation GetAttribLocation;
    p_glGetUniformLocation GetUniformLocation;
    p_glUniform1i Uniform1i;
    p_glGenBuffers GenBuffers;
    p_glBindBuffer BindBuffer;
    p_glBindFramebuffer BindFramebuffer;
    p_glBufferData BufferData;
    p_glEnableVertexAttribArray EnableVertexAttribArray;
    p_glDisableVertexAttribArray DisableVertexAttribArray;
    p_glVertexAttribPointer VertexAttribPointer;
    p_glDrawArrays DrawArrays;
    p_glDisable Disable;
    p_glEnable Enable;
    p_glBlendFunc BlendFunc;
    p_glIsEnabled IsEnabled;
    p_glGetIntegerv GetIntegerv;
    p_glViewport Viewport;
    p_glPixelStorei PixelStorei;
} g_gl;

static void osd_gl_init(void) {
    if (g_gl.init) return;
    g_gl.init = 1;
#define LP(name) g_gl.name = (p_gl##name)osd_gl_proc("gl" #name)
    LP(GetString); LP(GenTextures); LP(BindTexture); LP(TexImage2D); LP(TexSubImage2D); LP(TexParameteri);
    LP(ActiveTexture); LP(CreateShader); LP(ShaderSource); LP(CompileShader);
    LP(CreateProgram); LP(AttachShader); LP(LinkProgram); LP(UseProgram);
    LP(GetAttribLocation); LP(GetUniformLocation); LP(Uniform1i);
    LP(GenBuffers); LP(BindBuffer); LP(BindFramebuffer); LP(BufferData);
    LP(EnableVertexAttribArray); LP(DisableVertexAttribArray); LP(VertexAttribPointer);
    LP(DrawArrays); LP(Disable); LP(Enable); LP(BlendFunc); LP(IsEnabled); LP(GetIntegerv); LP(Viewport); LP(PixelStorei);
#undef LP
    if (g_gl.GetString) {
        const char *r = (const char *)g_gl.GetString(GL_RENDERER);
        if (r) parse_gpu_name(r);
    }
    if (!g_gl.CreateProgram || !g_gl.GenTextures || !g_gl.DrawArrays) return;

    static const char *vs_src =
        "attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;"
        "void main(){ v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }";
    static const char *fs_src =
        "precision mediump float; varying vec2 v_uv; uniform sampler2D u_tex;"
        "void main(){ gl_FragColor = texture2D(u_tex, v_uv); }";

    GLuint vs = g_gl.CreateShader(GL_VERTEX_SHADER);
    g_gl.ShaderSource(vs, 1, &vs_src, NULL);
    g_gl.CompileShader(vs);
    GLuint fs = g_gl.CreateShader(GL_FRAGMENT_SHADER);
    g_gl.ShaderSource(fs, 1, &fs_src, NULL);
    g_gl.CompileShader(fs);
    g_gl.prog = g_gl.CreateProgram();
    g_gl.AttachShader(g_gl.prog, vs);
    g_gl.AttachShader(g_gl.prog, fs);
    g_gl.LinkProgram(g_gl.prog);
    g_gl.a_pos = g_gl.GetAttribLocation(g_gl.prog, "a_pos");
    g_gl.a_uv  = g_gl.GetAttribLocation(g_gl.prog, "a_uv");
    g_gl.u_tex = g_gl.GetUniformLocation(g_gl.prog, "u_tex");

    g_gl.GenTextures(1, &g_gl.tex);
    GLint prev_tex = 0, prev_vbo = 0;
    g_gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    g_gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);

    g_gl.BindTexture(GL_TEXTURE_2D, g_gl.tex);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    g_gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, OSD_W, OSD_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_osd_px);

    g_gl.GenBuffers(1, &g_gl.vbo);
    static const GLfloat quad[16] = {
        -1.0f, -1.0f,  0.0f, 1.0f,
         1.0f, -1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 0.0f,
    };
    g_gl.BindBuffer(GL_ARRAY_BUFFER, g_gl.vbo);
    g_gl.BufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

    g_gl.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
}

void saoub_osd_render(int win_w, int win_h) {
    if (!g_osd_has_data || win_w <= 0 || win_h <= 0) return;
    osd_gl_init();
    if (!g_gl.prog || !g_gl.tex) return;

    GLint prev_prog = 0, prev_act = 0, prev_tex = 0, prev_vbo = 0, prev_fb = 0, prev_vp[4] = {0,0,0,0};
    GLboolean was_blend = g_gl.IsEnabled(GL_BLEND);
    GLboolean was_depth = g_gl.IsEnabled(GL_DEPTH_TEST);
    GLboolean was_scis  = g_gl.IsEnabled(GL_SCISSOR_TEST);
    GLboolean was_cull  = g_gl.IsEnabled(GL_CULL_FACE);
    g_gl.GetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    g_gl.GetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    g_gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    g_gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    g_gl.GetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    g_gl.GetIntegerv(GL_VIEWPORT, prev_vp);

    if (g_gl.BindFramebuffer) g_gl.BindFramebuffer(GL_FRAMEBUFFER, 0);

    g_gl.ActiveTexture(GL_TEXTURE0);
    g_gl.BindTexture(GL_TEXTURE_2D, g_gl.tex);
    if (g_osd_dirty) {
        g_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        g_gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, OSD_W, OSD_H, GL_RGBA, GL_UNSIGNED_BYTE, g_osd_px);
        g_osd_dirty = 0;
    }

    int sc = (win_h >= 1600) ? 2 : 1;
    int bw = OSD_W * sc;
    int bh = OSD_H * sc;
    int margin = 12 * sc;

    g_gl.Enable(GL_BLEND);
    g_gl.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    g_gl.Disable(GL_DEPTH_TEST);
    g_gl.Disable(GL_SCISSOR_TEST);
    g_gl.Disable(GL_CULL_FACE);
    g_gl.Viewport(margin, win_h - bh - margin, bw, bh);

    g_gl.UseProgram(g_gl.prog);
    g_gl.Uniform1i(g_gl.u_tex, 0);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, g_gl.vbo);
    g_gl.EnableVertexAttribArray((GLuint)g_gl.a_pos);
    g_gl.EnableVertexAttribArray((GLuint)g_gl.a_uv);
    g_gl.VertexAttribPointer((GLuint)g_gl.a_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)0);
    g_gl.VertexAttribPointer((GLuint)g_gl.a_uv,  2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)(2 * sizeof(GLfloat)));
    g_gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_gl.DisableVertexAttribArray((GLuint)g_gl.a_pos);
    g_gl.DisableVertexAttribArray((GLuint)g_gl.a_uv);

    g_gl.UseProgram((GLuint)prev_prog);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
    g_gl.ActiveTexture((GLenum)prev_act);
    g_gl.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    if (g_gl.BindFramebuffer) g_gl.BindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    g_gl.Viewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (!was_blend) g_gl.Disable(GL_BLEND);
    if (was_depth)  g_gl.Enable(GL_DEPTH_TEST);
    if (was_scis)   g_gl.Enable(GL_SCISSOR_TEST);
    if (was_cull)   g_gl.Enable(GL_CULL_FACE);
}
