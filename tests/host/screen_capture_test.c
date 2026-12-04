#include <assert.h>
#include <string.h>

#include "bmp.h"
#include "capture_rect.h"

int main(void)
{
    const struct sx_rect forward = screen_capture_rect(0, 0, 639, 399);
    const struct sx_rect backward = screen_capture_rect(639, 399, 0, 0);
    assert(forward.x == 0 && forward.y == 0 && forward.width == 640 && forward.height == 400);
    assert(backward.x == forward.x && backward.y == forward.y &&
        backward.width == forward.width && backward.height == forward.height);
    assert(screen_capture_rect(4, 2, 4, 40).width == 0);
    assert(screen_capture_rect(4, 2, 25, 2).height == 0);

    unsigned char header[CAPTURE_BMP_HEADER_SIZE];
    assert(capture_bmp_header(header, 2, 3) == 8);
    assert(header[0] == 'B' && header[1] == 'M' && header[2] == 78 && header[10] == 54);
    assert(header[18] == 2 && header[22] == 253 && header[25] == 255);
    assert(header[26] == 1 && header[28] == 24 && header[34] == 24);
    assert(capture_bmp_header(header, 0, 3) == 0);
    assert(capture_bmp_header(header, 2, 0) == 0);
    assert(capture_bmp_header(header, INT32_MAX, 2) == 0);

    const unsigned char pixels[] = {0x12, 0x34, 0x56, 0xff, 0xab, 0xcd, 0xef, 0x77};
    const unsigned char expected[] = {0x12, 0x34, 0x56, 0xab, 0xcd, 0xef, 0, 0};
    unsigned char row[8];
    capture_bmp_row(row, pixels, 2, sizeof(row));
    assert(memcmp(row, expected, sizeof(row)) == 0);
    return 0;
}
