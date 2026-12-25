/* jni.c - emulated JavaVM / JNIEnv for the recompiled game.
 * Stage 3 (exploration): every JNI call is logged; classes/methods/fields/strings get
 * handles; RegisterNatives is recorded. Java method calls return default values for now. */
#include "rt.h"
#include "saoub_shop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char *const jni_names[233];
extern void (*const jni_thunks[233])(Ctx *);
uint64_t rt_register_thunk(const char *name, void (*fn)(Ctx *));

#define A(i) (c->x[i])
#define P(i) ((void *)(uintptr_t)c->x[i])
#define RET(v) (c->x[0] = (uint64_t)(v))

/* ---------------- objects ---------------- */
enum { K_CLASS = 1, K_METHOD, K_FIELD, K_STRING, K_OBJECT, K_ARRAY };
typedef struct JObj { uint64_t magic; int kind; int is_static; struct JObj *cls; char *name, *sig; uint8_t *data; size_t len; } JObj;
#define JMAGIC 0x4a4f424a454b4146ull
static JObj *jnew(int kind, JObj *cls, const char *name, const char *sig) {
    JObj *o = calloc(1, sizeof *o); o->magic = JMAGIC; o->kind = kind; o->cls = cls;
    o->name = name ? strdup(name) : NULL; o->sig = sig ? strdup(sig) : NULL; return o;
}
static JObj *J(uint64_t h) { JObj *o = (JObj *)(uintptr_t)h; return (o && o->magic == JMAGIC) ? o : NULL; }
static JObj *classes[4096]; static int nclasses;
static JObj *find_class(const char *name) {
    for (int i = 0; i < nclasses; i++) if (!strcmp(classes[i]->name, name)) return classes[i];
    JObj *k = jnew(K_CLASS, NULL, name, NULL); if (nclasses < 4096) classes[nclasses++] = k; return k;
}
/* Classes that do not exist on a stock phone: hooking/instrumentation frameworks. Runtime-protection code probes
 * for them with FindClass; there, a missing class is NULL plus a pending ClassNotFoundException. Fabricating them
 * (as find_class does for everything else) reports an Xposed/Substrate/Frida install and trips the kill path. */
static int class_absent_on_device(const char *n) {
    static const char *const pat[] = { "xposed", "robv/android", "lsposed", "edxp", "saurik/substrate", "substrate/",
        "frida", "taichi", "dexposed", "weishu", "virtualxposed", "lody/virtual", "magisk", "topjohnwu", "zygisk", "riru" };
    for (size_t i = 0; i < sizeof pat / sizeof pat[0]; i++) { const char *a = n, *b = pat[i];
        for (; *a; a++) { const char *x = a, *y = b; while (*x && *y && ((*x | 32) == (*y | 32))) { x++; y++; } if (!*y) return 1; } }
    return 0;
}
static __thread JObj *jni_pending_exc;      /* per-thread pending Java exception (NULL = none) */
static JObj *member(int kind, JObj *cls, const char *name, const char *sig, int st) {
    JObj *m = jnew(kind, cls, name, sig); m->is_static = st; return m;
}

/* ---------------- recorded natives ---------------- */
typedef struct { char cls[256], name[128], sig[256]; uint64_t fn; } Native;
Native rt_natives[2048]; int rt_nnatives;
uint64_t rt_find_native(const char *cls, const char *name) {
    for (int i = 0; i < rt_nnatives; i++) if (!strcmp(rt_natives[i].cls, cls) && !strcmp(rt_natives[i].name, name)) return rt_natives[i].fn;
    return 0;
}

/* ---------------- VM / env memory (guest-visible) ---------------- */
static uint64_t env_table[233], vm_table[8];
static uint64_t env_obj, vm_obj;      /* JNIEnv* points to env_obj, whose value is &env_table */
uint64_t rt_jni_env, rt_java_vm;
int jni_log = 1;

static void vm_GetEnv(Ctx *c) { st64(A(1), rt_jni_env); RET(0); }
static void vm_Attach(Ctx *c) { if (A(1)) st64(A(1), rt_jni_env); RET(0); }
static void vm_Detach(Ctx *c) { RET(0); }
static void vm_Destroy(Ctx *c) { RET(0); }

void rt_jni_init(void) {
    for (int i = 0; i < 233; i++) env_table[i] = i < 4 ? 0 : rt_register_thunk(jni_names[i], jni_thunks[i]);
    env_obj = (uint64_t)(uintptr_t)env_table; rt_jni_env = (uint64_t)(uintptr_t)&env_obj;
    vm_table[3] = rt_register_thunk("DestroyJavaVM", vm_Destroy);
    vm_table[4] = rt_register_thunk("AttachCurrentThread", vm_Attach);
    vm_table[5] = rt_register_thunk("DetachCurrentThread", vm_Detach);
    vm_table[6] = rt_register_thunk("GetEnv", vm_GetEnv);
    vm_table[7] = rt_register_thunk("AttachCurrentThreadAsDaemon", vm_Attach);
    vm_obj = (uint64_t)(uintptr_t)vm_table; rt_java_vm = (uint64_t)(uintptr_t)&vm_obj;
    if (getenv("WZM_JNI_QUIET")) jni_log = 0;
}

static void ret_default_for_call(Ctx *c, int idx) {
    const char *n = jni_names[idx];
    c->x[0] = 0; c->v[0] = vzero();
    if (strstr(n, "Object")) {   /* return a fresh opaque object so callers can keep going */
        c->x[0] = (uint64_t)(uintptr_t)jnew(K_OBJECT, NULL, "?", NULL);
    }
}

/* === faithful Android objects for the protector's environment / integrity queries ===
 * The protector library (libzgslppm) walks a set of Android APIs and crashes (jumps through a null
 * object) if any returns an empty stub. On a device these return real data and it continues. These
 * helpers build the same object graph with truthful values. The signing certificate below is the
 * ORIGINAL Activision cert (CN=JoakimBrunnestom, O=Activision) that the protector was built to expect,
 * taken verbatim from the Lab script's labOriginalCertificate. The preservation re-sign cert in base.apk
 * is the WRONG one for the protector's check (that cert only mattered to Android's installer, absent here);
 * the Lab mod feeds the protector this original cert so its integrity/signature check compares equal.
 * Source: liblab.startup.so labOriginalCertificate (895-byte X.509 DER). */
static const unsigned char p_sign_cert[895] = {
    0x30,0x82,0x03,0x7b,0x30,0x82,0x02,0x63,0xa0,0x03,0x02,0x01,
    0x02,0x02,0x04,0x21,0x7c,0xf6,0x5e,0x30,0x0d,0x06,0x09,0x2a,
    0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0b,0x05,0x00,0x30,0x6d,
    0x31,0x0b,0x30,0x09,0x06,0x03,0x55,0x04,0x06,0x13,0x02,0x55,
    0x53,0x31,0x0b,0x30,0x09,0x06,0x03,0x55,0x04,0x08,0x13,0x02,
    0x43,0x41,0x31,0x13,0x30,0x11,0x06,0x03,0x55,0x04,0x07,0x13,
    0x0a,0x46,0x6f,0x73,0x74,0x65,0x72,0x43,0x69,0x74,0x79,0x31,
    0x0c,0x30,0x0a,0x06,0x03,0x55,0x04,0x0b,0x13,0x03,0x41,0x50,
    0x4d,0x31,0x13,0x30,0x11,0x06,0x03,0x55,0x04,0x0a,0x13,0x0a,
    0x41,0x63,0x74,0x69,0x76,0x69,0x73,0x69,0x6f,0x6e,0x31,0x19,
    0x30,0x17,0x06,0x03,0x55,0x04,0x03,0x13,0x10,0x4a,0x6f,0x61,
    0x6b,0x69,0x6d,0x42,0x72,0x75,0x6e,0x6e,0x65,0x73,0x74,0x6f,
    0x6d,0x30,0x20,0x17,0x0d,0x32,0x32,0x30,0x38,0x31,0x31,0x31,
    0x32,0x30,0x31,0x35,0x37,0x5a,0x18,0x0f,0x32,0x30,0x35,0x37,
    0x30,0x38,0x30,0x32,0x31,0x32,0x30,0x31,0x35,0x37,0x5a,0x30,
    0x6d,0x31,0x0b,0x30,0x09,0x06,0x03,0x55,0x04,0x06,0x13,0x02,
    0x55,0x53,0x31,0x0b,0x30,0x09,0x06,0x03,0x55,0x04,0x08,0x13,
    0x02,0x43,0x41,0x31,0x13,0x30,0x11,0x06,0x03,0x55,0x04,0x07,
    0x13,0x0a,0x46,0x6f,0x73,0x74,0x65,0x72,0x43,0x69,0x74,0x79,
    0x31,0x0c,0x30,0x0a,0x06,0x03,0x55,0x04,0x0b,0x13,0x03,0x41,
    0x50,0x4d,0x31,0x13,0x30,0x11,0x06,0x03,0x55,0x04,0x0a,0x13,
    0x0a,0x41,0x63,0x74,0x69,0x76,0x69,0x73,0x69,0x6f,0x6e,0x31,
    0x19,0x30,0x17,0x06,0x03,0x55,0x04,0x03,0x13,0x10,0x4a,0x6f,
    0x61,0x6b,0x69,0x6d,0x42,0x72,0x75,0x6e,0x6e,0x65,0x73,0x74,
    0x6f,0x6d,0x30,0x82,0x01,0x22,0x30,0x0d,0x06,0x09,0x2a,0x86,
    0x48,0x86,0xf7,0x0d,0x01,0x01,0x01,0x05,0x00,0x03,0x82,0x01,
    0x0f,0x00,0x30,0x82,0x01,0x0a,0x02,0x82,0x01,0x01,0x00,0xbd,
    0x43,0x49,0x4b,0x6c,0xa6,0xf7,0x14,0x40,0xf7,0xc2,0x4d,0x9a,
    0x8c,0x56,0x74,0x3e,0x7b,0xde,0x29,0x42,0x47,0xf5,0x4c,0xd5,
    0x1c,0xb6,0xfb,0xce,0xc8,0xcf,0xc3,0xd4,0x12,0xc4,0xe0,0x26,
    0xe1,0xb1,0xb6,0x87,0x45,0x06,0xa7,0x6e,0x88,0x9b,0x32,0x22,
    0xee,0x1e,0xa3,0xf9,0x97,0xd1,0x43,0x1b,0x3a,0xc3,0x52,0xee,
    0x48,0x18,0x0b,0x40,0x32,0xf6,0x94,0x2d,0xe9,0x01,0x4c,0x01,
    0x05,0x5c,0x8a,0xf0,0x81,0xe6,0x21,0xc4,0xf0,0xf9,0xa9,0xb3,
    0xd0,0x03,0x4e,0x2a,0x0d,0xbe,0x02,0xb2,0x10,0x96,0xe3,0x29,
    0x0c,0x9d,0x7b,0x08,0x24,0x1e,0x87,0x04,0xa2,0x10,0xc1,0x1e,
    0x55,0x8e,0x1a,0x98,0x30,0x1c,0xb0,0x51,0xc7,0x69,0x3c,0xfc,
    0xac,0x4b,0x1f,0xa8,0xe9,0x13,0x1d,0xa7,0x05,0x52,0x10,0x43,
    0x33,0x0b,0x0d,0x1d,0xf3,0x2b,0x05,0xfc,0x22,0x25,0x1b,0xfa,
    0x02,0xa1,0xd6,0xe4,0xfc,0x47,0xf1,0xff,0x02,0xd6,0xab,0xef,
    0x20,0x8b,0xa8,0xb8,0x51,0x5e,0x72,0x51,0x87,0x2a,0xb6,0x42,
    0x3d,0x4f,0x37,0x87,0xd7,0x48,0x26,0xc0,0x76,0x31,0x86,0xd7,
    0x4b,0x45,0xf6,0x02,0x08,0x74,0xc1,0x18,0x84,0x9a,0x35,0x1f,
    0xaa,0xae,0x48,0x1c,0x83,0x83,0xf5,0x21,0x51,0x17,0x13,0xeb,
    0x97,0x4b,0xff,0x5d,0xa9,0x13,0x25,0xa3,0xfc,0x4b,0x0c,0xce,
    0x1a,0x8e,0xbf,0xc0,0x62,0x1f,0xa2,0x5e,0xc8,0x2e,0x2d,0xd6,
    0x2c,0x68,0x0a,0x43,0x44,0xa4,0xff,0xca,0xc5,0xfd,0xf7,0x08,
    0xec,0x9e,0xa2,0xc7,0x50,0x64,0xcd,0xae,0xc0,0x70,0xf5,0xf4,
    0x72,0xc4,0xe3,0x02,0x03,0x01,0x00,0x01,0xa3,0x21,0x30,0x1f,
    0x30,0x1d,0x06,0x03,0x55,0x1d,0x0e,0x04,0x16,0x04,0x14,0xa3,
    0x92,0x23,0xee,0xa0,0x4c,0x48,0x74,0x25,0x06,0xc2,0x3f,0x19,
    0xad,0xf6,0x64,0x6e,0x2a,0x3e,0xe2,0x30,0x0d,0x06,0x09,0x2a,
    0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0b,0x05,0x00,0x03,0x82,
    0x01,0x01,0x00,0xa6,0xf1,0xad,0x3b,0x77,0x9d,0xd6,0xde,0xd8,
    0x2f,0x46,0x38,0x97,0x64,0xf9,0xee,0xcf,0x3e,0xae,0x8a,0x99,
    0xd1,0x09,0x53,0x08,0x80,0x18,0x73,0x18,0xdb,0x0f,0xdd,0x06,
    0xf7,0x1a,0xc8,0x1a,0xb4,0x04,0xc0,0x1a,0x7a,0x13,0x5a,0xa9,
    0x53,0xe8,0x6f,0x7c,0xdc,0x2d,0x3f,0x5a,0x97,0x73,0xf3,0xe7,
    0x72,0x21,0x1f,0x58,0x63,0xf0,0xcc,0x8f,0x94,0x1f,0x74,0xbb,
    0x13,0xba,0x53,0x20,0x50,0x1c,0xe0,0x3d,0x62,0x31,0x8b,0x4b,
    0xe0,0x73,0xa6,0x7c,0xf9,0xc3,0x1e,0x79,0x0f,0xdf,0xf9,0xf0,
    0x6f,0xe5,0x67,0x3f,0x43,0xb1,0x94,0x02,0x58,0xf8,0xce,0xe6,
    0x28,0xc1,0xa8,0xda,0x16,0x1d,0x5a,0xe0,0x74,0x83,0x94,0xc2,
    0xf0,0xe2,0xa1,0x32,0x18,0x95,0x11,0xf4,0x4c,0xd8,0x40,0x96,
    0x03,0x88,0x2d,0x94,0x29,0xeb,0x9b,0xf6,0x93,0x9f,0x2c,0x54,
    0x41,0x8e,0x29,0xa8,0xd7,0x86,0xa4,0xbb,0xe7,0x16,0x4a,0xde,
    0xa3,0xcb,0x6e,0x96,0x32,0x99,0x56,0x52,0x53,0x54,0x6b,0x88,
    0xdc,0x22,0x21,0x81,0x3e,0xd6,0x80,0xbc,0xed,0x5d,0x7b,0xd4,
    0x0a,0x2d,0xa7,0x43,0x81,0x3f,0x0d,0xfb,0xc5,0x31,0x55,0xda,
    0x68,0xd8,0xf7,0xdc,0xc8,0x5b,0x6b,0x47,0x4f,0xb6,0x8a,0xd0,
    0x14,0x14,0xa2,0x8e,0xb2,0xd2,0xdc,0x52,0x48,0x95,0x1f,0xde,
    0x08,0xc8,0x54,0x09,0x7c,0x8a,0x7c,0x1e,0xf8,0xb6,0x2e,0x4b,
    0xf3,0x77,0x18,0xdf,0x47,0xb3,0xf6,0x33,0xeb,0x1d,0xb6,0xf9,
    0xe3,0xe9,0x16,0x22,0x7c,0xc8,0x26,0x00,0xa9,0x8c,0x8e,0xf6,
    0x3f,0x1b,0x7d,0x3b,0x86,0xa5,0x03
};
static JObj *jstr_(const char *v) { return jnew(K_STRING, find_class("java/lang/String"), v, NULL); }
static JObj *jrole_(const char *role) { return jnew(K_OBJECT, find_class(role), role, NULL); }
static JObj *jbytes_(const void *p, size_t nbytes) {
    JObj *o = jnew(K_ARRAY, find_class("[B"), "[B", NULL);
    o->data = malloc(nbytes ? nbytes : 1); if (o->data) memcpy(o->data, p, nbytes); o->len = nbytes; return o;
}
static JObj *jhandles_(const char *role, JObj **els, size_t n) {   /* a List or Object[] carrying element handles */
    JObj *o = jnew(role[0] == '[' ? K_ARRAY : K_OBJECT, find_class(role), role, NULL);
    o->data = malloc((n ? n : 1) * sizeof(JObj *));
    if (o->data) memcpy(o->data, els, n * sizeof(JObj *));
    o->len = n; return o;
}
static JObj *j_signature_(void) { return jrole_("android/content/pm/Signature"); }
static JObj *j_appinfo_(void) { return jrole_("android/content/pm/ApplicationInfo"); }
static int is_role_(JObj *o, const char *r) { return o && o->name && !strcmp(o->name, r); }

/* Answers for the Java methods whose results the game uses, with the values a phone gives (the Java side of the
 * app is not run). Everything else gets ret_default_for_call. WZM_JAVA_ANSWERS=0 turns this off. */
/* ---------------- input: synthetic android.view.MotionEvent / android.view.KeyEvent ----------------
 * main.c fills rt_touch / rt_key from the mouse and keyboard (rt_input.h) and calls GameActivity.onTouchEventNative /
 * onKeyDownNative / onKeyUpNative; GameActivity reads the event back through these getters. Touch: up to RT_MAX_PTR
 * fingers, finger tool, source TOUCHSCREEN (GameActivity's default filter drops anything else). Keys: source KEYBOARD. */
#include "rt_input.h"
struct RtTouch rt_touch;
struct RtKey rt_key;
struct RtPad rt_pad;
struct RtMouse rt_mouse;
static __thread const char *jni_cur_call;            /* JNI function name of the call being answered (for its arguments) */
/* k-th integer argument of a Call<T>Method / ...V (va_list) / ...A (jvalue[]) call */
static uint64_t jni_int_arg(Ctx *c, int k) {
    const char *n = jni_cur_call ? jni_cur_call : ""; size_t L = strlen(n); char last = L ? n[L - 1] : 0;
    if (last == 'A') return ld64(c->x[3] + 8ull * (uint64_t)k);
    if (last == 'V') {                                 /* AAPCS64 va_list: { stack, gr_top, vr_top, int gr_offs, int vr_offs } */
        uint64_t va = c->x[3], stk = ld64(va), gr_top = ld64(va + 8); int64_t offs = (int32_t)ld32(va + 24); uint64_t v = 0;
        for (int i = 0; i <= k; i++) {
            if (offs < 0 && offs + 8 <= 0) { v = ld64(gr_top + (uint64_t)offs); offs += 8; }
            else { v = ld64(stk); stk += 8; offs = 1; }
        }
        return v;
    }
    return k < 5 ? c->x[3 + k] : 0;
}
static int has_int_param(const char *sig) { return sig && sig[0] == '(' && sig[1] == 'I'; }  /* (I...) = takes a pointer index */
static void answer_num(Ctx *c, const char *sig, int64_t iv, float fv) {
    size_t sl = strlen(sig); char rt = sl ? sig[sl - 1] : 'V';
    if (rt == 'F') { c->v[0] = vS(fv); c->x[0] = 0; }
    else if (rt == 'D') { c->v[0] = vzero(); c->x[0] = 0; }
    else if (rt == 'Z') { c->x[0] = iv ? 1 : 0; c->v[0] = vzero(); }
    else { c->x[0] = (uint64_t)iv; c->v[0] = vzero(); }
}
static int pad_motion_answer(Ctx *c, JObj *m) {   /* joystick event: one pointer, axes from rt_pad */
    const char *n = m->name, *sig = m->sig; int64_t iv = 0; float fv = 0;
    if (!strcmp(n, "getPointerCount")) iv = 1;
    else if (!strcmp(n, "getPointerId") || !strcmp(n, "getActionIndex") || !strcmp(n, "findPointerIndex")) iv = 0;
    else if (!strcmp(n, "getToolType")) iv = 0;                                   /* TOOL_TYPE_UNKNOWN */
    else if (!strcmp(n, "getAction") || !strcmp(n, "getActionMasked")) iv = 2;     /* ACTION_MOVE */
    else if (!strcmp(n, "getSource")) iv = 0x01000010;                            /* SOURCE_JOYSTICK */
    else if (!strcmp(n, "getDeviceId")) iv = rt_pad.dev;
    else if (!strcmp(n, "getEventTime") || !strcmp(n, "getDownTime")) iv = rt_pad.ev_ms;
    else if (!strcmp(n, "getEventTimeNanos") || !strcmp(n, "getEventTimeNano")) iv = rt_pad.ev_ms * 1000000;
    else if (!strcmp(n, "getX") || !strcmp(n, "getRawX")) fv = rt_pad.axis[0];
    else if (!strcmp(n, "getY") || !strcmp(n, "getRawY")) fv = rt_pad.axis[1];
    else if (!strcmp(n, "getXPrecision") || !strcmp(n, "getYPrecision")) fv = 1.0f;
    else if (!strcmp(n, "getAxisValue")) { int axis = (int)jni_int_arg(c, 0); fv = (axis >= 0 && axis < RT_PAD_AXES) ? rt_pad.axis[axis] : 0.0f;
        static unsigned seen[2]; if (axis >= 0 && axis < 64 && !(seen[axis >> 5] & (1u << (axis & 31)))) { seen[axis >> 5] |= 1u << (axis & 31);
            fprintf(stderr, "[pad] the game reads joystick axis %d\n", axis); fflush(stderr); } }
    answer_num(c, sig, iv, fv);
    static int nlog = 0; if (nlog < 30) { nlog++; fprintf(stderr, "[pad] MotionEvent.%s%s\n", n, sig); }
    return 1;
}
static int mouse_motion_answer(Ctx *c, JObj *m) {   /* mouse event: one pointer (TOOL_TYPE_MOUSE) */
    const char *n = m->name, *sig = m->sig; int64_t iv = 0; float fv = 0;
    if (!strcmp(n, "getPointerCount")) iv = 1;
    else if (!strcmp(n, "getPointerId") || !strcmp(n, "getActionIndex") || !strcmp(n, "findPointerIndex")) iv = 0;
    else if (!strcmp(n, "getToolType")) iv = 3;                                   /* TOOL_TYPE_MOUSE */
    else if (!strcmp(n, "getAction") || !strcmp(n, "getActionMasked")) iv = rt_mouse.action;
    else if (!strcmp(n, "getActionButton")) iv = rt_mouse.abtn;
    else if (!strcmp(n, "getButtonState")) iv = rt_mouse.buttons;
    else if (!strcmp(n, "getSource")) iv = 0x2002;                                /* SOURCE_MOUSE */
    else if (!strcmp(n, "getDeviceId")) iv = rt_mouse.dev;
    else if (!strcmp(n, "getEventTime")) iv = rt_mouse.ev_ms;
    else if (!strcmp(n, "getDownTime")) iv = rt_mouse.down_ms;
    else if (!strcmp(n, "getEventTimeNanos") || !strcmp(n, "getEventTimeNano")) iv = rt_mouse.ev_ms * 1000000;
    else if (!strcmp(n, "getX") || !strcmp(n, "getRawX")) fv = rt_mouse.x;
    else if (!strcmp(n, "getY") || !strcmp(n, "getRawY")) fv = rt_mouse.y;
    else if (!strcmp(n, "getPressure")) fv = rt_mouse.buttons ? 1.0f : 0.0f;
    else if (!strcmp(n, "getXPrecision") || !strcmp(n, "getYPrecision")) fv = 1.0f;
    else if (!strcmp(n, "getAxisValue")) { int axis = (int)jni_int_arg(c, 0);
        fv = axis == 0 ? rt_mouse.x : axis == 1 ? rt_mouse.y : axis == 2 ? (rt_mouse.buttons ? 1.0f : 0.0f) : axis == 9 ? rt_mouse.vs : axis == 10 ? rt_mouse.hs : 0.0f;
        static unsigned seen[2]; if (axis >= 0 && axis < 64 && !(seen[axis >> 5] & (1u << (axis & 31)))) { seen[axis >> 5] |= 1u << (axis & 31);
            fprintf(stderr, "[kbm] the game reads mouse axis %d\n", axis); fflush(stderr); } }
    answer_num(c, sig, iv, fv);
    static int nlog = 0; if (nlog < 30) { nlog++; fprintf(stderr, "[kbm] MotionEvent.%s%s\n", n, sig); }
    return 1;
}
static int motion_answer(Ctx *c, JObj *m) {
    if (rt_mouse.active) return mouse_motion_answer(c, m);
    if (rt_pad.active) return pad_motion_answer(c, m);
    const char *n = m->name, *sig = m->sig;
    int64_t iv = 0; float fv = 0;
    int np = rt_touch.nptr < 1 ? 1 : rt_touch.nptr > RT_MAX_PTR ? RT_MAX_PTR : rt_touch.nptr;
    int pi = has_int_param(sig) ? (int)jni_int_arg(c, 0) : 0;                    /* pointer index */
    if (pi < 0 || pi >= np) pi = 0;
    int lifting = (rt_touch.action == 1 || rt_touch.action == 3 || ((rt_touch.action == 6) && pi == rt_touch.idx));
    if (!strcmp(n, "getPointerCount")) iv = np;
    else if (!strcmp(n, "getPointerId")) iv = rt_touch.ids[pi];
    else if (!strcmp(n, "findPointerIndex")) { int id = (int)jni_int_arg(c, 0); iv = -1; for (int i = 0; i < np; i++) if (rt_touch.ids[i] == id) iv = i; }
    else if (!strcmp(n, "getToolType")) iv = 1;                                   /* TOOL_TYPE_FINGER */
    else if (!strcmp(n, "getAction")) iv = rt_touch.action | (rt_touch.idx << 8);
    else if (!strcmp(n, "getActionMasked")) iv = rt_touch.action;
    else if (!strcmp(n, "getActionIndex")) iv = rt_touch.idx;
    else if (!strcmp(n, "getSource")) iv = 0x1002;                                /* SOURCE_TOUCHSCREEN */
    else if (!strcmp(n, "getDeviceId")) iv = 2;
    else if (!strcmp(n, "getEventTime")) iv = rt_touch.ev_ms;
    else if (!strcmp(n, "getEventTimeNanos") || !strcmp(n, "getEventTimeNano")) iv = rt_touch.ev_ms * 1000000;
    else if (!strcmp(n, "getDownTime")) iv = rt_touch.down_ms;
    else if (!strcmp(n, "getHistorySize")) iv = 0;
    else if (!strcmp(n, "getX") || !strcmp(n, "getRawX")) fv = rt_touch.xs[pi];
    else if (!strcmp(n, "getY") || !strcmp(n, "getRawY")) fv = rt_touch.ys[pi];
    else if (!strcmp(n, "getPressure")) fv = lifting ? 0.0f : 1.0f;
    else if (!strcmp(n, "getSize")) fv = 0.05f;
    else if (!strcmp(n, "getTouchMajor") || !strcmp(n, "getTouchMinor") || !strcmp(n, "getToolMajor") || !strcmp(n, "getToolMinor")) fv = 12.0f;
    else if (!strcmp(n, "getXPrecision") || !strcmp(n, "getYPrecision")) fv = 1.0f;
    else if (!strcmp(n, "getAxisValue")) {                                         /* (axis) or (axis, pointerIndex) */
        int axis = (int)jni_int_arg(c, 0);
        int p2 = (sig && !strncmp(sig, "(II", 3)) ? (int)jni_int_arg(c, 1) : 0; if (p2 < 0 || p2 >= np) p2 = 0;
        int lift2 = (rt_touch.action == 1 || rt_touch.action == 3 || (rt_touch.action == 6 && p2 == rt_touch.idx));
        fv = axis == 0 ? rt_touch.xs[p2] : axis == 1 ? rt_touch.ys[p2] : axis == 2 ? (lift2 ? 0.0f : 1.0f) : axis == 3 ? 0.05f :
             (axis >= 4 && axis <= 7) ? 12.0f : 0.0f;
        { static int na = 0; if (na < 8) { na++; fprintf(stderr, "[touch] getAxisValue via %s: axis %d, pointer %d -> %.1f\n",
              jni_cur_call ? jni_cur_call : "?", axis, p2, fv); } }
    }
    /* everything else (flags, meta/button state, classification, edge flags, historical values): 0 */
    answer_num(c, sig, iv, fv);
    static int nlog = 0;
    if (nlog < 40) { nlog++; fprintf(stderr, "[touch] MotionEvent.%s%s\n", n, sig); }
    return 1;
}
static int key_answer(Ctx *c, JObj *m) {
    const char *n = m->name, *sig = m->sig; int64_t iv = 0;
    if (!strcmp(n, "getKeyCode")) iv = rt_key.code;
    else if (!strcmp(n, "getAction")) iv = rt_key.action;
    else if (!strcmp(n, "getUnicodeChar")) {             /* () or (int metaState) */
        iv = rt_key.uni;
        if (has_int_param(sig) && !(jni_int_arg(c, 0) & 0x1) && iv >= 'A' && iv <= 'Z') iv += 32;   /* asked without shift */
    }
    else if (!strcmp(n, "getMetaState")) iv = rt_key.meta;
    else if (!strcmp(n, "getModifiers")) iv = rt_key.meta & 0x7000f7;             /* without lock / sym states */
    else if (!strcmp(n, "getSource")) iv = rt_key.src ? rt_key.src : 0x101;       /* SOURCE_KEYBOARD, or GAMEPAD|KEYBOARD for pad buttons */
    else if (!strcmp(n, "getDeviceId")) iv = rt_key.src ? rt_key.dev : 3;   /* 3 = the keyboard announced with onKeyboardConnected */
    else if (!strcmp(n, "getRepeatCount")) iv = rt_key.repeat;
    else if (!strcmp(n, "getScanCode")) iv = rt_key.scan;
    else if (!strcmp(n, "getFlags")) iv = 0x8;                                    /* FLAG_FROM_SYSTEM */
    else if (!strcmp(n, "getEventTime")) iv = rt_key.ev_ms;
    else if (!strcmp(n, "getEventTimeNanos")) iv = rt_key.ev_ms * 1000000;
    else if (!strcmp(n, "getDownTime")) iv = rt_key.down_ms;
    else if (!strcmp(n, "isShiftPressed")) iv = (rt_key.meta & 0x1) != 0;
    else if (!strcmp(n, "isCtrlPressed")) iv = (rt_key.meta & 0x1000) != 0;
    else if (!strcmp(n, "isAltPressed")) iv = (rt_key.meta & 0x2) != 0;
    else if (!strcmp(n, "isPrintingKey")) iv = rt_key.uni != 0;
    else if (sig[strlen(sig) - 1] == ';') { c->x[0] = 0; return 1; }              /* getCharacters, getKeyCharacterMap...: null */
    answer_num(c, sig, iv, 0);
    static int nlog = 0;
    if (nlog < 30) { nlog++; fprintf(stderr, "[key] KeyEvent.%s%s -> %lld\n", n, sig, (long long)iv); }
    return 1;
}
#define WZM_PKG "com.activision.callofduty.wzm310x"
static int product_answer(Ctx *c, JObj *obj, JObj *m) {
    const ForgeProduct *fp = (const ForgeProduct *)obj->data;
    if (!fp) return 0;
    const char *n = m->name;
    c->x[0] = 0; c->v[0] = vzero();
    if (!strcmp(n, "getId") || !strcmp(n, "getDefaultId") || !strcmp(n, "toString")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->id);
    else if (!strcmp(n, "getName")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->name);
    else if (!strcmp(n, "getDescription")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->desc);
    else if (!strcmp(n, "getFormattedPrice")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->formatted_price);
    else if (!strcmp(n, "getPriceString")) { char pb[32]; snprintf(pb, sizeof pb, "%.0f", fp->price); c->x[0] = (uint64_t)(uintptr_t)jstr_(pb); }
    else if (!strcmp(n, "getCurrencyCode")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->currency[0] ? fp->currency : "FORGE");
    else if (!strcmp(n, "getCountryCode")) c->x[0] = (uint64_t)(uintptr_t)jstr_("US");
    else if (!strcmp(n, "getThumbnailUrl") || !strcmp(n, "getAmenityLabel") || !strcmp(n, "getSubscriptionLabel") ||
             !strcmp(n, "getStartDatetime") || !strcmp(n, "getEndDatetime") || !strcmp(n, "getLimitedDatetime"))
        c->x[0] = (uint64_t)(uintptr_t)jstr_("");
    else if (!strcmp(n, "getPrice")) { c->v[0].d[0] = fp->price; }
    else if (!strcmp(n, "getDefaultPrice")) { c->v[0].d[0] = 0.0; }
    else if (!strcmp(n, "getTotalAmount")) c->x[0] = (uint64_t)fp->total_gem;
    else if (!strcmp(n, "getFree")) c->x[0] = (uint64_t)fp->free_gem;
    else if (!strcmp(n, "getCharge")) c->x[0] = (uint64_t)fp->charge_gem;
    else if (!strcmp(n, "getBonus")) c->x[0] = (uint64_t)fp->bonus_gem;
    else if (!strcmp(n, "getIncreaseGem")) c->x[0] = 0;
    else if (!strcmp(n, "getProductType")) c->x[0] = (uint64_t)fp->product_type;
    else if (!strcmp(n, "getLimitedCount")) c->x[0] = (uint64_t)fp->limited_count;
    else if (!strcmp(n, "getPriority")) c->x[0] = (uint64_t)fp->priority;
    else if (!strcmp(n, "getConsumable")) c->x[0] = (uint64_t)fp->consumable;
    else if (!strcmp(n, "isSubscriptionProduct")) c->x[0] = (fp->product_type == 2) ? 1 : 0;
    else if (!strcmp(n, "getCampaignType") || !strcmp(n, "getCampaignMode") ||
             !strcmp(n, "getSubscriptionTerm") || !strcmp(n, "getSubscriptionTermUnit") ||
             !strcmp(n, "getSubscriptionFreeTerm") || !strcmp(n, "getSubscriptionFreeTermUnit") ||
             !strcmp(n, "getTicketIssuingGem") || !strcmp(n, "getTicketValidDays")) c->x[0] = 0;
    else { fprintf(stderr, "[forge-shop] UNHANDLED Product.%s %s\n", n, m->sig ? m->sig : ""); return 0; }
    static int plog = 0;
    if (plog < 40) { plog++; fprintf(stderr, "[forge-shop] Product.%s -> ok (id=%s)\n", n, fp->id); }
    return 1;
}
static int order_answer(Ctx *c, JObj *obj, JObj *m) {
    const ForgeProduct *fp = (const ForgeProduct *)obj->data;
    if (!fp) return 0;
    const char *n = m->name;
    c->x[0] = 0; c->v[0] = vzero();
    if (!strcmp(n, "getOrderId") || !strcmp(n, "getPurchaseId")) c->x[0] = (uint64_t)(uintptr_t)jstr_("forge-order-pc-1");
    else if (!strcmp(n, "getProductId")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->id);
    else if (!strcmp(n, "getProductName")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->name);
    else if (!strcmp(n, "getFormattedPrice")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->formatted_price);
    else if (!strcmp(n, "getCurrencyCode")) c->x[0] = (uint64_t)(uintptr_t)jstr_(fp->currency[0] ? fp->currency : "FORGE");
    else if (!strcmp(n, "getCountryCode")) c->x[0] = (uint64_t)(uintptr_t)jstr_("US");
    else if (!strcmp(n, "getPurchaseTime")) c->x[0] = (uint64_t)(uintptr_t)jstr_("2026-12-19T00:00:00Z");
    else if (!strcmp(n, "getPurchaseToken") || !strcmp(n, "getReceipt") || !strcmp(n, "getSignature"))
        c->x[0] = (uint64_t)(uintptr_t)jstr_("forge-pc-receipt");
    else if (!strcmp(n, "getPrice")) { c->v[0].d[0] = fp->price; }
    else if (!strcmp(n, "getPurchaseStatus")) c->x[0] = 0;
    else if (!strcmp(n, "isSubscription")) c->x[0] = (fp->product_type == 1) ? 1 : 0;
    else if (!strcmp(n, "isCommittedOrder")) c->x[0] = 1;
    else if (!strcmp(n, "isCommitFailedOrder") || !strcmp(n, "isPendingOrder") ||
             !strcmp(n, "isPurchasedOutsideAppOrder") || !strcmp(n, "isPurchasedPendingOrder")) c->x[0] = 0;
    else return 0;
    return 1;
}
static int java_answer(Ctx *c, JObj *obj, JObj *m) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("WZM_JAVA_ANSWERS"); off = e && !strcmp(e, "0"); }
    if (!m || !m->name || !m->sig) return 0;
    if (obj && obj->kind == K_OBJECT && obj->name && !strcmp(obj->name, "android/view/MotionEvent")) return motion_answer(c, m);
    if (obj && obj->kind == K_OBJECT && obj->name && !strcmp(obj->name, "android/view/KeyEvent")) return key_answer(c, m);
    if (obj && obj->kind == K_OBJECT && obj->name && !strcmp(obj->name, "net/gree/gamelib/payment/shop/Product")) return product_answer(c, obj, m);
    if (obj && obj->kind == K_OBJECT && obj->name && !strcmp(obj->name, "net/gree/gamelib/payment/shop/Order")) return order_answer(c, obj, m);
    if (off) return 0;
    const char *n = m->name, *sig = m->sig, *str = NULL, *file = NULL;
    int have_j = 0, have_f = 0; uint64_t jv = 0; float fv = 0; JObj *ro = NULL;
    if (!strcmp(n, "getFilesDir") && strstr(sig, ")Ljava/io/File;")) file = "/data/user/0/" WZM_PKG "/files";
    else if (!strcmp(n, "getCacheDir") && strstr(sig, ")Ljava/io/File;")) file = "/data/user/0/" WZM_PKG "/cache";
    else if (!strcmp(n, "getExternalFilesDir") && strstr(sig, ")Ljava/io/File;")) file = "/storage/emulated/0/Android/data/" WZM_PKG "/files";
    else if ((!strcmp(n, "getAbsolutePath") || !strcmp(n, "getPath") || !strcmp(n, "getCanonicalPath"))
             && !strcmp(sig, "()Ljava/lang/String;") && obj && obj->kind == K_OBJECT && obj->name && obj->name[0] == '/') str = obj->name;
    else if (!strcmp(n, "getPackageName") && !strcmp(sig, "()Ljava/lang/String;")) str = WZM_PKG;
    else if (!strcmp(n, "getDeviceNameById") && !strcmp(sig, "(I)Ljava/lang/String;")) str = "Xbox Wireless Controller";   /* Paddleboat */
    else if (!strcmp(n, "getAppVersion") && !strcmp(sig, "()Ljava/lang/String;")) str = "3.10.0.19854920";   /* versionName in base.apk */
    else if (!strcmp(n, "getAppVersionCode") && !strcmp(sig, "()I")) { have_j = 1; jv = 1797; }           /* versionCode */
    else if (!strcmp(n, "getNetworkType") && !strcmp(sig, "()Ljava/lang/String;")) str = "WIFI";
    else if (!strcmp(n, "getSystemLocale") && !strcmp(sig, "()Ljava/lang/String;")) str = "en_US";
    else if (!strcmp(n, "getSystemRegion") && !strcmp(sig, "()Ljava/lang/String;")) str = "US";
    else if (!strcmp(n, "getApiLevel") && !strcmp(sig, "()I")) { have_j = 1; jv = 34; }
    else if (!strcmp(n, "getDiskAvailableMemory") && !strcmp(sig, "()J")) { have_j = 1; jv = 100ull << 30; }   /* bytes */
    else if (!strcmp(n, "getDiskTotalMemory") && !strcmp(sig, "()J")) { have_j = 1; jv = 256ull << 30; }
    else if (!strcmp(n, "getAvailableMemory") && !strcmp(sig, "()J")) { have_j = 1; jv = 8ull << 30; }
    /* --- integers / booleans the protector reads (a clean, un-tampered, un-debugged device) --- */
    else if ((!strcmp(n, "isDebuggerConnected") || !strcmp(n, "isDebuggingEnabled")) && !strcmp(sig, "()Z")) { have_j = 1; jv = 0; }
    else if (!strcmp(n, "myPid") && !strcmp(sig, "()I")) { have_j = 1; jv = 4242; }   /* = getpid() / /proc/self/status Pid */
    else if (!strcmp(n, "myUid") && !strcmp(sig, "()I")) { have_j = 1; jv = 10123; }   /* = getuid() / /proc/self/status Uid */
    else if ((!strcmp(n, "checkPermission") || !strcmp(n, "checkSelfPermission") || !strcmp(n, "checkCallingOrSelfPermission")) && strstr(sig, ")I")) { have_j = 1; jv = 0; } /* PERMISSION_GRANTED */
    /* The game gates its UI on its own permission checks (MainActivity.checkPermissions(I)Z etc.). In this sandbox
     * storage IS available, so report every such boolean permission check as granted, or the game shows its own
     * "needs storage permission" status screen instead of proceeding. */
    else if (strstr(n, "ermission") && strstr(sig, ")Z") && strcmp(n, "shouldShowRequestPermissionRationale")) { have_j = 1; jv = 1; }
    else if (!strcmp(n, "shouldShowRequestPermissionRationale") && strstr(sig, ")Z")) { have_j = 1; jv = 0; }
    else if (!strcmp(n, "size") && !strcmp(sig, "()I")) { have_j = 1; jv = is_role_(obj, "java/util/List") ? (uint64_t)obj->len : 0; }
    else if (!strcmp(n, "getBatteryStatus") && strstr(sig, ")I")) { have_j = 1; jv = 3; }       /* BATTERY_STATUS_DISCHARGING */
    else if (!strcmp(n, "getIntegratedSensorFlags") && !strcmp(sig, "()I")) { have_j = 1; jv = 0; }
    else if (!strcmp(n, "getIsolatedServiceResult") && !strcmp(sig, "()I")) { have_j = 1; jv = 0; }
    else if (!strcmp(n, "isTaskComplete") && !strcmp(sig, "()Z")) { have_j = 1; jv = 1; }
    else if (!strcmp(n, "getErrorCode") && !strcmp(sig, "()I")) { have_j = 1; jv = 0; }
    else if (!strcmp(n, "getBatteryLevel") && strstr(sig, ")F")) { have_f = 1; fv = 0.87f; }
    /* --- strings --- */
    else if (!strcmp(n, "getLine1Number") && strstr(sig, ")Ljava/lang/String;")) str = "";
    else if (!strcmp(n, "getNetworkOperator") && strstr(sig, ")Ljava/lang/String;")) str = "26201";   /* a plausible MCC+MNC */
    else if (!strcmp(n, "getClassName") && !strcmp(sig, "()Ljava/lang/String;")) str = is_role_(obj, "list") ? "" : WZM_PKG ".MainActivity";
    else if (!strcmp(n, "getMethodName") && !strcmp(sig, "()Ljava/lang/String;")) str = "";
    else if (!strcmp(n, "getIntegrityToken") && !strcmp(sig, "()Ljava/lang/String;")) str = "";      /* Play Integrity attestation: validated by a server that no longer exists */
    else if (!strcmp(n, "getString") && strstr(sig, ")Ljava/lang/String;")) str = "";
    /* --- object-returning environment / integrity methods (generic responders keyed on the method) --- */
    else if (!strcmp(n, "getSystemService") && strstr(sig, ")Ljava/lang/Object;")) ro = jrole_("android/os/SystemService");
    else if (!strcmp(n, "getPackageManager")) ro = jrole_("android/content/pm/PackageManager");
    else if (!strcmp(n, "getPackageInfo") && strstr(sig, ")Landroid/content/pm/PackageInfo;")) ro = jrole_("android/content/pm/PackageInfo");
    else if (!strcmp(n, "getApplicationInfo") && strstr(sig, ")Landroid/content/pm/ApplicationInfo;")) ro = j_appinfo_();
    else if ((!strcmp(n, "getApplication") || !strcmp(n, "getApplicationContext") || !strcmp(n, "getBaseContext")) && strstr(sig, ")L")) ro = jrole_("android/content/Context");
    else if (!strcmp(n, "currentActivityThread")) ro = jrole_("android/app/ActivityThread");
    else if (!strcmp(n, "currentThread") && strstr(sig, ")Ljava/lang/Thread;")) ro = jrole_("java/lang/Thread");
    else if ((!strcmp(n, "getContextClassLoader") || !strcmp(n, "getClassLoader")) && strstr(sig, ")Ljava/lang/ClassLoader;")) ro = jrole_("java/lang/ClassLoader");
    else if (!strcmp(n, "getAppTasks") && strstr(sig, ")Ljava/util/List;")) {
        /* The protector's final gate (libzgslppm oypcrgv) finishes every app task and exit()s on its failure path,
         * but only when the task list is non-empty; an empty list makes that routine return harmlessly, so the
         * recompiled game is not killed by the check (WZM_APP_TASKS=1 restores the single real task). */
        int one = getenv("WZM_APP_TASKS") && atoi(getenv("WZM_APP_TASKS")) > 0;
        if (one) { JObj *t = jrole_("android/app/ActivityManager$AppTask"); ro = jhandles_("java/util/List", &t, 1); }
        else ro = jhandles_("java/util/List", NULL, 0);
    }
    else if (!strcmp(n, "getInstalledApplications") && strstr(sig, ")Ljava/util/List;")) { JObj *a = j_appinfo_(); ro = jhandles_("java/util/List", &a, 1); }
    else if (!strcmp(n, "getRunningAppProcesses") && strstr(sig, ")Ljava/util/List;")) ro = jhandles_("java/util/List", NULL, 0);
    else if (!strcmp(n, "getTaskInfo")) ro = jrole_("android/app/ActivityManager$RecentTaskInfo");
    else if (!strcmp(n, "getApkContentsSigners") && strstr(sig, ")[Landroid/content/pm/Signature;")) { JObj *g = j_signature_(); ro = jhandles_("[Landroid/content/pm/Signature;", &g, 1); }
    else if (!strcmp(n, "toByteArray") && strstr(sig, ")[B")) ro = jbytes_(p_sign_cert, sizeof p_sign_cert);
    else if (!strcmp(n, "getStackTrace") && strstr(sig, ")[Ljava/lang/StackTraceElement;")) ro = jhandles_("[Ljava/lang/StackTraceElement;", NULL, 0);   /* a clean stack: no hook frameworks */
    else if (!strcmp(n, "get") && strstr(sig, ")Ljava/lang/Object;") && is_role_(obj, "java/util/List"))
        ro = obj->len ? ((JObj **)obj->data)[0] : NULL;                       /* List.get(i): our lists hold the app's own single entry */
    else if (!strcmp(n, "toArray") && strstr(sig, ")[Ljava/lang/Object;") && obj)
        ro = jhandles_("[Ljava/lang/Object;", (JObj **)obj->data, obj->len);
    else if (!strcmp(n, "getContentResolver") && strstr(sig, ")L")) ro = jrole_("android/content/ContentResolver");
    /* --- SAOUB:FORGE / Cocos2d-x Java responders --- */
    else if (!strcmp(n, "getCocos2dxWritablePath")) str = "/data/user/0/com.bandainamcoent.saoubf/files";
    else if (!strcmp(n, "getCocos2dxPackageName"))  str = "com.bandainamcoent.saoubf";
    else if (!strcmp(n, "getAssetsPath"))           str = "/data/app/com.bandainamcoent.saoubf/base.apk";
    else if (!strcmp(n, "getCurrentLanguage"))      str = "en";
    else if (!strcmp(n, "getAppVersionName"))       { const char *v = getenv("SAOUB_APP_VERSION"); str = (v && v[0]) ? v : "2.0.26"; }
    else if (!strcmp(n, "getAppVersionCode"))       {
        const char *v = getenv("SAOUB_APP_VERSION");
        static char vc[32];
        int maj = 2, min = 0, pat = 26;
        if (v && v[0]) sscanf(v, "%d.%d.%d", &maj, &min, &pat);
        snprintf(vc, sizeof vc, "%d", maj * 100000 + min * 1000 + pat);
        str = vc;
    }
    else if (!strcmp(n, "getDeviceName"))           str = "SAOUB-PC";
    else if (!strcmp(n, "getOsVersion"))            str = "12";
    else if (!strcmp(n, "getCountryCode"))          str = "US";
    else if (!strcmp(n, "getUserAgent"))            {
        const char *v = getenv("SAOUB_APP_VERSION");
        static char ua[64];
        snprintf(ua, sizeof ua, "SAOUB-FORGE-PC/%s", (v && v[0]) ? v : "2.0.26");
        str = ua;
    }
    else if (!strcmp(n, "getLibraryHash"))          str = "saoub-pc-recomp";
    else if (!strcmp(n, "getDPI"))                  { have_j = 1; jv = 320; }
    else if (!strcmp(n, "startNotifier"))           { have_j = 1; jv = 1; }
    else if (!strcmp(n, "getCurrencyCode"))         str = "USD";
    else if (!strcmp(n, "getUUID"))                 str = "saoub-pc-0000-0000-000000000001";
    else if (!strcmp(n, "createHttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        const char *url = "?";
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *s = J(a0);
            if (s && s->name) url = s->name;
        }
        extern void *saoub_http_create(const char *url);
        ro = jrole_("java/net/HttpURLConnection");
        ro->data = (uint8_t *)saoub_http_create(url);
    }
    else if (!strcmp(n, "addRequestHeader") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            uint64_t a1 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            uint64_t a2 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *k = J(a1), *v = J(a2);
            (void)a0;
            fprintf(stderr, "[http-hdr] %s: %s\n", (k && k->name) ? k->name : "(null)", (v && v->name) ? v->name : "(null)");
        }
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setRequestMethod") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            uint64_t a1 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *conn = J(a0), *ms = J(a1);
            extern void saoub_http_set_method(void *, const char *);
            if (conn && conn->data && ms && ms->name) saoub_http_set_method(conn->data, ms->name);
        }
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "sendRequest") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            uint64_t a1 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *conn = J(a0), *ba = J(a1);
            extern void saoub_http_set_body(void *, const uint8_t *, size_t);
            if (conn && conn->data && ba && ba->data) saoub_http_set_body(conn->data, ba->data, ba->len);
        }
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "connect") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int r = -1;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *conn = J(a0);
            extern int saoub_http_connect(void *);
            if (conn && conn->data) r = saoub_http_connect(conn->data);
        }
        have_j = 1; jv = (uint64_t)(int64_t)r;
    }
    else if (!strcmp(n, "getResponseCode") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int code = 200;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *conn = J(a0);
            extern int saoub_http_status(void *);
            if (conn && conn->data) code = saoub_http_status(conn->data);
        }
        have_j = 1; jv = (uint64_t)(int64_t)code;
    }
    else if (!strcmp(n, "getResponseMessage") && strstr(sig, "HttpURLConnection")) { str = "OK"; }
    else if (!strcmp(n, "getResponseHeaders") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        str = "";
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *conn = J(a0);
            extern const char *saoub_http_headers(void *);
            if (conn && conn->data) str = saoub_http_headers(conn->data);
        }
    }
    else if (!strcmp(n, "getResponseHeaderByKey") && strstr(sig, "HttpURLConnection")) {
        /* Return NULL (no Set-Cookie header) instead of fallback "?" which corrupts cookieFile.txt! */
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "getResponseHeaderByKeyInt") && strstr(sig, "HttpURLConnection")) {
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setReadAndConnectTimeout") && strstr(sig, "HttpURLConnection")) {
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "getResponseContent") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        const uint8_t *body = NULL; size_t blen = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *conn = J(a0);
            extern const uint8_t *saoub_http_body(void *, size_t *);
            if (conn && conn->data) body = saoub_http_body(conn->data, &blen);
        }
        ro = jbytes_(body ? body : (const uint8_t *)"", blen);
    }
    else if (!strcmp(n, "disconnect") && strstr(sig, "HttpURLConnection")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a0 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *conn = J(a0);
            extern void saoub_http_close(void *);
            if (conn && conn->data) { saoub_http_close(conn->data); conn->data = NULL; }
        }
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "getAvailableLocalStorageSize")) { have_j = 1; jv = 32ULL * 1024ULL * 1024ULL * 1024ULL; }
    else if (!strcmp(n, "authorize") && strstr(sig, "PaymentListener")) {
        /* Defer AuthorizeListener.nativeOnSuccess to the next render frame (matches Android async callback) */
        extern volatile int saoub_pending_auth_ok;
        saoub_pending_auth_ok = 2;
        fprintf(stderr, "[payment] authorize() -> queued AuthorizeListener.nativeOnSuccess for next frame\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "queryXuid") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_xuid_ok;
        saoub_pending_xuid_ok = 2;
        fprintf(stderr, "[payment] queryXuid() -> queued QueryXuidListener.nativeOnSuccess for next frame\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "registerXuid") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_regxuid_ok;
        saoub_pending_regxuid_ok = 2;
        fprintf(stderr, "[payment] registerXuid() -> queued RegisterXuidListener.nativeOnSuccess for next frame\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "verifyDevice") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_vdev_ok;
        saoub_pending_vdev_ok = 2;
        fprintf(stderr, "[payment] verifyDevice() -> queued VerifyDeviceListener.nativeOnSuccess for next frame\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "queryUnfinishedOrders") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_orders_ok;
        saoub_pending_orders_ok = 2;
        fprintf(stderr, "[payment] queryUnfinishedOrders() -> queued QueryUnfinishedOrdersListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "restorePurchaseTransaction") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_restore_ok;
        saoub_pending_restore_ok = 2;
        fprintf(stderr, "[payment] restorePurchaseTransaction() -> queued RestorePurchaseTransactionListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "queryProductList") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_prod_ok;
        saoub_pending_prod_ok = 2;
        fprintf(stderr, "[payment] queryProductList() -> queued QueryProductListListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "querySubscriptionStatus") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_sub_ok;
        saoub_pending_sub_ok = 2;
        fprintf(stderr, "[payment] querySubscriptionStatus() -> queued QuerySubscriptionStatusListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "queryBalance") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_bal_ok;
        saoub_pending_bal_ok = 2;
        fprintf(stderr, "[payment] queryBalance() -> queued QueryBalanceListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "querySubscriptionProductList") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_subprod_ok;
        saoub_pending_subprod_ok = 2;
        fprintf(stderr, "[payment] querySubscriptionProductList() -> queued QuerySubscriptionProductListListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "getPurchaseAlertSetting") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_alert_ok;
        saoub_pending_alert_ok = 2;
        fprintf(stderr, "[payment] getPurchaseAlertSetting() -> queued GetPurchaseAlertSettingListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "queryTicketStatus") && strstr(sig, "PaymentListener")) {
        extern volatile int saoub_pending_ticket_ok;
        saoub_pending_ticket_ok = 2;
        fprintf(stderr, "[payment] queryTicketStatus() -> queued QueryTicketStatusListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "queryOrder") && strstr(sig, "OrderListener")) {
        extern volatile int saoub_pending_order_ok;
        extern ForgeProduct saoub_pending_order_prod;
        memset(&saoub_pending_order_prod, 0, sizeof saoub_pending_order_prod);
        JObj *prod = J(jni_int_arg(c, 0));
        if (prod && prod->data) memcpy(&saoub_pending_order_prod, prod->data, sizeof(ForgeProduct));
        saoub_pending_order_ok = 2;
        fprintf(stderr, "[forge-shop] Shop.queryOrder('%s') -> queued QueryOrderListener.nativeOnSuccess\n", saoub_pending_order_prod.id);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "submit") && strstr(sig, "Order;")) {
        extern volatile int saoub_pending_submit_ok;
        extern char saoub_pending_submit_pid[128];
        saoub_pending_submit_pid[0] = 0;
        /* a0 = Activity, a1 = Order, a2 = PaymentListener */
        JObj *ord = J(jni_int_arg(c, 1));
        if (ord && ord->data) {
            const ForgeProduct *fp = (const ForgeProduct *)ord->data;
            snprintf(saoub_pending_submit_pid, sizeof saoub_pending_submit_pid, "%s", fp->id);
        }
        saoub_pending_submit_ok = 2;
        fprintf(stderr, "[forge-shop] Shop.submit('%s') -> queued SubmitListener.nativeOnSuccess\n", saoub_pending_submit_pid);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "queryKeywordList") && strstr(sig, "KeywordFilterListener")) {
        extern volatile int saoub_pending_kw_ok;
        saoub_pending_kw_ok = 2;
        fprintf(stderr, "[moderation] queryKeywordList() -> queued QueryKeywordListListener.nativeOnSuccess\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "filter") && strstr(sig, "FilteringResultListener")) {
        extern volatile int saoub_pending_filter_ok;
        saoub_pending_filter_ok = 2;
        fprintf(stderr, "[moderation] KeywordFilter.filter() -> queued FilterListener.nativeOnCompleted(OK=2)\n");
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "parseInt") && strstr(sig, "(Ljava/lang/String;)I")) {
        JObj *s = J(jni_int_arg(c, 0));
        int val = (s && s->name) ? atoi(s->name) : 0;
        have_j = 1; jv = (uint64_t)(int64_t)val;
    }
    else if (!strcmp(n, "getNativeOutputSampleRate")) {
        have_j = 1; jv = 44100;
    }
    /* ---- AudioManager.getProperty -> unlock Cricket Audio native OpenSL ES (waveOut) ---- */
    else if (!strcmp(n, "getProperty") && strstr(sig, "(Ljava/lang/String;)Ljava/lang/String;")) {
        JObj *ks = J(jni_int_arg(c, 0));
        const char *key = (ks && ks->name) ? ks->name : "";
        if (strstr(key, "FRAMES_PER_BUFFER")) str = "512";
        else str = "44100";
    }
    /* ---- PC Keyboard / EditBox support (Create Username, Guild Chat, Search, etc.) ---- */
    else if (!strcmp(n, "createEditBox")) {
        extern int saoub_eb_create(void);
        have_j = 1; jv = (uint64_t)saoub_eb_create();
    }
    else if (!strcmp(n, "openKeyboard")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int idx = 1;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
        }
        extern void saoub_eb_open(int idx);
        saoub_eb_open(idx);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "closeKeyboard")) {
        extern void saoub_eb_close(void);
        saoub_eb_close();
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setText") && strstr(sig, "(ILjava/lang/String;)V")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            int idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            uint64_t a1 = va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack);
            JObj *s = J(a1);
            extern void saoub_eb_set_text(int idx, const char *txt);
            saoub_eb_set_text(idx, (s && s->name) ? s->name : "");
        }
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "createVideoWidget")) {
        extern int saoub_video_create(void);
        have_j = 1; jv = (uint64_t)saoub_video_create();
    }
    else if (!strcmp(n, "setVideoUrl")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0, vsrc = 0;
        const char *url = "";
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a[3] = {0};
            for (int k = 0; k < 3; k++) {
                if (va.gr_offs < 0) { a[k] = ld64(va.gr_top + (int64_t)va.gr_offs); va.gr_offs += 8; }
                else { a[k] = ld64(va.stack); va.stack += 8; }
            }
            vid_idx = (int)a[0]; vsrc = (int)a[1];
            JObj *s = J(a[2]);
            if (s && s->name) url = s->name;
        }
        extern void saoub_video_set_url(int id, int src, const char *url);
        saoub_video_set_url(vid_idx, vsrc, url);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setDataVideo")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0, vsrc = 0, vloop = 0;
        const char *url = "";
        const uint8_t *vdata = NULL; size_t vlen = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            uint64_t a[5] = {0};
            for (int k = 0; k < 5; k++) {
                if (va.gr_offs < 0) { a[k] = ld64(va.gr_top + (int64_t)va.gr_offs); va.gr_offs += 8; }
                else { a[k] = ld64(va.stack); va.stack += 8; }
            }
            vid_idx = (int)a[0]; vsrc = (int)a[1];
            JObj *s = J(a[2]); if (s && s->name) url = s->name;
            vloop = (int)(a[3] & 1);
            JObj *ba = J(a[4]); if (ba && ba->data && ba->len > 0) { vdata = ba->data; vlen = ba->len; }
        }
        extern void saoub_video_set_data(int id, int src, const char *url, int is_to_back, const uint8_t *data, size_t len);
        saoub_video_set_data(vid_idx, vsrc, url, vloop, vdata, vlen);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setLooping")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0, vloop = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            vid_idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            vloop = (int)((va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack)) & 1);
        }
        extern void saoub_video_set_looping(int id, int loop);
        saoub_video_set_looping(vid_idx, vloop);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setVideoRect")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int a[5] = {0};
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            for (int k = 0; k < 5; k++) {
                if (va.gr_offs < 0) { a[k] = (int)ld64(va.gr_top + (int64_t)va.gr_offs); va.gr_offs += 8; }
                else { a[k] = (int)ld64(va.stack); va.stack += 8; }
            }
        }
        extern void saoub_video_set_rect(int id, int left, int top, int width, int height);
        saoub_video_set_rect(a[0], a[1], a[2], a[3], a[4]);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setFullScreenEnabled")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0, fs = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            vid_idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            fs = (int)((va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack)) & 1);
        }
        extern void saoub_video_set_fullscreen(int id, int fs);
        saoub_video_set_fullscreen(vid_idx, fs);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "setVideoVisible")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0, vis = 1;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            vid_idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
            if (va.gr_offs < 0) va.gr_offs += 8; else va.stack += 8;
            vis = (int)((va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack)) & 1);
        }
        extern void saoub_video_set_visible(int id, int vis);
        saoub_video_set_visible(vid_idx, vis);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "startVideo") || !strcmp(n, "resumeVideo") || !strcmp(n, "restartVideo")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            vid_idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
        }
        extern void saoub_video_start(int id);
        saoub_video_start(vid_idx);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "pauseVideo")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            vid_idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
        }
        extern void saoub_video_pause(int id);
        saoub_video_pause(vid_idx);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "stopVideo")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            vid_idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
        }
        extern void saoub_video_stop(int id);
        saoub_video_stop(vid_idx);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "removeVideoWidget")) {
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        int vid_idx = 0;
        if (c->x[3]) {
            GVa va; memcpy(&va, (void *)(uintptr_t)c->x[3], sizeof va);
            vid_idx = (int)(va.gr_offs < 0 ? ld64(va.gr_top + (int64_t)va.gr_offs) : ld64(va.stack));
        }
        extern void saoub_video_remove(int id);
        saoub_video_remove(vid_idx);
        have_j = 1; jv = 0;
    }
    else if (!strcmp(n, "createTextBitmapShadowStroke")) {
        /* CallStaticBooleanMethodV(env, cls, mid, va_list): read first 10 GP args from AArch64 va_list */
        typedef struct { uint64_t stack, gr_top, vr_top; int32_t gr_offs, vr_offs; } GVa;
        GVa va_copy;
        uint64_t args[10] = {0};
        if (c->x[3]) {
            memcpy(&va_copy, (void *)(uintptr_t)c->x[3], sizeof va_copy);
            for (int k = 0; k < 10; k++) {
                if (va_copy.gr_offs < 0) { args[k] = ld64(va_copy.gr_top + (int64_t)va_copy.gr_offs); va_copy.gr_offs += 8; }
                else { args[k] = ld64(va_copy.stack); va_copy.stack += 8; }
            }
        }
        JObj *jbytes = J(args[0]);
        JObj *jfont  = J(args[1]);
        extern int saoub_render_text_bitmap(Ctx *, const char *, int, const char *, int, int, int, int, int, int, int, int);
        int ok = saoub_render_text_bitmap(
            c,
            (jbytes && jbytes->data) ? (const char *)jbytes->data : " ",
            (jbytes && jbytes->data) ? (int)jbytes->len : 1,
            (jfont && jfont->name) ? jfont->name : "",
            (int)args[2], (int)args[3], (int)args[4], (int)args[5], (int)args[6],
            (int)args[7], (int)args[8], (int)args[9]);
        have_j = 1; jv = ok ? 1 : 0;
    }
    else return 0;
    if (ro) c->x[0] = (uint64_t)(uintptr_t)ro;
    else if (file) { JObj *f = jnew(K_OBJECT, find_class("java/io/File"), file, NULL); c->x[0] = (uint64_t)(uintptr_t)f; }
    else if (str) c->x[0] = (uint64_t)(uintptr_t)jstr_(str);
    else if (have_j) c->x[0] = jv;
    if (have_f) c->v[0] = vS(fv); else c->v[0] = vzero();
    if (jni_log) fprintf(stderr, "[jni] %s.%s %s -> %s\n", m->cls ? m->cls->name : "?", n, sig,
                         ro ? (ro->name ? ro->name : "obj") : file ? file : str ? str : have_f ? "(float)" : "(number)");
    return 1;
}

/* Object/array/int fields the protector reads. Only non-null OBJECT fields matter (a null field is
 * dereferenced and crashes); int/bool fields default to 0 which is harmless. Returns 1 if handled. */
static int java_field(Ctx *c, int idx, JObj *obj, JObj *f) {
    const char *fn = f && f->name ? f->name : "";
    JObj *ro = NULL; int handled = 0;
    if (idx == 95 || idx == 145) {                     /* Get(Static)ObjectField */
        handled = 1;
        if (!strcmp(fn, "signatures")) { JObj *g = j_signature_(); ro = jhandles_("[Landroid/content/pm/Signature;", &g, 1); }
        else if (!strcmp(fn, "signingInfo")) ro = jrole_("android/content/pm/SigningInfo");
        else if (!strcmp(fn, "packageName")) ro = jstr_(WZM_PKG);
        else if (!strcmp(fn, "className")) ro = jstr_(WZM_PKG ".MainActivity");
        else if (!strcmp(fn, "context")) ro = jrole_("android/content/Context");
        else if (!strcmp(fn, "PROPERTY_OUTPUT_SAMPLE_RATE")) ro = jstr_("android.media.property.OUTPUT_SAMPLE_RATE");
        else if (!strcmp(fn, "PROPERTY_OUTPUT_FRAMES_PER_BUFFER")) ro = jstr_("android.media.property.OUTPUT_FRAMES_PER_BUFFER");
        else if (!strcmp(fn, "MODEL")) ro = jstr_("SAOUB-PC");
        else if (!strcmp(fn, "MANUFACTURER")) ro = jstr_("REFORGE");
        else if (!strcmp(fn, "BRAND")) ro = jstr_("REFORGE");
        else if (!strcmp(fn, "DEVICE")) ro = jstr_("pc_x86_64");
        else if (!strcmp(fn, "PRODUCT")) ro = jstr_("saoub_pc");
        else handled = 0;
        if (handled) { c->x[0] = (uint64_t)(uintptr_t)ro; c->v[0] = vzero(); }
    } else if (idx == 100 || idx == 96 || idx == 101 || idx == 150) {   /* Get(Static)Int/Boolean/LongField */
        uint64_t v = 0; handled = 1;
        if (!strcmp(fn, "id")) v = 1;                  /* RecentTaskInfo.id: a real task id */
        else if (!strcmp(fn, "SDK_INT")) v = 33;
        else if (!strcmp(fn, "versionCode")) v = 119062;
        else if (!strcmp(fn, "minSdkVersion")) v = 28;
        else if (!strcmp(fn, "flags")) v = 0;
        else if (!strcmp(fn, "PERMISSION_GRANTED")) v = 0;
        else if (!strcmp(fn, "GET_META_DATA")) v = 128;
        else handled = (idx == 150) ? 0 : 1;           /* other instance int/bool fields: 0 is fine; let static ones fall through */
        if (handled) { c->x[0] = v; c->v[0] = vzero(); }
    }
    if (handled && jni_log) fprintf(stderr, "[jni] %s field %s -> %s\n", jni_names[idx], fn, idx == 95 ? (ro && ro->name ? ro->name : "null") : "(int)");
    return handled;
}

void jni_dispatch(Ctx *c, int idx) {
    const char *n = jni_names[idx];
    switch (idx) {
    case 4: RET(0x10006); return;                                                   /* GetVersion */
    case 6: { const char *cn = (const char *)P(1);
        if (cn && class_absent_on_device(cn)) {
            static JObj *cnfe; if (!cnfe) cnfe = jnew(K_CLASS, NULL, "java/lang/ClassNotFoundException", NULL);
            jni_pending_exc = cnfe;
            if (jni_log) fprintf(stderr, "[jni] FindClass %s -> NULL (ClassNotFoundException, as on a stock device)\n", cn);
            RET(0); return; }
        JObj *k = find_class(cn); if (jni_log) fprintf(stderr, "[jni] FindClass %s\n", cn); RET((uintptr_t)k); return; }
    case 10: RET(0); return;                                                         /* GetSuperclass */
    case 11: RET(1); return;                                                         /* IsAssignableFrom */
    case 15: RET((uintptr_t)jni_pending_exc); return;                                 /* ExceptionOccurred */
    case 16: jni_pending_exc = NULL; return;                                          /* ExceptionDescribe (prints, then clears) */
    case 17: jni_pending_exc = NULL; return;                                          /* ExceptionClear */
    case 18: fprintf(stderr, "[jni] FatalError: %s\n", (char *)P(1)); abort();
    case 19: RET(0); return; case 20: RET(A(1)); return;                             /* Push/PopLocalFrame */
    case 21: case 25: case 226: RET(A(1)); return;                                    /* NewGlobalRef / NewLocalRef / NewWeakGlobalRef */
    case 22: case 23: case 227: return;                                               /* Delete*Ref */
    case 24: RET(A(1) == A(2)); return;                                               /* IsSameObject */
    case 26: RET(0); return;                                                         /* EnsureLocalCapacity */
    case 31: { JObj *o = J(A(1)); RET((uintptr_t)(o && o->cls ? o->cls : find_class("java/lang/Object"))); return; }
    case 32: RET(1); return;                                                         /* IsInstanceOf */
    case 33: case 113: case 94: case 144: {                                           /* Get(Static)MethodID / FieldID */
        JObj *k = J(A(1)); int st = idx == 113 || idx == 144; int kind = (idx == 33 || idx == 113) ? K_METHOD : K_FIELD;
        if (jni_log) fprintf(stderr, "[jni] %s %s.%s %s\n", n, k ? k->name : "?", (char *)P(2), (char *)P(3));
        RET((uintptr_t)member(kind, k, P(2), P(3), st)); return; }
    case 167: { JObj *s = jnew(K_STRING, find_class("java/lang/String"), P(1), NULL); RET((uintptr_t)s); return; } /* NewStringUTF */
    case 168: { JObj *s = J(A(1)); RET(s && s->name ? strlen(s->name) : 0); return; }
    case 169: { JObj *s = J(A(1)); if (A(2)) st8(A(2), 0); RET((uintptr_t)(s && s->name ? s->name : "")); return; }
    case 170: return;                                                                /* ReleaseStringUTFChars */
    case 221: {                                                                      /* GetStringUTFRegion(str, start, len, buf) */
        JObj *s = J(A(1)); const char *t = s && s->name ? s->name : ""; size_t l = strlen(t), st = (size_t)A(2), n = (size_t)A(3);
        if (st > l) st = l; if (st + n > l) n = l - st;
        memcpy(P(4), t + st, n); ((char *)P(4))[n] = 0; return; }
    case 165: {                                                                      /* GetStringChars: UTF-16 copy (ASCII/Latin-1 text) */
        JObj *s = J(A(1)); const char *t = s && s->name ? s->name : ""; size_t l = strlen(t);
        uint16_t *u = malloc((l + 1) * 2); for (size_t i = 0; i <= l; i++) u[i] = (uint8_t)t[i];
        if (A(2)) st8(A(2), 1); RET((uintptr_t)u); return; }
    case 166: free(P(2)); return;                                                    /* ReleaseStringChars */
    case 220: {                                                                      /* GetStringRegion(str, start, len, jchar *buf) */
        JObj *s = J(A(1)); const char *t = s && s->name ? s->name : ""; size_t l = strlen(t), st = (size_t)A(2), n = (size_t)A(3);
        if (st > l) st = l; if (st + n > l) n = l - st;
        for (size_t i = 0; i < n; i++) st16(A(4) + 2 * i, (uint8_t)t[st + i]); return; }
    case 163: {                                                                      /* NewString(jchar *, len) */
        const uint16_t *u = P(1); size_t n = (size_t)A(2); char *t = malloc(n + 1);
        for (size_t i = 0; i < n; i++) t[i] = u[i] < 128 ? (char)u[i] : '?'; t[n] = 0;
        JObj *o = jnew(K_STRING, find_class("java/lang/String"), t, NULL); free(t); RET((uintptr_t)o); return; }
    case 164: { JObj *s = J(A(1)); RET(s && s->name ? strlen(s->name) : 0); return; }
    case 171: { JObj *o = J(A(1)); RET(o ? o->len : 0); return; }                     /* GetArrayLength */
    case 215: {                                                                       /* RegisterNatives(env, cls, methods, n) */
        JObj *k = J(A(1)); uint64_t m = A(2); int cnt = (int)A(3);
        for (int i = 0; i < cnt && rt_nnatives < 2048; i++) {
            Native *nv = &rt_natives[rt_nnatives++];
            snprintf(nv->cls, sizeof nv->cls, "%s", k ? k->name : "?");
            snprintf(nv->name, sizeof nv->name, "%s", (char *)HP(ld64(m + 24 * i)));
            snprintf(nv->sig, sizeof nv->sig, "%s", (char *)HP(ld64(m + 24 * i + 8)));
            nv->fn = ld64(m + 24 * i + 16);
            if (jni_log) fprintf(stderr, "[jni] RegisterNatives %s.%s %s -> 0x%llx\n", nv->cls, nv->name, nv->sig, (unsigned long long)(nv->fn - rt_img_base));
        }
        RET(0); return; }
    case 216: RET(0); return; case 217: case 218: RET(0); return;                     /* Unregister, Monitor* */
    case 219: st64(A(1), rt_java_vm); RET(0); return;                                 /* GetJavaVM */
    case 228: RET(jni_pending_exc ? 1 : 0); return;                                   /* ExceptionCheck */
    case 172: {                                                                      /* NewObjectArray(len, cls, init) */
        size_t ln = (size_t)A(1); JObj *init = J(A(3));
        JObj *o = jnew(K_ARRAY, find_class("[Ljava/lang/Object;"), "[Ljava/lang/Object;", NULL);
        o->data = calloc(ln ? ln : 1, sizeof(JObj *)); o->len = ln;
        if (o->data && init) for (size_t i = 0; i < ln; i++) ((JObj **)o->data)[i] = init;
        RET((uintptr_t)o); return; }
    case 173: {                                                                      /* GetObjectArrayElement(array, index) */
        JObj *a = J(A(1)); long i = (long)A(2);
        RET((a && a->data && i >= 0 && (size_t)i < a->len) ? (uintptr_t)((JObj **)a->data)[i] : 0); return; }
    case 174: {                                                                      /* SetObjectArrayElement(array, index, val) */
        JObj *a = J(A(1)); long i = (long)A(2);
        if (a && a->data && i >= 0 && (size_t)i < a->len) ((JObj **)a->data)[i] = J(A(3));
        return; }
    case 175: case 176: case 177: case 178: case 179: case 180: case 181: case 182: { /* New{Boolean,Byte,Char,Short,Int,Long,Float,Double}Array */
        static const int esz[8] = { 1, 1, 2, 2, 4, 8, 4, 8 };
        static const char *const roles[8] = { "[Z", "[B", "[C", "[S", "[I", "[J", "[F", "[D" };
        int k = idx - 175; size_t ln = (size_t)A(1);
        JObj *o = jnew(K_ARRAY, find_class(roles[k]), roles[k], NULL);
        o->data = calloc(ln ? ln : 1, (size_t)esz[k]); o->len = ln;
        RET((uintptr_t)o); return; }
    case 183: case 184: case 185: case 186: case 187: case 188: case 189: case 190:  /* Get{Boolean..Double}ArrayElements */
        { JObj *a = J(A(1)); if (A(2)) st8(A(2), 0); RET(a ? (uintptr_t)a->data : 0); return; }
    case 191: case 192: case 193: case 194: case 195: case 196: case 197: case 198: return;  /* Release{Boolean..Double}ArrayElements */
    case 199: case 200: case 201: case 202: case 203: case 204: case 205: case 206: {   /* Get{Boolean..Double}ArrayRegion(array, start, len, buf) */
        static const int esz[8] = { 1, 1, 2, 2, 4, 8, 4, 8 }; int es = esz[idx - 199];
        JObj *a = J(A(1)); long st = (long)A(2), ln = (long)A(3);
        if (a && a->data && st >= 0 && ln >= 0 && (size_t)(st + ln) <= a->len)
            for (long k = 0; k < ln * es; k++) st8(A(4) + k, ((uint8_t *)a->data)[st * es + k]);
        else if (jni_log) fprintf(stderr, "[jni] %s: array %p (length %zu) start %ld count %ld out of range\n", n, (void *)a, a ? a->len : 0, st, ln);
        return; }
    case 207: case 208: case 209: case 210: case 211: case 212: case 213: case 214: {   /* Set{Boolean..Double}ArrayRegion(array, start, len, buf) */
        static const int esz[8] = { 1, 1, 2, 2, 4, 8, 4, 8 }; int es = esz[idx - 207];
        JObj *a = J(A(1)); long st = (long)A(2), ln = (long)A(3);
        if (a && a->data && st >= 0 && ln >= 0 && (size_t)(st + ln) <= a->len)
            memcpy(a->data + st * es, P(4), (size_t)(ln * es));
        return; }
    case 222: { JObj *a = J(A(1)); if (A(2)) st8(A(2), 0); RET(a ? (uintptr_t)a->data : 0); return; } /* GetPrimitiveArrayCritical */
    case 223: return;                                                                  /* ReleasePrimitiveArrayCritical */
    case 232: RET(1); return;                                                         /* GetObjectRefType: local */
    }
    if (!strncmp(n, "Call", 4) || !strncmp(n, "NewObject", 9)) {
        JObj *m = J(!strncmp(n, "NewObject", 9) ? A(2) : A(2));
        jni_cur_call = n;
        if (strncmp(n, "NewObject", 9) && strncmp(n, "CallNonvirtual", 14) && java_answer(c, J(A(1)), m)) return;
        /* diagnostic: the protector finishes the app's task and exits when its environment check fails; log who asks */
        if (m && m->name && (!strcmp(m->name, "finishAndRemoveTask") || !strcmp(m->name, "finish") || !strcmp(m->name, "onBackPressed")))
            rt_report_caller(c, m->name);
        if (jni_log) fprintf(stderr, "[jni] %s %s.%s %s -> default\n", n, m && m->cls ? m->cls->name : "?", m ? m->name : "?", m && m->sig ? m->sig : "");
        ret_default_for_call(c, idx); return;
    }
    if ((idx == 95 || idx == 96 || idx == 100 || idx == 101 || idx == 102 || idx == 145 || idx == 150) && java_field(c, idx, J(A(1)), J(A(2)))) return;
    if (!strncmp(n, "Get", 3) && strstr(n, "Field")) {
        JObj *f = J(A(2)); if (jni_log) fprintf(stderr, "[jni] %s %s.%s -> default\n", n, f && f->cls ? f->cls->name : "?", f ? f->name : "?");
        c->x[0] = 0; c->v[0] = vzero(); return;
    }
    if (!strncmp(n, "Set", 3) && strstr(n, "Field")) { return; }
    fprintf(stderr, "[jni] unimplemented JNI function %s (#%d)\n", n, idx);
    rt_trap(c, 0, n);
}

/* host-side helpers for the boot sequence */
uint64_t rt_jni_new_string(const char *s) { return (uint64_t)(uintptr_t)jnew(K_STRING, find_class("java/lang/String"), s, NULL); }
uint64_t rt_jni_new_empty_obj_array(void) {
    JObj *a = jnew(K_ARRAY, find_class("[Ljava/lang/Object;"), "[Ljava/lang/Object;", NULL);
    a->len = 0;
    return (uint64_t)(uintptr_t)a;
}
uint64_t rt_jni_new_forge_product_array(int only_subs) {
    saoub_shop_refresh_catalog();
    int total = saoub_shop_count();
    JObj *els[64];
    size_t n = 0;
    for (int i = 0; i < total && n < 64; i++) {
        const ForgeProduct *fp = saoub_shop_get(i);
        if (!fp) continue;
        int is_sub = (fp->product_type == 2);
        if (only_subs ? !is_sub : is_sub) continue;
        JObj *po = jrole_("net/gree/gamelib/payment/shop/Product");
        po->data = (uint8_t *)malloc(sizeof(ForgeProduct));
        if (po->data) memcpy(po->data, fp, sizeof(ForgeProduct));
        po->len = sizeof(ForgeProduct);
        els[n++] = po;
    }
    return (uint64_t)(uintptr_t)jhandles_("[Lnet/gree/gamelib/payment/shop/Product;", els, n);
}
uint64_t rt_jni_new_forge_order(const ForgeProduct *fp) {
    JObj *oo = jrole_("net/gree/gamelib/payment/shop/Order");
    oo->data = (uint8_t *)calloc(1, sizeof(ForgeProduct));
    if (oo->data && fp) memcpy(oo->data, fp, sizeof(ForgeProduct));
    oo->len = sizeof(ForgeProduct);
    return (uint64_t)(uintptr_t)oo;
}
uint64_t rt_jni_new_object(const char *cls) { return (uint64_t)(uintptr_t)jnew(K_OBJECT, find_class(cls), cls, NULL); }
/* a Java primitive array ("[I", "[F", ...) holding count elements of elem_size bytes */
uint64_t rt_jni_new_array(const char *role, const void *data, size_t elem_size, size_t count) {
    JObj *o = jnew(K_ARRAY, find_class(role), role, NULL);
    o->data = calloc(count ? count : 1, elem_size); if (o->data && data) memcpy(o->data, data, count * elem_size); o->len = count;
    return (uint64_t)(uintptr_t)o;
}
