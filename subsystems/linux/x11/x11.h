#pragma once

/* Bounded X11 core engine. No sockets, system calls or window-manager ABI;
 * the host TCP harness and the SUN server supply the same callbacks. */
#include <stddef.h>
#include <stdint.h>
#include "sxgfx/gfx2d.h"

#define SX11_MAX_REQUEST 65536u
#define SX11_MAX_WINDOWS 16
#define SX11_MAX_PROPERTIES 64
#define SX11_MAX_PROPERTY_BYTES 4096u
#define SX11_MAX_GCS 32
#define SX11_MAX_BUTTON_GRABS 128
#define SX11_MAX_PIXMAPS 8
/* The Xt startup and core font properties share this per-client budget. */
#define SX11_MAX_ATOMS 128
#define SX11_MAX_FONTS 16
#define SX11_MAX_CURSORS 16
#define SX11_CURSOR_MAX_EDGE 32
#define SX11_ROOT 0x100u
#define SX11_FIRST_KEYCODE 8u
#define SX11_LAST_KEYCODE 255u
#define SX11_SPECIAL_KEYCODE 128u

struct sx11_window {
    uint32_t id, parent, event_mask, background;
    int16_t x, y;
    uint16_t width, height, border;
    int mapped, delete_protocol, close_sent, background_defined;
    uint8_t bit_gravity;
    uint8_t cursor_slot; /* pool index plus one; zero inherits the parent */
    char title[128];
    struct sx_bitmap bitmap;
    void* host;
};
struct sx11_pixmap { uint32_t id; uint16_t width, height, refs; uint8_t depth; struct sx_bitmap bitmap; };
struct sx11_gc {
    uint32_t id, foreground, background, depth;
    int16_t stipple_x, stipple_y;
    uint8_t fill_style, font_face;
    struct sx11_pixmap* stipple;
};
struct sx11_button_grab { uint32_t window; uint16_t mask, modifiers; uint8_t button, owner_events; };
struct sx11_property {
    uint32_t window, name, type;
    size_t size;
    uint8_t format;
    unsigned char* data;
};
struct sx11_atom { char name[128]; uint32_t id; };
struct sx11_font { uint32_t id; uint8_t face; };
struct sx11_cursor {
    uint32_t id;
    uint8_t refs, glyph, width, height, hotspot_x, hotspot_y;
    uint16_t foreground[3], background[3];
    uint32_t source[SX11_CURSOR_MAX_EDGE], mask[SX11_CURSOR_MAX_EDGE];
};
struct sx11_ops {
    /* send must preserve all bytes in order or fail the connection. */
    int (*send)(void*, const void*, size_t);
    int (*map)(void*, struct sx11_window*);
    void (*destroy)(void*, struct sx11_window*);
    void (*present)(void*, struct sx11_window*);
    int (*pointer)(void*, struct sx11_window*, int*, int*, int*, int*, unsigned*);
    uint32_t (*clock_ms)(void*);
};
struct sx11_client {
    struct sx11_ops ops;
    void* host;
    uint16_t screen_width, screen_height, sequence;
    int setup, failed;
    uint32_t pointer_window, focus_window, pointer_press_window;
    int pointer_root_x, pointer_root_y, surface_x, surface_y;
    uint16_t input_state;
    size_t used;
    unsigned char input[SX11_MAX_REQUEST];
    struct sx11_window windows[SX11_MAX_WINDOWS];
    struct sx11_button_grab active_grab, button_grabs[SX11_MAX_BUTTON_GRABS];
    struct sx11_gc gcs[SX11_MAX_GCS];
    struct sx11_pixmap pixmaps[SX11_MAX_PIXMAPS];
    struct sx11_property properties[SX11_MAX_PROPERTIES];
    struct sx11_atom atoms[SX11_MAX_ATOMS];
    struct sx11_font fonts[SX11_MAX_FONTS];
    struct sx11_cursor cursors[SX11_MAX_CURSORS];
};
void sx11_init(struct sx11_client*, const struct sx11_ops*, void*, uint16_t, uint16_t);
/* Arbitrary stream fragments; 0 on success, -1 after a fatal framing/I/O error. */
int sx11_feed(struct sx11_client*, const void*, size_t);
/* A clean stream end must have neither a partial setup nor partial request. */
int sx11_finish(struct sx11_client*);
void sx11_destroy(struct sx11_client*);
int sx11_resize(struct sx11_client*, uint32_t, uint16_t, uint16_t);
int sx11_close_window(struct sx11_client*, uint32_t);
/* Host coordinates are root-relative; hit excludes native chrome/occlusion.
 * The bridge owns native focus and routes keys only from the window manager. */
int sx11_input_snapshot(struct sx11_client*, uint32_t top, int root_x, int root_y,
    int surface_x, int surface_y, int hit, int focused, uint16_t buttons, uint32_t time);
void sx11_pointer_wheel(struct sx11_client*, int ticks, uint32_t time);
uint8_t sx11_ascii_keycode(uint32_t character);
int sx11_key(struct sx11_client*, uint8_t keycode, int down, uint8_t modifiers, uint32_t time);

/* Cursor inherited by the frontmost mapped descendant under this local point. */
const struct sx11_cursor* sx11_cursor_at(const struct sx11_client*, uint32_t, int, int);

/* Composite mapped descendants onto a top-level bitmap supplied by the host. */
void sx11_composite(struct sx11_client*, uint32_t, uint32_t*, unsigned, unsigned, unsigned);
