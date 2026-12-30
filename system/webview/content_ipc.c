#include "content_ipc.h"

#include <stdlib.h>
#include <string.h>

static bool webview_str_valid(const struct webview_ipc_str s, const char *pool, size_t pool_size)
{
    if (s.offset >= pool_size || s.length >= pool_size - s.offset)
    {
        return false;
    }
    return pool[s.offset + s.length] == '\0';
}

bool webview_ipc_header_valid(const struct webview_ipc_header *header)
{
    if (header == NULL || header->magic != WEBVIEW_IPC_MAGIC ||
        header->version != WEBVIEW_IPC_VERSION || header->payload_size > WEBVIEW_IPC_PAYLOAD_MAX)
    {
        return false;
    }
    switch (header->type)
    {
    case WEBVIEW_MSG_PARSE:
    case WEBVIEW_MSG_ABORT_LOAD:
    case WEBVIEW_MSG_COMMIT:
    case WEBVIEW_MSG_RESIZE:
    case WEBVIEW_MSG_SET_MODE:
    case WEBVIEW_MSG_IMAGE_UPDATE:
    case WEBVIEW_MSG_CLICK:
    case WEBVIEW_MSG_RELOAD_FONTS:
    case WEBVIEW_MSG_PING:
    case WEBVIEW_MSG_TEST_CRASH:
    case WEBVIEW_MSG_TEST_HANG:
    case WEBVIEW_MSG_SHEETS_NEEDED:
    case WEBVIEW_MSG_FRAME:
    case WEBVIEW_MSG_CLICK_RESULT:
    case WEBVIEW_MSG_PONG:
        return true;
    default:
        return false;
    }
}

uint8_t *webview_ipc_encode_parse(const char *url, const uint8_t *body, size_t body_length,
                                  size_t *out_size)
{
    size_t url_len = url != NULL ? strlen(url) : 0;
    size_t total;
    uint8_t *buf;
    uint32_t ulen;

    if (out_size == NULL)
    {
        return NULL;
    }
    *out_size = 0;
    if (url_len > WEBVIEW_IPC_PAYLOAD_MAX || body_length > WEBVIEW_IPC_PAYLOAD_MAX)
    {
        return NULL;
    }
    if (url_len + 1u + sizeof(uint32_t) > WEBVIEW_IPC_PAYLOAD_MAX - body_length)
    {
        return NULL;
    }
    total = sizeof(uint32_t) + url_len + 1u + body_length;
    buf = malloc(total);
    if (buf == NULL)
    {
        return NULL;
    }
    ulen = (uint32_t)url_len;
    memcpy(buf, &ulen, sizeof(ulen));
    if (url_len > 0)
    {
        memcpy(buf + sizeof(ulen), url, url_len);
    }
    buf[sizeof(ulen) + url_len] = '\0';
    if (body_length > 0 && body != NULL)
    {
        memcpy(buf + sizeof(ulen) + url_len + 1u, body, body_length);
    }
    *out_size = total;
    return buf;
}

int webview_ipc_decode_parse(const uint8_t *payload, size_t size, struct webview_parse_view *out)
{
    uint32_t url_len;

    if (payload == NULL || out == NULL || size < sizeof(uint32_t) + 1u)
    {
        return -1;
    }
    memcpy(&url_len, payload, sizeof(url_len));
    if (url_len >= size - sizeof(uint32_t))
    {
        return -1;
    }
    if (payload[sizeof(uint32_t) + url_len] != '\0')
    {
        return -1;
    }
    out->url = (const char *)(payload + sizeof(uint32_t));
    out->url_length = url_len;
    out->body = payload + sizeof(uint32_t) + url_len + 1u;
    out->body_length = size - sizeof(uint32_t) - url_len - 1u;
    return 0;
}

uint8_t *webview_ipc_encode_sheets_needed(const char *const *hrefs, uint32_t count, size_t *out_size)
{
    size_t table_bytes;
    size_t string_bytes = 0;
    size_t total;
    uint8_t *buf;
    struct webview_ipc_str *entries;
    char *pool;
    uint32_t offset = 0;

    if (out_size == NULL || count > WEBVIEW_IPC_SHEETS_MAX)
    {
        return NULL;
    }
    *out_size = 0;
    table_bytes = sizeof(uint32_t) + (size_t)count * sizeof(struct webview_ipc_str);
    for (uint32_t i = 0; i < count; ++i)
    {
        size_t len = (hrefs != NULL && hrefs[i] != NULL) ? strlen(hrefs[i]) : 0;

        if (len + 1u > WEBVIEW_IPC_PAYLOAD_MAX - table_bytes - string_bytes)
        {
            return NULL;
        }
        string_bytes += len + 1u;
    }
    total = table_bytes + string_bytes;
    buf = malloc(total);
    if (buf == NULL)
    {
        return NULL;
    }
    memcpy(buf, &count, sizeof(count));
    entries = (struct webview_ipc_str *)(buf + sizeof(uint32_t));
    pool = (char *)(buf + table_bytes);
    for (uint32_t i = 0; i < count; ++i)
    {
        const char *href = (hrefs != NULL && hrefs[i] != NULL) ? hrefs[i] : "";
        size_t len = strlen(href);

        entries[i].offset = offset;
        entries[i].length = (uint32_t)len;
        if (len > 0)
        {
            memcpy(pool + offset, href, len);
        }
        pool[offset + len] = '\0';
        offset += (uint32_t)(len + 1u);
    }
    *out_size = total;
    return buf;
}

int webview_ipc_decode_sheets_needed(const uint8_t *payload, size_t size,
                                     struct webview_sheets_needed_view *out)
{
    uint32_t count;
    size_t table_bytes;
    const struct webview_ipc_str *hrefs;
    const char *strings;
    size_t string_bytes;

    if (payload == NULL || out == NULL || size < sizeof(uint32_t))
    {
        return -1;
    }
    memcpy(&count, payload, sizeof(count));
    if (count > WEBVIEW_IPC_SHEETS_MAX ||
        count > (size - sizeof(uint32_t)) / sizeof(struct webview_ipc_str))
    {
        return -1;
    }
    table_bytes = sizeof(uint32_t) + (size_t)count * sizeof(struct webview_ipc_str);
    hrefs = (const struct webview_ipc_str *)(payload + sizeof(uint32_t));
    strings = (const char *)(payload + table_bytes);
    string_bytes = size - table_bytes;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!webview_str_valid(hrefs[i], strings, string_bytes))
        {
            return -1;
        }
    }
    out->count = count;
    out->hrefs = hrefs;
    out->strings = strings;
    out->string_bytes = string_bytes;
    return 0;
}

uint8_t *webview_ipc_encode_commit(uint32_t page_id, const struct webview_commit_sheet_in *sheets,
                                   uint32_t sheet_count, size_t *out_size)
{
    size_t head_bytes = sizeof(uint32_t) * 2u;
    size_t table_bytes;
    size_t pool_bytes = 0;
    size_t total;
    uint8_t *buf;
    struct webview_ipc_sheet_entry *entries;
    uint8_t *pool;
    uint32_t offset = 0;

    if (out_size == NULL || sheet_count > WEBVIEW_IPC_SHEETS_MAX)
    {
        return NULL;
    }
    *out_size = 0;
    table_bytes = head_bytes + (size_t)sheet_count * sizeof(struct webview_ipc_sheet_entry);
    for (uint32_t i = 0; i < sheet_count; ++i)
    {
        size_t ulen = (sheets != NULL && sheets[i].url != NULL) ? strlen(sheets[i].url) : 0;
        size_t dlen = sheets != NULL ? sheets[i].data_length : 0;

        if (ulen + 1u > WEBVIEW_IPC_PAYLOAD_MAX - table_bytes - pool_bytes)
        {
            return NULL;
        }
        pool_bytes += ulen + 1u;
        if (dlen > WEBVIEW_IPC_PAYLOAD_MAX - table_bytes - pool_bytes)
        {
            return NULL;
        }
        pool_bytes += dlen;
    }
    total = table_bytes + pool_bytes;
    buf = malloc(total);
    if (buf == NULL)
    {
        return NULL;
    }
    memcpy(buf, &page_id, sizeof(page_id));
    memcpy(buf + sizeof(uint32_t), &sheet_count, sizeof(sheet_count));
    entries = (struct webview_ipc_sheet_entry *)(buf + head_bytes);
    pool = buf + table_bytes;
    for (uint32_t i = 0; i < sheet_count; ++i)
    {
        const char *url = (sheets != NULL && sheets[i].url != NULL) ? sheets[i].url : "";
        size_t ulen = strlen(url);
        size_t dlen = sheets != NULL ? sheets[i].data_length : 0;

        entries[i].sheet_index = sheets[i].sheet_index;
        entries[i].url_offset = offset;
        entries[i].url_length = (uint32_t)ulen;
        if (ulen > 0)
        {
            memcpy(pool + offset, url, ulen);
        }
        pool[offset + ulen] = '\0';
        offset += (uint32_t)(ulen + 1u);

        entries[i].data_offset = offset;
        entries[i].data_length = (uint32_t)dlen;
        if (dlen > 0 && sheets[i].data != NULL)
        {
            memcpy(pool + offset, sheets[i].data, dlen);
        }
        offset += (uint32_t)dlen;
    }
    *out_size = total;
    return buf;
}

int webview_ipc_decode_commit(const uint8_t *payload, size_t size, struct webview_commit_view *out)
{
    uint32_t page_id;
    uint32_t sheet_count;
    size_t head_bytes = sizeof(uint32_t) * 2u;
    size_t table_bytes;
    const struct webview_ipc_sheet_entry *entries;
    const uint8_t *pool;
    size_t pool_bytes;

    if (payload == NULL || out == NULL || size < head_bytes)
    {
        return -1;
    }
    memcpy(&page_id, payload, sizeof(page_id));
    memcpy(&sheet_count, payload + sizeof(uint32_t), sizeof(sheet_count));
    if (sheet_count > WEBVIEW_IPC_SHEETS_MAX ||
        sheet_count > (size - head_bytes) / sizeof(struct webview_ipc_sheet_entry))
    {
        return -1;
    }
    table_bytes = head_bytes + (size_t)sheet_count * sizeof(struct webview_ipc_sheet_entry);
    entries = (const struct webview_ipc_sheet_entry *)(payload + head_bytes);
    pool = payload + table_bytes;
    pool_bytes = size - table_bytes;
    for (uint32_t i = 0; i < sheet_count; ++i)
    {
        struct webview_ipc_str u = { entries[i].url_offset, entries[i].url_length };

        if (!webview_str_valid(u, (const char *)pool, pool_bytes))
        {
            return -1;
        }
        if (entries[i].data_offset > pool_bytes ||
            entries[i].data_length > pool_bytes - entries[i].data_offset)
        {
            return -1;
        }
    }
    out->page_id = page_id;
    out->sheet_count = sheet_count;
    out->sheets = entries;
    out->pool = pool;
    out->pool_bytes = pool_bytes;
    return 0;
}

uint8_t *webview_ipc_encode_image_updates(const struct webview_ipc_image_update *updates,
                                          uint32_t count, size_t *out_size)
{
    size_t total;
    uint8_t *buf;

    if (out_size == NULL || count > WEBVIEW_IPC_IMAGES_MAX)
    {
        return NULL;
    }
    *out_size = 0;
    total = sizeof(uint32_t) + (size_t)count * sizeof(*updates);
    if (total > WEBVIEW_IPC_PAYLOAD_MAX)
    {
        return NULL;
    }
    buf = malloc(total);
    if (buf == NULL)
    {
        return NULL;
    }
    memcpy(buf, &count, sizeof(count));
    if (count > 0 && updates != NULL)
    {
        memcpy(buf + sizeof(uint32_t), updates, (size_t)count * sizeof(*updates));
    }
    *out_size = total;
    return buf;
}

int webview_ipc_decode_image_updates(const uint8_t *payload, size_t size,
                                     const struct webview_ipc_image_update **out_updates,
                                     uint32_t *out_count)
{
    uint32_t count;

    if (payload == NULL || out_updates == NULL || out_count == NULL || size < sizeof(uint32_t))
    {
        return -1;
    }
    memcpy(&count, payload, sizeof(count));
    if (count > WEBVIEW_IPC_IMAGES_MAX ||
        count > (size - sizeof(uint32_t)) / sizeof(struct webview_ipc_image_update) ||
        sizeof(uint32_t) + (size_t)count * sizeof(struct webview_ipc_image_update) != size)
    {
        return -1;
    }
    *out_count = count;
    *out_updates = (const struct webview_ipc_image_update *)(payload + sizeof(uint32_t));
    return 0;
}

uint8_t *webview_ipc_encode_click_result(bool cancelled, bool has_link, bool has_timers,
                                         const char *href, const char *script_error,
                                         size_t *out_size)
{
    size_t hlen = (has_link && href != NULL) ? strlen(href) : 0;
    size_t elen = script_error != NULL ? strlen(script_error) : 0;
    size_t hbytes = hlen > 0 ? hlen + 1u : 0;
    size_t ebytes = elen > 0 ? elen + 1u : 0;
    struct webview_ipc_click_reply head = {0};
    size_t total;
    uint8_t *buf;
    size_t pos = sizeof(head);

    if (out_size == NULL)
    {
        return NULL;
    }
    *out_size = 0;
    if (hbytes > WEBVIEW_IPC_PAYLOAD_MAX - sizeof(head) ||
        ebytes > WEBVIEW_IPC_PAYLOAD_MAX - sizeof(head) - hbytes)
    {
        return NULL;
    }
    total = sizeof(head) + hbytes + ebytes;
    buf = malloc(total);
    if (buf == NULL)
    {
        return NULL;
    }
    head.cancelled = cancelled ? 1 : 0;
    head.has_link = has_link ? 1 : 0;
    head.has_timers = has_timers ? 1 : 0;
    head.href_length = (uint32_t)hlen;
    head.error_length = (uint32_t)elen;
    memcpy(buf, &head, sizeof(head));
    if (hlen > 0)
    {
        memcpy(buf + pos, href, hlen);
        buf[pos + hlen] = '\0';
        pos += hbytes;
    }
    if (elen > 0)
    {
        memcpy(buf + pos, script_error, elen);
        buf[pos + elen] = '\0';
    }
    *out_size = total;
    return buf;
}

int webview_ipc_decode_click_result(const uint8_t *payload, size_t size,
                                    struct webview_click_result_view *out)
{
    struct webview_ipc_click_reply head;
    size_t pos = sizeof(head);
    const char *href = "";
    const char *error = NULL;

    if (payload == NULL || out == NULL || size < sizeof(head))
    {
        return -1;
    }
    memcpy(&head, payload, sizeof(head));
    if (head.href_length > 0)
    {
        if (head.href_length >= size - pos || payload[pos + head.href_length] != '\0')
        {
            return -1;
        }
        href = (const char *)(payload + pos);
        pos += (size_t)head.href_length + 1u;
    }
    if (head.error_length > 0)
    {
        if (head.error_length >= size - pos || payload[pos + head.error_length] != '\0')
        {
            return -1;
        }
        error = (const char *)(payload + pos);
        pos += (size_t)head.error_length + 1u;
    }
    if (pos != size)
    {
        return -1;
    }
    out->cancelled = head.cancelled != 0;
    out->has_link = head.has_link != 0;
    out->has_timers = head.has_timers != 0;
    out->href = href;
    out->script_error = error;
    return 0;
}

int webview_ipc_decode_frame(uint8_t *payload, size_t size, struct webview_frame *out)
{
    struct webview_frame_head head;
    size_t pos = sizeof(head);
    size_t ops_bytes;
    size_t hits_bytes;
    size_t imgs_bytes;
    size_t links_bytes;
    const struct webview_paint_op *ops;
    const struct webview_hit_rect *hits;
    const struct webview_ipc_str *images;
    const struct webview_ipc_str *links;
    const char *strings;

    if (out != NULL)
    {
        memset(out, 0, sizeof(*out));
    }
    if (payload == NULL || out == NULL || size < sizeof(head) || size > WEBVIEW_IPC_PAYLOAD_MAX)
    {
        return -1;
    }
    memcpy(&head, payload, sizeof(head));
    if (head.image_count > WEBVIEW_IPC_IMAGES_MAX)
    {
        return -1;
    }
    if (head.op_count > (size - pos) / sizeof(struct webview_paint_op))
    {
        return -1;
    }
    ops = (const struct webview_paint_op *)(payload + pos);
    ops_bytes = (size_t)head.op_count * sizeof(struct webview_paint_op);
    pos += ops_bytes;

    if (head.hit_count > (size - pos) / sizeof(struct webview_hit_rect))
    {
        return -1;
    }
    hits = (const struct webview_hit_rect *)(payload + pos);
    hits_bytes = (size_t)head.hit_count * sizeof(struct webview_hit_rect);
    pos += hits_bytes;

    if (head.image_count > (size - pos) / sizeof(struct webview_ipc_str))
    {
        return -1;
    }
    images = (const struct webview_ipc_str *)(payload + pos);
    imgs_bytes = (size_t)head.image_count * sizeof(struct webview_ipc_str);
    pos += imgs_bytes;

    if (head.link_count > (size - pos) / sizeof(struct webview_ipc_str))
    {
        return -1;
    }
    links = (const struct webview_ipc_str *)(payload + pos);
    links_bytes = (size_t)head.link_count * sizeof(struct webview_ipc_str);
    pos += links_bytes;

    if (head.string_bytes != size - pos)
    {
        return -1;
    }
    strings = (const char *)(payload + pos);

    if (!webview_str_valid(head.title, strings, head.string_bytes) ||
        !webview_str_valid(head.script_error, strings, head.string_bytes))
    {
        return -1;
    }
    for (uint32_t i = 0; i < head.image_count; ++i)
    {
        if (!webview_str_valid(images[i], strings, head.string_bytes))
        {
            return -1;
        }
    }
    for (uint32_t i = 0; i < head.link_count; ++i)
    {
        if (!webview_str_valid(links[i], strings, head.string_bytes))
        {
            return -1;
        }
    }
    for (uint32_t i = 0; i < head.op_count; ++i)
    {
        const struct webview_paint_op *op = &ops[i];

        switch (op->kind)
        {
        case WEBVIEW_OP_FILL_RECT:
        case WEBVIEW_OP_BORDER_BAND:
        case WEBVIEW_OP_MARKER_SHAPE:
            break;
        case WEBVIEW_OP_TEXT:
        {
            struct webview_ipc_str s = { op->str_offset, op->str_length };

            if (op->a > WEBVIEW_FACE_MONO || !webview_str_valid(s, strings, head.string_bytes))
            {
                return -1;
            }
            break;
        }
        case WEBVIEW_OP_IMAGE:
            if (op->aux < 0 || (uint32_t)op->aux >= head.image_count)
            {
                return -1;
            }
            break;
        default:
            return -1;
        }
    }
    for (uint32_t i = 0; i < head.hit_count; ++i)
    {
        if (hits[i].link_index >= head.link_count)
        {
            return -1;
        }
    }

    out->raw = payload;
    out->raw_size = size;
    out->head = head;
    out->ops = ops;
    out->hits = hits;
    out->images = images;
    out->links = links;
    out->strings = strings;
    out->title = head.title.length > 0 ? strings + head.title.offset : "";
    out->script_error = head.script_error.length > 0 ? strings + head.script_error.offset : NULL;
    return 0;
}

void webview_frame_free(struct webview_frame *frame)
{
    if (frame == NULL)
    {
        return;
    }
    free(frame->raw);
    memset(frame, 0, sizeof(*frame));
}

const char *webview_frame_hit_link(const struct webview_frame *frame, int local_x, int local_y,
                                   int scroll_y)
{
    if (frame == NULL || frame->raw == NULL)
    {
        return NULL;
    }
    for (uint32_t i = frame->head.hit_count; i > 0; --i)
    {
        const struct webview_hit_rect *hit = &frame->hits[i - 1u];
        int px = local_x;
        int py = (hit->flags & WEBVIEW_OP_FIXED) != 0 ? local_y : local_y + scroll_y;

        if ((hit->flags & WEBVIEW_OP_CLIPPED) != 0 &&
            (px < hit->clip_x || px >= hit->clip_x + hit->clip_w ||
             py < hit->clip_y || py >= hit->clip_y + hit->clip_h))
        {
            continue;
        }
        if (px >= hit->x && px < hit->x + hit->width &&
            py >= hit->y && py < hit->y + hit->height)
        {
            return frame->strings + frame->links[hit->link_index].offset;
        }
    }
    return NULL;
}
