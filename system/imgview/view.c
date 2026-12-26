#include "view.h"
#include <stdint.h>
#include <string.h>

static int positive(int n) { return n > 0 ? n : 1; }
static int clamp(int n, int max) { return n < 0 ? 0 : n > max ? max : n; }
int iv_view_width(const struct iv_view *v) { return positive((int)((int64_t)v->width * v->zoom / 1000)); }
int iv_view_height(const struct iv_view *v) { return positive((int)((int64_t)v->height * v->zoom / 1000)); }
void iv_view_scroll(struct iv_view *v, int x, int y)
{
    int max_x = iv_view_width(v) - v->viewport_width;
    int max_y = iv_view_height(v) - v->viewport_height;
    v->x = clamp(x, max_x > 0 ? max_x : 0);
    v->y = clamp(y, max_y > 0 ? max_y : 0);
}
void iv_view_resize(struct iv_view *v, int width, int height)
{
    v->viewport_width = positive(width); v->viewport_height = positive(height);
    if (v->fit) {
        int x = (int)((int64_t)v->viewport_width * 1000 / positive(v->width));
        int y = (int)((int64_t)v->viewport_height * 1000 / positive(v->height));
        v->zoom = positive(x < y ? x : y);
        if (v->zoom > 1000) v->zoom = 1000;
    }
    iv_view_scroll(v, v->x, v->y);
}
void iv_view_zoom(struct iv_view *v, int zoom)
{
    int old = positive(v->zoom);
    int64_t cx = iv_view_width(v) <= v->viewport_width ? (int64_t)v->width * 500 :
        (int64_t)(v->x + v->viewport_width / 2) * 1000000 / old;
    int64_t cy = iv_view_height(v) <= v->viewport_height ? (int64_t)v->height * 500 :
        (int64_t)(v->y + v->viewport_height / 2) * 1000000 / old;
    v->fit = 0; v->zoom = zoom < 125 ? 125 : zoom > 16000 ? 16000 : zoom;
    iv_view_scroll(v, (int)(cx * v->zoom / 1000000) - v->viewport_width / 2,
                      (int)(cy * v->zoom / 1000000) - v->viewport_height / 2);
}
void iv_view_step(struct iv_view *v, int direction)
{
    static const int steps[] = {125,250,500,750,1000,1250,1500,2000,3000,4000,8000,16000};
    int i;
    if (direction > 0) {
        for (i = 0; i < 12; ++i) if (steps[i] > v->zoom) { iv_view_zoom(v, steps[i]); return; }
    } else {
        for (i = 11; i >= 0; --i) if (steps[i] < v->zoom) { iv_view_zoom(v, steps[i]); return; }
    }
}
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c; }
int iv_name_compare(const void *left, const void *right)
{
    const unsigned char *a = left, *b = right;
    while (*a && lower(*a) == lower(*b)) { ++a; ++b; }
    return lower(*a) - lower(*b);
}
int iv_image_name(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && (!iv_name_compare(ext,".bmp") || !iv_name_compare(ext,".png") ||
                   !iv_name_compare(ext,".jpg") || !iv_name_compare(ext,".jpeg") ||
                   !iv_name_compare(ext,".gif"));
}
void iv_rotate_pixels(const uint32_t *src, uint32_t *dst, uint32_t width, uint32_t height, int clockwise)
{
    uint32_t x, y;
    if (!src || !dst || !width || !height) return;
    if (clockwise) {
        for (y = 0; y < height; ++y) {
            for (x = 0; x < width; ++x) {
                dst[(size_t)x * height + (height - 1u - y)] = src[(size_t)y * width + x];
            }
        }
    } else {
        for (y = 0; y < height; ++y) {
            for (x = 0; x < width; ++x) {
                dst[(size_t)(width - 1u - x) * height + y] = src[(size_t)y * width + x];
            }
        }
    }
}
static void put_le16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
}
static void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
}
size_t iv_bmp_size(uint32_t width, uint32_t height)
{
    uint64_t stride, total;
    if (!width || !height) return 0;
    stride = ((uint64_t)width * 3u + 3u) & ~UINT64_C(3);
    total = 54u + stride * height;
    if (total > UINT32_MAX) return 0;
    return (size_t)total;
}
int iv_encode_bmp(const uint32_t *pixels, uint32_t width, uint32_t height,
                  unsigned char *out, size_t capacity, size_t *out_size)
{
    size_t stride, image_size, file_size;
    uint32_t x, y;
    if (!pixels || !out || !width || !height) return -1;
    file_size = iv_bmp_size(width, height);
    if (!file_size || file_size > capacity) return -1;
    stride = ((size_t)width * 3u + 3u) & ~(size_t)3;
    image_size = stride * height;
    memset(out, 0, file_size);
    out[0] = 'B';
    out[1] = 'M';
    put_le32(out + 2, (uint32_t)file_size);
    put_le32(out + 10, 54u);
    put_le32(out + 14, 40u);
    put_le32(out + 18, width);
    put_le32(out + 22, height);
    put_le16(out + 26, 1u);
    put_le16(out + 28, 24u);
    put_le32(out + 34, (uint32_t)image_size);
    for (y = 0; y < height; ++y) {
        const uint32_t *src = pixels + (size_t)(height - 1u - y) * width;
        unsigned char *dst = out + 54u + (size_t)y * stride;
        for (x = 0; x < width; ++x) {
            uint32_t px = src[x];
            dst[x * 3u] = (unsigned char)(px & 0xffu);
            dst[x * 3u + 1u] = (unsigned char)((px >> 8) & 0xffu);
            dst[x * 3u + 2u] = (unsigned char)((px >> 16) & 0xffu);
        }
    }
    if (out_size) *out_size = file_size;
    return 0;
}
