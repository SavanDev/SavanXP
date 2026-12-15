#include "kernel/fb_present.hpp"

namespace fb_present {
namespace {

bool rect_inside(const Rect& rect, uint32_t width, uint32_t height) {
    return rect.width != 0 && rect.height != 0 && rect.x < width && rect.y < height &&
           rect.width <= width - rect.x && rect.height <= height - rect.y;
}

bool copy_full(const Ops& ops, uint64_t offset, uint32_t width, uint32_t height) {
    const Rect all = {0, 0, width, height};
    return ops.copy(ops.context, offset, all);
}

bool copy_rects(const Ops& ops, uint64_t offset, uint32_t width, uint32_t height,
    const Rect* rects, uint32_t rect_count) {
    for (uint32_t index = 0; index < rect_count; ++index) {
        if (!rect_inside(rects[index], width, height)) {
            continue;
        }
        if (!ops.copy(ops.context, offset, rects[index])) {
            return false;
        }
    }
    return true;
}

void remember(State& state, uint32_t surface_id, const Rect* rects, uint32_t rect_count) {
    state.previous_surface = surface_id;
    if (rects == nullptr || rect_count == 0 || rect_count > kMaxRects) {
        state.previous_count = 0;
        state.previous_full = true;
        return;
    }
    for (uint32_t index = 0; index < rect_count; ++index) {
        state.previous[index] = rects[index];
    }
    state.previous_count = rect_count;
    state.previous_full = false;
}

// The end of every double-buffered present: stores ordered, then the flip,
// then the buffers trade places.
void flip(State& state, const Ops& ops) {
    ops.order(ops.context);
    ops.show(ops.context, state.back_offset);
    const uint64_t shown = state.back_offset;
    state.back_offset = state.front_offset;
    state.front_offset = shown;
}

} // namespace

void initialize(State& state) {
    state = {};
    state.previous_full = true;
    state.next_sequence = 1;
}

void set_buffers(State& state, bool double_buffered, uint64_t back_offset) {
    state.double_buffered = double_buffered;
    state.front_offset = 0;
    state.back_offset = double_buffered ? back_offset : 0;
    forget(state);
}

void forget(State& state) {
    state.previous_count = 0;
    state.previous_full = true;
    state.previous_surface = 0;
    state.front_current = false;
}

void forget_surface(State& state, uint32_t surface_id) {
    if (state.previous_surface == surface_id) {
        forget(state);
    }
}

bool present_surface(State& state, const Ops& ops, uint32_t surface_id, uint32_t width, uint32_t height,
    const Rect* rects, uint32_t rect_count) {
    const bool full_surface = rects == nullptr || rect_count == 0;

    if (!state.double_buffered) {
        const bool copied = full_surface
            ? copy_full(ops, state.front_offset, width, height)
            : copy_rects(ops, state.front_offset, width, height, rects, rect_count);
        if (!copied) {
            forget(state);
            return false;
        }
        ops.order(ops.context);
        return true;
    }

    const bool stale = full_surface || state.previous_full || state.previous_surface != surface_id ||
                       rect_count > kMaxRects;
    bool copied = false;
    if (stale) {
        copied = copy_full(ops, state.back_offset, width, height);
    } else {
        copied = copy_rects(ops, state.back_offset, width, height, state.previous, state.previous_count) &&
                 copy_rects(ops, state.back_offset, width, height, rects, rect_count);
    }
    if (!copied) {
        // Part of the back buffer may hold the new frame and part the old one:
        // no history describes it any more.
        forget(state);
        return false;
    }
    // The buffer the flip sends back was this surface as of the last present
    // only if it was current then; otherwise nothing describes it.
    const bool back_was_current = state.front_current && state.previous_surface == surface_id;
    flip(state, ops);
    if (back_was_current) {
        remember(state, surface_id, full_surface ? nullptr : rects, full_surface ? 0u : rect_count);
    } else {
        forget(state);
        state.previous_surface = surface_id;
    }
    state.front_current = true;
    return true;
}

bool present_frame(State& state, const Ops& ops, uint32_t width, uint32_t height) {
    if (!copy_full(ops, state.back_offset, width, height)) {
        forget(state);
        return false;
    }
    if (state.double_buffered) {
        flip(state, ops);
    } else {
        ops.order(ops.context);
    }
    forget(state);
    return true;
}

bool present_shown(State& state, const Ops& ops, const Rect& rect) {
    const bool copied = ops.copy(ops.context, state.front_offset, rect);
    // Even a failed copy may have written part of the shown buffer.
    forget(state);
    if (!copied) {
        return false;
    }
    ops.order(ops.context);
    return true;
}

uint64_t retire(State& state, uint64_t cookie) {
    const uint64_t sequence = cookie != 0 && cookie == state.next_sequence ? cookie : state.next_sequence;
    state.next_sequence = sequence + 1u;
    state.submitted = sequence;
    state.retired = sequence;
    return sequence;
}

bool wait(const State& state, uint64_t target, uint64_t& retired) {
    if (target != 0 && target > state.submitted) {
        return false;
    }
    retired = state.retired;
    return true;
}

} // namespace fb_present
