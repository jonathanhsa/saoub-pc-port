/* main_saoub.c - Stage 3 Win32 + ANGLE + Cocos2d-x Native PC Port entry point.
 * Stages:
 *   1. Map libapp.so, apply relocations, resolve imports
 *   2. Run all 1,659 static constructors (.init_array)
 *   3. Initialize emulated JavaVM & call JNI_OnLoad
 *   4. Create Win32 window + ANGLE EGL/GLESv2 context, call Cocos2dxHelper_nativeSetContext,
 *      Cocos2dxRenderer_nativeInit(w, h), and pump Cocos2dxRenderer_nativeRender() + mouse->touch!
 */
#include "rt.h"
#include "saoub_shop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <winhttp.h>
#endif

uint64_t rt_load_image(const char *path, uint64_t *init_array, size_t *init_count, size_t init_max);
Ctx *rt_new_thread_ctx(void);
void rt_install_syscalls(void);
void rt_install_crash_reporter(void);
void rt_jni_init(void);
uint64_t rt_find_export(const char *name);
uint64_t rt_jni_new_object(const char *cls);
uint64_t rt_jni_new_string(const char *s);
uint64_t rt_jni_new_array(const char *role, const void *data, size_t elem_size, size_t count);
uint64_t rt_jni_new_empty_obj_array(void);
uint64_t rt_jni_new_forge_product_array(int only_subs);
uint64_t rt_jni_new_forge_order(const ForgeProduct *fp);
extern uint64_t (*rt_resolve_data_import)(const char *);
extern uint64_t saoub_data_import(const char *name);
extern uint64_t rt_java_vm;
extern uint64_t rt_jni_env;
extern int rt_nnatives;

extern int saoub_egl_init(void *hwnd);
extern void saoub_egl_swap(void);
extern void saoub_upscale_set_sizes(int render_w, int render_h, int client_w, int client_h);
extern void saoub_dump_bmp(const char *path, int w, int h);
extern void saoub_audio_set_master_volume(int percent, int muted);

static int g_win_w = 1280, g_win_h = 720;
static int g_render_w = 1280, g_render_h = 720;
int saoub_get_render_w(void) { return g_render_w; }
int saoub_get_render_h(void) { return g_render_h; }
static int g_client_w = 1280, g_client_h = 720;
static int g_display_mode = 0; /* 0=Windowed, 1=Borderless, 2=Fullscreen */
static int g_disp_changed = 0; /* 1 if ChangeDisplaySettingsA was applied */
static uint64_t g_fn_surf_changed = 0;
static int g_fps_limit = 60;   /* 0 = Uncapped */
static int g_show_fps = 0;
static int g_trace_next_frame = 0;
static int g_master_vol = 100;
static int g_mute_unfocus = 1;
static int g_is_fullscreen = 0;
static RECT g_saved_rect = { 0, 0, 1280, 720 };
static volatile int g_running = 1;
static int g_mouse_down = 0;
volatile int saoub_pending_auth_ok = 0;
volatile int saoub_pending_xuid_ok = 0;
volatile int saoub_pending_regxuid_ok = 0;
volatile int saoub_pending_vdev_ok = 0;
volatile int saoub_pending_orders_ok = 0;
volatile int saoub_pending_restore_ok = 0;
volatile int saoub_pending_prod_ok = 0;
volatile int saoub_pending_sub_ok = 0;
volatile int saoub_pending_bal_ok = 0;
volatile int saoub_pending_subprod_ok = 0;
volatile int saoub_pending_alert_ok = 0;
volatile int saoub_pending_ticket_ok = 0;
volatile int saoub_pending_order_ok = 0;
ForgeProduct saoub_pending_order_prod;
volatile int saoub_pending_submit_ok = 0;
char saoub_pending_submit_pid[128] = "";
volatile int saoub_pending_kw_ok = 0;
volatile int saoub_pending_filter_ok = 0;
static volatile int g_vid_pending = 0;
static volatile int g_vid_idx = 0;
void saoub_queue_video_done(int vid_idx) {
    g_vid_idx = vid_idx;
    g_vid_pending = 4; /* Frame +2: PLAYING(0), Frame +4: COMPLETED(3) */
    fprintf(stderr, "[video] startVideo(%d) -> queued deferred PLAYING -> COMPLETED\n", vid_idx);
}

/* ---- PC Keyboard / Cocos2dxEditBox state ---- */
static int g_eb_next_id = 1;
static int g_eb_active = 0;
static int g_eb_index = 1;
static char g_eb_buf[256] = "";
static volatile int g_eb_ev_begin = 0;
static volatile int g_eb_ev_changed = 0;
static volatile int g_eb_ev_end = 0;
static char g_key_insert[128];
static int g_key_insert_n = 0;
static int g_key_bksp_n = 0;

int saoub_eb_create(void) {
    int id = g_eb_next_id++;
    g_eb_index = id;
    fprintf(stderr, "[editbox] createEditBox -> id=%d\n", id);
    return id;
}
void saoub_eb_open(int idx) {
    g_eb_index = idx > 0 ? idx : g_eb_index;
    g_eb_active = 1;
    g_eb_ev_begin = 1;
    fprintf(stderr, "[editbox] openKeyboard(id=%d) — PC keyboard typing active! Press Enter when done.\n", g_eb_index);
}
void saoub_eb_close(void) {
    if (g_eb_active) {
        g_eb_active = 0;
        g_eb_ev_end = 1;
    }
}
void saoub_eb_set_text(int idx, const char *txt) {
    if (idx == g_eb_index || !g_eb_active) {
        snprintf(g_eb_buf, sizeof g_eb_buf, "%s", txt ? txt : "");
    }
}

/* Touch event queue from Win32 WndProc -> main render thread */
typedef struct { int type; float x, y; } TouchEv;
static TouchEv g_tev[64];
static int g_tev_n = 0;
static void push_touch(int type, float x, float y) {
    if (g_tev_n < 64) { g_tev[g_tev_n].type = type; g_tev[g_tev_n].x = x; g_tev[g_tev_n].y = y; g_tev_n++; }
}

#ifdef _WIN32
static void toggle_borderless_fullscreen(HWND hwnd) {
    if (!g_is_fullscreen) {
        GetWindowRect(hwnd, &g_saved_rect);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongA(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        g_is_fullscreen = 1;
    } else {
        DWORD style = (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)) | WS_VISIBLE;
        SetWindowLongA(hwnd, GWL_STYLE, style);
        SetWindowPos(hwnd, HWND_NOTOPMOST,
                     g_saved_rect.left, g_saved_rect.top,
                     g_saved_rect.right - g_saved_rect.left,
                     g_saved_rect.bottom - g_saved_rect.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        g_is_fullscreen = 0;
    }
    RECT cr;
    if (GetClientRect(hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
        g_client_w = cr.right;
        g_client_h = cr.bottom;
        if (g_fn_surf_changed && rt_jni_env) {
            /* Update render resolution cleanly to match monitor size */
            g_render_w = g_client_w;
            g_render_h = g_client_h;
        }
        saoub_upscale_set_sizes(g_render_w, g_render_h, g_client_w, g_client_h);
    }
}

static void saoub_enable_dpi_aware(void) {
    HMODULE u32 = GetModuleHandleA("user32.dll");
    if (u32) {
        typedef BOOL (WINAPI *PFN_SetCtx)(HANDLE);
        PFN_SetCtx fn = (PFN_SetCtx)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (fn && fn((HANDLE)(intptr_t)-4 /* PER_MONITOR_AWARE_V2 */)) return;
    }
    SetProcessDPIAware();
}

static void map_mouse_to_render(float mx, float my, float *ox, float *oy) {
    float sx = (g_client_w > 0) ? ((float)g_render_w / (float)g_client_w) : 1.0f;
    float sy = (g_client_h > 0) ? ((float)g_render_h / (float)g_client_h) : 1.0f;
    *ox = mx * sx;
    *oy = my * sy;
}

/* Virtual analog stick (WASD / Arrow keys -> pointer id 1) & battle hotkeys */
static int g_vjoy_active = 0;
static int g_vjoy_key_w = 0, g_vjoy_key_a = 0, g_vjoy_key_s = 0, g_vjoy_key_d = 0;
static float g_vjoy_last_x = 0.0f, g_vjoy_last_y = 0.0f;

static void push_hotkey_tap(float nx, float ny) {
    float x = nx * (float)g_render_w;
    float y = ny * (float)g_render_h;
    push_touch(1, x, y);
    push_touch(3, x, y);
}

static void vjoy_set_key(WPARAM wp, int down) {
    switch (wp) {
    case 'W': case VK_UP:    g_vjoy_key_w = down; break;
    case 'S': case VK_DOWN:  g_vjoy_key_s = down; break;
    case 'A': case VK_LEFT:  g_vjoy_key_a = down; break;
    case 'D': case VK_RIGHT: g_vjoy_key_d = down; break;
    default: break;
    }
}

static LRESULT CALLBACK saoub_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
    case WM_DESTROY:
        g_running = 0;
        PostQuitMessage(0);
        return 0;
    case WM_SIZE:
        if (LOWORD(lp) > 0 && HIWORD(lp) > 0) {
            g_client_w = LOWORD(lp);
            g_client_h = HIWORD(lp);
        }
        return 0;
    case WM_ACTIVATEAPP:
        if (!wp) {
            g_vjoy_key_w = g_vjoy_key_a = g_vjoy_key_s = g_vjoy_key_d = 0;
        }
        if (g_mute_unfocus) {
            saoub_audio_set_master_volume(g_master_vol, wp ? 0 : 1);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        float rx, ry;
        SetCapture(hwnd);
        g_mouse_down = 1;
        map_mouse_to_render((float)(short)LOWORD(lp), (float)(short)HIWORD(lp), &rx, &ry);
        push_touch(1, rx, ry);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_mouse_down) {
            float rx, ry;
            map_mouse_to_render((float)(short)LOWORD(lp), (float)(short)HIWORD(lp), &rx, &ry);
            push_touch(2, rx, ry);
        }
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        if (g_mouse_down) {
            float rx, ry;
            g_mouse_down = 0;
            map_mouse_to_render((float)(short)LOWORD(lp), (float)(short)HIWORD(lp), &rx, &ry);
            push_touch(3, rx, ry);
        }
        return 0;
    case WM_CHAR: {
        unsigned int ch = (unsigned int)wp;
        if (ch == '\r' || ch == '\n') {
            if (g_eb_active) {
                g_eb_active = 0;
                g_eb_ev_end = 1;
                SetWindowTextA(hwnd, "SAOUB:FORGE");
            }
            return 0;
        }
        if (ch == '\b') {
            size_t len = strlen(g_eb_buf);
            if (len > 0) {
                g_eb_buf[len - 1] = 0;
                if (g_eb_active) g_eb_ev_changed = 1;
            }
            g_key_bksp_n++;
            if (g_eb_active) {
                char ttl[320];
                snprintf(ttl, sizeof ttl, "SAOUB:FORGE  |  Typing: %s_", g_eb_buf);
                SetWindowTextA(hwnd, ttl);
            }
            return 0;
        }
        if (ch >= 32 && ch < 127) {
            size_t len = strlen(g_eb_buf);
            if (len + 1 < sizeof g_eb_buf) {
                g_eb_buf[len] = (char)ch;
                g_eb_buf[len + 1] = 0;
                if (g_eb_active) g_eb_ev_changed = 1;
            }
            if (g_key_insert_n + 1 < (int)sizeof g_key_insert) {
                g_key_insert[g_key_insert_n++] = (char)ch;
            }
            if (g_eb_active) {
                char ttl[320];
                snprintf(ttl, sizeof ttl, "SAOUB:FORGE  |  Typing: %s_", g_eb_buf);
                SetWindowTextA(hwnd, ttl);
            }
            return 0;
        }
        return 0;
    }
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29))) {
            toggle_borderless_fullscreen(hwnd);
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (wp == VK_F11) { toggle_borderless_fullscreen(hwnd); return 0; }
        if (wp == VK_F9 || wp == VK_PRIOR || wp == VK_NEXT) { g_trace_next_frame = 1; fprintf(stderr, "[gl-T] Diagnostic hotkey triggered 1-frame GL trace\n"); return 0; }
        if (wp == VK_F10) {
            extern void saoub_osd_set_mode(int mode);
            extern void saoub_osd_cycle_corner(void);
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                saoub_osd_cycle_corner();
            } else {
                /* Cycle: OFF (0) -> FULL (2) -> COMPACT (1) -> OFF (0) */
                if (g_show_fps == 0) g_show_fps = 2;
                else if (g_show_fps == 2) g_show_fps = 1;
                else g_show_fps = 0;
                saoub_osd_set_mode(g_show_fps);
            }
            return 0;
        }
        if (wp == VK_ESCAPE) {
            if (g_eb_active) {
                g_eb_active = 0;
                g_eb_ev_end = 1;
                SetWindowTextA(hwnd, "SAOUB:FORGE");
                return 0;
            }
            /* Do NOT exit the game on ESC (use X button or Alt+F4 to close). */
            return 0;
        }
        if (!g_eb_active) {
            vjoy_set_key(wp, 1);
            if (!(lp & (1 << 30))) { /* ignore auto-repeat for tap hotkeys */
                switch (wp) {
                case '1': push_hotkey_tap(0.62f, 0.85f); return 0; /* Skill 1 */
                case '2': push_hotkey_tap(0.76f, 0.85f); return 0; /* Skill 2 */
                case '3': push_hotkey_tap(0.90f, 0.85f); return 0; /* Skill 3 */
                case '4': case 'R': push_hotkey_tap(0.48f, 0.85f); return 0; /* Incarnate / Switch */
                case VK_SPACE: push_hotkey_tap(0.86f, 0.72f); return 0; /* Confirm / Action */
                case 'Q': push_hotkey_tap(0.20f, 0.36f); return 0; /* Target Left */
                case 'E': push_hotkey_tap(0.80f, 0.36f); return 0; /* Target Right */
                default: break;
                }
            }
        }
        break;
    case WM_KEYUP:
        vjoy_set_key(wp, 0);
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND create_game_window(int w, int h, int display_mode) {
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = saoub_wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "SAOUB_PC_WINDOW";
    RegisterClassA(&wc);

    HWND hwnd;
    if (display_mode == 1) {
        /* True Borderless Fullscreen at monitor's crisp native resolution */
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        hwnd = CreateWindowExA(
            0, wc.lpszClassName, "SAOUB:FORGE",
            WS_POPUP | WS_VISIBLE,
            0, 0, sw, sh,
            NULL, NULL, wc.hInstance, NULL);
        g_is_fullscreen = 1;
        g_client_w = sw;
        g_client_h = sh;
    } else if (display_mode == 2) {
        /* Exclusive Fullscreen matching selected resolution (falls back to native if unsupported) */
        DEVMODEA dm;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        dm.dmPelsWidth = (DWORD)w;
        dm.dmPelsHeight = (DWORD)h;
        dm.dmBitsPerPel = 32;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        if (ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN) == DISP_CHANGE_SUCCESSFUL) {
            g_disp_changed = 1;
            sw = w;
            sh = h;
        }
        hwnd = CreateWindowExA(
            WS_EX_TOPMOST, wc.lpszClassName, "SAOUB:FORGE",
            WS_POPUP | WS_VISIBLE,
            0, 0, sw, sh,
            NULL, NULL, wc.hInstance, NULL);
        g_is_fullscreen = 1;
        g_client_w = sw;
        g_client_h = sh;
    } else {
        RECT rc = { 0, 0, w, h };
        DWORD style = WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
        AdjustWindowRect(&rc, style, FALSE);
        int ww = rc.right - rc.left;
        int wh = rc.bottom - rc.top;
        int sx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
        int sy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        hwnd = CreateWindowExA(
            0, wc.lpszClassName, "SAOUB:FORGE",
            style | WS_VISIBLE,
            sx, sy, ww, wh,
            NULL, NULL, wc.hInstance, NULL);
        g_client_w = w;
        g_client_h = h;
    }
    return hwnd;
}
#endif

static int call_jni_export(Ctx *c, const char *sym, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    uint64_t fn = rt_find_export(sym);
    if (!fn) {
        fprintf(stderr, "[boot] WARNING: export '%s' not found\n", sym);
        return 0;
    }
    c->x[0] = rt_jni_env;
    c->x[1] = 0;
    c->x[2] = a2;
    c->x[3] = a3;
    c->x[4] = a4;
    c->x[5] = a5;
    c->x[30] = 0;
    rt_call(c, fn);
    return 1;
}

/* FORGE 2.0.26 native hook dispatcher at 0x6649c50(node, hook_id, orig_val, extra).
 * In cave 0x25de290 (LotteryResultMultiLayer::init, hook_id == 20):
 *   x8 = items.size() (non-zero!) is saved at [sp, #0x40]. When 0x6649c50 is NULL,
 *   x8 stays non-zero and `cbz x8` SKIPS the entire 11-card result creation loop!
 *   Returning 0 for hook_id == 20 runs the original 11-card result grid; returning
 *   orig_val (x2) for all other hook_ids is an exact passthrough. */
static void forge_hook_c50(Ctx *c) {
    if (c->x[1] == 20) {
        c->x[0] = 0; /* Run original LotteryResultMultiLayer 11-card loop! */
    } else {
        c->x[0] = c->x[2]; /* Lossless passthrough for all other FORGE hooks */
    }
}

int main(int argc, char **argv) {
    if (getenv("SAOUB_LOG_FILE") && getenv("SAOUB_LOG_FILE")[0]) {
        freopen(getenv("SAOUB_LOG_FILE"), "w", stderr);
        setvbuf(stderr, NULL, _IOFBF, 65536); /* Buffered logging eliminates disk-I/O micro-stutter! */
    } else {
        setvbuf(stderr, NULL, _IONBF, 0);
    }
    setvbuf(stdout, NULL, _IOLBF, 4096);
#ifdef _WIN32
    saoub_enable_dpi_aware();
    timeBeginPeriod(1); /* 1ms Windows timer resolution -> silky-smooth 60/120 FPS frame pacing! */
#endif

    const char *img = (argc > 1) ? argv[1] : "apk_lib/libapp.so";
    if (argc > 2 && argv[2][0]) {
        /* Tell shims_android.c AAssetManager where the APK is */
        _putenv_s("WZM_APKS", argv[2]);
    }

    /* Guard against corrupted Cocos2dx HttpCookie file (causes std::out_of_range crash on /api/start) */
    {
        const char *wroot = getenv("WZM_ROOT");
        if (wroot && wroot[0]) {
            char cpath[1024];
            snprintf(cpath, sizeof cpath, "%s\\data\\user\\0\\com.bandainamcoent.saoubf\\files\\cookieFile.txt", wroot);
            FILE *cf = fopen(cpath, "rb");
            if (cf) {
                char buf[256];
                size_t n = fread(buf, 1, sizeof(buf) - 1, cf);
                fclose(cf);
                buf[n] = '\0';
                if (n == 0 || !strchr(buf, '\t')) {
                    remove(cpath);
                    fprintf(stderr, "[boot] removed corrupted cookieFile.txt (%zu bytes)\n", n);
                }
            }
        }
    }

    /* Read PC settings from Launcher environment variables */
    if (getenv("SAOUB_WIDTH"))        g_win_w = atoi(getenv("SAOUB_WIDTH"));
    if (getenv("SAOUB_HEIGHT"))       g_win_h = atoi(getenv("SAOUB_HEIGHT"));
    if (g_win_w < 640) g_win_w = 1280;
    if (g_win_h < 360) g_win_h = 720;
    if (getenv("SAOUB_DISPLAY_MODE")) g_display_mode = atoi(getenv("SAOUB_DISPLAY_MODE"));
    if (getenv("SAOUB_FPS_LIMIT"))    g_fps_limit = atoi(getenv("SAOUB_FPS_LIMIT"));
    if (getenv("SAOUB_SHOW_FPS")) {
        extern void saoub_osd_set_mode(int mode);
        g_show_fps = atoi(getenv("SAOUB_SHOW_FPS"));
        saoub_osd_set_mode(g_show_fps);
    }
    if (getenv("SAOUB_VOLUME"))       g_master_vol = atoi(getenv("SAOUB_VOLUME"));
    if (getenv("SAOUB_MUTE_UNFOCUS")) g_mute_unfocus = atoi(getenv("SAOUB_MUTE_UNFOCUS"));
    int render_scale = getenv("SAOUB_RENDER_SCALE") ? atoi(getenv("SAOUB_RENDER_SCALE")) : 100;
    if (render_scale < 50) render_scale = 50;
    if (render_scale > 200) render_scale = 200;
    /* In Borderless mode, default render base to crisp native monitor resolution */
    int base_w = g_win_w, base_h = g_win_h;
#ifdef _WIN32
    if (g_display_mode == 1) {
        base_w = GetSystemMetrics(SM_CXSCREEN);
        base_h = GetSystemMetrics(SM_CYSCREEN);
    }
#endif
    g_render_w = (base_w * render_scale) / 100;
    g_render_h = (base_h * render_scale) / 100;

    fprintf(stderr, "=== SAOUB:FORGE (%dx%d mode=%d @ %d%% scale = %dx%d | FPS=%d) ===\n",
            base_w, base_h, g_display_mode, render_scale, g_render_w, g_render_h, g_fps_limit);
    fprintf(stderr, "[boot] loading %s\n", img);

    rt_resolve_data_import = saoub_data_import;
    rt_install_syscalls();
    rt_install_crash_reporter();

    static uint64_t ctors[8192];
    size_t nctor = 0;
    rt_load_image(img, ctors, &nctor, 8192);
    fprintf(stderr, "[boot] stage 1 complete: image mapped at %#llx, %zu static constructors\n",
            (unsigned long long)rt_img_base, nctor);

    /* Install FORGE 2.0.26 LotteryResultMultiLayer hook if cave 0x25de2dc is present */
    if (ld32(rt_img_base + 0x25de2dc) == 0xf0020350u && ld32(rt_img_base + 0x25de2e0) == 0xf9462a10u) {
        extern uint64_t rt_register_thunk(const char *name, void (*fn)(Ctx *));
        uint64_t thunk = rt_register_thunk("forge_hook_c50", forge_hook_c50);
        st64(rt_img_base + 0x6649c50, thunk);
        fprintf(stderr, "[boot] installed FORGE 2.0.26 LotteryResult hook at 0x6649c50 -> %#llx\n",
                (unsigned long long)thunk);
    }

    Ctx *c = rt_new_thread_ctx();
    static char *gargv[] = { "saoub", NULL };
    static char *genv[]  = { NULL };
    for (size_t i = 0; i < nctor; i++) {
        c->x[0] = 1;
        c->x[1] = (uint64_t)(uintptr_t)gargv;
        c->x[2] = (uint64_t)(uintptr_t)genv;
        c->x[30] = 0;
        rt_call(c, ctors[i]);
    }
    fprintf(stderr, "[boot] stage 2 complete: all %zu static constructors ran!\n", nctor);

    /* Stage 3: JNI_OnLoad */
    rt_jni_init();
    uint64_t onload = rt_find_export("JNI_OnLoad");
    if (!onload) { fprintf(stderr, "[boot] ERROR: JNI_OnLoad not exported!\n"); return 1; }
    c->x[0] = rt_java_vm; c->x[1] = 0; c->x[30] = 0;
    rt_call(c, onload);
    fprintf(stderr, "[boot] stage 3 complete: JNI_OnLoad returned %#x\n", (unsigned)c->x[0]);

    /* Stage 4: Create Win32 Window + ANGLE EGL/GLESv2 */
#ifdef _WIN32
    HWND hwnd = create_game_window(g_win_w, g_win_h, g_display_mode);
    if (!hwnd) { fprintf(stderr, "[win] CreateWindowExA failed!\n"); return 1; }
    if (!saoub_egl_init(hwnd)) { fprintf(stderr, "[egl] ANGLE init failed!\n"); return 1; }
    saoub_upscale_set_sizes(g_render_w, g_render_h, g_client_w, g_client_h);
#endif

    /* Initialize Cocos2d-x context & renderer */
    uint64_t j_activity = rt_jni_new_object("net/wrightflyer/toybox/AppActivity");
    uint64_t j_assetmgr = rt_jni_new_object("android/content/res/AssetManager");

    fprintf(stderr, "[cocos] calling Cocos2dxHelper.nativeSetContext...\n");
    call_jni_export(c, "Java_org_cocos2dx_lib_Cocos2dxHelper_nativeSetContext", j_activity, j_assetmgr, 0, 0);

    fprintf(stderr, "[audio] calling AppActivity.initCricket...\n");
    c->x[0] = rt_jni_env; c->x[1] = j_activity; c->x[30] = 0;
    { uint64_t fn_ck = rt_find_export("Java_net_wrightflyer_toybox_AppActivity_initCricket");
      if (fn_ck) rt_call(c, fn_ck); }
    saoub_audio_set_master_volume(g_master_vol, 0);

    fprintf(stderr, "[cocos] calling Cocos2dxRenderer.nativeInit(%d, %d)...\n", g_render_w, g_render_h);
    call_jni_export(c, "Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeInit", (uint64_t)g_render_w, (uint64_t)g_render_h, 0, 0);
    fprintf(stderr, "[cocos] nativeInit returned! Entering render loop...\n");

    uint64_t fn_render = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeRender");
    uint64_t fn_tbegin = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeTouchesBegin");
    uint64_t fn_tmove  = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeTouchesMove");
    uint64_t fn_tend   = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeTouchesEnd");
    g_fn_surf_changed  = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeOnSurfaceChanged");

    int max_sec = 0;
    if (getenv("SAOUB_RUN_SECONDS")) max_sec = atoi(getenv("SAOUB_RUN_SECONDS"));
    DWORD t_start = GetTickCount();
    int frames = 0;
    LARGE_INTEGER qpc_freq, qpc_prev, qpc_fps_t0;
    QueryPerformanceFrequency(&qpc_freq);
    QueryPerformanceCounter(&qpc_prev);
    qpc_fps_t0 = qpc_prev;
    int fps_frames = 0;
    double target_frame_s = (g_fps_limit > 0) ? (1.0 / (double)g_fps_limit) : 0.0;

    while (g_running) {
#ifdef _WIN32
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { g_running = 0; break; }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!g_running) break;
#endif
        /* Forward mouse touches (Begin / Move / End on pointer id 0) */
        for (int i = 0; i < g_tev_n; i++) {
            if (g_tev[i].type == 1 && fn_tbegin) {
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 0; /* pointer id 0 */
                c->v[0].f[0] = g_tev[i].x; c->v[1].f[0] = g_tev[i].y; c->x[30] = 0;
                rt_call(c, fn_tbegin);
            } else if (g_tev[i].type == 2 && fn_tmove) {
                int32_t ids[1] = { 0 };
                float xs[1] = { g_tev[i].x };
                float ys[1] = { g_tev[i].y };
                c->x[0] = rt_jni_env; c->x[1] = 0;
                c->x[2] = rt_jni_new_array("[I", ids, sizeof(int32_t), 1);
                c->x[3] = rt_jni_new_array("[F", xs, sizeof(float), 1);
                c->x[4] = rt_jni_new_array("[F", ys, sizeof(float), 1);
                c->x[30] = 0;
                rt_call(c, fn_tmove);
            } else if (g_tev[i].type == 3 && fn_tend) {
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 0;
                c->v[0].f[0] = g_tev[i].x; c->v[1].f[0] = g_tev[i].y; c->x[30] = 0;
                rt_call(c, fn_tend);
            }
        }
        g_tev_n = 0;

        /* Virtual Analog Stick: WASD / Arrow Keys -> smooth touch drag on pointer id 1 */
        {
            float dx = (float)(g_vjoy_key_d - g_vjoy_key_a);
            float dy = (float)(g_vjoy_key_s - g_vjoy_key_w);
            int want = (!g_eb_active && (dx != 0.0f || dy != 0.0f));
            float cx = 0.20f * (float)g_render_w;
            float cy = 0.72f * (float)g_render_h;
            float rad = 0.12f * (float)g_render_h;
            if (want) {
                if (dx != 0.0f && dy != 0.0f) { dx *= 0.70710678f; dy *= 0.70710678f; }
                float tx = cx + dx * rad;
                float ty = cy + dy * rad;
                if (!g_vjoy_active && fn_tbegin) {
                    g_vjoy_active = 1;
                    g_vjoy_last_x = cx;
                    g_vjoy_last_y = cy;
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 1; /* pointer id 1 */
                    c->v[0].f[0] = cx; c->v[1].f[0] = cy; c->x[30] = 0;
                    rt_call(c, fn_tbegin);
                }
                if (g_vjoy_active && fn_tmove) {
                    int32_t ids[1] = { 1 };
                    float xs[1] = { tx };
                    float ys[1] = { ty };
                    g_vjoy_last_x = tx;
                    g_vjoy_last_y = ty;
                    c->x[0] = rt_jni_env; c->x[1] = 0;
                    c->x[2] = rt_jni_new_array("[I", ids, sizeof(int32_t), 1);
                    c->x[3] = rt_jni_new_array("[F", xs, sizeof(float), 1);
                    c->x[4] = rt_jni_new_array("[F", ys, sizeof(float), 1);
                    c->x[30] = 0;
                    rt_call(c, fn_tmove);
                }
            } else if (g_vjoy_active && fn_tend) {
                g_vjoy_active = 0;
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 1;
                c->v[0].f[0] = g_vjoy_last_x; c->v[1].f[0] = g_vjoy_last_y; c->x[30] = 0;
                rt_call(c, fn_tend);
            }
        }

        if (saoub_pending_auth_ok > 0) {
            saoub_pending_auth_ok--;
            if (saoub_pending_auth_ok == 0) {
                uint64_t fn_auth = rt_find_export("Java_net_gree_gamelib_payment_cocos2dx_AuthorizeListener_nativeOnSuccess");
                if (fn_auth) {
                    fprintf(stderr, "[payment] firing deferred AuthorizeListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[30] = 0;
                    rt_call(c, fn_auth);
                }
            }
        }
        if (saoub_pending_xuid_ok > 0 || saoub_pending_regxuid_ok > 0) {
            static char s_real_uid[64] = "";
            if (s_real_uid[0] == '\0') {
#ifdef _WIN32
                int port = getenv("FORGE_BRIDGE_PORT") ? atoi(getenv("FORGE_BRIDGE_PORT")) : 28080;
                HINTERNET hs = WinHttpOpen(L"SAOUB-FORGE-PC/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
                if (hs) {
                    HINTERNET hc = WinHttpConnect(hs, L"127.0.0.1", (INTERNET_PORT)port, 0);
                    if (hc) {
                        HINTERNET hr = WinHttpOpenRequest(hc, L"GET", L"/forge/user-id", NULL,
                                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
                        if (hr) {
                            WinHttpSetTimeouts(hr, 2000, 2000, 3000, 3000);
                            if (WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) &&
                                WinHttpReceiveResponse(hr, NULL)) {
                                DWORD got = 0;
                                if (WinHttpReadData(hr, s_real_uid, sizeof(s_real_uid) - 1, &got) && got > 0) {
                                    s_real_uid[got] = '\0';
                                    while (got > 0 && (s_real_uid[got - 1] == '\r' || s_real_uid[got - 1] == '\n' || s_real_uid[got - 1] == ' '))
                                        s_real_uid[--got] = '\0';
                                }
                            }
                            WinHttpCloseHandle(hr);
                        }
                        WinHttpCloseHandle(hc);
                    }
                    WinHttpCloseHandle(hs);
                }
#endif
                if (s_real_uid[0] != '\0') {
                    fprintf(stderr, "[payment] resolved real FORGE userId=%s\n", s_real_uid);
                }
            }
            if (saoub_pending_xuid_ok > 0) {
                saoub_pending_xuid_ok--;
                if (saoub_pending_xuid_ok == 0) {
                    uint64_t fn_x = rt_find_export("Java_net_gree_gamelib_payment_cocos2dx_QueryXuidListener_nativeOnSuccess");
                    if (fn_x) {
                        fprintf(stderr, "[payment] firing deferred QueryXuidListener.nativeOnSuccess (uid=%s)\n", s_real_uid);
                        c->x[0] = rt_jni_env; c->x[1] = 0;
                        c->x[2] = rt_jni_new_string(s_real_uid);
                        c->x[3] = rt_jni_new_string("forge_pc_sig");
                        c->x[30] = 0;
                        rt_call(c, fn_x);
                    }
                }
            }
            if (saoub_pending_regxuid_ok > 0) {
                saoub_pending_regxuid_ok--;
                if (saoub_pending_regxuid_ok == 0) {
                    uint64_t fn_rx = rt_find_export("Java_net_gree_gamelib_payment_cocos2dx_RegisterXuidListener_nativeOnSuccess");
                    if (fn_rx) {
                        fprintf(stderr, "[payment] firing deferred RegisterXuidListener.nativeOnSuccess (uid=%s)\n", s_real_uid);
                        c->x[0] = rt_jni_env; c->x[1] = 0;
                        c->x[2] = rt_jni_new_string(s_real_uid);
                        c->x[3] = rt_jni_new_string("forge_pc_sig");
                        c->x[30] = 0;
                        rt_call(c, fn_rx);
                    }
                }
            }
        }
        if (saoub_pending_orders_ok > 0) {
            saoub_pending_orders_ok--;
            if (saoub_pending_orders_ok == 0) {
                uint64_t fn_ord = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_QueryUnfinishedOrdersListener_nativeOnSuccess");
                if (fn_ord) {
                    fprintf(stderr, "[payment] firing deferred QueryUnfinishedOrdersListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0;
                    c->x[2] = rt_jni_new_empty_obj_array();
                    c->x[30] = 0;
                    rt_call(c, fn_ord);
                }
            }
        }
        if (saoub_pending_restore_ok > 0) {
            saoub_pending_restore_ok--;
            if (saoub_pending_restore_ok == 0) {
                uint64_t fn_rst = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_RestorePurchaseTransactionListener_nativeOnSuccess");
                if (fn_rst) {
                    fprintf(stderr, "[payment] firing deferred RestorePurchaseTransactionListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[30] = 0;
                    rt_call(c, fn_rst);
                }
            }
        }
        if (saoub_pending_prod_ok > 0) {
            saoub_pending_prod_ok--;
            if (saoub_pending_prod_ok == 0) {
                uint64_t fn_p = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_QueryProductListListener_nativeOnSuccess");
                if (fn_p) {
                    fprintf(stderr, "[forge-shop] firing QueryProductListListener.nativeOnSuccess with FORGE catalog\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 0;
                    c->x[3] = rt_jni_new_forge_product_array(0); c->x[30] = 0;
                    rt_call(c, fn_p);
                }
            }
        }
        if (saoub_pending_sub_ok > 0) {
            saoub_pending_sub_ok--;
            if (saoub_pending_sub_ok == 0) {
                uint64_t fn_s = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_QuerySubscriptionStatusListener_nativeOnSuccess");
                if (fn_s) {
                    fprintf(stderr, "[payment] firing deferred QuerySubscriptionStatusListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0;
                    c->x[2] = rt_jni_new_empty_obj_array(); c->x[30] = 0;
                    rt_call(c, fn_s);
                }
            }
        }
        if (saoub_pending_bal_ok > 0) {
            saoub_pending_bal_ok--;
            if (saoub_pending_bal_ok == 0) {
                uint64_t fn_b = rt_find_export("Java_net_gree_gamelib_payment_depositbook_cocos2dx_QueryBalanceListener_nativeOnSuccess");
                if (fn_b) {
                    int64_t bf = 0, bc = 0, bt = 0;
                    saoub_shop_balance(&bf, &bc, &bt);
                    fprintf(stderr, "[forge-shop] firing QueryBalanceListener.nativeOnSuccess(free=%lld, charge=%lld, total=%lld)\n",
                            (long long)bf, (long long)bc, (long long)bt);
                    c->x[0] = rt_jni_env; c->x[1] = 0;
                    c->x[2] = (uint64_t)bf; c->x[3] = (uint64_t)bc; c->x[4] = (uint64_t)bt; c->x[30] = 0;
                    rt_call(c, fn_b);
                }
            }
        }
        if (saoub_pending_subprod_ok > 0) {
            saoub_pending_subprod_ok--;
            if (saoub_pending_subprod_ok == 0) {
                uint64_t fn_sp = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_QuerySubscriptionProductListListener_nativeOnSuccess");
                if (fn_sp) {
                    fprintf(stderr, "[forge-shop] firing QuerySubscriptionProductListListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 0;
                    c->x[3] = rt_jni_new_forge_product_array(1); c->x[30] = 0;
                    rt_call(c, fn_sp);
                }
            }
        }
        if (saoub_pending_order_ok > 0) {
            saoub_pending_order_ok--;
            if (saoub_pending_order_ok == 0) {
                uint64_t fn_qo = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_QueryOrderListener_nativeOnSuccess");
                if (fn_qo) {
                    fprintf(stderr, "[forge-shop] firing QueryOrderListener.nativeOnSuccess('%s')\n", saoub_pending_order_prod.id);
                    c->x[0] = rt_jni_env; c->x[1] = 0;
                    c->x[2] = rt_jni_new_forge_order(&saoub_pending_order_prod); c->x[30] = 0;
                    rt_call(c, fn_qo);
                }
            }
        }
        if (saoub_pending_submit_ok > 0) {
            saoub_pending_submit_ok--;
            if (saoub_pending_submit_ok == 0) {
                int ok = saoub_shop_buy(saoub_pending_submit_pid);
                if (ok) {
                    uint64_t fn_sub = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_SubmitListener_nativeOnSuccess");
                    if (fn_sub) {
                        fprintf(stderr, "[forge-shop] firing SubmitListener.nativeOnSuccess('%s')\n", saoub_pending_submit_pid);
                        c->x[0] = rt_jni_env; c->x[1] = 0; c->x[30] = 0;
                        rt_call(c, fn_sub);
                    }
                } else {
                    uint64_t fn_fail = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_SubmitListener_nativeOnFailure");
                    if (fn_fail) {
                        fprintf(stderr, "[forge-shop] firing SubmitListener.nativeOnFailure('%s')\n", saoub_pending_submit_pid);
                        c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 1;
                        c->x[3] = rt_jni_new_string("Insufficient Forge Points or purchase limit reached"); c->x[30] = 0;
                        rt_call(c, fn_fail);
                    }
                }
            }
        }
        if (saoub_pending_alert_ok > 0) {
            saoub_pending_alert_ok--;
            if (saoub_pending_alert_ok == 0) {
                uint64_t fn_al = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_GetPurchaseAlertSettingListener_nativeOnSuccess");
                if (fn_al) {
                    fprintf(stderr, "[payment] firing deferred GetPurchaseAlertSettingListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 0; c->v[0].d[0] = 0.0; c->x[30] = 0;
                    rt_call(c, fn_al);
                }
            }
        }
        if (saoub_pending_ticket_ok > 0) {
            saoub_pending_ticket_ok--;
            if (saoub_pending_ticket_ok == 0) {
                uint64_t fn_tk = rt_find_export("Java_net_gree_gamelib_payment_shop_cocos2dx_QueryTicketStatusListener_nativeOnSuccess");
                if (fn_tk) {
                    fprintf(stderr, "[payment] firing deferred QueryTicketStatusListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0;
                    c->x[2] = rt_jni_new_empty_obj_array(); c->x[30] = 0;
                    rt_call(c, fn_tk);
                }
            }
        }
        if (saoub_pending_kw_ok > 0) {
            saoub_pending_kw_ok--;
            if (saoub_pending_kw_ok == 0) {
                uint64_t fn_kw = rt_find_export("Java_net_gree_gamelib_moderation_cocos2dx_QueryKeywordListListener_nativeOnSuccess");
                if (fn_kw) {
                    fprintf(stderr, "[moderation] firing deferred QueryKeywordListListener.nativeOnSuccess\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[30] = 0;
                    rt_call(c, fn_kw);
                }
            }
        }
        if (saoub_pending_filter_ok > 0) {
            saoub_pending_filter_ok--;
            if (saoub_pending_filter_ok == 0) {
                uint64_t fn_flt = rt_find_export("Java_net_gree_gamelib_moderation_cocos2dx_FilterListener_nativeOnCompleted");
                if (fn_flt) {
                    fprintf(stderr, "[moderation] firing deferred FilterListener.nativeOnCompleted(FILTERING_RESULT_OK=2)\n");
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = 2; /* FILTERING_RESULT_OK */ c->x[30] = 0;
                    rt_call(c, fn_flt);
                }
            }
        }
        {
            extern int saoub_video_poll_event(int *out_idx, int *out_ev);
            int v_idx = 0, v_ev = 0;
            while (saoub_video_poll_event(&v_idx, &v_ev)) {
                uint64_t fn_v = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxVideoHelper_nativeExecuteVideoCallback");
                if (fn_v) {
                    fprintf(stderr, "[video] firing nativeExecuteVideoCallback(%d, ev=%d)\n", v_idx, v_ev);
                    c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = (uint64_t)v_idx; c->x[3] = (uint64_t)v_ev; c->x[30] = 0;
                    rt_call(c, fn_v);
                }
            }
        }
        if (getenv("SAOUB_AUTOCLICK") && frames == 150) {
            fprintf(stderr, "[test] auto-clicking START at (640, 600)\n");
            push_touch(1, 640.0f, 600.0f);
            push_touch(3, 640.0f, 600.0f);
        }
        /* Dispatch PC keyboard / EditBox events to Cocos2d-x on render thread */
        if (g_eb_ev_begin) {
            g_eb_ev_begin = 0;
            /* Keep Cocos2d-x OpenGL label visible while typing on PC! */
            char ttl[320];
            snprintf(ttl, sizeof ttl, "SAOUB:FORGE  |  Typing: %s_", g_eb_buf);
            SetWindowTextA(hwnd, ttl);
        }
        if (g_eb_ev_changed) {
            g_eb_ev_changed = 0;
            uint64_t fn_c = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxEditBoxHelper_editBoxEditingChanged");
            if (fn_c) {
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = (uint64_t)g_eb_index;
                c->x[3] = rt_jni_new_string(g_eb_buf); c->x[30] = 0;
                rt_call(c, fn_c);
            }
            /* Update the in-game visible box text immediately on every keystroke (action=0) */
            uint64_t fn_e = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxEditBoxHelper_editBoxEditingDidEnd");
            if (fn_e) {
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = (uint64_t)g_eb_index;
                c->x[3] = rt_jni_new_string(g_eb_buf); c->x[4] = 0; c->x[30] = 0;
                rt_call(c, fn_e);
            }
        }
        if (g_eb_ev_end) {
            g_eb_ev_end = 0;
            uint64_t fn_e = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxEditBoxHelper_editBoxEditingDidEnd");
            if (fn_e) {
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = (uint64_t)g_eb_index;
                c->x[3] = rt_jni_new_string(g_eb_buf); c->x[4] = 3; /* DONE */ c->x[30] = 0;
                rt_call(c, fn_e);
            }
        }
        if (g_key_insert_n > 0) {
            uint64_t fn_ins = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeInsertText");
            if (fn_ins) {
                g_key_insert[g_key_insert_n] = 0;
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[2] = rt_jni_new_string(g_key_insert); c->x[30] = 0;
                rt_call(c, fn_ins);
            }
            g_key_insert_n = 0;
        }
        while (g_key_bksp_n > 0) {
            g_key_bksp_n--;
            uint64_t fn_del = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxRenderer_nativeDeleteBackward");
            if (fn_del) {
                c->x[0] = rt_jni_env; c->x[1] = 0; c->x[30] = 0;
                rt_call(c, fn_del);
            }
        }
        if (fn_render) {
            static int tf = -1;
            if (tf < 0) tf = getenv("SAOUB_TRACE_FRAME") ? atoi(getenv("SAOUB_TRACE_FRAME")) : 0;
            int do_trace = (tf > 0 && frames == tf) || g_trace_next_frame;
            if (do_trace) {
                extern void saoub_gl_set_trace(int on);
                g_trace_next_frame = 0;
                saoub_gl_set_trace(1);
            }
            c->x[0] = rt_jni_env; c->x[1] = 0; c->x[30] = 0;
            rt_call(c, fn_render);
            if (do_trace) {
                extern void saoub_gl_set_trace(int on);
                saoub_gl_set_trace(0);
                fflush(stderr);
            }
        }
        {
            extern void saoub_video_render_overlay(int win_w, int win_h);
            saoub_video_render_overlay(g_render_w, g_render_h);
        }
        if (getenv("SAOUB_DUMP_FRAME") && frames + 1 == atoi(getenv("SAOUB_DUMP_FRAME"))) {
            saoub_dump_bmp("C:\\Users\\CRUX1AL\\Project\\SAOUB PORT\\build\\frame.bmp", g_win_w, g_win_h);
        }
        {
            extern int saoub_framegen_mult(void);
            extern void saoub_framegen_present_interp(float alpha);
            extern void saoub_upscale_present(void);
            extern void saoub_egl_swap_raw(void);
            extern void saoub_osd_render(int win_w, int win_h);
            int fg = saoub_framegen_mult();
            if (fg >= 2 && frames > 0) {
                double sub_s = (target_frame_s > 0.0) ? (target_frame_s / (double)fg) : 0.0;
                for (int k = 1; k < fg; k++) {
                    saoub_framegen_present_interp((float)k / (float)fg);
                    if (g_show_fps) saoub_osd_render(g_client_w, g_client_h);
                    saoub_egl_swap_raw();
                    if (sub_s > 0.002) Sleep((DWORD)(sub_s * 1000.0 * 0.75));
                }
            }
            saoub_upscale_present();
            if (g_show_fps) saoub_osd_render(g_client_w, g_client_h);
            saoub_egl_swap_raw();
        }
        frames++;
        fps_frames++;

        /* Hybrid precision FPS limiter (timeBeginPeriod(1) + Sleep + SwitchToThread + sub-ms spin) */
        if (target_frame_s > 0.0) {
            LARGE_INTEGER now;
            for (;;) {
                QueryPerformanceCounter(&now);
                double rem = target_frame_s - (double)(now.QuadPart - qpc_prev.QuadPart) / (double)qpc_freq.QuadPart;
                if (rem <= 0.0) break;
                if (rem > 0.0025) Sleep(1);
                else if (rem > 0.0005) SwitchToThread();
            }
            QueryPerformanceCounter(&qpc_prev);
        }

        /* Record per-frame delta for 1% Low & Frametime Waveform */
        {
            static LARGE_INTEGER qpc_ft_prev = {0};
            LARGE_INTEGER qpc_ft_now;
            QueryPerformanceCounter(&qpc_ft_now);
            if (qpc_ft_prev.QuadPart > 0) {
                extern void saoub_osd_record_frame(double dt_ms);
                double dt_ms = (double)(qpc_ft_now.QuadPart - qpc_ft_prev.QuadPart) * 1000.0 / (double)qpc_freq.QuadPart;
                saoub_osd_record_frame(dt_ms);
            }
            qpc_ft_prev = qpc_ft_now;
        }

        if (g_show_fps) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            double el = (double)(now.QuadPart - qpc_fps_t0.QuadPart) / (double)qpc_freq.QuadPart;
            if (el >= 0.25) {
                extern void saoub_osd_update(double fps, double ms, int rw, int rh, const char *upscaler, int fg_mult);
                extern int saoub_framegen_mult(void);
                double fps = (double)fps_frames / el;
                double ms = 1000.0 / (fps > 0.1 ? fps : 1.0);
                const char *up = getenv("SAOUB_UPSCALER");
                saoub_osd_update(fps, ms, g_client_w, g_client_h, up ? up : "OFF", saoub_framegen_mult());
                fps_frames = 0;
                qpc_fps_t0 = now;
            }
        }

        if (frames == 1 || frames % 600 == 0) {
            fprintf(stderr, "[cocos] rendered frame #%d\n", frames);
        }
        if (frames % 60 == 0) {
            fflush(stderr);
        }
        if (max_sec > 0 && (int)((GetTickCount() - t_start) / 1000) >= max_sec) {
            fprintf(stderr, "[boot] SAOUB_RUN_SECONDS=%d reached (%d frames)\n", max_sec, frames);
            break;
        }
    }
#ifdef _WIN32
    if (g_disp_changed) ChangeDisplaySettingsA(NULL, 0);
    timeEndPeriod(1);
#endif
    fflush(stderr);
    return 0;
}
