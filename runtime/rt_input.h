/* rt_input.h - host input (mouse, wheel, keyboard) turned into Android touch / key events.
 * shims_window.c queues events from the window thread; main.c delivers them to GameActivity as
 * onTouchEventNative(MotionEvent) / onKeyDownNative / onKeyUpNative(KeyEvent); jni.c answers the getters. */
#pragma once
#include <stdint.h>

/* one queued host event */
enum { RT_IN_TOUCH = 0, RT_IN_KEY = 1, RT_IN_MOUSE = 2 };   /* mouse: action = Android action (7 hover, 8 scroll, 11/12 button press/release), meta = buttons held, scan = action button, repeat = wheel notches */
typedef struct {
    int type;               /* RT_IN_TOUCH / RT_IN_KEY */
    int action;             /* touch: 0 down, 1 up, 2 move, 3 cancel (per finger); key: 0 down, 1 up */
    int id;                 /* touch: finger (pointer id); key: Android keycode */
    float x, y;             /* touch: client pixels */
    int uni, meta, scan, repeat;  /* key: unicode char, Android meta state, scan code, repeat count */
    int64_t t_ms;           /* CLOCK_MONOTONIC ms when it happened */
    int64_t due_ms;         /* not delivered before this time (spreads synthesized gestures over frames) */
} RtInputEv;
int rt_input_next(RtInputEv *e, int64_t now_ms);   /* 1 = got one (FIFO; stops at the first event not yet due) */

/* the event currently being delivered, as the synthetic MotionEvent / KeyEvent report it */
#define RT_MAX_PTR 4
struct RtTouch { int action, idx, nptr; int ids[RT_MAX_PTR]; float xs[RT_MAX_PTR], ys[RT_MAX_PTR]; int64_t down_ms, ev_ms; };
extern struct RtTouch rt_touch;
struct RtKey { int action, code, uni, meta, scan, repeat; int64_t down_ms, ev_ms; int src, dev; };   /* src/dev 0 = keyboard */
extern struct RtKey rt_key;
/* gamepad: while active, the synthetic MotionEvent is a joystick event (SOURCE_JOYSTICK, ACTION_MOVE) of device dev */
#define RT_PAD_AXES 48
struct RtPad { int active, dev; float axis[RT_PAD_AXES]; int64_t ev_ms; };
extern struct RtPad rt_pad;
int rt_pad_read(int slot, uint16_t *buttons, float axes[6]);   /* shims_window.c (XInput): 1 = connected */

/* keyboard + mouse (match mode): while active, the synthetic MotionEvent is a mouse event (SOURCE_MOUSE) of device dev
 * with an absolute position that keeps adding the raw mouse movement (Paddleboat reads X / Y and the button state). */
struct RtMouse { int active, dev, action, abtn, buttons; float x, y, vs, hs; int64_t ev_ms, down_ms; };
extern struct RtMouse rt_mouse;
void rt_mouse_deltas(float *dx, float *dy);   /* shims_window.c: raw movement since the last call (captured mode only) */
void rt_kbm_capture(int want);                /* shims_window.c: grab the mouse (hidden, clipped, raw input) while want */
int rt_kbm_captured(void);
