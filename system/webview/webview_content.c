/*
 * Web Viewer content process (/system/webview_content.sxe), E8 of
 * docs/roadmaps/open/WEBVIEWER_ROADMAP.md.
 *
 * Owns HTML parsing (libhubbub + libdom), CSS selection and cascade (libcss),
 * the CSS 2.1 box tree and layout engine, painting order, display-list
 * encoding and QuickJS-ng page scripting. Communicates with /system/webview.sxe
 * solely over two inherited anonymous pipes (handle 3 = UI -> Content read end,
 * handle 4 = Content -> UI write end) and makes no network or windowd calls.
 */

#include "content_display.h"
#include "content_ipc.h"
#include "content_pipe.h"
#include "engine/webengine.h"
#include "engine/webengine_box.h"
#include "engine/webengine_script.h"
#include "sxgfx/gfx2d.h"
#include "sxgfx/sxchrome.h"
#include "sxn/sxn.h"
#include "sxn/sxngui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONTENT_RX_HANDLE 3L
#define CONTENT_TX_HANDLE 4L
#define CONTENT_TITLE_CAP 128u

/* ---- font metrics over libgfx2d / libsxfont (no windowd) ------------------- */

static struct sx_painter g_metric_painter;

static int content_font_face(void *user, int size, bool bold, bool monospace)
{
    (void)user;
    (void)bold;
    return monospace ? SX_FONT_MONO : size >= 18 ? SX_FONT_UI_TITLE : SX_FONT_UI;
}

static uint8_t content_map_face(int engine_face)
{
    if (engine_face == SX_FONT_MONO)
    {
        return WEBVIEW_FACE_MONO;
    }
    if (engine_face == SX_FONT_UI_TITLE)
    {
        return WEBVIEW_FACE_TITLE;
    }
    return WEBVIEW_FACE_UI;
}

static int content_font_width(void *user, int face, bool bold, const char *text, size_t length)
{
    char small[256];
    char *copy = length < sizeof(small) ? small : malloc(length + 1u);
    int characters = 0;
    int width;
    int previous;

    (void)user;
    for (size_t i = 0; i < length; ++i)
    {
        characters += ((unsigned char)text[i] & 0xc0u) != 0x80u;
    }
    if (copy == NULL)
    {
        return characters * 8;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    previous = sx_painter_set_font(&g_metric_painter, face);
    width = sx_painter_text_width(&g_metric_painter, copy);
    (void)sx_painter_set_font(&g_metric_painter, previous);
    if (copy != small)
    {
        free(copy);
    }
    return width + (bold ? characters : 0);
}

static void content_font_metrics(void *user, int face, int *ascent, int *descent)
{
    int previous = sx_painter_set_font(&g_metric_painter, face);
    int height = sx_painter_text_height(&g_metric_painter);

    (void)user;
    (void)sx_painter_set_font(&g_metric_painter, previous);
    *ascent = face == SX_FONT_UI_TITLE ? height * 12 / 17
        : face == SX_FONT_MONO         ? height * 13 / 16
                                       : height * 11 / 13;
    *descent = height - *ascent;
}

static const struct webengine_fonts k_content_fonts = {
    NULL, content_font_face, content_font_width, content_font_metrics,
};

/* ---- candidate and active page state --------------------------------------- */

struct content_sheet {
    dom_element *element;
    char *url;
    uint8_t *data;
    size_t length;
};

struct content_img_state {
    char *url;
    uint8_t state;
    int width;
    int height;
};

struct content_candidate {
    uint32_t nav_id;
    bool plain;
    bool scripting;
    char *url;
    uint8_t *raw;
    size_t raw_length;
    dom_document *document;
    dom_element **sheet_elements;
    uint32_t sheet_count;
};

struct content_page {
    uint32_t page_id;
    uint32_t frame_seq;
    bool plain;
    bool scripting;
    bool show_source;
    int viewport_w;
    int viewport_h;
    char *url;
    uint8_t *raw;
    size_t raw_length;
    dom_document *document;
    struct content_sheet *sheets;
    uint32_t sheet_count;
    struct webengine_script *script;
    const char *script_error;
    struct webengine_tree *tree;
    char title[CONTENT_TITLE_CAP];
    struct content_img_state *images;
    size_t image_count;
    size_t image_capacity;
};

static css_stylesheet *g_ua;
static struct content_candidate g_cand;
static struct content_page g_page;
static struct webview_pipe_rx g_rx;
static struct webview_pipe_tx g_tx;

static int html_space(unsigned char value)
{
    return value == ' ' || value == '\t' || value == '\n' || value == '\r' || value == '\f';
}

static void set_title(const char *text, size_t length)
{
    size_t used = 0;
    size_t i;

    for (i = 0; i < length && used + 1u < sizeof(g_page.title); ++i)
    {
        unsigned char value = (unsigned char)text[i];

        if (html_space(value))
        {
            if (used == 0 || g_page.title[used - 1u] == ' ')
            {
                continue;
            }
            value = ' ';
        }
        if (value >= 32u)
        {
            g_page.title[used++] = (char)value;
        }
    }
    if (i < length && ((unsigned char)text[i] & 0xc0u) == 0x80u)
    {
        do
        {
            --used;
        } while (used > 0 && ((unsigned char)g_page.title[used] & 0xc0u) == 0x80u);
    }
    if (used > 0 && g_page.title[used - 1u] == ' ')
    {
        --used;
    }
    g_page.title[used] = '\0';
}

static void find_title(dom_document *document)
{
    dom_string *name = NULL;
    dom_nodelist *list = NULL;
    dom_node *title = NULL;
    dom_string *text = NULL;
    uint32_t count = 0;

    g_page.title[0] = '\0';
    if (document == NULL || dom_string_create((const uint8_t *)"title", 5, &name) != DOM_NO_ERR)
    {
        return;
    }
    if (dom_document_get_elements_by_tag_name(document, name, &list) == DOM_NO_ERR && list != NULL &&
        dom_nodelist_get_length(list, &count) == DOM_NO_ERR && count > 0 &&
        dom_nodelist_item(list, 0, &title) == DOM_NO_ERR && title != NULL &&
        dom_node_get_text_content(title, &text) == DOM_NO_ERR && text != NULL)
    {
        set_title(dom_string_data(text), dom_string_byte_length(text));
    }
    dom_string_unref(text);
    dom_node_unref(title);
    if (list != NULL)
    {
        dom_nodelist_unref(list);
    }
    dom_string_unref(name);
}

static void candidate_clear(void)
{
    for (uint32_t i = 0; i < g_cand.sheet_count; ++i)
    {
        dom_node_unref(g_cand.sheet_elements[i]);
    }
    free(g_cand.sheet_elements);
    dom_node_unref(g_cand.document);
    free(g_cand.url);
    free(g_cand.raw);
    memset(&g_cand, 0, sizeof(g_cand));
}

static void page_clear(void)
{
    webengine_script_close(g_page.script);
    webengine_tree_free(g_page.tree);
    for (uint32_t i = 0; i < g_page.sheet_count; ++i)
    {
        dom_node_unref(g_page.sheets[i].element);
        free(g_page.sheets[i].url);
        free(g_page.sheets[i].data);
    }
    free(g_page.sheets);
    dom_node_unref(g_page.document);
    free(g_page.url);
    free(g_page.raw);
    for (size_t i = 0; i < g_page.image_count; ++i)
    {
        free(g_page.images[i].url);
    }
    free(g_page.images);
    memset(&g_page, 0, sizeof(g_page));
}

static void page_record_image(const char *url, uint8_t state, int width, int height)
{
    if (url == NULL)
    {
        return;
    }
    for (size_t i = 0; i < g_page.image_count; ++i)
    {
        if (strcmp(g_page.images[i].url, url) == 0)
        {
            g_page.images[i].state = state;
            g_page.images[i].width = width;
            g_page.images[i].height = height;
            return;
        }
    }
    if (g_page.image_count == g_page.image_capacity)
    {
        size_t cap = g_page.image_capacity ? g_page.image_capacity * 2u : 16u;
        struct content_img_state *grown = realloc(g_page.images, cap * sizeof(*grown));
        if (grown == NULL)
        {
            return;
        }
        g_page.images = grown;
        g_page.image_capacity = cap;
    }
    char *copy = strdup(url);
    if (copy == NULL)
    {
        return;
    }
    g_page.images[g_page.image_count++] = (struct content_img_state){
        .url = copy, .state = state, .width = width, .height = height,
    };
}

static void page_apply_cached_images(struct webengine_tree *tree)
{
    if (tree == NULL)
    {
        return;
    }
    for (size_t i = 0; i < tree->image_count; ++i)
    {
        if (tree->images[i].url == NULL)
        {
            continue;
        }
        for (size_t j = 0; j < g_page.image_count; ++j)
        {
            if (strcmp(tree->images[i].url, g_page.images[j].url) == 0)
            {
                tree->images[i].state = g_page.images[j].state;
                tree->images[i].width = g_page.images[j].width;
                tree->images[i].height = g_page.images[j].height;
                break;
            }
        }
    }
}

static struct webengine_sheet_source content_link_sheet(void *user, dom_element *element)
{
    (void)user;
    for (uint32_t i = 0; i < g_page.sheet_count; ++i)
    {
        if (g_page.sheets[i].element == element)
        {
            return (struct webengine_sheet_source){
                .data = g_page.sheets[i].data,
                .length = g_page.sheets[i].length,
                .url = g_page.sheets[i].url,
            };
        }
    }
    return (struct webengine_sheet_source){0};
}

static int send_message(uint16_t type, uint32_t seq, uint32_t id, uint32_t arg0, uint32_t arg1,
                        uint8_t *payload, size_t payload_size)
{
    struct webview_ipc_header header = {
        .magic = WEBVIEW_IPC_MAGIC,
        .version = WEBVIEW_IPC_VERSION,
        .type = type,
        .flags = 0,
        .seq = seq,
        .id = id,
        .payload_size = (uint32_t)payload_size,
        .arg0 = arg0,
        .arg1 = arg1,
    };

    return webview_pipe_tx_enqueue(&g_tx, &header, payload);
}

static int rebuild_and_send_frame(uint32_t seq, bool rebuild_tree)
{
    int w = g_page.viewport_w > 40 ? g_page.viewport_w : 40;
    int h = g_page.viewport_h > 1 ? g_page.viewport_h : 1;

    if (rebuild_tree || g_page.tree == NULL)
    {
        webengine_tree_free(g_page.tree);
        g_page.tree = NULL;
        if (g_page.show_source || g_page.plain)
        {
            g_page.title[0] = '\0';
            g_page.tree = webengine_tree_text(
                g_page.raw != NULL ? (const char *)g_page.raw : "",
                g_page.raw_length, 16, &k_content_fonts);
        }
        else if (g_page.document != NULL && g_ua != NULL)
        {
            struct webengine_styles styles;

            find_title(g_page.document);
            if (webengine_styles_open(&styles, g_page.document,
                                      g_page.url != NULL ? g_page.url : "",
                                      g_ua, content_link_sheet, NULL) == 0)
            {
                styles.scripting = g_page.script != NULL;
                g_page.tree = webengine_tree_build(g_page.document, &styles, &k_content_fonts);
                webengine_styles_close(&styles);
            }
            if (g_page.tree != NULL)
            {
                page_apply_cached_images(g_page.tree);
            }
        }
    }

    if (g_page.tree == NULL ||
        webengine_layout(g_page.tree, &k_content_fonts, w, h) != 0)
    {
        return send_message(WEBVIEW_MSG_FRAME, seq, g_page.page_id, 1u, 0, NULL, 0);
    }

    struct webview_display_params params = {
        .page_id = g_page.page_id,
        .frame_seq = ++g_page.frame_seq,
        .layout_width = w,
        .layout_height = h,
        .field_color = SXCHROME_COLOR_FIELD,
        .show_source = g_page.show_source,
        .scripting_active = g_page.script != NULL,
        .has_timers = webengine_script_has_timers(g_page.script),
        .title = g_page.title,
        .script_error = g_page.script_error,
        .map_face = content_map_face,
    };
    size_t payload_size = 0;
    uint8_t *payload = webview_display_encode_frame(g_page.tree, &params, &payload_size);
    if (payload == NULL)
    {
        return send_message(WEBVIEW_MSG_FRAME, seq, g_page.page_id, 1u, 0, NULL, 0);
    }
    return send_message(WEBVIEW_MSG_FRAME, seq, g_page.page_id, 0, 0, payload, payload_size);
}

/* ---- sheet enumeration during PARSE ---------------------------------------- */

struct sheet_collect {
    dom_element **elements;
    char **hrefs;
    uint32_t count;
    uint32_t cap;
};

static int collect_sheet(void *user, dom_element *element, const char *href)
{
    struct sheet_collect *c = user;

    if (href == NULL || c->count >= WEBVIEW_IPC_SHEETS_MAX)
    {
        return 0;
    }
    if (c->count == c->cap)
    {
        uint32_t cap = c->cap ? c->cap * 2u : 8u;
        dom_element **elems = realloc(c->elements, (size_t)cap * sizeof(*elems));
        char **hrefs = realloc(c->hrefs, (size_t)cap * sizeof(*hrefs));

        if (elems == NULL || hrefs == NULL)
        {
            free(elems != NULL ? elems : c->elements);
            free(hrefs != NULL ? hrefs : c->hrefs);
            c->elements = NULL;
            c->hrefs = NULL;
            return -1;
        }
        c->elements = elems;
        c->hrefs = hrefs;
        c->cap = cap;
    }
    char *copy = strdup(href);
    if (copy == NULL)
    {
        return -1;
    }
    dom_node_ref(element);
    c->elements[c->count] = element;
    c->hrefs[c->count] = copy;
    c->count++;
    return 0;
}

static void handle_parse(const struct webview_ipc_header *header, const uint8_t *payload)
{
    struct webview_parse_view view;
    struct sheet_collect sc = {0};
    bool plain = (header->arg0 & WEBVIEW_PARSE_PLAIN) != 0;
    bool scripting = (header->arg0 & WEBVIEW_PARSE_SCRIPTING) != 0;

    candidate_clear();
    if (webview_ipc_decode_parse(payload, header->payload_size, &view) != 0)
    {
        (void)send_message(WEBVIEW_MSG_SHEETS_NEEDED, header->seq, header->id, 1u, 0, NULL, 0);
        return;
    }
    g_cand.url = strdup(view.url);
    if (g_cand.url == NULL)
    {
        (void)send_message(WEBVIEW_MSG_SHEETS_NEEDED, header->seq, header->id, 1u, 0, NULL, 0);
        return;
    }
    if (view.body_length > 0)
    {
        g_cand.raw = malloc(view.body_length + 1u);
        if (g_cand.raw == NULL)
        {
            candidate_clear();
            (void)send_message(WEBVIEW_MSG_SHEETS_NEEDED, header->seq, header->id, 1u, 0, NULL, 0);
            return;
        }
        memcpy(g_cand.raw, view.body, view.body_length);
        g_cand.raw[view.body_length] = '\0';
        g_cand.raw_length = view.body_length;
    }
    g_cand.nav_id = header->id;
    g_cand.plain = plain;
    g_cand.scripting = scripting;

    if (!plain)
    {
        const uint8_t *html = g_cand.raw != NULL ? g_cand.raw : (const uint8_t *)"";
        g_cand.document = webengine_parse_html_mode(html, g_cand.raw_length, NULL, NULL, 0, scripting);
        if (g_cand.document == NULL ||
            webengine_visit_sheets(g_cand.document, collect_sheet, &sc) != 0)
        {
            for (uint32_t i = 0; i < sc.count; ++i)
            {
                dom_node_unref(sc.elements[i]);
                free(sc.hrefs[i]);
            }
            free(sc.elements);
            free(sc.hrefs);
            candidate_clear();
            (void)send_message(WEBVIEW_MSG_SHEETS_NEEDED, header->seq, header->id, 1u, 0, NULL, 0);
            return;
        }
        g_cand.sheet_elements = sc.elements;
        g_cand.sheet_count = sc.count;
    }

    size_t out_size = 0;
    uint8_t *out = webview_ipc_encode_sheets_needed(
        (const char *const *)sc.hrefs, sc.count, &out_size);
    for (uint32_t i = 0; i < sc.count; ++i)
    {
        free(sc.hrefs[i]);
    }
    free(sc.hrefs);
    if (out == NULL)
    {
        candidate_clear();
        (void)send_message(WEBVIEW_MSG_SHEETS_NEEDED, header->seq, header->id, 1u, 0, NULL, 0);
        return;
    }
    (void)send_message(WEBVIEW_MSG_SHEETS_NEEDED, header->seq, header->id, 0, 0, out, out_size);
}

static void handle_commit(const struct webview_ipc_header *header, const uint8_t *payload)
{
    struct webview_commit_view view = {0};

    if (webview_ipc_decode_commit(payload, header->payload_size, &view) != 0 ||
        g_cand.nav_id == 0 || g_cand.nav_id != header->id)
    {
        (void)send_message(WEBVIEW_MSG_FRAME, header->seq,
                           g_cand.nav_id == header->id ? view.page_id : 0, 1u, 0, NULL, 0);
        return;
    }

    page_clear();
    g_page.page_id = view.page_id;
    g_page.plain = g_cand.plain;
    g_page.scripting = g_cand.scripting;
    g_page.show_source = false;
    g_page.viewport_w = (int)header->arg0;
    g_page.viewport_h = (int)header->arg1;
    g_page.url = g_cand.url;
    g_page.raw = g_cand.raw;
    g_page.raw_length = g_cand.raw_length;
    g_page.document = g_cand.document;
    g_cand.url = NULL;
    g_cand.raw = NULL;
    g_cand.raw_length = 0;
    g_cand.document = NULL;

    if (view.sheet_count > 0 && g_cand.sheet_count > 0)
    {
        g_page.sheets = calloc(view.sheet_count, sizeof(*g_page.sheets));
        if (g_page.sheets != NULL)
        {
            uint32_t used = 0;
            for (uint32_t i = 0; i < view.sheet_count; ++i)
            {
                const struct webview_ipc_sheet_entry *e = &view.sheets[i];

                if (e->sheet_index >= g_cand.sheet_count || g_cand.sheet_elements[e->sheet_index] == NULL)
                {
                    continue;
                }
                char *url_copy = strdup((const char *)(view.pool + e->url_offset));
                uint8_t *data_copy = e->data_length > 0 ? malloc(e->data_length) : NULL;
                if (url_copy == NULL || (e->data_length > 0 && data_copy == NULL))
                {
                    free(url_copy);
                    free(data_copy);
                    continue;
                }
                if (e->data_length > 0)
                {
                    memcpy(data_copy, view.pool + e->data_offset, e->data_length);
                }
                dom_node_ref(g_cand.sheet_elements[e->sheet_index]);
                g_page.sheets[used++] = (struct content_sheet){
                    .element = g_cand.sheet_elements[e->sheet_index],
                    .url = url_copy,
                    .data = data_copy,
                    .length = e->data_length,
                };
            }
            g_page.sheet_count = used;
        }
    }
    candidate_clear();

    if (g_page.document != NULL && g_page.scripting && !g_page.plain)
    {
        g_page.script = webengine_script_open(g_page.document, sxn_clock_ns);
        if (g_page.script != NULL)
        {
            webengine_script_load(g_page.script);
            (void)webengine_script_changed(g_page.script);
            g_page.script_error = webengine_script_error(g_page.script);
        }
        else
        {
            g_page.script_error = "Cannot start page scripting.";
        }
    }
    (void)rebuild_and_send_frame(header->seq, true);
}

/* Exact counterpart of the old in-process webview_hit_at for live DOM clicks. */
static const char *hit_test_tree(int local_x, int local_y, int scroll_y, dom_node **out_hit)
{
    if (g_page.tree == NULL)
    {
        return NULL;
    }
    for (size_t i = g_page.tree->paint_count; i > 0; --i)
    {
        const struct webengine_paint *item = &g_page.tree->paint[i - 1u];
        const struct webengine_box *box = item->box;
        int px = local_x;
        int py = item->fixed ? local_y : local_y + scroll_y;

        if (item->clip.on &&
            (px < item->clip.x || px >= item->clip.x + item->clip.width ||
             py < item->clip.y || py >= item->clip.y + item->clip.height))
        {
            continue;
        }
        if (item->kind == WEBENGINE_PAINT_BLOCK &&
            px >= box->x && px < box->x + box->width &&
            py >= box->y && py < box->y + box->height)
        {
            if (out_hit != NULL && box->element != NULL)
            {
                *out_hit = dom_node_ref(box->element);
                if (box->link < 0 || box->image < 0)
                {
                    return NULL;
                }
            }
            if (box->link >= 0 && box->image >= 0)
            {
                return g_page.tree->links[box->link];
            }
        }
        if (item->kind != WEBENGINE_PAINT_LINES)
        {
            continue;
        }
        for (size_t l = box->first_line; l < box->first_line + box->line_count; ++l)
        {
            const struct webengine_line *line = &g_page.tree->lines[l];

            for (size_t f = line->first_fragment; f < line->first_fragment + line->fragment_count; ++f)
            {
                const struct webengine_fragment *fragment = &g_page.tree->fragments[f];
                int link = fragment->box->link;

                if (fragment->type != WEBENGINE_FRAGMENT_MARKER &&
                    px >= fragment->x && px < fragment->x + fragment->width &&
                    py >= fragment->y && py < fragment->y + fragment->height)
                {
                    if (out_hit != NULL && fragment->box->element != NULL)
                    {
                        *out_hit = dom_node_ref(fragment->box->element);
                        if (link < 0)
                        {
                            return NULL;
                        }
                    }
                    if (link >= 0)
                    {
                        return g_page.tree->links[link];
                    }
                }
            }
        }
    }
    return NULL;
}

static void handle_click(const struct webview_ipc_header *header, const uint8_t *payload)
{
    struct webview_ipc_click_req req;
    bool cancelled = false;
    bool has_link = false;
    char *href_copy = NULL;

    if (header->payload_size == sizeof(req) && header->id == g_page.page_id && g_page.tree != NULL)
    {
        dom_node *hit = NULL;
        const char *href;

        memcpy(&req, payload, sizeof(req));
        href = hit_test_tree(req.local_x, req.local_y, req.scroll_y,
                             (g_page.script != NULL && !g_page.show_source) ? &hit : NULL);
        if (href != NULL)
        {
            href_copy = strdup(href);
            has_link = href_copy != NULL;
        }
        if (g_page.script != NULL && !g_page.show_source)
        {
            cancelled = webengine_script_click(g_page.script, hit);
            dom_node_unref(hit);
            bool changed = webengine_script_changed(g_page.script);
            const char *err = webengine_script_error(g_page.script);
            bool err_changed = err != g_page.script_error;
            g_page.script_error = err;
            if (changed || err_changed)
            {
                (void)rebuild_and_send_frame(0, changed);
            }
        }
        else
        {
            dom_node_unref(hit);
        }
    }

    size_t out_size = 0;
    uint8_t *out = webview_ipc_encode_click_result(
        cancelled, has_link, webengine_script_has_timers(g_page.script),
        href_copy, g_page.script_error, &out_size);
    free(href_copy);
    (void)send_message(WEBVIEW_MSG_CLICK_RESULT, header->seq, header->id, 0, 0, out, out_size);
}

static void handle_message(const struct webview_ipc_header *header, const uint8_t *payload)
{
    switch (header->type)
    {
    case WEBVIEW_MSG_PARSE:
        handle_parse(header, payload);
        break;
    case WEBVIEW_MSG_ABORT_LOAD:
        if (g_cand.nav_id != 0 && (header->id == 0 || g_cand.nav_id == header->id))
        {
            candidate_clear();
        }
        break;
    case WEBVIEW_MSG_COMMIT:
        handle_commit(header, payload);
        break;
    case WEBVIEW_MSG_RESIZE:
        if (header->id == g_page.page_id && g_page.page_id != 0)
        {
            g_page.viewport_w = (int)header->arg0;
            g_page.viewport_h = (int)header->arg1;
            (void)rebuild_and_send_frame(header->seq, false);
        }
        else
        {
            (void)send_message(WEBVIEW_MSG_PONG, header->seq, header->id, 0, 0, NULL, 0);
        }
        break;
    case WEBVIEW_MSG_SET_MODE:
        if (header->payload_size == sizeof(struct webview_ipc_mode_req) &&
            header->id == g_page.page_id && g_page.page_id != 0)
        {
            struct webview_ipc_mode_req req;
            memcpy(&req, payload, sizeof(req));
            g_page.viewport_w = req.width;
            g_page.viewport_h = req.height;
            g_page.show_source = req.show_source != 0;
            (void)rebuild_and_send_frame(header->seq, true);
        }
        else
        {
            (void)send_message(WEBVIEW_MSG_PONG, header->seq, header->id, 0, 0, NULL, 0);
        }
        break;
    case WEBVIEW_MSG_IMAGE_UPDATE:
    {
        const struct webview_ipc_image_update *updates = NULL;
        uint32_t count = 0;

        if (header->id == g_page.page_id && g_page.tree != NULL &&
            webview_ipc_decode_image_updates(payload, header->payload_size, &updates, &count) == 0)
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                if (updates[i].index < g_page.tree->image_count)
                {
                    struct webengine_image *img = &g_page.tree->images[updates[i].index];
                    img->state = updates[i].state;
                    img->width = updates[i].width;
                    img->height = updates[i].height;
                    page_record_image(img->url, updates[i].state, updates[i].width, updates[i].height);
                }
            }
            if (!g_page.show_source && !g_page.plain)
            {
                (void)rebuild_and_send_frame(header->seq, false);
                break;
            }
        }
        (void)send_message(WEBVIEW_MSG_PONG, header->seq, header->id, 0, 0, NULL, 0);
        break;
    }
    case WEBVIEW_MSG_CLICK:
        handle_click(header, payload);
        break;
    case WEBVIEW_MSG_RELOAD_FONTS:
        (void)sxngui_reload_interface_faces();
        if (g_page.page_id != 0)
        {
            if (header->arg0 > 0)
            {
                g_page.viewport_w = (int)header->arg0;
            }
            if (header->arg1 > 0)
            {
                g_page.viewport_h = (int)header->arg1;
            }
            (void)rebuild_and_send_frame(header->seq, true);
        }
        else
        {
            (void)send_message(WEBVIEW_MSG_PONG, header->seq, 0, 0, 0, NULL, 0);
        }
        break;
    case WEBVIEW_MSG_PING:
        (void)send_message(WEBVIEW_MSG_PONG, header->seq, g_page.page_id, 0, 0, NULL, 0);
        break;
    case WEBVIEW_MSG_TEST_CRASH:
    {
        /* Diagnostic command from local about:crash: trigger a real page fault. */
        volatile int *fault = (volatile int *)0;
        *fault = 0x5756;
        break;
    }
    case WEBVIEW_MSG_TEST_HANG:
    {
        /* Diagnostic command from local about:hang: park until terminated. */
        long ev = sxn_event_create(0);
        for (;;)
        {
            if (ev >= 0)
            {
                (void)sxn_wait_one(ev, 60000);
            }
        }
        break;
    }
    default:
        break;
    }
}

static void tick_scripts(void)
{
    if (g_page.script == NULL)
    {
        return;
    }
    webengine_script_tick(g_page.script);
    bool changed = webengine_script_changed(g_page.script);
    const char *err = webengine_script_error(g_page.script);
    bool err_changed = err != g_page.script_error;
    g_page.script_error = err;
    if ((changed && !g_page.show_source) || err_changed)
    {
        (void)rebuild_and_send_frame(0, changed && !g_page.show_source);
    }
}

int main(void)
{
    uint64_t next_tick_ns = 0;

    (void)sxn_set_nonblocking(CONTENT_RX_HANDLE, 1);
    (void)sxn_set_nonblocking(CONTENT_TX_HANDLE, 1);
    (void)sxngui_load_interface_faces();
    g_metric_painter.font = SX_FONT_UI;

    if (webengine_init() != 0)
    {
        return 1;
    }
    g_ua = webengine_stylesheet("", (const uint8_t *)webengine_ua_css, webengine_ua_css_length, false);
    if (g_ua == NULL)
    {
        webengine_fini();
        return 1;
    }

    webview_pipe_rx_init(&g_rx);
    webview_pipe_tx_init(&g_tx);

    for (;;)
    {
        for (;;)
        {
            struct webview_ipc_header header;
            uint8_t *payload = NULL;
            int got = webview_pipe_rx_step(&g_rx, CONTENT_RX_HANDLE, &header, &payload);

            if (got < 0)
            {
                goto done;
            }
            if (got == 0)
            {
                break;
            }
            handle_message(&header, payload);
            free(payload);
            if (webview_pipe_tx_step(&g_tx, CONTENT_TX_HANDLE) < 0)
            {
                goto done;
            }
        }

        if (webengine_script_has_timers(g_page.script))
        {
            uint64_t now = sxn_clock_ns();
            if (next_tick_ns == 0 || now >= next_tick_ns)
            {
                tick_scripts();
                next_tick_ns = sxn_clock_ns() + UINT64_C(16000000);
            }
        }
        else
        {
            next_tick_ns = 0;
        }

        if (webview_pipe_tx_step(&g_tx, CONTENT_TX_HANDLE) < 0)
        {
            goto done;
        }

        struct sxn_io_interest interests[2];
        unsigned long count = 0;
        long timeout_ms = -1;

        interests[count++] = (struct sxn_io_interest){
            .handle = (int32_t)CONTENT_RX_HANDLE,
            .interests = SXN_IO_READ,
        };
        if (webview_pipe_tx_pending(&g_tx))
        {
            interests[count++] = (struct sxn_io_interest){
                .handle = (int32_t)CONTENT_TX_HANDLE,
                .interests = SXN_IO_WRITE,
            };
        }
        if (webengine_script_has_timers(g_page.script))
        {
            uint64_t now = sxn_clock_ns();
            if (next_tick_ns <= now)
            {
                timeout_ms = 1;
            }
            else
            {
                uint64_t diff_ms = (next_tick_ns - now + UINT64_C(999999)) / UINT64_C(1000000);
                timeout_ms = diff_ms > 16u ? 16 : (long)diff_ms;
            }
        }
        (void)sxn_wait_io(interests, count, timeout_ms);
    }

done:
    webview_pipe_rx_reset(&g_rx);
    webview_pipe_tx_clear(&g_tx);
    candidate_clear();
    page_clear();
    css_stylesheet_destroy(g_ua);
    webengine_fini();
    return 0;
}
