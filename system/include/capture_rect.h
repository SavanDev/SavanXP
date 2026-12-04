#pragma once

#include "sxgfx/gfx2d.h"

/* Coordinates have already been clamped to the current scanout by windowd.
 * A click or a line is empty. A rectangle includes both endpoint pixels. */
static inline struct sx_rect screen_capture_rect(int x0, int y0, int x1, int y1)
{
    int dx = x1 - x0;
    int dy = y1 - y0;
    if (dx == 0 || dy == 0) return (struct sx_rect){0};
    return (struct sx_rect){dx < 0 ? x1 : x0, dy < 0 ? y1 : y0,
        (dx < 0 ? -dx : dx) + 1, (dy < 0 ? -dy : dy) + 1};
}
