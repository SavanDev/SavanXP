#pragma once

/* Web Viewer content-process IPC protocol (E8 in
 * docs/roadmaps/open/WEBVIEWER_ROADMAP.md).
 *
 * Neutral C: no syscalls, no NetSurf/libcss/QuickJS headers, so the UI process
 * (/system/webview.sxe), the content process (/system/webview_content.sxe) and
 * the host tests share the exact same wire definitions and bounds-checked
 * codecs. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WEBVIEW_IPC_MAGIC 0x57564331u /* "WVC1" */
#define WEBVIEW_IPC_VERSION 1u
#define WEBVIEW_IPC_PAYLOAD_MAX (32u * 1024u * 1024u)
#define WEBVIEW_IPC_SHEETS_MAX 256u
#define WEBVIEW_IPC_IMAGES_MAX 4096u

enum webview_ipc_msg_type {
    /* UI -> Content */
    WEBVIEW_MSG_PARSE = 1,
    WEBVIEW_MSG_ABORT_LOAD = 2,
    WEBVIEW_MSG_COMMIT = 3,
    WEBVIEW_MSG_RESIZE = 4,
    WEBVIEW_MSG_SET_MODE = 5,
    WEBVIEW_MSG_IMAGE_UPDATE = 6,
    WEBVIEW_MSG_CLICK = 7,
    WEBVIEW_MSG_RELOAD_FONTS = 8,
    WEBVIEW_MSG_PING = 9,
    WEBVIEW_MSG_TEST_CRASH = 10,
    WEBVIEW_MSG_TEST_HANG = 11,

    /* Content -> UI */
    WEBVIEW_MSG_SHEETS_NEEDED = 101,
    WEBVIEW_MSG_FRAME = 102,
    WEBVIEW_MSG_CLICK_RESULT = 103,
    WEBVIEW_MSG_PONG = 104,
};

enum webview_parse_flags {
    WEBVIEW_PARSE_PLAIN = 1u << 0,
    WEBVIEW_PARSE_SCRIPTING = 1u << 1,
};

enum webview_paint_op_kind {
    WEBVIEW_OP_FILL_RECT = 1,
    WEBVIEW_OP_BORDER_BAND = 2,
    WEBVIEW_OP_TEXT = 3,
    WEBVIEW_OP_MARKER_SHAPE = 4,
    WEBVIEW_OP_IMAGE = 5,
};

enum webview_paint_op_flags {
    WEBVIEW_OP_FIXED = 1u << 0,
    WEBVIEW_OP_CLIPPED = 1u << 1,
};

enum webview_border_style {
    WEBVIEW_BORDER_SOLID = 0,
    WEBVIEW_BORDER_DOTTED = 1,
    WEBVIEW_BORDER_DASHED = 2,
    WEBVIEW_BORDER_DOUBLE = 3,
};

enum webview_text_decoration {
    WEBVIEW_DECOR_UNDERLINE = 1u << 0,
    WEBVIEW_DECOR_OVERLINE = 1u << 1,
    WEBVIEW_DECOR_LINE_THROUGH = 1u << 2,
};

enum webview_marker_shape {
    WEBVIEW_MARKER_DISC = 0,
    WEBVIEW_MARKER_CIRCLE = 1,
    WEBVIEW_MARKER_SQUARE = 2,
};

enum webview_font_id {
    WEBVIEW_FACE_UI = 0,
    WEBVIEW_FACE_TITLE = 1,
    WEBVIEW_FACE_MONO = 2,
};

enum webview_img_state {
    WEBVIEW_IMG_LOADING = 0,
    WEBVIEW_IMG_READY = 1,
    WEBVIEW_IMG_FAILED = 2,
};

/* Fixed 32-byte header preceding every message payload on the pipes. */
struct webview_ipc_header {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t flags;
    uint32_t seq;
    uint32_t id;
    uint32_t payload_size;
    uint32_t arg0;
    uint32_t arg1;
};

/* Reference into a message's NUL-terminated string pool. */
struct webview_ipc_str {
    uint32_t offset;
    uint32_t length;
};

/* One fetched stylesheet in WEBVIEW_MSG_COMMIT. */
struct webview_ipc_sheet_entry {
    uint32_t sheet_index;
    uint32_t url_offset;
    uint32_t url_length;
    uint32_t data_offset;
    uint32_t data_length;
};

/* Payload of WEBVIEW_MSG_SET_MODE. */
struct webview_ipc_mode_req {
    int32_t width;
    int32_t height;
    uint32_t show_source;
};

/* One image state update in WEBVIEW_MSG_IMAGE_UPDATE. */
struct webview_ipc_image_update {
    uint32_t index;
    uint8_t state;
    uint8_t reserved[3];
    int32_t width;
    int32_t height;
};

/* Payload of WEBVIEW_MSG_CLICK. */
struct webview_ipc_click_req {
    int32_t local_x;
    int32_t local_y;
    int32_t scroll_y;
};

/* Fixed head of WEBVIEW_MSG_CLICK_RESULT, followed by NUL-terminated href
 * (href_length + 1 bytes if href_length > 0) and error (error_length + 1
 * bytes if error_length > 0). */
struct webview_ipc_click_reply {
    uint8_t cancelled;
    uint8_t has_link;
    uint8_t has_timers;
    uint8_t reserved;
    uint32_t href_length;
    uint32_t error_length;
};

/* One primitive paint operation in CSS 2.1 Appendix E order. */
struct webview_paint_op {
    uint8_t kind;
    uint8_t flags;
    /* FILL_RECT: unused.
     * BORDER_BAND: a = border_style, b = horizontal.
     * TEXT: a = face (WEBVIEW_FACE_*), b = bold, c = decoration.
     * MARKER_SHAPE: a = shape (WEBVIEW_MARKER_*).
     * IMAGE: b = failed (draw broken frame). */
    uint8_t a;
    uint8_t b;
    uint8_t c;
    uint8_t reserved[3];
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int32_t clip_x;
    int32_t clip_y;
    int32_t clip_w;
    int32_t clip_h;
    uint32_t color;
    int32_t aux; /* TEXT: baseline; IMAGE: image_index */
    uint32_t str_offset;
    uint32_t str_length;
};

/* One clickable/hoverable link rectangle, in paint order (walk backwards). */
struct webview_hit_rect {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int32_t clip_x;
    int32_t clip_y;
    int32_t clip_w;
    int32_t clip_h;
    uint32_t link_index;
    uint8_t flags;
    uint8_t reserved[3];
};

/* Fixed head of WEBVIEW_MSG_FRAME, followed by:
 *   struct webview_paint_op ops[op_count]
 *   struct webview_hit_rect hits[hit_count]
 *   struct webview_ipc_str images[image_count]
 *   struct webview_ipc_str links[link_count]
 *   char strings[string_bytes] */
struct webview_frame_head {
    uint32_t page_id;
    uint32_t frame_seq;
    int32_t layout_width;
    int32_t layout_height;
    int32_t total_height;
    uint32_t canvas_color;
    uint8_t viewport_hidden;
    uint8_t show_source;
    uint8_t scripting_active;
    uint8_t has_timers;
    struct webview_ipc_str title;
    struct webview_ipc_str script_error;
    uint32_t op_count;
    uint32_t hit_count;
    uint32_t image_count;
    uint32_t link_count;
    uint32_t string_bytes;
    uint32_t reserved;
};

/* Validated, heap-owned view of a decoded WEBVIEW_MSG_FRAME.
 * Every pointer points into `raw`, so webview_frame_free frees only `raw`. */
struct webview_frame {
    uint8_t *raw;
    size_t raw_size;
    struct webview_frame_head head;
    const struct webview_paint_op *ops;
    const struct webview_hit_rect *hits;
    const struct webview_ipc_str *images;
    const struct webview_ipc_str *links;
    const char *strings;
    const char *title;
    const char *script_error;
};

/* Validated view of WEBVIEW_MSG_PARSE payload. */
struct webview_parse_view {
    const char *url;
    size_t url_length;
    const uint8_t *body;
    size_t body_length;
};

/* Validated view of WEBVIEW_MSG_SHEETS_NEEDED payload. */
struct webview_sheets_needed_view {
    uint32_t count;
    const struct webview_ipc_str *hrefs;
    const char *strings;
    size_t string_bytes;
};

/* Input descriptor when encoding WEBVIEW_MSG_COMMIT. */
struct webview_commit_sheet_in {
    uint32_t sheet_index;
    const char *url;
    const uint8_t *data;
    size_t data_length;
};

/* Validated view of WEBVIEW_MSG_COMMIT payload. */
struct webview_commit_view {
    uint32_t page_id;
    uint32_t sheet_count;
    const struct webview_ipc_sheet_entry *sheets;
    const uint8_t *pool;
    size_t pool_bytes;
};

/* Validated view of WEBVIEW_MSG_CLICK_RESULT payload. */
struct webview_click_result_view {
    bool cancelled;
    bool has_link;
    bool has_timers;
    const char *href;
    const char *script_error;
};

/* Validate a received header's magic, version, type and payload_size cap. */
bool webview_ipc_header_valid(const struct webview_ipc_header *header);

/* Encode/decode WEBVIEW_MSG_PARSE payload. Encoder returns malloc'd buffer. */
uint8_t *webview_ipc_encode_parse(const char *url, const uint8_t *body, size_t body_length,
                                  size_t *out_size);
int webview_ipc_decode_parse(const uint8_t *payload, size_t size, struct webview_parse_view *out);

/* Encode/decode WEBVIEW_MSG_SHEETS_NEEDED payload. */
uint8_t *webview_ipc_encode_sheets_needed(const char *const *hrefs, uint32_t count, size_t *out_size);
int webview_ipc_decode_sheets_needed(const uint8_t *payload, size_t size,
                                     struct webview_sheets_needed_view *out);

/* Encode/decode WEBVIEW_MSG_COMMIT payload. */
uint8_t *webview_ipc_encode_commit(uint32_t page_id, const struct webview_commit_sheet_in *sheets,
                                   uint32_t sheet_count, size_t *out_size);
int webview_ipc_decode_commit(const uint8_t *payload, size_t size, struct webview_commit_view *out);

/* Encode/decode WEBVIEW_MSG_IMAGE_UPDATE payload. */
uint8_t *webview_ipc_encode_image_updates(const struct webview_ipc_image_update *updates,
                                          uint32_t count, size_t *out_size);
int webview_ipc_decode_image_updates(const uint8_t *payload, size_t size,
                                     const struct webview_ipc_image_update **out_updates,
                                     uint32_t *out_count);

/* Encode/decode WEBVIEW_MSG_CLICK_RESULT payload. */
uint8_t *webview_ipc_encode_click_result(bool cancelled, bool has_link, bool has_timers,
                                         const char *href, const char *script_error,
                                         size_t *out_size);
int webview_ipc_decode_click_result(const uint8_t *payload, size_t size,
                                    struct webview_click_result_view *out);

/* Validate and take ownership of a WEBVIEW_MSG_FRAME payload buffer (from
 * malloc). On success (0), `out` owns `payload`; on failure (-1), `payload`
 * is NOT freed (caller frees it) and `out` is zeroed. */
int webview_ipc_decode_frame(uint8_t *payload, size_t size, struct webview_frame *out);
void webview_frame_free(struct webview_frame *frame);

/* Hit-test link rectangles in `frame` at page-area coordinates (local_x,
 * local_y) with scroll offset `scroll_y`. Returns the link href or NULL. */
const char *webview_frame_hit_link(const struct webview_frame *frame, int local_x, int local_y,
                                   int scroll_y);
