/* saoub_video.c - Native Windows Media Foundation MP4 video player for Cocos2dxVideoHelper.
 * Decodes in-game MP4 videos (Title Screen, Opening, Gacha Elevator & Cut-ins) via
 * hardware-accelerated IMFSourceReader and renders them as an ANGLE GLES 2.0 overlay.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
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
#define GL_FALSE                0
#define GL_BLEND                0x0BE2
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

static void *vid_gl_proc(const char *name) {
#ifdef _WIN32
    static HMODULE gles = NULL;
    if (!gles) gles = GetModuleHandleA("libGLESv2.dll");
    return gles ? (void *)GetProcAddress(gles, name) : NULL;
#else
    (void)name; return NULL;
#endif
}

#define MAX_VIDEOS 32
#define MAX_VID_EV 32

typedef struct {
    int used;
    int id;
    char path[1024];
    int is_temp_file;
    int loop;
    int is_to_back;
    int visible;
    int playing;
    int stop_req;
    int paused;
    int has_rect;
    int rect_x, rect_y, rect_w, rect_h;
    int fullscreen;
    int fallback_frames; /* >0 if MF failed to open -> delayed PLAYING/COMPLETED fallback */
#ifdef _WIN32
    HANDLE thread;
    CRITICAL_SECTION cs;
#endif
    uint8_t *frame_buf;
    int frame_w;
    int frame_h;
    uint32_t frame_seq;
} VidSlot;

static VidSlot g_vids[MAX_VIDEOS];
static int g_vid_next_id = 1;
static int g_active_vid_id = 0;

/* Event queue for nativeExecuteVideoCallback(index, event): 0=PLAYING, 1=PAUSED, 2=STOPPED, 3=COMPLETED */
static struct { int idx; int ev; } g_ev_q[MAX_VID_EV];
static int g_ev_head = 0, g_ev_tail = 0;
#ifdef _WIN32
static CRITICAL_SECTION g_ev_cs;
static int g_ev_cs_init = 0;
static int g_mf_init = 0;
#endif

static void ev_init_once(void) {
#ifdef _WIN32
    if (!g_ev_cs_init) {
        InitializeCriticalSection(&g_ev_cs);
        g_ev_cs_init = 1;
    }
#endif
}

static void push_vid_event(int idx, int ev) {
    ev_init_once();
#ifdef _WIN32
    EnterCriticalSection(&g_ev_cs);
#endif
    int next = (g_ev_tail + 1) % MAX_VID_EV;
    if (next != g_ev_head) {
        g_ev_q[g_ev_tail].idx = idx;
        g_ev_q[g_ev_tail].ev = ev;
        g_ev_tail = next;
    }
#ifdef _WIN32
    LeaveCriticalSection(&g_ev_cs);
#endif
}

int saoub_video_poll_event(int *out_idx, int *out_ev) {
    ev_init_once();
    /* Tick any fallback timers */
    for (int i = 0; i < MAX_VIDEOS; i++) {
        if (g_vids[i].used && g_vids[i].fallback_frames > 0) {
            g_vids[i].fallback_frames--;
            if (g_vids[i].fallback_frames == 14) {
                push_vid_event(g_vids[i].id, 0); /* PLAYING */
            } else if (g_vids[i].fallback_frames == 0) {
                g_vids[i].playing = 0;
                push_vid_event(g_vids[i].id, 3); /* COMPLETED */
            }
        }
    }
    int got = 0;
#ifdef _WIN32
    EnterCriticalSection(&g_ev_cs);
#endif
    if (g_ev_head != g_ev_tail) {
        *out_idx = g_ev_q[g_ev_head].idx;
        *out_ev = g_ev_q[g_ev_head].ev;
        g_ev_head = (g_ev_head + 1) % MAX_VID_EV;
        got = 1;
    }
#ifdef _WIN32
    LeaveCriticalSection(&g_ev_cs);
#endif
    return got;
}

static VidSlot *find_vid(int id) {
    for (int i = 0; i < MAX_VIDEOS; i++) {
        if (g_vids[i].used && g_vids[i].id == id) return &g_vids[i];
    }
    return NULL;
}

static void resolve_android_path(const char *url, char *out, size_t cap) {
    out[0] = '\0';
    if (!url || !url[0]) return;
    if (url[0] == '/' && strncmp(url, "/data/", 6) == 0) {
        const char *wroot = getenv("WZM_ROOT");
        if (wroot && wroot[0]) {
            snprintf(out, cap, "%s%s", wroot, url);
            for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
            return;
        }
    }
    snprintf(out, cap, "%s", url);
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
}

#ifdef _WIN32
static DWORD WINAPI vid_decode_thread(LPVOID param) {
    VidSlot *v = (VidSlot *)param;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (!g_mf_init) {
        if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) g_mf_init = 1;
    }

    wchar_t wpath[1024];
    MultiByteToWideChar(CP_UTF8, 0, v->path, -1, wpath, 1024);

    IMFAttributes *attrs = NULL;
    IMFSourceReader *reader = NULL;
    MFCreateAttributes(&attrs, 2);
    if (attrs) {
        IMFAttributes_SetUINT32(attrs, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }
    HRESULT hr = MFCreateSourceReaderFromURL(wpath, attrs, &reader);
    if (attrs) IMFAttributes_Release(attrs);

    if (FAILED(hr) || !reader || v->stop_req) {
        if (reader) IMFSourceReader_Release(reader);
        if (!v->stop_req) {
            fprintf(stderr, "[video] MF failed to open '%s' (hr=0x%08lx) -> fallback\n", v->path, (unsigned long)hr);
            v->fallback_frames = 16;
        }
        CoUninitialize();
        return 0;
    }

    IMFMediaType *outType = NULL;
    MFCreateMediaType(&outType);
    IMFMediaType_SetGUID(outType, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(outType, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    hr = IMFSourceReader_SetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, outType);
    IMFMediaType_Release(outType);

    if (FAILED(hr)) {
        fprintf(stderr, "[video] MF SetCurrentMediaType RGB32 failed (hr=0x%08lx) -> fallback\n", (unsigned long)hr);
        IMFSourceReader_Release(reader);
        v->fallback_frames = 16;
        CoUninitialize();
        return 0;
    }

    IMFMediaType *curType = NULL;
    UINT32 vw = 0, vh = 0;
    UINT32 fps_num = 30, fps_den = 1;
    if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType)) && curType) {
        UINT64 packed = 0;
        if (SUCCEEDED(IMFMediaType_GetUINT64(curType, &MF_MT_FRAME_SIZE, &packed))) {
            vw = (UINT32)(packed >> 32);
            vh = (UINT32)(packed & 0xFFFFFFFFu);
        }
        if (SUCCEEDED(IMFMediaType_GetUINT64(curType, &MF_MT_FRAME_RATE, &packed))) {
            fps_num = (UINT32)(packed >> 32);
            fps_den = (UINT32)(packed & 0xFFFFFFFFu);
        }
        IMFMediaType_Release(curType);
    }
    if (vw == 0 || vh == 0) { vw = 1280; vh = 720; }
    double frame_ms = (fps_num > 0 && fps_den > 0) ? (1000.0 * (double)fps_den / (double)fps_num) : 33.33;
    if (frame_ms < 10.0) frame_ms = 16.67;
    if (frame_ms > 100.0) frame_ms = 33.33;

    fprintf(stderr, "[video] Playing #%d '%s' (%ux%u @ %.1f fps, loop=%d)\n",
            v->id, v->path, (unsigned)vw, (unsigned)vh, 1000.0 / frame_ms, v->loop);
    push_vid_event(v->id, 0); /* PLAYING */

    LARGE_INTEGER qfreq, qstart;
    QueryPerformanceFrequency(&qfreq);
    QueryPerformanceCounter(&qstart);
    LONGLONG first_ts = -1;

    while (!v->stop_req) {
        if (v->paused) {
            Sleep(16);
            continue;
        }
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = NULL;
        hr = IMFSourceReader_ReadSample(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            if (sample) IMFSample_Release(sample);
            if (v->loop && !v->stop_req) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                pv.vt = VT_I8;
                pv.hVal.QuadPart = 0;
                IMFSourceReader_SetCurrentPosition(reader, &GUID_NULL, &pv);
                PropVariantClear(&pv);
                first_ts = -1;
                QueryPerformanceCounter(&qstart);
                continue;
            }
            break;
        }
        if (sample) {
            IMFMediaBuffer *mbuf = NULL;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(sample, &mbuf)) && mbuf) {
                BYTE *ptr = NULL;
                DWORD curLen = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(mbuf, &ptr, NULL, &curLen)) && ptr && curLen >= vw * vh * 4) {
                    EnterCriticalSection(&v->cs);
                    if (v->frame_w != (int)vw || v->frame_h != (int)vh || !v->frame_buf) {
                        free(v->frame_buf);
                        v->frame_buf = (uint8_t *)malloc((size_t)vw * vh * 4);
                        v->frame_w = (int)vw;
                        v->frame_h = (int)vh;
                    }
                    if (v->frame_buf) {
                        memcpy(v->frame_buf, ptr, (size_t)vw * vh * 4);
                        v->frame_seq++;
                    }
                    LeaveCriticalSection(&v->cs);
                    IMFMediaBuffer_Unlock(mbuf);
                }
                IMFMediaBuffer_Release(mbuf);
            }
            IMFSample_Release(sample);

            /* Pace frame using presentation timestamp */
            if (first_ts < 0) first_ts = ts;
            double target_ms = (double)(ts - first_ts) / 10000.0;
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            double elapsed_ms = (double)(now.QuadPart - qstart.QuadPart) * 1000.0 / (double)qfreq.QuadPart;
            if (target_ms > elapsed_ms + 1.0 && target_ms - elapsed_ms < 500.0) {
                Sleep((DWORD)(target_ms - elapsed_ms));
            }
        }
    }

    IMFSourceReader_Release(reader);
    v->playing = 0;
    if (!v->stop_req) {
        fprintf(stderr, "[video] Completed #%d\n", v->id);
        push_vid_event(v->id, 3); /* COMPLETED */
    }
    CoUninitialize();
    return 0;
}
#endif

static void stop_vid_slot(VidSlot *v) {
    if (!v) return;
    v->stop_req = 1;
    v->playing = 0;
    v->fallback_frames = 0;
#ifdef _WIN32
    if (v->thread) {
        WaitForSingleObject(v->thread, 4000);
        CloseHandle(v->thread);
        v->thread = NULL;
    }
#endif
    if (g_active_vid_id == v->id) g_active_vid_id = 0;
}

int saoub_video_create(void) {
    ev_init_once();
    for (int i = 0; i < MAX_VIDEOS; i++) {
        if (!g_vids[i].used) {
            memset(&g_vids[i], 0, sizeof(VidSlot));
            g_vids[i].used = 1;
            g_vids[i].id = g_vid_next_id++;
            g_vids[i].visible = 1;
#ifdef _WIN32
            InitializeCriticalSection(&g_vids[i].cs);
#endif
            fprintf(stderr, "[video] createVideoWidget() -> %d\n", g_vids[i].id);
            return g_vids[i].id;
        }
    }
    return g_vid_next_id++;
}

void saoub_video_set_url(int id, int src, const char *url) {
    VidSlot *v = find_vid(id);
    if (!v) return;
    resolve_android_path(url, v->path, sizeof v->path);
    v->is_temp_file = 0;
    fprintf(stderr, "[video] setVideoUrl(id=%d, src=%d, url='%s') -> '%s'\n", id, src, url ? url : "", v->path);
}

void saoub_video_set_data(int id, int src, const char *url, int is_to_back, const uint8_t *data, size_t len) {
    VidSlot *v = find_vid(id);
    if (!v) return;
    /* NOTE: 4th arg of Cocos2dxVideoHelper.setDataVideo is isToBack, NOT loop!
     * Looping is controlled solely by setLooping(id, bool). */
    v->is_to_back = is_to_back ? 1 : 0;
    if (data && len > 0) {
        char tmpdir[512] = "";
#ifdef _WIN32
        GetTempPathA(sizeof tmpdir, tmpdir);
#endif
        snprintf(v->path, sizeof v->path, "%ssaoub_vid_%d.mp4", tmpdir, id);
        FILE *f = fopen(v->path, "wb");
        if (f) { fwrite(data, 1, len, f); fclose(f); v->is_temp_file = 1; }
        fprintf(stderr, "[video] setDataVideo(id=%d, src=%d, isToBack=%d, bytes=%zu) -> '%s'\n", id, src, v->is_to_back, len, v->path);
    } else {
        resolve_android_path(url, v->path, sizeof v->path);
        v->is_temp_file = 0;
        fprintf(stderr, "[video] setDataVideo(id=%d, src=%d, isToBack=%d, url='%s') -> '%s'\n", id, src, v->is_to_back, url ? url : "", v->path);
    }
}

void saoub_video_set_looping(int id, int loop) {
    VidSlot *v = find_vid(id);
    if (v) {
        v->loop = loop ? 1 : 0;
        fprintf(stderr, "[video] setLooping(id=%d, loop=%d)\n", id, v->loop);
    }
}

void saoub_video_set_rect(int id, int left, int top, int width, int height) {
    VidSlot *v = find_vid(id);
    if (v && width > 0 && height > 0) {
        v->has_rect = 1;
        v->rect_x = left;
        v->rect_y = top;
        v->rect_w = width;
        v->rect_h = height;
    }
}

void saoub_video_set_fullscreen(int id, int fs) {
    VidSlot *v = find_vid(id);
    if (v) v->fullscreen = fs ? 1 : 0;
}

void saoub_video_set_visible(int id, int vis) {
    VidSlot *v = find_vid(id);
    if (v) {
        v->visible = vis ? 1 : 0;
        fprintf(stderr, "[video] setVideoVisible(id=%d, vis=%d)\n", id, v->visible);
    }
}

void saoub_video_start(int id) {
    VidSlot *v = find_vid(id);
    if (!v) return;
    if (v->playing && v->paused) { v->paused = 0; return; }
    stop_vid_slot(v);
    v->stop_req = 0;
    v->paused = 0;
    v->playing = 1;
    g_active_vid_id = id;
    if (!v->path[0]) {
        fprintf(stderr, "[video] startVideo(%d) with empty path -> fallback\n", id);
        v->fallback_frames = 16;
        return;
    }
#ifdef _WIN32
    v->thread = CreateThread(NULL, 0, vid_decode_thread, v, 0, NULL);
    if (!v->thread) v->fallback_frames = 16;
#else
    v->fallback_frames = 16;
#endif
}

void saoub_video_pause(int id) {
    VidSlot *v = find_vid(id);
    if (v) v->paused = 1;
}

void saoub_video_stop(int id) {
    VidSlot *v = find_vid(id);
    if (v) {
        fprintf(stderr, "[video] stopVideo(id=%d)\n", id);
        v->frame_seq = 0;
        stop_vid_slot(v);
    }
}

void saoub_video_remove(int id) {
    VidSlot *v = find_vid(id);
    if (!v) return;
    fprintf(stderr, "[video] removeVideoWidget(id=%d)\n", id);
    v->frame_seq = 0;
    stop_vid_slot(v);
    if (v->is_temp_file && v->path[0]) remove(v->path);
    free(v->frame_buf);
    v->frame_buf = NULL;
#ifdef _WIN32
    DeleteCriticalSection(&v->cs);
#endif
    v->used = 0;
}

/* ---- GLES 2.0 Overlay Renderer ---- */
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
typedef void (*p_glBlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
typedef GLboolean (*p_glIsEnabled)(GLenum);
typedef void (*p_glGetIntegerv)(GLenum, GLint *);
typedef void (*p_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*p_glPixelStorei)(GLenum, GLint);
typedef void (*p_glBindFramebuffer)(GLenum, GLuint);

static struct {
    int init;
    GLuint prog, tex, vbo;
    GLint a_pos, a_uv, u_tex;
    int tex_w, tex_h;
    uint32_t last_seq;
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
    p_glBlendFuncSeparate BlendFuncSeparate;
    p_glIsEnabled IsEnabled;
    p_glGetIntegerv GetIntegerv;
    p_glViewport Viewport;
    p_glPixelStorei PixelStorei;
    p_glBindFramebuffer BindFramebuffer;
} g_gl;

static void vid_gl_init(void) {
    if (g_gl.init) return;
    g_gl.init = 1;
#define LP(name) g_gl.name = (p_gl##name)vid_gl_proc("gl" #name)
    LP(GenTextures); LP(BindTexture); LP(TexImage2D); LP(TexSubImage2D); LP(TexParameteri);
    LP(ActiveTexture); LP(CreateShader); LP(ShaderSource); LP(CompileShader);
    LP(CreateProgram); LP(AttachShader); LP(LinkProgram); LP(UseProgram);
    LP(GetAttribLocation); LP(GetUniformLocation); LP(Uniform1i);
    LP(GenBuffers); LP(BindBuffer); LP(BufferData);
    LP(EnableVertexAttribArray); LP(DisableVertexAttribArray); LP(VertexAttribPointer);
    LP(DrawArrays); LP(Disable); LP(Enable); LP(BlendFunc); LP(BlendFuncSeparate); LP(IsEnabled); LP(GetIntegerv); LP(Viewport); LP(PixelStorei); LP(BindFramebuffer);
#undef LP
    if (!g_gl.CreateProgram || !g_gl.GenTextures || !g_gl.DrawArrays) return;

    static const char *vs_src =
        "attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;"
        "void main(){ v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }";
    static const char *fs_src =
        "precision mediump float; varying vec2 v_uv; uniform sampler2D u_tex;"
        "void main(){ vec4 c = texture2D(u_tex, v_uv); gl_FragColor = vec4(c.b, c.g, c.r, 1.0); }";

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
    g_gl.GenBuffers(1, &g_gl.vbo);
    static const GLfloat quad[16] = {
        -1.0f, -1.0f,  0.0f, 1.0f,
         1.0f, -1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 0.0f,
    };
    GLint prev_vbo = 0;
    g_gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, g_gl.vbo);
    g_gl.BufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
}

void saoub_video_render_overlay(int win_w, int win_h) {
    if (g_active_vid_id <= 0) return;
    VidSlot *v = find_vid(g_active_vid_id);
    /* Hold last decoded frame after COMPLETED until stopVideo / removeVideoWidget / setVideoVisible(false) */
    if (!v || !v->used || !v->visible || v->frame_seq == 0) return;
    extern float saoub_gl_last_clear_alpha(void);
    int use_underlay = (v->is_to_back && saoub_gl_last_clear_alpha() < 0.5f && g_gl.BlendFunc != NULL);
    /* If not underlay and playback finished, don't block Cocos2d-x UI */
    if (!v->playing && !use_underlay) return;

    vid_gl_init();
    if (!g_gl.prog || !g_gl.tex) return;

    /* Save GL state */
    GLint prev_prog = 0, prev_act = 0, prev_tex = 0, prev_vbo = 0, prev_vp[4] = {0,0,0,0}, prev_fbo = 0;
    GLint prev_srgb = 1, prev_drgb = 0x0303, prev_sa = 1, prev_da = 0x0303;
    GLboolean was_blend = g_gl.IsEnabled(GL_BLEND);
    GLboolean was_depth = g_gl.IsEnabled(GL_DEPTH_TEST);
    GLboolean was_scis  = g_gl.IsEnabled(GL_SCISSOR_TEST);
    GLboolean was_cull  = g_gl.IsEnabled(GL_CULL_FACE);
    g_gl.GetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    g_gl.GetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    g_gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    g_gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    g_gl.GetIntegerv(GL_VIEWPORT, prev_vp);
    g_gl.GetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    g_gl.GetIntegerv(0x80C9, &prev_srgb);
    g_gl.GetIntegerv(0x80C8, &prev_drgb);
    g_gl.GetIntegerv(0x80CB, &prev_sa);
    g_gl.GetIntegerv(0x80CA, &prev_da);
    if (g_gl.BindFramebuffer && prev_fbo != 0)
        g_gl.BindFramebuffer(GL_FRAMEBUFFER, 0);

    g_gl.ActiveTexture(GL_TEXTURE0);
    g_gl.BindTexture(GL_TEXTURE_2D, g_gl.tex);

#ifdef _WIN32
    EnterCriticalSection(&v->cs);
#endif
    if (v->frame_buf && v->frame_w > 0 && v->frame_h > 0 && v->frame_seq != g_gl.last_seq) {
        g_gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (g_gl.tex_w != v->frame_w || g_gl.tex_h != v->frame_h) {
            g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            g_gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            g_gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, v->frame_w, v->frame_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, v->frame_buf);
            g_gl.tex_w = v->frame_w;
            g_gl.tex_h = v->frame_h;
        } else {
            g_gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, v->frame_w, v->frame_h, GL_RGBA, GL_UNSIGNED_BYTE, v->frame_buf);
        }
        g_gl.last_seq = v->frame_seq;
    }
#ifdef _WIN32
    LeaveCriticalSection(&v->cs);
#endif

    if (use_underlay) {
        g_gl.Enable(GL_BLEND);
        /* Underlay behind transparent Cocos2d-x UI: dst * dst.a + src * (1 - dst.a) */
        g_gl.BlendFunc(0x0305 /* GL_ONE_MINUS_DST_ALPHA */, 0x0304 /* GL_DST_ALPHA */);
    } else {
        g_gl.Disable(GL_BLEND);
    }
    g_gl.Disable(GL_DEPTH_TEST);
    g_gl.Disable(GL_SCISSOR_TEST);
    g_gl.Disable(GL_CULL_FACE);

    /* Respect Cocos2d-x setVideoRect(left, top, width, height) unless fullscreen is enabled */
    int vx = 0, vy = 0, vw = win_w, vh = win_h;
    if (v->has_rect && !v->fullscreen && v->rect_w > 0 && v->rect_h > 0) {
        extern int saoub_get_render_w(void);
        extern int saoub_get_render_h(void);
        int rw = saoub_get_render_w();
        int rh = saoub_get_render_h();
        if (rw <= 0) rw = win_w;
        if (rh <= 0) rh = win_h;
        float sx = (float)win_w / (float)rw;
        float sy = (float)win_h / (float)rh;
        vx = (int)(v->rect_x * sx);
        vw = (int)(v->rect_w * sx);
        vh = (int)(v->rect_h * sy);
        vy = win_h - (int)((v->rect_y + v->rect_h) * sy);
        if (vw < 8 || vh < 8) { vx = 0; vy = 0; vw = win_w; vh = win_h; }
    }
    g_gl.Viewport(vx, vy, vw, vh);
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
    if (g_gl.BlendFuncSeparate)
        g_gl.BlendFuncSeparate((GLenum)prev_srgb, (GLenum)prev_drgb, (GLenum)prev_sa, (GLenum)prev_da);
    if (g_gl.BindFramebuffer && prev_fbo != 0)
        g_gl.BindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fbo);
    g_gl.UseProgram((GLuint)prev_prog);
    g_gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
    g_gl.ActiveTexture((GLenum)prev_act);
    g_gl.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    g_gl.Viewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (was_blend) g_gl.Enable(GL_BLEND);
    if (was_depth) g_gl.Enable(GL_DEPTH_TEST);
    if (was_scis)  g_gl.Enable(GL_SCISSOR_TEST);
    if (was_cull)  g_gl.Enable(GL_CULL_FACE);
}
