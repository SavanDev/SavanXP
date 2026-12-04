#pragma once

#include <stdint.h>

#define CAPTURE_BMP_HEADER_SIZE 54u

/* The input is a tightly packed top-down BGRX image. BMP stores padded BGR
 * rows. A negative height keeps the rows in the same order as the capture. */
uint32_t capture_bmp_header(unsigned char header[CAPTURE_BMP_HEADER_SIZE],
    uint32_t width, uint32_t height);
void capture_bmp_row(unsigned char *row, const unsigned char *pixels,
    uint32_t width, uint32_t stride);
