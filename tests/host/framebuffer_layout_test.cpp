// Host tests of framebuffer::validate (include/kernel/framebuffer_layout.hpp):
// FB1a's acceptance cases in docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md --
// zero dimensions, undersized pitch and span, overflow, narrowing, padding
// and invalid masks -- plus the proof that validation never reads the pixels.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sys/mman.h>
#include <vector>

#include "kernel/framebuffer_layout.hpp"

namespace {

using framebuffer::Format;
using framebuffer::Reject;

int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "framebuffer-layout-test: FAIL %s\n", what);
        std::exit(1);
    }
}

// A plausible address that is never dereferenced by these cases.
void* const kAddress = reinterpret_cast<void*>(uintptr_t{0xffff800080000000ull});

// What QEMU's standard VGA hands over: 1280x800, XRGB8888, tight pitch.
boot::FramebufferInfo good() {
    boot::FramebufferInfo info = {};
    info.available = true;
    info.address = kAddress;
    info.width = 1280;
    info.height = 800;
    info.pitch = 1280 * 4;
    info.bpp = 32;
    info.memory_model = framebuffer::kMemoryModelRgb;
    info.red_mask_size = 8;
    info.red_mask_shift = 16;
    info.green_mask_size = 8;
    info.green_mask_shift = 8;
    info.blue_mask_size = 8;
    info.blue_mask_shift = 0;
    info.region_bytes = 16u * 1024u * 1024u;
    return info;
}

Reject reason_of(const boot::FramebufferInfo& info) {
    return framebuffer::validate(info).reason;
}

void accepts_the_common_layout() {
    const framebuffer::Result result = framebuffer::validate(good());
    check(result.reason == Reject::none, "good descriptor accepted");
    check(result.layout.width == 1280 && result.layout.height == 800, "geometry");
    check(result.layout.pitch == 5120 && result.layout.bpp == 32, "pitch and depth");
    check(result.layout.format == Format::xrgb8888, "format xrgb8888");
    check(result.layout.visible_bytes == 5120ull * 800ull, "visible bytes");
    check(result.layout.mapped_bytes == 16ull * 1024ull * 1024ull, "mapped bytes from region");
}

void rejects_missing_or_empty() {
    boot::FramebufferInfo info = good();
    info.available = false;
    check(reason_of(info) == Reject::unavailable, "unavailable");

    info = good();
    info.address = nullptr;
    check(reason_of(info) == Reject::null_address, "null address");

    info = good();
    info.width = 0;
    check(reason_of(info) == Reject::zero_dimension, "zero width");
    info = good();
    info.height = 0;
    check(reason_of(info) == Reject::zero_dimension, "zero height");
    info = good();
    info.pitch = 0;
    check(reason_of(info) == Reject::zero_dimension, "zero pitch");
}

void handles_pitch() {
    boot::FramebufferInfo info = good();
    info.pitch = 1280 * 4 - 4;
    check(reason_of(info) == Reject::pitch_too_small, "pitch one pixel short");

    info = good();
    info.pitch = 1280 * 4 + 2;
    check(reason_of(info) == Reject::misaligned_pitch, "pitch not a pixel multiple");

    // Padded rows are normal (a 1366-wide mode on a 1408-pixel stride).
    info = good();
    info.width = 1366;
    info.height = 768;
    info.pitch = 1408 * 4;
    const framebuffer::Result padded = framebuffer::validate(info);
    check(padded.reason == Reject::none, "padded pitch accepted");
    check(padded.layout.pitch == 5632 && padded.layout.width == 1366, "padded geometry kept");
    check(padded.layout.visible_bytes == 5632ull * 768ull, "padded visible bytes use pitch");
}

void handles_depth_and_masks() {
    boot::FramebufferInfo info = good();
    info.bpp = 24;
    check(reason_of(info) == Reject::unsupported_depth, "24 bpp not yet supported");
    info.bpp = 16;
    check(reason_of(info) == Reject::unsupported_depth, "16 bpp not yet supported");

    info = good();
    info.memory_model = 0;
    check(reason_of(info) == Reject::unsupported_memory_model, "memory model 0");

    info = good();
    info.green_mask_size = 0;
    check(reason_of(info) == Reject::invalid_masks, "empty channel");

    info = good();
    info.red_mask_shift = 28;
    check(reason_of(info) == Reject::invalid_masks, "channel past the pixel");

    info = good();
    info.green_mask_shift = 12;
    check(reason_of(info) == Reject::invalid_masks, "overlapping channels");

    info = good();
    info.red_mask_size = 255;
    check(reason_of(info) == Reject::invalid_masks, "absurd channel size");

    // BGR is accepted and named, so the caller can warn; FB5 converts to it.
    info = good();
    info.red_mask_shift = 0;
    info.blue_mask_shift = 16;
    const framebuffer::Result bgr = framebuffer::validate(info);
    check(bgr.reason == Reject::none, "xbgr8888 accepted");
    check(bgr.layout.format == Format::xbgr8888, "xbgr8888 reported as such");

    // Valid, non-overlapping, but no layout the writers know (10-bit channels).
    info = good();
    info.red_mask_size = 10;
    info.red_mask_shift = 20;
    info.green_mask_size = 10;
    info.green_mask_shift = 10;
    info.blue_mask_size = 10;
    info.blue_mask_shift = 0;
    check(reason_of(info) == Reject::unsupported_format, "x2rgb10 rejected");
}

void handles_overflow_and_narrowing() {
    boot::FramebufferInfo info = good();
    info.width = UINT64_MAX / 2;
    info.pitch = UINT64_MAX;
    check(reason_of(info) == Reject::size_overflow, "row bytes overflow");

    info = good();
    info.pitch = uint64_t{1} << 40;
    info.height = uint64_t{1} << 30;
    check(reason_of(info) == Reject::size_overflow, "pitch * height overflow");

    // Each field fits 64 bits, but the ABI carries 32.
    info = good();
    info.width = uint64_t{1} << 32;
    info.pitch = (uint64_t{1} << 32) * 4;
    info.height = 1;
    info.region_bytes = 0;
    check(reason_of(info) == Reject::exceeds_abi, "width past 32 bits");

    // 16384 x 16384 x 4 = 1 GiB fits; 32768 x 32768 x 4 = 4 GiB does not.
    info = good();
    info.width = 32768;
    info.height = 32768;
    info.pitch = 32768 * 4;
    info.region_bytes = 0;
    check(reason_of(info) == Reject::exceeds_abi, "visible bytes past 32 bits");
    info.width = 16384;
    info.height = 16384;
    info.pitch = 16384 * 4;
    check(reason_of(info) == Reject::none, "1 GiB mode fits the ABI");

    info = good();
    info.address = reinterpret_cast<void*>(uintptr_t{UINT64_MAX - 4096});
    check(reason_of(info) == Reject::address_overflow, "span wraps the address space");
}

void handles_the_mapped_span() {
    boot::FramebufferInfo info = good();
    info.region_bytes = 0;
    const framebuffer::Result no_region = framebuffer::validate(info);
    check(no_region.reason == Reject::none, "no region accepted");
    check(no_region.layout.mapped_bytes == no_region.layout.visible_bytes,
        "no region maps the visible mode only");

    info = good();
    info.region_bytes = 1280ull * 4ull * 800ull - 1;
    check(reason_of(info) == Reject::mapped_too_small, "region shorter than the mode");

    info = good();
    info.region_bytes = 1280ull * 4ull * 800ull;
    check(reason_of(info) == Reject::none, "region exactly the mode");
}

// The address points at a page with no access: if validate read a pixel the
// test would die with SIGSEGV instead of reporting a reason.
void never_touches_the_pixels() {
    const long page = 4096;
    void* guarded = mmap(nullptr, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(guarded != MAP_FAILED, "guard page");

    boot::FramebufferInfo info = good();
    info.address = guarded;
    info.width = 16;
    info.height = 16;
    info.pitch = 16 * 4;
    info.region_bytes = 0;
    check(reason_of(info) == Reject::none, "accepted without reading pixels");
    info.pitch = 4;
    check(reason_of(info) == Reject::pitch_too_small, "rejected without reading pixels");
    info.pitch = 64;
    info.memory_model = 7;
    check(reason_of(info) == Reject::unsupported_memory_model, "bad model without reading pixels");

    munmap(guarded, page);
}

// adopt() is what every writer trusts: accepted keeps the descriptor drawable
// with the established span; rejected turns it off and leaves the delivered
// fields for the boot log.
void adopt_sets_the_single_gate() {
    boot::FramebufferInfo info = good();
    info.delivered = true;
    info.mapped_bytes = 1;
    check(framebuffer::adopt(info).reason == Reject::none, "adopt accepts");
    check(info.available, "accepted stays available");
    check(info.mapped_bytes == 16ull * 1024ull * 1024ull, "accepted mapped bytes from region");

    info = good();
    info.delivered = true;
    info.region_bytes = 0;
    check(framebuffer::adopt(info).reason == Reject::none, "adopt accepts without region");
    check(info.mapped_bytes == 1280ull * 4ull * 800ull, "no region maps the visible mode");

    info = good();
    info.delivered = true;
    info.pitch = 16;
    info.mapped_bytes = 123;
    check(framebuffer::adopt(info).reason == Reject::pitch_too_small, "adopt reports the reason");
    check(!info.available, "rejected is not available");
    check(info.mapped_bytes == 0, "rejected maps nothing");
    check(info.delivered && info.width == 1280 && info.pitch == 16, "delivered fields kept for the log");

    // The boot log re-checks the delivered fields and gets the same verdict.
    boot::FramebufferInfo as_delivered = info;
    as_delivered.available = true;
    check(reason_of(as_delivered) == Reject::pitch_too_small, "re-check gives the same reason");

    // A BGR descriptor stays available; the caller warns.
    info = good();
    info.red_mask_shift = 0;
    info.blue_mask_shift = 16;
    const framebuffer::Result bgr = framebuffer::adopt(info);
    check(info.available && bgr.layout.format == Format::xbgr8888, "BGR adopted");
}

void names_every_reason() {
    for (int value = 0; value <= static_cast<int>(Reject::mapped_too_small); ++value) {
        const char* name = framebuffer::reject_name(static_cast<Reject>(value));
        check(name != nullptr && std::strcmp(name, "unknown") != 0, "reject name");
    }
    check(std::strcmp(framebuffer::format_name(Format::xbgr8888), "xbgr8888") == 0, "format name");
}


// --- FB5: the shared pixel format -------------------------------------------

// The eight colour bars and what each scanout stores for them, byte by byte in
// memory order (little endian: byte 0 is the low byte).
struct Bar {
    uint32_t xrgb;
    uint8_t xrgb_bytes[4];
    uint8_t xbgr_bytes[4];
};

const Bar kBars[] = {
    {0x00FFFFFFu, {0xFF, 0xFF, 0xFF, 0x00}, {0xFF, 0xFF, 0xFF, 0x00}},  // white
    {0x00FFFF00u, {0x00, 0xFF, 0xFF, 0x00}, {0xFF, 0xFF, 0x00, 0x00}},  // yellow
    {0x0000FFFFu, {0xFF, 0xFF, 0x00, 0x00}, {0x00, 0xFF, 0xFF, 0x00}},  // cyan
    {0x0000FF00u, {0x00, 0xFF, 0x00, 0x00}, {0x00, 0xFF, 0x00, 0x00}},  // green
    {0x00FF00FFu, {0xFF, 0x00, 0xFF, 0x00}, {0xFF, 0x00, 0xFF, 0x00}},  // magenta
    {0x00FF0000u, {0x00, 0x00, 0xFF, 0x00}, {0xFF, 0x00, 0x00, 0x00}},  // red
    {0x000000FFu, {0xFF, 0x00, 0x00, 0x00}, {0x00, 0x00, 0xFF, 0x00}},  // blue
    {0x00000000u, {0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00}},  // black
};

bool bytes_equal(uint32_t pixel, const uint8_t expected[4]) {
    uint8_t bytes[4];
    std::memcpy(bytes, &pixel, 4);
    return std::memcmp(bytes, expected, 4) == 0;
}

void colour_bars_pack_per_format() {
    for (const Bar& bar : kBars) {
        check(bytes_equal(framebuffer::to_scanout(Format::xrgb8888, bar.xrgb), bar.xrgb_bytes), "bar in XRGB");
        check(bytes_equal(framebuffer::to_scanout(Format::xbgr8888, bar.xrgb), bar.xbgr_bytes), "bar in XBGR");
    }
    // The unused top byte passes through untouched.
    check(framebuffer::to_scanout(Format::xbgr8888, 0xAB123456u) == 0xAB563412u, "top byte kept");
    check(framebuffer::to_scanout(Format::unknown, 0x00123456u) == 0x00123456u, "unknown is XRGB");
}

void channel_ramps_convert() {
    // Every value of each channel alone, through convert_row.
    for (int channel = 0; channel < 3; ++channel) {
        uint32_t source[256];
        uint32_t destination[256];
        for (uint32_t value = 0; value < 256; ++value) {
            source[value] = value << (channel * 8);
        }
        framebuffer::convert_row(Format::xbgr8888, destination, source, 256);
        for (uint32_t value = 0; value < 256; ++value) {
            const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&destination[value]);
            // XRGB's byte 0 is blue, byte 2 red; XBGR swaps them, green stays.
            const int expected_byte = channel == 1 ? 1 : 2 - channel;
            for (int byte = 0; byte < 4; ++byte) {
                check(bytes[byte] == (byte == expected_byte ? value : 0u), "ramp byte");
            }
        }
    }
}

void format_of_and_describe_agree() {
    boot::FramebufferInfo info = good();
    check(framebuffer::format_of(info) == Format::xrgb8888, "format_of XRGB");
    framebuffer::describe(info, Format::xbgr8888);
    check(framebuffer::format_of(info) == Format::xbgr8888, "describe XBGR");
    check(framebuffer::validate(info).layout.format == Format::xbgr8888, "validate agrees");
    framebuffer::describe(info, Format::xrgb8888);
    check(framebuffer::format_of(info) == Format::xrgb8888, "describe XRGB");
    framebuffer::describe(info, Format::unknown);
    check(framebuffer::format_of(info) == Format::xrgb8888, "unknown described as XRGB");
    info.bpp = 24;
    check(framebuffer::format_of(info) == Format::unknown, "24 bpp is not a known format yet");
    info = good();
    info.red_mask_shift = 24;
    check(framebuffer::format_of(info) == Format::unknown, "odd masks unknown");
}

constexpr uint32_t kGuard = 0x5A5A5A5Au;

// A destination of `rows` rows of `pitch_pixels`, with a guard row above and
// below and the padding past `width` filled with the guard too.
struct Surface {
    uint32_t pitch_pixels;
    uint32_t rows;
    std::vector<uint32_t> memory;
    Surface(uint32_t pitch, uint32_t height)
        : pitch_pixels(pitch), rows(height), memory((height + 2u) * pitch, kGuard) {}
    uint32_t* row(uint32_t y) { return memory.data() + (y + 1u) * pitch_pixels; }
    uint8_t* bytes(uint32_t x, uint32_t y) { return reinterpret_cast<uint8_t*>(row(y) + x); }
};

void copy_rect_case(Format format, uint32_t width, uint32_t height, uint32_t dest_pitch, uint32_t src_pitch,
    uint32_t x, uint32_t y, uint32_t rect_width, uint32_t rect_height, const char* what) {
    std::vector<uint32_t> source(src_pitch * height, 0);
    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t column = 0; column < width; ++column) {
            source[row * src_pitch + column] = kBars[(column + row) % 8].xrgb | ((row & 0xF) << 4);
        }
        for (uint32_t column = width; column < src_pitch; ++column) {
            source[row * src_pitch + column] = 0xEEEEEEEEu;  // source padding is never copied
        }
    }
    Surface destination(dest_pitch, height);
    framebuffer::copy_rect(format, destination.bytes(x, y), dest_pitch * 4u,
        reinterpret_cast<const uint8_t*>(source.data() + y * src_pitch + x), src_pitch * 4u,
        rect_width, rect_height);

    for (uint32_t index = 0; index < dest_pitch; ++index) {
        check(destination.memory[index] == kGuard, what);
        check(destination.memory[(height + 1u) * dest_pitch + index] == kGuard, what);
    }
    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t column = 0; column < dest_pitch; ++column) {
            const bool inside = column >= x && column < x + rect_width && row >= y && row < y + rect_height;
            const uint32_t got = destination.row(row)[column];
            if (inside) {
                check(got == framebuffer::to_scanout(format, source[row * src_pitch + column]), what);
            } else {
                check(got == kGuard, what);
            }
        }
    }
}

void copy_rect_respects_both_pitches() {
    for (Format format : {Format::xrgb8888, Format::xbgr8888}) {
        // Full frame, no padding on either side (the single-span path).
        copy_rect_case(format, 13, 7, 13, 13, 0, 0, 13, 7, "full frame tight");
        // Full frame, padded destination pitch and a wider source pitch.
        copy_rect_case(format, 13, 7, 16, 20, 0, 0, 13, 7, "full frame padded");
        // Clipped damage at an odd offset and odd size.
        copy_rect_case(format, 13, 7, 16, 13, 3, 2, 5, 3, "clipped damage");
        // One pixel, one column, one row.
        copy_rect_case(format, 13, 7, 16, 13, 12, 6, 1, 1, "one pixel");
        copy_rect_case(format, 13, 7, 16, 13, 0, 0, 1, 7, "one column");
        copy_rect_case(format, 13, 7, 16, 13, 0, 4, 13, 1, "one row");
    }
}
} // namespace

int main() {
    accepts_the_common_layout();
    rejects_missing_or_empty();
    handles_pitch();
    handles_depth_and_masks();
    handles_overflow_and_narrowing();
    handles_the_mapped_span();
    never_touches_the_pixels();
    adopt_sets_the_single_gate();
    names_every_reason();
    colour_bars_pack_per_format();
    channel_ramps_convert();
    format_of_and_describe_agree();
    copy_rect_respects_both_pitches();
    std::printf("framebuffer-layout-test: ok (%d checks)\n", g_checks);
    return 0;
}
