#pragma once

// How the firmware framebuffer backend presents a frame (FB3 in
// docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md): which buffer a copy goes to,
// what damage it has to repeat, in which order the copies, the store barrier
// and the flip happen, and what the present timeline promises. Pure: the
// hardware is reached through `Ops`, so the host test runs it against two
// simulated buffers and checks every frame for stale pixels and every present
// for its order.
//
// The contract, for every path below:
//   - A present returns only after its last read of the source. Retiring it
//     tells the producer it may reuse the source, nothing more.
//   - Before it returns, `order` has run after the last copy, so every store
//     of the frame is ordered ahead of the flip and of anything the caller
//     does next. With double buffering the flip (`show`) comes after it.
//   - Nothing here waits for the display: a retired present has been copied,
//     not scanned out. There is no refresh or vertical blank signal behind
//     the firmware framebuffer, and a DISPI flip is a register write that the
//     adapter applies when it applies it.

#include <stdint.h>

#include "abi/savanxp_abi.h"

namespace fb_present {

using Rect = savanxp_gpu_dirty_rect;

constexpr uint32_t kMaxRects = SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS;

struct Ops {
    void* context;
    // Copies `rect`, in source and screen coordinates alike, from the present's
    // source into the buffer that starts `buffer_offset` bytes into the
    // aperture. false aborts the present.
    bool (*copy)(void* context, uint64_t buffer_offset, const Rect& rect);
    // Orders every store before it ahead of everything after it
    // (arch::store_barrier on x86: write-combining stores are weakly ordered).
    void (*order)(void* context);
    // Makes the buffer at `buffer_offset` the one scanned out.
    void (*show)(void* context, uint64_t buffer_offset);
};

struct State {
    // Two buffers in the aperture, flipped by panning, or one.
    bool double_buffered;
    // Byte offsets of the buffer shown and the one composed into. Equal with a
    // single buffer.
    uint64_t front_offset;
    uint64_t back_offset;

    // The damage of the last tracked present. With two buffers the back one
    // holds the frame from two presents ago, so it gets this damage again as
    // well as the new one: any pixel that differs between then and now changed
    // in one of the two.
    Rect previous[kMaxRects];
    uint32_t previous_count;
    // The back buffer is wholly out of date, or nothing is known about it.
    bool previous_full;
    // Which surface `previous` is in coordinates of.
    uint32_t previous_surface;
    // The shown buffer holds `previous_surface` as of the last tracked
    // present. After the next flip it is the back buffer, and only then does
    // that present's damage describe all it lacks. A full copy made because
    // the back buffer was stale does not make the other buffer current.
    bool front_current;

    // The present timeline. Presents retire as they return.
    uint64_t next_sequence;
    uint64_t submitted;
    uint64_t retired;
};

// A fresh state: one buffer at offset 0, nothing known, no present yet.
void initialize(State& state);

// New buffers (a mode change, the panic console, the end of the session).
// Two buffers put the back one at `back_offset`; one puts both at 0. Forgets
// the damage history: the old buffers' contents mean nothing.
void set_buffers(State& state, bool double_buffered, uint64_t back_offset);

// The back buffer can no longer be trusted: the next tracked present copies
// the whole surface.
void forget(State& state);

// A surface went away; its damage coordinates mean nothing any more.
void forget_surface(State& state, uint32_t surface_id);

// Presents an imported surface of `width` x `height` (the screen's size).
// `rects == nullptr` or `rect_count == 0` is the whole surface; a rectangle
// outside the surface is skipped, as client noise. Single buffered, the damage
// goes straight to the shown buffer. Double buffered, the back buffer gets the
// previous and the new damage (or the whole surface when it is stale), then
// `order`, then `show`. A failed copy forgets the history and does not flip.
bool present_surface(State& state, const Ops& ops, uint32_t surface_id, uint32_t width, uint32_t height,
    const Rect* rects, uint32_t rect_count);

// A whole frame from outside the tracked path (GPU_IOC_PRESENT): composed into
// the back buffer and flipped like a full surface, then forgotten, because it
// is not in any surface's coordinates.
bool present_frame(State& state, const Ops& ops, uint32_t width, uint32_t height);

// A rectangle written onto the shown buffer (GPU_IOC_PRESENT_REGION). Never
// flips; forgets the history, since the shown buffer changed behind it.
bool present_shown(State& state, const Ops& ops, const Rect& rect);

// Retires a present that just returned and gives its sequence: `cookie` when
// it names the next one, the next one otherwise.
uint64_t retire(State& state, uint64_t cookie);

// GPU_IOC_WAIT_PRESENT: false for a sequence never submitted; otherwise it is
// already retired, and `retired` is the newest one.
bool wait(const State& state, uint64_t target, uint64_t& retired);

} // namespace fb_present
