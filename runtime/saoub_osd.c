/* saoub_osd.c - RivaTuner (RTSS)-style in-game GLES 2.0 FPS & Frametime OSD Overlay.
 * Enabled when SAOUB_SHOW_FPS=1. Renders a crisp, zero-blur pixel-font HUD directly
 * inside the game viewport (works in Windowed, Borderless, and Fullscreen modes).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#endif

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;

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
#define GL_UNPACK_ALIGNMENT     0x0CF5

#define OSD_W 232
#define OSD_H 46

static uint32_t g_osd_px[OSD_W * OSD_H];
static int g_osd_dirty = 0;
static int g_osd_has_data = 0;

/* Crisp 5x7 pixel font (bit 4 = leftmost pixel, bit 0 = rightmost) */
static const uint8_t *glyph5x7(char ch) {
    static const uint8_t sp[7]   = {0,0,0,0,0,0,0};
    static const uint8_t dot[7]  = {0,0,0,0,0,0x0C,0x0C};
    static const uint8_t col[7]  = {0,0x0C,0x0C,0,0x0C,0x0C,0};
    static const uint8_t bar[7]  = {0x04,0x04,0x04,0x04,0x04,0x04,0x04};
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
    static const uint8_t cI[7]   = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t cK[7]   = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t cL[7]   = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
    static const uint8_t cM[7]   = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t cN[7]   = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
    static const uint8_t cO[7]   = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t cP[7]   = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t cR[7]   = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t cS[7]   = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t cT[7]   = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t cU[7]   = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t cV[7]   = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
    static const uint8_t cX[7]   = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    switch (ch) {
        case '0': return d0; case '1': return d1; case '2': return d2; case '3': return d3; case '4': return d4;
        case '5': return d5; case '6': return d6; case '7': return d7; case '8': return d8; case '9': return d9;
        case 'A': return cA; case 'B': return cB; case 'C': return cC; case 'D': return cD; case 'E': return cE;
        case 'F': return cF; case 'G': return cG; case 'I': return cI; case 'K': return cK; case 'L': return cL;
        case 'M': return cM; case 'N': return cN; case 'O': return cO; case 'P': return cP; case 'R': return cR;
        case 'S': return cS; case 'T': return cT; case 'U': return cU; case 'V': return cV; case 'X': return cX;
        case '.': return dot; case ':': return col; case '|': return bar;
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

void saoub_osd_update(double fps, double ms, int rw, int rh, const char *upscaler) {
    uint32_t bg     = rgba_u32(8, 12, 20, 200);
    uint32_t border = rgba_u32(44, 229, 212, 160);
    uint32_t accent = rgba_u32(255, 168, 48, 255);  /* RTSS classic amber/orange */
    uint32_t cyan   = rgba_u32(44, 229, 212, 255);  /* SAO Cardinal cyan */
    uint32_t subcol = rgba_u32(190, 210, 228, 235);
    uint32_t shad   = rgba_u32(0, 0, 0, 220);

    for (int y = 0; y < OSD_H; y++) {
        for (int x = 0; x < OSD_W; x++) {
            if (y == 0 || y == 1) g_osd_px[y * OSD_W + x] = border;
            else if (x == 0 || x == OSD_W - 1 || y == OSD_H - 1) g_osd_px[y * OSD_W + x] = rgba_u32(44, 229, 212, 70);
            else g_osd_px[y * OSD_W + x] = bg;
        }
    }

    char line1[48], line2[48];
    snprintf(line1, sizeof line1, "%3.0f FPS  %4.1f MS", fps, ms);
    snprintf(line2, sizeof line2, "D3D11 %dX%d %s", rw, rh, (upscaler && upscaler[0]) ? upscaler : "OFF");

    /* Highlight FPS number in RTSS amber, rest in crisp cyan/white */
    char fps_num[16], fps_rest[32];
    snprintf(fps_num, sizeof fps_num, "%3.0f", fps);
    snprintf(fps_rest, sizeof fps_rest, "FPS %4.1f MS", ms);
    draw_str(10, 7, 2, fps_num, accent, shad);
    draw_str(10 + 4 * 12, 7, 2, fps_rest, cyan, shad);
    draw_str(10, 28, 1, line2, subcol, shad);
    (void)line1;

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
    LP(GenTextures); LP(BindTexture); LP(TexImage2D); LP(TexSubImage2D); LP(TexParameteri);
    LP(ActiveTexture); LP(CreateShader); LP(ShaderSource); LP(CompileShader);
    LP(CreateProgram); LP(AttachShader); LP(LinkProgram); LP(UseProgram);
    LP(GetAttribLocation); LP(GetUniformLocation); LP(Uniform1i);
    LP(GenBuffers); LP(BindBuffer); LP(BufferData);
    LP(EnableVertexAttribArray); LP(DisableVertexAttribArray); LP(VertexAttribPointer);
    LP(DrawArrays); LP(Disable); LP(Enable); LP(BlendFunc); LP(IsEnabled); LP(GetIntegerv); LP(Viewport); LP(PixelStorei);
#undef LP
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

    GLint prev_prog = 0, prev_act = 0, prev_tex = 0, prev_vbo = 0, prev_vp[4] = {0,0,0,0};
    GLboolean was_blend = g_gl.IsEnabled(GL_BLEND);
    GLboolean was_depth = g_gl.IsEnabled(GL_DEPTH_TEST);
    GLboolean was_scis  = g_gl.IsEnabled(GL_SCISSOR_TEST);
    GLboolean was_cull  = g_gl.IsEnabled(GL_CULL_FACE);
    g_gl.GetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    g_gl.GetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    g_gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    g_gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    g_gl.GetIntegerv(GL_VIEWPORT, prev_vp);

    g_gl.ActiveTexture(GL_TEXTURE0);
    g_gl.BindTexture(GL_TEXTURE_2D, g_gl.tex);
    if (g_osd_dirty) {
        g_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        g_gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, OSD_W, OSD_H, GL_RGBA, GL_UNSIGNED_BYTE, g_osd_px);
        g_osd_dirty = 0;
    }

    /* Scale cleanly for 720p/1080p/4K and anchor top-left (14px margin) */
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

    /* Restore GL state */
    g_gl.UseProgram((GLuint)prev_prog);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
    g_gl.ActiveTexture((GLenum)prev_act);
    g_gl.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    g_gl.Viewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (!was_blend) g_gl.Disable(GL_BLEND);
    if (was_depth)  g_gl.Enable(GL_DEPTH_TEST);
    if (was_scis)   g_gl.Enable(GL_SCISSOR_TEST);
    if (was_cull)   g_gl.Enable(GL_CULL_FACE);
}
