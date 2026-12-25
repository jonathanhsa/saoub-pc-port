/* saoub_osd.c - SAO Alicization "Cardinal Telemetry" In-Game Performance OSD.
 * Modeled after RTSS / PresentMon 2-column vertical benchmark cards with SAO Alicization HUD styling.
 *
 * Modes (cycle with F10):
 *   0 = OFF
 *   1 = COMPACT (single slim top/bottom bar)
 *   2 = FULL    (2-column Cardinal Telemetry card with GPU 3-fan icon, FPS/1%LOW/AVG,
 *                live Frametime waveform, DXGI VRAM bar, Session timer, per-core CPU equalizer,
 *                CPU ring/GHz/cores, Game/Free/Installed RAM, and Windows version)
 * Corners (cycle with Shift+F10):
 *   0 = Top-Left, 1 = Top-Right, 2 = Bottom-Left, 3 = Bottom-Right
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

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

#define OSD_MAX_W 520
#define OSD_MAX_H 364

#define FULL_W 276
#define FULL_H 356
#define COMP_W 500
#define COMP_H 26

static uint32_t g_osd_px[OSD_MAX_W * OSD_MAX_H];
static int g_cur_w = FULL_W;
static int g_cur_h = FULL_H;
static int g_osd_mode = 2;   /* 1=COMPACT, 2=FULL */
static int g_osd_corner = 0; /* 0=TL, 1=TR, 2=BL, 3=BR */
static int g_osd_dirty = 0;
static int g_osd_has_data = 0;

/* Static hardware identity strings (queried once) */
static int  g_hw_inited = 0;
static char g_gpu_short[32] = "D3D11 GPU";
static char g_cpu_short[32] = "X86-64 CPU";
static char g_win_ver[32]   = "WIN 10/11";
static int  g_cpu_threads   = 4;
static int  g_cpu_cores     = 4;
static double g_ram_installed_gb = 0.0;
static uint64_t g_start_ms  = 0;

/* Frametime ring buffer for waveform + 1% Low + Avg */
#define FT_HIST 120
static float g_ft_hist[FT_HIST];
static int   g_ft_idx = 0;
static int   g_ft_count = 0;

/* Per-core CPU usage (up to 32 logical processors) */
#define MAX_CORES 32
static int g_core_pct[MAX_CORES];
static int g_core_count = 0;
static double g_cpu_ghz = 0.0;
static int g_game_cpu_pct = 0;
static int g_sys_cpu_pct = 0;

/* VRAM telemetry via DXGI */
static uint64_t g_vram_used_mb = 0;
static uint64_t g_vram_total_mb = 0;
static int g_vram_pct = 0;

/* Color helper (RGBA little-endian: R in bits 0..7) */
static inline uint32_t rgba(int r, int g, int b, int a) {
    return ((uint32_t)(a & 255) << 24) | ((uint32_t)(b & 255) << 16) |
           ((uint32_t)(g & 255) << 8)  |  (uint32_t)(r & 255);
}

static inline void blend_px(int x, int y, uint32_t c) {
    if (x < 0 || x >= g_cur_w || y < 0 || y >= g_cur_h) return;
    int a = (c >> 24) & 255;
    if (a == 0) return;
    if (a == 255) { g_osd_px[y * g_cur_w + x] = c; return; }
    uint32_t dst = g_osd_px[y * g_cur_w + x];
    int dr = dst & 255, dg = (dst >> 8) & 255, db = (dst >> 16) & 255, da = (dst >> 24) & 255;
    int sr = c & 255,   sg = (c >> 8) & 255,   sb = (c >> 16) & 255;
    int inv = 255 - a;
    int or_ = (sr * a + dr * inv) / 255;
    int og  = (sg * a + dg * inv) / 255;
    int ob  = (sb * a + db * inv) / 255;
    int oa  = a + (da * inv) / 255;
    if (oa > 255) oa = 255;
    g_osd_px[y * g_cur_w + x] = rgba(or_, og, ob, oa);
}

static void fill_rect(int x, int y, int w, int h, uint32_t c) {
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            blend_px(i, j, c);
}

static void fill_rect_solid(int x, int y, int w, int h, uint32_t c) {
    for (int j = y; j < y + h; j++) {
        if (j < 0 || j >= g_cur_h) continue;
        for (int i = x; i < x + w; i++) {
            if (i < 0 || i >= g_cur_w) continue;
            g_osd_px[j * g_cur_w + i] = c;
        }
    }
}

static void stroke_rect(int x, int y, int w, int h, uint32_t c) {
    fill_rect(x, y, w, 1, c);
    fill_rect(x, y + h - 1, w, 1, c);
    fill_rect(x, y, 1, h, c);
    fill_rect(x + w - 1, y, 1, h, c);
}

static void draw_line(int x0, int y0, int x1, int y1, uint32_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        blend_px(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* Circular ring gauge (cx, cy, outer radius r, thickness t, pct 0..100) */
static void draw_ring_gauge(int cx, int cy, int r, int thick, int pct, uint32_t fg, uint32_t bg) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    float r_out = (float)r;
    float r_in = (float)(r - thick);
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            float d = sqrtf((float)(dx * dx + dy * dy));
            if (d <= r_out + 0.35f && d >= r_in - 0.35f) {
                /* Angle clockwise from top (12 o'clock) */
                float ang = atan2f((float)dx, (float)(-dy)); /* -PI..PI, 0 at top */
                if (ang < 0.0f) ang += 6.2831853f;
                float frac = ang / 6.2831853f;
                uint32_t col = (frac * 100.0f <= (float)pct) ? fg : bg;
                blend_px(cx + dx, cy + dy, col);
            }
        }
    }
}

/* Mini pixel-art 3-fan GPU icon (Alicization Cyan) */
static void draw_gpu_icon(int x, int y, int w, int h, uint32_t col, uint32_t dim) {
    stroke_rect(x + 2, y + 2, w - 4, h - 5, col);
    fill_rect(x, y + 3, 2, h - 4, col); /* PCI bracket */
    fill_rect(x + 10, y + h - 3, w - 24, 2, dim); /* PCIe gold finger strip */
    int fan_r = (h - 10) / 2;
    if (fan_r < 4) fan_r = 4;
    int cy = y + 2 + (h - 5) / 2;
    int spacing = (w - 10) / 3;
    for (int f = 0; f < 3; f++) {
        int cx = x + 6 + spacing / 2 + f * spacing;
        draw_ring_gauge(cx, cy, fan_r, 1, 100, col, col);
        fill_rect(cx - 1, cy - 1, 3, 3, col);
        /* Fan blades */
        draw_line(cx - fan_r + 2, cy - 1, cx + fan_r - 2, cy + 1, dim);
        draw_line(cx - 1, cy - fan_r + 2, cx + 1, cy + fan_r - 2, dim);
    }
}

/* Mini speedometer half-arc icon */
static void draw_speed_icon(int cx, int cy, int r, uint32_t col) {
    for (int dy = -r; dy <= 1; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            float d = sqrtf((float)(dx * dx + dy * dy));
            if (d <= (float)r + 0.3f && d >= (float)(r - 2)) {
                blend_px(cx + dx, cy + dy, col);
            }
        }
    }
    draw_line(cx, cy, cx + r - 2, cy - r + 2, col);
    fill_rect(cx - 1, cy - 1, 3, 2, col);
}

/* Mini diamond icon (SAO / FrameGen) */
static void draw_diamond(int cx, int cy, int r, uint32_t col) {
    for (int dy = -r; dy <= r; dy++) {
        int span = r - abs(dy);
        for (int dx = -span; dx <= span; dx++)
            blend_px(cx + dx, cy + dy, col);
    }
}

/* SAO Alicization corner brackets */
static void draw_sao_brackets(int x, int y, int w, int h, int len, uint32_t col) {
    /* Top-left */
    fill_rect(x, y, len, 2, col); fill_rect(x, y, 2, len, col);
    /* Top-right */
    fill_rect(x + w - len, y, len, 2, col); fill_rect(x + w - 2, y, 2, len, col);
    /* Bottom-left */
    fill_rect(x, y + h - 2, len, 2, col); fill_rect(x, y + h - len, 2, len, col);
    /* Bottom-right */
    fill_rect(x + w - len, y + h - 2, len, 2, col); fill_rect(x + w - 2, y + h - len, 2, len, col);
}

/* Crisp 5x7 pixel font */
static const uint8_t *glyph5x7(char ch) {
    static const uint8_t sp[7]   = {0,0,0,0,0,0,0};
    static const uint8_t dot[7]  = {0,0,0,0,0,0x0C,0x0C};
    static const uint8_t col[7]  = {0,0x0C,0x0C,0,0x0C,0x0C,0};
    static const uint8_t bar[7]  = {0x04,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t slh[7]  = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
    static const uint8_t pct[7]  = {0x19,0x19,0x02,0x04,0x08,0x13,0x13};
    static const uint8_t dsh[7]  = {0,0,0,0x1F,0,0,0};
    static const uint8_t pls[7]  = {0,0x04,0x04,0x1F,0x04,0x04,0};
    static const uint8_t lp[7]   = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
    static const uint8_t rp[7]   = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
    static const uint8_t lb[7]   = {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E};
    static const uint8_t rb[7]   = {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E};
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
        case '%': return pct; case '-': return dsh; case '+': return pls;
        case '(': return lp;  case ')': return rp;  case '[': return lb;  case ']': return rb;
        default:  return sp;
    }
}

static void draw_text_s(int x, int y, int s, uint32_t col, const char *str) {
    uint32_t sh = rgba(0, 0, 0, 210);
    for (int i = 0; str[i]; i++) {
        const uint8_t *g = glyph5x7(str[i]);
        for (int row = 0; row < 7; row++) {
            uint8_t bits = g[row];
            for (int colb = 0; colb < 5; colb++) {
                if (bits & (0x10 >> colb)) {
                    fill_rect(x + colb * s + 1, y + row * s + 1, s, s, sh);
                    fill_rect(x + colb * s,     y + row * s,     s, s, col);
                }
            }
        }
        x += 6 * s;
    }
}

static void draw_text_center(int cx, int y, int s, uint32_t col, const char *str) {
    int len = (int)strlen(str);
    int w = len > 0 ? (len * 6 * s - s) : 0;
    draw_text_s(cx - w / 2, y, s, col, str);
}

/* --- Hardware & OS Telemetry Helpers (Zero External DLLs) --- */
#ifdef _WIN32

static void shorten_cpu_name(const char *raw, char *out, size_t cap) {
    char tmp[128] = {0};
    /* Collapse multiple spaces and strip noise words */
    int j = 0;
    for (int i = 0; raw[i] && j < (int)sizeof(tmp) - 1; i++) {
        char c = raw[i];
        if (c == ' ' && (j == 0 || tmp[j - 1] == ' ')) continue;
        if (c == '@' || c == '\r' || c == '\n') break;
        tmp[j++] = c;
    }
    while (j > 0 && tmp[j - 1] == ' ') tmp[--j] = 0;

    /* Compact well-known prefixes so it fits crisply in the tile header */
    const char *p = tmp;
    if (strstr(p, "AMD Ryzen ")) {
        const char *r = strstr(p, "AMD Ryzen ") + 10;
        /* e.g. "5 5500U with Radeon Graphics" -> "R5 5500U" */
        char num[4] = {0};
        if (*r >= '3' && *r <= '9') { num[0] = *r; r++; while (*r == ' ') r++; }
        char model[24] = {0};
        int mi = 0;
        while (*r && *r != ' ' && mi < 20) model[mi++] = *r++;
        if (num[0]) snprintf(out, cap, "R%s %s", num, model);
        else snprintf(out, cap, "RYZEN %s", model);
        return;
    }
    if (strstr(p, "Intel(R) Core(TM) ")) {
        const char *r = strstr(p, "Intel(R) Core(TM) ") + 18;
        char model[24] = {0};
        int mi = 0;
        while (*r && *r != ' ' && mi < 20) model[mi++] = *r++;
        snprintf(out, cap, "%s", model);
        return;
    }
    if (strstr(p, "Intel(R) ")) p += 9;
    if (strstr(p, "AMD ")) p += 4;
    snprintf(out, cap, "%.14s", p);
}

static void shorten_gpu_name(const char *renderer, char *out, size_t cap) {
    if (!renderer || !*renderer) { snprintf(out, cap, "D3D11 GPU"); return; }
    const char *p = strstr(renderer, "ANGLE (");
    char raw[96] = {0};
    if (p) {
        p += 7;
        const char *comma = strchr(p, ',');
        if (comma) p = comma + 1;
        while (*p == ' ') p++;
        size_t i = 0;
        while (*p && *p != '(' && *p != ',' && i < sizeof(raw) - 1) raw[i++] = *p++;
        while (i > 0 && raw[i - 1] == ' ') raw[--i] = 0;
    } else {
        snprintf(raw, sizeof(raw), "%s", renderer);
    }
    /* Trim trailing "Direct3D11", "Graphics", "TM", "(R)" */
    char *d3d = strstr(raw, "Direct3D"); if (d3d) *d3d = 0;
    char *gfx = strstr(raw, " Graphics"); if (gfx) *gfx = 0;
    /* Shorten common brand prefixes for clean 1-line header */
    const char *s = raw;
    if (strstr(s, "NVIDIA GeForce ")) s = strstr(s, "NVIDIA GeForce ") + 15;
    else if (strstr(s, "AMD Radeon(TM) ")) s = strstr(s, "AMD Radeon(TM) ") + 15;
    else if (strstr(s, "AMD Radeon ")) s = strstr(s, "AMD Radeon ") + 11;
    else if (strstr(s, "Intel(R) ")) s = strstr(s, "Intel(R) ") + 9;
    size_t len = strlen(s);
    while (len > 0 && s[len - 1] == ' ') len--;
    if (len == 0) { snprintf(out, cap, "D3D11 GPU"); return; }
    snprintf(out, cap, "%.*s", (int)(len > 14 ? 14 : len), s);
}

/* Minimal DXGI COM vtable definitions for IDXGIAdapter3::QueryVideoMemoryInfo */
typedef struct {
    uint64_t Budget;
    uint64_t CurrentUsage;
    uint64_t AvailableForReservation;
    uint64_t CurrentReservation;
} MY_DXGI_VRAM_INFO;

typedef struct {
    WCHAR Description[128];
    UINT VendorId;
    UINT DeviceId;
    UINT SubSysId;
    UINT Revision;
    SIZE_T DedicatedVideoMemory;
    SIZE_T DedicatedSystemMemory;
    SIZE_T SharedSystemMemory;
    LUID AdapterLuid;
    UINT Flags;
} MY_DXGI_ADAPTER_DESC1;

static void *g_dxgi_adapter3 = NULL;
static uint64_t g_dxgi_ded_mb = 0;
static uint64_t g_dxgi_shared_mb = 0;

static void init_dxgi_vram(void) {
    HMODULE hDxgi = LoadLibraryA("dxgi.dll");
    if (!hDxgi) return;
    typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(const GUID *, void **);
    PFN_CreateDXGIFactory1 pCreate = (PFN_CreateDXGIFactory1)GetProcAddress(hDxgi, "CreateDXGIFactory1");
    if (!pCreate) return;

    static const GUID IID_IDXGIFactory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87}};
    static const GUID IID_IDXGIAdapter3 = {0x645967A4, 0x1392, 0x4310, {0xA7,0x98,0x80,0x53,0xCE,0x3E,0x93,0xFD}};

    void *factory = NULL;
    if (FAILED(pCreate(&IID_IDXGIFactory1, &factory)) || !factory) return;

    /* IDXGIFactory1::EnumAdapters1 is vtable slot 12 */
    typedef HRESULT (STDMETHODCALLTYPE *PFN_EnumAdapters1)(void *, UINT, void **);
    void **fv = *(void ***)factory;
    void *adapter1 = NULL;
    if (SUCCEEDED(((PFN_EnumAdapters1)fv[12])(factory, 0, &adapter1)) && adapter1) {
        void **av = *(void ***)adapter1;
        /* IDXGIAdapter1::GetDesc1 is vtable slot 10 */
        typedef HRESULT (STDMETHODCALLTYPE *PFN_GetDesc1)(void *, MY_DXGI_ADAPTER_DESC1 *);
        MY_DXGI_ADAPTER_DESC1 desc;
        memset(&desc, 0, sizeof(desc));
        if (SUCCEEDED(((PFN_GetDesc1)av[10])(adapter1, &desc))) {
            g_dxgi_ded_mb = (uint64_t)desc.DedicatedVideoMemory / (1024ULL * 1024ULL);
            g_dxgi_shared_mb = (uint64_t)desc.SharedSystemMemory / (1024ULL * 1024ULL);
        }
        /* IUnknown::QueryInterface is vtable slot 0 */
        typedef HRESULT (STDMETHODCALLTYPE *PFN_QI)(void *, const GUID *, void **);
        ((PFN_QI)av[0])(adapter1, &IID_IDXGIAdapter3, &g_dxgi_adapter3);
        /* Release adapter1 (slot 2) */
        typedef ULONG (STDMETHODCALLTYPE *PFN_Rel)(void *);
        ((PFN_Rel)av[2])(adapter1);
    }
    typedef ULONG (STDMETHODCALLTYPE *PFN_Rel)(void *);
    ((PFN_Rel)fv[2])(factory);
}

static void poll_dxgi_vram(void) {
    if (!g_dxgi_adapter3) return;
    /* IDXGIAdapter3::QueryVideoMemoryInfo is vtable slot 14 */
    typedef HRESULT (STDMETHODCALLTYPE *PFN_QueryVRAM)(void *, UINT, UINT, MY_DXGI_VRAM_INFO *);
    void **v = *(void ***)g_dxgi_adapter3;
    MY_DXGI_VRAM_INFO info;
    memset(&info, 0, sizeof(info));
    /* Group 0 = DXGI_MEMORY_SEGMENT_GROUP_LOCAL */
    if (SUCCEEDED(((PFN_QueryVRAM)v[14])(g_dxgi_adapter3, 0, 0, &info))) {
        g_vram_used_mb = info.CurrentUsage / (1024ULL * 1024ULL);
        uint64_t budget_mb = info.Budget / (1024ULL * 1024ULL);
        g_vram_total_mb = (g_dxgi_ded_mb > 0) ? g_dxgi_ded_mb : budget_mb;
        if (g_vram_total_mb < g_vram_used_mb && budget_mb > g_vram_total_mb)
            g_vram_total_mb = budget_mb;
        if (g_vram_total_mb > 0) {
            g_vram_pct = (int)((g_vram_used_mb * 100ULL) / g_vram_total_mb);
            if (g_vram_pct > 100) g_vram_pct = 100;
        }
    }
}

typedef struct {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG InterruptCount;
} MY_SYS_PROC_PERF;

typedef struct {
    ULONG Number;
    ULONG MaxMhz;
    ULONG CurrentMhz;
    ULONG MhzLimit;
    ULONG MaxIdleState;
    ULONG CurrentIdleState;
} MY_PROC_POWER_INFO;

static void init_hw_static_info(void) {
    if (g_hw_inited) return;
    g_hw_inited = 1;
    g_start_ms = GetTickCount64();

    /* 1. Logical threads + physical cores */
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_cpu_threads = (int)si.dwNumberOfProcessors;
    if (g_cpu_threads < 1) g_cpu_threads = 1;
    g_cpu_cores = g_cpu_threads;
    {
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
        if (len > 0) {
            uint8_t *buf = (uint8_t *)malloc(len);
            if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
                int cores = 0;
                DWORD off = 0;
                while (off < len) {
                    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX p = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf + off);
                    if (p->Relationship == RelationProcessorCore) cores++;
                    if (p->Size == 0) break;
                    off += p->Size;
                }
                if (cores > 0) g_cpu_cores = cores;
            }
            free(buf);
        }
    }

    /* 2. CPU Name & Windows DisplayVersion via advapi32 */
    HMODULE hAdv = LoadLibraryA("advapi32.dll");
    if (hAdv) {
        typedef LONG (WINAPI *PFN_RegOpenKeyExA)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
        typedef LONG (WINAPI *PFN_RegQueryValueExA)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
        typedef LONG (WINAPI *PFN_RegCloseKey)(HKEY);
        PFN_RegOpenKeyExA pOpen = (PFN_RegOpenKeyExA)GetProcAddress(hAdv, "RegOpenKeyExA");
        PFN_RegQueryValueExA pQry = (PFN_RegQueryValueExA)GetProcAddress(hAdv, "RegQueryValueExA");
        PFN_RegCloseKey pClose = (PFN_RegCloseKey)GetProcAddress(hAdv, "RegCloseKey");
        if (pOpen && pQry && pClose) {
            HKEY hk = NULL;
            if (pOpen(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &hk) == 0) {
                char cname[128] = {0};
                DWORD sz = sizeof(cname) - 1;
                if (pQry(hk, "ProcessorNameString", NULL, NULL, (LPBYTE)cname, &sz) == 0 && cname[0]) {
                    shorten_cpu_name(cname, g_cpu_short, sizeof(g_cpu_short));
                }
                pClose(hk);
            }
            if (pOpen(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &hk) == 0) {
                char disp[32] = {0}, bld[32] = {0};
                DWORD sz1 = sizeof(disp) - 1, sz2 = sizeof(bld) - 1;
                pQry(hk, "DisplayVersion", NULL, NULL, (LPBYTE)disp, &sz1);
                pQry(hk, "CurrentBuildNumber", NULL, NULL, (LPBYTE)bld, &sz2);
                int build = atoi(bld);
                const char *wname = (build >= 22000) ? "WIN 11" : "WIN 10";
                if (disp[0]) snprintf(g_win_ver, sizeof(g_win_ver), "%s %s", wname, disp);
                else if (build > 0) snprintf(g_win_ver, sizeof(g_win_ver), "%s %d", wname, build);
                else snprintf(g_win_ver, sizeof(g_win_ver), "%s", wname);
                pClose(hk);
            }
        }
    }

    /* 3. Physical Installed RAM */
    {
        typedef BOOL (WINAPI *PFN_GetPhysMem)(PULONGLONG);
        PFN_GetPhysMem pPhys = (PFN_GetPhysMem)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetPhysicallyInstalledSystemMemory");
        ULONGLONG kb = 0;
        if (pPhys && pPhys(&kb) && kb > 0) {
            g_ram_installed_gb = (double)kb / (1024.0 * 1024.0);
        } else {
            MEMORYSTATUSEX ms; ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms))
                g_ram_installed_gb = (double)ms.ullTotalPhys / (1024.0 * 1024.0 * 1024.0);
        }
    }

    /* 4. DXGI VRAM */
    init_dxgi_vram();
    poll_dxgi_vram();

    fprintf(stderr, "[osd] Cardinal Telemetry init: CPU=%s (%dC/%dT) | RAM=%.0fGB | OS=%s | VRAM=%lluMB\n",
            g_cpu_short, g_cpu_cores, g_cpu_threads, g_ram_installed_gb, g_win_ver, (unsigned long long)g_vram_total_mb);
}

static void poll_cpu_metrics(void) {
    /* Total CPU % + Game process CPU % */
    static uint64_t prev_idle = 0, prev_kern = 0, prev_user = 0;
    static uint64_t prev_proc = 0;
    FILETIME fi, fk, fu;
    if (GetSystemTimes(&fi, &fk, &fu)) {
        uint64_t idle = ((uint64_t)fi.dwHighDateTime << 32) | fi.dwLowDateTime;
        uint64_t kern = ((uint64_t)fk.dwHighDateTime << 32) | fk.dwLowDateTime;
        uint64_t user = ((uint64_t)fu.dwHighDateTime << 32) | fu.dwLowDateTime;
        uint64_t d_sys = (kern - prev_kern) + (user - prev_user);
        if (prev_kern && d_sys > 0) {
            uint64_t d_idle = idle - prev_idle;
            int pct = (int)((d_sys > d_idle ? (d_sys - d_idle) : 0) * 100ULL / d_sys);
            g_sys_cpu_pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
        }
        FILETIME pc, pe, pk, pu;
        if (GetProcessTimes(GetCurrentProcess(), &pc, &pe, &pk, &pu)) {
            uint64_t p_tot = (((uint64_t)pk.dwHighDateTime << 32) | pk.dwLowDateTime) +
                             (((uint64_t)pu.dwHighDateTime << 32) | pu.dwLowDateTime);
            if (prev_proc && d_sys > 0) {
                uint64_t dp = p_tot - prev_proc;
                int gpct = (int)(dp * 100ULL / d_sys);
                g_game_cpu_pct = gpct < 0 ? 0 : (gpct > 100 ? 100 : gpct);
            }
            prev_proc = p_tot;
        }
        prev_idle = idle; prev_kern = kern; prev_user = user;
    }

    /* Per-core CPU % via ntdll!NtQuerySystemInformation(SystemProcessorPerformanceInformation=8) */
    static MY_SYS_PROC_PERF prev_cores[MAX_CORES];
    static int has_prev_cores = 0;
    typedef LONG (WINAPI *PFN_NtQSI)(ULONG, PVOID, ULONG, PULONG);
    static PFN_NtQSI pNtQSI = NULL;
    if (!pNtQSI) {
        HMODULE hNt = GetModuleHandleA("ntdll.dll");
        if (hNt) pNtQSI = (PFN_NtQSI)GetProcAddress(hNt, "NtQuerySystemInformation");
    }
    if (pNtQSI) {
        int n = g_cpu_threads > MAX_CORES ? MAX_CORES : g_cpu_threads;
        MY_SYS_PROC_PERF cur[MAX_CORES];
        ULONG ret_len = 0;
        if (pNtQSI(8, cur, (ULONG)(n * sizeof(MY_SYS_PROC_PERF)), &ret_len) == 0) {
            int cnt = (int)(ret_len / sizeof(MY_SYS_PROC_PERF));
            if (cnt > MAX_CORES) cnt = MAX_CORES;
            g_core_count = cnt;
            if (has_prev_cores) {
                for (int i = 0; i < cnt; i++) {
                    int64_t di = cur[i].IdleTime.QuadPart - prev_cores[i].IdleTime.QuadPart;
                    int64_t dt = (cur[i].KernelTime.QuadPart - prev_cores[i].KernelTime.QuadPart) +
                                 (cur[i].UserTime.QuadPart - prev_cores[i].UserTime.QuadPart);
                    if (dt > 0) {
                        int p = (int)(((dt - di) * 100LL) / dt);
                        g_core_pct[i] = p < 0 ? 0 : (p > 100 ? 100 : p);
                    }
                }
            }
            memcpy(prev_cores, cur, (size_t)cnt * sizeof(MY_SYS_PROC_PERF));
            has_prev_cores = 1;
        }
    }

    /* Live CPU Clock (GHz) via powrprof!CallNtPowerInformation(ProcessorInformation=11) */
    typedef LONG (WINAPI *PFN_CallPower)(int, PVOID, ULONG, PVOID, ULONG);
    static PFN_CallPower pPow = NULL;
    static int pow_tried = 0;
    if (!pow_tried) {
        pow_tried = 1;
        HMODULE hPow = LoadLibraryA("powrprof.dll");
        if (hPow) pPow = (PFN_CallPower)GetProcAddress(hPow, "CallNtPowerInformation");
    }
    if (pPow) {
        int n = g_cpu_threads > MAX_CORES ? MAX_CORES : g_cpu_threads;
        MY_PROC_POWER_INFO pinfo[MAX_CORES];
        memset(pinfo, 0, sizeof(pinfo));
        if (pPow(11, NULL, 0, pinfo, (ULONG)(n * sizeof(MY_PROC_POWER_INFO))) == 0) {
            ULONG max_mhz = 0;
            for (int i = 0; i < n; i++) {
                if (pinfo[i].CurrentMhz > max_mhz) max_mhz = pinfo[i].CurrentMhz;
            }
            if (max_mhz > 0) g_cpu_ghz = (double)max_mhz / 1000.0;
        }
    }
}
#endif

/* Public controls */
void saoub_osd_set_mode(int mode) {
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    g_osd_mode = mode;
    g_osd_dirty = 1;
}

void saoub_osd_cycle_corner(void) {
    g_osd_corner = (g_osd_corner + 1) & 3;
}

void saoub_osd_record_frame(double dt_ms) {
    if (dt_ms < 0.5) dt_ms = 0.5;
    if (dt_ms > 100.0) dt_ms = 100.0;
    g_ft_hist[g_ft_idx] = (float)dt_ms;
    g_ft_idx = (g_ft_idx + 1) % FT_HIST;
    if (g_ft_count < FT_HIST) g_ft_count++;
}

static int cmp_float_desc(const void *a, const void *b) {
    float fa = *(const float *)a, fb = *(const float *)b;
    return (fa < fb) ? 1 : ((fa > fb) ? -1 : 0);
}

/* Rebuild OSD bitmap */
void saoub_osd_update(double fps, double ms, int rw, int rh, const char *upscaler, int fg_mult) {
#ifdef _WIN32
    init_hw_static_info();
    poll_cpu_metrics();
    poll_dxgi_vram();
#endif
    if (g_osd_mode <= 0) return;

    double disp_fps = fps * (fg_mult >= 2 ? fg_mult : 1);
    double disp_ms  = (fg_mult >= 2) ? (ms / (double)fg_mult) : ms;

    /* Compute 1% Low FPS & Average FPS from frametime ring buffer */
    double avg_fps = disp_fps;
    double low1_fps = disp_fps;
    if (g_ft_count >= 10) {
        float sorted[FT_HIST];
        float sum_ms = 0.0f;
        for (int i = 0; i < g_ft_count; i++) {
            sorted[i] = g_ft_hist[i];
            sum_ms += sorted[i];
        }
        qsort(sorted, (size_t)g_ft_count, sizeof(float), cmp_float_desc);
        int top_n = g_ft_count / 50; /* worst ~2% frames */
        if (top_n < 1) top_n = 1;
        float worst_sum = 0.0f;
        for (int i = 0; i < top_n; i++) worst_sum += sorted[i];
        double worst_ms = (double)(worst_sum / (float)top_n);
        double avg_ms = (double)(sum_ms / (float)g_ft_count);
        if (avg_ms > 0.1) avg_fps = (1000.0 / avg_ms) * (fg_mult >= 2 ? fg_mult : 1);
        if (worst_ms > 0.1) low1_fps = (1000.0 / worst_ms) * (fg_mult >= 2 ? fg_mult : 1);
    }

    /* RAM stats */
    double proc_mb = 0.0, free_gb = 0.0, used_gb = 0.0;
    int ram_pct = 0;
#ifdef _WIN32
    {
        PROCESS_MEMORY_COUNTERS pmc;
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
            proc_mb = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
        MEMORYSTATUSEX mem; mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem)) {
            ram_pct = (int)mem.dwMemoryLoad;
            double tot_u = (double)mem.ullTotalPhys / (1024.0 * 1024.0 * 1024.0);
            free_gb = (double)mem.ullAvailPhys / (1024.0 * 1024.0 * 1024.0);
            used_gb = tot_u - free_gb;
            if (g_ram_installed_gb < tot_u) g_ram_installed_gb = tot_u;
        }
    }
#endif

    /* SAO Alicization Palette */
    uint32_t bg_outer  = rgba(6, 11, 20, 224);
    uint32_t bg_tile   = rgba(10, 18, 32, 210);
    uint32_t cyan      = rgba(44, 229, 212, 255);
    uint32_t cyan_dim  = rgba(44, 229, 212, 95);
    uint32_t cyan_trk  = rgba(44, 229, 212, 42);
    uint32_t violet    = rgba(155, 110, 255, 255);
    uint32_t emerald   = rgba(68, 245, 168, 255);
    uint32_t gold      = rgba(248, 198, 72, 255);
    uint32_t crimson   = rgba(255, 88, 108, 255);
    uint32_t white     = rgba(242, 248, 255, 255);
    uint32_t muted     = rgba(145, 170, 200, 255);
    uint32_t border_c  = rgba(44, 229, 212, 130);

    uint32_t fps_col = (disp_fps >= 58.0) ? emerald : ((disp_fps >= 30.0) ? gold : crimson);
    uint32_t cpu_col = (g_sys_cpu_pct < 65) ? cyan : ((g_sys_cpu_pct < 85) ? gold : crimson);
    uint32_t ram_col = (ram_pct < 70) ? cyan : ((ram_pct < 88) ? gold : crimson);
    uint32_t vrm_col = (g_vram_pct < 75) ? cyan : ((g_vram_pct < 90) ? gold : crimson);

    /* ==================== MODE 1: COMPACT SLIM BAR ==================== */
    if (g_osd_mode == 1) {
        g_cur_w = COMP_W;
        g_cur_h = COMP_H;
        fill_rect_solid(0, 0, g_cur_w, g_cur_h, bg_outer);
        stroke_rect(0, 0, g_cur_w, g_cur_h, border_c);
        draw_sao_brackets(0, 0, g_cur_w, g_cur_h, 7, cyan);
        draw_diamond(11, 13, 4, cyan);

        char b1[40], b2[40], b3[96];
        snprintf(b1, sizeof(b1), "%.0f FPS", disp_fps);
        snprintf(b2, sizeof(b2), "1%%L:%.0f  %.1fMS", low1_fps, disp_ms);
        snprintf(b3, sizeof(b3), "FG:%s  CPU:%d%%  RAM:%.1fG  VRAM:%d%%  [F10]",
                 fg_mult == 3 ? "3X" : (fg_mult == 2 ? "2X" : "OFF"),
                 g_sys_cpu_pct, proc_mb / 1024.0, g_vram_pct);
        draw_text_s(21, 9, 1, fps_col, b1);
        draw_text_s(70, 9, 1, cyan, b2);
        draw_text_s(176, 9, 1, white, b3);

        g_osd_dirty = 1;
        g_osd_has_data = 1;
        return;
    }

    /* ==================== MODE 2: FULL CARDINAL TELEMETRY CARD ==================== */
    g_cur_w = FULL_W;
    g_cur_h = FULL_H;
    fill_rect_solid(0, 0, g_cur_w, g_cur_h, bg_outer);

    /* Subtle Alicization scanlines */
    for (int y = 2; y < g_cur_h - 2; y += 3)
        fill_rect(1, y, g_cur_w - 2, 1, rgba(44, 229, 212, 9));

    stroke_rect(0, 0, g_cur_w, g_cur_h, rgba(44, 229, 212, 95));
    draw_sao_brackets(0, 0, g_cur_w, g_cur_h, 11, cyan);

    const int LX = 6, LW = 142;
    const int RX = 152, RW = 118;

    /* --- ROW 1: GPU HEADER + 3-FAN GPU ICON (y=6..34) --- */
    fill_rect(LX, 6, LW, 28, bg_tile);
    fill_rect(RX, 6, RW, 28, bg_tile);
    fill_rect(LX, 33, LW, 2, cyan); /* glowing underline */
    draw_text_center(LX + LW / 2, 12, 2, white, g_gpu_short);
    draw_gpu_icon(RX + 14, 9, RW - 28, 22, cyan, cyan_dim);

    /* --- ROW 2: GIANT FPS/LOW/AVG (left) + GPU/UPSCALER/FG SPECS (right) (y=38..118) --- */
    fill_rect(LX, 38, LW, 80, bg_tile);
    fill_rect(RX, 38, RW, 80, bg_tile);

    /* Giant FPS */
    char s_fps[16];
    snprintf(s_fps, sizeof(s_fps), "%.0f", disp_fps);
    draw_text_s(LX + 18, 44, 3, fps_col, s_fps);
    int fps_end_x = LX + 18 + (int)strlen(s_fps) * 18 + 6;
    draw_text_s(fps_end_x, 45, 1, cyan, "FPS");
    if (fg_mult >= 2) {
        char fg_tag[12];
        snprintf(fg_tag, sizeof(fg_tag), "FG %dX", fg_mult);
        draw_text_s(fps_end_x, 57, 1, violet, fg_tag);
    } else {
        draw_text_s(fps_end_x, 57, 1, muted, "NATIVE");
    }

    /* LOW | AVG */
    char s_low[16], s_avg[16];
    snprintf(s_low, sizeof(s_low), "%.0f", low1_fps);
    snprintf(s_avg, sizeof(s_avg), "%.0f", avg_fps);
    draw_text_center(LX + 38, 76, 2, white, s_low);
    draw_text_center(LX + 38, 97, 1, cyan, "1% LOW");
    fill_rect(LX + LW / 2, 76, 2, 32, cyan);
    draw_text_center(LX + 106, 76, 2, white, s_avg);
    draw_text_center(LX + 106, 97, 1, cyan, "AVG");

    /* Right column: Ring Gauge VRAM% + Upscaler + FrameGen + Output Res */
    draw_ring_gauge(RX + 16, 51, 8, 3, g_vram_pct, vrm_col, cyan_trk);
    char s_vrm1[20];
    snprintf(s_vrm1, sizeof(s_vrm1), "VRAM %d%%", g_vram_pct);
    draw_text_s(RX + 30, 48, 1, white, s_vrm1);

    draw_diamond(RX + 16, 70, 4, violet);
    char s_up[24];
    snprintf(s_up, sizeof(s_up), "UP: %.8s", (upscaler && *upscaler) ? upscaler : "OFF");
    draw_text_s(RX + 30, 67, 1, emerald, s_up);

    draw_diamond(RX + 16, 87, 4, (fg_mult >= 2) ? gold : muted);
    char s_fg[24];
    snprintf(s_fg, sizeof(s_fg), "FG: %s", fg_mult == 3 ? "3X FLOW" : (fg_mult == 2 ? "2X FLOW" : "OFF"));
    draw_text_s(RX + 30, 84, 1, (fg_mult >= 2) ? gold : muted, s_fg);

    draw_speed_icon(RX + 16, 107, 6, cyan);
    char s_res[24];
    snprintf(s_res, sizeof(s_res), "%dX%d", rw, rh);
    draw_text_s(RX + 30, 101, 1, white, s_res);

    /* --- ROW 3: FRAMETIME WAVEFORM + VRAM BAR (y=122..172) --- */
    fill_rect(LX, 122, LW, 50, bg_tile);
    fill_rect(RX, 122, RW, 50, bg_tile);

    /* Live Frametime Waveform */
    int wy_mid = 140;
    fill_rect(LX + 6, wy_mid, LW - 12, 1, rgba(44, 229, 212, 35)); /* 16.7ms reference line */
    if (g_ft_count >= 2) {
        int samples = g_ft_count < 64 ? g_ft_count : 64;
        int prev_x = -1, prev_y = -1;
        for (int i = 0; i < samples; i++) {
            int idx = (g_ft_idx - samples + i + FT_HIST) % FT_HIST;
            float ft = g_ft_hist[idx];
            if (fg_mult >= 2) ft /= (float)fg_mult;
            /* Map 0..33.3ms to y=151..127 */
            float norm = ft / 33.3f;
            if (norm > 1.0f) norm = 1.0f;
            int px = LX + 6 + (i * (LW - 12)) / (samples - 1);
            int py = 151 - (int)(norm * 24.0f);
            uint32_t lcol = (ft <= 17.5f) ? emerald : ((ft <= 30.0f) ? gold : crimson);
            if (prev_x >= 0) draw_line(prev_x, prev_y, px, py, lcol);
            prev_x = px; prev_y = py;
        }
    }
    /* Centered Frametime pill */
    int pill_w = 46, pill_h = 15;
    int pill_x = LX + (LW - pill_w) / 2, pill_y = 132;
    fill_rect(pill_x, pill_y, pill_w, pill_h, rgba(6, 12, 24, 240));
    stroke_rect(pill_x, pill_y, pill_w, pill_h, cyan);
    char s_ms[16];
    snprintf(s_ms, sizeof(s_ms), "%.1f", disp_ms);
    draw_text_center(LX + LW / 2, pill_y + 4, 1, white, s_ms);
    draw_text_center(LX + LW / 2, 158, 1, cyan, "FRAMETIME MS");

    /* VRAM MB + Progress Bar + % */
    char s_vmb[24], s_vpct[24];
    if (g_vram_total_mb > 0)
        snprintf(s_vmb, sizeof(s_vmb), "%llu/%lluMB", (unsigned long long)g_vram_used_mb, (unsigned long long)g_vram_total_mb);
    else
        snprintf(s_vmb, sizeof(s_vmb), "%llu MB", (unsigned long long)g_vram_used_mb);
    draw_text_center(RX + RW / 2, 129, 1, white, s_vmb);
    int vb_x = RX + 10, vb_y = 143, vb_w = RW - 20, vb_h = 7;
    fill_rect(vb_x, vb_y, vb_w, vb_h, cyan_trk);
    fill_rect(vb_x, vb_y, (vb_w * g_vram_pct) / 100, vb_h, vrm_col);
    snprintf(s_vpct, sizeof(s_vpct), "VRAM %d%%", g_vram_pct);
    draw_text_center(RX + RW / 2, 158, 1, vrm_col, s_vpct);

    /* --- ROW 4: CARDINAL SESSION BENCHMARK BAR (y=176..198) --- */
    fill_rect(LX, 176, FULL_W - 12, 22, bg_tile);
    stroke_rect(LX, 176, FULL_W - 12, 22, rgba(44, 229, 212, 60));
    draw_text_s(LX + 12, 184, 1, cyan, "CARDINAL HUD");
    fill_rect(LX + 136, 180, 2, 14, cyan);
    uint64_t up_s = 0;
#ifdef _WIN32
    up_s = (GetTickCount64() - g_start_ms) / 1000ULL;
#endif
    char s_tm[24];
    snprintf(s_tm, sizeof(s_tm), "%llu:%02llu:%02llu",
             (unsigned long long)(up_s / 3600ULL),
             (unsigned long long)((up_s / 60ULL) % 60ULL),
             (unsigned long long)(up_s % 60ULL));
    draw_text_center(RX + RW / 2, 184, 1, white, s_tm);

    /* --- ROW 5: CPU NAME + PER-CORE EQUALIZER (left) + CPU RING/GAME/CORES/GHZ (right) (y=202..282) --- */
    fill_rect(LX, 202, LW, 80, bg_tile);
    fill_rect(RX, 202, RW, 80, bg_tile);
    fill_rect(LX, 228, LW, 2, cyan);
    draw_text_center(LX + LW / 2, 208, 2, white, g_cpu_short);

    /* Per-core Equalizer Bars */
    int bars = g_core_count > 0 ? g_core_count : g_cpu_threads;
    if (bars > 16) bars = 16;
    if (bars < 4) bars = 4;
    int eq_x = LX + 8, eq_y = 235, eq_w = LW - 16, eq_h = 40;
    int gap = 2;
    int bw = (eq_w - gap * (bars - 1)) / bars;
    if (bw < 3) bw = 3;
    for (int i = 0; i < bars; i++) {
        int bx = eq_x + i * (bw + gap);
        int pct = (i < g_core_count) ? g_core_pct[i] : g_sys_cpu_pct;
        int fh = (eq_h * pct) / 100;
        if (fh < 2 && pct > 0) fh = 2;
        fill_rect(bx, eq_y, bw, eq_h, cyan_trk);
        uint32_t bcol = (pct < 65) ? emerald : ((pct < 85) ? gold : crimson);
        fill_rect(bx, eq_y + eq_h - fh, bw, fh, bcol);
    }

    /* Right column: CPU Ring% + Game CPU% + Cores/Threads + GHz */
    draw_ring_gauge(RX + 16, 215, 8, 3, g_sys_cpu_pct, cpu_col, cyan_trk);
    char s_cpu1[20], s_cpu2[24], s_cpu3[24], s_cpu4[24];
    snprintf(s_cpu1, sizeof(s_cpu1), "CPU %d%%", g_sys_cpu_pct);
    draw_text_s(RX + 30, 212, 1, white, s_cpu1);

    draw_diamond(RX + 16, 234, 4, cyan);
    snprintf(s_cpu2, sizeof(s_cpu2), "GAME %d%%", g_game_cpu_pct);
    draw_text_s(RX + 30, 231, 1, emerald, s_cpu2);

    draw_diamond(RX + 16, 251, 4, violet);
    snprintf(s_cpu3, sizeof(s_cpu3), "%dC / %dT", g_cpu_cores, g_cpu_threads);
    draw_text_s(RX + 30, 248, 1, white, s_cpu3);

    draw_speed_icon(RX + 16, 271, 6, cyan);
    if (g_cpu_ghz > 0.1) snprintf(s_cpu4, sizeof(s_cpu4), "%.2f GHZ", g_cpu_ghz);
    else snprintf(s_cpu4, sizeof(s_cpu4), "X86-64");
    draw_text_s(RX + 30, 265, 1, cyan, s_cpu4);

    /* --- ROW 6: RAM PROGRESS BAR (left) + GAME/FREE RAM & WINDOWS VER (right) (y=286..334) --- */
    fill_rect(LX, 286, LW, 48, bg_tile);
    fill_rect(RX, 286, RW, 48, bg_tile);

    char s_ram1[28], s_ram2[24];
    snprintf(s_ram1, sizeof(s_ram1), "%.1f / %.0f GB", used_gb, g_ram_installed_gb);
    draw_text_center(LX + LW / 2, 293, 1, white, s_ram1);
    int rb_x = LX + 10, rb_y = 306, rb_w = LW - 20, rb_h = 7;
    fill_rect(rb_x, rb_y, rb_w, rb_h, cyan_trk);
    fill_rect(rb_x, rb_y, (rb_w * ram_pct) / 100, rb_h, ram_col);
    snprintf(s_ram2, sizeof(s_ram2), "RAM %d%%", ram_pct);
    draw_text_center(LX + LW / 2, 320, 1, ram_col, s_ram2);

    char s_gram[24], s_fram[24];
    snprintf(s_gram, sizeof(s_gram), "GAME: %.0fMB", proc_mb);
    snprintf(s_fram, sizeof(s_fram), "FREE: %.1fGB", free_gb);
    draw_text_s(RX + 8, 292, 1, emerald, s_gram);
    draw_text_s(RX + 8, 306, 1, cyan, s_fram);
    draw_text_s(RX + 8, 320, 1, gold, g_win_ver);

    /* --- ROW 7: FOOTER HOTKEY STRIP (y=338..350) --- */
    draw_text_center(FULL_W / 2, 341, 1, muted, "F10:MODE  SHIFT+F10:POS  F11:FULL");

    g_osd_dirty = 1;
    g_osd_has_data = 1;
}

/* --- GLES 2.0 Renderer --- */
static void *osd_gl_sym(const char *name) {
#ifdef _WIN32
    static HMODULE hGl = NULL;
    if (!hGl) hGl = GetModuleHandleA("libGLESv2.dll");
    if (!hGl) hGl = LoadLibraryA("libGLESv2.dll");
    return hGl ? (void *)GetProcAddress(hGl, name) : NULL;
#else
    (void)name; return NULL;
#endif
}

static struct {
    int ready;
    GLuint prog, vbo, tex;
    GLint a_pos, a_uv, u_tex;
    void (__stdcall *GenTextures)(GLsizei, GLuint *);
    void (__stdcall *BindTexture)(GLenum, GLuint);
    void (__stdcall *TexParameteri)(GLenum, GLenum, GLint);
    void (__stdcall *TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (__stdcall *ActiveTexture)(GLenum);
    GLuint (__stdcall *CreateShader)(GLenum);
    void (__stdcall *ShaderSource)(GLuint, GLsizei, const GLchar **, const GLint *);
    void (__stdcall *CompileShader)(GLuint);
    GLuint (__stdcall *CreateProgram)(void);
    void (__stdcall *AttachShader)(GLuint, GLuint);
    void (__stdcall *LinkProgram)(GLuint);
    void (__stdcall *UseProgram)(GLuint);
    GLint (__stdcall *GetAttribLocation)(GLuint, const GLchar *);
    GLint (__stdcall *GetUniformLocation)(GLuint, const GLchar *);
    void (__stdcall *GenBuffers)(GLsizei, GLuint *);
    void (__stdcall *BindBuffer)(GLenum, GLuint);
    void (__stdcall *BufferData)(GLenum, ptrdiff_t, const void *, GLenum);
    void (__stdcall *EnableVertexAttribArray)(GLuint);
    void (__stdcall *DisableVertexAttribArray)(GLuint);
    void (__stdcall *VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    void (__stdcall *Uniform1i)(GLint, GLint);
    void (__stdcall *DrawArrays)(GLenum, GLint, GLsizei);
    void (__stdcall *Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (__stdcall *Enable)(GLenum);
    void (__stdcall *Disable)(GLenum);
    void (__stdcall *BlendFunc)(GLenum, GLenum);
    void (__stdcall *BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
    void (__stdcall *GetIntegerv)(GLenum, GLint *);
    GLboolean (__stdcall *IsEnabled)(GLenum);
    void (__stdcall *PixelStorei)(GLenum, GLint);
    void (__stdcall *BindFramebuffer)(GLenum, GLuint);
    const GLubyte *(__stdcall *GetString)(GLenum);
} g_gl;

static const char *OSD_VS =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";

static const char *OSD_FS =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";

static int osd_init_gl(void) {
    if (g_gl.ready) return g_gl.ready > 0;
#define LOAD(f) g_gl.f = osd_gl_sym("gl" #f)
    LOAD(GenTextures); LOAD(BindTexture); LOAD(TexParameteri); LOAD(TexImage2D);
    LOAD(ActiveTexture); LOAD(CreateShader); LOAD(ShaderSource); LOAD(CompileShader);
    LOAD(CreateProgram); LOAD(AttachShader); LOAD(LinkProgram); LOAD(UseProgram);
    LOAD(GetAttribLocation); LOAD(GetUniformLocation); LOAD(GenBuffers); LOAD(BindBuffer);
    LOAD(BufferData); LOAD(EnableVertexAttribArray); LOAD(DisableVertexAttribArray);
    LOAD(VertexAttribPointer); LOAD(Uniform1i); LOAD(DrawArrays); LOAD(Viewport);
    LOAD(Enable); LOAD(Disable); LOAD(BlendFunc); LOAD(BlendFuncSeparate); LOAD(GetIntegerv); LOAD(IsEnabled);
    LOAD(PixelStorei); LOAD(BindFramebuffer); LOAD(GetString);
#undef LOAD
    if (!g_gl.CreateProgram || !g_gl.TexImage2D || !g_gl.DrawArrays) {
        g_gl.ready = -1;
        return 0;
    }

    if (g_gl.GetString) {
        const char *ren = (const char *)g_gl.GetString(GL_RENDERER);
        shorten_gpu_name(ren, g_gpu_short, sizeof(g_gpu_short));
    }

    GLuint vs = g_gl.CreateShader(GL_VERTEX_SHADER);
    g_gl.ShaderSource(vs, 1, &OSD_VS, NULL);
    g_gl.CompileShader(vs);
    GLuint fs = g_gl.CreateShader(GL_FRAGMENT_SHADER);
    g_gl.ShaderSource(fs, 1, &OSD_FS, NULL);
    g_gl.CompileShader(fs);
    g_gl.prog = g_gl.CreateProgram();
    g_gl.AttachShader(g_gl.prog, vs);
    g_gl.AttachShader(g_gl.prog, fs);
    g_gl.LinkProgram(g_gl.prog);
    g_gl.a_pos = g_gl.GetAttribLocation(g_gl.prog, "a_pos");
    g_gl.a_uv  = g_gl.GetAttribLocation(g_gl.prog, "a_uv");
    g_gl.u_tex = g_gl.GetUniformLocation(g_gl.prog, "u_tex");

    static const float quad[16] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    GLint prev_vbo = 0;
    g_gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    g_gl.GenBuffers(1, &g_gl.vbo);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, g_gl.vbo);
    g_gl.BufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);

    GLint prev_tex = 0;
    g_gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    g_gl.GenTextures(1, &g_gl.tex);
    g_gl.BindTexture(GL_TEXTURE_2D, g_gl.tex);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g_gl.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);

    g_gl.ready = 1;
    return 1;
}

void saoub_osd_render(int win_w, int win_h) {
    if (g_osd_mode <= 0 || !g_osd_has_data || win_w < 200 || win_h < 120) return;
    if (!osd_init_gl()) return;

    GLint prev_prog = 0, prev_act = 0, prev_tex = 0, prev_vbo = 0, prev_vp[4] = {0}, prev_unpack = 4, prev_fbo = 0;
    GLint prev_srgb = 1, prev_drgb = 0x0303, prev_sa = 1, prev_da = 0x0303;
    GLboolean prev_blend = g_gl.IsEnabled(GL_BLEND);
    GLboolean prev_depth = g_gl.IsEnabled(GL_DEPTH_TEST);
    GLboolean prev_sciss = g_gl.IsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_cull  = g_gl.IsEnabled(GL_CULL_FACE);
    g_gl.GetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    g_gl.GetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    g_gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    g_gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    g_gl.GetIntegerv(GL_VIEWPORT, prev_vp);
    g_gl.GetIntegerv(GL_UNPACK_ALIGNMENT, &prev_unpack);
    g_gl.GetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    g_gl.GetIntegerv(0x80C9, &prev_srgb);
    g_gl.GetIntegerv(0x80C8, &prev_drgb);
    g_gl.GetIntegerv(0x80CB, &prev_sa);
    g_gl.GetIntegerv(0x80CA, &prev_da);

    if (g_gl.BlendFuncSeparate)
        g_gl.BlendFuncSeparate((GLenum)prev_srgb, (GLenum)prev_drgb, (GLenum)prev_sa, (GLenum)prev_da);
    if (g_gl.BindFramebuffer && prev_fbo != 0)
        g_gl.BindFramebuffer(GL_FRAMEBUFFER, 0);

    g_gl.ActiveTexture(GL_TEXTURE0);
    g_gl.BindTexture(GL_TEXTURE_2D, g_gl.tex);
    if (g_osd_dirty) {
        g_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        g_gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_cur_w, g_cur_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_osd_px);
        g_osd_dirty = 0;
    }

    int scale = (win_h >= 1440) ? 2 : 1;
    int draw_w = g_cur_w * scale;
    int draw_h = g_cur_h * scale;
    int pad = 12 * scale;
    int vx = pad, vy = win_h - draw_h - pad; /* default 0: Top-Left */
    if (g_osd_corner == 1)      { vx = win_w - draw_w - pad; vy = win_h - draw_h - pad; } /* Top-Right */
    else if (g_osd_corner == 2) { vx = pad;                  vy = pad; }                  /* Bottom-Left */
    else if (g_osd_corner == 3) { vx = win_w - draw_w - pad; vy = pad; }                  /* Bottom-Right */

    g_gl.Viewport(vx, vy, draw_w, draw_h);
    g_gl.Disable(GL_DEPTH_TEST);
    g_gl.Disable(GL_SCISSOR_TEST);
    g_gl.Disable(GL_CULL_FACE);
    g_gl.Enable(GL_BLEND);
    g_gl.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    g_gl.UseProgram(g_gl.prog);
    g_gl.Uniform1i(g_gl.u_tex, 0);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, g_gl.vbo);
    g_gl.EnableVertexAttribArray((GLuint)g_gl.a_pos);
    g_gl.EnableVertexAttribArray((GLuint)g_gl.a_uv);
    g_gl.VertexAttribPointer((GLuint)g_gl.a_pos, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    g_gl.VertexAttribPointer((GLuint)g_gl.a_uv,  2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
    g_gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_gl.DisableVertexAttribArray((GLuint)g_gl.a_pos);
    g_gl.DisableVertexAttribArray((GLuint)g_gl.a_uv);

    if (g_gl.BlendFuncSeparate)
        g_gl.BlendFuncSeparate((GLenum)prev_srgb, (GLenum)prev_drgb, (GLenum)prev_sa, (GLenum)prev_da);
    if (g_gl.BindFramebuffer && prev_fbo != 0)
        g_gl.BindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fbo);
    g_gl.Viewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    g_gl.PixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
    g_gl.UseProgram((GLuint)prev_prog);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
    g_gl.ActiveTexture((GLenum)prev_act);
    g_gl.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    if (!prev_blend) g_gl.Disable(GL_BLEND);
    if (prev_depth)  g_gl.Enable(GL_DEPTH_TEST);
    if (prev_sciss)  g_gl.Enable(GL_SCISSOR_TEST);
    if (prev_cull)   g_gl.Enable(GL_CULL_FACE);
}
