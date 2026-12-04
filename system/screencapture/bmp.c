#include "bmp.h"

#include <string.h>

static void put_u32(unsigned char *out, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        out[i] = (unsigned char)(value >> (8u * i));
}

uint32_t capture_bmp_header(unsigned char header[CAPTURE_BMP_HEADER_SIZE],
    uint32_t width, uint32_t height)
{
    if (width == 0 || width > INT32_MAX || height == 0 || height > INT32_MAX)
        return 0;
    uint64_t stride = ((uint64_t)width * 3u + 3u) & ~UINT64_C(3);
    if (stride > (UINT32_MAX - CAPTURE_BMP_HEADER_SIZE) / height)
        return 0;

    uint32_t size = (uint32_t)stride * height;
    memset(header, 0, CAPTURE_BMP_HEADER_SIZE);
    header[0] = 'B';
    header[1] = 'M';
    put_u32(header + 2, CAPTURE_BMP_HEADER_SIZE + size);
    put_u32(header + 10, CAPTURE_BMP_HEADER_SIZE);
    put_u32(header + 14, 40);
    put_u32(header + 18, width);
    put_u32(header + 22, 0u - height);
    header[26] = 1;
    header[28] = 24;
    put_u32(header + 34, size);
    return (uint32_t)stride;
}

void capture_bmp_row(unsigned char *row, const unsigned char *pixels,
    uint32_t width, uint32_t stride)
{
    for (uint32_t x = 0; x < width; ++x)
        memcpy(row + (size_t)x * 3, pixels + (size_t)x * 4, 3);
    memset(row + (size_t)width * 3, 0, stride - width * 3);
}
