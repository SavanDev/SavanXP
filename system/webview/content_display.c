#include "content_display.h"

#include <stdlib.h>
#include <string.h>

struct display_builder {
    const struct webengine_tree *tree;
    uint32_t field_color;
    uint8_t (*map_face)(int engine_face);

    struct webview_paint_op *ops;
    uint32_t op_count;
    uint32_t op_cap;

    struct webview_hit_rect *hits;
    uint32_t hit_count;
    uint32_t hit_cap;

    char *strings;
    uint32_t str_len;
    uint32_t str_cap;

    bool failed;
};

static uint32_t color_over(css_color color, uint32_t background)
{
    unsigned alpha = color >> 24;

    if (alpha == 255)
    {
        return color & 0xffffffu;
    }
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 24; shift += 8)
    {
        unsigned from = (color >> shift) & 255u;
        unsigned to = (background >> shift) & 255u;

        result |= ((from * alpha + to * (255u - alpha) + 127u) / 255u) << shift;
    }
    return result;
}

static uint32_t canvas_color(const struct display_builder *b)
{
    return b->tree != NULL ? color_over(b->tree->canvas, b->field_color) : b->field_color;
}

static uint32_t backdrop_color(const struct display_builder *b, const struct webengine_box *box)
{
    const struct webengine_box *chain[32];
    int count = 0;
    uint32_t color;

    for (; box != NULL && count < 32; box = box->parent)
    {
        if (box->type != WEBENGINE_BOX_BLOCK && box->type != WEBENGINE_BOX_INLINE)
        {
            continue;
        }
        if ((box->style->background >> 24) != 0 && box != b->tree->canvas_source)
        {
            chain[count++] = box;
            if ((box->style->background >> 24) == 255)
            {
                break;
            }
        }
    }
    color = canvas_color(b);
    while (count > 0)
    {
        color = color_over(chain[--count]->style->background, color);
    }
    return color;
}

static uint32_t shade_color(uint32_t color, int light)
{
    uint32_t result = 0;

    for (unsigned shift = 0; shift < 24; shift += 8)
    {
        unsigned value = (color >> shift) & 255u;

        value = light ? value + (255u - value) * 3u / 4u : value;
        result |= value << shift;
    }
    return result;
}

static int box_visible(const struct webengine_box_style *style)
{
    return style->visibility != CSS_VISIBILITY_HIDDEN &&
           style->visibility != CSS_VISIBILITY_COLLAPSE;
}

static int cell_empty(const struct webengine_box *box)
{
    for (const struct webengine_box *child = box->first; child != NULL; child = child->next)
    {
        if (child->type != WEBENGINE_BOX_BLOCK || webengine_box_floats(child) ||
            child->first != NULL || child->line_count > 0)
        {
            return 0;
        }
    }
    return box->line_count == 0;
}

static struct webview_ipc_str add_string(struct display_builder *b, const char *text, size_t len)
{
    struct webview_ipc_str out = {0, 0};

    if (b->failed || text == NULL || len == 0)
    {
        return out;
    }
    if (len + 1u > WEBVIEW_IPC_PAYLOAD_MAX - b->str_len)
    {
        b->failed = true;
        return out;
    }
    uint32_t need = b->str_len + (uint32_t)len + 1u;
    if (need > b->str_cap)
    {
        uint32_t cap = b->str_cap ? b->str_cap : 1024u;
        while (cap < need)
        {
            cap = cap <= WEBVIEW_IPC_PAYLOAD_MAX / 2u ? cap * 2u : WEBVIEW_IPC_PAYLOAD_MAX;
        }
        char *grown = realloc(b->strings, cap);
        if (grown == NULL)
        {
            b->failed = true;
            return out;
        }
        b->strings = grown;
        b->str_cap = cap;
    }
    out.offset = b->str_len;
    out.length = (uint32_t)len;
    memcpy(b->strings + b->str_len, text, len);
    b->strings[b->str_len + len] = '\0';
    b->str_len = need;
    return out;
}

static void push_op(struct display_builder *b, const struct webview_paint_op *op)
{
    if (b->failed)
    {
        return;
    }
    if (b->op_count == b->op_cap)
    {
        uint32_t cap = b->op_cap ? b->op_cap * 2u : 64u;
        if (cap < b->op_cap || (size_t)cap > WEBVIEW_IPC_PAYLOAD_MAX / sizeof(*b->ops))
        {
            b->failed = true;
            return;
        }
        struct webview_paint_op *grown = realloc(b->ops, (size_t)cap * sizeof(*grown));
        if (grown == NULL)
        {
            b->failed = true;
            return;
        }
        b->ops = grown;
        b->op_cap = cap;
    }
    b->ops[b->op_count++] = *op;
}

static void push_hit(struct display_builder *b, int x, int y, int w, int h, uint32_t link_index,
                     bool fixed, struct webengine_clip clip)
{
    struct webview_hit_rect hit = {0};

    if (b->failed || w <= 0 || h <= 0)
    {
        return;
    }
    if (b->hit_count == b->hit_cap)
    {
        uint32_t cap = b->hit_cap ? b->hit_cap * 2u : 32u;
        if (cap < b->hit_cap || (size_t)cap > WEBVIEW_IPC_PAYLOAD_MAX / sizeof(*b->hits))
        {
            b->failed = true;
            return;
        }
        struct webview_hit_rect *grown = realloc(b->hits, (size_t)cap * sizeof(*grown));
        if (grown == NULL)
        {
            b->failed = true;
            return;
        }
        b->hits = grown;
        b->hit_cap = cap;
    }
    hit.x = x;
    hit.y = y;
    hit.width = w;
    hit.height = h;
    hit.link_index = link_index;
    hit.flags = (fixed ? WEBVIEW_OP_FIXED : 0) | (clip.on ? WEBVIEW_OP_CLIPPED : 0);
    if (clip.on)
    {
        hit.clip_x = clip.x;
        hit.clip_y = clip.y;
        hit.clip_w = clip.width;
        hit.clip_h = clip.height;
    }
    b->hits[b->hit_count++] = hit;
}

static struct webview_paint_op base_op(uint8_t kind, bool fixed, struct webengine_clip clip)
{
    struct webview_paint_op op = {0};

    op.kind = kind;
    op.flags = (fixed ? WEBVIEW_OP_FIXED : 0) | (clip.on ? WEBVIEW_OP_CLIPPED : 0);
    if (clip.on)
    {
        op.clip_x = clip.x;
        op.clip_y = clip.y;
        op.clip_w = clip.width;
        op.clip_h = clip.height;
    }
    return op;
}

static void emit_fill_rect(struct display_builder *b, int x, int y, int w, int h, uint32_t color,
                           bool fixed, struct webengine_clip clip)
{
    if (w <= 0 || h <= 0)
    {
        return;
    }
    struct webview_paint_op op = base_op(WEBVIEW_OP_FILL_RECT, fixed, clip);
    op.x = x;
    op.y = y;
    op.width = w;
    op.height = h;
    op.color = color;
    push_op(b, &op);
}

static uint8_t map_border_style(uint8_t css_style)
{
    if (css_style == CSS_BORDER_STYLE_DOTTED)
    {
        return WEBVIEW_BORDER_DOTTED;
    }
    if (css_style == CSS_BORDER_STYLE_DASHED)
    {
        return WEBVIEW_BORDER_DASHED;
    }
    if (css_style == CSS_BORDER_STYLE_DOUBLE)
    {
        return WEBVIEW_BORDER_DOUBLE;
    }
    return WEBVIEW_BORDER_SOLID;
}

static void emit_borders(struct display_builder *b, const struct webengine_box_style *style,
                         int x, int y, int width, int height, int left_edge, int right_edge,
                         uint32_t backdrop, bool fixed, struct webengine_clip clip)
{
    const int top = style->border_width[WEBENGINE_TOP];
    const int bottom = style->border_width[WEBENGINE_BOTTOM];
    const int left = left_edge ? style->border_width[WEBENGINE_LEFT] : 0;
    const int right = right_edge ? style->border_width[WEBENGINE_RIGHT] : 0;
    const int bands[4][4] = {
        { x, y, width, top },
        { x + width - right, y + top, right, height - top - bottom },
        { x, y + height - bottom, width, bottom },
        { x, y + top, left, height - top - bottom },
    };

    for (int side = 0; side < 4; ++side)
    {
        uint8_t kind = style->border_style[side];
        uint32_t color;
        int light = 0;

        if (bands[side][2] <= 0 || bands[side][3] <= 0)
        {
            continue;
        }
        color = color_over(style->border_color[side], backdrop);
        if (kind == CSS_BORDER_STYLE_INSET || kind == CSS_BORDER_STYLE_GROOVE)
        {
            light = side == WEBENGINE_BOTTOM || side == WEBENGINE_RIGHT;
        }
        else if (kind == CSS_BORDER_STYLE_OUTSET || kind == CSS_BORDER_STYLE_RIDGE)
        {
            light = side == WEBENGINE_TOP || side == WEBENGINE_LEFT;
        }
        struct webview_paint_op op = base_op(WEBVIEW_OP_BORDER_BAND, fixed, clip);
        op.a = map_border_style(kind);
        op.b = (side == WEBENGINE_TOP || side == WEBENGINE_BOTTOM) ? 1 : 0;
        op.x = bands[side][0];
        op.y = bands[side][1];
        op.width = bands[side][2];
        op.height = bands[side][3];
        op.color = shade_color(color, light);
        push_op(b, &op);
    }
}

static void emit_image(struct display_builder *b, const struct webengine_box *box,
                       int x, int y, int width, int height, bool fixed, struct webengine_clip clip)
{
    int cx = x + box->border[WEBENGINE_LEFT] + box->padding[WEBENGINE_LEFT];
    int cy = y + box->border[WEBENGINE_TOP] + box->padding[WEBENGINE_TOP];
    int cw = width - box->border[WEBENGINE_LEFT] - box->padding[WEBENGINE_LEFT] -
             box->padding[WEBENGINE_RIGHT] - box->border[WEBENGINE_RIGHT];
    int ch = height - box->border[WEBENGINE_TOP] - box->padding[WEBENGINE_TOP] -
             box->padding[WEBENGINE_BOTTOM] - box->border[WEBENGINE_BOTTOM];

    if (cw <= 0 || ch <= 0 || box->image < 0 || (size_t)box->image >= b->tree->image_count)
    {
        return;
    }
    struct webview_paint_op op = base_op(WEBVIEW_OP_IMAGE, fixed, clip);
    op.x = cx;
    op.y = cy;
    op.width = cw;
    op.height = ch;
    op.aux = box->image;
    op.b = b->tree->images[box->image].state == WEBENGINE_IMAGE_FAILED ? 1 : 0;
    push_op(b, &op);
}

static uint8_t map_decor(uint8_t css_decor)
{
    uint8_t out = 0;

    if (css_decor & CSS_TEXT_DECORATION_UNDERLINE)
    {
        out |= WEBVIEW_DECOR_UNDERLINE;
    }
    if (css_decor & CSS_TEXT_DECORATION_OVERLINE)
    {
        out |= WEBVIEW_DECOR_OVERLINE;
    }
    if (css_decor & CSS_TEXT_DECORATION_LINE_THROUGH)
    {
        out |= WEBVIEW_DECOR_LINE_THROUGH;
    }
    return out;
}

static void emit_block(struct display_builder *b, const struct webengine_box *box,
                       bool fixed, struct webengine_clip clip)
{
    int y = box->y;
    int height = box->height;
    uint32_t backdrop;

    /* Link hit test on block images matches webview_hit_at regardless of visibility. */
    if (box->link >= 0 && box->image >= 0)
    {
        push_hit(b, box->x, box->y, box->width, box->height, (uint32_t)box->link, fixed, clip);
    }
    if (box->table_role == WEBENGINE_TABLE_ROW ||
        box->table_role == WEBENGINE_TABLE_ROW_GROUP ||
        box->table_role == WEBENGINE_TABLE_HEADER_GROUP ||
        box->table_role == WEBENGINE_TABLE_FOOTER_GROUP)
    {
        return;
    }
    if (box->table_role == WEBENGINE_TABLE_TABLE)
    {
        y = box->table_y;
        height = box->table_height;
    }
    if (!box_visible(box->style))
    {
        return;
    }
    if (box->table_role == WEBENGINE_TABLE_CELL &&
        box->style->empty_cells == CSS_EMPTY_CELLS_HIDE && cell_empty(box))
    {
        return;
    }
    backdrop = backdrop_color(b, box->parent);
    if (box->table_role == WEBENGINE_TABLE_CELL)
    {
        const struct webengine_box *row = box->parent;
        const struct webengine_box *group = row != NULL ? row->parent : NULL;
        const struct webengine_box *layers[2] = { group, row };

        for (int i = 0; i < 2; ++i)
        {
            const struct webengine_box *layer = layers[i];

            if (layer != NULL && layer->table_role != WEBENGINE_TABLE_TABLE &&
                box_visible(layer->style) && (layer->style->background >> 24) != 0)
            {
                emit_fill_rect(b, box->x, y, box->width, height,
                    color_over(layer->style->background, backdrop_color(b, layer->parent)),
                    fixed, clip);
            }
        }
    }
    if ((box->style->background >> 24) != 0 && box != b->tree->canvas_source)
    {
        emit_fill_rect(b, box->x, y, box->width, height,
            color_over(box->style->background, backdrop), fixed, clip);
    }
    emit_borders(b, box->style, box->x, y, box->width, height, 1, 1,
        backdrop_color(b, box), fixed, clip);
    if (box->image >= 0)
    {
        emit_image(b, box, box->x, y, box->width, height, fixed, clip);
    }
}

static void emit_fragment(struct display_builder *b, const struct webengine_fragment *fragment,
                          bool fixed, struct webengine_clip clip)
{
    const struct webengine_box *box = fragment->box;
    const struct webengine_box_style *style = box->style;
    const uint32_t backdrop = backdrop_color(b, box->parent);
    const uint32_t color = color_over(style->color, backdrop);

    if (fragment->type != WEBENGINE_FRAGMENT_MARKER && box->link >= 0)
    {
        push_hit(b, fragment->x, fragment->y, fragment->width, fragment->height,
                 (uint32_t)box->link, fixed, clip);
    }
    if (!box_visible(style))
    {
        return;
    }
    switch (fragment->type)
    {
    case WEBENGINE_FRAGMENT_INLINE:
        if ((style->background >> 24) != 0)
        {
            emit_fill_rect(b, fragment->x, fragment->y, fragment->width, fragment->height,
                color_over(style->background, backdrop), fixed, clip);
        }
        emit_borders(b, style, fragment->x, fragment->y, fragment->width, fragment->height,
            fragment->left_edge, fragment->right_edge, backdrop_color(b, box), fixed, clip);
        break;
    case WEBENGINE_FRAGMENT_IMAGE:
        if ((style->background >> 24) != 0)
        {
            emit_fill_rect(b, fragment->x, fragment->y, fragment->width, fragment->height,
                color_over(style->background, backdrop), fixed, clip);
        }
        emit_borders(b, style, fragment->x, fragment->y, fragment->width, fragment->height,
            1, 1, backdrop_color(b, box), fixed, clip);
        emit_image(b, box, fragment->x, fragment->y, fragment->width, fragment->height, fixed, clip);
        break;
    case WEBENGINE_FRAGMENT_TEXT:
    {
        struct webview_ipc_str s = add_string(b, box->text + fragment->start, fragment->length);
        struct webview_paint_op op = base_op(WEBVIEW_OP_TEXT, fixed, clip);

        op.a = b->map_face != NULL ? b->map_face(style->face) : WEBVIEW_FACE_UI;
        op.b = style->bold ? 1 : 0;
        op.c = map_decor(style->decoration);
        op.x = fragment->x;
        op.y = fragment->y;
        op.width = fragment->width;
        op.height = fragment->height;
        op.color = color;
        op.aux = fragment->baseline;
        op.str_offset = s.offset;
        op.str_length = s.length;
        push_op(b, &op);
        break;
    }
    case WEBENGINE_FRAGMENT_MARKER:
        if (box->text != NULL)
        {
            struct webview_ipc_str s = add_string(b, box->text, box->length);
            struct webview_paint_op op = base_op(WEBVIEW_OP_TEXT, fixed, clip);

            op.a = b->map_face != NULL ? b->map_face(style->face) : WEBVIEW_FACE_UI;
            op.b = style->bold ? 1 : 0;
            op.c = 0;
            op.x = fragment->x;
            op.y = fragment->y;
            op.width = fragment->width;
            op.height = fragment->height;
            op.color = color;
            op.aux = fragment->baseline;
            op.str_offset = s.offset;
            op.str_length = s.length;
            push_op(b, &op);
        }
        else
        {
            struct webview_paint_op op = base_op(WEBVIEW_OP_MARKER_SHAPE, fixed, clip);

            if (style->list_style_type == CSS_LIST_STYLE_TYPE_SQUARE)
            {
                op.a = WEBVIEW_MARKER_SQUARE;
            }
            else if (style->list_style_type == CSS_LIST_STYLE_TYPE_CIRCLE)
            {
                op.a = WEBVIEW_MARKER_CIRCLE;
            }
            else
            {
                op.a = WEBVIEW_MARKER_DISC;
            }
            op.x = fragment->x;
            op.y = fragment->y;
            op.width = fragment->width;
            op.height = fragment->height;
            op.color = color;
            push_op(b, &op);
        }
        break;
    default:
        break;
    }
}

uint8_t *webview_display_encode_frame(const struct webengine_tree *tree,
                                      const struct webview_display_params *params,
                                      size_t *out_size)
{
    struct display_builder b = {0};
    struct webview_frame_head head = {0};
    struct webview_ipc_str *images = NULL;
    struct webview_ipc_str *links = NULL;
    uint32_t image_count = 0;
    uint32_t link_count = 0;
    uint8_t *buf = NULL;
    size_t ops_bytes;
    size_t hits_bytes;
    size_t imgs_bytes;
    size_t links_bytes;
    size_t total;
    size_t pos;

    if (out_size == NULL || params == NULL)
    {
        return NULL;
    }
    *out_size = 0;
    b.tree = tree;
    b.field_color = params->field_color;
    b.map_face = params->map_face;

    /* Reserve string byte 0 as NUL so {0, 0} is always valid empty string. */
    b.strings = calloc(1, 1024u);
    if (b.strings == NULL)
    {
        return NULL;
    }
    b.str_cap = 1024u;
    b.str_len = 1u;

    if (params->title != NULL && params->title[0] != '\0')
    {
        head.title = add_string(&b, params->title, strlen(params->title));
    }
    if (params->script_error != NULL && params->script_error[0] != '\0')
    {
        head.script_error = add_string(&b, params->script_error, strlen(params->script_error));
    }

    if (tree != NULL)
    {
        if (tree->image_count > WEBVIEW_IPC_IMAGES_MAX)
        {
            b.failed = true;
        }
        else if (tree->image_count > 0)
        {
            image_count = (uint32_t)tree->image_count;
            images = calloc(image_count, sizeof(*images));
            if (images == NULL)
            {
                b.failed = true;
            }
            for (uint32_t i = 0; i < image_count && !b.failed; ++i)
            {
                const char *u = tree->images[i].url != NULL ? tree->images[i].url : "";
                images[i] = add_string(&b, u, strlen(u));
            }
        }
        if (!b.failed && tree->link_count > 0)
        {
            if (tree->link_count > UINT32_MAX)
            {
                b.failed = true;
            }
            else
            {
                link_count = (uint32_t)tree->link_count;
                links = calloc(link_count, sizeof(*links));
                if (links == NULL)
                {
                    b.failed = true;
                }
                for (uint32_t i = 0; i < link_count && !b.failed; ++i)
                {
                    const char *href = tree->links[i] != NULL ? tree->links[i] : "";
                    links[i] = add_string(&b, href, strlen(href));
                }
            }
        }
        for (size_t i = 0; i < tree->paint_count && !b.failed; ++i)
        {
            const struct webengine_paint *item = &tree->paint[i];
            const struct webengine_box *box = item->box;

            if (item->kind == WEBENGINE_PAINT_BLOCK)
            {
                emit_block(&b, box, item->fixed, item->clip);
            }
            else if (item->kind == WEBENGINE_PAINT_MARKER)
            {
                const struct webengine_fragment marker = {
                    .type = WEBENGINE_FRAGMENT_MARKER,
                    .box = box,
                    .x = box->x,
                    .y = box->y,
                    .width = box->width,
                    .height = box->height,
                    .baseline = box->y + box->height,
                    .length = box->length,
                };
                emit_fragment(&b, &marker, item->fixed, item->clip);
            }
            else
            {
                for (size_t l = box->first_line; l < box->first_line + box->line_count && !b.failed; ++l)
                {
                    const struct webengine_line *line = &tree->lines[l];

                    for (size_t f = line->first_fragment;
                         f < line->first_fragment + line->fragment_count && !b.failed; ++f)
                    {
                        emit_fragment(&b, &tree->fragments[f], item->fixed, item->clip);
                    }
                }
            }
        }
    }

    if (b.failed)
    {
        goto cleanup;
    }

    head.page_id = params->page_id;
    head.frame_seq = params->frame_seq;
    head.layout_width = params->layout_width;
    head.layout_height = params->layout_height;
    head.total_height = tree != NULL ? tree->height : 0;
    head.canvas_color = canvas_color(&b);
    head.viewport_hidden = (tree != NULL && tree->viewport_overflow == CSS_OVERFLOW_HIDDEN) ? 1 : 0;
    head.show_source = params->show_source ? 1 : 0;
    head.scripting_active = params->scripting_active ? 1 : 0;
    head.has_timers = params->has_timers ? 1 : 0;
    head.op_count = b.op_count;
    head.hit_count = b.hit_count;
    head.image_count = image_count;
    head.link_count = link_count;
    head.string_bytes = b.str_len;

    ops_bytes = (size_t)head.op_count * sizeof(struct webview_paint_op);
    hits_bytes = (size_t)head.hit_count * sizeof(struct webview_hit_rect);
    imgs_bytes = (size_t)head.image_count * sizeof(struct webview_ipc_str);
    links_bytes = (size_t)head.link_count * sizeof(struct webview_ipc_str);

    if (ops_bytes > WEBVIEW_IPC_PAYLOAD_MAX - sizeof(head) ||
        hits_bytes > WEBVIEW_IPC_PAYLOAD_MAX - sizeof(head) - ops_bytes ||
        imgs_bytes > WEBVIEW_IPC_PAYLOAD_MAX - sizeof(head) - ops_bytes - hits_bytes ||
        links_bytes > WEBVIEW_IPC_PAYLOAD_MAX - sizeof(head) - ops_bytes - hits_bytes - imgs_bytes ||
        head.string_bytes > WEBVIEW_IPC_PAYLOAD_MAX - sizeof(head) - ops_bytes - hits_bytes -
                                imgs_bytes - links_bytes)
    {
        goto cleanup;
    }
    total = sizeof(head) + ops_bytes + hits_bytes + imgs_bytes + links_bytes + head.string_bytes;
    buf = malloc(total);
    if (buf == NULL)
    {
        goto cleanup;
    }
    pos = 0;
    memcpy(buf + pos, &head, sizeof(head));
    pos += sizeof(head);
    if (ops_bytes > 0)
    {
        memcpy(buf + pos, b.ops, ops_bytes);
        pos += ops_bytes;
    }
    if (hits_bytes > 0)
    {
        memcpy(buf + pos, b.hits, hits_bytes);
        pos += hits_bytes;
    }
    if (imgs_bytes > 0)
    {
        memcpy(buf + pos, images, imgs_bytes);
        pos += imgs_bytes;
    }
    if (links_bytes > 0)
    {
        memcpy(buf + pos, links, links_bytes);
        pos += links_bytes;
    }
    if (head.string_bytes > 0)
    {
        memcpy(buf + pos, b.strings, head.string_bytes);
    }
    *out_size = total;

cleanup:
    free(images);
    free(links);
    free(b.ops);
    free(b.hits);
    free(b.strings);
    return buf;
}
