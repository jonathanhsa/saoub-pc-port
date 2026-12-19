/* rt_dev.h - development tools on / off. A release build (build.py --release, used by the launcher's Install) defines
 * WZM_RELEASE: the flag-file tools (Lua console, peek, dvar dump/set, live settings, screenshot, RenderDoc capture,
 * quit flag), the RenderDoc layer, the test controller, the upload check, the submit wait and similar test switches are
 * then not compiled in. */
#ifndef RT_DEV_H
#define RT_DEV_H
#ifdef WZM_RELEASE
#define WZM_DEV 0
#else
#define WZM_DEV 1
#endif
/* WZM_OLDMAPS: CLASSIC MAPS (maps converted from an older game version, installed from the launcher). On in
 * release builds too since WZM-RC46 (2026-12-10). */
#ifndef WZM_OLDMAPS
#define WZM_OLDMAPS 1
#endif
#endif
