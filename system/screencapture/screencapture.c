#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <time.h>

#include "bmp.h"
#include "sxn/sxnfiledlg.h"

static struct sxngui_app app;
static struct sxgui_widget widgets[2];
static const unsigned char *pixels;
static uint32_t width, height;
static char suggested[48] = "Screenshot.bmp";
static char folder[SXN_FILE_DIALOG_PATH_MAX] = "/users/user";
static char status[96] = "Choose where to save the capture.";

static int write_all(long fd, const unsigned char *data, size_t size)
{
    while (size > 0)
    {
        long written = sxn_write(fd, data, size);
        if (written <= 0) return written < 0 ? (int)written : -SAVANXP_EIO;
        data += written;
        size -= (size_t)written;
    }
    return 0;
}

static int save_bmp(const char *path)
{
    unsigned char header[CAPTURE_BMP_HEADER_SIZE];
    uint32_t stride = capture_bmp_header(header, width, height);
    if (stride == 0) return -SAVANXP_EINVAL;

    char temporary[SXN_FILE_DIALOG_PATH_MAX];
    size_t parent = (size_t)(strrchr(path, '/') - path) + 1;
    uint64_t nonce = sxn_clock_ns();
    (void)sxn_random_bytes(&nonce, sizeof(nonce));
    if (snprintf(temporary, sizeof(temporary), "%.*s.capture-%016llx.tmp",
        (int)parent, path, (unsigned long long)nonce) >= (int)sizeof(temporary))
        return -SAVANXP_ENAMETOOLONG;

    /* Extending an SxFS file commits metadata, so write groups of rows
     * instead of extending the file for every scanline. */
    uint32_t rows_per_write = (64u * 1024u) / stride;
    if (rows_per_write == 0) rows_per_write = 1;
    if (rows_per_write > height) rows_per_write = height;
    unsigned char *rows = malloc((size_t)stride * rows_per_write);
    if (rows == 0) return -SAVANXP_ENOMEM;
    long fd = sxn_create_file(temporary, SXN_CREATE_NEW);
    if (fd < 0)
    {
        free(rows);
        return (int)fd;
    }

    int result = write_all(fd, header, sizeof(header));
    for (uint32_t y = 0; result == 0 && y < height;)
    {
        uint32_t count = height - y;
        if (count > rows_per_write) count = rows_per_write;
        for (uint32_t i = 0; i < count; ++i)
            capture_bmp_row(rows + (size_t)i * stride, pixels + (size_t)(y + i) * width * 4, width, stride);
        result = write_all(fd, rows, (size_t)stride * count);
        y += count;
    }
    free(rows);
    if (result == 0) result = (int)sxn_flush_file(fd);
    int closed = (int)sxn_close(fd);
    if (result == 0) result = closed;
    if (result == 0) result = (int)sxn_rename_path(temporary, path);
    if (result < 0) (void)sxn_delete_path(temporary);
    return result;
}

static void save_chosen(struct sxngui_app *owner, const char *path, void *user)
{
    (void)user;
    if (path == 0)
    {
        sxngui_app_quit(owner, 0);
        return;
    }

    const char *extension = strrchr(strrchr(path, '/') + 1, '.');
    if (extension == 0 || strcasecmp(extension, ".bmp") != 0)
    {
        snprintf(status, sizeof(status), "Use a .bmp extension.");
        sxngui_app_request_repaint(owner);
        return;
    }

    int result = save_bmp(path);
    if (result == 0)
    {
        sxngui_app_quit(owner, 0);
        return;
    }
    size_t parent = (size_t)(strrchr(path, '/') - path);
    if (parent == 0) parent = 1;
    snprintf(folder, sizeof(folder), "%.*s", (int)parent, path);
    snprintf(status, sizeof(status), "Save failed (error %d). Choose a destination and retry.", -result);
    sxngui_app_request_repaint(owner);
}

static void open_dialog(struct sxngui_app *owner)
{
    const struct sxn_file_dialog_request request = {
        .mode = SXN_FILE_DIALOG_SAVE,
        .title = "Save Capture As",
        .initial_directory = folder,
        .file_name = suggested,
        .filter_description = "Bitmap (*.bmp)",
        .filter_patterns = "*.bmp",
        .default_extension = "bmp",
        .on_done = save_chosen,
    };
    if (sxn_file_dialog_begin(owner, &request) < 0)
    {
        snprintf(status, sizeof(status), "Cannot open the file dialog.");
        sxngui_app_request_repaint(owner);
    }
}

static void open_first_dialog(struct sxngui_app *owner)
{
    owner->on_tick = 0;
    open_dialog(owner);
}

static void save_button(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    open_dialog(user);
}

static uint32_t parse_dimension(const char *text)
{
    char *end;
    unsigned long value = strtoul(text, &end, 10);
    return *end == '\0' && value <= INT32_MAX ? (uint32_t)value : 0;
}

int main(int argc, char **argv)
{
    if (argc != 3) sxn_exit(1);
    width = parse_dimension(argv[1]);
    height = parse_dimension(argv[2]);
    unsigned char header[CAPTURE_BMP_HEADER_SIZE];
    if (capture_bmp_header(header, width, height) == 0) sxn_exit(1);
    /* windowd passed only the capture section at handle 3. */
    long view = sxn_map_view(3, SXN_SECTION_READ);
    (void)sxn_close(3);
    if (view < 0) sxn_exit(1);
    pixels = (const unsigned char *)(uintptr_t)view;
    time_t timestamp = (time_t)sxn_system_time();
    struct tm utc;
    if (timestamp != 0 && gmtime_r(&timestamp, &utc) != 0)
        snprintf(suggested, sizeof(suggested), "Screenshot-%04d-%02d-%02d-%02d%02d%02d.bmp",
            utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);

    const struct sxnwm_presentation_source presentation = {.title = "Screen Capture"};
    widgets[0] = sxgui_label(sx_rect_make(14, 14, 370, 24), status);
    widgets[1] = sxgui_button(sx_rect_make(142, 52, 112, 28), "Save As...", save_button, &app);
    if (sxngui_app_init(&app, &presentation, widgets, 2) < 0) sxn_exit(1);
    (void)sxngui_app_set_content_size(&app, 398, 96);
    app.on_tick = open_first_dialog;
    app.tick_interval_ms = 1;
    int result = sxngui_app_run(&app);
    (void)sxn_unmap_view((uint64_t)view);
    sxn_exit(result);
}
