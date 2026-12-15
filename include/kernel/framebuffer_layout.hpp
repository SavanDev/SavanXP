#pragma once

// One checked description of the framebuffer the bootloader handed over
// (FB1 in docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md). `validate` is pure: it
// reads the descriptor's fields and never the pixels behind `address`, so a
// rejected descriptor is diagnosed without touching its memory.

#include <stdint.h>

#include "boot/boot_info.hpp"

namespace framebuffer {

// The Limine protocol's only memory model: direct RGB with channel masks.
constexpr uint8_t kMemoryModelRgb = 1;

enum class Format : uint8_t {
    unknown = 0,
    // 32 bpp, blue in the low byte: the compositor's canonical surface format.
    xrgb8888,
    // 32 bpp, red in the low byte. Every writer composes in XRGB8888 and
    // converts on the way to the scanout (FB5): the console and the splash
    // when they pack a colour, fb_gpu at its final copy.
    xbgr8888,
};

enum class Reject : uint8_t {
    none = 0,
    unavailable,
    null_address,
    zero_dimension,
    unsupported_depth,
    unsupported_memory_model,
    invalid_masks,
    unsupported_format,
    pitch_too_small,
    misaligned_pitch,
    size_overflow,
    address_overflow,
    exceeds_abi,
    mapped_too_small,
};

struct Layout {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    Format format;
    // pitch * height: what the visible mode occupies.
    uint64_t visible_bytes;
    // What is established as mapped from `address`: the framebuffer region of
    // the memory map, or the visible mode alone when no region holds it.
    uint64_t mapped_bytes;
};

struct Result {
    Reject reason;
    // Filled only when `reason` is `none`.
    Layout layout;
};

Result validate(const boot::FramebufferInfo& info);

// Validates the boot descriptor once, before anything draws, and makes it
// what every writer trusts: accepted, `mapped_bytes` becomes the established
// span; rejected, `available` turns false and only serial output remains.
// The other fields are left as delivered, for the boot log.
Result adopt(boot::FramebufferInfo& info);

// A short stable name for a log line, e.g. "pitch_too_small".
const char* reject_name(Reject reason);
const char* format_name(Format format);

// The one description of a scanout's pixel format that every writer shares
// (FB5). The compositor, the applications and the kernel's own drawing work in
// XRGB8888; these turn it into what the scanout stores.

// The format a descriptor's masks name, without the rest of validate: for a
// writer handed a descriptor that adopt or a backend already accepted.
// `unknown` for anything that is not one of the formats above.
Format format_of(const boot::FramebufferInfo& info);

// Sets the memory model and masks that name `format`, for a geometry that
// comes from a backend rather than the bootloader (a DISPI mode is XRGB, as
// is virtio-gpu's B8G8R8X8). `unknown` is described as XRGB.
void describe(boot::FramebufferInfo& info, Format format);

// One XRGB8888 pixel as `format` stores it. The unused top byte is kept.
inline uint32_t to_scanout(Format format, uint32_t xrgb) {
    if (format != Format::xbgr8888) {
        return xrgb;
    }
    return (xrgb & 0xFF00FF00u) | ((xrgb >> 16) & 0xFFu) | ((xrgb & 0xFFu) << 16);
}

// `count` XRGB8888 pixels into `format`. Only stores to `destination`, which
// may be write-combining video memory that is slow to read.
void convert_row(Format format, uint32_t* destination, const uint32_t* source, uint32_t count);

// A `width` x `height` rectangle of XRGB8888 pixels into the scanout, each
// side with its own pitch in bytes. A scanout already in XRGB is a plain copy
// (one span when both sides are unpadded); another order converts each pixel.
void copy_rect(Format format, uint8_t* destination, uint32_t destination_pitch,
    const uint8_t* source, uint32_t source_pitch, uint32_t width, uint32_t height);

} // namespace framebuffer
