/* X11 protocol encoding follows the X Consortium core protocol, X11R7.7.
 * Only the measured Linux desktop profiles are implemented.
 * Malformed requests never reach a host callback or a drawing primitive. */
#include "x11.h"
#include <stdlib.h>
#include <string.h>

static uint16_t u16(const unsigned char* p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const unsigned char* p) { return (uint32_t)u16(p) | (uint32_t)u16(p + 2) << 16; }
static void w16(unsigned char* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void w32(unsigned char* p, uint32_t v) { w16(p, v); w16(p + 2, v >> 16); }
static size_t padded(size_t n) { return (n + 3) & ~(size_t)3; }
enum {
    SX11_KEY_PRESS_MASK = 1u << 0,
    SX11_KEY_RELEASE_MASK = 1u << 1,
    SX11_BUTTON_PRESS_MASK = 1u << 2,
    SX11_BUTTON_RELEASE_MASK = 1u << 3,
    SX11_POINTER_MOTION_MASK = 1u << 6,
    SX11_BUTTON_MOTION_MASK = 1u << 13,
    SX11_BUTTON_MOTIONS = 31u << 8,
    SX11_ENTER_MASK = 1u << 4,
    SX11_LEAVE_MASK = 1u << 5,
    SX11_FOCUS_MASK = 1u << 21,
    SX11_PROPERTY_MASK = 1u << 22,
    SX11_GRAB_EVENTS = SX11_BUTTON_PRESS_MASK | SX11_BUTTON_RELEASE_MASK | SX11_ENTER_MASK | SX11_LEAVE_MASK |
        SX11_POINTER_MOTION_MASK | SX11_BUTTON_MOTION_MASK | SX11_BUTTON_MOTIONS,
};
static const uint32_t supported_events = SX11_KEY_PRESS_MASK | SX11_KEY_RELEASE_MASK |
    SX11_BUTTON_PRESS_MASK | SX11_BUTTON_RELEASE_MASK | SX11_POINTER_MOTION_MASK |
    SX11_BUTTON_MOTION_MASK | SX11_BUTTON_MOTIONS | SX11_ENTER_MASK | SX11_LEAVE_MASK | SX11_FOCUS_MASK | (1u << 15) | (1u << 17) | SX11_PROPERTY_MASK;
static unsigned bits(uint32_t value) { return __builtin_popcount(value); }
static int send_bytes(struct sx11_client* c, const void* p, size_t n) {
    if (!c->ops.send || c->ops.send(c->host, p, n)) { c->failed = 1; return -1; }
    return 0;
}
static void reply(struct sx11_client* c, unsigned char r[32]) {
    r[0] = 1; w16(r + 2, c->sequence); send_bytes(c, r, 32);
}
static int error(struct sx11_client* c, uint8_t code, uint32_t value, uint8_t op) {
    unsigned char r[32] = {0};
    r[1] = code; w16(r + 2, c->sequence); w32(r + 4, value); r[10] = op;
    return send_bytes(c, r, sizeof(r));
}
static unsigned window_slot(const struct sx11_client* c, uint32_t id) {
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i) if (id && c->windows[i].id == id) return i;
    return SX11_MAX_WINDOWS;
}
static struct sx11_window* window(struct sx11_client* c, uint32_t id) {
    const unsigned i = window_slot(c, id);
    return i < SX11_MAX_WINDOWS ? &c->windows[i] : 0;
}
static const struct sx11_window* input_window(const struct sx11_client* c, uint32_t id) {
    const unsigned i = window_slot(c, id);
    return i < SX11_MAX_WINDOWS ? &c->windows[i] : 0;
}
static struct sx11_gc* gc(struct sx11_client* c, uint32_t id) {
    for (unsigned i = 0; i < SX11_MAX_GCS; ++i) if (id && c->gcs[i].id == id) return &c->gcs[i];
    return 0;
}
static struct sx11_pixmap* pixmap(struct sx11_client* c, uint32_t id) {
    for (unsigned i = 0; i < SX11_MAX_PIXMAPS; ++i) if (id && c->pixmaps[i].id == id) return &c->pixmaps[i];
    return 0;
}
enum { FONT_NIL = 1, FONT_CURSOR, FONT_FIXED, FONT_FIXED_BOLD };
static struct sx11_font* font(struct sx11_client* c, uint32_t id);
enum { FILL_SOLID = 0, FILL_TILED = 1, FILL_STIPPLED = 2, FILL_OPAQUE_STIPPLED = 3 };
static void retire_pixmap(struct sx11_pixmap* pm) {
    if (pm->id || pm->refs) return;
    sx_bitmap_destroy(&pm->bitmap);
    memset(pm, 0, sizeof(*pm));
}
static void release_stipple(struct sx11_gc* g) {
    if (!g->stipple) return;
    --g->stipple->refs;
    retire_pixmap(g->stipple);
    g->stipple = 0;
}
// Both CreateGC and ChangeGC validate a complete update before applying it.
static uint8_t set_gc_values(struct sx11_client* c, struct sx11_gc* g, uint32_t mask,
                             const unsigned char* values, uint32_t* bad) {
    const uint32_t supported = (1u << 2) | (1u << 3) | (1u << 8) | (1u << 11) |
                               (1u << 12) | (1u << 13) | (1u << 14) | (1u << 16);
    if (mask & ~supported) { *bad = mask; return 2; }
    struct sx11_gc next = *g;
    for (unsigned bit = 0; bit <= 16; ++bit) if (mask & (1u << bit)) {
        const uint32_t value = u32(values); values += 4;
        switch (bit) {
        case 2: next.foreground = value; break;
        case 3: next.background = value; break;
        case 8:
            if (value > FILL_OPAQUE_STIPPLED) { *bad = value; return 2; }
            if (value == FILL_TILED) return 17;
            next.fill_style = value;
            break;
        case 11:
            next.stipple = pixmap(c, value);
            if (!next.stipple) { *bad = value; return 4; }
            if (next.stipple->depth != 1) return 8;
            break;
        case 12: next.stipple_x = (int16_t)value; break;
        case 13: next.stipple_y = (int16_t)value; break;
        case 14: {
            struct sx11_font* f = font(c, value);
            if (!f) { *bad = value; return 7; }
            // The face is immutable and lives for the server's lifetime, even
            // after its original resource ID is freed or reused.
            next.font_face = f->face;
            break;
        }
        case 16:
            // This profile has no copy requests that emit GraphicsExposure.
            if (value > 1) { *bad = value; return 2; }
            break;
        }
    }
    if (g->stipple != next.stipple) {
        if (next.stipple) ++next.stipple->refs;
        release_stipple(g);
    }
    *g = next;
    return 0;
}
static int valid_atom(struct sx11_client* c, uint32_t id) {
    if (id && id <= 68) return 1;
    for (unsigned i = 0; i < SX11_MAX_ATOMS; ++i) if (id && c->atoms[i].id == id) return 1;
    return 0;
}
static struct sx11_font* font(struct sx11_client* c, uint32_t id) {
    for (unsigned i = 0; i < SX11_MAX_FONTS; ++i)
        if (id && c->fonts[i].id == id) return &c->fonts[i];
    return 0;
}
static struct sx11_cursor* cursor(struct sx11_client* c, uint32_t id) {
    for (unsigned i = 0; i < SX11_MAX_CURSORS; ++i)
        if (id && c->cursors[i].id == id) return &c->cursors[i];
    return 0;
}
static int valid_id(struct sx11_client* c, uint32_t id) {
    return (id & ~0x1fffffu) == 0x200000u && !window(c, id) && !gc(c, id) &&
        !pixmap(c, id) && !font(c, id) && !cursor(c, id);
}
static void set_window_cursor(struct sx11_client* c, struct sx11_window* w, struct sx11_cursor* shape) {
    if (w->cursor_slot) --c->cursors[w->cursor_slot - 1].refs;
    w->cursor_slot = shape ? (uint8_t)(shape - c->cursors + 1) : 0;
    if (shape) ++shape->refs;
}
/* X11 core predefined atoms, indexed by their protocol IDs. */
static const char* const predefined_atoms[] = {
    0, "PRIMARY", "SECONDARY", "ARC", "ATOM", "BITMAP", "CARDINAL", "COLORMAP", "CURSOR",
    "CUT_BUFFER0", "CUT_BUFFER1", "CUT_BUFFER2", "CUT_BUFFER3",
    "CUT_BUFFER4", "CUT_BUFFER5", "CUT_BUFFER6", "CUT_BUFFER7",
    "DRAWABLE", "FONT", "INTEGER", "PIXMAP", "POINT", "RECTANGLE", "RESOURCE_MANAGER",
    "RGB_COLOR_MAP", "RGB_BEST_MAP", "RGB_BLUE_MAP", "RGB_DEFAULT_MAP", "RGB_GRAY_MAP", "RGB_GREEN_MAP", "RGB_RED_MAP",
    "STRING", "VISUALID", "WINDOW", "WM_COMMAND", "WM_HINTS", "WM_CLIENT_MACHINE",
    "WM_ICON_NAME", "WM_ICON_SIZE", "WM_NAME", "WM_NORMAL_HINTS", "WM_SIZE_HINTS", "WM_ZOOM_HINTS",
    "MIN_SPACE", "NORM_SPACE", "MAX_SPACE", "END_SPACE", "SUPERSCRIPT_X", "SUPERSCRIPT_Y",
    "SUBSCRIPT_X", "SUBSCRIPT_Y", "UNDERLINE_POSITION", "UNDERLINE_THICKNESS", "STRIKEOUT_ASCENT", "STRIKEOUT_DESCENT",
    "ITALIC_ANGLE", "X_HEIGHT", "QUAD_WIDTH", "WEIGHT", "POINT_SIZE", "RESOLUTION",
    "COPYRIGHT", "NOTICE", "FONT_NAME", "FAMILY_NAME", "FULL_NAME", "CAP_HEIGHT", "WM_CLASS", "WM_TRANSIENT_FOR",
};
_Static_assert(sizeof(predefined_atoms) / sizeof(*predefined_atoms) == 69, "X11 predefined atoms");
static const char* atom_name(const struct sx11_client* c, uint32_t id) {
    if (id < 69) return predefined_atoms[id];
    const unsigned slot = id - 69;
    return slot < SX11_MAX_ATOMS && c->atoms[slot].id == id ? c->atoms[slot].name : 0;
}
static uint32_t atom(struct sx11_client* c, const unsigned char* name, size_t length, int create) {
    for (unsigned i = 1; i < 69; ++i)
        if (strlen(predefined_atoms[i]) == length && !memcmp(name, predefined_atoms[i], length)) return i;
    for (unsigned i = 0; i < SX11_MAX_ATOMS; ++i)
        if (c->atoms[i].id && strlen(c->atoms[i].name) == length && !memcmp(name, c->atoms[i].name, length)) return c->atoms[i].id;
    if (create && length < sizeof(c->atoms[0].name)) for (unsigned i = 0; i < SX11_MAX_ATOMS; ++i) if (!c->atoms[i].id) {
        memcpy(c->atoms[i].name, name, length); c->atoms[i].name[length] = 0;
        return c->atoms[i].id = 69 + i;
    }
    return 0;
}
/* nil2 metrics from X.Org font-misc-misc 1.1.3 (public domain, see the
 * xterm profile). xterm uses it for a tiny icon label, not terminal text. */
static const char nil_xlfd[] = "-misc-nil-medium-r-normal--2-20-75-75-c-10-misc-fontspecific";
static int font_name_matches(const unsigned char* pattern, size_t length, const char* name) {
    size_t i = 0, retry = 0, star = 0, j = 0;
    while (name[j]) {
        unsigned ch = i < length ? pattern[i] : 0;
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        unsigned target = (unsigned char)name[j];
        if (target >= 'A' && target <= 'Z') target += 'a' - 'A';
        if (ch == '*' && i < length) { star = ++i; retry = j; }
        else if (i < length && (ch == '?' || ch == target)) { ++i; ++j; }
        else if (star) { i = star; j = ++retry; }
        else return 0;
    }
    while (i < length && pattern[i] == '*') ++i;
    return i == length;
}
static void nil_metrics(unsigned char* charinfo) {
    w16(charinfo + 2, 1); // right bearing
    w16(charinfo + 4, 1); // advance
    w16(charinfo + 6, 2); // ascent
}
static int query_nil_font(struct sx11_client* c) {
    static const struct { const char* name; const char* token; uint32_t number; } props[] = {
        {"FOUNDRY", "Misc", 0}, {"FAMILY_NAME", "Nil", 0},
        {"WEIGHT_NAME", "Medium", 0}, {"SLANT", "R", 0},
        {"SETWIDTH_NAME", "Normal", 0}, {"ADD_STYLE_NAME", "", 0},
        {"PIXEL_SIZE", 0, 2}, {"POINT_SIZE", 0, 20},
        {"RESOLUTION_X", 0, 75}, {"RESOLUTION_Y", 0, 75},
        {"SPACING", "C", 0}, {"AVERAGE_WIDTH", 0, 10},
        {"CHARSET_REGISTRY", "Misc", 0}, {"CHARSET_ENCODING", "FontSpecific", 0},
        {"UNDERLINE_POSITION", 0, 1}, {"DESTINATION", 0, 1}, {"FONT", nil_xlfd, 0},
        {"WEIGHT", 0, 10}, {"RESOLUTION", 0, 103}, {"X_HEIGHT", 0, 2}, {"QUAD_WIDTH", 0, 1}
    };
    enum { nprops = sizeof(props) / sizeof(props[0]), nchars = 256, header = 60 };
    unsigned char r[header + 8 * nprops + 12 * nchars] = {0};
    for (unsigned i = 0; i < nprops; ++i) {
        const uint32_t name = atom(c, (const unsigned char*)props[i].name, strlen(props[i].name), 1);
        const uint32_t value = props[i].token ?
            atom(c, (const unsigned char*)props[i].token, strlen(props[i].token), 1) : props[i].number;
        if (!name || (props[i].token && !value)) return error(c, 11, 0, 47);
        w32(r + header + 8 * i, name);
        w32(r + header + 8 * i + 4, value);
    }
    r[0] = 1; w16(r + 2, c->sequence); w32(r + 4, (sizeof(r) - 32) / 4);
    nil_metrics(r + 8); nil_metrics(r + 24);
    w16(r + 42, nchars - 1); w16(r + 46, nprops); w16(r + 52, 2); w32(r + 56, nchars);
    for (unsigned ch = 0; ch < nchars; ++ch)
        if (ch < 128 || ch >= 160) nil_metrics(r + header + 8 * nprops + 12 * ch);
    return send_bytes(c, r, sizeof(r));
}
struct cursor_glyph { uint8_t width, height; int8_t left, bottom, advance; uint32_t bits[32]; };
#include "cursor_font.inc"

#define CURSOR_GLYPHS (sizeof(cursor_glyphs) / sizeof(cursor_glyphs[0]))
static int glyph_pixel(const struct cursor_glyph* g, int x, int y) {
    const int col = x - g->left, row = g->bottom + g->height - 1 - y;
    return col >= 0 && col < g->width && row >= 0 && row < g->height &&
        ((g->bits[row] >> col) & 1u);
}
static int make_glyph_cursor(struct sx11_cursor* out, unsigned source, unsigned mask, int has_mask) {
    const struct cursor_glyph* glyph = &cursor_glyphs[source];
    const struct cursor_glyph* bounds = has_mask ? &cursor_glyphs[mask] : glyph;
    // Align the BDF glyph origins. A cursor's hotspot uses top-down pixels.
    const int hx = -bounds->left, hy = bounds->bottom + bounds->height;
    if (hx < 0 || hy < 0 || hx >= bounds->width || hy >= bounds->height ||
        bounds->width > SX11_CURSOR_MAX_EDGE || bounds->height > SX11_CURSOR_MAX_EDGE) return -1;
    memset(out, 0, sizeof(*out));
    out->glyph = source;
    out->width = bounds->width; out->height = bounds->height;
    out->hotspot_x = hx; out->hotspot_y = hy;
    for (unsigned y = 0; y < out->height; ++y) for (unsigned x = 0; x < out->width; ++x) {
        const int gx = (int)x - hx, gy = hy - 1 - (int)y;
        const uint32_t bit = UINT32_C(1) << x;
        if (!has_mask || glyph_pixel(bounds, gx, gy)) {
            out->mask[y] |= bit;
            if (glyph_pixel(glyph, gx, gy)) out->source[y] |= bit;
        }
    }
    return 0;
}
static void cursor_colours(struct sx11_cursor* out, const unsigned char* values) {
    for (unsigned i = 0; i < 3; ++i) {
        out->foreground[i] = u16(values + 2 * i);
        out->background[i] = u16(values + 6 + 2 * i);
    }
}
static void cursor_metrics(unsigned char* info, const int16_t v[5]) {
    for (unsigned i = 0; i < 5; ++i) w16(info + 2 * i, (uint16_t)v[i]);
}
static int query_cursor_font(struct sx11_client* c) {
    // These are the published cursor face's bounds and glyph bearings,
    // not the terminal font or the installed native cursor theme.
    enum { header = 60, props = 2 };
    unsigned char r[header + props * 8 + CURSOR_GLYPHS * 12] = {0};
    uint32_t keys[props] = {18, 61}; // FONT, COPYRIGHT
    const char* labels[props] = {"cursor", "These \"glyphs\" are unencumbered"};
    int16_t low[5], high[5];
    for (unsigned i = 0; i < CURSOR_GLYPHS; ++i) {
        const struct cursor_glyph* g = &cursor_glyphs[i];
        const int16_t v[5] = {g->left, g->left + g->width, g->advance, g->bottom + g->height, -g->bottom};
        for (unsigned j = 0; j < 5; ++j) {
            if (!i || v[j] < low[j]) low[j] = v[j];
            if (!i || v[j] > high[j]) high[j] = v[j];
        }
        cursor_metrics(r + header + props * 8 + 12 * i, v);
    }
    for (unsigned i = 0; i < props; ++i) {
        const uint32_t token = atom(c, (const unsigned char*)labels[i], strlen(labels[i]), 1);
        if (!token) return error(c, 11, 0, 47);
        w32(r + header + 8 * i, keys[i]); w32(r + header + 8 * i + 4, token);
    }
    r[0] = 1; w16(r + 2, c->sequence); w32(r + 4, (sizeof(r) - 32) / 4);
    cursor_metrics(r + 8, low); cursor_metrics(r + 24, high);
    w16(r + 42, CURSOR_GLYPHS - 1); w16(r + 46, props); r[51] = 1;
    w16(r + 52, 16); w16(r + 54, 17); w32(r + 56, CURSOR_GLYPHS);
    return send_bytes(c, r, sizeof(r));
}
static void event(struct sx11_client* c, unsigned char r[32], uint8_t type) {
    r[0] = type; w16(r + 2, c->sequence); send_bytes(c, r, 32);
}
static void expose(struct sx11_client* c, struct sx11_window* w) {
    if (!(w->event_mask & (1u << 15))) return;
    unsigned char r[32] = {0}; w32(r + 4, w->id); w16(r + 12, w->width); w16(r + 14, w->height);
    event(c, r, 12);
}
enum { FIXED_WIDTH = 6, FIXED_ASCENT = 11, FIXED_DESCENT = 2, FIXED_ROWS = FIXED_ASCENT + FIXED_DESCENT };
struct sx11_font_prop { const char* name; const char* token; uint32_t number; };
struct sx11_fixed_glyph { int8_t ink[5]; uint8_t rows[FIXED_ROWS], present; };
struct sx11_fixed_face {
    const char* xlfd;
    int16_t min_ink[5], max_ink[5];
    const struct sx11_font_prop* props;
    unsigned num_props;
    const struct sx11_fixed_glyph* glyphs;
};
#include "fixed_font.inc"

static const struct sx11_fixed_face* fixed_face(unsigned face) {
    return face == FONT_FIXED ? &fixed_normal : face == FONT_FIXED_BOLD ? &fixed_bold : 0;
}

static int query_fixed_font(struct sx11_client* c, const struct sx11_fixed_face* f) {
    enum { header = 60, glyph_count = 256, max_props = 24 };
    unsigned char r[header + 8 * max_props + 12 * glyph_count] = {0};
    const unsigned glyph_start = header + 8 * f->num_props;
    const unsigned length = glyph_start + 12 * glyph_count;
    r[0] = 1; w16(r + 2, c->sequence); w32(r + 4, (length - 32) / 4);
    cursor_metrics(r + 8, f->min_ink); cursor_metrics(r + 24, f->max_ink);
    w16(r + 42, glyph_count - 1);
    w16(r + 46, f->num_props);
    w16(r + 52, FIXED_ASCENT); w16(r + 54, FIXED_DESCENT); w32(r + 56, glyph_count);
    for (unsigned i = 0; i < f->num_props; ++i) {
        const struct sx11_font_prop* prop = &f->props[i];
        const uint32_t name = atom(c, (const unsigned char*)prop->name, strlen(prop->name), 1);
        const uint32_t value = prop->token ?
            atom(c, (const unsigned char*)prop->token, strlen(prop->token), 1) : prop->number;
        if (!name || (prop->token && !value)) return error(c, 11, 0, 47);
        w32(r + header + 8 * i, name); w32(r + header + 8 * i + 4, value);
    }
    for (unsigned ch = 0; ch < glyph_count; ++ch) if (f->glyphs[ch].present)
        for (unsigned j = 0; j < 5; ++j) w16(r + glyph_start + 12 * ch + 2 * j, f->glyphs[ch].ink[j]);
    return send_bytes(c, r, length);
}

static void image_text(struct sx_painter* painter, const struct sx11_fixed_face* f, const struct sx11_gc* g,
                       int x, int baseline, const unsigned char* text, unsigned count, unsigned stride) {
    const int top = baseline - FIXED_ASCENT;
    // ImageText is always opaque GXcopy, independent of the GC fill style.
    sx_painter_fill_rect(painter, sx_rect_make(x, top, count * FIXED_WIDTH, FIXED_ROWS), g->background);
    for (unsigned i = 0; i < count; ++i, x += FIXED_WIDTH, text += stride) {
        const unsigned code = stride == 1 ? text[0] : ((unsigned)text[0] << 8) | text[1];
        const struct sx11_fixed_glyph* glyph = &f->glyphs[0];
        if (code < 256 && f->glyphs[code].present) glyph = &f->glyphs[code];
        for (unsigned row = 0; row < FIXED_ROWS; ++row) {
            const unsigned mask = glyph->rows[row];
            for (unsigned col = 0; col < FIXED_WIDTH; ++col)
                if (mask & (1u << (FIXED_WIDTH - 1 - col)))
                    sx_painter_hline(painter, x + col, top + row, 1, g->foreground);
        }
    }
}

static int setup(struct sx11_client* c) {
    const unsigned char* p = c->input;
    if (p[0] != 'l' || u16(p + 2) != 11 || u16(p + 4) || u16(p + 6) || u16(p + 8)) return -1;
    unsigned char r[136] = {0};
    r[0] = 1; w16(r + 2, 11); w16(r + 6, (sizeof(r) - 8) / 4);
    w32(r + 8, 1); w32(r + 12, 0x200000); w32(r + 16, 0x1fffff);
    w16(r + 24, 8); w16(r + 26, SX11_MAX_REQUEST / 4);
    r[28] = 1; r[29] = 2; r[32] = 32; r[33] = 32; r[34] = SX11_FIRST_KEYCODE; r[35] = SX11_LAST_KEYCODE;
    memcpy(r + 40, "SavanXP ", 8);
    r[48] = 24; r[49] = 32; r[50] = 32;
    r[56] = 1; r[57] = 1; r[58] = 32;
    w32(r + 64, SX11_ROOT); w32(r + 68, 0x101); w32(r + 72, 0xffffff);
    w16(r + 84, c->screen_width); w16(r + 86, c->screen_height);
    w16(r + 88, c->screen_width / 4); w16(r + 90, c->screen_height / 4);
    w16(r + 92, 1); w16(r + 94, 1); w32(r + 96, 0x102); r[102] = 24; r[103] = 1;
    r[104] = 24; w16(r + 106, 1); w32(r + 112, 0x102); r[116] = 4; r[117] = 8; w16(r + 118, 256);
    w32(r + 120, 0xff0000); w32(r + 124, 0xff00); w32(r + 128, 0xff);
    c->setup = 1;
    return send_bytes(c, r, sizeof(r));
}
static void clear(struct sx11_window* w) {
    struct sx_painter painter; sx_painter_init(&painter, &w->bitmap);
    sx_painter_fill_rect(&painter, sx_rect_make(0, 0, w->width, w->height), w->background);
}
static unsigned wrap_phase(int delta, unsigned period) {
    const int rem = delta % (int)period;
    return (unsigned)(rem < 0 ? rem + (int)period : rem);
}
static void fill_region(struct sx_painter* painter, struct sx_rect rect, const struct sx11_gc* g) {
    const struct sx11_pixmap* pm = g->stipple;
    // The core protocol's default stipple is an all-one pixmap.
    if (g->fill_style == FILL_SOLID || !pm) {
        sx_painter_fill_rect(painter, rect, g->foreground);
        return;
    }
    const int x0 = rect.x < 0 ? 0 : rect.x, y0 = rect.y < 0 ? 0 : rect.y;
    const int right = rect.x + rect.width, bottom = rect.y + rect.height;
    const int width = (int)painter->target->info.width, height = (int)painter->target->info.height;
    const int x1 = right < width ? right : width, y1 = bottom < height ? bottom : height;
    if (x0 >= x1 || y0 >= y1) return;
    const unsigned phase_x = wrap_phase(x0 - g->stipple_x, pm->width);
    unsigned py = wrap_phase(y0 - g->stipple_y, pm->height);
    const int opaque = g->fill_style == FILL_OPAQUE_STIPPLED;
    for (int y = y0; y < y1; ++y) {
        const uint32_t* row = pm->bitmap.pixels + py * (pm->bitmap.info.pitch / 4);
        unsigned px = phase_x;
        int first = x0;
        unsigned bit = row[px] & 1u;
        for (int x = x0 + 1; x < x1; ++x) {
            if (++px == pm->width) px = 0;
            const unsigned next = row[px] & 1u;
            if (next != bit) {
                if (bit || opaque)
                    sx_painter_hline(painter, first, y, x - first, bit ? g->foreground : g->background);
                first = x;
                bit = next;
            }
        }
        if (bit || opaque)
            sx_painter_hline(painter, first, y, x1 - first, bit ? g->foreground : g->background);
        if (++py == pm->height) py = 0;
    }
}
// X11 includes the left edge of a filled ellipse and excludes its right
// edge on exact boundary ties (except the single top/bottom pixel). The
// platform ellipse primitive uses a different pixel-center convention, so
// generate the X11 spans here and let the platform painter clip and fill.
static void fill_arc(struct sx_painter* painter, struct sx_rect rect, const struct sx11_gc* g) {
    if (!rect.width || !rect.height) return;
    const int first_y = rect.y < 0 ? 0 : rect.y;
    const int end_y = rect.y + rect.height < (int)painter->target->info.height ?
        rect.y + rect.height : (int)painter->target->info.height;
    const int first_x = rect.x < 0 ? 0 : rect.x;
    const int end_x = rect.x + rect.width < (int)painter->target->info.width ?
        rect.x + rect.width : (int)painter->target->info.width;
    const uint64_t a = (uint64_t)rect.width * rect.width, b = (uint64_t)rect.height * rect.height;
    const unsigned __int128 limit = (unsigned __int128)a * b;
    for (int y = first_y; y < end_y; ++y) {
        int left = -1, right = -1;
        const int64_t dy = 2ll * (y - rect.y) - rect.height;
        for (int x = first_x; x < end_x; ++x) {
            const int64_t dx = 2ll * (x - rect.x) - rect.width;
            const unsigned __int128 value = (unsigned __int128)(dx * dx) * b + (unsigned __int128)(dy * dy) * a;
            if (value < limit || (value == limit && dx <= 0)) {
                if (left < 0) left = x;
                right = x;
            }
        }
        if (left >= 0) fill_region(painter, sx_rect_make(left, y, right - left + 1, 1), g);
    }
}

static int viewable(struct sx11_client* c, struct sx11_window* w) {
    while (w) {
        if (!w->mapped) return 0;
        if (w->parent == SX11_ROOT) return 1;
        w = window(c, w->parent);
    }
    return 0;
}
static void expose_tree(struct sx11_client* c, struct sx11_window* w) {
    if (!viewable(c, w)) return;
    expose(c, w);
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i)
        if (c->windows[i].id && c->windows[i].parent == w->id) expose_tree(c, &c->windows[i]);
}
static void present_tree(struct sx11_client* c, struct sx11_window* w) {
    if (!viewable(c, w)) return;
    while (w->parent != SX11_ROOT) w = window(c, w->parent);
    if (c->ops.present) c->ops.present(c->host, w);
}
static int map_window(struct sx11_client* c, struct sx11_window* w) {
    if (w->mapped) return 0;
    if (w->parent == SX11_ROOT && c->ops.map && c->ops.map(c->host, w)) return -1;
    w->mapped = 1;
    if (w->event_mask & (1u << 17)) {
        unsigned char r[32] = {0}; w32(r + 4, w->id); w32(r + 8, w->id); event(c, r, 19);
    }
    expose_tree(c, w); present_tree(c, w); return 0;
}

static struct sx11_property* find_property(struct sx11_client* c, uint32_t window_id, uint32_t name) {
    for (unsigned i = 0; i < SX11_MAX_PROPERTIES; ++i)
        if (c->properties[i].window == window_id && c->properties[i].name == name) return &c->properties[i];
    return 0;
}

static void free_property(struct sx11_property* prop) {
    free(prop->data);
    memset(prop, 0, sizeof(*prop));
}

static void property_notify(struct sx11_client* c, struct sx11_window* w, uint32_t name, int deleted) {
    if (!(w->event_mask & SX11_PROPERTY_MASK)) return;
    unsigned char r[32] = {0};
    w32(r + 4, w->id); w32(r + 8, name);
    if (c->ops.clock_ms) w32(r + 12, c->ops.clock_ms(c->host));
    r[16] = deleted;
    event(c, r, 28);
}

// Only these two properties affect SUN presentation. Other properties are
// opaque data, including WM_NORMAL_HINTS; the client interprets those hints.
static void sync_window_property(struct sx11_client* c, struct sx11_window* w, uint32_t name,
                                 const struct sx11_property* prop) {
    if (name == 39) { // WM_NAME
        char title[sizeof(w->title)] = {0};
        if (prop && prop->format == 8 && prop->type == 31 && prop->size) {
            const size_t length = prop->size < sizeof(title) ? prop->size : sizeof(title) - 1;
            memcpy(title, prop->data, length);
        }
        if (strcmp(w->title, title)) {
            strcpy(w->title, title);
            if (w->mapped && c->ops.present) c->ops.present(c->host, w);
        }
    } else if (name == atom(c, (const unsigned char*)"WM_PROTOCOLS", 12, 0)) {
        w->delete_protocol = 0;
        const uint32_t deletion = atom(c, (const unsigned char*)"WM_DELETE_WINDOW", 16, 0);
        if (prop && prop->format == 32 && prop->type == 4 && deletion) {
            for (size_t i = 0; i < prop->size; i += 4)
                if (u32(prop->data + i) == deletion) { w->delete_protocol = 1; break; }
        }
    }
}

static void delete_property(struct sx11_client* c, struct sx11_window* w, struct sx11_property* prop) {
    const uint32_t name = prop->name;
    free_property(prop);
    sync_window_property(c, w, name, 0);
    property_notify(c, w, name, 1);
}

static void destroy_window(struct sx11_client* c, struct sx11_window* w) {
    if (!w) return;
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i)
        if (c->windows[i].id && c->windows[i].parent == w->id) destroy_window(c, &c->windows[i]);
    if (w->mapped && w->parent == SX11_ROOT && c->ops.destroy) c->ops.destroy(c->host, w);
    if (w->event_mask & (1u << 17)) {
        unsigned char r[32] = {0}; w32(r + 4, w->id); w32(r + 8, w->id);
        if (w->mapped) event(c, r, 18);
        event(c, r, 17);
    }
    if (c->pointer_window == w->id) c->pointer_window = 0;
    if (c->pointer_press_window == w->id) c->pointer_press_window = 0;
    if (c->active_grab.window == w->id) c->active_grab.window = 0;
    for (unsigned i = 0; i < SX11_MAX_BUTTON_GRABS; ++i)
        if (c->button_grabs[i].window == w->id) c->button_grabs[i].window = 0;
    if (c->focus_window == w->id) c->focus_window = 0;
    for (unsigned i = 0; i < SX11_MAX_PROPERTIES; ++i)
        if (c->properties[i].window == w->id) free_property(&c->properties[i]);
    set_window_cursor(c, w, 0);
    sx_bitmap_destroy(&w->bitmap); memset(w, 0, sizeof(*w));
}
/* Portable core keymap: ASCII and the SUN bridge's contiguous named keys.
 * Physical layout groups and composed Unicode need a later profile. */
static const char shifted_from[] = "\x60" "1234567890-=[]\\;',./";
static const char shifted_to[]   = "~!@#$%^&*()_+{}|:\"<>?";
_Static_assert(sizeof(shifted_from) == sizeof(shifted_to), "ASCII keymap pairs");
static const uint8_t modifier_keys[8] = {132, 135, 133, 134, 156, 0, 158, 160};
uint8_t sx11_ascii_keycode(uint32_t character) {
    if (character < 32 || character > 126) return 0;
    if (character >= 'A' && character <= 'Z') return character + 'a' - 'A';
    const char* shifted = strchr(shifted_to, character);
    return shifted ? shifted_from[shifted - shifted_to] : character;
}
static uint32_t keysym(uint8_t code, int shifted) {
    static const uint16_t special[] = {
        0xff52, 0xff54, 0xff51, 0xff53, // arrows
        0xffe1, 0xffe3, 0xffe9, 0xffe5, // Shift, Control, Alt, Caps Lock
        0xff50, 0xff57, 0xff55, 0xff56, 0xff63, 0xffff, // navigation
        0xffbe, 0xffbf, 0xffc0, 0xffc1, 0xffc2, 0xffc3,
        0xffc4, 0xffc5, 0xffc6, 0xffc7, 0xffc8, 0xffc9, // F1-F12
        0xff61, 0xff13, 0xff7f, 0xff14, 0xffeb, 0xff67, 0xfe03,
    };
    switch (code) {
    case 8: return 0xff08;
    case 9: return shifted ? 0xfe20 : 0xff09;
    case 13: return 0xff0d;
    case 27: return 0xff1b;
    }
    if (code >= SX11_SPECIAL_KEYCODE && code - SX11_SPECIAL_KEYCODE < sizeof(special) / sizeof(special[0]))
        return special[code - SX11_SPECIAL_KEYCODE];
    if (sx11_ascii_keycode(code) != code || code == 0) return 0;
    if (!shifted) return code;
    if (code >= 'a' && code <= 'z') return code - ('a' - 'A');
    const char* from = strchr(shifted_from, code);
    return from ? (uint8_t)shifted_to[from - shifted_from] : code;
}

static int request(struct sx11_client* c, const unsigned char* p, size_t n) {
    const uint8_t op = p[0]; const uint32_t id = n >= 8 ? u32(p + 4) : 0;
    unsigned char r[32] = {0}; struct sx11_window* w = window(c, id);
#define LENGTH(x) do { if (n != (x)) return error(c, 16, 0, op); } while (0)
#define MINIMUM(x) do { if (n < (x)) return error(c, 16, 0, op); } while (0)
#define WINDOW() do { if (!w) return error(c, 3, id, op); } while (0)
    switch (op) {
    case 98: // QueryExtension: every extension is absent.
        MINIMUM(8); LENGTH(8 + padded(u16(p + 4))); reply(c, r); break;
    case 16: { // InternAtom
        MINIMUM(8); const size_t len = u16(p + 4); LENGTH(8 + padded(len));
        if (p[1] > 1 || !len) return error(c, 2, p[1], op);
        const uint32_t a = atom(c, p + 8, len, !p[1]);
        if (!a && !p[1]) return error(c, 11, 0, op);
        w32(r + 8, a); reply(c, r); break;
    }
    case 17: { // GetAtomName
        LENGTH(8); const char* name = atom_name(c, id);
        if (!name) return error(c, 5, id, op);
        const size_t length = strlen(name);
        unsigned char bytes[sizeof(c->atoms[0].name)] = {0};
        memcpy(bytes, name, length);
        w32(r + 4, padded(length) / 4); w16(r + 8, length); reply(c, r);
        return c->failed ? -1 : send_bytes(c, bytes, padded(length));
    }
    case 20: { // GetProperty. The synthetic root has no published properties.
        LENGTH(24);
        if (id != SX11_ROOT && !w) return error(c, 3, id, op);
        if (p[1] > 1) return error(c, 2, p[1], op);
        const uint32_t name = u32(p + 8), type = u32(p + 12);
        if (!valid_atom(c, name)) return error(c, 5, name, op);
        if (type && !valid_atom(c, type)) return error(c, 5, type, op);
        struct sx11_property* prop = w ? find_property(c, id, name) : 0;
        if (!prop) { reply(c, r); break; }
        r[1] = prop->format; w32(r + 8, prop->type);
        if (type && type != prop->type) {
            w32(r + 12, prop->size); reply(c, r); break;
        }
        const uint32_t offset_words = u32(p + 16), length_words = u32(p + 20);
        if (offset_words > prop->size / 4) return error(c, 2, offset_words, op);
        const size_t start = (size_t)offset_words * 4;
        const size_t remaining = prop->size - start;
        const size_t length = (uint64_t)length_words * 4 < remaining ? (size_t)length_words * 4 : remaining;
        const size_t bytes_after = remaining - length;
        w32(r + 4, padded(length) / 4); w32(r + 12, bytes_after); w32(r + 16, length / (prop->format / 8));
        reply(c, r);
        const unsigned char pad[3] = {0};
        if (c->failed || (length && send_bytes(c, prop->data + start, length))) return -1;
        if (padded(length) != length && send_bytes(c, pad, padded(length) - length)) return -1;
        if (p[1] && !bytes_after) delete_property(c, w, prop);
        break;
    }
    case 19: { // DeleteProperty
        LENGTH(12); if (id == SX11_ROOT) return error(c, 10, id, op); WINDOW();
        const uint32_t name = u32(p + 8);
        if (!valid_atom(c, name)) return error(c, 5, name, op);
        struct sx11_property* prop = find_property(c, id, name);
        if (prop) delete_property(c, w, prop);
        break;
    }
    case 21: { // ListProperties
        LENGTH(8); if (id != SX11_ROOT && !w) return error(c, 3, id, op);
        unsigned char names[4 * SX11_MAX_PROPERTIES];
        unsigned count = 0;
        if (w) for (unsigned i = 0; i < SX11_MAX_PROPERTIES; ++i)
            if (c->properties[i].window == id) w32(names + 4 * count++, c->properties[i].name);
        w32(r + 4, count); w16(r + 8, count); reply(c, r);
        if (!c->failed && count) return send_bytes(c, names, 4 * count);
        break;
    }
    case 3: { // GetWindowAttributes
        LENGTH(8);
        if (id != SX11_ROOT && !w) return error(c, 3, id, op);
        w32(r + 4, 3); w32(r + 8, 0x102); w16(r + 12, 1); // TrueColor InputOutput
        r[14] = w ? w->bit_gravity : 0; r[15] = 1; // default NorthWest window gravity
        w32(r + 16, UINT32_MAX); r[25] = 1;
        r[26] = !w || viewable(c, w) ? 2 : w->mapped ? 1 : 0;
        w32(r + 28, 0x101);
        unsigned char tail[12] = {0};
        if (w) { w32(tail, w->event_mask); w32(tail + 4, w->event_mask); }
        reply(c, r);
        return c->failed ? -1 : send_bytes(c, tail, sizeof(tail));
    }
    case 14: { // GetGeometry
        LENGTH(8);
        const struct sx11_pixmap* pm = pixmap(c, id);
        if (id != SX11_ROOT && !w && !pm) return error(c, 9, id, op);
        r[1] = pm ? pm->depth : 24; w32(r + 8, SX11_ROOT);
        if (w) { w16(r + 12, w->x); w16(r + 14, w->y); w16(r + 20, w->border); }
        w16(r + 16, w ? w->width : pm ? pm->width : c->screen_width);
        w16(r + 18, w ? w->height : pm ? pm->height : c->screen_height);
        reply(c, r); break;
    }
    case 1: { // CreateWindow
        MINIMUM(32); const uint32_t mask = u32(p + 28); LENGTH(32 + 4 * bits(mask));
        if (!valid_id(c, id)) return error(c, 14, id, op);
        if (u32(p + 8) != SX11_ROOT && !window(c, u32(p + 8))) return error(c, 3, u32(p + 8), op);
        if ((p[1] && p[1] != 24) || (u16(p + 22) && u16(p + 22) != 1) ||
            (u32(p + 24) && u32(p + 24) != 0x102)) return error(c, 8, 0, op);
        if (!u16(p + 16) || !u16(p + 18) || u16(p + 16) > 4096 || u16(p + 18) > 4096 || u16(p + 20) > 1)
            return error(c, 2, 0, op);
        if (mask & ~((1u << 0) | (1u << 1) | (1u << 3) | (1u << 4) | (1u << 11) | (1u << 13) | (1u << 14))) return error(c, 2, mask, op);
        for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i) if (!c->windows[i].id) { w = &c->windows[i]; break; }
        if (!w) return error(c, 11, 0, op);
        w->id = id; w->parent = u32(p + 8); w->x = u16(p + 12); w->y = u16(p + 14);
        w->width = u16(p + 16); w->height = u16(p + 18); w->border = u16(p + 20);
        struct sx11_cursor* shape = 0;
        unsigned offset = 32;
        for (unsigned bit = 0; bit < 32; ++bit) if (mask & (1u << bit)) {
            if (bit == 0 && u32(p + offset)) { memset(w, 0, sizeof(*w)); return error(c, 8, 0, op); }
            if (bit == 13 && u32(p + offset) != 0x101) { memset(w, 0, sizeof(*w)); return error(c, 12, u32(p + offset), op); }
            if (bit == 1) { w->background = u32(p + offset); w->background_defined = 1; }
            if (bit == 4) {
                if (u32(p + offset) > 10) { memset(w, 0, sizeof(*w)); return error(c, 2, u32(p + offset), op); }
                w->bit_gravity = u32(p + offset);
            }
            if (bit == 11) w->event_mask = u32(p + offset);
            if (bit == 14 && u32(p + offset) && !(shape = cursor(c, u32(p + offset)))) {
                memset(w, 0, sizeof(*w)); return error(c, 6, u32(p + offset), op);
            }
            offset += 4;
        }
        if (w->event_mask & ~supported_events) {
            const uint32_t bad = w->event_mask; memset(w, 0, sizeof(*w)); return error(c, 2, bad, op);
        }
        if (!sx_bitmap_create(&w->bitmap, w->width, w->height, SX_PIXEL_FORMAT_BGRA8888)) {
            memset(w, 0, sizeof(*w)); return error(c, 11, 0, op);
        }
        set_window_cursor(c, w, shape);
        clear(w); break;
    }
    case 2: { // ChangeWindowAttributes
        MINIMUM(12); WINDOW(); const uint32_t mask = u32(p + 8); LENGTH(12 + 4 * bits(mask));
        const uint32_t event_bit = 1u << 11, cursor_bit = 1u << 14;
        if (mask & ~(3u | event_bit | cursor_bit)) return error(c, 2, mask, op);
        uint32_t events = w->event_mask, background = w->background;
        int defined = w->background_defined;
        struct sx11_cursor* shape = 0;
        unsigned offset = 12;
        for (unsigned bit = 0; bit <= 14; ++bit) if (mask & (1u << bit)) {
            const uint32_t value = u32(p + offset); offset += 4;
            if (bit == 0) {
                if (value != 0) return error(c, 8, value, op);
                defined = 0;
            } else if (bit == 1) {
                background = value; defined = 1;
            } else if (bit == 11) {
                if (value & ~supported_events) return error(c, 2, value, op);
                events = value;
            } else if (value && !(shape = cursor(c, value))) return error(c, 6, value, op);
        }
        if (mask & cursor_bit) set_window_cursor(c, w, shape);
        w->event_mask = events; w->background = background; w->background_defined = defined;
        break;
    }
    case 18: { // ChangeProperty
        MINIMUM(24); if (id == SX11_ROOT) return error(c, 10, id, op); WINDOW();
        const unsigned format = p[16], mode = p[1];
        if (format != 8 && format != 16 && format != 32) return error(c, 2, format, op);
        if (mode > 2) return error(c, 2, mode, op);
        const uint64_t bytes = (uint64_t)u32(p + 20) * (format / 8);
        if (bytes > SX11_MAX_REQUEST - 24) return error(c, 16, 0, op);
        LENGTH(24 + padded(bytes));
        const uint32_t name = u32(p + 8), type = u32(p + 12);
        if (!valid_atom(c, name)) return error(c, 5, name, op);
        if (!valid_atom(c, type)) return error(c, 5, type, op);
        struct sx11_property* prop = find_property(c, id, name);
        size_t keep = 0;
        if (prop && mode) {
            if (prop->format != format || prop->type != type) return error(c, 8, 0, op);
            keep = prop->size;
        }
        if (keep + bytes > SX11_MAX_PROPERTY_BYTES) return error(c, 11, 0, op);
        if (!prop) {
            for (unsigned i = 0; i < SX11_MAX_PROPERTIES; ++i)
                if (!c->properties[i].window) { prop = &c->properties[i]; break; }
            if (!prop) return error(c, 11, 0, op);
        }
        // Build the complete value before replacing the old one, so a failed
        // allocation or incompatible append leaves all visible state intact.
        const size_t size = keep + bytes;
        unsigned char* data = size ? malloc(size) : 0;
        if (size && !data) return error(c, 11, 0, op);
        if (keep) memcpy(data + (mode == 1 ? bytes : 0), prop->data, keep);
        if (bytes) memcpy(data + (mode == 2 ? keep : 0), p + 24, bytes);
        free(prop->data);
        *prop = (struct sx11_property){.window = id, .name = name, .type = type, .size = size, .format = format, .data = data};
        sync_window_property(c, w, name, prop);
        property_notify(c, w, name, 0);
        break;
    }
    case 45: { // OpenFont
        MINIMUM(12); const size_t length = u16(p + 8); LENGTH(12 + padded(length));
        if (!valid_id(c, id)) return error(c, 14, id, op);
        unsigned face;
        if (font_name_matches(p + 12, length, "nil2") || font_name_matches(p + 12, length, nil_xlfd))
            face = FONT_NIL;
        else if (font_name_matches(p + 12, length, "cursor"))
            face = FONT_CURSOR;
        else if (font_name_matches(p + 12, length, "fixed") || font_name_matches(p + 12, length, fixed_normal.xlfd))
            face = FONT_FIXED;
        else if (font_name_matches(p + 12, length, fixed_bold.xlfd))
            face = FONT_FIXED_BOLD;
        else return error(c, 15, 0, op);
        for (unsigned i = 0; i < SX11_MAX_FONTS; ++i)
            if (!c->fonts[i].id) { c->fonts[i].id = id; c->fonts[i].face = face; return 0; }
        return error(c, 11, 0, op);
    }
    case 46: { // CloseFont
        LENGTH(8); struct sx11_font* f = font(c, id);
        if (!f) return error(c, 7, id, op);
        memset(f, 0, sizeof(*f)); break;
    }
    case 47: { // QueryFont accepts either a font resource or the font of a GC.
        LENGTH(8); const struct sx11_font* f = font(c, id);
        const struct sx11_gc* g = gc(c, id);
        if (!f && !g) return error(c, 7, id, op);
        const unsigned face = f ? f->face : g->font_face;
        const struct sx11_fixed_face* fixed = fixed_face(face);
        if (fixed) return query_fixed_font(c, fixed);
        return face == FONT_CURSOR ? query_cursor_font(c) : query_nil_font(c);
    }
    case 94: { // CreateGlyphCursor
        LENGTH(32);
        if (!valid_id(c, id)) return error(c, 14, id, op);
        const uint32_t source = u32(p + 8), mask = u32(p + 12);
        struct sx11_font* s = font(c, source);
        struct sx11_font* m = font(c, mask);
        if (!s) return error(c, 7, source, op);
        if (mask && !m) return error(c, 7, mask, op);
        const unsigned glyph = u16(p + 16), mask_glyph = u16(p + 18);
        const int nil_mask = s->face == FONT_NIL && m && m->face == FONT_NIL && mask_glyph == ' ';
        if (!nil_mask && (s->face != FONT_CURSOR || (m && m->face != FONT_CURSOR))) return error(c, 17, 0, op);
        if (nil_mask ? glyph > 255 || (glyph >= 128 && glyph < 160) : glyph >= CURSOR_GLYPHS)
            return error(c, 2, glyph, op);
        if (!nil_mask && mask && mask_glyph >= CURSOR_GLYPHS) return error(c, 2, mask_glyph, op);
        struct sx11_cursor* shape = 0;
        for (unsigned i = 0; i < SX11_MAX_CURSORS; ++i)
            if (!c->cursors[i].id && !c->cursors[i].refs) { shape = &c->cursors[i]; break; }
        if (!shape) return error(c, 11, 0, op);
        if (nil_mask) {
            // nil2's space is a 1x2 all-zero glyph. No pixels survive the
            // mask whatever the selected source glyph looks like.
            memset(shape, 0, sizeof(*shape));
            shape->width = 1; shape->height = 2; shape->hotspot_y = 2; shape->glyph = UINT8_MAX;
        } else if (make_glyph_cursor(shape, glyph, mask_glyph, mask != 0)) {
            return error(c, 2, mask ? mask_glyph : glyph, op);
        }
        cursor_colours(shape, p + 20);
        shape->id = id;
        break;
    }
    case 95: { // FreeCursor. Windows which already refer to it keep it.
        LENGTH(8); struct sx11_cursor* shape = cursor(c, id);
        if (!shape) return error(c, 6, id, op);
        shape->id = 0;
        break;
    }
    case 96: { // RecolorCursor
        LENGTH(20); struct sx11_cursor* shape = cursor(c, id);
        if (!shape) return error(c, 6, id, op);
        cursor_colours(shape, p + 8);
        break;
    }
    case 55: { // CreateGC
        MINIMUM(16); const uint32_t mask = u32(p + 12); LENGTH(16 + 4 * bits(mask));
        if (!valid_id(c, id)) return error(c, 14, id, op);
        const uint32_t drawable = u32(p + 8);
        const struct sx11_pixmap* drawing_pixmap = pixmap(c, drawable);
        if (drawable != SX11_ROOT && !window(c, drawable) && !drawing_pixmap) return error(c, 9, drawable, op);
        struct sx11_gc* g = 0;
        for (unsigned i = 0; i < SX11_MAX_GCS; ++i) if (!c->gcs[i].id) { g = &c->gcs[i]; break; }
        if (!g) return error(c, 11, 0, op);
        struct sx11_gc next = {.id = id, .background = 1, .depth = drawing_pixmap ? drawing_pixmap->depth : 24u, .font_face = FONT_FIXED};
        uint32_t bad = 0;
        const uint8_t why = set_gc_values(c, &next, mask, p + 16, &bad);
        if (why) return error(c, why, bad, op);
        *g = next;
        break;
    }
    case 56: { // ChangeGC
        MINIMUM(12); const uint32_t mask = u32(p + 8); LENGTH(12 + 4 * bits(mask));
        struct sx11_gc* g = gc(c, id);
        if (!g) return error(c, 13, id, op);
        uint32_t bad = 0;
        const uint8_t why = set_gc_values(c, g, mask, p + 12, &bad);
        if (why) return error(c, why, bad, op);
        break;
    }
    case 60: { // FreeGC
        LENGTH(8); struct sx11_gc* g = gc(c, id);
        if (!g) return error(c, 13, id, op);
        release_stipple(g);
        memset(g, 0, sizeof(*g));
        break;
    }
    case 8: // MapWindow
        LENGTH(8); WINDOW(); if (map_window(c, w)) return error(c, 11, 0, op); break;
    case 9: // MapSubwindows
        LENGTH(8); WINDOW();
        for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i)
            if (c->windows[i].id && c->windows[i].parent == id && map_window(c, &c->windows[i])) return error(c, 11, 0, op);
        break;
    case 12: { // ConfigureWindow, driven by Xt after the top-level resizes.
        MINIMUM(12); WINDOW(); const uint16_t mask = u16(p + 8); LENGTH(12 + 4 * bits(mask));
        if (mask & ~15u) return error(c, 2, mask, op);
        unsigned offset = 12; int16_t x = w->x, y = w->y; uint32_t width = w->width, height = w->height;
        for (unsigned bit = 0; bit < 4; ++bit) if (mask & (1u << bit)) {
            const uint32_t value = u32(p + offset); offset += 4;
            if (bit == 0) x = value; if (bit == 1) y = value;
            if (bit == 2) width = value; if (bit == 3) height = value;
        }
        if (!width || !height || width > 4096 || height > 4096) return error(c, 2, 0, op);
        if (sx11_resize(c, id, width, height)) return error(c, 11, 0, op);
        w->x = x; w->y = y; present_tree(c, w); break;
    }
    case 53: { // CreatePixmap: monochrome masks and TrueColor surfaces.
        LENGTH(16); if (!valid_id(c, id)) return error(c, 14, id, op);
        if (u32(p + 8) != SX11_ROOT && !window(c, u32(p + 8)) && !pixmap(c, u32(p + 8))) return error(c, 9, u32(p + 8), op);
        const unsigned width = u16(p + 12), height = u16(p + 14);
        if (p[1] != 1 && p[1] != 24) return error(c, 2, p[1], op);
        if (!width || !height || width > 512 || height > 512) return error(c, 2, 0, op);
        struct sx11_pixmap* pm = 0;
        for (unsigned i = 0; i < SX11_MAX_PIXMAPS; ++i)
            if (!c->pixmaps[i].id && !c->pixmaps[i].refs) { pm = &c->pixmaps[i]; break; }
        if (!pm || !sx_bitmap_create(&pm->bitmap, width, height, SX_PIXEL_FORMAT_BGRA8888)) return error(c, 11, 0, op);
        pm->id = id; pm->width = width; pm->height = height; pm->depth = p[1]; break;
    }
    case 54: { // FreePixmap
        LENGTH(8); struct sx11_pixmap* pm = pixmap(c, id);
        if (!pm) return error(c, 4, id, op);
        pm->id = 0; retire_pixmap(pm); break;
    }
    case 72: { // XYBitmap, depth-one XYPixmap and packed ZPixmap.
        MINIMUM(24);
        struct sx11_pixmap* pm = pixmap(c, id);
        if (!pm && !w) return error(c, 9, id, op);
        const struct sx11_gc* g = gc(c, u32(p + 8));
        if (!g) return error(c, 13, u32(p + 8), op);
        const unsigned depth = pm ? pm->depth : 24, format = p[1], pad = p[20];
        if (format > 2 || pad >= 32 || (format == 2 && pad)) return error(c, 2, format > 2 ? format : pad, op);
        if (g->depth != depth || (format == 0 ? p[21] != 1 : p[21] != depth))
            return error(c, 8, 0, op);
        if (format == 1 && depth != 1) return error(c, 17, 0, op);
        const unsigned width = u16(p + 12), height = u16(p + 14);
        const int packed = format == 2 && depth == 24;
        const size_t stride = packed ? (size_t)width * 4 : ((size_t)width + pad + 31) / 32 * 4;
        if (height && stride > (SX11_MAX_REQUEST - 24) / height) return error(c, 16, 0, op);
        LENGTH(24 + stride * height);
        if (!width || !height) break;
        struct sx_bitmap* target = pm ? &pm->bitmap : &w->bitmap;
        const int x = (int16_t)u16(p + 16), y = (int16_t)u16(p + 18);
        const int first_x = x < 0 ? -x : 0, first_y = y < 0 ? -y : 0;
        const int right = x + (int)width > (int)target->info.width ? (int)target->info.width - x : (int)width;
        const int bottom = y + (int)height > (int)target->info.height ? (int)target->info.height - y : (int)height;
        for (int row = first_y; row < bottom; ++row) for (int col = first_x; col < right; ++col) {
            const unsigned char* source = p + 24 + row * stride;
            uint32_t pixel;
            if (packed) pixel = u32(source + 4 * col);
            else {
                const unsigned bit = (source[(col + pad) / 8] >> ((col + pad) % 8)) & 1u;
                pixel = format == 0 ? (bit ? g->foreground : g->background) : bit;
            }
            target->pixels[(y + row) * (target->info.pitch / 4) + x + col] =
                depth == 1 ? pixel & 1u : 0xff000000 | (pixel & 0xffffff);
        }
        if (w) present_tree(c, w);
        break;
    }
    case 84: { // AllocColor on the fixed 8:8:8 TrueColor colormap.
        LENGTH(16); if (id != 0x101) return error(c, 12, id, op);
        uint32_t pixel = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const unsigned channel = u16(p + 8 + i * 2) >> 8;
            w16(r + 8 + i * 2, channel * 257);
            pixel = (pixel << 8) | channel;
        }
        w32(r + 16, pixel); reply(c, r); break;
    }
    case 88: // FreeColors: TrueColor entries are fixed and never allocated.
        MINIMUM(12); if (id != 0x101) return error(c, 12, id, op);
        break;
    case 91: { // QueryColors on the TrueColor default colormap.
        MINIMUM(8); if (id != 0x101) return error(c, 12, id, op);
        const unsigned count = (n - 8) / 4;
        w32(r + 4, count * 2); w16(r + 8, count); reply(c, r);
        for (unsigned i = 0; i < count; ++i) {
            unsigned char rgb[8] = {0}; const uint32_t pixel = u32(p + 8 + i * 4);
            w16(rgb, ((pixel >> 16) & 255) * 257); w16(rgb + 2, ((pixel >> 8) & 255) * 257); w16(rgb + 4, (pixel & 255) * 257);
            if (send_bytes(c, rgb, sizeof(rgb))) return -1;
        }
        break;
    }
    case 76: case 77: { // ImageText8/16 on a window, using the selected core face.
        const unsigned count = p[1], stride = op == 76 ? 1 : 2;
        LENGTH(16 + padded(count * stride));
        WINDOW(); const struct sx11_gc* g = gc(c, u32(p + 8));
        if (!g) return error(c, 13, u32(p + 8), op);
        if (g->depth != 24) return error(c, 8, w->id, op);
        const struct sx11_fixed_face* fixed = fixed_face(g->font_face);
        if (!fixed) return error(c, 17, 0, op);
        struct sx_painter painter; sx_painter_init(&painter, &w->bitmap);
        image_text(&painter, fixed, g, (int16_t)u16(p + 12), (int16_t)u16(p + 14), p + 16, count, stride);
        present_tree(c, w); break;
    }
    case 61: { // ClearArea; zero width/height extends to the drawable edge.
        LENGTH(16); WINDOW(); if (p[1] > 1) return error(c, 2, p[1], op);
        const int x = (int16_t)u16(p + 8), y = (int16_t)u16(p + 10);
        const int width = u16(p + 12) ? u16(p + 12) : w->width - x;
        const int height = u16(p + 14) ? u16(p + 14) : w->height - y;
        struct sx_painter painter; sx_painter_init(&painter, &w->bitmap);
        if (w->background_defined && width > 0 && height > 0) sx_painter_fill_rect(&painter, sx_rect_make(x, y, width, height), w->background);
        if (p[1] && viewable(c, w)) expose(c, w);
        present_tree(c, w); break;
    }
    case 4: LENGTH(8); WINDOW(); destroy_window(c, w); break;
    case 65: { // PolyLine, zero-width solid GXcopy.
        MINIMUM(12); WINDOW();
        const struct sx11_gc* g = gc(c, u32(p + 8));
        if (!g) return error(c, 13, u32(p + 8), op);
        if (g->depth != 24) return error(c, 8, 0, op);
        if (p[1] > 1) return error(c, 2, p[1], op);
        if ((n - 12) % 4) return error(c, 16, 0, op);
        if (n == 12) break;
        struct sx_painter painter; sx_painter_init(&painter, &w->bitmap);
        int x = (int16_t)u16(p + 12), y = (int16_t)u16(p + 14);
        if (n == 16) sx_painter_hline(&painter, x, y, 1, g->foreground);
        for (size_t i = 16; i < n; i += 4) {
            const int nx = (int16_t)u16(p + i) + (p[1] ? x : 0);
            const int ny = (int16_t)u16(p + i + 2) + (p[1] ? y : 0);
            if ((x >= 0 || nx >= 0) && (y >= 0 || ny >= 0) &&
                (x < w->width || nx < w->width) && (y < w->height || ny < w->height))
                sx_painter_draw_line(&painter, x, y, nx, ny, g->foreground);
            x = nx; y = ny;
        }
        present_tree(c, w); break;
    }
    case 70: case 71: { // Filled rectangles and full ellipses.
        MINIMUM(12); WINDOW(); struct sx11_gc* g = gc(c, u32(p + 8));
        if (!g) return error(c, 13, u32(p + 8), op);
        const size_t stride = op == 70 ? 8 : 12;
        if ((n - 12) % stride) return error(c, 16, 0, op);
        if (op == 71) for (size_t i = 12; i < n; i += stride)
            if ((int16_t)u16(p + i + 10) > -360 * 64 && (int16_t)u16(p + i + 10) < 360 * 64) return error(c, 2, 0, op);
        struct sx_painter painter; sx_painter_init(&painter, &w->bitmap);
        for (size_t i = 12; i < n; i += stride) {
            struct sx_rect rect = sx_rect_make((int16_t)u16(p + i), (int16_t)u16(p + i + 2), u16(p + i + 4), u16(p + i + 6));
            if (op == 70) fill_region(&painter, rect, g);
            else fill_arc(&painter, rect, g);
        }
        present_tree(c, w); break;
    }
    case 28: { // GrabButton: local asynchronous passive grabs, no confinement.
        LENGTH(24); WINDOW();
        const uint16_t selected = u16(p + 8), modifiers = u16(p + 22);
        const unsigned button = p[20];
        const uint32_t confine = u32(p + 12), shape = u32(p + 16);
        if (p[1] > 1 || p[10] > 1 || p[11] > 1 || button > 5 ||
            (modifiers > 0xff && modifiers != 0x8000) || (selected & ~SX11_GRAB_EVENTS))
            return error(c, 2, selected, op);
        if (confine && !window(c, confine) && confine != SX11_ROOT) return error(c, 3, confine, op);
        if (shape && !cursor(c, shape)) return error(c, 6, shape, op);
        if (!p[10] || !p[11] || confine || shape) return error(c, 17, 0, op);
        struct sx11_button_grab* free_slot = 0;
        for (unsigned i = 0; i < SX11_MAX_BUTTON_GRABS; ++i) {
            struct sx11_button_grab* grab = &c->button_grabs[i];
            if (grab->window == id && grab->button == button && grab->modifiers == modifiers) {
                free_slot = grab; break;
            }
            if (!grab->window && !free_slot) free_slot = grab;
        }
        if (!free_slot) return error(c, 11, 0, op);
        *free_slot = (struct sx11_button_grab){id, selected, modifiers, button, p[1]};
        break;
    }
    case 29: { // UngrabButton removes the passive registration, not an active grab.
        LENGTH(12); WINDOW(); const uint16_t modifiers = u16(p + 8);
        if (p[1] > 5 || (modifiers > 0xff && modifiers != 0x8000)) return error(c, 2, modifiers, op);
        for (unsigned i = 0; i < SX11_MAX_BUTTON_GRABS; ++i) {
            struct sx11_button_grab* grab = &c->button_grabs[i];
            if (grab->window == id && (!p[1] || grab->button == p[1]) &&
                (modifiers == 0x8000 || grab->modifiers == modifiers)) grab->window = 0;
        }
        break;
    }
    case 38: { // QueryPointer
        LENGTH(8); if (id != SX11_ROOT && !w) return error(c, 3, id, op);
        int rx = 0, ry = 0, wx = 0, wy = 0; unsigned mask = 0;
        if (c->ops.pointer && c->ops.pointer(c->host, w, &rx, &ry, &wx, &wy, &mask)) { c->failed = 1; return -1; }
        r[1] = 1; w32(r + 8, SX11_ROOT); w16(r + 16, rx); w16(r + 18, ry);
        w16(r + 20, wx); w16(r + 22, wy); w16(r + 24, mask); reply(c, r); break;
    }
    case 43: LENGTH(4); w32(r + 8, c->focus_window); reply(c, r); break;
    case 101: { // GetKeyboardMapping
        LENGTH(8); const unsigned first = p[4], count = p[5];
        if (first < SX11_FIRST_KEYCODE || !count || first + count > SX11_LAST_KEYCODE + 1)
            return error(c, 2, first < SX11_FIRST_KEYCODE ? first : count, op);
        unsigned char syms[256 * 8];
        for (unsigned i = 0; i < count; ++i) {
            w32(syms + 8 * i, keysym(first + i, 0));
            w32(syms + 8 * i + 4, keysym(first + i, 1));
        }
        r[1] = 2; w32(r + 4, count * 2); reply(c, r);
        if (!c->failed) send_bytes(c, syms, count * 8);
        break;
    }
    case 119: // GetModifierMapping
        LENGTH(4); r[1] = 1; w32(r + 4, 2); reply(c, r);
        if (!c->failed) send_bytes(c, modifier_keys, sizeof(modifier_keys));
        break;
    case 127: break; // NoOperation is defined to have arbitrary padding.
    default: return error(c, 1, 0, op);
    }
    return c->failed ? -1 : 0;
#undef LENGTH
#undef MINIMUM
#undef WINDOW
}

void sx11_init(struct sx11_client* c, const struct sx11_ops* ops, void* host, uint16_t width, uint16_t height) {
    memset(c, 0, sizeof(*c)); c->ops = *ops; c->host = host; c->screen_width = width; c->screen_height = height;
}
int sx11_feed(struct sx11_client* c, const void* data, size_t count) {
    const unsigned char* p = data;
    if (c->failed) return -1;
    for (;;) {
        const size_t header = c->setup ? 4 : 12;
        if (c->used < header) {
            if (!count) break;
            size_t n = header - c->used; if (n > count) n = count;
            memcpy(c->input + c->used, p, n); c->used += n; p += n; count -= n;
            if (c->used < header) break;
        }
        const size_t needed = c->setup ? (size_t)u16(c->input + 2) * 4 :
            12 + padded(u16(c->input + 6)) + padded(u16(c->input + 8));
        if (needed < header || needed > SX11_MAX_REQUEST) { c->failed = 1; return -1; }
        if (c->used < needed) {
            size_t n = needed - c->used; if (n > count) n = count;
            if (n) { memcpy(c->input + c->used, p, n); c->used += n; p += n; count -= n; }
            if (c->used < needed) break;
        }
        if (c->setup) { ++c->sequence; if (request(c, c->input, needed)) return -1; }
        else if (setup(c)) { c->failed = 1; return -1; }
        c->used = 0;
    }
    return c->failed ? -1 : 0;
}
int sx11_finish(struct sx11_client* c) { return c->failed || c->used || !c->setup ? -1 : 0; }
void sx11_destroy(struct sx11_client* c) {
    // Teardown cannot send events on an already closed transport.
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i) c->windows[i].event_mask = 0;
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i) if (c->windows[i].id) destroy_window(c, &c->windows[i]);
    for (unsigned i = 0; i < SX11_MAX_GCS; ++i) release_stipple(&c->gcs[i]);
    for (unsigned i = 0; i < SX11_MAX_PIXMAPS; ++i) { sx_bitmap_destroy(&c->pixmaps[i].bitmap); memset(&c->pixmaps[i], 0, sizeof(c->pixmaps[i])); }
    memset(c->gcs, 0, sizeof(c->gcs));
    memset(c->fonts, 0, sizeof(c->fonts));
    memset(c->cursors, 0, sizeof(c->cursors));
}
int sx11_resize(struct sx11_client* c, uint32_t id, uint16_t width, uint16_t height) {
    struct sx11_window* w = window(c, id);
    if (!w || !width || !height || width > 4096 || height > 4096) return -1;
    if (width == w->width && height == w->height) return 0;
    struct sx_bitmap replacement;
    if (!sx_bitmap_create(&replacement, width, height, SX_PIXEL_FORMAT_BGRA8888)) return -1;
    // None background has no repaint value. Preserve its overlapping pixels,
    // as the reference X server does; Expose lets the client repaint them.
    if (!w->background_defined) {
        const unsigned columns = width < w->width ? width : w->width;
        const unsigned rows = height < w->height ? height : w->height;
        for (unsigned y = 0; y < rows; ++y)
            memcpy(replacement.pixels + y * (replacement.info.pitch / 4), w->bitmap.pixels + y * (w->bitmap.info.pitch / 4), columns * 4);
    }
    sx_bitmap_destroy(&w->bitmap); w->bitmap = replacement; w->width = width; w->height = height; if (w->background_defined) clear(w);
    if (w->event_mask & (1u << 17)) {
        unsigned char r[32] = {0}; w32(r + 4, id); w32(r + 8, id); w16(r + 20, width); w16(r + 22, height);
        event(c, r, 22);
    }
    expose_tree(c, w); present_tree(c, w); return c->failed ? -1 : 0;
}
int sx11_close_window(struct sx11_client* c, uint32_t id) {
    struct sx11_window* w = window(c, id);
    if (!w || w->close_sent) return 0;
    if (!w->delete_protocol) return -1;
    unsigned char r[32] = {0}; r[1] = 32; w32(r + 4, id);
    w32(r + 8, atom(c, (const unsigned char*)"WM_PROTOCOLS", 12, 0));
    w32(r + 12, atom(c, (const unsigned char*)"WM_DELETE_WINDOW", 16, 0));
    event(c, r, 33); w->close_sent = 1; return c->failed ? -1 : 0;
}

static void composite(struct sx11_client* c, struct sx11_window* w, uint32_t* pixels,
    unsigned stride, int ox, int oy, int left, int top, int right, int bottom) {
    if (!w->mapped) return;
    if (left < ox) left = ox; if (top < oy) top = oy;
    if (right > ox + w->width) right = ox + w->width;
    if (bottom > oy + w->height) bottom = oy + w->height;
    for (int y = top; y < bottom; ++y) if (right > left)
        memcpy(pixels + y * stride + left, w->bitmap.pixels + (y - oy) * (w->bitmap.info.pitch / 4) + left - ox, (right - left) * 4);
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i) if (c->windows[i].id && c->windows[i].parent == w->id)
        composite(c, &c->windows[i], pixels, stride, ox + c->windows[i].x, oy + c->windows[i].y, left, top, right, bottom);
}
static const struct sx11_window* hit_window(const struct sx11_client* c, const struct sx11_window* w, int x, int y) {
    if (!w || !w->mapped || x < 0 || y < 0 || x >= w->width || y >= w->height) return 0;
    for (;;) {
        const struct sx11_window* child = 0;
        for (unsigned i = SX11_MAX_WINDOWS; i > 0; --i) {
            const struct sx11_window* candidate = &c->windows[i - 1];
            if (candidate->id && candidate->mapped && candidate->parent == w->id &&
                x >= candidate->x && y >= candidate->y && x - candidate->x < candidate->width &&
                y - candidate->y < candidate->height) { child = candidate; break; }
        }
        if (!child) return w;
        x -= child->x; y -= child->y; w = child;
    }
}

const struct sx11_cursor* sx11_cursor_at(const struct sx11_client* c, uint32_t id, int x, int y) {
    for (const struct sx11_window* w = hit_window(c, input_window(c, id), x, y); w; w = input_window(c, w->parent))
        if (w->cursor_slot) return &c->cursors[w->cursor_slot - 1];
    return 0;
}

/* The chains are deepest first. Find their common tail for core X11
 * Ancestor/Inferior and Nonlinear crossings, without notifying that tail. */
static unsigned input_path(const struct sx11_client* c, const struct sx11_window* w,
                           const struct sx11_window* path[SX11_MAX_WINDOWS]) {
    unsigned n = 0;
    for (; w; w = input_window(c, w->parent)) path[n++] = w;
    return n;
}

static void pointer_fields(const struct sx11_client* c, unsigned char r[32], const struct sx11_window* w,
                           uint32_t child, uint32_t time) {
    int x = c->pointer_root_x - c->surface_x, y = c->pointer_root_y - c->surface_y;
    for (const struct sx11_window* parent = w; parent->parent != SX11_ROOT; parent = input_window(c, parent->parent)) {
        x -= parent->x; y -= parent->y;
    }
    w32(r + 4, time); w32(r + 8, SX11_ROOT); w32(r + 12, w->id); w32(r + 16, child);
    w16(r + 20, c->pointer_root_x); w16(r + 22, c->pointer_root_y);
    w16(r + 24, x); w16(r + 26, y); w16(r + 28, c->input_state);
}

static void crossing(struct sx11_client* c, const struct sx11_window* w, const struct sx11_window* hit,
                     int enter, uint8_t detail, uint32_t time) {
    if (!(w->event_mask & (enter ? SX11_ENTER_MASK : SX11_LEAVE_MASK))) return;
    uint32_t child = 0;
    for (const struct sx11_window* p = hit; p; p = input_window(c, p->parent))
        if (p->parent == w->id) { child = p->id; break; }
    unsigned char r[32] = {0}; r[1] = detail;
    pointer_fields(c, r, w, child, time);
    r[31] = 2; // same-screen, mode Normal
    for (const struct sx11_window* p = w; p; p = input_window(c, p->parent))
        if (p->id == c->focus_window) { r[31] |= 1; break; }
    event(c, r, enter ? 7 : 8);
}

static void focus_event(struct sx11_client* c, const struct sx11_window* w, int in) {
    if (!w || !(w->event_mask & SX11_FOCUS_MASK)) return;
    unsigned char r[32] = {0}; r[1] = 3; // Nonlinear, Normal
    w32(r + 4, w->id); event(c, r, in ? 9 : 10);
}

static void send_pointer_device_event(struct sx11_client* c, const struct sx11_window* w, uint32_t child,
                                      uint8_t type, uint8_t detail, uint32_t time) {
    unsigned char r[32] = {0}; r[1] = detail; r[30] = 1;
    pointer_fields(c, r, w, child, time);
    event(c, r, type);
}
static void pointer_device_event(struct sx11_client* c, const struct sx11_window* target,
                                 uint8_t type, uint8_t detail, uint32_t select, uint32_t time) {
    const struct sx11_button_grab* grab = &c->active_grab;
    uint32_t child = 0;
    if (!grab->window || grab->owner_events) {
        for (const struct sx11_window* w = target; w; w = input_window(c, w->parent)) {
            if (w->event_mask & select) {
                send_pointer_device_event(c, w, child, type, detail, time);
                return;
            }
            child = w->id;
        }
    }
    const struct sx11_window* captured = input_window(c, grab->window);
    if (captured && (grab->mask & select)) {
        child = 0;
        for (const struct sx11_window* w = target; w; w = input_window(c, w->parent))
            if (w->parent == captured->id) { child = w->id; break; }
        send_pointer_device_event(c, captured, child, type, detail, time);
    }
}
static void pointer_button(struct sx11_client* c, const struct sx11_window* hit,
                           unsigned button, int down, uint32_t time) {
    const unsigned bit = 1u << (7 + button);
    // A drag remains local to the client whose window took the press.
    if (down && hit && !(c->input_state & 0x1f00)) {
        c->pointer_press_window = hit->id;
        for (const struct sx11_window* w = hit; w; w = input_window(c, w->parent))
            for (unsigned i = 0; i < SX11_MAX_BUTTON_GRABS; ++i) {
                const struct sx11_button_grab* g = &c->button_grabs[i];
                if (g->window == w->id && (!g->button || g->button == button) &&
                    (g->modifiers == 0x8000 || g->modifiers == (c->input_state & 0xff))) {
                    c->active_grab = *g; break;
                }
            }
    }
    const struct sx11_window* target = input_window(c, c->pointer_press_window);
    if (!target) target = hit;
    pointer_device_event(c, target, down ? 4 : 5, button,
        down ? SX11_BUTTON_PRESS_MASK : SX11_BUTTON_RELEASE_MASK, time);
    if (down) c->input_state |= bit;
    else c->input_state &= ~bit;
    if (!(c->input_state & 0x1f00)) { c->pointer_press_window = 0; c->active_grab.window = 0; }
}
void sx11_pointer_wheel(struct sx11_client* c, int ticks, uint32_t time) {
    const int button = ticks > 0 ? 4 : 5;
    const unsigned count = ticks > 32 || ticks < -32 ? 32 : ticks > 0 ? ticks : -ticks;
    const struct sx11_window* hit = input_window(c, c->pointer_window);
    for (unsigned i = 0; i < count && !c->failed; ++i) {
        pointer_button(c, hit, button, 1, time);
        pointer_button(c, hit, button, 0, time);
    }
}

int sx11_input_snapshot(struct sx11_client* c, uint32_t top, int root_x, int root_y,
    int surface_x, int surface_y, int hit, int focused, uint16_t buttons, uint32_t time) {
    const struct sx11_window* w = input_window(c, top);
    if (w && (!w->mapped || w->parent != SX11_ROOT)) w = 0;
    const int moved = root_x != c->pointer_root_x || root_y != c->pointer_root_y;
    c->pointer_root_x = root_x; c->pointer_root_y = root_y;
    c->surface_x = surface_x; c->surface_y = surface_y;
    const uint32_t focus = w && focused ? w->id : 0;
    if (c->focus_window != focus) {
        focus_event(c, input_window(c, c->focus_window), 0);
        c->focus_window = focus;
        c->input_state &= 0xff00;
        focus_event(c, input_window(c, focus), 1);
    }
    const struct sx11_window* old = input_window(c, c->pointer_window);
    const struct sx11_window* next = hit ? hit_window(c, w, root_x - surface_x, root_y - surface_y) : 0;
    if (old != next) {
        const uint16_t before = c->input_state;
        c->input_state = (before & 0xff) | (buttons & 0x700);
        const struct sx11_window *from[SX11_MAX_WINDOWS], *to[SX11_MAX_WINDOWS];
        unsigned a = input_path(c, old, from), b = input_path(c, next, to);
        while (a && b && from[a - 1] == to[b - 1]) { --a; --b; }
        if (old && next && !a) { // old is an ancestor of next
            crossing(c, old, next, 0, 2, time); // Inferior
            for (unsigned i = b; i > 1; --i) crossing(c, to[i - 1], next, 1, 1, time);
            crossing(c, next, next, 1, 0, time); // Ancestor
        } else if (old && next && !b) {
            crossing(c, old, next, 0, 0, time);
            for (unsigned i = 1; i < a; ++i) crossing(c, from[i], next, 0, 1, time);
            crossing(c, next, next, 1, 2, time);
        } else {
            for (unsigned i = 0; i < a; ++i) crossing(c, from[i], next, 0, i ? 4 : 3, time);
            for (unsigned i = b; i > 0; --i) crossing(c, to[i - 1], next, 1, i == 1 ? 3 : 4, time);
        }
        c->input_state = before;
    }
    c->pointer_window = next ? next->id : 0;
    if (moved && old == next) {
        const struct sx11_window* grab = input_window(c, c->pointer_press_window);
        const unsigned held = c->input_state & 0x1f00;
        pointer_device_event(c, grab ? grab : next, 6, 0,
            SX11_POINTER_MOTION_MASK | (held ? SX11_BUTTON_MOTION_MASK | held : 0), time);
    }
    const unsigned changed = (buttons ^ c->input_state) & 0x700;
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned bit = 1u << (8 + i);
        if (changed & bit) pointer_button(c, next, i + 1, (buttons & bit) != 0, time);
    }
    return c->failed ? -1 : 0;
}

int sx11_key(struct sx11_client* c, uint8_t keycode, int down, uint8_t modifiers, uint32_t time) {
    const struct sx11_window* focus = input_window(c, c->focus_window);
    if (!focus || keycode < SX11_FIRST_KEYCODE) return 0;
    const uint8_t before = c->input_state;
    c->input_state = (c->input_state & 0xff00) | modifiers;
    const struct sx11_window* target = input_window(c, c->pointer_window);
    const struct sx11_window* p = target;
    while (p && p != focus) p = input_window(c, p->parent);
    if (!p) target = focus;
    uint32_t child = 0;
    for (p = target; p; p = input_window(c, p->parent)) {
        if (p->event_mask & (down ? SX11_KEY_PRESS_MASK : SX11_KEY_RELEASE_MASK)) {
            unsigned char r[32] = {0}; r[1] = keycode; r[30] = 1;
            pointer_fields(c, r, p, child, time);
            // Native key modifiers are the state after the transition. For
            // a modifier's own event retain its previous state on the wire.
            uint8_t modifier_bit = 0;
            for (unsigned i = 0; i < sizeof(modifier_keys); ++i)
                if (keycode == modifier_keys[i]) modifier_bit = 1u << i;
            r[28] = (modifiers & ~modifier_bit) | (before & modifier_bit);
            event(c, r, down ? 2 : 3);
            break;
        }
        if (p == focus) break;
        child = p->id;
    }
    return c->failed ? -1 : 0;
}

void sx11_composite(struct sx11_client* c, uint32_t id, uint32_t* pixels, unsigned stride, unsigned width, unsigned height) {
    struct sx11_window* w = window(c, id);
    if (w && pixels && stride >= width) composite(c, w, pixels, stride, 0, 0, 0, 0, width, height);
}
