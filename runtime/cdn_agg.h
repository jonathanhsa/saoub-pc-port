/* [cdnagg] (2026-12-16, tickets #0082 #0083 #0088 #0090, Linux #0080: "Connecting to the update server" for ever)
 * Included by shims_io.c only. On its first start the game asks its CDN for the mandatory content packages ("aggregates",
 * ~140 MB each, three at a time). The responder fetched a whole package before it sent the first byte; the game waits 20 s,
 * asks four times and then gives up for good (installer state 0x1d), so every connection that needs longer than ~95 s for
 * three packages got stuck, and so did every one with a failed download (404 for 2 minutes).
 * A package is nothing but content files (shards) one after the other, and the launcher has downloaded nearly all of them
 * already (shard_cache/xxh64/<hash>). So a package is now put together from these files, each checked against its hash; only
 * what is missing comes from the CDN, as a range of the package, and is passed on while it arrives. A cut connection goes on
 * where it stopped. Shards fetched here are kept in cdn_cache/parts/.
 * The package list comes from abb52c86.decoded (written by the content setup; main.c writes it when it is missing).
 * WZM_CDN_AGG=0 = the old way. */
typedef struct { uint64_t xh; uint32_t size; } AggShard;
typedef struct { char name[72]; uint32_t first, n; long long size; } AggPack;
static AggShard *agg_sh; static uint32_t *agg_ix; static AggPack *agg_pk; static int agg_nsh, agg_nix, agg_npk;
static pthread_mutex_t agg_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t agg_rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t agg_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
#define AGG_ROL(x, r) (((x) << (r)) | ((x) >> (64 - (r))))
static uint64_t agg_xxh64(const uint8_t *p, size_t len) {
    const uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull, P4 = 0x85EBCA77C2B2AE63ull, P5 = 0x27D4EB2F165667C5ull;
    const uint8_t *e = p + len; uint64_t h;
    if (len >= 32) {
        uint64_t v[4] = { P1 + P2, P2, 0, 0 - P1 };
        for (; e - p >= 32; p += 32) for (int i = 0; i < 4; i++) { v[i] += agg_rd64(p + 8 * i) * P2; v[i] = AGG_ROL(v[i], 31) * P1; }
        h = AGG_ROL(v[0], 1) + AGG_ROL(v[1], 7) + AGG_ROL(v[2], 12) + AGG_ROL(v[3], 18);
        for (int i = 0; i < 4; i++) { uint64_t k = v[i] * P2; k = AGG_ROL(k, 31) * P1; h = (h ^ k) * P1 + P4; }
    } else h = P5;
    h += len;
    for (; e - p >= 8; p += 8) { uint64_t k = agg_rd64(p) * P2; k = AGG_ROL(k, 31) * P1; h ^= k; h = AGG_ROL(h, 27) * P1 + P4; }
    if (e - p >= 4) { h ^= (uint64_t)agg_rd32(p) * P1; h = AGG_ROL(h, 23) * P2 + P3; p += 4; }
    for (; p < e; p++) { h ^= *p * P5; h = AGG_ROL(h, 11) * P1; }
    h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
    return h;
}

/* abb52c86.decoded: {... "shards":[{"shard_id":..,"shard_size":N,"shard_xhash":"16 hex"},..],"aggregates":[{"aggregate_name":"..",
 * "expect_from_data_version":N,"shards":[i,..]},..],"scenarios":[..]..}. 1 = list ready. */
static int agg_parse(const char *fn) {
    FILE *f = fopen(fn, "rb"); if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = n > 0 && n < (64 << 20) ? malloc((size_t)n + 1) : NULL;
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return 0; }
    fclose(f); b[n] = 0;
    char *s = strstr(b, "\"shards\":[{\"shard_id\""), *a = s ? strstr(s, "\"aggregates\":[") : NULL, *end = a ? strstr(a, "\"scenarios\":[") : NULL;
    if (!end) { free(b); return 0; }
    int cs = 0, ci = 0, cp = 0;
    for (char *p = s; (p = strstr(p, "\"shard_size\":")) && p < a; p += 13) cs++;
    for (char *p = a; p < end; p++) if (*p == ',') ci++;
    for (char *p = a; (p = strstr(p, "\"aggregate_name\":\"")) && p < end; p += 18) cp++;
    AggShard *sh = calloc((size_t)cs + 1, sizeof *sh); uint32_t *ix = calloc((size_t)ci + 1, sizeof *ix); AggPack *pk = calloc((size_t)cp + 1, sizeof *pk);
    int ns = 0, ni = 0, np = 0, ok = sh && ix && pk && cs && cp;
    for (char *p = s; ok && (p = strstr(p, "\"shard_size\":")) && p < a; ) {
        sh[ns].size = (uint32_t)strtoul(p + 13, &p, 10);
        char *h = strstr(p, "\"shard_xhash\":\""); if (!h || h > a) { ok = 0; break; }
        sh[ns++].xh = strtoull(h + 15, &p, 16); }
    for (char *p = a; ok && (p = strstr(p, "\"aggregate_name\":\"")) && p < end; ) {
        p += 18; size_t l = strcspn(p, "\""); AggPack *k = &pk[np];
        char *q = strstr(p, "\"shards\":["); if (l >= sizeof k->name || !q || q > end) { ok = 0; break; }
        memcpy(k->name, p, l); k->first = (uint32_t)ni; q += 10;
        while (*q >= '0' && *q <= '9') { unsigned long i = strtoul(q, &q, 10); if (i >= (unsigned long)ns || ni > ci) { ok = 0; break; }
            ix[ni++] = (uint32_t)i; k->n++; k->size += sh[i].size; if (*q == ',') q++; }
        np++; p = q; }
    free(b);
    if (!ok) { free(sh); free(ix); free(pk); fprintf(stderr, "[cdnagg] %s not understood: packages come from the CDN as a whole\n", fn); return 0; }
    agg_sh = sh; agg_ix = ix; agg_pk = pk; agg_nsh = ns; agg_nix = ni; agg_npk = np;
    fprintf(stderr, "[cdnagg] %d content packages known, %d shards: built from the files the launcher downloaded\n", np, ns);
    return 1;
}
static int agg_ready(void) {
    static int on = -1;
    pthread_mutex_lock(&agg_mu);
    if (on < 0) { const char *e = getenv("WZM_CDN_AGG"); on = !(e && !strcmp(e, "0")); }
    if (on && !agg_npk) agg_parse("abb52c86.decoded");
    int r = on && agg_npk; pthread_mutex_unlock(&agg_mu);
    return r;
}
static const AggPack *agg_find(const char *path) {   /* /wzm/shard_cdn/android/_aggregate/<name>.bb867be4 */
    static const char pre[] = "/wzm/shard_cdn/android/_aggregate/";
    if (strncmp(path, pre, sizeof pre - 1)) return NULL;
    const char *nm = path + sizeof pre - 1, *dot = strchr(nm, '.'); if (!dot || strcmp(dot, ".bb867be4")) return NULL;
    if (!agg_ready()) return NULL;
    for (int i = 0; i < agg_npk; i++) if (strlen(agg_pk[i].name) == (size_t)(dot - nm) && !memcmp(agg_pk[i].name, nm, (size_t)(dot - nm))) return &agg_pk[i];
    return NULL;
}

/* A shard from disk, whole and with the right hash, or 0. where (1100 bytes, may be NULL) gets its file name. */
static int agg_load(const AggShard *s, uint8_t *buf, char *where) {
    static char dir[3][1024];   /* xxhdel: files the installer has cleared out and not deleted yet */
    pthread_mutex_lock(&agg_mu);
    if (!dir[0][0]) { extern const char *rt_host_path(const char *, char *, size_t); snprintf(dir[1], sizeof dir[1], "cdn_cache/parts");
        rt_host_path("/storage/emulated/0/Android/data/com.activision.callofduty.wzm310x/files/shard_cache/xxh64", dir[0], sizeof dir[0]);
        rt_host_path("/storage/emulated/0/Android/data/com.activision.callofduty.wzm310x/files/shard_cache/xxhdel", dir[2], sizeof dir[2]); }
    pthread_mutex_unlock(&agg_mu);
    for (int i = 0; i < 3; i++) {
        char fn[1100]; snprintf(fn, sizeof fn, "%s/%016llx", dir[i], (unsigned long long)s->xh);
        FILE *f = fopen(fn, "rb"); if (!f) continue;
        size_t g = fread(buf, 1, s->size, f); fclose(f);
        if (g == s->size && agg_xxh64(buf, s->size) == s->xh) { if (where) snprintf(where, 1100, "%s", fn); return 1; }
        static int nb = 0; if (nb < 20) { nb++; fprintf(stderr, "[cdnagg] %s is damaged: this part comes from the CDN\n", fn); }
    }
    return 0;
}
/* single files: /wzm/shard_cdn/android/<xx>/<16 hex>.shard -> the same file on disk. 1 = out is its name. */
static int agg_shard_file(const char *path, char *out) {
    static const char pre[] = "/wzm/shard_cdn/android/"; const char *p = path + sizeof pre - 1; char *e;
    if (strncmp(path, pre, sizeof pre - 1) || strlen(p) != 25 || p[2] != '/' || strcmp(p + 19, ".shard") || !agg_ready()) return 0;
    uint64_t xh = strtoull(p + 3, &e, 16); if (e != p + 19) return 0;
    for (int i = 0; i < agg_nsh; i++) if (agg_sh[i].xh == xh) {
        uint8_t *b = malloc((size_t)agg_sh[i].size + 1); int ok = b && agg_load(&agg_sh[i], b, out); free(b); return ok; }
    return 0;
}
static void agg_keep(const AggShard *s, const uint8_t *buf) {
    if (agg_xxh64(buf, s->size) != s->xh) return;
    char fn[128], tmp[160]; snprintf(fn, sizeof fn, "cdn_cache/parts/%016llx", (unsigned long long)s->xh); snprintf(tmp, sizeof tmp, "%s.%lx", fn, (unsigned long)(uintptr_t)pthread_self());
    make_parents(fn);
    FILE *f = fopen(tmp, "wb"); if (!f) return;
    int ok = fwrite(buf, 1, s->size, f) == s->size; if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, fn) != 0) remove(tmp);
}

/* GET bytes from..to of https://host/path; sink gets them as they arrive and returns 0 to stop. Returns the bytes delivered. */
typedef int (*AggSink)(void *, const uint8_t *, size_t);
#ifdef _WIN32
static long long agg_range(const char *host, const char *path, long long from, long long to, AggSink sink, void *ud) {
    static HINTERNET ses; long long got = 0, want = to - from + 1;
    pthread_mutex_lock(&agg_mu);
    if (!ses) { ses = WinHttpOpen(L"Dalvik/2.1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (ses) WinHttpSetTimeouts(ses, 8000, 8000, 10000, 15000); }
    pthread_mutex_unlock(&agg_mu);
    wchar_t wh[256], wp[1100], rg[96];
    if (!ses || !MultiByteToWideChar(CP_UTF8, 0, host, -1, wh, 256) || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 1100)) return 0;
    _snwprintf(rg, 96, L"Range: bytes=%lld-%lld", from, to); rg[95] = 0;
    HINTERNET c = WinHttpConnect(ses, wh, INTERNET_DEFAULT_HTTPS_PORT, 0), r = c ? WinHttpOpenRequest(c, L"GET", wp, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : NULL;
    if (r && WinHttpSendRequest(r, rg, (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, NULL)) {
        DWORD code = 0, len = sizeof code;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
        if (code == 206) { uint8_t b[16384]; DWORD g = 0;
            for (;;) { DWORD m = want - got < (long long)sizeof b ? (DWORD)(want - got) : (DWORD)sizeof b;
                if (!m) break;
                if (!WinHttpReadData(r, b, m, &g)) { cdn_why_set(host, path, "cut off, Windows error", (long)GetLastError()); break; }
                if (!g) break;
                got += g; if (!sink(ud, b, g)) break; }
        } else cdn_why_set(host, path, "HTTP", (long)code);
    } else cdn_why_set(host, path, "no connection, Windows error", (long)GetLastError());
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    return got;
}
#else
static long long agg_range(const char *host, const char *path, long long from, long long to, AggSink sink, void *ud) {
    char exe[512]; int t = cdn_fill_tool(exe, sizeof exe); if (!t) { cdn_why_set(host, path, "neither curl nor wget is installed", 0); return 0; }
    char url[1400], rg[64], hd[96]; long long got = 0, want = to - from + 1; int p[2];
    snprintf(url, sizeof url, "https://%s%s", host, path); snprintf(rg, sizeof rg, "%lld-%lld", from, to); snprintf(hd, sizeof hd, "--header=Range: bytes=%s", rg);
    char *cu[] = { "curl", "-sS", "--fail", "--connect-timeout", "10", "--speed-limit", "1", "--speed-time", "15", "-N", "-A", "Dalvik/2.1.0", "-r", rg, url, NULL };
    char *wg[] = { "wget", "-q", "-T", "15", "-t", "1", "-U", "Dalvik/2.1.0", hd, "-O", "-", url, NULL };
    if (pipe(p)) return 0;
    fcntl(p[0], F_SETFD, FD_CLOEXEC); fcntl(p[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid; int rc = posix_spawn(&pid, exe, &fa, NULL, t == 1 ? cu : wg, environ);
    posix_spawn_file_actions_destroy(&fa); close(p[1]);
    if (rc) { close(p[0]); return 0; }
    uint8_t b[16384];
    while (got < want) { ssize_t g = read(p[0], b, want - got < (long long)sizeof b ? (size_t)(want - got) : sizeof b);
        if (g < 0 && errno == EINTR) continue;
        if (g <= 0) break;
        got += g; if (!sink(ud, b, (size_t)g)) break; }
    close(p[0]);
    int st = 0; while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) { st = 0; break; }
    if (got < want && WIFEXITED(st) && WEXITSTATUS(st)) cdn_why_set(host, path, "curl / wget exit code", WEXITSTATUS(st));
    return got;
}
#endif

/* The run of missing shards k..: pass the wanted bytes on to the game, put every whole shard aside. */
typedef struct { const AggPack *p; uint32_t k; long long off, from, to; uint8_t *buf; size_t have; int whole; AggSink out; void *ud; int dead; } AggRun;
static int agg_run_sink(void *v, const uint8_t *b, size_t n) {
    AggRun *r = v;
    if (!r->out(r->ud, b, n)) { r->dead = 1; return 0; }
    while (n) {   /* r->off = start of shard k in the package, r->have = bytes of it seen so far */
        const AggShard *s = &agg_sh[agg_ix[r->p->first + r->k]]; size_t w = s->size - r->have; if (w > n) w = n;
        if (r->whole) memcpy(r->buf + r->have, b, w);
        r->have += w; b += w; n -= w;
        if (r->have == s->size) { if (r->whole) agg_keep(s, r->buf); r->off += s->size; r->k++; r->have = 0; r->whole = 1; }
    }
    return 1;
}
/* Bytes from..to of a package to out. 1 = all sent, 0 = the game's connection must be closed (it asks again). */
static int agg_send(const AggPack *p, const char *host, const char *path, long long from, long long to, AggSink out, void *ud, long long *net) {
    uint32_t big = 0; for (uint32_t k = 0; k < p->n; k++) if (agg_sh[agg_ix[p->first + k]].size > big) big = agg_sh[agg_ix[p->first + k]].size;
    uint8_t *buf = malloc((size_t)big + 1); if (!buf) return 0;
    long long off = 0; uint32_t k = 0; int ok = 1; *net = 0;
    while (ok && k < p->n && off <= to) {
        const AggShard *s = &agg_sh[agg_ix[p->first + k]]; long long e = off + s->size - 1;
        if (e < from || !s->size) { off += s->size; k++; continue; }
        long long a = from > off ? from : off, z = to < e ? to : e;
        if (agg_load(s, buf, NULL)) { ok = out(ud, buf + (a - off), (size_t)(z - a + 1)); off += s->size; k++; continue; }
        /* missing: ask for it and for the missing ones right behind it in one go */
        uint32_t m = k + 1; long long re = e;
        while (m < p->n && re < to) { const AggShard *t = &agg_sh[agg_ix[p->first + m]]; uint8_t *tb = malloc((size_t)t->size + 1); int have = tb && agg_load(t, tb, NULL); free(tb);
            if (have) break;
            re += t->size; m++; }
        if (re > to) re = to;
        AggRun r = { p, k, off, a, re, buf, (size_t)(a - off), a == off, out, ud, 0 };
        long long at = a; int tries = 0;
        if (!cdn_fill_on()) { ok = 0; break; }
        while (at <= re) {
            long long g = agg_range(host, path, at, re, agg_run_sink, &r); at += g; *net += g;
            if (r.dead) { ok = 0; break; }
            if (at > re) break;
            if (g) tries = 0; else if (++tries >= 8) { ok = 0; break; }
            Sleep(g ? 500 : 2000);
        }
        off = r.off; k = r.k;   /* the shard the range ends in is not counted: nothing is wanted behind it */
        if (at > to) break;
    }
    free(buf);
    return ok;
}
