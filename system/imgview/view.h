#pragma once

#include <stddef.h>
#include <stdint.h>

/* Call-free viewport model. All zoom values are per mille of decoded pixels. */
struct iv_view {
    int width, height, viewport_width, viewport_height;
    int zoom, fit, x, y;
};
void iv_view_resize(struct iv_view *view, int width, int height);
int iv_view_width(const struct iv_view *view);
int iv_view_height(const struct iv_view *view);
void iv_view_scroll(struct iv_view *view, int x, int y);
void iv_view_zoom(struct iv_view *view, int zoom);
void iv_view_step(struct iv_view *view, int direction);
int iv_name_compare(const void *left, const void *right);
int iv_image_name(const char *name);
/* Rotate a width*height BGRX8888 pixel buffer 90 degrees into dst (height*width). */
void iv_rotate_pixels(const uint32_t *src, uint32_t *dst, uint32_t width, uint32_t height, int clockwise);
/* Encode a top-down BGRX8888 image as a 24-bit BI_RGB BMP (bottom-up).
 * Returns 0 on success, -1 if arguments are invalid or capacity is too small. */
int iv_encode_bmp(const uint32_t *pixels, uint32_t width, uint32_t height,
                  unsigned char *out, size_t capacity, size_t *out_size);
size_t iv_bmp_size(uint32_t width, uint32_t height);
