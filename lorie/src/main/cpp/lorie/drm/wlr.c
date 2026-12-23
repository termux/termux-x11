/*
 * Emulates no kernel subsystem: interposes wlroots, which renders XRGB8888 unless the compositor asks otherwise,
 * to make it use the R/B order Android takes as is.
 *
 * Concessions: overrides the compositor's XRGB/ARGB choice and relies on the layout of wlr_output_state, whose
 * first field is the mask of committed state.
 */

#include "shim.h"
#include <dlfcn.h>
#include <stdbool.h>
#include "protocol.h"

#define WLR_OUTPUT_STATE_RENDER_FORMAT (1u << 7)

struct wlr_output_state;

static uint32_t android_order(uint32_t format)
{
	switch (format) {
	case DRM_FMT_XRGB8888: return DRM_FMT_XBGR8888;
	case DRM_FMT_ARGB8888: return DRM_FMT_ABGR8888;
	default: return format;
	}
}

void wlr_output_state_set_render_format(struct wlr_output_state *state, uint32_t format)
{
	static void (*next)(struct wlr_output_state *, uint32_t);
	if (!next) next = dlsym(RTLD_NEXT, "wlr_output_state_set_render_format");
	next(state, android_order(format));
}

void wlr_output_state_set_enabled(struct wlr_output_state *state, bool enabled)
{
	static void (*next)(struct wlr_output_state *, bool);
	if (!next) next = dlsym(RTLD_NEXT, "wlr_output_state_set_enabled");
	next(state, enabled);
	if (enabled && !(*(uint32_t *)state & WLR_OUTPUT_STATE_RENDER_FORMAT))
		wlr_output_state_set_render_format(state, DRM_FMT_XRGB8888);
}
