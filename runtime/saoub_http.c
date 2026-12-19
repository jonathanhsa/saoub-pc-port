/* saoub_http.c - Cocos2dxHttpURLConnection JNI shim for SAOUB:FORGE PC Port.
 * Forwards all Cocos2dxHttpURLConnection requests via WinHTTP to the local FORGE
 * OfflineBackend bridge server (http://127.0.0.1:28080). */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

typedef struct SaoubHttpConn {
    char url[1024];
    char method[16];
    uint8_t *req_body;
    size_t req_len;
    int sent;
    int status_code;
    char *resp_body;
    size_t resp_len;
    char resp_headers[512];
} SaoubHttpConn;

SaoubHttpConn *saoub_http_create(const char *url) {
    SaoubHttpConn *h = (SaoubHttpConn *)calloc(1, sizeof *h);
    if (!h) return NULL;
    snprintf(h->url, sizeof h->url, "%s", url ? url : "");
    snprintf(h->method, sizeof h->method, "GET");
    h->status_code = 200;
    fprintf(stderr, "[http] OPEN %s\n", h->url);
    return h;
}

void saoub_http_set_method(SaoubHttpConn *h, const char *m) {
    if (h && m) snprintf(h->method, sizeof h->method, "%s", m);
}

void saoub_http_set_body(SaoubHttpConn *h, const uint8_t *data, size_t len) {
    if (!h) return;
    free(h->req_body);
    h->req_body = NULL;
    h->req_len = 0;
    if (data && len > 0) {
        h->req_body = (uint8_t *)malloc(len);
        if (h->req_body) {
            memcpy(h->req_body, data, len);
            h->req_len = len;
        }
    }
}

static const char *extract_url_path(const char *url) {
    const char *p = strstr(url, "://");
    if (p) {
        p = strchr(p + 3, '/');
        if (p) return p;
    }
    return (url && url[0] == '/') ? url : "/";
}

static void saoub_http_ensure_sent(SaoubHttpConn *h) {
    if (!h || h->sent) return;
    h->sent = 1;
    const char *path = extract_url_path(h->url);
    int port = 28080;
    if (getenv("FORGE_BRIDGE_PORT")) port = atoi(getenv("FORGE_BRIDGE_PORT"));

#ifdef _WIN32
    HINTERNET hSess = WinHttpOpen(L"SAOUB-FORGE-PC/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
    if (hSess) {
        HINTERNET hConn = WinHttpConnect(hSess, L"127.0.0.1", (INTERNET_PORT)port, 0);
        if (hConn) {
            wchar_t wmethod[16];
            wchar_t wpath[1024];
            MultiByteToWideChar(CP_UTF8, 0, h->method, -1, wmethod, 16);
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024);

            HINTERNET hReq = WinHttpOpenRequest(hConn, wmethod, wpath, NULL, WINHTTP_NO_REFERER,
                                                WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
            if (hReq) {
                WinHttpSetTimeouts(hReq, 5000, 10000, 30000, 30000);
                const uint8_t *send_ptr = h->req_body;
                DWORD send_len = (DWORD)h->req_len;
                if (send_len == 0 && strcmp(h->method, "POST") == 0) {
                    send_ptr = (const uint8_t *)"{}";
                    send_len = 2;
                }
                BOOL ok = WinHttpSendRequest(
                    hReq,
                    L"Content-Type: application/json\r\n",
                    (DWORD)-1L,
                    (LPVOID)send_ptr,
                    send_len,
                    send_len,
                    0);
                if (ok && WinHttpReceiveResponse(hReq, NULL)) {
                    DWORD code = 200, code_sz = sizeof(code);
                    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &code_sz, WINHTTP_NO_HEADER_INDEX);
                    h->status_code = (int)code;

                    size_t cap = 4096, len = 0;
                    char *buf = (char *)malloc(cap);
                    for (;;) {
                        DWORD avail = 0;
                        if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
                        if (len + avail + 1 > cap) {
                            while (len + avail + 1 > cap) cap *= 2;
                            buf = (char *)realloc(buf, cap);
                        }
                        DWORD got = 0;
                        if (!WinHttpReadData(hReq, buf + len, avail, &got) || got == 0) break;
                        len += got;
                    }
                    buf[len] = 0;
                    free(h->resp_body);
                    h->resp_body = buf;
                    h->resp_len = len;
                    snprintf(h->resp_headers, sizeof h->resp_headers,
                             "HTTP/1.1 %d OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
                             h->status_code, h->resp_len);
                    fprintf(stderr, "[http] %s %s (req=%lu B) -> %d (%zu B via ForgeBridge)\n",
                            h->method, path, (unsigned long)send_len, h->status_code, h->resp_len);
                    WinHttpCloseHandle(hReq);
                    WinHttpCloseHandle(hConn);
                    WinHttpCloseHandle(hSess);
                    return;
                }
                WinHttpCloseHandle(hReq);
            }
            WinHttpCloseHandle(hConn);
        }
        WinHttpCloseHandle(hSess);
    }
#endif

    /* Fallback if ForgeBridge isn't running */
    if (strstr(h->url, "maintenance.json")) {
        const char *body = "{\"valid\":false}";
        h->status_code = 200;
        h->resp_len = strlen(body);
        h->resp_body = strdup(body);
        snprintf(h->resp_headers, sizeof h->resp_headers, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n");
        return;
    }
    fprintf(stderr, "[http] %s %s -> fallback empty json (ForgeBridge offline?)\n", h->method, path);
    h->status_code = 200;
    h->resp_body = strdup("{\"code\":0}");
    h->resp_len = 10;
    snprintf(h->resp_headers, sizeof h->resp_headers, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n");
}

int saoub_http_connect(SaoubHttpConn *h) {
    /* Defer actual WinHTTP send until after Cocos2dxHttpURLConnection.sendRequest(byte[]) writes the POST body */
    return h ? 0 : -1;
}

int saoub_http_status(SaoubHttpConn *h) {
    saoub_http_ensure_sent(h);
    return h ? h->status_code : -1;
}
const char *saoub_http_headers(SaoubHttpConn *h) {
    saoub_http_ensure_sent(h);
    return h ? h->resp_headers : "";
}
const uint8_t *saoub_http_body(SaoubHttpConn *h, size_t *out_len) {
    saoub_http_ensure_sent(h);
    if (!h || !h->resp_body) { if (out_len) *out_len = 0; return NULL; }
    if (out_len) *out_len = h->resp_len;
    return (const uint8_t *)h->resp_body;
}
void saoub_http_close(SaoubHttpConn *h) {
    if (!h) return;
    free(h->req_body);
    free(h->resp_body);
    free(h);
}
