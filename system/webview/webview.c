/*
 * Web Viewer: the native browser (docs/desktop/WEBVIEWER.md), for local
 * files, http:// and validated https://, by name or address.
 *
 * Pages load on a network worker of the window's; HTML parsing, CSS styles,
 * layout and scripting run in a separate content process
 * (/system/webview_content.sxe, E8), and this UI process keeps the chrome,
 * paints the display list received over IPC, fetches/decodes images on
 * picture threads and saves downloads via download.c.
 */

#include "sxgfx/gfx2d.h"
#include "sxgfx/sxgui.h"
#include "sxn/sxn.h"
#include "sxn/sxndns.h"
#include "sxn/sxnhttp.h"
#include "sxn/sxngui.h"
#include "sxn/sxnprofile.h"
#include "content_ipc.h"
#include "content_pipe.h"
#include "download.h"
#include "favorites.h"
#include "picture_gif.h"
#include "savanxp/img.h"
#include "webview.sunres.h"
#include "icons.inc"
#include "../gfx/toolbar_glyphs/icons.inc"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shared/version.h"

#define WEBVIEW_PATH_CAPACITY SXNHTTP_URL_CAP
#define WEBVIEW_TITLE_CAPACITY 128
#define WEBVIEW_STATUS_CAPACITY 192
#define WEBVIEW_LINE_BUFFER 512

#define WEBVIEW_MENU_OPEN 1
#define WEBVIEW_MENU_RELOAD 2
#define WEBVIEW_MENU_HOME 33
#define WEBVIEW_MENU_EXIT 3
#define WEBVIEW_MENU_TOP 10
#define WEBVIEW_MENU_BOTTOM 11
#define WEBVIEW_MENU_SOURCE 12
#define WEBVIEW_MENU_SCRIPT_ALLOW 13
#define WEBVIEW_MENU_SCRIPT_REVOKE 14
#define WEBVIEW_MENU_ABOUT 20
#define WEBVIEW_MENU_BACK 30
#define WEBVIEW_MENU_FORWARD 31
#define WEBVIEW_MENU_STOP 32
#define WEBVIEW_MENU_FAVORITE_ADD 40
#define WEBVIEW_MENU_FAVORITE_REMOVE 41
/* The favorites themselves, one id each from here. */
#define WEBVIEW_MENU_FAVORITE_FIRST 100

#define WEBVIEW_CONTENT_WIDTH 600
#define WEBVIEW_CONTENT_HEIGHT 470

/* Tab order: address first, like a browser. The viewport itself is not a
 * widget, so arrows scroll it whenever the focus is not in the address field
 * (see on_key). */
#define WEBVIEW_ADDR_INDEX 0
#define WEBVIEW_ADDR (&g_widgets[0])
#define WEBVIEW_GO (&g_widgets[1])
#define WEBVIEW_BACK (&g_widgets[2])
#define WEBVIEW_FWD (&g_widgets[3])
#define WEBVIEW_SCROLL (&g_widgets[4])
#define WEBVIEW_STATUS (&g_widgets[5])
#define WEBVIEW_STOP (&g_widgets[6])
#define WEBVIEW_REFRESH (&g_widgets[7])
#define WEBVIEW_HOME (&g_widgets[8])
#define WEBVIEW_OPEN (&g_widgets[9])
#define WEBVIEW_SOURCE (&g_widgets[10])
#define WEBVIEW_SEP_NAV (&g_widgets[11])
#define WEBVIEW_SEP_PAGE (&g_widgets[12])
#define WEBVIEW_RULE_MENU (&g_widgets[13])
#define WEBVIEW_RULE_TOOLBAR (&g_widgets[14])
#define WEBVIEW_ADDR_LABEL (&g_widgets[15])
#define WEBVIEW_PROGRESS (&g_widgets[16])
/* The status bar's security pane: the lock of a page that came over
 * validated HTTPS, drawn by on_paint. */
#define WEBVIEW_ZONE (&g_widgets[17])
#define WEBVIEW_WIDGET_COUNT 18

/* The toolbar, left to right, as Internet Explorer 5 laid it out: history,
 * then the page, then the document. Its glyphs are the shared Back and
 * Forward and Web Viewer's own (system/webview/gen_icons.py). */
#define WEBVIEW_TOOLBAR_BUTTONS 7
#define WEBVIEW_GO_WIDTH 64
#define WEBVIEW_RULE_HEIGHT 4
#define WEBVIEW_SEPARATOR_WIDTH 8
#define WEBVIEW_PROGRESS_WIDTH 120
#define WEBVIEW_ZONE_WIDTH 24
#define WEBVIEW_LOCK_SIZE 16
/* Home, the toolbar button and Go > Home Page. */
#define WEBVIEW_HOME_PAGE "file:///system/samples/welcome.html"

#define WEBVIEW_HISTORY_MAX 32

#define WEBVIEW_OPEN_WIDTH 340
#define WEBVIEW_OPEN_HEIGHT 112
#define WEBVIEW_ABOUT_WIDTH 330
#define WEBVIEW_ABOUT_HEIGHT 150

#define WEBVIEW_DLG_MARGIN SXGUI_DIALOG_MARGIN
#define WEBVIEW_DLG_ROW (18 + 4)
#define WEBVIEW_DLG_BUTTON_ROW(height) ((height) - WEBVIEW_DLG_MARGIN - SXGUI_BUTTON_HEIGHT)
#define WEBVIEW_DLG_RIGHT(width, index) \
    ((width) - WEBVIEW_DLG_MARGIN - ((index) + 1) * SXGUI_BUTTON_WIDTH - (index) * SXGUI_GAP)
#define WEBVIEW_DLG_CENTRED(width, count, index) \
    (((width) - (count) * SXGUI_BUTTON_WIDTH - ((count) - 1) * SXGUI_GAP) / 2 + \
     (index) * (SXGUI_BUTTON_WIDTH + SXGUI_GAP))

static struct sxngui_app g_app;
static struct sxgui_widget g_widgets[WEBVIEW_WIDGET_COUNT];

struct webview_bytes {
    char *data;
    size_t length;
    size_t capacity;
};

/* A linked stylesheet fetched by the network worker, identified by its DOM
 * index from WEBVIEW_MSG_SHEETS_NEEDED. */
struct webview_sheet {
    uint32_t sheet_index;
    char url[WEBVIEW_PATH_CAPACITY];
    struct webview_bytes body;
    struct webview_sheet *next;
};

/* ---- images (E6) -------------------------------------------------------------
 *
 * The page's pictures, by resolved URL: what each <img> of the tree shows
 * (docs/desktop/WEBVIEWER.md#images). The engine has each image's state and
 * natural size; the pixels are here. They belong to the page on screen and
 * go with it; a tree built again for the same page (View Source and back)
 * finds them here instead of loading them again.
 */

#define WEBVIEW_IMAGE_SIDE 2048u
#define WEBVIEW_IMAGE_PIXELS (2048u * 2048u)
/* Decoded pixels a page may hold, and bytes one image may take to arrive. */
#define WEBVIEW_IMAGE_BUDGET ((size_t)64 * 1024 * 1024)
#define WEBVIEW_IMAGE_FILE_MAX ((size_t)8 * 1024 * 1024)

struct webview_picture
{
    char url[SXNHTTP_URL_CAP];
    uint8_t state;
    /* Asked of the worker, waiting. */
    int requested;
    /* Last page and state reported to the content process (prevents update loops). */
    uint32_t sent_page_id;
    uint8_t sent_state;
    struct sx_bitmap bitmap;
    /* Its natural size, which a big JPEG's bitmap may be smaller than. */
    int width;
    int height;
    struct webview_picture *next;
};

/* The decoded picture: pixels `width` by `height`, malloc'd, for a natural
 * size `natural_width` by `natural_height`. */
struct webview_decoded
{
    uint32_t *pixels;
    int width;
    int height;
    int natural_width;
    int natural_height;
    int alpha;
};

/* A remote picture for the worker to fetch and decode: the worker fills
 * the result fields and hands the job back. */
struct webview_image_job
{
    uint32_t page;
    struct sxn_ipv4_endpoint dns;
    char url[SXNHTTP_URL_CAP];
    int ok;
    struct webview_decoded decoded;
    struct webview_image_job *next;
};

static struct webview_picture *g_pictures;
static size_t g_picture_bytes;
/* What each image of g_frame shows: g_frame.images[i] is g_frame_pictures[i],
 * NULL when it has none. */
static struct webview_picture **g_frame_pictures;
static uint32_t g_frame_picture_count;
/* Changes with every page committed, so late pictures of the last page are
 * dropped. */
static uint32_t g_page_id = 1;
static uint32_t g_page_id_counter = 1;

static void webview_free_jobs(struct webview_image_job *jobs)
{
    while (jobs != NULL)
    {
        struct webview_image_job *next = jobs->next;

        free(jobs->decoded.pixels);
        free(jobs);
        jobs = next;
    }
}

static void webview_free_pictures(void)
{
    while (g_pictures != NULL)
    {
        struct webview_picture *next = g_pictures->next;

        sx_bitmap_destroy(&g_pictures->bitmap);
        free(g_pictures);
        g_pictures = next;
    }
    g_picture_bytes = 0;
}

/* Decodes a picture to 0xAARRGGBB, transparency kept: GIF's first frame
 * through libnsgif (picture_gif.h), PNG and BMP with their alpha and JPEG
 * opaque and reduced when it is big through libsximg
 * (docs/media/IMAGE_FORMATS.md). 0, or -1 when the format is not one of
 * those, the picture is too big or it does not decode. No system calls: the
 * worker runs it too. */
static int webview_decode_image(const unsigned char *data, size_t size, struct webview_decoded *decoded)
{
    uint32_t **pixels = &decoded->pixels;
    int *alpha = &decoded->alpha;
    uint32_t natural_w = 0;
    uint32_t natural_h = 0;
    uint32_t format = sx_image_format(data, size);
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t *out;

    *pixels = NULL;
    *alpha = 0;
    if (webview_gif_is(data, size))
    {
        int gif_width = 0;
        int gif_height = 0;

        /* GIF through libnsgif: the first frame, its transparency kept. */
        if (webview_gif_decode(data, size, WEBVIEW_IMAGE_SIDE, &out, &gif_width, &gif_height) != 0)
        {
            return -1;
        }
        w = natural_w = (uint32_t)gif_width;
        h = natural_h = (uint32_t)gif_height;
        *alpha = 1;
    }
    else if (format == SX_IMAGE_FORMAT_PNG)
    {
        struct sx_png_image image = {0};

        if (sx_png_info(data, size, &w, &h) != 0 || w > WEBVIEW_IMAGE_SIDE || h > WEBVIEW_IMAGE_SIDE ||
            (uint64_t)w * h > WEBVIEW_IMAGE_PIXELS || sx_png_decode_argb(data, size, &image) != 0)
        {
            return -1;
        }
        out = malloc((size_t)image.width * image.height * sizeof(*out));
        if (out == NULL)
        {
            sx_png_free(&image);
            return -1;
        }
        memcpy(out, image.pixels, (size_t)image.width * image.height * sizeof(*out));
        w = image.width;
        h = image.height;
        sx_png_free(&image);
        *alpha = 1;
        natural_w = w;
        natural_h = h;
    }
    else if (format == SX_IMAGE_FORMAT_BMP)
    {
        if (sx_bmp_info(data, size, &w, &h) != 0 || w > WEBVIEW_IMAGE_SIDE || h > WEBVIEW_IMAGE_SIDE ||
            (uint64_t)w * h > WEBVIEW_IMAGE_PIXELS)
        {
            return -1;
        }
        out = malloc((size_t)w * h * sizeof(*out));
        if (out == NULL || sx_bmp_decode_argb_into(data, size, out, (size_t)w * h) != 0)
        {
            free(out);
            return -1;
        }
        *alpha = 1;
        natural_w = w;
        natural_h = h;
    }
    else if (format == SX_IMAGE_FORMAT_JPEG)
    {
        /* A big photograph is reduced while it decodes. */
        struct sx_image_options options = { WEBVIEW_IMAGE_SIDE, WEBVIEW_IMAGE_SIDE, WEBVIEW_IMAGE_PIXELS, 0 };
        struct sx_image_metadata meta;

        if (sx_image_info(data, size, &options, &meta) != SX_IMAGE_OK)
        {
            return -1;
        }
        w = meta.width;
        h = meta.height;
        out = malloc((size_t)w * h * sizeof(*out));
        if (out == NULL || sx_image_decode_into(data, size, &options, out, (size_t)w * h, NULL) != SX_IMAGE_OK)
        {
            free(out);
            return -1;
        }
        /* A reduced photograph keeps its own size for the page. */
        natural_w = meta.source_width;
        natural_h = meta.source_height;
        for (size_t i = 0; i < (size_t)w * h; ++i)
        {
            out[i] |= 0xff000000u;
        }
    }
    else
    {
        return -1;
    }
    if (w == 0 || h == 0)
    {
        free(out);
        return -1;
    }
    *pixels = out;
    decoded->width = (int)w;
    decoded->height = (int)h;
    decoded->natural_width = (int)natural_w;
    decoded->natural_height = (int)natural_h;
    return 0;
}

/* Gives `picture` the decoded pixels (taking them) and the page's budget a
 * share of them; failed when the budget is spent. */
static void webview_picture_take(struct webview_picture *picture, const struct webview_decoded *decoded)
{
    uint32_t *pixels = decoded->pixels;
    int width = decoded->width;
    int height = decoded->height;
    int alpha = decoded->alpha;
    size_t bytes = (size_t)width * (size_t)height * sizeof(uint32_t);

    if (pixels == NULL || g_picture_bytes + bytes > WEBVIEW_IMAGE_BUDGET)
    {
        free(pixels);
        picture->state = WEBVIEW_IMG_FAILED;
        return;
    }
    g_picture_bytes += bytes;
    memset(&picture->bitmap, 0, sizeof(picture->bitmap));
    picture->bitmap.pixels = pixels;
    picture->bitmap.info.width = (uint32_t)width;
    picture->bitmap.info.height = (uint32_t)height;
    picture->bitmap.info.pitch = (uint32_t)width * sizeof(uint32_t);
    picture->bitmap.info.bpp = 32;
    picture->bitmap.info.buffer_size = (uint32_t)bytes;
    picture->bitmap.format = alpha ? SX_PIXEL_FORMAT_BGRA8888 : SX_PIXEL_FORMAT_BGRX8888;
    picture->bitmap.owns_pixels = 1;
    picture->width = decoded->natural_width;
    picture->height = decoded->natural_height;
    picture->state = WEBVIEW_IMG_READY;
}

/* Scripts run in the isolated content process on every page by default (E8).
 * This per-window list records origins whose scripts the user turned off. */
static char g_script_error[WEBVIEW_STATUS_CAPACITY];
#define WEBVIEW_SCRIPT_ORIGINS 16
#define WEBVIEW_ORIGIN_CAP (SXNHTTP_HOST_CAP + 16)
static char g_blocked_script_origins[WEBVIEW_SCRIPT_ORIGINS][WEBVIEW_ORIGIN_CAP];
static size_t g_blocked_script_origin_count;

static bool webview_origin(const char *location, char origin[WEBVIEW_ORIGIN_CAP])
{
    struct sxnhttp_url url;

    if (sxnhttp_parse_url(location, &url) != 0)
    {
        return false;
    }
    snprintf(origin, WEBVIEW_ORIGIN_CAP, "%s://%s:%u", url.https ? "https" : "http", url.host, (unsigned)url.port);
    return true;
}

static size_t webview_script_origin_index(const char *origin)
{
    size_t i;

    for (i = 0; i < g_blocked_script_origin_count; ++i)
    {
        if (strcmp(origin, g_blocked_script_origins[i]) == 0)
        {
            break;
        }
    }
    return i;
}

static bool webview_script_allowed(const char *location)
{
    char origin[WEBVIEW_ORIGIN_CAP];

    if (location == NULL || location[0] == '\0')
    {
        return false;
    }
    if (location[0] == '/')
    {
        return true;
    }
    if (!webview_origin(location, origin))
    {
        return false;
    }
    return webview_script_origin_index(origin) == g_blocked_script_origin_count;
}

static char g_address[WEBVIEW_PATH_CAPACITY];

/* Back/Forward history: plain paths, oldest first. Loading a new page after
 * going back drops the forward branch, like every browser since Mosaic. */
static char g_history[WEBVIEW_HISTORY_MAX][WEBVIEW_PATH_CAPACITY];
static int g_hist_count = 0;
static int g_hist_index = -1;

/* The latest laid-out display list received from the content process (E8). */
static struct webview_frame g_frame;
/* Content process crash/hang error page state, painted directly by the UI. */
static int g_content_error_page = 0;
static char g_content_error_msg[WEBVIEW_STATUS_CAPACITY];
static struct sx_rect g_error_reload_rect;
static int g_press_in_reload = 0;
/* View Source (Ctrl+U) shows the page's bytes instead of the page. */
static int g_show_source = 0;
/* The page's area on screen and where its canvas origin is, scrolled, from
 * the last paint: what hit testing reads. */
static struct sx_rect g_page_area;
static int g_page_x;

static char g_path[WEBVIEW_PATH_CAPACITY];
static char g_title[WEBVIEW_TITLE_CAPACITY];
static char g_status[WEBVIEW_STATUS_CAPACITY];
static int g_has_file = 0;
/* One-shot note from the last fetch (" (connection dropped)"): cleared by
 * every load, appended to the status line while it says something. */
static char g_fetch_note[32];
/* The page on screen came over validated HTTPS; `g_security` names how. */
static int g_page_secure;
static char g_security[64];
/* The lock glyph, wrapped by webview_init_glyphs. */
static struct sx_bitmap g_lock;
/* The page is text/plain: shown line by line, like the source view. */
static int g_plain = 0;

static struct sx_rect g_view;
static int g_total_height = 0;
static int g_requested_width = -1;
static int g_requested_height = -1;

static struct sxgui_dialog g_open_dialog;
static struct sxgui_widget g_open_widgets[4];
static char g_open_path[WEBVIEW_PATH_CAPACITY];

static struct sxgui_dialog g_about_dialog;
static struct sxgui_widget g_about_widgets[5];


/* Vectors grow geometrically and keep their previous storage on failure. */
static void *webview_reserve(void *data, size_t *capacity, size_t count, size_t item)
{
    size_t limit = SIZE_MAX / item;
    size_t grown = *capacity ? *capacity : 16;
    void *replacement;

    if (count <= *capacity)
    {
        return data;
    }
    if (count > limit)
    {
        return NULL;
    }
    while (grown < count)
    {
        grown = grown <= limit / 2 ? grown * 2 : limit;
    }
    replacement = realloc(data, grown * item);
    if (replacement != NULL)
    {
        *capacity = grown;
    }
    return replacement;
}

/* Documents and source views use byte offsets. Reserve one extra byte for
 * the string APIs used by the painter. */
static int webview_append(struct webview_bytes *buffer, const void *bytes, size_t length)
{
    char *data;

    if (length > INT_MAX - 1 - buffer->length)
    {
        return -1;
    }
    data = webview_reserve(buffer->data, &buffer->capacity, buffer->length + length + 1, 1);
    if (data == NULL)
    {
        return -1;
    }
    buffer->data = data;
    memcpy(data + buffer->length, bytes, length);
    buffer->length += length;
    data[buffer->length] = '\0';
    return 0;
}

static void webview_reset_document(void)
{
    webview_frame_free(&g_frame);
    free(g_frame_pictures);
    g_frame_pictures = NULL;
    g_frame_picture_count = 0;
    g_total_height = 0;
    g_requested_width = -1;
    g_requested_height = -1;
    g_script_error[0] = '\0';
}

static int webview_html_space(unsigned char value)
{
    return value == ' ' || value == '\t' || value == '\n' || value == '\r' || value == '\f';
}

static void webview_attach_frame_images(int load, int initial_commit);
static void webview_drop_images(void);
static void webview_take_images(void);
static void webview_start_welcome(void);

/* ---- document loading ------------------------------------------------------ */

static int g_hovering;

/* A new message takes the status bar back from the link under the pointer;
 * the link shows again when the pointer moves. */
static void webview_status_takes_over(void)
{
    if (g_hovering)
    {
        g_hovering = 0;
        WEBVIEW_STATUS->text = g_status;
    }
}

static void webview_refresh_status(void)
{
    char suffix[96];

    if (g_content_error_page)
    {
        snprintf(g_status, sizeof(g_status), "%s", g_content_error_msg);
        return;
    }
    snprintf(suffix, sizeof(suffix), "%s%s%s", g_fetch_note,
        g_show_source ? " (source)" : "", g_page_secure ? g_security : "");
    if (!g_has_file)
    {
        snprintf(g_status, sizeof(g_status), "No file loaded. File > Open (F3).");
        return;
    }
    if (g_script_error[0] != '\0' && !g_show_source)
    {
        snprintf(g_status, sizeof(g_status), "%s", g_script_error);
        return;
    }
    if (g_title[0] != '\0')
    {
        snprintf(g_status, sizeof(g_status), "%s%s - %s", g_title, suffix, g_path);
        return;
    }
    snprintf(g_status, sizeof(g_status), "%s%s", g_path, suffix);
}

static int webview_open_location(const char *location, int push, int hist_target);
static void webview_navigate(const char *address, int push);

/* The welcome page, shown with no file open: HTML of its own, laid out by
 * the content process like any page is. */
static const char k_webview_welcome[] =
    "<h1>Web Viewer</h1>"
    "<p>A minimal browser for local files and HTTP by name or IP, in the spirit of IE 1.1. "
    "It lays pages out with CSS boxes, follows links and redirects, and shows source with "
    "Ctrl+U.</p><hr>"
    "<ul><li>Type a path or an http:// address up there and press Go (or Enter). "
    "File &gt; Open (F3) works too: try /system/samples/welcome.html.</li>"
    "<li>Double-clicking an .html file in Files opens it here.</li></ul>"
    "<p>Pages load in the background, and their pictures after them: "
    "Stop (Esc) drops a slow one.</p>";

static void webview_show_welcome(void)
{
    g_has_file = 0;
    g_path[0] = '\0';
    g_show_source = 0;
    g_plain = 0;
    g_page_secure = 0;
    g_fetch_note[0] = '\0';
    g_title[0] = '\0';
    g_content_error_page = 0;
    webview_drop_images();
    g_page_id = 0;
    webview_reset_document();
    webview_start_welcome();
    webview_refresh_status();
}

/* Read a local document or stylesheet into a private buffer. */
static const char *webview_read_file(const char *path, struct webview_bytes *output)
{
    struct sxn_file_info info = {0};
    struct webview_bytes body = {0};
    unsigned char chunk[8192];

    if (sxn_query_path(path, &info) == 0 && info.type == SXN_FILE_TYPE_DIRECTORY)
    {
        return "That path is a directory.";
    }
    long stream = sxn_open_file(path, SXN_FILE_READ);
    if (stream < 0)
    {
        return "Cannot open that file.";
    }
    for (;;)
    {
        long got = sxn_read(stream, chunk, sizeof(chunk));

        if (got == 0)
        {
            break;
        }
        if (got < 0 || webview_append(&body, chunk, (size_t)got) != 0)
        {
            sxn_close(stream);
            free(body.data);
            return got < 0 ? "Cannot read that file." : "Not enough memory for this document.";
        }
    }
    sxn_close(stream);
    *output = body;
    return NULL;
}

static void webview_free_sheets(struct webview_sheet *sheets)
{
    while (sheets != NULL)
    {
        struct webview_sheet *next = sheets->next;
        free(sheets->body.data);
        free(sheets);
        sheets = next;
    }
}

/* The window title names the page, as "<title> - Web Viewer". */
static void webview_update_title(void)
{
    char title[WEBVIEW_TITLE_CAPACITY + 16];

    if (g_has_file && !g_content_error_page && g_title[0] != '\0')
    {
        snprintf(title, sizeof(title), "%s - Web Viewer", g_title);
    }
    else
    {
        snprintf(title, sizeof(title), "Web Viewer");
    }
    (void)sxnwm_set_title(&g_app.wm, title);
}

static void webview_content_watchdog(void);

static void on_tick(struct sxngui_app *app)
{
    (void)app;
    webview_content_watchdog();
}

/* ---- name resolution, sockets and the network worker ---------------------------
 *
 * Remote loading runs on one network worker thread per window (N3 in
 * docs/roadmaps/open/WEBVIEWER_ROADMAP.md). The UI thread owns every widget,
 * the document and the history; the worker owns the window's resolver
 * (include/sxn/sxndns.h), its sockets and a body buffer of its own, so a load
 * that fails or is stopped never touches the page on screen.
 *
 * They meet in single-slot mailboxes under one lock: the request, the latest
 * progress line and the result. Each navigation has an ID, and whatever
 * carries an ID the UI is no longer waiting for is dropped. A new navigation,
 * Stop and closing the window set the cancel event, which every wait of the
 * worker checks first; the worker hands results back through sxngui_app_wake,
 * and on_wake takes them on the UI thread.
 *
 * The page's pictures have threads of their own, WEBVIEW_PICTURE_THREADS of
 * them, each with its own resolver, client and cancel event, taking jobs from
 * one queue under the same lock: a picture that stalls holds one thread, not
 * the pictures after it, nor the next navigation.
 */

#define WEBVIEW_WORKER_STACK (64 * 1024)
#define WEBVIEW_PICTURE_THREADS 3

enum webview_load_outcome
{
    WEBVIEW_LOAD_PAGE,      /* the HTML or plain text is in the result */
    WEBVIEW_LOAD_STYLES,    /* the worker has finished the stylesheets */
    WEBVIEW_LOAD_FAILED,    /* `message` says why */
    WEBVIEW_LOAD_CANCELLED, /* the cancel event was set */
    WEBVIEW_LOAD_DOWNLOAD,  /* a file, not a page: `location`, saved as `file_name` */
};

struct webview_request
{
    uint32_t id;
    char url[WEBVIEW_PATH_CAPACITY];
    struct sxn_ipv4_endpoint dns;
    struct webview_sheet *sheets;
    uint64_t deadline;
};

struct webview_result
{
    uint32_t id;
    enum webview_load_outcome outcome;
    char location[WEBVIEW_PATH_CAPACITY]; /* the final URL, after redirects */
    char message[WEBVIEW_STATUS_CAPACITY];
    char note[32];
    int plain; /* text/plain: shown as text, not parsed as HTML */
    int secure; /* https://, validated */
    char security[64];
    struct webview_bytes body;
    struct webview_sheet *sheets;
    char file_name[SXNHTTP_FILENAME_CAP];
};

static void webview_clear_result(struct webview_result *result)
{
    free(result->body.data);
    webview_free_sheets(result->sheets);
    *result = (struct webview_result){0};
}

/* The lock: 0 free, 1 held, 2 held with waiters, a futex mutex over
 * sxn_wait_address. Held only to copy a slot, never across a wait. */
static uint32_t g_mailbox_lock;
/* Under the lock. */
static struct webview_request g_request;
static int g_request_ready;
static int g_worker_quit;
static struct webview_result g_result;
static int g_result_ready;
static uint32_t g_progress_id;
static char g_progress[WEBVIEW_STATUS_CAPACITY];
static int g_progress_percent;
/* Pictures waiting for a picture thread, first to go first. */
static struct webview_image_job *g_images_queue;
static struct webview_image_job **g_images_tail = &g_images_queue;
/* Pictures the picture threads have fetched, oldest last. */
static struct webview_image_job *g_images_done;
static int g_pictures_quit;

static long g_work_event = -1;   /* auto-reset: a request, or quitting, is waiting */
static long g_cancel_event = -1; /* manual-reset: drop what is being loaded */
static long g_worker = -1;
static unsigned char g_worker_stack[WEBVIEW_WORKER_STACK] __attribute__((aligned(16)));

/* The worker's own. */
static struct sxndns_resolver g_resolver;

/* A picture thread: what it owns, and its cancel event (manual-reset), reset
 * as it takes a job, so a cancel set after that point is for that job. */
struct webview_picture_thread
{
    long thread;
    long cancel;
    struct sxndns_resolver resolver;
    struct sxnhttp_client http;
    struct sxnhttp_response response;
    unsigned char stack[WEBVIEW_WORKER_STACK] __attribute__((aligned(16)));
};

static struct webview_picture_thread g_picture_threads[WEBVIEW_PICTURE_THREADS];
static int g_picture_thread_count;
static long g_picture_event = -1; /* auto-reset: a job, or quitting, is waiting */

/* DNS policy copied to each request. A zero endpoint selects the system
 * resolver. --dns and dns:// can supply an explicit server. */
static struct sxn_ipv4_endpoint g_dns_server;

static void webview_lock(void)
{
    uint32_t state = 0;

    if (__atomic_compare_exchange_n(&g_mailbox_lock, &state, 1, 0, __ATOMIC_ACQUIRE,
            __ATOMIC_RELAXED))
    {
        return;
    }
    if (state != 2)
    {
        state = __atomic_exchange_n(&g_mailbox_lock, 2, __ATOMIC_ACQUIRE);
    }
    while (state != 0)
    {
        (void)sxn_wait_address(&g_mailbox_lock, 2, sizeof(g_mailbox_lock), -1);
        state = __atomic_exchange_n(&g_mailbox_lock, 2, __ATOMIC_ACQUIRE);
    }
}

static void webview_unlock(void)
{
    if (__atomic_exchange_n(&g_mailbox_lock, 0, __ATOMIC_RELEASE) == 2)
    {
        (void)sxn_wake_address(&g_mailbox_lock, 1);
    }
}

/* The worker tells the UI what it is doing, for the status line, and how far
 * along it thinks it is, for the progress pane. */
static void webview_progress(uint32_t id, const char *text, int percent)
{
    webview_lock();
    g_progress_id = id;
    snprintf(g_progress, sizeof(g_progress), "%s", text);
    g_progress_percent = percent;
    webview_unlock();
    (void)sxngui_app_wake(&g_app);
}

/* ---- fetching ----------------------------------------------------------------
 *
 * On the worker, through SUN's HTTP loader (include/sxn/sxnhttp.h,
 * docs/net/HTTP.md): framing, redirects, budgets and cancellation are its.
 * What is left here is turning its answer into what the window shows.
 */

static void webview_refresh_nav(void);
static void webview_sync_address(void);
static void webview_history_push(const char *path);

/* HTTP and HTTPS requests go to the network worker. */
static int webview_location_is_http(const char *location)
{
    return location != 0 &&
           (strncmp(location, "http://", 7) == 0 || strncmp(location, "https://", 8) == 0);
}

/* Resolves `ref` (a link target, a Location header, an address) against the
 * current location `base`. Returns 0 with the absolute form in `out`, -1 for
 * an unsupported scheme (mailto:, javascript:, ...), -2 when it does not fit.
 * Fragments are dropped: there is no scroll-to-anchor yet. */
static int webview_resolve_against(const char *base, const char *ref, char *out,
    size_t capacity)
{
    char clean[WEBVIEW_PATH_CAPACITY];
    size_t clean_length = 0;
    const char *colon;
    const char *slash;

    while (*ref != '\0' && clean_length + 1 < sizeof(clean))
    {
        if (*ref == '#')
        {
            break;
        }
        clean[clean_length++] = *ref;
        ref += 1;
    }
    clean[clean_length] = '\0';
    if (clean[0] == '\0')
    {
        snprintf(out, capacity, "%s", base);
        return 0;
    }
    if (strstr(clean, "://") != 0)
    {
        snprintf(out, capacity, "%s", clean);
        return 0;
    }
    /* Scheme without // (mailto:foo): a colon before any slash can only be
     * that. A relative path with a colon later (dir/x:2) falls through. */
    colon = strchr(clean, ':');
    slash = strchr(clean, '/');
    if (colon != 0 && (slash == 0 || colon < slash))
    {
        return -1;
    }
    if (webview_location_is_http(base))
    {
        /* RFC 3986 resolution, ports and dot segments included, is the HTTP
         * loader's. */
        int resolved = sxnhttp_resolve(base, clean, out, capacity);

        return resolved == -2 ? -2 : resolved != 0 ? -1 : 0;
    }
    if (clean[0] == '/')
    {
        snprintf(out, capacity, "%s", clean);
        return 0;
    }
    {
        const char *last_slash = strrchr(base, '/');
        size_t dir_length = last_slash != 0 ? (size_t)(last_slash - base) : 0;

        if (dir_length + 1 + strlen(clean) + 1 > capacity)
        {
            return -2;
        }
        memcpy(out, base, dir_length);
        out[dir_length] = '/';
        snprintf(out + dir_length + 1, capacity - dir_length - 1, "%s", clean);
        return 0;
    }
}

static struct sxnhttp_client g_http;
/* The worker's own: the host the loader last named, for a DNS failure's
 * message, and the last KiB the progress pane was told about. */
static char g_load_host[SXNHTTP_HOST_CAP];
static size_t g_load_kib;

struct webview_fetch {
    const struct webview_request *request;
    struct webview_bytes *body;
};

static void webview_http_progress(void *user, enum sxnhttp_phase phase, const char *host,
    uint64_t received, uint64_t expected)
{
    const struct webview_fetch *fetch = user;
    const struct webview_request *request = fetch->request;
    char text[WEBVIEW_STATUS_CAPACITY];
    int percent;

    snprintf(g_load_host, sizeof(g_load_host), "%s", host);
    switch (phase)
    {
    case SXNHTTP_PHASE_RESOLVING:
        snprintf(text, sizeof(text), "Resolving %s...", host);
        percent = 10;
        break;
    case SXNHTTP_PHASE_REDIRECTED:
        snprintf(text, sizeof(text), "Redirected to %s...", host);
        percent = 15;
        break;
    case SXNHTTP_PHASE_CONNECTING:
        snprintf(text, sizeof(text), "Connecting to %s...", host);
        percent = 25;
        break;
    case SXNHTTP_PHASE_SECURING:
        snprintf(text, sizeof(text), "Securing the connection to %s...", host);
        percent = 32;
        break;
    case SXNHTTP_PHASE_WAITING:
        g_load_kib = 0;
        snprintf(text, sizeof(text), "Waiting for %s...", host);
        percent = 40;
        break;
    case SXNHTTP_PHASE_RECEIVING:
    default:
        /* For unknown lengths the byte count advances on its own. */
        if (received / 1024 == g_load_kib)
        {
            return;
        }
        g_load_kib = received / 1024;
        snprintf(text, sizeof(text), "Receiving from %s (%u KB)...", host, (unsigned)g_load_kib);
        percent = expected > 0 && received <= expected ? 40 + (int)(55 * received / expected) : 40;
        break;
    }
    webview_progress(request->id, text, percent);
}

/* ASCII, ignoring case: does `type` (a Content-Type value) name the media
 * type `name`, alone or before its parameters? */
static int webview_type_is(const char *type, const char *name)
{
    size_t index = 0;

    for (; name[index] != '\0'; ++index)
    {
        char value = type[index];

        if (value >= 'A' && value <= 'Z')
        {
            value = (char)(value - 'A' + 'a');
        }
        if (value != name[index])
        {
            return 0;
        }
    }
    return type[index] == '\0' || type[index] == ';' || type[index] == ' ' || type[index] == '\t';
}

/* The head of the page asked for: show it or save it
 * (docs/desktop/WEBVIEWER.md#downloads)? HTML and plain text are shown, and
 * so is a response without a type, as before; an attachment, or any other
 * type, is a file: the load stops before its body and the download takes it
 * from there. An error page is always shown. */
static int webview_http_head(void *user, const struct sxnhttp_response *response)
{
    (void)user;
    if (response->status < 200 || response->status > 299)
    {
        return 0;
    }
    if (response->attachment)
    {
        return 1;
    }
    return !(response->content_type[0] == '\0' || webview_type_is(response->content_type, "text/html") ||
             webview_type_is(response->content_type, "text/plain"));
}

static long webview_http_body(void *user, const unsigned char *data, size_t length)
{
    struct webview_fetch *fetch = user;

    return webview_append(fetch->body, data, length);
}

/* On the worker: collects the page in the result's growable buffer. */
static void webview_fetch_http(const struct webview_request *request, struct webview_result *result)
{
    static struct sxnhttp_response response;
    struct sxnhttp_request load;
    struct webview_fetch fetch = { .request = request, .body = &result->body };
    long status;

    memset(&load, 0, sizeof(load));
    load.url = request->url;
    load.cancel = g_cancel_event;
    load.user_agent = "SavanXP-WebViewer/" SAVANXP_VERSION_STRING;
    load.progress = webview_http_progress;
    load.head = webview_http_head;
    load.sink = webview_http_body;
    load.sink_keep_total = 1;
    load.user = &fetch;
    memset(&response, 0, sizeof(response));
    g_load_host[0] = '\0';

    status = sxnhttp_get(&g_http, &load, &response);
    if (status != 0)
    {
        free(result->body.data);
        result->body = (struct webview_bytes){0};
    }
    if (status == SXNHTTP_ERROR_CANCELLED)
    {
        result->outcome = WEBVIEW_LOAD_CANCELLED;
        return;
    }
    result->outcome = WEBVIEW_LOAD_FAILED;
    if (status == SXNHTTP_ERROR_DNS && response.dns_error == SXNDNS_ERROR_NO_SUCH_NAME)
    {
        snprintf(result->message, sizeof(result->message), "No such host: %s.", g_load_host);
        return;
    }
    if (status == SXNHTTP_ERROR_DNS)
    {
        snprintf(result->message, sizeof(result->message), "Cannot resolve %s: %s", g_load_host,
            sxndns_error_text(response.dns_error));
        return;
    }
    if (status != 0 && response.tls_detail[0] != '\0')
    {
        /* A certificate or handshake failure: what, and the verifier's
         * word. There is nothing to click through. */
        snprintf(result->message, sizeof(result->message), "%s (%s: %s)", sxnhttp_error_text(status),
            g_load_host, response.tls_detail);
        return;
    }
    if (status != 0)
    {
        snprintf(result->message, sizeof(result->message), "%s",
            status == SXNHTTP_ERROR_SINK ? "Not enough memory for this document." : sxnhttp_error_text(status));
        return;
    }
    if ((response.flags & SXNHTTP_RESPONSE_HEAD_ONLY) != 0)
    {
        result->outcome = WEBVIEW_LOAD_DOWNLOAD;
        memcpy(result->location, response.url, sizeof(result->location));
        (void)sxnhttp_file_name(response.filename, response.url, result->file_name, sizeof(result->file_name) - 8);
        return;
    }
    result->outcome = WEBVIEW_LOAD_PAGE;
    result->plain = webview_type_is(response.content_type, "text/plain");
    result->note[0] = '\0';
    result->secure = response.tls_protocol[0] != '\0';
    snprintf(result->security, sizeof(result->security), " (secure, %s)", response.tls_protocol);
    if (response.status != 200)
    {
        snprintf(result->note, sizeof(result->note), " (HTTP %d)", response.status);
    }
    memcpy(result->location, response.url, sizeof(result->location));
}

static int webview_css_head(void *user, const struct sxnhttp_response *response)
{
    (void)user;
    return response->status < 200 || response->status >= 300 || response->attachment ||
        (response->content_type[0] != '\0' && !webview_type_is(response->content_type, "text/css"));
}

static void webview_fetch_sheets(const struct webview_request *request, struct webview_result *result)
{
    static struct sxnhttp_response response;

    result->outcome = WEBVIEW_LOAD_STYLES;
    result->sheets = request->sheets;
    for (struct webview_sheet *sheet = result->sheets; sheet != NULL; sheet = sheet->next)
    {
        if (!webview_location_is_http(sheet->url))
        {
            continue;
        }
        uint64_t now = sxn_clock_ns();
        if (now >= request->deadline || sxn_wait_one(g_cancel_event, 0) >= 0)
        {
            break;
        }
        struct webview_fetch fetch = { .request = request, .body = &sheet->body };
        struct sxnhttp_request load = {
            .url = sheet->url,
            .cancel = g_cancel_event,
            .total_ms = (uint32_t)((request->deadline - now + 999999) / 1000000),
            .user_agent = "SavanXP-WebViewer/" SAVANXP_VERSION_STRING,
            .user = &fetch,
            .head = webview_css_head,
            .sink = webview_http_body,
            .sink_keep_total = 1,
        };
        long status = sxnhttp_get(&g_http, &load, &response);
        if (status != 0 || (response.flags & SXNHTTP_RESPONSE_HEAD_ONLY) != 0)
        {
            free(sheet->body.data);
            sheet->body = (struct webview_bytes){0};
            if (status == SXNHTTP_ERROR_CANCELLED)
            {
                break;
            }
        }
        else
        {
            snprintf(sheet->url, sizeof(sheet->url), "%s", response.url);
        }
    }
}

static int webview_image_head(void *user, const struct sxnhttp_response *response)
{
    (void)user;
    return response->status < 200 || response->status >= 300;
}

/* Keeps a picture's bytes, up to what one picture may take. */
static long webview_image_body(void *user, const unsigned char *data, size_t length)
{
    struct webview_bytes *body = user;

    if (body->length + length > WEBVIEW_IMAGE_FILE_MAX)
    {
        return -1;
    }
    return webview_append(body, data, length);
}

/* On a picture thread: one picture, fetched, decoded and handed to the UI,
 * unless a cancel came for it. */
static void webview_fetch_picture(struct webview_picture_thread *self, struct webview_image_job *job)
{
    struct webview_bytes body = {0};
    struct sxnhttp_request load = {
        .url = job->url,
        .cancel = self->cancel,
        .user_agent = "SavanXP-WebViewer/" SAVANXP_VERSION_STRING,
        .user = &body,
        .head = webview_image_head,
        .sink = webview_image_body,
        .sink_keep_total = 1,
    };

    sxndns_set_server(&self->resolver, &job->dns);
    long status = sxnhttp_get(&self->http, &load, &self->response);
    job->ok = status == 0 && (self->response.flags & SXNHTTP_RESPONSE_HEAD_ONLY) == 0 && body.data != NULL &&
        webview_decode_image((const unsigned char *)body.data, body.length, &job->decoded) == 0;
    free(body.data);
    if (status == SXNHTTP_ERROR_CANCELLED)
    {
        webview_free_jobs(job);
        return;
    }
    webview_lock();
    job->next = g_images_done;
    g_images_done = job;
    webview_unlock();
    (void)sxngui_app_wake(&g_app);
}

/* A picture thread: takes the queue's first job while there is one, and
 * wakes a sibling when it leaves more behind. */
static void webview_picture_main(void *argument)
{
    struct webview_picture_thread *self = argument;

    sxnhttp_client_init(&self->http, &self->resolver);
    for (;;)
    {
        struct webview_image_job *job = NULL;
        int more = 0;

        webview_lock();
        if (g_pictures_quit)
        {
            webview_unlock();
            (void)sxn_event_set(g_picture_event);
            sxn_thread_exit(0);
        }
        if (g_images_queue != NULL)
        {
            job = g_images_queue;
            g_images_queue = job->next;
            if (g_images_queue == NULL)
            {
                g_images_tail = &g_images_queue;
            }
            job->next = NULL;
            more = g_images_queue != NULL;
            (void)sxn_event_reset(self->cancel);
        }
        webview_unlock();
        if (job == NULL)
        {
            (void)sxn_wait_one(g_picture_event, -1);
            continue;
        }
        if (more)
        {
            (void)sxn_event_set(g_picture_event);
        }
        webview_fetch_picture(self, job);
    }
}

/* Under the lock: the queue is emptied and every picture in flight is
 * cancelled. */
static void webview_cancel_pictures_locked(void)
{
    webview_free_jobs(g_images_queue);
    g_images_queue = NULL;
    g_images_tail = &g_images_queue;
    for (int i = 0; i < g_picture_thread_count; ++i)
    {
        (void)sxn_event_set(g_picture_threads[i].cancel);
    }
}

/* Starts the picture threads; the window loads no remote picture without
 * them. */
static void webview_start_pictures(void)
{
    g_picture_event = sxn_event_create(0);
    if (g_picture_event < 0)
    {
        return;
    }
    for (int i = 0; i < WEBVIEW_PICTURE_THREADS; ++i)
    {
        struct webview_picture_thread *thread = &g_picture_threads[i];

        sxndns_init(&thread->resolver);
        thread->cancel = sxn_event_create(SXN_EVENT_MANUAL_RESET);
        if (thread->cancel < 0)
        {
            break;
        }
        thread->thread = sxn_thread_create(webview_picture_main, thread, thread->stack + sizeof(thread->stack), 0);
        if (thread->thread < 0)
        {
            break;
        }
        g_picture_thread_count = i + 1;
    }
}

/* Closing the window: the picture threads drop their loads and end. */
static void webview_stop_pictures(void)
{
    int ended = 1;

    webview_lock();
    g_pictures_quit = 1;
    webview_cancel_pictures_locked();
    webview_unlock();
    (void)sxn_event_set(g_picture_event);
    for (int i = 0; i < g_picture_thread_count; ++i)
    {
        if (sxn_wait_one(g_picture_threads[i].thread, 2000) < 0)
        {
            ended = 0;
        }
    }
    if (ended)
    {
        webview_free_jobs(g_images_done);
        g_images_done = NULL;
    }
}

/* The worker thread: one request at a time, each with the cancel event
 * cleared as it is taken, so a cancel set after that point is for it. */
static void webview_worker_main(void *argument)
{
    static struct webview_result result;
    struct webview_request request;

    (void)argument;
    sxnhttp_client_init(&g_http, &g_resolver);
    for (;;)
    {
        int have = 0;

        (void)sxn_wait_one(g_work_event, -1);
        webview_lock();
        if (g_worker_quit)
        {
            webview_unlock();
            sxn_thread_exit(0);
        }
        if (g_request_ready)
        {
            request = g_request;
            g_request.sheets = NULL;
            g_request_ready = 0;
            (void)sxn_event_reset(g_cancel_event);
            have = 1;
        }
        webview_unlock();
        if (!have)
        {
            continue;
        }
        sxndns_set_server(&g_resolver, &request.dns);
        memset(&result, 0, sizeof(result));
        result.id = request.id;
        if (request.sheets != NULL)
        {
            webview_fetch_sheets(&request, &result);
        }
        else
        {
            webview_fetch_http(&request, &result);
        }
        webview_lock();
        webview_clear_result(&g_result);
        g_result = result;
        g_result_ready = 1;
        webview_unlock();
        (void)sxngui_app_wake(&g_app);
    }
}

/* ---- content process (E8) ----------------------------------------------------
 *
 * Parsing, the DOM, styles, layout and QuickJS-ng run in a dedicated child
 * process (/system/webview_content.sxe), one per window. A persistent content
 * I/O thread multiplexes both anonymous pipes with sxn_wait_io so the UI thread
 * never blocks on the content process even if it hangs or sends a large display
 * list. A 5-second watchdog detects unresponsive content processes, terminates
 * them and shows the UI-rendered error page with Reload.
 */

#define WEBVIEW_CONTENT_PATH "/system/webview_content.sxe"
#define WEBVIEW_CONTENT_HANG_NS UINT64_C(5000000000)
#define WEBVIEW_CONTENT_PING_NS UINT64_C(2000000000)
#define WEBVIEW_CONTENT_TICK_MS 250u

struct webview_cio_event {
    uint32_t gen;
    int exited;
    struct webview_ipc_header header;
    uint8_t *payload;
    struct webview_cio_event *next;
};

static long g_cio_thread = -1;
static long g_cio_wake_event = -1;
static unsigned char g_cio_stack[WEBVIEW_WORKER_STACK] __attribute__((aligned(16)));

/* Under webview_lock(). */
static int g_cio_quit = 0;
static int g_cio_start_pending = 0;
static uint32_t g_cio_next_gen = 0;
static long g_cio_next_pid = -1;
static long g_cio_next_rx = -1;
static long g_cio_next_tx = -1;
static uint32_t g_cio_stop_gen = 0;
static struct webview_pipe_tx g_cio_outbox;
static struct webview_cio_event *g_cio_inbox;
static struct webview_cio_event **g_cio_inbox_tail = &g_cio_inbox;

/* UI-thread-only content process state. */
static uint32_t g_content_gen = 0;
static long g_content_pid = -1;
static int g_content_alive = 0;
static uint32_t g_content_seq = 0;
static uint32_t g_content_ack_seq = 0;
static uint64_t g_content_wait_since = 0;
static uint64_t g_content_last_rx = 0;
static uint64_t g_content_last_ping = 0;

static void webview_cio_free_events(struct webview_cio_event *list)
{
    while (list != NULL)
    {
        struct webview_cio_event *next = list->next;
        free(list->payload);
        free(list);
        list = next;
    }
}

static void webview_cio_push_inbox(uint32_t gen, int exited,
                                   const struct webview_ipc_header *header, uint8_t *payload)
{
    struct webview_cio_event *ev = calloc(1, sizeof(*ev));

    if (ev == NULL)
    {
        free(payload);
        return;
    }
    ev->gen = gen;
    ev->exited = exited;
    if (header != NULL)
    {
        ev->header = *header;
    }
    ev->payload = payload;
    webview_lock();
    *g_cio_inbox_tail = ev;
    g_cio_inbox_tail = &ev->next;
    webview_unlock();
    (void)sxngui_app_wake(&g_app);
}

static void webview_cio_close_child(long *pid, long *rx, long *tx, int force_kill)
{
    if (*tx >= 0)
    {
        (void)sxn_close(*tx);
        *tx = -1;
    }
    if (*rx >= 0)
    {
        (void)sxn_close(*rx);
        *rx = -1;
    }
    if (*pid >= 0)
    {
        int status = 0;
        if (force_kill)
        {
            (void)sxn_terminate(*pid, -1);
        }
        (void)sxn_waitpid(*pid, &status);
        *pid = -1;
    }
}

static void webview_content_io_main(void *argument)
{
    struct webview_pipe_rx rx_state;
    struct webview_pipe_tx tx_state;
    uint32_t gen = 0;
    long pid = -1;
    long rx = -1;
    long tx = -1;

    (void)argument;
    webview_pipe_rx_init(&rx_state);
    webview_pipe_tx_init(&tx_state);

    for (;;)
    {
        int quit = 0;
        int stop_now = 0;

        webview_lock();
        quit = g_cio_quit;
        if (!quit && g_cio_start_pending)
        {
            uint32_t next_gen = g_cio_next_gen;
            long next_pid = g_cio_next_pid;
            long next_rx = g_cio_next_rx;
            long next_tx = g_cio_next_tx;

            g_cio_start_pending = 0;
            g_cio_next_pid = -1;
            g_cio_next_rx = -1;
            g_cio_next_tx = -1;
            webview_unlock();

            webview_pipe_rx_reset(&rx_state);
            webview_pipe_tx_clear(&tx_state);
            webview_cio_close_child(&pid, &rx, &tx, 1);

            gen = next_gen;
            pid = next_pid;
            rx = next_rx;
            tx = next_tx;
            webview_lock();
        }
        if (pid >= 0 && (quit || g_cio_stop_gen >= gen))
        {
            stop_now = 1;
        }
        if (pid >= 0 && !stop_now && g_cio_outbox.head != NULL)
        {
            if (tx_state.tail != NULL)
            {
                tx_state.tail->next = g_cio_outbox.head;
            }
            else
            {
                tx_state.head = g_cio_outbox.head;
            }
            tx_state.tail = g_cio_outbox.tail;
            g_cio_outbox.head = NULL;
            g_cio_outbox.tail = NULL;
        }
        webview_unlock();

        if (stop_now)
        {
            webview_pipe_rx_reset(&rx_state);
            webview_pipe_tx_clear(&tx_state);
            webview_cio_close_child(&pid, &rx, &tx, 1);
            if (quit)
            {
                break;
            }
            continue;
        }
        if (quit)
        {
            break;
        }
        if (pid < 0)
        {
            (void)sxn_wait_one(g_cio_wake_event, -1);
            continue;
        }

        int failed = 0;
        if (webview_pipe_tx_step(&tx_state, tx) < 0)
        {
            failed = 1;
        }
        while (!failed)
        {
            struct webview_ipc_header header;
            uint8_t *payload = NULL;
            int got = webview_pipe_rx_step(&rx_state, rx, &header, &payload);

            if (got < 0)
            {
                failed = 1;
                break;
            }
            if (got == 0)
            {
                break;
            }
            webview_cio_push_inbox(gen, 0, &header, payload);
        }
        if (failed)
        {
            webview_pipe_rx_reset(&rx_state);
            webview_pipe_tx_clear(&tx_state);
            webview_cio_close_child(&pid, &rx, &tx, 1);
            webview_cio_push_inbox(gen, 1, NULL, NULL);
            continue;
        }

        struct sxn_io_interest interests[3];
        unsigned long count = 0;

        interests[count++] = (struct sxn_io_interest){
            .handle = (int32_t)g_cio_wake_event,
            .interests = 0,
        };
        interests[count++] = (struct sxn_io_interest){
            .handle = (int32_t)rx,
            .interests = SXN_IO_READ,
        };
        if (webview_pipe_tx_pending(&tx_state))
        {
            interests[count++] = (struct sxn_io_interest){
                .handle = (int32_t)tx,
                .interests = SXN_IO_WRITE,
            };
        }
        (void)sxn_wait_io(interests, count, -1);
    }

    webview_pipe_rx_reset(&rx_state);
    webview_pipe_tx_clear(&tx_state);
    webview_cio_close_child(&pid, &rx, &tx, 1);
    sxn_thread_exit(0);
}

static void webview_start_content_io(void)
{
    webview_pipe_tx_init(&g_cio_outbox);
    g_cio_wake_event = sxn_event_create(0);
    if (g_cio_wake_event >= 0)
    {
        g_cio_thread = sxn_thread_create(webview_content_io_main, NULL,
            g_cio_stack + sizeof(g_cio_stack), NULL);
    }
}

static void webview_stop_content_io(void)
{
    if (g_cio_thread < 0)
    {
        return;
    }
    webview_lock();
    g_cio_quit = 1;
    webview_pipe_tx_clear(&g_cio_outbox);
    if (g_cio_start_pending)
    {
        long p = g_cio_next_pid;
        long r = g_cio_next_rx;
        long t = g_cio_next_tx;
        g_cio_start_pending = 0;
        g_cio_next_pid = -1;
        g_cio_next_rx = -1;
        g_cio_next_tx = -1;
        webview_unlock();
        webview_cio_close_child(&p, &r, &t, 1);
        webview_lock();
    }
    webview_unlock();
    if (g_content_pid >= 0)
    {
        (void)sxn_terminate(g_content_pid, -1);
    }
    (void)sxn_event_set(g_cio_wake_event);
    (void)sxn_wait_one(g_cio_thread, 2000);
    webview_lock();
    webview_cio_free_events(g_cio_inbox);
    g_cio_inbox = NULL;
    g_cio_inbox_tail = &g_cio_inbox;
    webview_unlock();
    g_content_alive = 0;
    g_content_pid = -1;
}

static int webview_ensure_content(void)
{
    int32_t to_content[2] = { -1, -1 };
    int32_t from_content[2] = { -1, -1 };
    struct sxn_spawn_request request;
    char *argv[2] = { (char *)WEBVIEW_CONTENT_PATH, NULL };
    long pid;

    if (g_content_alive)
    {
        return 0;
    }
    if (g_cio_thread < 0)
    {
        return -1;
    }
    if (sxn_pipe_create(to_content) != 0)
    {
        return -1;
    }
    if (sxn_pipe_create(from_content) != 0)
    {
        (void)sxn_close(to_content[0]);
        (void)sxn_close(to_content[1]);
        return -1;
    }
    sxn_spawn_request_init(&request, WEBVIEW_CONTENT_PATH, argv, 1);
    request.handles[0] = to_content[0];
    request.handles[1] = from_content[1];
    request.handle_count = 2;
    pid = sxn_spawn_ex(&request);
    (void)sxn_close(to_content[0]);
    (void)sxn_close(from_content[1]);
    if (pid < 0)
    {
        (void)sxn_close(to_content[1]);
        (void)sxn_close(from_content[0]);
        return -1;
    }
    (void)sxn_set_nonblocking(to_content[1], 1);
    (void)sxn_set_nonblocking(from_content[0], 1);

    if (++g_content_gen == 0)
    {
        ++g_content_gen;
    }
    g_content_pid = pid;
    g_content_alive = 1;
    g_content_seq = 0;
    g_content_ack_seq = 0;
    g_content_wait_since = 0;
    g_content_last_rx = sxn_clock_ns();
    g_content_last_ping = g_content_last_rx;
    g_app.tick_interval_ms = WEBVIEW_CONTENT_TICK_MS;

    webview_lock();
    webview_pipe_tx_clear(&g_cio_outbox);
    if (g_cio_start_pending)
    {
        long old_p = g_cio_next_pid;
        long old_r = g_cio_next_rx;
        long old_t = g_cio_next_tx;
        g_cio_start_pending = 0;
        webview_unlock();
        webview_cio_close_child(&old_p, &old_r, &old_t, 1);
        webview_lock();
    }
    g_cio_next_gen = g_content_gen;
    g_cio_next_pid = pid;
    g_cio_next_rx = from_content[0];
    g_cio_next_tx = to_content[1];
    g_cio_start_pending = 1;
    webview_unlock();
    (void)sxn_event_set(g_cio_wake_event);
    return 0;
}

static uint32_t webview_content_send(uint16_t type, uint32_t id, uint32_t arg0, uint32_t arg1,
                                     uint8_t *payload, size_t payload_size, int expects_reply)
{
    uint32_t seq = 0;

    if (!g_content_alive)
    {
        free(payload);
        return 0;
    }
    if (expects_reply)
    {
        if (++g_content_seq == 0)
        {
            ++g_content_seq;
        }
        seq = g_content_seq;
        if (g_content_wait_since == 0)
        {
            g_content_wait_since = sxn_clock_ns();
        }
    }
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
    webview_lock();
    int rc = webview_pipe_tx_enqueue(&g_cio_outbox, &header, payload);
    webview_unlock();
    if (rc != 0)
    {
        return 0;
    }
    (void)sxn_event_set(g_cio_wake_event);
    return seq;
}

/* ---- navigation ----------------------------------------------------------------
 *
 * The UI side of a load. g_nav is the navigation the window waits for
 * (ID 0: none); what it pushes into the history, or which history entry it
 * moves to, is applied only when its page arrives.
 */

enum webview_nav_stage
{
    WEBVIEW_NAV_IDLE = 0,
    WEBVIEW_NAV_FETCHING_PAGE,
    WEBVIEW_NAV_PARSING,
    WEBVIEW_NAV_FETCHING_SHEETS,
    WEBVIEW_NAV_COMMITTING,
};

struct webview_navigation
{
    uint32_t id;
    enum webview_nav_stage stage;
    int push;
    int hist_target;
    int welcome;
    uint64_t deadline;
};

static struct webview_navigation g_nav;
static uint32_t g_nav_counter = 0;
/* Candidate page while parsing, fetching stylesheets or committing in content. */
static struct webview_result g_pending_page;
static uint32_t g_pending_page_id = 0;

static void webview_refresh_commands(void);
static int webview_page_width(void);
static int webview_page_height(void);
static int webview_scroll_max(void);

static void webview_set_loading(int loading)
{
    WEBVIEW_PROGRESS->value = loading ? 5 : 0;
    webview_refresh_commands();
    sxngui_app_request_repaint(&g_app);
}

/* Drops the navigation in flight, if there is one: an unstarted request is
 * withdrawn and the cancel event set. Its result, when it comes, carries an
 * ID nobody waits for. 1 if something was loading. */
static int webview_cancel_navigation(void)
{
    if (g_nav.id == 0)
    {
        return 0;
    }
    uint32_t old_id = g_nav.id;
    webview_lock();
    g_request_ready = 0;
    webview_free_sheets(g_request.sheets);
    g_request.sheets = NULL;
    (void)sxn_event_set(g_cancel_event);
    webview_unlock();
    webview_clear_result(&g_pending_page);
    g_pending_page_id = 0;
    g_nav = (struct webview_navigation){0};
    if (g_content_alive)
    {
        (void)webview_content_send(WEBVIEW_MSG_ABORT_LOAD, old_id, 0, 0, NULL, 0, 0);
    }
    webview_set_loading(0);
    return 1;
}

static int webview_stop_images(void);
static int webview_pictures_pending(void);

/* Stop (the toolbar's Stop, Esc, View > Stop): the page on screen stays,
 * and so do the pictures it has; those still loading fail. */
static void webview_stop(void)
{
    webview_status_takes_over();
    if (webview_cancel_navigation() | webview_stop_images())
    {
        snprintf(g_status, sizeof(g_status), "Stopped.");
        webview_sync_address();
        webview_refresh_nav();
    }
}

static void webview_begin_navigation(int push, int hist_target)
{
    if (++g_nav_counter == 0)
    {
        ++g_nav_counter;
    }
    g_nav = (struct webview_navigation){
        .id = g_nav_counter, .stage = WEBVIEW_NAV_IDLE, .push = push, .hist_target = hist_target,
        .welcome = 0, .deadline = sxn_clock_ns() + (uint64_t)SXNHTTP_TOTAL_MS * 1000000,
    };
}

static void webview_content_fail(const char *reason, int kill_child)
{
    if (kill_child && g_content_alive)
    {
        if (g_content_pid >= 0)
        {
            (void)sxn_terminate(g_content_pid, -1);
        }
        webview_lock();
        g_cio_stop_gen = g_content_gen;
        webview_pipe_tx_clear(&g_cio_outbox);
        webview_unlock();
        (void)sxn_event_set(g_cio_wake_event);
    }
    g_content_alive = 0;
    g_content_pid = -1;
    g_content_wait_since = 0;
    g_app.tick_interval_ms = 0;

    if (g_nav.id != 0 && (g_nav.stage == WEBVIEW_NAV_PARSING || g_nav.stage == WEBVIEW_NAV_COMMITTING))
    {
        if (!g_nav.welcome)
        {
            g_plain = g_pending_page.plain;
            memcpy(g_fetch_note, g_pending_page.note, sizeof(g_fetch_note));
            g_page_secure = g_pending_page.secure;
            memcpy(g_security, g_pending_page.security, sizeof(g_security));
            memcpy(g_path, g_pending_page.location, sizeof(g_path));
            g_has_file = 1;
            g_show_source = 0;
            if (g_nav.push)
            {
                webview_history_push(g_path);
            }
            if (g_nav.hist_target >= 0)
            {
                g_hist_index = g_nav.hist_target;
            }
        }
        webview_clear_result(&g_pending_page);
        g_pending_page_id = 0;
        g_nav = (struct webview_navigation){0};
    }
    else if (g_nav.id != 0)
    {
        (void)webview_cancel_navigation();
    }

    webview_drop_images();
    g_page_id = 0;
    webview_reset_document();
    g_content_error_page = 1;
    snprintf(g_content_error_msg, sizeof(g_content_error_msg), "%s", reason);
    g_title[0] = '\0';
    webview_status_takes_over();
    snprintf(g_status, sizeof(g_status), "%s", reason);
    WEBVIEW_SCROLL->value = 0;
    WEBVIEW_SCROLL->range_max = 0;
    WEBVIEW_SCROLL->page = webview_page_height();
    webview_set_loading(0);
    webview_update_title();
    webview_sync_address();
    webview_refresh_nav();
    sxngui_app_request_repaint(&g_app);
}

static void webview_content_watchdog(void)
{
    uint64_t now;

    if (!g_content_alive)
    {
        return;
    }
    now = sxn_clock_ns();
    if (g_content_wait_since != 0)
    {
        if (now >= g_content_wait_since && now - g_content_wait_since >= WEBVIEW_CONTENT_HANG_NS)
        {
            webview_content_fail("The content process stopped responding.", 1);
        }
        return;
    }
    if (now >= g_content_last_rx && now - g_content_last_rx >= WEBVIEW_CONTENT_PING_NS &&
        now >= g_content_last_ping && now - g_content_last_ping >= WEBVIEW_CONTENT_PING_NS)
    {
        g_content_last_ping = now;
        (void)webview_content_send(WEBVIEW_MSG_PING, g_page_id, 0, 0, NULL, 0, 1);
    }
}

/* Hands the main document request to the worker. */
static void webview_start_remote(const char *url, int push, int hist_target)
{
    if (g_worker < 0)
    {
        snprintf(g_status, sizeof(g_status), "The network worker did not start.");
        webview_sync_address();
        return;
    }
    webview_begin_navigation(push, hist_target);
    g_nav.stage = WEBVIEW_NAV_FETCHING_PAGE;
    webview_lock();
    g_request.id = g_nav.id;
    snprintf(g_request.url, sizeof(g_request.url), "%s", url);
    g_request.dns = g_dns_server;
    g_request_ready = 1;
    (void)sxn_event_set(g_cancel_event); /* whatever runs now is stale */
    webview_unlock();
    (void)sxn_event_set(g_work_event);
    snprintf(g_status, sizeof(g_status), "Opening %s...", url);
    snprintf(g_address, sizeof(g_address), "%s", url);
    WEBVIEW_ADDR->caret = (int)strlen(g_address);
    WEBVIEW_ADDR->scroll = 0;
    webview_set_loading(1);
}

struct webview_sheet_plan {
    const char *base;
    struct webview_sheet *sheets;
    struct webview_sheet **tail;
    int remote;
};

static int webview_plan_sheet(struct webview_sheet_plan *plan, uint32_t sheet_index, const char *href)
{
    char reference[WEBVIEW_PATH_CAPACITY];
    char url[WEBVIEW_PATH_CAPACITY];
    size_t length;
    int network;

    if (href == NULL)
    {
        return 0;
    }
    while (webview_html_space((unsigned char)*href))
    {
        ++href;
    }
    length = strlen(href);
    while (length > 0 && webview_html_space((unsigned char)href[length - 1]))
    {
        --length;
    }
    if (length == 0 || length >= sizeof(reference) || href[0] == '#')
    {
        return 0;
    }
    memcpy(reference, href, length);
    reference[length] = '\0';
    if (webview_location_is_http(plan->base))
    {
        if (sxnhttp_resolve(plan->base, reference, url, sizeof(url)) != 0 ||
            (strncmp(plan->base, "https://", 8) == 0 && strncmp(url, "https://", 8) != 0))
        {
            return 0;
        }
    }
    else if (webview_resolve_against(plan->base, reference, url, sizeof(url)) != 0)
    {
        return 0;
    }
    network = webview_location_is_http(url);
    const char *path = strncmp(url, "file://", 7) == 0 ? url + 7 : url;
    if (!network && (webview_location_is_http(plan->base) || path[0] != '/' || path[1] == '/'))
    {
        return 0;
    }

    struct webview_sheet *sheet = calloc(1, sizeof(*sheet));
    if (sheet == NULL)
    {
        return -1;
    }
    sheet->sheet_index = sheet_index;
    snprintf(sheet->url, sizeof(sheet->url), "%s", url);
    if (network)
    {
        plan->remote = 1;
    }
    else if (webview_read_file(path, &sheet->body) != NULL)
    {
        webview_free_sheets(sheet);
        return 0;
    }
    *plan->tail = sheet;
    plan->tail = &sheet->next;
    return 0;
}

static void webview_send_commit(struct webview_sheet *sheets)
{
    uint32_t count = 0;
    for (struct webview_sheet *s = sheets; s != NULL; s = s->next)
    {
        if (s->body.data != NULL && s->body.length > 0)
        {
            ++count;
        }
    }
    struct webview_commit_sheet_in *arr = count > 0 ? calloc(count, sizeof(*arr)) : NULL;
    if (count > 0 && arr == NULL)
    {
        webview_free_sheets(sheets);
        webview_clear_result(&g_pending_page);
        g_nav = (struct webview_navigation){0};
        webview_set_loading(0);
        snprintf(g_status, sizeof(g_status), "Not enough memory for this document.");
        webview_sync_address();
        return;
    }
    uint32_t idx = 0;
    for (struct webview_sheet *s = sheets; s != NULL; s = s->next)
    {
        if (s->body.data != NULL && s->body.length > 0)
        {
            arr[idx++] = (struct webview_commit_sheet_in){
                .sheet_index = s->sheet_index,
                .url = s->url,
                .data = (const uint8_t *)s->body.data,
                .data_length = s->body.length,
            };
        }
    }

    if (++g_page_id_counter == 0)
    {
        ++g_page_id_counter;
    }
    uint32_t next_page_id = g_page_id_counter;
    size_t payload_size = 0;
    uint8_t *payload = webview_ipc_encode_commit(next_page_id, arr, count, &payload_size);
    free(arr);
    webview_free_sheets(sheets);

    if (payload == NULL || !g_content_alive)
    {
        free(payload);
        webview_clear_result(&g_pending_page);
        g_nav = (struct webview_navigation){0};
        webview_set_loading(0);
        snprintf(g_status, sizeof(g_status), "Cannot commit this document.");
        webview_sync_address();
        return;
    }
    int w = webview_page_width();
    int h = webview_page_height();
    g_pending_page_id = next_page_id;
    g_nav.stage = WEBVIEW_NAV_COMMITTING;
    g_requested_width = w;
    g_requested_height = h;
    (void)webview_content_send(WEBVIEW_MSG_COMMIT, g_nav.id, (uint32_t)w, (uint32_t)h,
                               payload, payload_size, 1);
}

/* Send raw bytes to the content process for HTML parsing and stylesheet
 * discovery, keeping the candidate separate from the displayed page. */
static void webview_prepare_page(struct webview_result *result)
{
    uint32_t flags = 0;
    size_t payload_size = 0;
    uint8_t *payload;

    if (webview_ensure_content() != 0)
    {
        webview_clear_result(result);
        webview_content_fail("The content process could not be started.", 0);
        return;
    }
    if (result->plain)
    {
        flags |= WEBVIEW_PARSE_PLAIN;
    }
    else if (!g_nav.welcome && webview_script_allowed(result->location))
    {
        flags |= WEBVIEW_PARSE_SCRIPTING;
    }
    payload = webview_ipc_encode_parse(result->location,
        (const uint8_t *)result->body.data, result->body.length, &payload_size);
    if (payload == NULL)
    {
        webview_clear_result(result);
        g_nav = (struct webview_navigation){0};
        webview_set_loading(0);
        snprintf(g_status, sizeof(g_status), "Not enough memory for this document.");
        webview_sync_address();
        return;
    }
    webview_clear_result(&g_pending_page);
    g_pending_page = *result;
    result->body = (struct webview_bytes){0};
    /* Content process now owns the raw bytes; UI does not need a duplicate copy. */
    free(g_pending_page.body.data);
    g_pending_page.body = (struct webview_bytes){0};
    g_nav.stage = WEBVIEW_NAV_PARSING;
    (void)webview_content_send(WEBVIEW_MSG_PARSE, g_nav.id, flags, 0, payload, payload_size, 1);
}

static void webview_start_welcome(void)
{
    struct webview_result result = { .outcome = WEBVIEW_LOAD_PAGE };

    (void)webview_cancel_navigation();
    if (webview_append(&result.body, k_webview_welcome, sizeof(k_webview_welcome) - 1) != 0)
    {
        return;
    }
    webview_begin_navigation(0, -1);
    g_nav.welcome = 1;
    webview_prepare_page(&result);
}

static void webview_apply_frame(struct webview_frame *decoded, int is_commit)
{
    int prev_source = g_frame.raw != NULL ? g_frame.head.show_source : -1;
    int scroll = WEBVIEW_SCROLL->value;

    webview_frame_free(&g_frame);
    g_frame = *decoded;
    memset(decoded, 0, sizeof(*decoded));

    snprintf(g_title, sizeof(g_title), "%s", g_frame.title != NULL ? g_frame.title : "");
    if (g_frame.script_error != NULL)
    {
        snprintf(g_script_error, sizeof(g_script_error), "%s", g_frame.script_error);
    }
    else
    {
        g_script_error[0] = '\0';
    }
    g_total_height = g_frame.head.total_height;
    g_requested_width = g_frame.head.layout_width;
    g_requested_height = g_frame.head.layout_height;
    g_content_error_page = 0;

    WEBVIEW_SCROLL->range_max = webview_scroll_max();
    WEBVIEW_SCROLL->page = webview_page_height();
    if (is_commit || (prev_source >= 0 && prev_source != (int)g_frame.head.show_source))
    {
        WEBVIEW_SCROLL->value = 0;
    }
    else
    {
        if (scroll > WEBVIEW_SCROLL->range_max)
        {
            scroll = WEBVIEW_SCROLL->range_max;
        }
        WEBVIEW_SCROLL->value = scroll;
    }

    free(g_frame_pictures);
    g_frame_pictures = NULL;
    g_frame_picture_count = 0;
    if (!g_frame.head.show_source && !g_plain)
    {
        webview_attach_frame_images(1, is_commit);
    }
    webview_refresh_status();
    webview_update_title();
    webview_refresh_nav();
    sxngui_app_request_repaint(&g_app);
}

static void webview_handle_content_message(const struct webview_ipc_header *header, uint8_t *payload)
{
    if (header->seq > g_content_ack_seq)
    {
        g_content_ack_seq = header->seq;
        g_content_last_rx = sxn_clock_ns();
        if (g_content_ack_seq == g_content_seq)
        {
            g_content_wait_since = 0;
        }
        else
        {
            g_content_wait_since = g_content_last_rx;
        }
    }

    switch (header->type)
    {
    case WEBVIEW_MSG_PONG:
        free(payload);
        break;
    case WEBVIEW_MSG_SHEETS_NEEDED:
    {
        struct webview_sheets_needed_view view;

        if (g_nav.id == 0 || g_nav.stage != WEBVIEW_NAV_PARSING || header->id != g_nav.id)
        {
            free(payload);
            break;
        }
        if (header->arg0 != 0)
        {
            free(payload);
            webview_clear_result(&g_pending_page);
            g_nav = (struct webview_navigation){0};
            webview_set_loading(0);
            snprintf(g_status, sizeof(g_status), "Cannot prepare this document.");
            webview_sync_address();
            break;
        }
        if (webview_ipc_decode_sheets_needed(payload, header->payload_size, &view) != 0)
        {
            free(payload);
            webview_content_fail("The content process stopped unexpectedly.", 1);
            break;
        }
        struct webview_sheet_plan plan = { .base = g_pending_page.location };
        plan.tail = &plan.sheets;
        int plan_ok = 1;
        for (uint32_t i = 0; i < view.count; ++i)
        {
            const char *href = view.strings + view.hrefs[i].offset;
            if (webview_plan_sheet(&plan, i, href) != 0)
            {
                plan_ok = 0;
                break;
            }
        }
        free(payload);
        if (!plan_ok)
        {
            webview_free_sheets(plan.sheets);
            webview_clear_result(&g_pending_page);
            g_nav = (struct webview_navigation){0};
            webview_set_loading(0);
            snprintf(g_status, sizeof(g_status), "Cannot prepare this document.");
            webview_sync_address();
            break;
        }
        if (plan.remote && g_worker >= 0 && sxn_clock_ns() < g_nav.deadline)
        {
            g_nav.stage = WEBVIEW_NAV_FETCHING_SHEETS;
            webview_lock();
            g_request = (struct webview_request){
                .id = g_nav.id, .dns = g_dns_server, .sheets = plan.sheets, .deadline = g_nav.deadline,
            };
            g_request_ready = 1;
            webview_unlock();
            (void)sxn_event_set(g_work_event);
            snprintf(g_status, sizeof(g_status), "Loading stylesheets...");
            webview_set_loading(1);
            break;
        }
        webview_send_commit(plan.sheets);
        break;
    }
    case WEBVIEW_MSG_FRAME:
    {
        int is_commit = g_nav.id != 0 && g_nav.stage == WEBVIEW_NAV_COMMITTING &&
                        header->id == g_pending_page_id && g_pending_page_id != 0;
        int is_current = !is_commit && header->id == g_page_id && g_page_id != 0;

        if (!is_commit && !is_current)
        {
            free(payload);
            break;
        }
        if (header->arg0 != 0)
        {
            free(payload);
            if (is_commit)
            {
                webview_clear_result(&g_pending_page);
                g_pending_page_id = 0;
                g_nav = (struct webview_navigation){0};
                webview_set_loading(0);
                webview_sync_address();
            }
            snprintf(g_status, sizeof(g_status), "Cannot render this document.");
            sxngui_app_request_repaint(&g_app);
            break;
        }
        struct webview_frame decoded;
        if (webview_ipc_decode_frame(payload, header->payload_size, &decoded) != 0)
        {
            free(payload);
            webview_content_fail("The content process stopped unexpectedly.", 1);
            break;
        }
        /* `decoded` now owns `payload`. */
        if (is_commit)
        {
            struct webview_navigation nav = g_nav;
            int welcome = nav.welcome;

            g_nav = (struct webview_navigation){0};
            g_pending_page_id = 0;
            webview_set_loading(0);
            webview_drop_images();
            g_page_id = header->id;
            if (!welcome)
            {
                g_plain = g_pending_page.plain;
                memcpy(g_fetch_note, g_pending_page.note, sizeof(g_fetch_note));
                g_page_secure = g_pending_page.secure;
                memcpy(g_security, g_pending_page.security, sizeof(g_security));
                memcpy(g_path, g_pending_page.location, sizeof(g_path));
                g_has_file = 1;
                g_show_source = 0;
                if (nav.push)
                {
                    webview_history_push(g_path);
                }
                if (nav.hist_target >= 0)
                {
                    g_hist_index = nav.hist_target;
                }
            }
            webview_clear_result(&g_pending_page);
            webview_apply_frame(&decoded, 1);
            if (!welcome)
            {
                webview_sync_address();
            }
        }
        else
        {
            webview_apply_frame(&decoded, 0);
        }
        break;
    }
    case WEBVIEW_MSG_CLICK_RESULT:
    {
        struct webview_click_result_view view;

        if (header->id != g_page_id || g_page_id == 0)
        {
            free(payload);
            break;
        }
        if (webview_ipc_decode_click_result(payload, header->payload_size, &view) != 0)
        {
            free(payload);
            webview_content_fail("The content process stopped unexpectedly.", 1);
            break;
        }
        if (view.script_error != NULL)
        {
            if (strcmp(g_script_error, view.script_error) != 0)
            {
                snprintf(g_script_error, sizeof(g_script_error), "%s", view.script_error);
                webview_refresh_status();
                sxngui_app_request_repaint(&g_app);
            }
        }
        if (view.has_link && !view.cancelled && view.href != NULL && view.href[0] != '\0')
        {
            char target[WEBVIEW_PATH_CAPACITY];
            snprintf(target, sizeof(target), "%s", view.href);
            free(payload);
            (void)webview_open_location(target, 1, -1);
            break;
        }
        free(payload);
        break;
    }
    default:
        free(payload);
        break;
    }
}

static void webview_drain_content(void)
{
    struct webview_cio_event *events;

    webview_lock();
    events = g_cio_inbox;
    g_cio_inbox = NULL;
    g_cio_inbox_tail = &g_cio_inbox;
    webview_unlock();

    while (events != NULL)
    {
        struct webview_cio_event *ev = events;
        events = ev->next;
        ev->next = NULL;

        if (ev->gen != g_content_gen)
        {
            free(ev->payload);
            free(ev);
            continue;
        }
        if (ev->exited)
        {
            free(ev->payload);
            free(ev);
            if (g_content_alive)
            {
                webview_content_fail("The content process stopped unexpectedly.", 0);
            }
            continue;
        }
        uint8_t *payload = ev->payload;
        struct webview_ipc_header header = ev->header;
        free(ev);
        webview_handle_content_message(&header, payload);
    }
}

/* On the UI thread, after a worker or the content I/O thread woke the window. */
static void on_wake(struct sxngui_app *app)
{
    static struct webview_result result;
    struct webview_navigation nav;
    char progress[WEBVIEW_STATUS_CAPACITY];
    int percent = 0;
    int have_progress = 0;
    int have_result = 0;

    (void)app;
    webview_download_wake();
    webview_drain_content();
    webview_take_images();
    nav = g_nav;
    webview_lock();
    if (g_progress_id != 0 && g_progress_id == nav.id)
    {
        memcpy(progress, g_progress, sizeof(progress));
        percent = g_progress_percent;
        have_progress = 1;
    }
    g_progress_id = 0;
    if (g_result_ready)
    {
        g_result_ready = 0;
        if (nav.id != 0 && g_result.id == nav.id)
        {
            result = g_result;
            have_result = 1;
        }
        else
        {
            webview_clear_result(&g_result);
        }
        g_result = (struct webview_result){0};
    }
    webview_unlock();

    if (have_progress || have_result)
    {
        webview_status_takes_over();
    }
    if (!have_result)
    {
        if (have_progress)
        {
            memcpy(g_status, progress, sizeof(g_status));
            WEBVIEW_PROGRESS->value = percent;
        }
        return;
    }
    if (result.outcome == WEBVIEW_LOAD_PAGE)
    {
        webview_prepare_page(&result);
        return;
    }
    if (result.outcome == WEBVIEW_LOAD_STYLES)
    {
        if (g_nav.id != 0 && g_nav.stage == WEBVIEW_NAV_FETCHING_SHEETS && result.id == g_nav.id)
        {
            webview_send_commit(result.sheets);
            result.sheets = NULL;
        }
        else
        {
            webview_free_sheets(result.sheets);
            result.sheets = NULL;
        }
        return;
    }
    g_nav = (struct webview_navigation){0};
    webview_set_loading(0);
    switch (result.outcome)
    {
    case WEBVIEW_LOAD_FAILED:
        memcpy(g_status, result.message, sizeof(g_status));
        break;
    case WEBVIEW_LOAD_DOWNLOAD:
        /* A file: the page on screen stays, and Save As asks where. */
        if (webview_download_busy())
        {
            snprintf(g_status, sizeof(g_status), "A download is already running; %s was not saved.",
                result.file_name);
        }
        else if (webview_download_begin(result.location, result.file_name, &g_dns_server) != 0)
        {
            snprintf(g_status, sizeof(g_status), "Cannot ask where to save %s.", result.file_name);
        }
        else
        {
            snprintf(g_status, sizeof(g_status), "Saving %s...", result.file_name);
        }
        break;
    case WEBVIEW_LOAD_CANCELLED:
    default:
        snprintf(g_status, sizeof(g_status), "Stopped.");
        break;
    }
    /* The bar goes back to the page on screen, unless the person is typing
     * in it: a failure arriving in the background must not eat their text. */
    if (g_app.ui.focus_index != WEBVIEW_ADDR_INDEX)
    {
        webview_sync_address();
    }
    webview_refresh_nav();
}

/* Closing the window: the worker drops its load and ends. */
static void webview_stop_worker(void)
{
    if (g_worker < 0)
    {
        return;
    }
    webview_lock();
    g_worker_quit = 1;
    g_request_ready = 0;
    webview_free_sheets(g_request.sheets);
    g_request.sheets = NULL;
    (void)sxn_event_set(g_cancel_event);
    webview_unlock();
    (void)sxn_event_set(g_work_event);
    if (sxn_wait_one(g_worker, 2000) >= 0)
    {
        webview_clear_result(&g_result);
    }
}


/* ---- the page's pictures ------------------------------------------------------ */

/* Where an <img src> of the page points: an http(s) URL, or a local path
 * from a local page. A page loaded over https:// takes only https://
 * pictures, as it takes only https:// stylesheets. 0, or -1. */
static int webview_resolve_image(const char *src, char *out, size_t capacity)
{
    if (webview_resolve_against(g_path, src, out, capacity) != 0)
    {
        return -1;
    }
    if (webview_location_is_http(out))
    {
        return strncmp(g_path, "https://", 8) == 0 && strncmp(out, "https://", 8) != 0 ? -1 : 0;
    }
    if (webview_location_is_http(g_path))
    {
        return -1;
    }
    if (strncmp(out, "file://", 7) == 0)
    {
        memmove(out, out + 7, strlen(out + 7) + 1);
    }
    return out[0] == '/' && out[1] != '/' ? 0 : -1;
}

static struct webview_picture *webview_picture_for(const char *url)
{
    for (struct webview_picture *picture = g_pictures; picture != NULL; picture = picture->next)
    {
        if (strcmp(picture->url, url) == 0)
        {
            return picture;
        }
    }
    struct webview_picture *picture = calloc(1, sizeof(*picture));
    if (picture != NULL)
    {
        snprintf(picture->url, sizeof(picture->url), "%s", url);
        picture->state = WEBVIEW_IMG_LOADING;
        picture->next = g_pictures;
        g_pictures = picture;
    }
    return picture;
}

/* A local picture, read and decoded at once. */
static void webview_load_local_picture(struct webview_picture *picture)
{
    struct webview_bytes bytes = {0};
    struct webview_decoded decoded = {0};

    picture->state = WEBVIEW_IMG_FAILED;
    if (webview_read_file(picture->url, &bytes) == NULL && bytes.length <= WEBVIEW_IMAGE_FILE_MAX &&
        webview_decode_image((const unsigned char *)bytes.data, bytes.length, &decoded) == 0)
    {
        webview_picture_take(picture, &decoded);
    }
    free(bytes.data);
}

/* Binds g_frame's image slots to g_pictures, loads local pictures immediately,
 * queues remote pictures to the picture threads, and reports any newly known
 * image states to the content process for re-layout. */
static void webview_attach_frame_images(int load, int initial_commit)
{
    struct webview_image_job *jobs = NULL;
    struct webview_image_job **tail = &jobs;
    struct webview_ipc_image_update *updates = NULL;
    uint32_t update_count = 0;
    uint32_t count = g_frame.raw != NULL ? g_frame.head.image_count : 0;

    if (count == 0)
    {
        return;
    }
    if (g_frame_pictures == NULL || g_frame_picture_count != count)
    {
        free(g_frame_pictures);
        g_frame_pictures = calloc(count, sizeof(*g_frame_pictures));
        g_frame_picture_count = g_frame_pictures != NULL ? count : 0;
        if (g_frame_pictures == NULL)
        {
            return;
        }
    }
    updates = calloc(count, sizeof(*updates));
    for (uint32_t i = 0; i < count; ++i)
    {
        const char *src = g_frame.strings + g_frame.images[i].offset;
        struct webview_picture *picture = g_frame_pictures[i];
        char url[SXNHTTP_URL_CAP];

        if (picture == NULL)
        {
            if (src[0] == '\0' || webview_resolve_image(src, url, sizeof(url)) != 0 ||
                (picture = webview_picture_for(url)) == NULL)
            {
                if (initial_commit && updates != NULL)
                {
                    updates[update_count++] = (struct webview_ipc_image_update){
                        .index = i, .state = WEBVIEW_IMG_FAILED, .width = 0, .height = 0,
                    };
                }
                continue;
            }
            g_frame_pictures[i] = picture;
        }
        if (load && picture->state == WEBVIEW_IMG_LOADING && !picture->requested)
        {
            if (!webview_location_is_http(picture->url))
            {
                webview_load_local_picture(picture);
            }
            else if (g_picture_thread_count == 0)
            {
                picture->state = WEBVIEW_IMG_FAILED;
            }
            else
            {
                struct webview_image_job *job = calloc(1, sizeof(*job));

                if (job == NULL)
                {
                    picture->state = WEBVIEW_IMG_FAILED;
                }
                else
                {
                    job->page = g_page_id;
                    job->dns = g_dns_server;
                    snprintf(job->url, sizeof(job->url), "%s", picture->url);
                    *tail = job;
                    tail = &job->next;
                    picture->requested = 1;
                }
            }
        }
        if (picture->state != WEBVIEW_IMG_LOADING &&
            (picture->sent_page_id != g_page_id || picture->sent_state != picture->state))
        {
            if (updates != NULL)
            {
                updates[update_count++] = (struct webview_ipc_image_update){
                    .index = i, .state = picture->state, .width = picture->width, .height = picture->height,
                };
            }
        }
    }
    if (update_count > 0 && g_content_alive)
    {
        for (uint32_t i = 0; i < count; ++i)
        {
            struct webview_picture *p = g_frame_pictures[i];
            if (p != NULL && p->state != WEBVIEW_IMG_LOADING)
            {
                p->sent_page_id = g_page_id;
                p->sent_state = p->state;
            }
        }
        size_t payload_size = 0;
        uint8_t *payload = webview_ipc_encode_image_updates(updates, update_count, &payload_size);
        if (payload != NULL)
        {
            (void)webview_content_send(WEBVIEW_MSG_IMAGE_UPDATE, g_page_id, 0, 0,
                                       payload, payload_size, 1);
        }
    }
    free(updates);
    if (jobs != NULL)
    {
        webview_lock();
        *g_images_tail = jobs;
        g_images_tail = tail;
        webview_unlock();
        (void)sxn_event_set(g_picture_event);
        webview_refresh_commands();
    }
}

/* A new page: the last one's pictures go, and the picture threads stop
 * fetching them. */
static void webview_drop_images(void)
{
    free(g_frame_pictures);
    g_frame_pictures = NULL;
    g_frame_picture_count = 0;
    webview_free_pictures();
    webview_lock();
    webview_cancel_pictures_locked();
    webview_unlock();
}

/* Some picture of the page is still on its way: Stop stops it. */
static int webview_pictures_pending(void)
{
    for (const struct webview_picture *picture = g_pictures; picture != NULL; picture = picture->next)
    {
        if (picture->requested)
        {
            return 1;
        }
    }
    return 0;
}

/* The pictures still loading fail, and the picture threads stop fetching
 * them. 1 if there were any. */
static int webview_stop_images(void)
{
    int any = 0;

    for (struct webview_picture *picture = g_pictures; picture != NULL; picture = picture->next)
    {
        if (picture->requested)
        {
            picture->requested = 0;
            picture->state = WEBVIEW_IMG_FAILED;
            any = 1;
        }
    }
    if (!any)
    {
        return 0;
    }
    webview_lock();
    webview_cancel_pictures_locked();
    webview_unlock();
    webview_attach_frame_images(0, 0);
    sxngui_app_request_repaint(&g_app);
    webview_refresh_commands();
    return 1;
}

/* On the UI thread: the pictures the picture threads have finished. Sends
 * IMAGE_UPDATE to the content process so the page is laid out again in place. */
static void webview_take_images(void)
{
    struct webview_image_job *done;
    int changed = 0;

    webview_lock();
    done = g_images_done;
    g_images_done = NULL;
    webview_unlock();
    while (done != NULL)
    {
        struct webview_image_job *job = done;

        done = job->next;
        job->next = NULL;
        if (job->page == g_page_id)
        {
            for (struct webview_picture *picture = g_pictures; picture != NULL; picture = picture->next)
            {
                if (picture->requested && strcmp(picture->url, job->url) == 0)
                {
                    picture->requested = 0;
                    if (job->ok)
                    {
                        webview_picture_take(picture, &job->decoded);
                        job->decoded.pixels = NULL;
                    }
                    else
                    {
                        picture->state = WEBVIEW_IMG_FAILED;
                    }
                    changed = 1;
                    break;
                }
            }
        }
        webview_free_jobs(job);
    }
    if (changed && g_frame.raw != NULL && !g_show_source && !g_plain)
    {
        webview_attach_frame_images(0, 0);
        sxngui_app_request_repaint(&g_app);
    }
    if (changed)
    {
        webview_refresh_commands();
    }
}

/* The single front door for every navigation: address bar, links, history,
 * dialogs, argv. Resolves `location` against the current page. A local file
 * is read here and sent to the content process; an http:// URL goes to the
 * network worker and then to the content process. Either way, on success the
 * page is recorded in history (`push`), or history moves to `hist_target`
 * (>= 0), and any load still in flight is dropped. */
static int webview_open_location(const char *location, int push, int hist_target)
{
    char target[WEBVIEW_PATH_CAPACITY];
    int resolved;

    webview_status_takes_over();
    if (location == 0 || location[0] == '\0')
    {
        return -1;
    }
    if (strncmp(location, "dns://", 6) == 0)
    {
        /* A resolver setting stays out of navigation history. */
        struct sxn_ipv4_endpoint server;

        if (strcmp(location + 6, "auto") == 0)
        {
            g_dns_server = (struct sxn_ipv4_endpoint){0};
            snprintf(g_status, sizeof(g_status), "Using system DNS.");
        }
        else if (sxndns_parse_server(location + 6, &server) == 0)
        {
            g_dns_server = server;
            snprintf(g_status, sizeof(g_status), "Resolver: %s.", location + 6);
        }
        else
        {
            snprintf(g_status, sizeof(g_status), "Bad resolver, keeping the old one.");
        }
        webview_sync_address();
        webview_refresh_nav();
        return 0;
    }
    (void)webview_cancel_navigation();
    if (strstr(location, "://") != 0)
    {
        snprintf(target, sizeof(target), "%s", location);
    }
    else
    {
        resolved = webview_resolve_against(g_has_file ? g_path : "/", location,
            target, sizeof(target));
        if (resolved == -1)
        {
            snprintf(g_status, sizeof(g_status), "That kind of link is not supported.");
            webview_sync_address();
            return -1;
        }
        if (resolved == -2)
        {
            snprintf(g_status, sizeof(g_status), "That address is too long.");
            webview_sync_address();
            return -1;
        }
    }
    if (webview_location_is_http(target))
    {
        webview_start_remote(target, push, hist_target);
        return 0;
    }
    if (strncmp(target, "file://", 7) != 0 && strstr(target, "://") != 0)
    {
        snprintf(g_status, sizeof(g_status), "Only http and file work so far.");
        webview_sync_address();
        webview_refresh_nav();
        return -1;
    }
    struct webview_result result = { .outcome = WEBVIEW_LOAD_PAGE };
    const char *path = strncmp(target, "file://", 7) == 0 ? target + 7 : target;
    const char *error = webview_read_file(path, &result.body);
    if (error != NULL)
    {
        snprintf(g_status, sizeof(g_status), "%s", error);
        webview_sync_address();
        webview_refresh_nav();
        return -1;
    }
    snprintf(result.location, sizeof(result.location), "%s", path);
    webview_begin_navigation(push, hist_target);
    webview_prepare_page(&result);
    return 0;
}

static void webview_reload_page(void)
{
    if (g_has_file)
    {
        (void)webview_open_location(g_path, 0, -1);
    }
    else
    {
        webview_show_welcome();
    }
}

static void webview_toggle_source(void)
{
    struct webview_ipc_mode_req *req;

    if (!g_has_file || g_content_error_page || !g_content_alive)
    {
        snprintf(g_status, sizeof(g_status), "Nothing to show yet.");
        return;
    }
    g_show_source = !g_show_source;
    req = malloc(sizeof(*req));
    if (req == NULL)
    {
        return;
    }
    req->width = webview_page_width();
    req->height = webview_page_height();
    req->show_source = g_show_source ? 1u : 0u;
    (void)webview_content_send(WEBVIEW_MSG_SET_MODE, g_page_id, 0, 0,
                               (uint8_t *)req, sizeof(*req), 1);
}

static void webview_refresh_nav(void)
{
    webview_refresh_commands();
    if (g_hist_index > 0)
    {
        WEBVIEW_BACK->flags &= ~(uint32_t)SXGUI_FLAG_DISABLED;
    }
    else
    {
        WEBVIEW_BACK->flags |= SXGUI_FLAG_DISABLED;
    }
    if (g_hist_index >= 0 && g_hist_index + 1 < g_hist_count)
    {
        WEBVIEW_FWD->flags &= ~(uint32_t)SXGUI_FLAG_DISABLED;
    }
    else
    {
        WEBVIEW_FWD->flags |= SXGUI_FLAG_DISABLED;
    }
}

static void webview_sync_address(void)
{
    snprintf(g_address, sizeof(g_address), "%s", g_has_file ? g_path : "");
    WEBVIEW_ADDR->caret = (int)strlen(g_address);
    WEBVIEW_ADDR->scroll = 0;
}

static void webview_history_push(const char *path)
{
    if (g_hist_index >= 0 && g_hist_count > 0 &&
        strcmp(g_history[g_hist_index], path) == 0)
    {
        /* Same page (Go on the current address, Reload): no duplicate. */
        return;
    }
    if (g_hist_index + 1 < g_hist_count)
    {
        g_hist_count = g_hist_index + 1;
    }
    if (g_hist_count >= WEBVIEW_HISTORY_MAX)
    {
        memmove(&g_history[0][0], &g_history[1][0],
            (size_t)(WEBVIEW_HISTORY_MAX - 1) * WEBVIEW_PATH_CAPACITY);
        g_hist_count = WEBVIEW_HISTORY_MAX - 1;
        g_hist_index = g_hist_count - 1;
    }
    snprintf(g_history[g_hist_count], WEBVIEW_PATH_CAPACITY, "%s", path);
    g_hist_index = g_hist_count;
    g_hist_count += 1;
}

static void webview_history_go(int delta)
{
    int target = g_hist_index + delta;

    if (g_hist_count == 0)
    {
        return;
    }
    if (target < 0)
    {
        target = 0;
    }
    if (target > g_hist_count - 1)
    {
        target = g_hist_count - 1;
    }
    if (target == g_hist_index)
    {
        return;
    }
    /* The history moves to `target` only once that page is on screen. */
    (void)webview_open_location(g_history[target], 0, target);
    webview_refresh_nav();
}

/* The address bar takes anything open_location understands: file paths,
 * file:// URLs, http(s):// URLs, dns:// and local diagnostic about:crash /
 * about:hang. Trims the edges; an empty bar reverts. */
static void webview_navigate(const char *address, int push)
{
    const char *cursor = address;
    const char *end;
    char trimmed[WEBVIEW_PATH_CAPACITY];
    size_t length = 0;

    if (cursor == 0)
    {
        return;
    }
    while (*cursor == ' ' || *cursor == '\t')
    {
        cursor += 1;
    }
    end = cursor + strlen(cursor);
    while (end > cursor && (end[-1] == ' ' || end[-1] == '\t'))
    {
        end -= 1;
    }
    while (cursor < end && length + 1 < sizeof(trimmed))
    {
        trimmed[length++] = *cursor;
        cursor += 1;
    }
    trimmed[length] = '\0';
    if (trimmed[0] == '\0')
    {
        webview_sync_address();
        return;
    }
    /* Local-only diagnostics for E8 crash/hang isolation; never reachable
     * from remote links or redirects. Stay out of navigation history. */
    if (strcmp(trimmed, "about:crash") == 0)
    {
        webview_sync_address();
        if (webview_ensure_content() == 0)
        {
            (void)webview_content_send(WEBVIEW_MSG_TEST_CRASH, g_page_id, 0, 0, NULL, 0, 1);
        }
        return;
    }
    if (strcmp(trimmed, "about:hang") == 0)
    {
        webview_sync_address();
        if (webview_ensure_content() == 0)
        {
            (void)webview_content_send(WEBVIEW_MSG_TEST_HANG, g_page_id, 0, 0, NULL, 0, 0);
            (void)webview_content_send(WEBVIEW_MSG_PING, g_page_id, 0, 0, NULL, 0, 1);
        }
        return;
    }
    (void)webview_open_location(trimmed, push, -1);
}

/* ---- layout and painting ----------------------------------------------------
 *
 * The engine lays the page out (docs/desktop/WEBVIEWER_ENGINE.md) at the
 * width of the page's area, again only when that width changes, so a resize
 * reflows. Painting walks the blocks for their backgrounds and borders, then
 * the line fragments for inline boxes, text and markers, skipping what lies
 * outside the visible area.
 */

static int webview_page_width(void)
{
    int width = g_view.width - SXGUI_BORDER_SUNKEN * 2 - SXGUI_SCROLLBAR_THICKNESS - SXGUI_GAP;

    return width >= 40 ? width : 40;
}

static int webview_page_height(void)
{
    int height = g_view.height - 2 * SXGUI_BORDER_SUNKEN;

    return height > 0 ? height : 1;
}

static int webview_scroll_max(void)
{
    int max = g_total_height - webview_page_height();

    if (g_content_error_page)
    {
        return 0;
    }
    /* overflow: hidden on the viewport: the page does not scroll (CSS 2.1
     * 11.1.1). */
    if (g_frame.raw != NULL && g_frame.head.viewport_hidden)
    {
        return 0;
    }

    return max > 0 ? max : 0;
}

static void webview_set_scroll(int value)
{
    int max = webview_scroll_max();

    if (value < 0)
    {
        value = 0;
    }
    if (value > max)
    {
        value = max;
    }
    if (value != WEBVIEW_SCROLL->value)
    {
        WEBVIEW_SCROLL->value = value;
        sxngui_app_request_repaint(&g_app);
    }
}

/* The canvas behind everything: already resolved by the content process. */
static uint32_t webview_canvas(void)
{
    if (g_content_error_page)
    {
        return SXGUI_COLOR_FIELD;
    }
    return g_frame.raw != NULL ? g_frame.head.canvas_color : SXGUI_COLOR_FIELD;
}

/* One side of a border as a band, dashed or dotted when its style says. */
static void webview_border_band(struct sx_painter *painter, struct sx_rect band, uint8_t style,
    int horizontal, uint32_t color)
{
    int length = horizontal ? band.width : band.height;
    int thickness = horizontal ? band.height : band.width;
    int on = style == WEBVIEW_BORDER_DOTTED ? thickness : thickness * 3;

    if (style != WEBVIEW_BORDER_DOTTED && style != WEBVIEW_BORDER_DASHED)
    {
        if (style == WEBVIEW_BORDER_DOUBLE && thickness >= 3)
        {
            int line = (thickness + 1) / 3;

            sx_painter_fill_rect(painter, horizontal
                ? sx_rect_make(band.x, band.y, band.width, line) : sx_rect_make(band.x, band.y, line, band.height),
                color);
            sx_painter_fill_rect(painter, horizontal
                ? sx_rect_make(band.x, band.y + thickness - line, band.width, line)
                : sx_rect_make(band.x + thickness - line, band.y, line, band.height), color);
            return;
        }
        sx_painter_fill_rect(painter, band, color);
        return;
    }
    if (on < 1)
    {
        on = 1;
    }
    for (int offset = 0; offset < length; offset += on * 2)
    {
        int piece = offset + on <= length ? on : length - offset;

        sx_painter_fill_rect(painter, horizontal
            ? sx_rect_make(band.x + offset, band.y, piece, band.height)
            : sx_rect_make(band.x, band.y + offset, band.width, piece), color);
    }
}

static int webview_unmap_face(uint8_t face)
{
    if (face == WEBVIEW_FACE_MONO)
    {
        return SX_FONT_MONO;
    }
    if (face == WEBVIEW_FACE_TITLE)
    {
        return SX_FONT_UI_TITLE;
    }
    return SX_FONT_UI;
}

static void webview_paint_image_op(struct sx_painter *painter, const struct webview_paint_op *op,
    int x, int y)
{
    struct sx_rect content = sx_rect_make(x, y, op->width, op->height);
    const struct webview_picture *picture = g_frame_pictures != NULL && op->aux >= 0 &&
        (uint32_t)op->aux < g_frame_picture_count ? g_frame_pictures[op->aux] : NULL;

    if (content.width <= 0 || content.height <= 0)
    {
        return;
    }
    if (picture != NULL && picture->state == WEBVIEW_IMG_READY)
    {
        const struct sx_bitmap *bitmap = &picture->bitmap;
        int same = content.width == (int)bitmap->info.width && content.height == (int)bitmap->info.height;

        sx_painter_draw_scaled_bitmap(painter, bitmap, content,
            sx_rect_make(0, 0, (int)bitmap->info.width, (int)bitmap->info.height),
            same ? SX_SCALE_NEAREST : SX_SCALE_BILINEAR);
        return;
    }
    if (op->b != 0 && content.width > 2 && content.height > 2)
    {
        /* Broken: a sunken frame, as browsers draw one. */
        sx_painter_hline(painter, content.x, content.y, content.width, 0x808080);
        sx_painter_vline(painter, content.x, content.y, content.height, 0x808080);
        sx_painter_hline(painter, content.x, content.y + content.height - 1, content.width, 0xc0c0c0);
        sx_painter_vline(painter, content.x + content.width - 1, content.y, content.height, 0xc0c0c0);
    }
}

static void webview_paint_error_page(struct sx_painter *painter, struct sx_rect interior)
{
    int x = interior.x + 24;
    int y = interior.y + 24;
    int title_h;
    int body_h;
    int btn_w = 88;
    int btn_h = 24;
    const char *label = "Reload";
    int label_w;

    (void)sx_painter_set_font(painter, SX_FONT_UI_TITLE);
    title_h = sx_painter_text_height(painter);
    sx_painter_draw_text(painter, x, y, "This page could not be displayed", SXGUI_COLOR_TEXT);
    sx_painter_draw_text(painter, x + 1, y, "This page could not be displayed", SXGUI_COLOR_TEXT);
    y += title_h + 12;

    (void)sx_painter_set_font(painter, SX_FONT_UI);
    body_h = sx_painter_text_height(painter);
    sx_painter_draw_text(painter, x, y,
        g_content_error_msg[0] != '\0' ? g_content_error_msg : "The content process stopped unexpectedly.",
        SXGUI_COLOR_TEXT);
    y += body_h + 8;
    sx_painter_draw_text(painter, x, y, "Click Reload or press F5 to try again.", SXGUI_COLOR_TEXT);
    y += body_h + 16;

    g_error_reload_rect = sx_rect_make(x, y, btn_w, btn_h);
    sx_painter_fill_rect(painter, g_error_reload_rect, SXGUI_COLOR_FACE);
    sxgui_draw_raised_edge(painter, g_error_reload_rect);
    label_w = sx_painter_text_width(painter, label);
    sx_painter_draw_text(painter,
        g_error_reload_rect.x + (btn_w - label_w) / 2,
        g_error_reload_rect.y + (btn_h - body_h) / 2,
        label, SXGUI_COLOR_TEXT);
}

static void on_paint(struct sxngui_app *app)
{
    struct sx_painter *painter = &app->ui.painter;
    struct sx_rect interior;
    int top;
    int bottom;

    if (g_page_secure && g_has_file && !g_content_error_page)
    {
        const struct sx_rect zone = WEBVIEW_ZONE->rect;

        sx_painter_blit_bitmap(painter, &g_lock, zone.x + (zone.width - WEBVIEW_LOCK_SIZE) / 2,
            zone.y + (zone.height - WEBVIEW_LOCK_SIZE) / 2);
    }
    sxgui_draw_sunken_edge(painter, g_view);
    interior = sx_rect_make(g_view.x + SXGUI_BORDER_SUNKEN, g_view.y + SXGUI_BORDER_SUNKEN,
        g_view.width - SXGUI_BORDER_SUNKEN * 2, g_view.height - SXGUI_BORDER_SUNKEN * 2);
    /* The page keeps the scrollbar strip clear on the right. */
    interior.width -= SXGUI_SCROLLBAR_THICKNESS + SXGUI_GAP;
    if (interior.width < 40)
    {
        interior.width = 40;
    }
    if (!g_content_error_page && g_content_alive && g_frame.raw != NULL && g_page_id != 0 &&
        (interior.width != g_requested_width || webview_page_height() != g_requested_height))
    {
        g_requested_width = interior.width;
        g_requested_height = webview_page_height();
        (void)webview_content_send(WEBVIEW_MSG_RESIZE, g_page_id,
            (uint32_t)g_requested_width, (uint32_t)g_requested_height, NULL, 0, 1);
    }
    sx_painter_fill_rect(painter, sx_rect_make(interior.x, interior.y,
        g_view.width - SXGUI_BORDER_SUNKEN * 2, interior.height), webview_canvas());
    g_page_area = interior;
    g_page_x = interior.x;
    if (!sx_painter_push_clip(painter, interior))
    {
        return;
    }
    if (g_content_error_page)
    {
        webview_paint_error_page(painter, interior);
        (void)sx_painter_set_font(painter, SX_FONT_UI);
        sx_painter_pop_clip(painter);
        return;
    }
    g_error_reload_rect = sx_rect_make(0, 0, 0, 0);
    if (g_frame.raw == NULL)
    {
        sx_painter_pop_clip(painter);
        return;
    }
    top = interior.y;
    bottom = interior.y + interior.height;
    /* Paint the content process's display list in CSS 2.1 Appendix E order. */
    for (uint32_t i = 0; i < g_frame.head.op_count; ++i)
    {
        const struct webview_paint_op *op = &g_frame.ops[i];
        int base_y = (op->flags & WEBVIEW_OP_FIXED) != 0 ? interior.y : interior.y - WEBVIEW_SCROLL->value;
        int x = g_page_x + op->x;
        int y = base_y + op->y;
        int margin = op->kind == WEBVIEW_OP_TEXT ? 2 : 0;

        if (y - margin >= bottom || y + op->height + margin <= top)
        {
            continue;
        }
        if ((op->flags & WEBVIEW_OP_CLIPPED) != 0 &&
            !sx_painter_push_clip(painter, sx_rect_make(g_page_x + op->clip_x,
                base_y + op->clip_y, op->clip_w, op->clip_h)))
        {
            continue;
        }
        switch (op->kind)
        {
        case WEBVIEW_OP_FILL_RECT:
            sx_painter_fill_rect(painter, sx_rect_make(x, y, op->width, op->height), op->color);
            break;
        case WEBVIEW_OP_BORDER_BAND:
            webview_border_band(painter, sx_rect_make(x, y, op->width, op->height),
                op->a, op->b != 0, op->color);
            break;
        case WEBVIEW_OP_TEXT:
        {
            const char *text = g_frame.strings + op->str_offset;
            int baseline = base_y + op->aux;
            int ascent = baseline - y;

            (void)sx_painter_set_font(painter, webview_unmap_face(op->a));
            sx_painter_draw_text(painter, x, y, text, op->color);
            if (op->b != 0)
            {
                sx_painter_draw_text(painter, x + 1, y, text, op->color);
            }
            if ((op->c & WEBVIEW_DECOR_UNDERLINE) != 0)
            {
                sx_painter_hline(painter, x, baseline + 1, op->width, op->color);
            }
            if ((op->c & WEBVIEW_DECOR_OVERLINE) != 0)
            {
                sx_painter_hline(painter, x, y, op->width, op->color);
            }
            if ((op->c & WEBVIEW_DECOR_LINE_THROUGH) != 0)
            {
                sx_painter_hline(painter, x, baseline - ascent / 3, op->width, op->color);
            }
            break;
        }
        case WEBVIEW_OP_MARKER_SHAPE:
        {
            struct sx_rect shape = sx_rect_make(x, y, op->width, op->height);

            if (op->a == WEBVIEW_MARKER_SQUARE)
            {
                sx_painter_fill_rect(painter, shape, op->color);
            }
            else if (op->a == WEBVIEW_MARKER_CIRCLE)
            {
                sx_painter_draw_ellipse(painter, shape, op->color);
            }
            else
            {
                sx_painter_fill_ellipse(painter, shape, op->color);
            }
            break;
        }
        case WEBVIEW_OP_IMAGE:
            webview_paint_image_op(painter, op, x, y);
            break;
        default:
            break;
        }
        if ((op->flags & WEBVIEW_OP_CLIPPED) != 0)
        {
            sx_painter_pop_clip(painter);
        }
    }
    (void)sx_painter_set_font(painter, SX_FONT_UI);
    sx_painter_pop_clip(painter);
}

/* ---- layout ----------------------------------------------------------------- */

/* Toolbar order, separators included: the history, the page, the document. */
static struct sxgui_widget *const k_toolbar_order[] = {
    WEBVIEW_BACK, WEBVIEW_FWD, WEBVIEW_SEP_NAV, WEBVIEW_STOP, WEBVIEW_REFRESH, WEBVIEW_HOME,
    WEBVIEW_SEP_PAGE, WEBVIEW_OPEN, WEBVIEW_SOURCE,
};

/* Bands under the menu, each ruled off by an etched line as in the Explorer
 * (and Files): the toolbar, the address bar, the page, the status bar with
 * its progress pane. */
static void webview_layout(struct sxngui_app *app)
{
    int width = (int)app->info.width;
    int height = (int)app->info.height;
    int toolbar_height = sxgui_toolbar_height();
    int button_width = sxgui_toolbar_button_width("Forward");
    int label_width = gfx_text_width("Address") + SXGUI_GAP;
    int y = sxgui_menubar_height();
    int x = SXGUI_MARGIN;
    int go_x = width - SXGUI_MARGIN - WEBVIEW_GO_WIDTH;
    int field_x = SXGUI_MARGIN + label_width;
    int top;
    int status_y = height - SXGUI_MARGIN - SXGUI_STATUS_HEIGHT;
    int content_width = width - SXGUI_MARGIN * 2;
    int view_height;

    WEBVIEW_RULE_MENU->rect = sx_rect_make(0, y, width, WEBVIEW_RULE_HEIGHT);
    y += WEBVIEW_RULE_HEIGHT;
    /* Buttons that do not fit a narrow window are hidden, not squeezed. */
    for (size_t index = 0; index < sizeof(k_toolbar_order) / sizeof(k_toolbar_order[0]); ++index)
    {
        struct sxgui_widget *widget = k_toolbar_order[index];
        int item_width = widget->kind == SXGUI_BUTTON ? button_width : WEBVIEW_SEPARATOR_WIDTH;

        widget->rect = widget->kind == SXGUI_BUTTON
            ? sx_rect_make(x, y, item_width, toolbar_height)
            : sx_rect_make(x + 3, y + 3, 2, toolbar_height - 6);
        if (x + item_width <= width - SXGUI_MARGIN)
        {
            widget->flags |= SXGUI_FLAG_VISIBLE;
        }
        else
        {
            widget->flags &= ~(uint32_t)SXGUI_FLAG_VISIBLE;
        }
        x += item_width;
    }
    y += toolbar_height;
    WEBVIEW_RULE_TOOLBAR->rect = sx_rect_make(0, y, width, WEBVIEW_RULE_HEIGHT);
    y += WEBVIEW_RULE_HEIGHT;

    if (go_x < field_x + 60)
    {
        go_x = field_x + 60;
    }
    WEBVIEW_ADDR_LABEL->rect = sx_rect_make(SXGUI_MARGIN, y, label_width, SXGUI_FIELD_HEIGHT);
    WEBVIEW_ADDR->rect = sx_rect_make(field_x, y, go_x - SXGUI_GAP - field_x, SXGUI_FIELD_HEIGHT);
    WEBVIEW_GO->rect = sx_rect_make(go_x, y, WEBVIEW_GO_WIDTH, SXGUI_FIELD_HEIGHT);
    top = y + SXGUI_FIELD_HEIGHT + SXGUI_GAP;
    view_height = status_y - SXGUI_GAP - top;

    if (view_height < 60)
    {
        view_height = 60;
    }
    if (content_width < 120)
    {
        content_width = 120;
    }
    g_view = sx_rect_make(SXGUI_MARGIN, top, content_width, view_height);
    WEBVIEW_SCROLL->rect = sx_rect_make(g_view.x + g_view.width - SXGUI_SCROLLBAR_THICKNESS,
        g_view.y, SXGUI_SCROLLBAR_THICKNESS, g_view.height);
    WEBVIEW_STATUS->rect = sx_rect_make(SXGUI_MARGIN, status_y,
        content_width - WEBVIEW_PROGRESS_WIDTH - WEBVIEW_ZONE_WIDTH - SXGUI_GAP, SXGUI_STATUS_HEIGHT);
    WEBVIEW_ZONE->rect = sx_rect_make(SXGUI_MARGIN + content_width - WEBVIEW_PROGRESS_WIDTH - WEBVIEW_ZONE_WIDTH -
            SXGUI_GAP / 2,
        status_y, WEBVIEW_ZONE_WIDTH, SXGUI_STATUS_HEIGHT);
    WEBVIEW_PROGRESS->rect = sx_rect_make(SXGUI_MARGIN + content_width - WEBVIEW_PROGRESS_WIDTH,
        status_y, WEBVIEW_PROGRESS_WIDTH, SXGUI_STATUS_HEIGHT);
}

static void on_resize(struct sxngui_app *app)
{
    webview_layout(app);
    g_requested_width = -1;
}

static void on_settings(struct sxngui_app *app, uint32_t changed)
{
    (void)app;
    if ((changed & SAVANXP_WM_SETTINGS_FONTS) != 0 && g_content_alive)
    {
        g_requested_width = webview_page_width();
        g_requested_height = webview_page_height();
        (void)webview_content_send(WEBVIEW_MSG_RELOAD_FONTS, g_page_id,
            (uint32_t)g_requested_width, (uint32_t)g_requested_height, NULL, 0, 1);
    }
}

/* ---- interaction -------------------------------------------------------------- */

static void on_scroll_changed(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sxngui_app_request_repaint(&g_app);
}

static void on_menu_command(int id, void *user);
static void webview_favorites_change(int add);
static void webview_favorites_open(int index);

static void on_back(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    webview_history_go(-1);
}

static void on_forward(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    webview_history_go(1);
}

static void on_toolbar(struct sxgui_widget *widget, void *user)
{
    (void)user;
    if (widget == WEBVIEW_STOP)
    {
        webview_stop();
    }
    else if (widget == WEBVIEW_REFRESH)
    {
        on_menu_command(WEBVIEW_MENU_RELOAD, 0);
    }
    else if (widget == WEBVIEW_HOME)
    {
        on_menu_command(WEBVIEW_MENU_HOME, 0);
    }
    else if (widget == WEBVIEW_OPEN)
    {
        on_menu_command(WEBVIEW_MENU_OPEN, 0);
    }
    else if (widget == WEBVIEW_SOURCE)
    {
        on_menu_command(WEBVIEW_MENU_SOURCE, 0);
    }
}

static void on_go(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    webview_navigate(g_address, 1);
    sxgui_focus(&g_app.ui, -1);
}

static void webview_open_dialog(void)
{
    snprintf(g_open_path, sizeof(g_open_path), "%s", g_path);
    g_open_widgets[1].caret = (int)strlen(g_open_path);
    sxgui_dialog_begin(&g_app.ui, &g_open_dialog, WEBVIEW_OPEN_WIDTH, WEBVIEW_OPEN_HEIGHT);
}

static void on_open_accept(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sxgui_dialog_end(&g_app.ui, 1);
    if (g_open_path[0] == '\0')
    {
        return;
    }
    (void)webview_navigate(g_open_path, 1);
}

static void on_open_cancel(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sxgui_dialog_end(&g_app.ui, 0);
}

static void on_about_ok(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sxgui_dialog_end(&g_app.ui, 1);
}

static void webview_change_script_trust(bool allow)
{
    char origin[WEBVIEW_ORIGIN_CAP];

    if (g_nav.id != 0 || !webview_origin(g_path, origin))
    {
        return;
    }
    size_t i = webview_script_origin_index(origin);
    if (!allow && i == g_blocked_script_origin_count)
    {
        if (i == WEBVIEW_SCRIPT_ORIGINS)
        {
            snprintf(g_status, sizeof(g_status), "This window's scripting blocklist is full.");
            return;
        }
        snprintf(g_blocked_script_origins[i], sizeof(g_blocked_script_origins[i]), "%s", origin);
        ++g_blocked_script_origin_count;
    }
    else if (allow && i < g_blocked_script_origin_count)
    {
        --g_blocked_script_origin_count;
        if (i != g_blocked_script_origin_count)
        {
            memcpy(g_blocked_script_origins[i],
                g_blocked_script_origins[g_blocked_script_origin_count],
                sizeof(g_blocked_script_origins[i]));
        }
    }
    else
    {
        return;
    }
    (void)webview_open_location(g_path, 0, -1);
}

static void on_menu_command(int id, void *user)
{
    (void)user;
    switch (id)
    {
    case WEBVIEW_MENU_OPEN:
        webview_open_dialog();
        break;
    case WEBVIEW_MENU_RELOAD:
        if (g_has_file || g_content_error_page)
        {
            webview_reload_page();
        }
        break;
    case WEBVIEW_MENU_BACK:
        webview_history_go(-1);
        break;
    case WEBVIEW_MENU_FORWARD:
        webview_history_go(1);
        break;
    case WEBVIEW_MENU_STOP:
        webview_stop();
        break;
    case WEBVIEW_MENU_HOME:
        (void)webview_open_location(WEBVIEW_HOME_PAGE, 1, -1);
        break;
    case WEBVIEW_MENU_EXIT:
        sxngui_app_quit(&g_app, 0);
        break;
    case WEBVIEW_MENU_TOP:
        webview_set_scroll(0);
        break;
    case WEBVIEW_MENU_BOTTOM:
        webview_set_scroll(webview_scroll_max());
        break;
    case WEBVIEW_MENU_SOURCE:
        webview_toggle_source();
        break;
    case WEBVIEW_MENU_SCRIPT_ALLOW:
        webview_change_script_trust(true);
        break;
    case WEBVIEW_MENU_SCRIPT_REVOKE:
        webview_change_script_trust(false);
        break;
    case WEBVIEW_MENU_FAVORITE_ADD:
        webview_favorites_change(1);
        break;
    case WEBVIEW_MENU_FAVORITE_REMOVE:
        webview_favorites_change(0);
        break;
    case WEBVIEW_MENU_ABOUT:
        sxgui_dialog_begin(&g_app.ui, &g_about_dialog, WEBVIEW_ABOUT_WIDTH,
            WEBVIEW_ABOUT_HEIGHT);
        break;
    default:
        if (id >= WEBVIEW_MENU_FAVORITE_FIRST && id < WEBVIEW_MENU_FAVORITE_FIRST + WEBVIEW_FAVORITES_MAX)
        {
            webview_favorites_open(id - WEBVIEW_MENU_FAVORITE_FIRST);
        }
        break;
    }
}

/* The viewport is custom-painted, not a widget, so the wheel would hit nothing.
 * This pre-toolkit hook turns wheel ticks over it into scrollbar motion, the
 * same 3-rows-per-tick convention the toolkit uses elsewhere. A left-button
 * press and release inside the text area follows the link under the cursor,
 * if any. While a modal dialog is open the hook stays out of the way. */
static const struct sxgui_menu k_page_menu;
static void webview_refresh_commands(void);

static int g_prev_left = 0;
static int g_prev_right = 0;
static int g_press_in_text = 0;
/* The link under the pointer, shown in the status bar instead of the page's
 * own status while the pointer rests on it, as browsers do. */
static char g_hover_target[WEBVIEW_PATH_CAPACITY];
static int g_hovering = 0;
/* The pointer's last position: a link shows only after the pointer moves. */
static int g_pointer_x = -1;
static int g_pointer_y = -1;

static void webview_hover(int x, int y)
{
    const char *href = NULL;
    char target[WEBVIEW_PATH_CAPACITY];
    int over = 0;

    if (!g_content_error_page && sx_rect_contains_point(g_page_area, x, y))
    {
        href = webview_frame_hit_link(&g_frame, x - g_page_x, y - g_page_area.y, WEBVIEW_SCROLL->value);
        over = href != NULL;
    }

    /* The link as it would be opened, absolute, not as the page wrote it. */
    if (over && webview_resolve_against(g_has_file ? g_path : "/", href, target, sizeof(target)) != 0)
    {
        snprintf(target, sizeof(target), "%s", href);
    }

    if (over && (!g_hovering || strcmp(target, g_hover_target) != 0))
    {
        memcpy(g_hover_target, target, sizeof(g_hover_target));
        WEBVIEW_STATUS->text = g_hover_target;
        g_hovering = 1;
        sxngui_app_request_repaint(&g_app);
    }
    else if (!over && g_hovering)
    {
        WEBVIEW_STATUS->text = g_status;
        g_hovering = 0;
        sxngui_app_request_repaint(&g_app);
    }
}

static int on_pointer(struct sxngui_app *app, const struct savanxp_gui_pointer_event *event)
{
    int left;

    (void)app;
    if (sxgui_dialog_active(&g_app.ui))
    {
        g_prev_left = 0;
        g_press_in_text = 0;
        g_press_in_reload = 0;
        return 0;
    }
    if (event->wheel != 0)
    {
        if (!sx_rect_contains_point(g_view, event->x, event->y))
        {
            return 0;
        }
        webview_set_scroll(WEBVIEW_SCROLL->value - event->wheel * 54);
        return 1;
    }
    if (event->x != g_pointer_x || event->y != g_pointer_y)
    {
        g_pointer_x = event->x;
        g_pointer_y = event->y;
        webview_hover(event->x, event->y);
    }
    {
        int right = (event->buttons & SAVANXP_MOUSE_BUTTON_RIGHT) != 0;

        if (!right && g_prev_right && sx_rect_contains_point(g_view, event->x, event->y))
        {
            g_prev_right = 0;
            webview_refresh_commands();
            sxgui_context_menu_open(&g_app.ui, &k_page_menu, event->x, event->y, on_menu_command, 0);
            return 1;
        }
        g_prev_right = right;
    }
    left = (event->buttons & SAVANXP_MOUSE_BUTTON_LEFT) != 0;
    if (left && !g_prev_left)
    {
        if (g_content_error_page)
        {
            g_press_in_reload = sx_rect_contains_point(g_error_reload_rect, event->x, event->y);
            g_press_in_text = 0;
        }
        else
        {
            g_press_in_text = sx_rect_contains_point(g_page_area, event->x, event->y);
            g_press_in_reload = 0;
        }
    }
    if (!left && g_prev_left)
    {
        int pressed_text = g_press_in_text;
        int pressed_reload = g_press_in_reload;

        g_press_in_text = 0;
        g_press_in_reload = 0;
        g_prev_left = 0;
        if (pressed_reload && g_content_error_page &&
            sx_rect_contains_point(g_error_reload_rect, event->x, event->y))
        {
            webview_reload_page();
            return 1;
        }
        if (pressed_text && !g_content_error_page && sx_rect_contains_point(g_page_area, event->x, event->y))
        {
            if (g_frame.raw != NULL && g_frame.head.scripting_active && !g_frame.head.show_source &&
                g_content_alive)
            {
                struct webview_ipc_click_req *req = malloc(sizeof(*req));
                if (req != NULL)
                {
                    req->local_x = event->x - g_page_x;
                    req->local_y = event->y - g_page_area.y;
                    req->scroll_y = WEBVIEW_SCROLL->value;
                    (void)webview_content_send(WEBVIEW_MSG_CLICK, g_page_id, 0, 0,
                        (uint8_t *)req, sizeof(*req), 1);
                }
                return 1;
            }
            const char *href = webview_frame_hit_link(&g_frame, event->x - g_page_x,
                event->y - g_page_area.y, WEBVIEW_SCROLL->value);
            if (href != NULL)
            {
                char target[WEBVIEW_PATH_CAPACITY];
                snprintf(target, sizeof(target), "%s", href);
                (void)webview_open_location(target, 1, -1);
                return 1;
            }
        }
        return 0;
    }
    g_prev_left = left;
    return 0;
}

static int on_key(struct sxngui_app *app, const struct savanxp_input_event *event)
{
    if (event->type != SAVANXP_INPUT_EVENT_KEY_DOWN)
    {
        return 0;
    }
    if (sxgui_dialog_active(&app->ui))
    {
        return 0;
    }
    if (event->key == SAVANXP_KEY_ESC && (g_nav.id != 0 || webview_pictures_pending()))
    {
        webview_stop(); /* Esc stops a load; otherwise it closes, as ever */
        return 1;
    }
    if ((event->modifiers & SAVANXP_KEY_MOD_ALT) != 0)
    {
        if (event->key == SAVANXP_KEY_LEFT)
        {
            webview_history_go(-1);
            return 1;
        }
        if (event->key == SAVANXP_KEY_RIGHT)
        {
            webview_history_go(1);
            return 1;
        }
        return 0;
    }
    if ((event->modifiers & SAVANXP_KEY_MOD_CTRL) != 0 &&
        (event->modifiers & SAVANXP_KEY_MOD_ALT_GR) == 0 &&
        (event->ascii == 'u' || event->ascii == 'U'))
    {
        webview_toggle_source();
        return 1;
    }
    if (app->ui.focus_index == WEBVIEW_ADDR_INDEX)
    {
        /* The caret owns every key but Enter and the global shortcuts while
         * the address field has the focus: scrolling the page from there
         * would fight text editing. */
        if (event->key == SAVANXP_KEY_ENTER)
        {
            webview_navigate(g_address, 1);
            sxgui_focus(&app->ui, -1);
            return 1;
        }
        if (event->key == SAVANXP_KEY_F3 || event->key == SAVANXP_KEY_F5)
        {
            /* Fall through to the global shortcuts below. */
        }
        else
        {
            return 0;
        }
    }
    switch (event->key)
    {
    case SAVANXP_KEY_F3:
        webview_open_dialog();
        return 1;
    case SAVANXP_KEY_F5:
        if (g_has_file || g_content_error_page)
        {
            webview_reload_page();
        }
        return 1;
    case SAVANXP_KEY_UP:
        webview_set_scroll(WEBVIEW_SCROLL->value - 18);
        return 1;
    case SAVANXP_KEY_DOWN:
        webview_set_scroll(WEBVIEW_SCROLL->value + 18);
        return 1;
    case SAVANXP_KEY_PAGE_UP:
        webview_set_scroll(WEBVIEW_SCROLL->value - webview_page_height());
        return 1;
    case SAVANXP_KEY_PAGE_DOWN:
        webview_set_scroll(WEBVIEW_SCROLL->value + webview_page_height());
        return 1;
    case SAVANXP_KEY_HOME:
        webview_set_scroll(0);
        return 1;
    case SAVANXP_KEY_END:
        webview_set_scroll(webview_scroll_max());
        return 1;
    default:
        return 0;
    }
}

/* ---- menus and toolbar glyphs ---------------------------------------------------- */

static struct sx_bitmap g_glyphs[WEBVIEW_TOOLBAR_BUTTONS];
static const struct sx_bitmap *g_glyph_refs[WEBVIEW_TOOLBAR_BUTTONS];

/* Wraps the embedded 20x20 glyphs, in toolbar order, as bitmaps. */
static void webview_init_glyphs(void)
{
    static const uint32_t *const pixels[WEBVIEW_TOOLBAR_BUTTONS] = {
        toolbar_glyph_go_previous, toolbar_glyph_go_next, webview_glyph_process_stop,
        webview_glyph_view_refresh, webview_glyph_go_home, webview_glyph_document_open,
        webview_glyph_text_html,
    };
    struct savanxp_fb_info info = {0};

    info.width = info.height = TOOLBAR_GLYPH_SIZE;
    info.pitch = TOOLBAR_GLYPH_SIZE * 4;
    info.bpp = 32;
    info.buffer_size = TOOLBAR_GLYPH_SIZE * TOOLBAR_GLYPH_SIZE * 4;
    for (int index = 0; index < WEBVIEW_TOOLBAR_BUTTONS; ++index)
    {
        sx_bitmap_wrap(&g_glyphs[index], (uint32_t *)pixels[index], &info, SX_PIXEL_FORMAT_BGRA8888);
        g_glyph_refs[index] = &g_glyphs[index];
    }
    info.width = info.height = WEBVIEW_LOCK_SIZE;
    info.pitch = WEBVIEW_LOCK_SIZE * 4;
    info.buffer_size = WEBVIEW_LOCK_SIZE * WEBVIEW_LOCK_SIZE * 4;
    sx_bitmap_wrap(&g_lock, (uint32_t *)webview_glyph_security_high, &info, SX_PIXEL_FORMAT_BGRA8888);
}

static const struct sxgui_menu_item k_file_items[] = {
    {"Open...", WEBVIEW_MENU_OPEN, 0},
    {0, 0, 0},
    {"Exit", WEBVIEW_MENU_EXIT, 0},
};

/* Enabled and disabled with the toolbar, by webview_refresh_commands. */
static struct sxgui_menu_item k_view_items[] = {
    {"Stop", WEBVIEW_MENU_STOP, 0},
    {"Refresh", WEBVIEW_MENU_RELOAD, 0},
    {0, 0, 0},
    {"Top of page", WEBVIEW_MENU_TOP, 0},
    {"End of page", WEBVIEW_MENU_BOTTOM, 0},
    {0, 0, 0},
    {"View Source", WEBVIEW_MENU_SOURCE, 0},
    {0, 0, 0},
    {"Allow scripts from this origin", WEBVIEW_MENU_SCRIPT_ALLOW, 0},
    {"Block scripts from this origin", WEBVIEW_MENU_SCRIPT_REVOKE, 0},
};

static struct sxgui_menu_item k_go_items[] = {
    {"Back", WEBVIEW_MENU_BACK, 0},
    {"Forward", WEBVIEW_MENU_FORWARD, 0},
    {0, 0, 0},
    {"Home Page", WEBVIEW_MENU_HOME, 0},
};

/* The page's context menu (a right click on it). */
static struct sxgui_menu_item k_page_items[] = {
    {"Back", WEBVIEW_MENU_BACK, 0},
    {"Forward", WEBVIEW_MENU_FORWARD, 0},
    {0, 0, 0},
    {"Refresh", WEBVIEW_MENU_RELOAD, 0},
    {0, 0, 0},
    {"View Source", WEBVIEW_MENU_SOURCE, 0},
};

static const struct sxgui_menu k_page_menu = {
    "Page", k_page_items, (int)(sizeof(k_page_items) / sizeof(k_page_items[0]))};

static void webview_menu_enable(struct sxgui_menu_item *items, int count, int id, int enabled)
{
    for (int index = 0; index < count; ++index)
    {
        if (items[index].id == id)
        {
            items[index].flags = enabled ? 0 : SXGUI_MENU_DISABLED;
        }
    }
}

static void webview_button_enable(struct sxgui_widget *widget, int enabled)
{
    if (enabled)
    {
        widget->flags &= ~(uint32_t)SXGUI_FLAG_DISABLED;
    }
    else
    {
        widget->flags |= SXGUI_FLAG_DISABLED;
    }
}

/* ---- favorites ------------------------------------------------------------------
 *
 * The Favorites menu, as Internet Explorer 5 had it: add or remove the page
 * on screen, then one row per favorite. The list lives in the person's
 * profile (sxn_settings_path, WEBVIEW_FAVORITES_FILE); a profile without the
 * file starts with webview_favorites_defaults. */

static struct webview_favorites g_favorites;
static char g_favorites_text[WEBVIEW_FAVORITES_TEXT_CAP];

#define WEBVIEW_FAVORITES_FIXED 2
/* Its place in k_menus. */
#define WEBVIEW_FAVORITES_MENU 3
static struct sxgui_menu_item k_favorites_items[WEBVIEW_FAVORITES_FIXED + 1 + WEBVIEW_FAVORITES_MAX] = {
    {"Add to Favorites", WEBVIEW_MENU_FAVORITE_ADD, 0},
    {"Remove from Favorites", WEBVIEW_MENU_FAVORITE_REMOVE, 0},
};

static void webview_favorites_load(void)
{
    char path[WEBVIEW_PATH_CAPACITY];
    long handle = -1;
    size_t total = 0;

    if (sxn_settings_path(WEBVIEW_FAVORITES_FILE, 0, path, sizeof(path)) == 0)
    {
        handle = sxn_open_file(path, SXN_FILE_READ);
    }
    if (handle < 0)
    {
        webview_favorites_defaults(&g_favorites);
        return;
    }
    while (total + 1 < sizeof(g_favorites_text))
    {
        long result = sxn_read(handle, g_favorites_text + total,
            (unsigned long)(sizeof(g_favorites_text) - 1 - total));

        if (result <= 0)
        {
            break;
        }
        total += (size_t)result;
    }
    (void)sxn_close(handle);
    webview_favorites_parse(&g_favorites, g_favorites_text, total);
}

/* 0, or the negative status; the status bar says when it fails. */
static long webview_favorites_save(void)
{
    char path[WEBVIEW_PATH_CAPACITY];
    size_t length = webview_favorites_format(&g_favorites, g_favorites_text, sizeof(g_favorites_text));
    long result = length == 0 ? -1 : sxn_settings_path(WEBVIEW_FAVORITES_FILE, 1, path, sizeof(path));

    return result < 0 ? result : sxn_write_file(path, g_favorites_text, (unsigned long)length);
}

static const char *webview_favorites_page_name(void)
{
    return g_title[0] != '\0' ? g_title : g_path;
}

/* Adds or removes the page on screen, saves the list and says so. */
static void webview_favorites_change(int add)
{
    const int index = webview_favorites_find(&g_favorites, g_path);
    char name[WEBVIEW_FAVORITE_NAME_CAP];

    if (!g_has_file || (add ? index >= 0 : index < 0))
    {
        return;
    }
    if (add)
    {
        const int added = webview_favorites_add(&g_favorites, g_path, webview_favorites_page_name());

        if (added < 0)
        {
            webview_status_takes_over();
            snprintf(g_status, sizeof(g_status), "Favorites is full; remove one first.");
            return;
        }
        snprintf(name, sizeof(name), "%s", g_favorites.items[added].name);
    }
    else
    {
        snprintf(name, sizeof(name), "%s", g_favorites.items[index].name);
        (void)webview_favorites_remove(&g_favorites, index);
    }
    webview_status_takes_over();
    if (webview_favorites_save() < 0)
    {
        snprintf(g_status, sizeof(g_status), "Favorites could not be saved.");
    }
    else
    {
        snprintf(g_status, sizeof(g_status), add ? "Added %s to Favorites." : "Removed %s from Favorites.", name);
    }
    webview_refresh_commands();
}

static void webview_favorites_open(int index)
{
    if (index >= 0 && index < g_favorites.count)
    {
        char url[WEBVIEW_FAVORITE_URL_CAP];

        /* Copied: navigating may change the list's rows under it. */
        snprintf(url, sizeof(url), "%s", g_favorites.items[index].url);
        (void)webview_open_location(url, 1, -1);
    }
}

static const struct sxgui_menu_item k_help_items[] = {
    {"About Web Viewer", WEBVIEW_MENU_ABOUT, 0},
};

/* Not const: webview_favorites_refresh_menu sets the Favorites menu's rows. */
static struct sxgui_menu k_menus[] = {
    {"File", k_file_items, (int)(sizeof(k_file_items) / sizeof(k_file_items[0]))},
    {"Go", k_go_items, (int)(sizeof(k_go_items) / sizeof(k_go_items[0]))},
    {"View", k_view_items, (int)(sizeof(k_view_items) / sizeof(k_view_items[0]))},
    {"Favorites", k_favorites_items, WEBVIEW_FAVORITES_FIXED},
    {"Help", k_help_items, (int)(sizeof(k_help_items) / sizeof(k_help_items[0]))},
};

static struct sxgui_menubar g_menubar = {
    k_menus,
    (int)(sizeof(k_menus) / sizeof(k_menus[0])),
    -1,
    -1,
    on_menu_command,
    0
};

/* The Favorites menu after the list and the page on screen: Add for a page
 * not in it, Remove for one that is, which is also checked in the list. */
static void webview_favorites_refresh_menu(void)
{
    const int current = g_has_file ? webview_favorites_find(&g_favorites, g_path) : -1;
    int count = WEBVIEW_FAVORITES_FIXED;

    k_favorites_items[0].flags =
        g_has_file && current < 0 && g_favorites.count < WEBVIEW_FAVORITES_MAX ? 0 : SXGUI_MENU_DISABLED;
    k_favorites_items[1].flags = current >= 0 ? 0 : SXGUI_MENU_DISABLED;
    if (g_favorites.count > 0)
    {
        k_favorites_items[count++] = (struct sxgui_menu_item){0, 0, 0};
    }
    for (int index = 0; index < g_favorites.count; ++index)
    {
        k_favorites_items[count++] = (struct sxgui_menu_item){
            g_favorites.items[index].name, WEBVIEW_MENU_FAVORITE_FIRST + index,
            index == current ? SXGUI_MENU_CHECKED : 0};
    }
    k_menus[WEBVIEW_FAVORITES_MENU].item_count = count;
}

/* One place decides what can be done now, so a grey button and a grey menu
 * item never disagree (as in Files). Back and Forward stay with
 * webview_refresh_nav, which calls this. */
static void webview_refresh_commands(void)
{
    const int loading = g_nav.id != 0 || webview_pictures_pending();
    const int back = g_hist_index > 0;
    const int forward = g_hist_index >= 0 && g_hist_index + 1 < g_hist_count;
    const int can_reload = g_has_file || g_content_error_page;
    const int can_source = g_has_file && !g_content_error_page;
    char origin[WEBVIEW_ORIGIN_CAP];
    bool remote = g_has_file && webview_origin(g_path, origin);
    bool blocked = remote && webview_script_origin_index(origin) < g_blocked_script_origin_count;
    const int count_view = (int)(sizeof(k_view_items) / sizeof(k_view_items[0]));
    const int count_go = (int)(sizeof(k_go_items) / sizeof(k_go_items[0]));
    const int count_page = (int)(sizeof(k_page_items) / sizeof(k_page_items[0]));

    webview_button_enable(WEBVIEW_STOP, loading);
    webview_button_enable(WEBVIEW_REFRESH, can_reload);
    webview_button_enable(WEBVIEW_SOURCE, can_source);
    webview_menu_enable(k_view_items, count_view, WEBVIEW_MENU_STOP, loading);
    webview_menu_enable(k_view_items, count_view, WEBVIEW_MENU_RELOAD, can_reload);
    webview_menu_enable(k_view_items, count_view, WEBVIEW_MENU_SOURCE, can_source);
    webview_menu_enable(k_view_items, count_view, WEBVIEW_MENU_SCRIPT_ALLOW, g_nav.id == 0 && remote && !g_plain && blocked);
    webview_menu_enable(k_view_items, count_view, WEBVIEW_MENU_SCRIPT_REVOKE, g_nav.id == 0 && remote && !g_plain && !blocked);
    webview_menu_enable(k_go_items, count_go, WEBVIEW_MENU_BACK, back);
    webview_menu_enable(k_go_items, count_go, WEBVIEW_MENU_FORWARD, forward);
    webview_menu_enable(k_page_items, count_page, WEBVIEW_MENU_BACK, back);
    webview_menu_enable(k_page_items, count_page, WEBVIEW_MENU_FORWARD, forward);
    webview_menu_enable(k_page_items, count_page, WEBVIEW_MENU_RELOAD, can_reload);
    webview_menu_enable(k_page_items, count_page, WEBVIEW_MENU_SOURCE, can_source);
    webview_favorites_refresh_menu();
}


int main(int argc, char **argv)
{
    *WEBVIEW_ADDR = sxgui_textfield(sx_rect_make(0, 0, 0, 0), g_address, sizeof(g_address));
    *WEBVIEW_GO = sxgui_button(sx_rect_make(0, 0, 0, 0), "Go", on_go, 0);
    webview_init_glyphs();
    *WEBVIEW_BACK = sxgui_toolbar_button(sx_rect_make(0, 0, 0, 0), "Back", &g_glyph_refs[0], on_back, 0);
    *WEBVIEW_FWD = sxgui_toolbar_button(sx_rect_make(0, 0, 0, 0), "Forward", &g_glyph_refs[1], on_forward, 0);
    *WEBVIEW_STOP = sxgui_toolbar_button(sx_rect_make(0, 0, 0, 0), "Stop", &g_glyph_refs[2], on_toolbar, 0);
    *WEBVIEW_REFRESH = sxgui_toolbar_button(sx_rect_make(0, 0, 0, 0), "Refresh", &g_glyph_refs[3], on_toolbar, 0);
    *WEBVIEW_HOME = sxgui_toolbar_button(sx_rect_make(0, 0, 0, 0), "Home", &g_glyph_refs[4], on_toolbar, 0);
    *WEBVIEW_OPEN = sxgui_toolbar_button(sx_rect_make(0, 0, 0, 0), "Open", &g_glyph_refs[5], on_toolbar, 0);
    *WEBVIEW_SOURCE = sxgui_toolbar_button(sx_rect_make(0, 0, 0, 0), "Source", &g_glyph_refs[6], on_toolbar, 0);
    *WEBVIEW_SEP_NAV = sxgui_separator(sx_rect_make(0, 0, 0, 0));
    *WEBVIEW_SEP_PAGE = sxgui_separator(sx_rect_make(0, 0, 0, 0));
    *WEBVIEW_RULE_MENU = sxgui_separator(sx_rect_make(0, 0, 0, 0));
    *WEBVIEW_RULE_TOOLBAR = sxgui_separator(sx_rect_make(0, 0, 0, 0));
    *WEBVIEW_ADDR_LABEL = sxgui_label(sx_rect_make(0, 0, 0, 0), "Address");
    *WEBVIEW_PROGRESS = sxgui_progress(sx_rect_make(0, 0, 0, 0), 0, 100, 0);
    *WEBVIEW_SCROLL = sxgui_scrollbar(sx_rect_make(0, 0, 0, 0), 0, 0, 10, 0);
    WEBVIEW_SCROLL->on_action = on_scroll_changed;
    *WEBVIEW_STATUS = sxgui_label(sx_rect_make(0, 0, 0, 0), g_status);
    WEBVIEW_STATUS->flags |= SXGUI_FLAG_SUNKEN;
    *WEBVIEW_ZONE = sxgui_label(sx_rect_make(0, 0, 0, 0), "");
    WEBVIEW_ZONE->flags |= SXGUI_FLAG_SUNKEN;

    g_open_widgets[0] = sxgui_label(
        sx_rect_make(WEBVIEW_DLG_MARGIN, WEBVIEW_DLG_MARGIN,
            WEBVIEW_OPEN_WIDTH - WEBVIEW_DLG_MARGIN * 2, 18),
        "File name:");
    g_open_widgets[1] = sxgui_textfield(
        sx_rect_make(WEBVIEW_DLG_MARGIN, WEBVIEW_DLG_MARGIN + WEBVIEW_DLG_ROW,
            WEBVIEW_OPEN_WIDTH - WEBVIEW_DLG_MARGIN * 2, SXGUI_FIELD_HEIGHT),
        g_open_path, sizeof(g_open_path));
    g_open_widgets[2] = sxgui_button(
        sx_rect_make(WEBVIEW_DLG_RIGHT(WEBVIEW_OPEN_WIDTH, 1),
            WEBVIEW_DLG_BUTTON_ROW(WEBVIEW_OPEN_HEIGHT), SXGUI_BUTTON_WIDTH,
            SXGUI_BUTTON_HEIGHT),
        "Open", on_open_accept, 0);
    g_open_widgets[3] = sxgui_button(
        sx_rect_make(WEBVIEW_DLG_RIGHT(WEBVIEW_OPEN_WIDTH, 0),
            WEBVIEW_DLG_BUTTON_ROW(WEBVIEW_OPEN_HEIGHT), SXGUI_BUTTON_WIDTH,
            SXGUI_BUTTON_HEIGHT),
        "Cancel", on_open_cancel, 0);
    g_open_dialog.title = "Open";
    g_open_dialog.widgets = g_open_widgets;
    g_open_dialog.widget_count = 4;
    g_open_dialog.initial_focus = 1;
    g_open_dialog.default_button = 2;

    g_about_widgets[0] = sxgui_label(
        sx_rect_make(WEBVIEW_DLG_MARGIN, WEBVIEW_DLG_MARGIN,
            WEBVIEW_ABOUT_WIDTH - WEBVIEW_DLG_MARGIN * 2, 18),
        "SavanXP Web Viewer");
    g_about_widgets[1] = sxgui_label(
        sx_rect_make(WEBVIEW_DLG_MARGIN, WEBVIEW_DLG_MARGIN + WEBVIEW_DLG_ROW,
            WEBVIEW_ABOUT_WIDTH - WEBVIEW_DLG_MARGIN * 2, 18),
        "Local files, HTTP by name or IP, first CSS.");
    g_about_widgets[2] = sxgui_label(
        sx_rect_make(WEBVIEW_DLG_MARGIN, WEBVIEW_DLG_MARGIN + WEBVIEW_DLG_ROW * 2,
            WEBVIEW_ABOUT_WIDTH - WEBVIEW_DLG_MARGIN * 2, 18),
        "Images arrive later.");
    g_about_widgets[3] = sxgui_label(
        sx_rect_make(WEBVIEW_DLG_MARGIN, WEBVIEW_DLG_MARGIN + WEBVIEW_DLG_ROW * 3,
            WEBVIEW_ABOUT_WIDTH - WEBVIEW_DLG_MARGIN * 2, 18),
        "Version: " SAVANXP_VERSION_STRING);
    g_about_widgets[4] = sxgui_button(
        sx_rect_make(WEBVIEW_DLG_CENTRED(WEBVIEW_ABOUT_WIDTH, 1, 0),
            WEBVIEW_DLG_BUTTON_ROW(WEBVIEW_ABOUT_HEIGHT), SXGUI_BUTTON_WIDTH,
            SXGUI_BUTTON_HEIGHT),
        "OK", on_about_ok, 0);
    g_about_dialog.title = "About Web Viewer";
    g_about_dialog.widgets = g_about_widgets;
    g_about_dialog.widget_count = 5;
    g_about_dialog.default_button = 4;

    if (sxngui_app_init(&g_app, &sun_resources, g_widgets, WEBVIEW_WIDGET_COUNT) < 0)
    {
        return 1;
    }
    g_app.on_key = on_key;
    g_app.on_pointer = on_pointer;
    g_app.on_paint = on_paint;
    g_app.on_resize = on_resize;
    g_app.on_settings = on_settings;
    g_app.on_wake = on_wake;
    g_app.on_tick = on_tick;
    sxgui_set_menubar(&g_app.ui, &g_menubar);
    (void)sxngui_app_set_content_size(&g_app, WEBVIEW_CONTENT_WIDTH, WEBVIEW_CONTENT_HEIGHT);
    webview_layout(&g_app);

    /* The network worker: remote loads run on it from the first one. Without
     * it the window still opens local files and says why http:// fails. */
    g_work_event = sxn_event_create(0);
    g_cancel_event = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    if (g_work_event >= 0 && g_cancel_event >= 0)
    {
        g_worker = sxn_thread_create(webview_worker_main, 0,
            g_worker_stack + sizeof(g_worker_stack), 0);
    }
    webview_start_content_io();
    webview_start_pictures();
    webview_download_init(&g_app);

    webview_favorites_load();
    webview_show_welcome();
    /* argv carries an optional resolver override plus the location to open:
     * `webview --dns 10.0.2.2:5353 http://name/page`. Files launches us with
     * a bare path, which still lands below as the initial location. */
    {
        const char *initial = 0;
        int bad_dns = 0;
        int i;

        sxndns_init(&g_resolver);
        if (argv != 0)
        {
            for (i = 1; i < argc; ++i)
            {
                if (argv[i] != 0 && strcmp(argv[i], "--dns") == 0 && i + 1 < argc &&
                    argv[i + 1] != 0)
                {
                    struct sxn_ipv4_endpoint server;

                    if (sxndns_parse_server(argv[i + 1], &server) == 0)
                    {
                        g_dns_server = server;
                    }
                    else
                    {
                        bad_dns = 1;
                    }
                    i += 1;
                    continue;
                }
                if (argv[i] != 0 && argv[i][0] != '\0' && initial == 0)
                {
                    initial = argv[i];
                }
            }
        }
        if (bad_dns)
        {
            snprintf(g_status, sizeof(g_status), "Ignoring a bad --dns value.");
        }
        if (initial != 0)
        {
            (void)webview_navigate(initial, 1);
        }
    }
    webview_refresh_nav();
    sxgui_focus(&g_app.ui, WEBVIEW_ADDR_INDEX);
    {
        int exit_code = sxngui_app_run(&g_app);

        webview_stop_worker();
        webview_stop_content_io();
        webview_stop_pictures();
        webview_download_shutdown();
        webview_clear_result(&g_pending_page);
        webview_drop_images();
        webview_reset_document();
        return exit_code;
    }
}
