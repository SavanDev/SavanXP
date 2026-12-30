#define _POSIX_C_SOURCE 200809L

#include "content_display.h"
#include "content_ipc.h"
#include "engine/webengine.h"
#include "engine/webengine_box.h"
#include "engine/webengine_html.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_face(void *user, int size, bool bold, bool monospace)
{
    (void)user;
    (void)bold;
    return monospace ? 2 : size >= 18 ? 1 : 0;
}

static uint8_t map_face(int engine_face)
{
    if (engine_face == 2)
    {
        return WEBVIEW_FACE_MONO;
    }
    if (engine_face == 1)
    {
        return WEBVIEW_FACE_TITLE;
    }
    return WEBVIEW_FACE_UI;
}

static int test_width(void *user, int face, bool bold, const char *text, size_t length)
{
    int chars = 0;

    (void)user;
    for (size_t i = 0; i < length; ++i)
    {
        chars += ((unsigned char)text[i] & 0xc0u) != 0x80u;
    }
    return chars * (face == 1 ? 10 : 8) + (bold ? chars : 0);
}

static void test_metrics(void *user, int face, int *ascent, int *descent)
{
    (void)user;
    *ascent = face == 1 ? 16 : 12;
    *descent = 4;
}

static const struct webengine_fonts k_fonts = {
    NULL, test_face, test_width, test_metrics,
};

static uint8_t *read_corpus(const char *dir, const char *name, size_t *out_len)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    assert(n > 0 && (size_t)n < sizeof(path));
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz >= 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    uint8_t *buf = malloc((size_t)sz + 1u);
    assert(buf != NULL);
    if (sz > 0)
    {
        assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    }
    buf[sz] = '\0';
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static void test_headers(void)
{
    struct webview_ipc_header h = {
        .magic = WEBVIEW_IPC_MAGIC,
        .version = WEBVIEW_IPC_VERSION,
        .type = WEBVIEW_MSG_FRAME,
        .payload_size = 1024u,
    };
    assert(webview_ipc_header_valid(&h));

    h.magic = 0;
    assert(!webview_ipc_header_valid(&h));
    h.magic = WEBVIEW_IPC_MAGIC;

    h.version = 99;
    assert(!webview_ipc_header_valid(&h));
    h.version = WEBVIEW_IPC_VERSION;

    h.type = 999;
    assert(!webview_ipc_header_valid(&h));
    h.type = WEBVIEW_MSG_FRAME;

    h.payload_size = WEBVIEW_IPC_PAYLOAD_MAX + 1u;
    assert(!webview_ipc_header_valid(&h));
}

static void test_parse_codec(void)
{
    const char *url = "http://10.0.2.2:8080/index.html";
    const char *html = "<h1>Hello</h1>";
    size_t sz = 0;
    uint8_t *buf = webview_ipc_encode_parse(url, (const uint8_t *)html, strlen(html), &sz);
    assert(buf != NULL);

    struct webview_parse_view v;
    assert(webview_ipc_decode_parse(buf, sz, &v) == 0);
    assert(strcmp(v.url, url) == 0);
    assert(v.body_length == strlen(html));
    assert(memcmp(v.body, html, v.body_length) == 0);

    /* Corrupt NUL terminator and verify rejection. */
    buf[sizeof(uint32_t) + strlen(url)] = 'X';
    assert(webview_ipc_decode_parse(buf, sz, &v) != 0);
    /* Truncated buffer. */
    assert(webview_ipc_decode_parse(buf, 3, &v) != 0);
    free(buf);
}

static void test_sheets_and_commit_codec(void)
{
    const char *hrefs[] = { "a.css", "", "http://example.com/b.css" };
    size_t sz = 0;
    uint8_t *buf = webview_ipc_encode_sheets_needed(hrefs, 3, &sz);
    assert(buf != NULL);

    struct webview_sheets_needed_view sv;
    assert(webview_ipc_decode_sheets_needed(buf, sz, &sv) == 0);
    assert(sv.count == 3);
    assert(strcmp(sv.strings + sv.hrefs[0].offset, "a.css") == 0);
    assert(strcmp(sv.strings + sv.hrefs[1].offset, "") == 0);
    assert(strcmp(sv.strings + sv.hrefs[2].offset, "http://example.com/b.css") == 0);

    /* Huge count must fail without overflow. */
    uint32_t huge = 0x40000000u;
    memcpy(buf, &huge, sizeof(huge));
    assert(webview_ipc_decode_sheets_needed(buf, sz, &sv) != 0);
    free(buf);

    /* Zero sheets. */
    buf = webview_ipc_encode_sheets_needed(NULL, 0, &sz);
    assert(buf != NULL);
    assert(webview_ipc_decode_sheets_needed(buf, sz, &sv) == 0);
    assert(sv.count == 0);
    free(buf);

    /* Commit codec. */
    const uint8_t css0[] = "body { color: red; }";
    struct webview_commit_sheet_in sheets[2] = {
        { .sheet_index = 0, .url = "http://x/a.css", .data = css0, .data_length = sizeof(css0) - 1u },
        { .sheet_index = 2, .url = "http://x/b.css", .data = NULL, .data_length = 0 },
    };
    buf = webview_ipc_encode_commit(42u, sheets, 2u, &sz);
    assert(buf != NULL);
    struct webview_commit_view cv;
    assert(webview_ipc_decode_commit(buf, sz, &cv) == 0);
    assert(cv.page_id == 42u);
    assert(cv.sheet_count == 2u);
    assert(cv.sheets[0].sheet_index == 0u);
    assert(strcmp((const char *)(cv.pool + cv.sheets[0].url_offset), "http://x/a.css") == 0);
    assert(cv.sheets[0].data_length == sizeof(css0) - 1u);
    assert(memcmp(cv.pool + cv.sheets[0].data_offset, css0, cv.sheets[0].data_length) == 0);
    assert(cv.sheets[1].sheet_index == 2u);
    assert(cv.sheets[1].data_length == 0u);

    /* Truncate commit payload. */
    assert(webview_ipc_decode_commit(buf, sz - 1u, &cv) != 0);
    free(buf);
}

static void test_image_and_click_codec(void)
{
    struct webview_ipc_image_update ups[2] = {
        { .index = 0, .state = WEBVIEW_IMG_READY, .width = 64, .height = 48 },
        { .index = 3, .state = WEBVIEW_IMG_FAILED, .width = 0, .height = 0 },
    };
    size_t sz = 0;
    uint8_t *buf = webview_ipc_encode_image_updates(ups, 2u, &sz);
    assert(buf != NULL);
    const struct webview_ipc_image_update *out = NULL;
    uint32_t count = 0;
    assert(webview_ipc_decode_image_updates(buf, sz, &out, &count) == 0);
    assert(count == 2u);
    assert(out[0].width == 64 && out[1].state == WEBVIEW_IMG_FAILED);
    assert(webview_ipc_decode_image_updates(buf, sz - 1u, &out, &count) != 0);
    free(buf);

    buf = webview_ipc_encode_click_result(true, true, true, "second.html", "Script error", &sz);
    assert(buf != NULL);
    struct webview_click_result_view cr;
    assert(webview_ipc_decode_click_result(buf, sz, &cr) == 0);
    assert(cr.cancelled && cr.has_link && cr.has_timers);
    assert(strcmp(cr.href, "second.html") == 0);
    assert(strcmp(cr.script_error, "Script error") == 0);
    assert(webview_ipc_decode_click_result(buf, sz - 1u, &cr) != 0);
    free(buf);

    buf = webview_ipc_encode_click_result(false, false, false, NULL, NULL, &sz);
    assert(buf != NULL);
    assert(webview_ipc_decode_click_result(buf, sz, &cr) == 0);
    assert(!cr.cancelled && !cr.has_link && !cr.has_timers);
    assert(cr.href[0] == '\0' && cr.script_error == NULL);
    free(buf);
}

static void test_corpus_display_list(const char *corpus_dir)
{
    static const char *const k_pages[] = {
        "e4-blocks.html", "e4-inline.html", "e5-floats.html", "e5-positioned.html",
        "e5-overflow.html", "e6-tables.html", "e6-images.html", "e7-script.html",
    };

    assert(webengine_init() == 0);
    css_stylesheet *ua = webengine_stylesheet("", (const uint8_t *)webengine_ua_css,
                                              webengine_ua_css_length, false);
    assert(ua != NULL);

    for (size_t i = 0; i < sizeof(k_pages) / sizeof(k_pages[0]); ++i)
    {
        size_t len = 0;
        uint8_t *html = read_corpus(corpus_dir, k_pages[i], &len);
        dom_document *doc = webengine_parse_html_mode(html, len, NULL, NULL, 0, true);
        assert(doc != NULL);
        struct webengine_styles styles;
        assert(webengine_styles_open(&styles, doc, "http://test/", ua, NULL, NULL) == 0);
        styles.scripting = true;
        struct webengine_tree *tree = webengine_tree_build(doc, &styles, &k_fonts);
        webengine_styles_close(&styles);
        assert(tree != NULL);
        assert(webengine_layout(tree, &k_fonts, 800, 600) == 0);

        struct webview_display_params params = {
            .page_id = (uint32_t)(i + 1u),
            .frame_seq = 1u,
            .layout_width = 800,
            .layout_height = 600,
            .field_color = 0xffffffu,
            .show_source = false,
            .scripting_active = true,
            .has_timers = false,
            .title = k_pages[i],
            .script_error = i == 0 ? "test error" : NULL,
            .map_face = map_face,
        };
        size_t fsize = 0;
        uint8_t *fbuf = webview_display_encode_frame(tree, &params, &fsize);
        assert(fbuf != NULL);

        struct webview_frame frame;
        assert(webview_ipc_decode_frame(fbuf, fsize, &frame) == 0);
        assert(frame.head.page_id == params.page_id);
        assert(frame.head.total_height == tree->height);
        assert(frame.head.op_count > 0);
        assert(strcmp(frame.title, k_pages[i]) == 0);
        if (i == 0)
        {
            assert(frame.script_error != NULL && strcmp(frame.script_error, "test error") == 0);
        }
        else
        {
            assert(frame.script_error == NULL);
        }
        if (strcmp(k_pages[i], "e6-images.html") == 0)
        {
            assert(frame.head.image_count == tree->image_count && frame.head.image_count > 0);
        }
        if (strcmp(k_pages[i], "e7-script.html") == 0)
        {
            assert(frame.head.hit_count > 0);
            const struct webview_hit_rect *h = &frame.hits[0];
            const char *href = webview_frame_hit_link(&frame, h->x + 1, h->y + 1, 0);
            assert(href != NULL && strcmp(href, "second.html") == 0);
        }

        /* Mutated untrusted copies must be rejected cleanly without crashes. */
        {
            uint8_t *bad = malloc(fsize);
            struct webview_frame dummy;
            assert(bad != NULL);

            /* 1. Truncated payload. */
            memcpy(bad, frame.raw, fsize);
            assert(webview_ipc_decode_frame(bad, fsize - 1u, &dummy) != 0);

            /* 2. Overflowing op_count. */
            memcpy(bad, frame.raw, fsize);
            struct webview_frame_head hd;
            memcpy(&hd, bad, sizeof(hd));
            hd.op_count = 0x40000000u;
            memcpy(bad, &hd, sizeof(hd));
            assert(webview_ipc_decode_frame(bad, fsize, &dummy) != 0);

            /* 3. Invalid op kind. */
            memcpy(bad, frame.raw, fsize);
            struct webview_paint_op *ops = (struct webview_paint_op *)(bad + sizeof(hd));
            ops[0].kind = 250;
            assert(webview_ipc_decode_frame(bad, fsize, &dummy) != 0);

            /* 4. Out-of-bounds image index in WEBVIEW_OP_IMAGE. */
            memcpy(bad, frame.raw, fsize);
            ops[0].kind = WEBVIEW_OP_IMAGE;
            ops[0].aux = (int32_t)frame.head.image_count + 5;
            assert(webview_ipc_decode_frame(bad, fsize, &dummy) != 0);

            /* 5. Invalid hit link_index. */
            if (frame.head.hit_count > 0)
            {
                memcpy(bad, frame.raw, fsize);
                struct webview_hit_rect *hits = (struct webview_hit_rect *)(bad + sizeof(hd) +
                    (size_t)frame.head.op_count * sizeof(struct webview_paint_op));
                hits[0].link_index = frame.head.link_count + 1u;
                assert(webview_ipc_decode_frame(bad, fsize, &dummy) != 0);
            }

            /* 6. Zero-byte string pool rejected even when title is {0,0}. */
            struct webview_frame_head empty_head = {0};
            uint8_t small[sizeof(empty_head)];
            memcpy(small, &empty_head, sizeof(empty_head));
            assert(webview_ipc_decode_frame(small, sizeof(small), &dummy) != 0);

            free(bad);
        }

        webview_frame_free(&frame);
        webengine_tree_free(tree);
        dom_node_unref(doc);
        free(html);
    }

    css_stylesheet_destroy(ua);
    webengine_fini();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test_headers();
    test_parse_codec();
    test_sheets_and_commit_codec();
    test_image_and_click_codec();
    test_corpus_display_list(argv[1]);
    puts("WEBVIEW CONTENT IPC PASS");
    return 0;
}
