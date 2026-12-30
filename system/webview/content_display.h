#pragma once

/* Engine-side display-list builder (E8): turns a laid-out webengine_tree into
 * a serialized WEBVIEW_MSG_FRAME payload for the UI process. Neutral C: builds
 * into /system/webview_content.sxe and host tests. */

#include "content_ipc.h"
#include "engine/webengine_box.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct webview_display_params {
    uint32_t page_id;
    uint32_t frame_seq;
    int32_t layout_width;
    int32_t layout_height;
    uint32_t field_color; /* fallback canvas color behind transparent root (SXGUI_COLOR_FIELD) */
    bool show_source;
    bool scripting_active;
    bool has_timers;
    const char *title;
    const char *script_error;
    /* Maps engine face id (from webengine_fonts) to WEBVIEW_FACE_*. */
    uint8_t (*map_face)(int engine_face);
};

/* Builds a malloc'd WEBVIEW_MSG_FRAME payload from a laid-out `tree`, or NULL
 * on out-of-memory / size cap overflow. */
uint8_t *webview_display_encode_frame(const struct webengine_tree *tree,
                                      const struct webview_display_params *params,
                                      size_t *out_size);
