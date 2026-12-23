#pragma once
#include <stdint.h>

/* Protocol between `termux-x11 --drm` and liblorie-drm-shim.so, a SEQPACKET socket in the abstract namespace */

#define DRMD_SOCKET "\0lorie-drm"

#define DRM_FMT_XRGB8888 0x34325258
#define DRM_FMT_ARGB8888 0x34325241
#define DRM_FMT_XBGR8888 0x34324258
#define DRM_FMT_ABGR8888 0x34324241

enum { DRMD_INPUT_KEYBOARD, DRMD_INPUT_POINTER, DRMD_INPUT_TOUCHSCREEN, DRMD_INPUT_TABLET, DRMD_INPUT_COUNT };

/*
 * HELLO: shim -> daemon, answered with MODE once the activity reported its size; id = 1 in that answer when the
 * connection became the DRM master (granted to the first connection while nobody holds it).
 * MODE: w, h, stride = refresh in mHz; sent again whenever the activity size changes.
 * MASTER: shim -> daemon, id = 1 asks for the master (SET_MASTER), id = 0 gives it up (DROP_MASTER);
 * the daemon answers with MASTER, id = 0 or an errno (EBUSY while another connection holds the master).
 * Only the master connection's ADD, DEL and FLIP take effect and only it receives INPUT and size changes.
 * ADD: id, w, h, stride in pixels, format; the AHardwareBuffer follows through AHardwareBuffer_sendHandleToUnixSocket.
 * DEL: id. FLIP: id. DONE: daemon -> shim when the flipped buffer is shown and the previous one released; w = status.
 * INPUT: daemon -> shim, id = device, w = type, h = code, stride = value as int32_t; absolute positions span 0..DRMD_ABS_MAX.
 */

#define DRMD_ABS_MAX 32767
enum { DRMD_HELLO = 1, DRMD_MODE, DRMD_ADD, DRMD_DEL, DRMD_FLIP, DRMD_DONE, DRMD_INPUT, DRMD_MASTER };

struct drmd_msg {
    uint32_t type, id, w, h, stride, format;
    uint64_t modifier, seq;
};
