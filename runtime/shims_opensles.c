/* shims_opensles.c - Real OpenSL ES -> Windows waveOut PCM audio shim for SAOUB (Cricket Audio).
 * Implements SLObjectItf, SLEngineItf, SLPlayItf, SLVolumeItf, and SLAndroidSimpleBufferQueueItf
 * with real guest callback invocation so Cricket Audio mixes and outputs PCM sound on Windows!
 */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif

extern uint64_t rt_register_thunk(const char *name, void (*fn)(Ctx *));
extern Ctx *rt_new_thread_ctx(void);

#define SL_RESULT_SUCCESS 0
#define SL_PLAYSTATE_STOPPED 1
#define SL_PLAYSTATE_PAUSED  2
#define SL_PLAYSTATE_PLAYING 3

/* ---- Guest-visible COM-style vtables (each entry is a guest-callable thunk address) ---- */
static uint64_t vt_object[12];
static uint64_t vt_engine[16];
static uint64_t vt_play[12];
static uint64_t vt_volume[12];
static uint64_t vt_sbq[8];

#define SL_NUM_HDRS   8
#define SL_BLK_BYTES  3528   /* 882 stereo 16-bit frames @ 44.1 kHz = exact 20 ms */
#define SL_TARGET_Q   4      /* Keep 4 x 20ms = 80ms continuously queued in waveOut */
#define SL_RING_CAP   65536  /* ~371 ms PCM ring buffer (handles 28800 B startup burst) */

typedef struct SLObj {
    uint64_t vtbl;          /* pointer to vt_object (guest reads **obj) */
    int type;               /* 1=engine, 2=outmix, 3=player */
    uint64_t itf_engine;
    uint64_t itf_play;
    uint64_t itf_volume;
    uint64_t itf_sbq;
    /* Audio player state */
    int play_state;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits;
    uint64_t cb_fn;         /* guest slAndroidSimpleBufferQueueCallback */
    uint64_t cb_ctx;
    int running;
#ifdef _WIN32
    HWAVEOUT hwo;
    CRITICAL_SECTION cs;
    HANDLE ev_done;
    HANDLE th;
    WAVEHDR hdrs[SL_NUM_HDRS];
    char hdr_buf[SL_NUM_HDRS][SL_BLK_BYTES];
    int hdr_used[SL_NUM_HDRS];
    int n_queued;
    uint8_t ring[SL_RING_CAP];
    uint32_t ring_r;
    uint32_t ring_w;
    uint32_t ring_len;
#endif
} SLObj;

/* Small wrapper objects whose first qword is the interface vtable pointer */
typedef struct SLItfWrap {
    uint64_t vtbl;
    SLObj *owner;
} SLItfWrap;

static SLObj *g_player = NULL;
static int g_master_vol = 100;
static int g_master_muted = 0;

void saoub_audio_set_master_volume(int percent, int muted) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    g_master_vol = percent;
    g_master_muted = muted ? 1 : 0;
#ifdef _WIN32
    if (g_player && g_player->hwo) {
        DWORD v = g_master_muted ? 0 : (DWORD)((g_master_vol * 0xFFFF) / 100);
        waveOutSetVolume(g_player->hwo, (v & 0xFFFF) | ((v & 0xFFFF) << 16));
    }
#endif
}

#ifdef _WIN32
static void CALLBACK wave_cb(HWAVEOUT hwo, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR p2) {
    (void)hwo; (void)p1; (void)p2;
    SLObj *o = (SLObj *)inst;
    if (msg == WOM_DONE && o && o->ev_done) {
        SetEvent(o->ev_done);
    }
}

static void sl_ring_push(SLObj *o, const uint8_t *data, uint32_t sz) {
    if (!o || !data || !sz) return;
    if (sz > SL_RING_CAP) {
        data += (sz - SL_RING_CAP);
        sz = SL_RING_CAP;
    }
    uint32_t free_sp = SL_RING_CAP - o->ring_len;
    if (sz > free_sp) {
        uint32_t drop = sz - free_sp;
        o->ring_r = (o->ring_r + drop) % SL_RING_CAP;
        o->ring_len -= drop;
    }
    uint32_t first = SL_RING_CAP - o->ring_w;
    if (first > sz) first = sz;
    memcpy(o->ring + o->ring_w, data, first);
    if (sz > first) memcpy(o->ring, data + first, sz - first);
    o->ring_w = (o->ring_w + sz) % SL_RING_CAP;
    o->ring_len += sz;
}

static uint32_t sl_ring_pop(SLObj *o, uint8_t *out, uint32_t want) {
    if (!o || !out || !want || o->ring_len == 0) return 0;
    if (want > o->ring_len) want = o->ring_len;
    uint32_t first = SL_RING_CAP - o->ring_r;
    if (first > want) first = want;
    memcpy(out, o->ring + o->ring_r, first);
    if (want > first) memcpy(out + first, o->ring, want - first);
    o->ring_r = (o->ring_r + want) % SL_RING_CAP;
    o->ring_len -= want;
    return want;
}

static DWORD WINAPI sl_audio_thread(LPVOID param) {
    SLObj *o = (SLObj *)param;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    Ctx *c = rt_new_thread_ctx();
    static int cb_cnt = 0;
    while (o->running) {
        WaitForSingleObject(o->ev_done, 10);
        if (!o->running) break;

        /* 1. Reclaim any completed waveOut blocks */
        EnterCriticalSection(&o->cs);
        for (int i = 0; i < SL_NUM_HDRS; i++) {
            if (o->hdr_used[i] && (o->hdrs[i].dwFlags & WHDR_DONE)) {
                waveOutUnprepareHeader(o->hwo, &o->hdrs[i], sizeof(WAVEHDR));
                o->hdr_used[i] = 0;
                if (o->n_queued > 0) o->n_queued--;
            }
        }
        int playing = (o->play_state == SL_PLAYSTATE_PLAYING && o->hwo != NULL);
        uint64_t cb = o->cb_fn, ctx = o->cb_ctx, sbq = o->itf_sbq;
        LeaveCriticalSection(&o->cs);

        if (!playing || !cb) continue;

        /* 2. Keep SL_TARGET_Q (4 x 20ms = 80ms) continuously queued in waveOut! */
        for (int pump = 0; pump < 8 && o->running; pump++) {
            EnterCriticalSection(&o->cs);
            int q = o->n_queued;
            uint32_t avail = o->ring_len;
            int need_more = (q < SL_TARGET_Q && avail < SL_BLK_BYTES);
            LeaveCriticalSection(&o->cs);

            if (q >= SL_TARGET_Q) break;

            if (need_more) {
                cb_cnt++;
                if (cb_cnt <= 3) fprintf(stderr, "[opensles] firing audio callback #%d (cb=%#llx)\n", cb_cnt, (unsigned long long)cb);
                c->x[0] = sbq;
                c->x[1] = ctx;
                c->x[30] = 0;
                rt_call(c, cb);
            }

            EnterCriticalSection(&o->cs);
            if (o->n_queued < SL_TARGET_Q && o->ring_len >= SL_BLK_BYTES) {
                int slot = -1;
                for (int i = 0; i < SL_NUM_HDRS; i++) if (!o->hdr_used[i]) { slot = i; break; }
                if (slot >= 0) {
                    sl_ring_pop(o, (uint8_t *)o->hdr_buf[slot], SL_BLK_BYTES);
                    memset(&o->hdrs[slot], 0, sizeof(WAVEHDR));
                    o->hdrs[slot].lpData = o->hdr_buf[slot];
                    o->hdrs[slot].dwBufferLength = SL_BLK_BYTES;
                    MMRESULT m1 = waveOutPrepareHeader(o->hwo, &o->hdrs[slot], sizeof(WAVEHDR));
                    MMRESULT m2 = waveOutWrite(o->hwo, &o->hdrs[slot], sizeof(WAVEHDR));
                    if (m1 == MMSYSERR_NOERROR && m2 == MMSYSERR_NOERROR) {
                        o->hdr_used[slot] = 1;
                        o->n_queued++;
                    }
                }
            }
            LeaveCriticalSection(&o->cs);
        }
    }
    return 0;
}
#endif

static int is_iid(uint64_t iid_ptr, uint32_t d1) {
    if (!iid_ptr) return 0;
    uint32_t v = ld32(iid_ptr);
    return v == d1;
}

/* ---- SLObjectItf methods ---- */
static void sl_Obj_Realize(Ctx *c) { (void)c; c->x[0] = SL_RESULT_SUCCESS; }
static void sl_Obj_Resume(Ctx *c)  { (void)c; c->x[0] = SL_RESULT_SUCCESS; }
static void sl_Obj_GetState(Ctx *c){ if (c->x[1]) st32(c->x[1], 2 /* REALIZED */); c->x[0] = SL_RESULT_SUCCESS; }
static void sl_Obj_GetInterface(Ctx *c) {
    SLObj *o = (SLObj *)(uintptr_t)c->x[0];
    uint64_t iid = c->x[1], out = c->x[2];
    if (!o || !out) { c->x[0] = 2; return; }
    if (is_iid(iid, 0x8d97c260))      st64(out, o->itf_engine);
    else if (is_iid(iid, 0xef0bd9c0)) st64(out, o->itf_play);
    else if (is_iid(iid, 0x09e8ede0)) st64(out, o->itf_volume);
    else if (is_iid(iid, 0x198e4940)) st64(out, o->itf_sbq);
    else st64(out, o->itf_play ? o->itf_play : o->itf_engine);
    c->x[0] = SL_RESULT_SUCCESS;
}
static void sl_Obj_Destroy(Ctx *c) {
    SLObj *o = (SLObj *)(uintptr_t)c->x[0];
    if (o && o->type == 3) {
        o->running = 0;
#ifdef _WIN32
        if (o->ev_done) SetEvent(o->ev_done);
        if (o->th) { WaitForSingleObject(o->th, 500); CloseHandle(o->th); o->th = NULL; }
        if (o->hwo) { waveOutReset(o->hwo); waveOutClose(o->hwo); o->hwo = NULL; }
#endif
    }
    c->x[0] = SL_RESULT_SUCCESS;
}
static void sl_Obj_StubOK(Ctx *c) { c->x[0] = SL_RESULT_SUCCESS; }

/* ---- SLEngineItf methods ---- */
static SLObj *alloc_obj(int type) {
    SLObj *o = (SLObj *)calloc(1, sizeof *o);
    o->vtbl = (uint64_t)(uintptr_t)vt_object;
    o->type = type;
    if (type == 1) {
        SLItfWrap *w = (SLItfWrap *)calloc(1, sizeof *w);
        w->vtbl = (uint64_t)(uintptr_t)vt_engine; w->owner = o;
        o->itf_engine = (uint64_t)(uintptr_t)w;
    } else if (type == 3) {
        SLItfWrap *wp = (SLItfWrap *)calloc(1, sizeof *wp); wp->vtbl = (uint64_t)(uintptr_t)vt_play;   wp->owner = o; o->itf_play   = (uint64_t)(uintptr_t)wp;
        SLItfWrap *wv = (SLItfWrap *)calloc(1, sizeof *wv); wv->vtbl = (uint64_t)(uintptr_t)vt_volume; wv->owner = o; o->itf_volume = (uint64_t)(uintptr_t)wv;
        SLItfWrap *wq = (SLItfWrap *)calloc(1, sizeof *wq); wq->vtbl = (uint64_t)(uintptr_t)vt_sbq;    wq->owner = o; o->itf_sbq    = (uint64_t)(uintptr_t)wq;
        o->sample_rate = 44100; o->channels = 2; o->bits = 16;
    }
    return o;
}

static void sl_Eng_CreateOutputMix(Ctx *c) {
    if (c->x[1]) st64(c->x[1], (uint64_t)(uintptr_t)alloc_obj(2));
    c->x[0] = SL_RESULT_SUCCESS;
}

static void sl_Eng_CreateAudioPlayer(Ctx *c) {
    /* (self, *pPlayer, *pAudioSrc, *pAudioSnk, numInterfaces, pInterfaceIds, pInterfaceRequired) */
    SLObj *o = alloc_obj(3);
    /* Parse SLDataFormat_PCM from pAudioSrc->pFormat (offset 8 in SLDataSource) */
    uint64_t src = c->x[2];
    if (src) {
        uint64_t fmt = ld64(src + 8);
        if (fmt && ld32(fmt) == 2 /* SL_DATAFORMAT_PCM */) {
            uint32_t ch = ld32(fmt + 4);
            uint32_t sr_mhz = ld32(fmt + 8);
            uint32_t bits = ld32(fmt + 12);
            if (ch >= 1 && ch <= 2) o->channels = (uint16_t)ch;
            if (sr_mhz >= 8000000 && sr_mhz <= 96000000) o->sample_rate = sr_mhz / 1000;
            if (bits == 8 || bits == 16) o->bits = (uint16_t)bits;
        }
    }
#ifdef _WIN32
    InitializeCriticalSection(&o->cs);
    o->ev_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    WAVEFORMATEX wf;
    memset(&wf, 0, sizeof wf);
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = o->channels;
    wf.nSamplesPerSec = o->sample_rate;
    wf.wBitsPerSample = o->bits;
    wf.nBlockAlign = (WORD)(wf.nChannels * (wf.wBitsPerSample / 8));
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    MMRESULT mr = waveOutOpen(&o->hwo, WAVE_MAPPER, &wf, (DWORD_PTR)wave_cb, (DWORD_PTR)o, CALLBACK_FUNCTION);
    if (mr != MMSYSERR_NOERROR) {
        fprintf(stderr, "[opensles] waveOutOpen failed (%u), running silent\n", (unsigned)mr);
        o->hwo = NULL;
    } else {
        waveOutPause(o->hwo); /* Stay paused until SetPlayState(SL_PLAYSTATE_PLAYING)! */
        fprintf(stderr, "[opensles] AudioPlayer ready: %u Hz, %u ch, %u-bit PCM\n", o->sample_rate, o->channels, o->bits);
    }
    o->running = 1;
    o->th = CreateThread(NULL, 0, sl_audio_thread, o, 0, NULL);
#endif
    g_player = o;
    if (c->x[1]) st64(c->x[1], (uint64_t)(uintptr_t)o);
    c->x[0] = SL_RESULT_SUCCESS;
}

/* ---- SLPlayItf ---- */
static void sl_Play_SetPlayState(Ctx *c) {
    SLItfWrap *w = (SLItfWrap *)(uintptr_t)c->x[0];
    if (w && w->owner) {
        w->owner->play_state = (int)c->x[1];
        fprintf(stderr, "[opensles] SetPlayState(%d)\n", w->owner->play_state);
#ifdef _WIN32
        if (w->owner->hwo) {
            if (w->owner->play_state == SL_PLAYSTATE_PLAYING) waveOutRestart(w->owner->hwo);
            else if (w->owner->play_state == SL_PLAYSTATE_PAUSED) waveOutPause(w->owner->hwo);
            else if (w->owner->play_state == SL_PLAYSTATE_STOPPED) waveOutReset(w->owner->hwo);
        }
#endif
    }
    c->x[0] = SL_RESULT_SUCCESS;
}
static void sl_Play_GetPlayState(Ctx *c) {
    SLItfWrap *w = (SLItfWrap *)(uintptr_t)c->x[0];
    if (c->x[1]) st32(c->x[1], (w && w->owner) ? (uint32_t)w->owner->play_state : SL_PLAYSTATE_STOPPED);
    c->x[0] = SL_RESULT_SUCCESS;
}

/* ---- SLAndroidSimpleBufferQueueItf ---- */
static void sl_SBQ_Enqueue(Ctx *c) {
    SLItfWrap *w = (SLItfWrap *)(uintptr_t)c->x[0];
    const void *buf = (const void *)(uintptr_t)c->x[1];
    uint32_t sz = (uint32_t)c->x[2];
    if (!w || !w->owner || !buf || !sz) { c->x[0] = SL_RESULT_SUCCESS; return; }
    SLObj *o = w->owner;
    static int enq_cnt = 0;
    static int win_peak = 0;
    static int first_sound = 0;
    enq_cnt++;
    {
        const int16_t *pcm = (const int16_t *)buf;
        int peak = 0;
        for (uint32_t k = 0; k < sz / 2; k++) { int v = pcm[k] < 0 ? -pcm[k] : pcm[k]; if (v > peak) peak = v; }
        if (peak > win_peak) win_peak = peak;
        if (peak > 0 && !first_sound) {
            first_sound = 1;
            fprintf(stderr, "[opensles] FIRST SOUND! Enqueue #%d sz=%u peak=%d\n", enq_cnt, sz, peak);
        }
        if (enq_cnt <= 3 || enq_cnt % 200 == 0) {
            fprintf(stderr, "[opensles] Enqueue #%d sz=%u peak=%d win_peak=%d hwo=%p\n", enq_cnt, sz, peak, win_peak, (void *)o->hwo);
            win_peak = 0;
        }
    }
#ifdef _WIN32
    if (o->hwo) {
        EnterCriticalSection(&o->cs);
        sl_ring_push(o, (const uint8_t *)buf, sz);
        /* Immediately submit full 20ms blocks if queue is below target depth */
        while (o->play_state == SL_PLAYSTATE_PLAYING && o->n_queued < SL_TARGET_Q && o->ring_len >= SL_BLK_BYTES) {
            int slot = -1;
            for (int i = 0; i < SL_NUM_HDRS; i++) if (!o->hdr_used[i]) { slot = i; break; }
            if (slot < 0) break;
            sl_ring_pop(o, (uint8_t *)o->hdr_buf[slot], SL_BLK_BYTES);
            memset(&o->hdrs[slot], 0, sizeof(WAVEHDR));
            o->hdrs[slot].lpData = o->hdr_buf[slot];
            o->hdrs[slot].dwBufferLength = SL_BLK_BYTES;
            MMRESULT m1 = waveOutPrepareHeader(o->hwo, &o->hdrs[slot], sizeof(WAVEHDR));
            MMRESULT m2 = waveOutWrite(o->hwo, &o->hdrs[slot], sizeof(WAVEHDR));
            if (enq_cnt <= 3) fprintf(stderr, "[opensles]   waveOut prep=%u write=%u (q=%d)\n", (unsigned)m1, (unsigned)m2, o->n_queued + 1);
            if (m1 == MMSYSERR_NOERROR && m2 == MMSYSERR_NOERROR) {
                o->hdr_used[slot] = 1;
                o->n_queued++;
            } else {
                break;
            }
        }
        LeaveCriticalSection(&o->cs);
    }
#endif
    c->x[0] = SL_RESULT_SUCCESS;
}
static void sl_SBQ_Clear(Ctx *c) {
    SLItfWrap *w = (SLItfWrap *)(uintptr_t)c->x[0];
#ifdef _WIN32
    if (w && w->owner) {
        SLObj *o = w->owner;
        if (o->hwo) waveOutReset(o->hwo);
        EnterCriticalSection(&o->cs);
        for (int i = 0; i < SL_NUM_HDRS; i++) {
            if (o->hdr_used[i] && o->hwo) {
                waveOutUnprepareHeader(o->hwo, &o->hdrs[i], sizeof(WAVEHDR));
            }
            o->hdr_used[i] = 0;
        }
        o->n_queued = 0;
        o->ring_r = o->ring_w = o->ring_len = 0;
        LeaveCriticalSection(&o->cs);
    }
#endif
    c->x[0] = SL_RESULT_SUCCESS;
}
static void sl_SBQ_GetState(Ctx *c) {
    SLItfWrap *w = (SLItfWrap *)(uintptr_t)c->x[0];
    if (c->x[1]) {
        st32(c->x[1], (w && w->owner) ? (uint32_t)w->owner->n_queued : 0);
        st32(c->x[1] + 4, 0);
    }
    c->x[0] = SL_RESULT_SUCCESS;
}
static void sl_SBQ_RegisterCallback(Ctx *c) {
    SLItfWrap *w = (SLItfWrap *)(uintptr_t)c->x[0];
    if (w && w->owner) {
        w->owner->cb_fn = c->x[1];
        w->owner->cb_ctx = c->x[2];
        fprintf(stderr, "[opensles] RegisterCallback fn=%#llx ctx=%#llx\n",
                (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
    }
    c->x[0] = SL_RESULT_SUCCESS;
}

static void init_vtables(void) {
    static int inited = 0;
    if (inited) return;
    inited = 1;
    uint64_t ok = rt_register_thunk("sl_StubOK", sl_Obj_StubOK);
    for (int i = 0; i < 12; i++) { vt_object[i] = ok; vt_play[i] = ok; vt_volume[i] = ok; }
    for (int i = 0; i < 16; i++) vt_engine[i] = ok;
    for (int i = 0; i < 8;  i++) vt_sbq[i] = ok;

    vt_object[0] = rt_register_thunk("SLObj.Realize", sl_Obj_Realize);
    vt_object[1] = rt_register_thunk("SLObj.Resume", sl_Obj_Resume);
    vt_object[2] = rt_register_thunk("SLObj.GetState", sl_Obj_GetState);
    vt_object[3] = rt_register_thunk("SLObj.GetInterface", sl_Obj_GetInterface);
    vt_object[7] = rt_register_thunk("SLObj.Destroy", sl_Obj_Destroy);

    vt_engine[2] = rt_register_thunk("SLEng.CreateAudioPlayer", sl_Eng_CreateAudioPlayer);
    vt_engine[7] = rt_register_thunk("SLEng.CreateOutputMix", sl_Eng_CreateOutputMix);

    vt_play[0]   = rt_register_thunk("SLPlay.SetPlayState", sl_Play_SetPlayState);
    vt_play[1]   = rt_register_thunk("SLPlay.GetPlayState", sl_Play_GetPlayState);

    vt_sbq[0]    = rt_register_thunk("SLSBQ.Enqueue", sl_SBQ_Enqueue);
    vt_sbq[1]    = rt_register_thunk("SLSBQ.Clear", sl_SBQ_Clear);
    vt_sbq[2]    = rt_register_thunk("SLSBQ.GetState", sl_SBQ_GetState);
    vt_sbq[3]    = rt_register_thunk("SLSBQ.RegisterCallback", sl_SBQ_RegisterCallback);
}

void imp_slCreateEngine(Ctx *c) {
    init_vtables();
    SLObj *eng = alloc_obj(1);
    if (c->x[0]) st64(c->x[0], (uint64_t)(uintptr_t)eng);
    fprintf(stderr, "[opensles] slCreateEngine() -> OK (Windows waveOut backend)\n");
    c->x[0] = SL_RESULT_SUCCESS;
}

/* ---- OpenSL ES dlsym resolver (SL_IID_* are pointers to SLInterfaceID pointers) ---- */
static const uint32_t g_guid_null[4]   = { 0x00000000, 0, 0, 0 };
static const uint32_t g_guid_engine[4] = { 0x8d97c260, 0, 0, 0 };
static const uint32_t g_guid_play[4]   = { 0xef0bd9c0, 0, 0, 0 };
static const uint32_t g_guid_volume[4] = { 0x09e8ede0, 0, 0, 0 };
static const uint32_t g_guid_sbq[4]    = { 0x198e4940, 0, 0, 0 };
static const uint32_t g_guid_other[4]  = { 0x12345678, 0, 0, 0 };

static const void *g_iid_null   = g_guid_null;
static const void *g_iid_engine = g_guid_engine;
static const void *g_iid_play   = g_guid_play;
static const void *g_iid_volume = g_guid_volume;
static const void *g_iid_sbq    = g_guid_sbq;
static const void *g_iid_other  = g_guid_other;

uint64_t saoub_opensles_dlsym(const char *s) {
    if (!s) return 0;
    if (!strcmp(s, "slCreateEngine")) return rt_register_thunk("slCreateEngine", imp_slCreateEngine);
    if (!strcmp(s, "SL_IID_NULL"))    return (uint64_t)(uintptr_t)&g_iid_null;
    if (!strcmp(s, "SL_IID_ENGINE"))  return (uint64_t)(uintptr_t)&g_iid_engine;
    if (!strcmp(s, "SL_IID_PLAY"))    return (uint64_t)(uintptr_t)&g_iid_play;
    if (!strcmp(s, "SL_IID_VOLUME"))  return (uint64_t)(uintptr_t)&g_iid_volume;
    if (!strcmp(s, "SL_IID_ANDROIDSIMPLEBUFFERQUEUE") || !strcmp(s, "SL_IID_BUFFERQUEUE"))
        return (uint64_t)(uintptr_t)&g_iid_sbq;
    if (!strncmp(s, "SL_IID_", 7))    return (uint64_t)(uintptr_t)&g_iid_other;
    return 0;
}
