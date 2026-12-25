/* saoub_upscale.c - Cross-GPU GLES 2.0/3.0 Spatial Upscaling Post-Process Pass.
 * Works on 100% of GPUs (NVIDIA, AMD, Intel) without requiring 3D motion vectors.
 * Supported modes via SAOUB_UPSCALER env var:
 *   off      - Standard hardware bilinear
 *   fsr1     - Edge-adaptive spatial upscale + RCAS sharpening (AMD FSR 1.0 style)
 *   cas      - Contrast Adaptive Sharpening (AMD CAS)
 *   nis      - Directional 5-tap sharpen + halo clamping (NVIDIA NIS style)
 *   bicubic  - Catmull-Rom 16-tap bicubic interpolation
 *   anime4k  - 2D edge-aware line-art sharpening (ideal for anime / SAOUB)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;

#define GL_FRAMEBUFFER          0x8D40
#define GL_RENDERBUFFER         0x8D41
#define GL_COLOR_ATTACHMENT0    0x8CE0
#define GL_DEPTH_STENCIL_ATTACH 0x821A
#define GL_DEPTH24_STENCIL8     0x88F0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_TEXTURE_2D           0x0DE1
#define GL_TEXTURE0             0x84C0
#define GL_RGBA                 0x1908
#define GL_UNSIGNED_BYTE        0x1401
#define GL_TEXTURE_MIN_FILTER   0x2801
#define GL_TEXTURE_MAG_FILTER   0x2800
#define GL_TEXTURE_WRAP_S       0x2802
#define GL_TEXTURE_WRAP_T       0x2803
#define GL_LINEAR               0x2601
#define GL_CLAMP_TO_EDGE        0x812F
#define GL_VERTEX_SHADER        0x8B31
#define GL_FRAGMENT_SHADER      0x8B30
#define GL_COMPILE_STATUS       0x8B81
#define GL_LINK_STATUS          0x8B82
#define GL_ARRAY_BUFFER         0x8892
#define GL_STATIC_DRAW          0x88E4
#define GL_TRIANGLE_STRIP       0x0005
#define GL_FLOAT                0x1406
#define GL_BLEND                0x0BE2
#define GL_DEPTH_TEST           0x0B71
#define GL_SCISSOR_TEST         0x0C11
#define GL_CULL_FACE            0x0B44
#define GL_CURRENT_PROGRAM      0x8B8D
#define GL_ACTIVE_TEXTURE       0x84E0
#define GL_TEXTURE_BINDING_2D   0x8069
#define GL_TEXTURE1             0x84C1
#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_VIEWPORT             0x0BA2
#define GL_COLOR_BUFFER_BIT     0x4000

static void *(*g_gl_sym)(const char *) = NULL;

static int g_mode = 0;    /* 0=off, 1=fsr1, 2=cas, 3=nis, 4=bicubic, 5=anime4k */
static int g_fg_mult = 0; /* 0=off, 2=2X optical-flow framegen, 3=3X optical-flow framegen */
static int g_ready = 0;
static int g_failed = 0;
static int g_rw = 0, g_rh = 0, g_cw = 0, g_ch = 0;
static GLuint g_fbo = 0, g_tex_pair[2] = {0, 0}, g_rbo = 0, g_prog = 0, g_vbo = 0;
static int g_cur_idx = 0, g_have_prev = 0;
static GLint g_loc_tex = -1, g_loc_res = -1, g_loc_pos = -1;
static GLuint g_fg_prog = 0;
static GLint g_fg_prev = -1, g_fg_curr = -1, g_fg_res = -1, g_fg_alpha = -1, g_fg_pos = -1;

static const char *VS_SRC =
    "attribute vec2 aPos;\n"
    "varying vec2 vUv;\n"
    "void main() {\n"
    "  vUv = aPos * 0.5 + 0.5;\n"
    "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
    "}\n";

/* FSR 1.0 / RCAS-inspired edge-adaptive sharpen (safe lobe weight, strictly clamped to [mn, mx]) */
static const char *FS_FSR1 =
    "precision mediump float;\n"
    "varying vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec2 uTexSize;\n"
    "void main() {\n"
    "  vec2 px = 1.0 / uTexSize;\n"
    "  vec3 c = texture2D(uTex, vUv).rgb;\n"
    "  vec3 n = texture2D(uTex, vUv + vec2(0.0, -px.y)).rgb;\n"
    "  vec3 s = texture2D(uTex, vUv + vec2(0.0,  px.y)).rgb;\n"
    "  vec3 w = texture2D(uTex, vUv + vec2(-px.x, 0.0)).rgb;\n"
    "  vec3 e = texture2D(uTex, vUv + vec2( px.x, 0.0)).rgb;\n"
    "  vec3 mn = min(min(min(n, s), min(w, e)), c);\n"
    "  vec3 mx = max(max(max(n, s), max(w, e)), c);\n"
    "  /* Official RCAS safe limit: lobe strictly in [-0.14, 0.0] so denominator >= 0.44 */\n"
    "  vec3 hitMin = min(mn, 1.0 - mx) / max(mx, vec3(0.0001));\n"
    "  vec3 amp = sqrt(clamp(hitMin, 0.0, 1.0));\n"
    "  vec3 wt = amp * (-0.14);\n"
    "  vec3 outC = (c + (n + s + w + e) * wt) / max(1.0 + 4.0 * wt, vec3(0.44));\n"
    "  gl_FragColor = vec4(clamp(outC, mn, mx), 1.0);\n"
    "}\n";

/* AMD Contrast Adaptive Sharpening (CAS) */
static const char *FS_CAS =
    "precision mediump float;\n"
    "varying vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec2 uTexSize;\n"
    "void main() {\n"
    "  vec2 px = 1.0 / uTexSize;\n"
    "  vec3 e = texture2D(uTex, vUv).rgb;\n"
    "  vec3 b = texture2D(uTex, vUv + vec2(0.0, -px.y)).rgb;\n"
    "  vec3 d = texture2D(uTex, vUv + vec2(-px.x, 0.0)).rgb;\n"
    "  vec3 f = texture2D(uTex, vUv + vec2( px.x, 0.0)).rgb;\n"
    "  vec3 h = texture2D(uTex, vUv + vec2(0.0,  px.y)).rgb;\n"
    "  vec3 mn = min(min(min(d, e), min(f, b)), h);\n"
    "  vec3 mx = max(max(max(d, e), max(f, b)), h);\n"
    "  vec3 amp = sqrt(clamp(min(mn, 2.0 - mx) / max(mx, vec3(0.0001)), 0.0, 1.0));\n"
    "  float peak = -1.0 / mix(10.0, 6.0, 0.5);\n"
    "  vec3 w = amp * peak;\n"
    "  vec3 outC = (e + (b + d + f + h) * w) / max(1.0 + 4.0 * w, vec3(0.44));\n"
    "  gl_FragColor = vec4(clamp(outC, mn, mx), 1.0);\n"
    "}\n";

/* NVIDIA NIS-inspired directional sharpen with halo clamp */
static const char *FS_NIS =
    "precision mediump float;\n"
    "varying vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec2 uTexSize;\n"
    "void main() {\n"
    "  vec2 px = 1.0 / uTexSize;\n"
    "  vec3 c  = texture2D(uTex, vUv).rgb;\n"
    "  vec3 nw = texture2D(uTex, vUv + vec2(-px.x, -px.y)).rgb;\n"
    "  vec3 ne = texture2D(uTex, vUv + vec2( px.x, -px.y)).rgb;\n"
    "  vec3 sw = texture2D(uTex, vUv + vec2(-px.x,  px.y)).rgb;\n"
    "  vec3 se = texture2D(uTex, vUv + vec2( px.x,  px.y)).rgb;\n"
    "  vec3 n  = texture2D(uTex, vUv + vec2(0.0, -px.y)).rgb;\n"
    "  vec3 s  = texture2D(uTex, vUv + vec2(0.0,  px.y)).rgb;\n"
    "  vec3 w  = texture2D(uTex, vUv + vec2(-px.x, 0.0)).rgb;\n"
    "  vec3 e  = texture2D(uTex, vUv + vec2( px.x, 0.0)).rgb;\n"
    "  vec3 blur = (n + s + w + e) * 0.175 + (nw + ne + sw + se) * 0.075;\n"
    "  vec3 mn = min(min(min(n, s), min(w, e)), c);\n"
    "  vec3 mx = max(max(max(n, s), max(w, e)), c);\n"
    "  vec3 outC = clamp(c + (c - blur) * 0.35, mn, mx);\n"
    "  gl_FragColor = vec4(outC, 1.0);\n"
    "}\n";

/* Catmull-Rom Bicubic */
static const char *FS_BICUBIC =
    "precision mediump float;\n"
    "varying vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec2 uTexSize;\n"
    "vec4 cubic(float v) {\n"
    "  vec4 n = vec4(1.0, 2.0, 3.0, 4.0) - v;\n"
    "  vec4 s = n * n * n;\n"
    "  float x = s.x;\n"
    "  float y = s.y - 4.0 * s.x;\n"
    "  float z = s.z - 4.0 * s.y + 6.0 * s.x;\n"
    "  float w = 6.0 - x - y - z;\n"
    "  return vec4(x, y, z, w) * (1.0 / 6.0);\n"
    "}\n"
    "void main() {\n"
    "  vec2 texCoords = vUv * uTexSize - 0.5;\n"
    "  vec2 fxy = fract(texCoords);\n"
    "  texCoords -= fxy;\n"
    "  vec4 xcubic = cubic(fxy.x);\n"
    "  vec4 ycubic = cubic(fxy.y);\n"
    "  vec4 c = texCoords.xxyy + vec2(-0.5, 1.5).xyxy;\n"
    "  vec4 s = vec4(xcubic.xz + xcubic.yw, ycubic.xz + ycubic.yw);\n"
    "  vec4 offset = c + vec4(xcubic.yw, ycubic.yw) / s;\n"
    "  offset *= vec2(1.0 / uTexSize.x, 1.0 / uTexSize.y).xxyy;\n"
    "  vec4 s0 = texture2D(uTex, offset.xz);\n"
    "  vec4 s1 = texture2D(uTex, offset.yz);\n"
    "  vec4 s2 = texture2D(uTex, offset.xw);\n"
    "  vec4 s3 = texture2D(uTex, offset.yw);\n"
    "  float sx = s.x / (s.x + s.y);\n"
    "  float sy = s.z / (s.z + s.w);\n"
    "  gl_FragColor = vec4(mix(mix(s3, s2, sx), mix(s1, s0, sx), sy).rgb, 1.0);\n"
    "}\n";

/* Anime4K-style 2D edge-aware line-art sharpener */
static const char *FS_ANIME4K =
    "precision mediump float;\n"
    "varying vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec2 uTexSize;\n"
    "float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    "void main() {\n"
    "  vec2 px = 1.0 / uTexSize;\n"
    "  vec3 c  = texture2D(uTex, vUv).rgb;\n"
    "  vec3 n  = texture2D(uTex, vUv + vec2(0.0, -px.y)).rgb;\n"
    "  vec3 s  = texture2D(uTex, vUv + vec2(0.0,  px.y)).rgb;\n"
    "  vec3 w  = texture2D(uTex, vUv + vec2(-px.x, 0.0)).rgb;\n"
    "  vec3 e  = texture2D(uTex, vUv + vec2( px.x, 0.0)).rgb;\n"
    "  float ln = luma(n), ls = luma(s), lw = luma(w), le = luma(e), lc = luma(c);\n"
    "  float gx = le - lw;\n"
    "  float gy = ls - ln;\n"
    "  float grad = sqrt(gx * gx + gy * gy);\n"
    "  float darkMask = clamp(1.0 - lc, 0.0, 1.0);\n"
    "  float str = clamp(grad * 1.4, 0.0, 1.0) * (0.45 + 0.35 * darkMask);\n"
    "  vec3 lap = (c * 4.0 - (n + s + w + e));\n"
    "  vec3 mn = min(min(min(n, s), min(w, e)), c);\n"
    "  vec3 mx = max(max(max(n, s), max(w, e)), c);\n"
    "  vec3 outC = clamp(c + lap * str * 0.24, mn, mx);\n"
    "  gl_FragColor = vec4(outC, 1.0);\n"
    "}\n";

static const char *FS_PASSTHROUGH =
    "precision mediump float;\n"
    "varying vec2 vUv;\n"
    "uniform sampler2D uTex;\n"
    "void main() { gl_FragColor = vec4(texture2D(uTex, vUv).rgb, 1.0); }\n";

/* Cross-GPU Optical-Flow Frame Generation shader (works on NVIDIA / AMD / Intel) */
static const char *FS_FRAMEGEN =
    "precision mediump float;\n"
    "varying vec2 vUv;\n"
    "uniform sampler2D uPrevTex;\n"
    "uniform sampler2D uCurrTex;\n"
    "uniform vec2 uTexSize;\n"
    "uniform float uAlpha;\n"
    "float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    "void main() {\n"
    "  vec2 px = 1.0 / uTexSize;\n"
    "  vec3 p0 = texture2D(uPrevTex, vUv).rgb;\n"
    "  vec3 c0 = texture2D(uCurrTex, vUv).rgb;\n"
    "  float dt = luma(c0) - luma(p0);\n"
    "  /* Scene cut or static UI pixel: avoid ghosting by snapping/blending cleanly */\n"
    "  if (abs(dt) < 0.008) { gl_FragColor = vec4(mix(p0, c0, uAlpha), 1.0); return; }\n"
    "  if (abs(dt) > 0.45)  { gl_FragColor = vec4(uAlpha < 0.5 ? p0 : c0, 1.0); return; }\n"
    "  /* Fast single-pass spatial gradient optical flow (2px neighborhood) */\n"
    "  vec2 step2 = px * 2.0;\n"
    "  float ix = 0.5 * ((luma(texture2D(uCurrTex, vUv + vec2(step2.x, 0.0)).rgb) - luma(texture2D(uCurrTex, vUv - vec2(step2.x, 0.0)).rgb)) +\n"
    "                    (luma(texture2D(uPrevTex, vUv + vec2(step2.x, 0.0)).rgb) - luma(texture2D(uPrevTex, vUv - vec2(step2.x, 0.0)).rgb)));\n"
    "  float iy = 0.5 * ((luma(texture2D(uCurrTex, vUv + vec2(0.0, step2.y)).rgb) - luma(texture2D(uCurrTex, vUv - vec2(0.0, step2.y)).rgb)) +\n"
    "                    (luma(texture2D(uPrevTex, vUv + vec2(0.0, step2.y)).rgb) - luma(texture2D(uPrevTex, vUv - vec2(0.0, step2.y)).rgb)));\n"
    "  float denom = ix * ix + iy * iy + 0.015;\n"
    "  vec2 flow = clamp(vec2(-dt * ix / denom, -dt * iy / denom), vec2(-3.0), vec2(3.0)) * step2;\n"
    "  vec3 wp = texture2D(uPrevTex, clamp(vUv + flow * uAlpha, vec2(0.001), vec2(0.999))).rgb;\n"
    "  vec3 wc = texture2D(uCurrTex, clamp(vUv - flow * (1.0 - uAlpha), vec2(0.001), vec2(0.999))).rgb;\n"
    "  gl_FragColor = vec4(mix(wp, wc, uAlpha), 1.0);\n"
    "}\n";

static int parse_mode(const char *s) {
    if (!s || !s[0] || !strcmp(s, "off")) return 0;
    if (!strcmp(s, "fsr1"))    return 1;
    if (!strcmp(s, "cas"))     return 2;
    if (!strcmp(s, "nis"))     return 3;
    if (!strcmp(s, "bicubic")) return 4;
    if (!strcmp(s, "anime4k")) return 5;
    return 0;
}

int saoub_framegen_mult(void) { return g_fg_mult; }

void saoub_upscale_init(void *(*sym_loader)(const char *)) {
    g_gl_sym = sym_loader;
    const char *env = getenv("SAOUB_UPSCALER");
    g_mode = parse_mode(env);
    const char *fg = getenv("SAOUB_FRAMEGEN");
    int fm = fg ? atoi(fg) : 0;
    g_fg_mult = (fm == 2 || fm == 3) ? fm : 0;
    fprintf(stderr, "[upscale] Cross-GPU spatial upscaler mode: %s (%d) | FrameGen: %s\n",
            env ? env : "off", g_mode, g_fg_mult == 3 ? "3X" : (g_fg_mult == 2 ? "2X" : "OFF"));
}

void saoub_upscale_set_sizes(int render_w, int render_h, int client_w, int client_h) {
    if (render_w > 0 && render_h > 0 && (render_w != g_rw || render_h != g_rh)) {
        g_rw = render_w;
        g_rh = render_h;
        g_ready = 0; /* Recreate offscreen FBO on next frame */
    }
    if (client_w > 0 && client_h > 0) {
        g_cw = client_w;
        g_ch = client_h;
    }
}

static GLuint compile_shader(GLenum type, const char *src) {
    typedef GLuint (__stdcall *PFN_create)(GLenum);
    typedef void (__stdcall *PFN_source)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    typedef void (__stdcall *PFN_compile)(GLuint);
    typedef void (__stdcall *PFN_getiv)(GLuint, GLenum, GLint *);
    typedef void (__stdcall *PFN_del)(GLuint);
    PFN_create pCr = (PFN_create)g_gl_sym("glCreateShader");
    PFN_source pSr = (PFN_source)g_gl_sym("glShaderSource");
    PFN_compile pCp = (PFN_compile)g_gl_sym("glCompileShader");
    PFN_getiv pGv = (PFN_getiv)g_gl_sym("glGetShaderiv");
    PFN_del pDl = (PFN_del)g_gl_sym("glDeleteShader");
    if (!pCr || !pSr || !pCp || !pGv) return 0;
    GLuint sh = pCr(type);
    pSr(sh, 1, &src, NULL);
    pCp(sh);
    GLint ok = 0;
    pGv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        if (pDl) pDl(sh);
        return 0;
    }
    return sh;
}

static int ensure_resources(void) {
    if ((g_mode == 0 && g_fg_mult < 2) || g_failed || !g_gl_sym || g_rw <= 0 || g_rh <= 0) return 0;
    if (g_ready) return 1;

    typedef void (__stdcall *PFN_gen)(GLsizei, GLuint *);
    typedef void (__stdcall *PFN_bind)(GLenum, GLuint);
    typedef void (__stdcall *PFN_tex2d)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    typedef void (__stdcall *PFN_texpi)(GLenum, GLenum, GLint);
    typedef void (__stdcall *PFN_rbst)(GLenum, GLenum, GLsizei, GLsizei);
    typedef void (__stdcall *PFN_fbt2d)(GLenum, GLenum, GLenum, GLuint, GLint);
    typedef void (__stdcall *PFN_fbrb)(GLenum, GLenum, GLenum, GLuint);
    typedef GLenum (__stdcall *PFN_chk)(GLenum);
    typedef void (__stdcall *PFN_bufdata)(GLenum, ptrdiff_t, const void *, GLenum);
    typedef GLuint (__stdcall *PFN_crprog)(void);
    typedef void (__stdcall *PFN_att)(GLuint, GLuint);
    typedef void (__stdcall *PFN_link)(GLuint);
    typedef void (__stdcall *PFN_gpiv)(GLuint, GLenum, GLint *);
    typedef GLint (__stdcall *PFN_gloc)(GLuint, const GLchar *);
    typedef void (__stdcall *PFN_getiv)(GLenum, GLint *);

    PFN_gen pGenFb = (PFN_gen)g_gl_sym("glGenFramebuffers");
    PFN_gen pGenTx = (PFN_gen)g_gl_sym("glGenTextures");
    PFN_gen pGenRb = (PFN_gen)g_gl_sym("glGenRenderbuffers");
    PFN_gen pGenBf = (PFN_gen)g_gl_sym("glGenBuffers");
    PFN_bind pBindFb = (PFN_bind)g_gl_sym("glBindFramebuffer");
    PFN_bind pBindTx = (PFN_bind)g_gl_sym("glBindTexture");
    PFN_bind pBindRb = (PFN_bind)g_gl_sym("glBindRenderbuffer");
    PFN_bind pBindBf = (PFN_bind)g_gl_sym("glBindBuffer");
    PFN_tex2d pTex2d = (PFN_tex2d)g_gl_sym("glTexImage2D");
    PFN_texpi pTexPi = (PFN_texpi)g_gl_sym("glTexParameteri");
    PFN_rbst pRbSt = (PFN_rbst)g_gl_sym("glRenderbufferStorage");
    PFN_fbt2d pFbT2d = (PFN_fbt2d)g_gl_sym("glFramebufferTexture2D");
    PFN_fbrb pFbRb = (PFN_fbrb)g_gl_sym("glFramebufferRenderbuffer");
    PFN_chk pChk = (PFN_chk)g_gl_sym("glCheckFramebufferStatus");
    PFN_bufdata pBufD = (PFN_bufdata)g_gl_sym("glBufferData");
    PFN_crprog pCrP = (PFN_crprog)g_gl_sym("glCreateProgram");
    PFN_att pAtt = (PFN_att)g_gl_sym("glAttachShader");
    PFN_link pLink = (PFN_link)g_gl_sym("glLinkProgram");
    PFN_gpiv pGpiv = (PFN_gpiv)g_gl_sym("glGetProgramiv");
    PFN_gloc pULoc = (PFN_gloc)g_gl_sym("glGetUniformLocation");
    PFN_gloc pALoc = (PFN_gloc)g_gl_sym("glGetAttribLocation");
    PFN_getiv pGetI = (PFN_getiv)g_gl_sym("glGetIntegerv");

    if (!pGenFb || !pGenTx || !pBindFb || !pBindTx || !pTex2d || !pTexPi || !pFbT2d || !pChk || !pCrP || !pLink) {
        g_failed = 1;
        return 0;
    }

    GLint prev_fb = 0, prev_tx = 0, prev_bf = 0;
    if (pGetI) {
        pGetI(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &prev_fb);
        pGetI(GL_TEXTURE_BINDING_2D, &prev_tx);
        pGetI(GL_ARRAY_BUFFER_BINDING, &prev_bf);
    }

    if (!g_prog) {
        const char *fs_src = FS_PASSTHROUGH;
        if (g_mode == 1) fs_src = FS_FSR1;
        else if (g_mode == 2) fs_src = FS_CAS;
        else if (g_mode == 3) fs_src = FS_NIS;
        else if (g_mode == 4) fs_src = FS_BICUBIC;
        else if (g_mode == 5) fs_src = FS_ANIME4K;
        GLuint vs = compile_shader(GL_VERTEX_SHADER, VS_SRC);
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
        if (!vs || !fs) {
            fprintf(stderr, "[upscale] shader compile failed — falling back to off\n");
            g_failed = 1;
            return 0;
        }
        g_prog = pCrP();
        pAtt(g_prog, vs);
        pAtt(g_prog, fs);
        pLink(g_prog);
        GLint ok = 0;
        pGpiv(g_prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            fprintf(stderr, "[upscale] program link failed — falling back to off\n");
            g_failed = 1;
            return 0;
        }
        g_loc_tex = pULoc(g_prog, "uTex");
        g_loc_res = pULoc(g_prog, "uTexSize");
        g_loc_pos = pALoc(g_prog, "aPos");
    }

    if (g_fg_mult >= 2 && !g_fg_prog) {
        GLuint vs = compile_shader(GL_VERTEX_SHADER, VS_SRC);
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS_FRAMEGEN);
        if (vs && fs) {
            g_fg_prog = pCrP();
            pAtt(g_fg_prog, vs);
            pAtt(g_fg_prog, fs);
            pLink(g_fg_prog);
            GLint ok = 0;
            pGpiv(g_fg_prog, GL_LINK_STATUS, &ok);
            if (ok) {
                g_fg_prev  = pULoc(g_fg_prog, "uPrevTex");
                g_fg_curr  = pULoc(g_fg_prog, "uCurrTex");
                g_fg_res   = pULoc(g_fg_prog, "uTexSize");
                g_fg_alpha = pULoc(g_fg_prog, "uAlpha");
                g_fg_pos   = pALoc(g_fg_prog, "aPos");
            } else {
                g_fg_prog = 0;
                g_fg_mult = 0;
            }
        } else {
            g_fg_mult = 0;
        }
    }

    if (!g_vbo && pGenBf && pBindBf && pBufD) {
        static const GLfloat quad[8] = { -1.0f, -1.0f,  1.0f, -1.0f,  -1.0f, 1.0f,  1.0f, 1.0f };
        pGenBf(1, &g_vbo);
        pBindBf(GL_ARRAY_BUFFER, g_vbo);
        pBufD(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    }

    if (!g_fbo) pGenFb(1, &g_fbo);
    int ntex = (g_fg_mult >= 2) ? 2 : 1;
    for (int i = 0; i < ntex; i++) {
        if (!g_tex_pair[i]) pGenTx(1, &g_tex_pair[i]);
        pBindTx(GL_TEXTURE_2D, g_tex_pair[i]);
        pTex2d(GL_TEXTURE_2D, 0, GL_RGBA, g_rw, g_rh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        pTexPi(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        pTexPi(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        pTexPi(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        pTexPi(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    pBindFb(GL_FRAMEBUFFER, g_fbo);
    g_cur_idx = 0;
    g_have_prev = 0;
    pFbT2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_tex_pair[0], 0);
    if (pGenRb && pBindRb && pRbSt && pFbRb) {
        if (!g_rbo) pGenRb(1, &g_rbo);
        pBindRb(GL_RENDERBUFFER, g_rbo);
        pRbSt(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, g_rw, g_rh);
        pFbRb(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACH, GL_RENDERBUFFER, g_rbo);
    }

    if (pChk(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[upscale] FBO incomplete — falling back to off\n");
        pBindFb(GL_FRAMEBUFFER, (GLuint)prev_fb);
        g_failed = 1;
        return 0;
    }

    pBindFb(GL_FRAMEBUFFER, (GLuint)prev_fb);
    pBindTx(GL_TEXTURE_2D, (GLuint)prev_tx);
    if (pBindBf) pBindBf(GL_ARRAY_BUFFER, (GLuint)prev_bf);

    g_ready = 1;
    fprintf(stderr, "[upscale] Active: %dx%d -> %dx%d (mode=%d)\n", g_rw, g_rh, g_cw, g_ch, g_mode);
    return 1;
}

/* Redirect game's bind-to-0 framebuffer calls to our offscreen upscale FBO */
GLuint saoub_upscale_remap_fbo(GLuint fb) {
    if (fb == 0 && (g_mode > 0 || g_fg_mult >= 2) && ensure_resources()) {
        return g_fbo;
    }
    return fb;
}

/* Present an optical-flow interpolated intermediate frame (alpha in (0, 1)) to screen framebuffer 0 */
void saoub_framegen_present_interp(float alpha) {
    if (g_fg_mult < 2 || !g_ready || !g_have_prev || !g_fg_prog || g_cw <= 0 || g_ch <= 0) return;

    typedef void (__stdcall *PFN_getiv)(GLenum, GLint *);
    typedef GLboolean (__stdcall *PFN_isen)(GLenum);
    typedef void (__stdcall *PFN_toggle)(GLenum);
    typedef void (__stdcall *PFN_bind)(GLenum, GLuint);
    typedef void (__stdcall *PFN_act)(GLenum);
    typedef void (__stdcall *PFN_use)(GLuint);
    typedef void (__stdcall *PFN_vp)(GLint, GLint, GLsizei, GLsizei);
    typedef void (__stdcall *PFN_u1i)(GLint, GLint);
    typedef void (__stdcall *PFN_u1f)(GLint, GLfloat);
    typedef void (__stdcall *PFN_u2f)(GLint, GLfloat, GLfloat);
    typedef void (__stdcall *PFN_enva)(GLuint);
    typedef void (__stdcall *PFN_vap)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    typedef void (__stdcall *PFN_draw)(GLenum, GLint, GLsizei);

    PFN_getiv pGetI = (PFN_getiv)g_gl_sym("glGetIntegerv");
    PFN_isen pIsEn = (PFN_isen)g_gl_sym("glIsEnabled");
    PFN_toggle pEn = (PFN_toggle)g_gl_sym("glEnable");
    PFN_toggle pDis = (PFN_toggle)g_gl_sym("glDisable");
    PFN_bind pBindFb = (PFN_bind)g_gl_sym("glBindFramebuffer");
    PFN_bind pBindTx = (PFN_bind)g_gl_sym("glBindTexture");
    PFN_bind pBindBf = (PFN_bind)g_gl_sym("glBindBuffer");
    PFN_act pAct = (PFN_act)g_gl_sym("glActiveTexture");
    PFN_use pUse = (PFN_use)g_gl_sym("glUseProgram");
    PFN_vp pVp = (PFN_vp)g_gl_sym("glViewport");
    PFN_u1i pU1i = (PFN_u1i)g_gl_sym("glUniform1i");
    PFN_u1f pU1f = (PFN_u1f)g_gl_sym("glUniform1f");
    PFN_u2f pU2f = (PFN_u2f)g_gl_sym("glUniform2f");
    PFN_enva pEnVA = (PFN_enva)g_gl_sym("glEnableVertexAttribArray");
    PFN_enva pDisVA = (PFN_enva)g_gl_sym("glDisableVertexAttribArray");
    PFN_vap pVAP = (PFN_vap)g_gl_sym("glVertexAttribPointer");
    PFN_draw pDraw = (PFN_draw)g_gl_sym("glDrawArrays");

    GLint prev_prog = 0, prev_act = GL_TEXTURE0, prev_tx = 0, prev_bf = 0, prev_fb = 0, prev_vp[4] = {0};
    pGetI(GL_CURRENT_PROGRAM, &prev_prog);
    pGetI(GL_ACTIVE_TEXTURE, &prev_act);
    pGetI(GL_TEXTURE_BINDING_2D, &prev_tx);
    pGetI(GL_ARRAY_BUFFER_BINDING, &prev_bf);
    pGetI(0x8CA6, &prev_fb);
    pGetI(GL_VIEWPORT, prev_vp);
    GLboolean en_blend = pIsEn(GL_BLEND), en_depth = pIsEn(GL_DEPTH_TEST), en_scis = pIsEn(GL_SCISSOR_TEST), en_cull = pIsEn(GL_CULL_FACE);

    pDis(GL_BLEND); pDis(GL_DEPTH_TEST); pDis(GL_SCISSOR_TEST); pDis(GL_CULL_FACE);
    pBindFb(GL_FRAMEBUFFER, 0);
    pVp(0, 0, g_cw, g_ch);
    pUse(g_fg_prog);

    GLuint prevTex = g_tex_pair[g_cur_idx ^ 1];
    GLuint currTex = g_tex_pair[g_cur_idx];
    pAct(GL_TEXTURE0); pBindTx(GL_TEXTURE_2D, prevTex);
    pAct(GL_TEXTURE1); pBindTx(GL_TEXTURE_2D, currTex);
    if (g_fg_prev  >= 0) pU1i(g_fg_prev, 0);
    if (g_fg_curr  >= 0) pU1i(g_fg_curr, 1);
    if (g_fg_res   >= 0) pU2f(g_fg_res, (GLfloat)g_rw, (GLfloat)g_rh);
    if (g_fg_alpha >= 0) pU1f(g_fg_alpha, alpha);

    pBindBf(GL_ARRAY_BUFFER, g_vbo);
    if (g_fg_pos >= 0) {
        pEnVA((GLuint)g_fg_pos);
        pVAP((GLuint)g_fg_pos, 2, GL_FLOAT, 0, 8, (const void *)0);
    }
    pDraw(GL_TRIANGLE_STRIP, 0, 4);
    if (g_fg_pos >= 0) pDisVA((GLuint)g_fg_pos);

    pUse((GLuint)prev_prog);
    pAct((GLenum)prev_act);
    pBindTx(GL_TEXTURE_2D, (GLuint)prev_tx);
    pBindBf(GL_ARRAY_BUFFER, (GLuint)prev_bf);
    pBindFb(GL_FRAMEBUFFER, (GLuint)prev_fb);
    pVp(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (en_blend) pEn(GL_BLEND);
    if (en_depth) pEn(GL_DEPTH_TEST);
    if (en_scis)  pEn(GL_SCISSOR_TEST);
    if (en_cull)  pEn(GL_CULL_FACE);
}

/* Run spatial upscale shader pass from offscreen FBO -> screen framebuffer 0 */
void saoub_upscale_present(void) {
    if ((g_mode == 0 && g_fg_mult < 2) || !g_ready || g_cw <= 0 || g_ch <= 0) return;

    typedef void (__stdcall *PFN_getiv)(GLenum, GLint *);
    typedef GLboolean (__stdcall *PFN_isen)(GLenum);
    typedef void (__stdcall *PFN_toggle)(GLenum);
    typedef void (__stdcall *PFN_bind)(GLenum, GLuint);
    typedef void (__stdcall *PFN_act)(GLenum);
    typedef void (__stdcall *PFN_use)(GLuint);
    typedef void (__stdcall *PFN_vp)(GLint, GLint, GLsizei, GLsizei);
    typedef void (__stdcall *PFN_u1i)(GLint, GLint);
    typedef void (__stdcall *PFN_u2f)(GLint, GLfloat, GLfloat);
    typedef void (__stdcall *PFN_enva)(GLuint);
    typedef void (__stdcall *PFN_vap)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    typedef void (__stdcall *PFN_draw)(GLenum, GLint, GLsizei);

    PFN_getiv pGetI = (PFN_getiv)g_gl_sym("glGetIntegerv");
    PFN_isen pIsEn = (PFN_isen)g_gl_sym("glIsEnabled");
    PFN_toggle pEn = (PFN_toggle)g_gl_sym("glEnable");
    PFN_toggle pDis = (PFN_toggle)g_gl_sym("glDisable");
    PFN_bind pBindFb = (PFN_bind)g_gl_sym("glBindFramebuffer");
    PFN_bind pBindTx = (PFN_bind)g_gl_sym("glBindTexture");
    PFN_bind pBindBf = (PFN_bind)g_gl_sym("glBindBuffer");
    PFN_act pAct = (PFN_act)g_gl_sym("glActiveTexture");
    PFN_use pUse = (PFN_use)g_gl_sym("glUseProgram");
    PFN_vp pVp = (PFN_vp)g_gl_sym("glViewport");
    PFN_u1i pU1i = (PFN_u1i)g_gl_sym("glUniform1i");
    PFN_u2f pU2f = (PFN_u2f)g_gl_sym("glUniform2f");
    PFN_enva pEnVA = (PFN_enva)g_gl_sym("glEnableVertexAttribArray");
    PFN_enva pDisVA = (PFN_enva)g_gl_sym("glDisableVertexAttribArray");
    PFN_vap pVAP = (PFN_vap)g_gl_sym("glVertexAttribPointer");
    PFN_draw pDraw = (PFN_draw)g_gl_sym("glDrawArrays");

    GLint prev_prog = 0, prev_act = GL_TEXTURE0, prev_tx = 0, prev_bf = 0, prev_fb = 0, prev_vp[4] = {0};
    pGetI(GL_CURRENT_PROGRAM, &prev_prog);
    pGetI(GL_ACTIVE_TEXTURE, &prev_act);
    pGetI(GL_TEXTURE_BINDING_2D, &prev_tx);
    pGetI(GL_ARRAY_BUFFER_BINDING, &prev_bf);
    pGetI(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &prev_fb);
    pGetI(GL_VIEWPORT, prev_vp);
    GLboolean en_blend = pIsEn(GL_BLEND);
    GLboolean en_depth = pIsEn(GL_DEPTH_TEST);
    GLboolean en_scis = pIsEn(GL_SCISSOR_TEST);
    GLboolean en_cull = pIsEn(GL_CULL_FACE);

    pDis(GL_BLEND);
    pDis(GL_DEPTH_TEST);
    pDis(GL_SCISSOR_TEST);
    pDis(GL_CULL_FACE);

    pBindFb(GL_FRAMEBUFFER, 0);
    pVp(0, 0, g_cw, g_ch);
    pUse(g_prog);
    pAct(GL_TEXTURE0);
    pBindTx(GL_TEXTURE_2D, g_tex_pair[g_cur_idx]);
    if (g_loc_tex >= 0) pU1i(g_loc_tex, 0);
    if (g_loc_res >= 0) pU2f(g_loc_res, (GLfloat)g_rw, (GLfloat)g_rh);
    pBindBf(GL_ARRAY_BUFFER, g_vbo);
    if (g_loc_pos >= 0) {
        pEnVA((GLuint)g_loc_pos);
        pVAP((GLuint)g_loc_pos, 2, GL_FLOAT, 0, 8, (const void *)0);
    }
    pDraw(GL_TRIANGLE_STRIP, 0, 4);
    if (g_loc_pos >= 0) pDisVA((GLuint)g_loc_pos);

    /* Flip ping-pong FBO color target for next real frame if FrameGen is active */
    if (g_fg_mult >= 2) {
        typedef void (__stdcall *PFN_fbt2d)(GLenum, GLenum, GLenum, GLuint, GLint);
        PFN_fbt2d pFbT2d = (PFN_fbt2d)g_gl_sym("glFramebufferTexture2D");
        g_have_prev = 1;
        g_cur_idx ^= 1;
        if (pFbT2d) {
            pBindFb(GL_FRAMEBUFFER, g_fbo);
            pFbT2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_tex_pair[g_cur_idx], 0);
        }
    }

    /* Restore guest GL state */
    pUse((GLuint)prev_prog);
    pAct((GLenum)prev_act);
    pBindTx(GL_TEXTURE_2D, (GLuint)prev_tx);
    pBindBf(GL_ARRAY_BUFFER, (GLuint)prev_bf);
    pBindFb(GL_FRAMEBUFFER, (GLuint)prev_fb);
    pVp(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (en_blend) pEn(GL_BLEND);
    if (en_depth) pEn(GL_DEPTH_TEST);
    if (en_scis) pEn(GL_SCISSOR_TEST);
    if (en_cull) pEn(GL_CULL_FACE);
}
