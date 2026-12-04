/* Deterministic colors for the desktop smoke, and a reader independent of the
 * writer that checks the guest's saved BMP through the native file API. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sxn/sxngui.h"
#include "sxn/sxnelevate.h"

static uint32_t get_u32(const unsigned char *in)
{
    return in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

static int probe(const char *path, int argc, char **argv)
{
    unsigned char header[54];
    char line[112];
    long fd = sxn_open_file(path, SXN_FILE_READ);
    if (fd == -SAVANXP_ENOENT)
    {
        /* Save As has closed while the writer is flushing the temporary file.
         * The final path appears only after the complete image is ready. */
        long timer = sxn_event_create(0);
        if (timer < 0) return 1;
        uint64_t deadline = sxn_clock_ns() + UINT64_C(20000000000);
        while (fd == -SAVANXP_ENOENT && sxn_clock_ns() < deadline)
        {
            (void)sxn_wait_one(timer, 100);
            fd = sxn_open_file(path, SXN_FILE_READ);
        }
        (void)sxn_close(timer);
    }
    if (fd < 0)
    {
        snprintf(line, sizeof(line), "Cannot open BMP (error %ld).\n", -fd);
        (void)sxn_write(1, line, strlen(line));
        return 1;
    }
    if (sxn_read(fd, header, sizeof(header)) != sizeof(header) ||
        header[0] != 'B' || header[1] != 'M' || header[28] != 24 ||
        get_u32(header + 10) != sizeof(header) || get_u32(header + 30) != 0)
        return 1;

    uint32_t width = get_u32(header + 18);
    int32_t signed_height = (int32_t)get_u32(header + 22);
    if (width == 0 || width > 16384 || signed_height >= 0 || signed_height < -16384) return 1;
    uint32_t height = (uint32_t)-signed_height;
    uint32_t stride = (width * 3 + 3) & ~3u;
    uint32_t length = (uint32_t)sizeof(header) + stride * height;
    if (sxn_seek_file(fd, 0, SXN_SEEK_END) != length || get_u32(header + 2) != length) return 1;

    int used = snprintf(line, sizeof(line), "BMP %u %u", width, height);
    for (int i = 0; i < argc; i += 2)
    {
        unsigned long x = strtoul(argv[i], 0, 10);
        unsigned long y = strtoul(argv[i + 1], 0, 10);
        unsigned char bgr[3];
        if (x >= width || y >= height) return 1;
        long offset = (long)(sizeof(header) + y * stride + x * 3);
        if (sxn_seek_file(fd, offset, SXN_SEEK_START) != offset || sxn_read(fd, bgr, sizeof(bgr)) != sizeof(bgr))
            return 1;
        used += snprintf(line + used, sizeof(line) - (size_t)used, " %02x%02x%02x", bgr[2], bgr[1], bgr[0]);
    }
    line[used++] = '\n';
    (void)sxn_write(1, line, (unsigned long)used);
    (void)sxn_close(fd);
    return 0;
}

static void pattern(struct sxngui_app *app)
{
    struct sx_painter *painter = &app->ui.painter;
    int width = (int)app->info.width;
    int height = (int)app->info.height;
    sx_painter_fill_rect(painter, sx_rect_make(0, 0, width / 2, height), 0x00d31c66);
    sx_painter_fill_rect(painter, sx_rect_make(width / 2, 0, width - width / 2, height), 0x0014a9c6);
}

static int input(struct sxngui_app *app, const struct savanxp_input_event *event)
{
    if (event->type == SAVANXP_INPUT_EVENT_KEY_DOWN && event->key == 'f')
    {
        (void)sxnwm_set_fullscreen(&app->wm, 1);
        return 1;
    }
    if (event->type == SAVANXP_INPUT_EVENT_KEY_DOWN && event->key == 'x')
    {
        (void)sxn_log("capturetest: focused");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && argc <= 11 && (argc % 2) == 1 && strcmp(argv[1], "--probe") == 0)
        sxn_exit(probe(argv[2], argc - 3, argv + 3));

    if (argc == 2 && strcmp(argv[1], "--consent") == 0)
    {
        long timer = sxn_event_create(0);
        if (timer < 0) sxn_exit(1);
        (void)sxn_wait_one(timer, 3000);
        (void)sxn_close(timer);
        const char *request[] = {"/system/sysinfo.sxe"};
        long result = sxn_elevate(request[0], request, 1, 0);
        if (result == -SAVANXP_EACCES) (void)sxn_log("capturetest: consent declined");
        sxn_exit(result == -SAVANXP_EACCES ? 0 : 1);
    }

    struct sxngui_app app;
    const struct sxnwm_presentation_source presentation = {.title = "Capture Test Pattern"};
    if (sxngui_app_init(&app, &presentation, 0, 0) < 0) sxn_exit(1);
    (void)sxngui_app_set_content_size(&app, 456, 248);
    app.on_paint = pattern;
    app.on_key = input;
    sxn_exit(sxngui_app_run(&app));
}
