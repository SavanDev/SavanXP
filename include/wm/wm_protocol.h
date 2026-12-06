#pragma once

#include "abi/savanxp_abi.h"

/*
 * WM <-> client protocol, version 5 (docs/desktop/DESKTOP_ARCHITECTURE.md,
 * docs/desktop/WM_SUBSYSTEM.md#descriptor-budget).
 *
 * A process gets a window by connecting to the WM's port, not by inheriting
 * channels from it: any process can connect, whoever started it (the desktop,
 * Program Manager, a shell, another program).
 *
 *   1. sxn_port_connect(SAVANXP_WM_PORT_NAME) gives the client two pipes: one
 *      to write to the WM (the request pipe) and one to read from it (the
 *      event pipe).
 *   2. The client writes a struct savanxp_wm_hello on the request pipe: the
 *      launch flags its own .sxe declares (a low-resolution fullscreen
 *      program sizes its surface differently) and whether it wants its input
 *      on a ring.
 *   3. The WM answers on the event pipe with a SAVANXP_WM_EVENT_WELCOME record
 *      (savanxp_wm_welcome). With status 0, the handles are already queued on
 *      that pipe, in this order: the surface section, the wake event, the
 *      session's submit event, then the input ring (if asked), then the
 *      window list section (for the shell, wm/wm_shell_protocol.h), then the
 *      WM's request event (if asked, SAVANXP_WM_HELLO_REQUEST_EVENT). A SUN
 *      shell asks for the ring and gets both.
 *
 * From then on everything is as in v4:
 *
 *   - the surface section holds the header, the dirty-rect batches, the
 *     pixels, and the client's requests to the WM (savanxp_wm_client_requests:
 *     cursor shape, size hint, owned windows, presentation);
 *   - the event pipe carries savanxp_wm_event records -- keyboard of the focused
 *     window and pointer in coordinates local to the window `window_id` names
 *     -- and, in its handle queue, the sections of owned windows;
 *   - the wake event is set when composed_sequence or retired_sequence
 *     advances and when the WM sets the shutdown flag in the header;
 *   - the submit event, one for the whole session, is set by the client after
 *     it publishes a frame. It is compositord's: frames wake compositord, not
 *     the WM (docs/desktop/DESKTOP_ARCHITECTURE.md#frames);
 *   - the request event, also one for the session, is set after a request in
 *     the header. A client that did not ask for it sets the submit event
 *     instead, and the WM sees its requests on its next tick.
 *
 * What it costs the WM: two descriptors per process (the write end of the
 * event pipe and the wake event); the section is closed once mapped and the
 * request pipe once the hello is read, except the shell's, which carries its
 * requests. Every channel is paid per window against the 64-handle table of
 * windowd, which is why everything else travels in the header.
 *
 * A v4 client -- one that expects channels on fixed descriptors -- finds none
 * and fails in gfx_open. External programs built against the SDK, such as
 * doomgeneric, must be rebuilt.
 *
 * The structs are shared with the native subsystem (they are the contract on
 * the wire, in include/abi/savanxp_abi.h); include/sxn/sxnwm.h is the native
 * client side and gfx_impl.inc the POSIX one. This header belongs to neither
 * subsystem: it lives in include/wm with the shell protocol, and the POSIX SDK
 * keeps savanxp/wm_protocol.h as a forwarding header.
 */

#define SAVANXP_WM_PORT_NAME "windowd"

/* How long a client waits for the welcome before giving up. */
#define SAVANXP_WM_CONNECT_TIMEOUT_MS 5000

/* Bounded snapshot read: retry on a later event-loop pass if publication is
 * in progress. Older servers have no tail and return ENOSYS. */
static inline long savanxp_wm_query_pointer_state(
    const struct savanxp_gpu_client_surface_header* header,
    struct savanxp_wm_desktop_pointer* out, uint32_t* flags) {
    if (!header || !out) return -SAVANXP_EINVAL;
    if (header->reserved1 != SAVANXP_WM_DESKTOP_POINTER_MAGIC) return -SAVANXP_ENOSYS;
    const volatile struct savanxp_wm_desktop_pointer* source = &header->desktop_pointer;
    for (int retry = 0; retry < 8; ++retry) {
        const uint32_t sequence = source->sequence;
        if (sequence & 1u) continue;
        __asm__ volatile("" ::: "memory");
        out->sequence = sequence;
        out->x = source->x; out->y = source->y;
        out->origin_x = source->origin_x; out->origin_y = source->origin_y;
        out->buttons = source->buttons;
        out->width = source->width; out->height = source->height;
        if (flags) *flags = *(const volatile uint32_t*)&header->flags;
        __asm__ volatile("" ::: "memory");
        if (sequence == source->sequence) return 0;
    }
    return -SAVANXP_EAGAIN;
}

static inline long savanxp_wm_query_pointer(
    const struct savanxp_gpu_client_surface_header* header,
    struct savanxp_wm_desktop_pointer* out) {
    return savanxp_wm_query_pointer_state(header, out, 0);
}
