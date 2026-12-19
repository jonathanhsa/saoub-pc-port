/* saoub_shop.c - Native WinHTTP bridge to ForgeBridgeServer FORGE Shop catalog, balance, and purchases. */
#include "rt.h"
#include "saoub_shop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

static ForgeProduct g_prods[64];
static int g_nprods = 0;

static char *bridge_http(const char *method, const char *path, const char *body, size_t *out_len) {
    if (out_len) *out_len = 0;
#ifdef _WIN32
    int port = getenv("FORGE_BRIDGE_PORT") ? atoi(getenv("FORGE_BRIDGE_PORT")) : 28080;
    HINTERNET hSess = WinHttpOpen(L"SAOUB-FORGE-SHOP/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
    if (!hSess) return NULL;
    HINTERNET hConn = WinHttpConnect(hSess, L"127.0.0.1", (INTERNET_PORT)port, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return NULL; }
    wchar_t wm[16], wp[256];
    MultiByteToWideChar(CP_UTF8, 0, method, -1, wm, 16);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 256);
    HINTERNET hReq = WinHttpOpenRequest(hConn, wm, wp, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); return NULL; }
    DWORD blen = body ? (DWORD)strlen(body) : 0;
    BOOL ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, (LPVOID)body, blen, blen, 0);
    char *buf = NULL;
    size_t len = 0, cap = 4096;
    if (ok && WinHttpReceiveResponse(hReq, NULL)) {
        buf = (char *)malloc(cap);
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
            if (len + avail + 1 > cap) { while (len + avail + 1 > cap) cap *= 2; buf = (char *)realloc(buf, cap); }
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf + len, avail, &got) || got == 0) break;
            len += got;
        }
        buf[len] = 0;
        if (out_len) *out_len = len;
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return buf;
#else
    (void)method; (void)path; (void)body;
    return NULL;
#endif
}

int saoub_shop_refresh_catalog(void) {
    size_t n = 0;
    char *tsv = bridge_http("GET", "/forge/shop/catalog-tsv", NULL, &n);
    if (!tsv) return 0;
    g_nprods = 0;
    char *p = tsv;
    while (*p && g_nprods < 64) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        if (*p) {
            ForgeProduct *fp = &g_prods[g_nprods];
            memset(fp, 0, sizeof *fp);
            char *cols[14]; int nc = 0;
            char *q = p;
            while (nc < 14) {
                cols[nc++] = q;
                char *tab = strchr(q, '\t');
                if (!tab) break;
                *tab = 0;
                q = tab + 1;
            }
            if (nc >= 10) {
                snprintf(fp->id, sizeof fp->id, "%s", cols[0]);
                snprintf(fp->name, sizeof fp->name, "%s", cols[1]);
                snprintf(fp->desc, sizeof fp->desc, "%s", cols[2]);
                snprintf(fp->formatted_price, sizeof fp->formatted_price, "%s", cols[3]);
                fp->price = atof(cols[4]);
                fp->total_gem = _strtoi64(cols[5], NULL, 10);
                fp->free_gem = _strtoi64(cols[6], NULL, 10);
                fp->charge_gem = _strtoi64(cols[7], NULL, 10);
                fp->bonus_gem = _strtoi64(cols[8], NULL, 10);
                fp->product_type = atoi(cols[9]);
                fp->limited_count = (nc > 10) ? atoi(cols[10]) : 0;
                fp->priority = (nc > 11) ? atoi(cols[11]) : (g_nprods + 1);
                snprintf(fp->currency, sizeof fp->currency, "%s", (nc > 12 && cols[12][0]) ? cols[12] : "FORGE");
                fp->consumable = (nc > 13) ? atoi(cols[13]) : 1;
                g_nprods++;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(tsv);
    fprintf(stderr, "[forge-shop] loaded %d FORGE products from ForgeBridgeServer\n", g_nprods);
    return g_nprods;
}

int saoub_shop_count(void) { return g_nprods; }
const ForgeProduct *saoub_shop_get(int idx) { return (idx >= 0 && idx < g_nprods) ? &g_prods[idx] : NULL; }

void saoub_shop_balance(int64_t *out_free, int64_t *out_charge, int64_t *out_total) {
    *out_free = 0; *out_charge = 0; *out_total = 0;
    size_t n = 0;
    char *tsv = bridge_http("GET", "/forge/shop/balance-tsv", NULL, &n);
    if (tsv) {
        long long f = 0, ch = 0, t = 0;
        if (sscanf(tsv, "%lld\t%lld\t%lld", &f, &ch, &t) >= 2) {
            *out_free = f; *out_charge = ch; *out_total = (t > 0 ? t : (f + ch));
        }
        free(tsv);
    }
    fprintf(stderr, "[forge-shop] balance: free=%lld charge=%lld total=%lld\n",
            (long long)*out_free, (long long)*out_charge, (long long)*out_total);
}

int saoub_shop_buy(const char *product_id) {
    if (!product_id || !product_id[0]) return 0;
    size_t n = 0;
    char *res = bridge_http("POST", "/forge/shop/buy", product_id, &n);
    int ok = (res && strstr(res, "true")) ? 1 : 0;
    fprintf(stderr, "[forge-shop] buy('%s') -> %s\n", product_id, ok ? "OK" : "FAILED");
    free(res);
    return ok;
}
