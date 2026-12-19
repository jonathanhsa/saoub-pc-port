/* saoub_bitmap.c - Native Win32 GDI implementation of Cocos2dxBitmap.createTextBitmapShadowStroke.
 * Renders UTF-8 text (English, Japanese, symbols) to a 32-bit RGBA buffer and invokes
 * Java_org_cocos2dx_lib_Cocos2dxBitmap_nativeInitBitmapDC so all Cocos2d-x UI text displays on PC. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#endif

extern uint64_t rt_jni_env;
extern uint64_t rt_find_export(const char *name);
extern uint64_t rt_jni_new_array(const char *role, const void *data, size_t elem_size, size_t count);

int saoub_render_text_bitmap(Ctx *c, const char *utf8, int utf8_len, const char *font_name,
                             int font_size, int r, int g, int b, int a,
                             int alignment, int req_w, int req_h) {
#ifdef _WIN32
    if (!utf8 || utf8_len <= 0) { utf8 = " "; utf8_len = 1; }
    if (font_size <= 0) font_size = 24;
    if (a <= 0) a = 255;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, utf8_len, NULL, 0);
    if (wlen <= 0) return 0;
    wchar_t *wtext = (wchar_t *)calloc((size_t)wlen + 1, sizeof(wchar_t));
    if (!wtext) return 0;
    MultiByteToWideChar(CP_UTF8, 0, utf8, utf8_len, wtext, wlen);
    wtext[wlen] = 0;

    HDC hdc = CreateCompatibleDC(NULL);
    HFONT hfont = CreateFontW(
        -font_size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS,
        L"Meiryo UI");
    if (!hfont) {
        hfont = CreateFontW(-font_size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    }
    HGDIOBJ old_font = SelectObject(hdc, hfont);

    UINT dt_flags = DT_WORDBREAK | DT_NOPREFIX;
    int halign = alignment & 0x0F;
    if (halign == 3) dt_flags |= DT_CENTER;
    else if (halign == 2) dt_flags |= DT_RIGHT;
    else dt_flags |= DT_LEFT;

    RECT rc = { 0, 0, req_w > 0 ? req_w : 1024, req_h > 0 ? req_h : 0 };
    DrawTextW(hdc, wtext, wlen, &rc, dt_flags | DT_CALCRECT);

    int bw = req_w > 0 ? req_w : (rc.right - rc.left + 4);
    int bh = req_h > 0 ? req_h : (rc.bottom - rc.top + 4);
    if (bw < 2) bw = 2;
    if (bh < 2) bh = 2;
    if (bw > 2048) bw = 2048;
    if (bh > 2048) bh = 2048;

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = bw;
    bmi.bmiHeader.biHeight = -bh; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint8_t *bits = NULL;
    HBITMAP hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (!hbmp || !bits) {
        SelectObject(hdc, old_font); DeleteObject(hfont); DeleteDC(hdc); free(wtext);
        return 0;
    }
    HGDIOBJ old_bmp = SelectObject(hdc, hbmp);
    memset(bits, 0, (size_t)bw * (size_t)bh * 4);

    /* Render white text on black background so luminance = alpha mask */
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));
    RECT drc = { 2, 2, bw - 2, bh - 2 };
    DrawTextW(hdc, wtext, wlen, &drc, dt_flags);
    GdiFlush();

    size_t npix = (size_t)bw * (size_t)bh;
    uint8_t *rgba = (uint8_t *)malloc(npix * 4);
    if (rgba) {
        for (size_t i = 0; i < npix; i++) {
            uint8_t mask = bits[i * 4 + 1]; /* G channel from white-on-black antialiased text */
            uint8_t out_a = (uint8_t)(((unsigned)mask * (unsigned)a) / 255u);
            /* Premultiplied RGBA (what Cocos2d-x Android Bitmap expects) */
            rgba[i * 4 + 0] = (uint8_t)(((unsigned)r * (unsigned)out_a) / 255u);
            rgba[i * 4 + 1] = (uint8_t)(((unsigned)g * (unsigned)out_a) / 255u);
            rgba[i * 4 + 2] = (uint8_t)(((unsigned)b * (unsigned)out_a) / 255u);
            rgba[i * 4 + 3] = out_a;
        }
        uint64_t fn = rt_find_export("Java_org_cocos2dx_lib_Cocos2dxBitmap_nativeInitBitmapDC");
        if (fn) {
            uint64_t jarr = rt_jni_new_array("[B", rgba, 1, npix * 4);
            uint64_t sv[31]; memcpy(sv, c->x, sizeof sv);
            uint64_t sv_sp = c->sp;
            c->x[0] = rt_jni_env;
            c->x[1] = 0;
            c->x[2] = (uint64_t)bw;
            c->x[3] = (uint64_t)bh;
            c->x[4] = jarr;
            c->x[30] = 0;
            rt_call(c, fn);
            memcpy(c->x, sv, sizeof sv);
            c->sp = sv_sp;
        }
        free(rgba);
    }

    SelectObject(hdc, old_bmp);
    SelectObject(hdc, old_font);
    DeleteObject(hbmp);
    DeleteObject(hfont);
    DeleteDC(hdc);
    free(wtext);
    (void)font_name;
    return 1;
#else
    (void)c; (void)utf8; (void)utf8_len; (void)font_name; (void)font_size;
    (void)r; (void)g; (void)b; (void)a; (void)alignment; (void)req_w; (void)req_h;
    return 0;
#endif
}
