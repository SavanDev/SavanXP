// Host tests of the framebuffer present path (include/kernel/fb_present.hpp),
// FB3 in docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md. Two simulated buffers
// stand in for the DISPI aperture; after every present the buffer shown must
// equal the client's surface pixel for pixel, which is what catches a stale
// pixel across flips. Every present is also checked for its order: copies,
// then the store barrier, then the flip.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "kernel/fb_present.hpp"

namespace {

using fb_present::Rect;

int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "fb-present-test: FAIL %s\n", what);
        std::exit(1);
    }
}

constexpr uint32_t kWidth = 16;
constexpr uint32_t kHeight = 8;
constexpr uint64_t kBufferBytes = uint64_t{kWidth} * kHeight * 4u;

enum class Event { copy, order, show };

struct Machine {
    std::vector<uint32_t> aperture = std::vector<uint32_t>(kWidth * kHeight * 2u, 0);
    const std::vector<uint32_t>* source = nullptr;
    uint64_t shown_offset = 0;
    std::vector<Event> events;
    // Fails the copy with this index (counted from 1 since the last reset); 0 never.
    int fail_copy = 0;
    int copies = 0;
};

bool copy(void* context, uint64_t offset, const Rect& rect) {
    auto* machine = static_cast<Machine*>(context);
    machine->events.push_back(Event::copy);
    if (machine->fail_copy != 0 && ++machine->copies == machine->fail_copy) {
        // A copy that dies part way: its first row lands, the rest does not.
        const uint32_t base = static_cast<uint32_t>(offset / 4u);
        for (uint32_t x = rect.x; x < rect.x + rect.width; ++x) {
            machine->aperture[base + rect.y * kWidth + x] = (*machine->source)[rect.y * kWidth + x];
        }
        return false;
    }
    if (offset != 0 && offset != kBufferBytes) {
        return false;
    }
    if (rect.x + rect.width > kWidth || rect.y + rect.height > kHeight) {
        return false;
    }
    const uint32_t base = static_cast<uint32_t>(offset / 4u);
    for (uint32_t y = rect.y; y < rect.y + rect.height; ++y) {
        for (uint32_t x = rect.x; x < rect.x + rect.width; ++x) {
            machine->aperture[base + y * kWidth + x] = (*machine->source)[y * kWidth + x];
        }
    }
    return true;
}

void order(void* context) {
    static_cast<Machine*>(context)->events.push_back(Event::order);
}

void show(void* context, uint64_t offset) {
    auto* machine = static_cast<Machine*>(context);
    machine->events.push_back(Event::show);
    machine->shown_offset = offset;
}

fb_present::Ops ops_for(Machine& machine) {
    return {&machine, &copy, &order, &show};
}

bool shown_equals(const Machine& machine, const std::vector<uint32_t>& surface) {
    const uint32_t base = static_cast<uint32_t>(machine.shown_offset / 4u);
    for (uint32_t index = 0; index < kWidth * kHeight; ++index) {
        if (machine.aperture[base + index] != surface[index]) {
            return false;
        }
    }
    return true;
}

// The order every successful present keeps: at least one copy, every copy
// before the barrier, and the flip (when there is one) after it, last.
void check_order(const Machine& machine, bool expect_flip, const char* what) {
    const auto& events = machine.events;
    size_t index = 0;
    size_t copies = 0;
    while (index < events.size() && events[index] == Event::copy) {
        ++index;
        ++copies;
    }
    check(copies > 0, what);
    check(index < events.size() && events[index] == Event::order, what);
    ++index;
    if (expect_flip) {
        check(index < events.size() && events[index] == Event::show, what);
        ++index;
    }
    check(index == events.size(), what);
}

// Paints `rect` of the surface with a value unique to this frame.
void paint(std::vector<uint32_t>& surface, const Rect& rect, uint32_t frame) {
    for (uint32_t y = rect.y; y < rect.y + rect.height; ++y) {
        for (uint32_t x = rect.x; x < rect.x + rect.width; ++x) {
            surface[y * kWidth + x] = (frame << 16) | (y << 8) | x;
        }
    }
}

struct Fixture {
    Machine machine;
    fb_present::State state;
    std::vector<uint32_t> surface = std::vector<uint32_t>(kWidth * kHeight, 0);
    uint32_t frame = 1;

    explicit Fixture(bool double_buffered) {
        machine.source = &surface;
        fb_present::initialize(state);
        fb_present::set_buffers(state, double_buffered, kBufferBytes);
    }

    bool present(uint32_t surface_id, const Rect* rects, uint32_t count, const char* what) {
        machine.events.clear();
        const bool ok = fb_present::present_surface(
            state, ops_for(machine), surface_id, kWidth, kHeight, rects, count);
        if (ok) {
            check_order(machine, state.double_buffered, what);
            check(shown_equals(machine, surface), what);
        }
        return ok;
    }

    // Changes the surface inside `rects` and presents exactly that damage.
    void damage(uint32_t surface_id, std::vector<Rect> rects, const char* what) {
        ++frame;
        for (const Rect& rect : rects) {
            paint(surface, rect, frame);
        }
        check(present(surface_id, rects.data(), static_cast<uint32_t>(rects.size()), what), what);
    }

    void full(uint32_t surface_id, const char* what) {
        ++frame;
        paint(surface, {0, 0, kWidth, kHeight}, frame);
        check(present(surface_id, nullptr, 0, what), what);
    }
};

const Rect kLeft = {0, 0, 4, 4};
const Rect kRight = {12, 4, 4, 4};
const Rect kMiddle = {6, 2, 3, 3};

void alternating_disjoint_damage_leaves_no_stale_pixel() {
    Fixture fixture(true);
    fixture.full(1, "first full present");
    check(fixture.machine.shown_offset == kBufferBytes, "first flip shows the second buffer");
    for (int round = 0; round < 6; ++round) {
        fixture.damage(1, {kLeft}, "left damage");
        fixture.damage(1, {kRight}, "right damage");
        fixture.damage(1, {kMiddle, kLeft}, "two rects");
    }
    // Only the damage was copied: two previous rects at most plus the new ones.
    fixture.machine.events.clear();
    fixture.damage(1, {kRight}, "sparse copy");
    size_t copies = 0;
    for (Event event : fixture.machine.events) {
        copies += event == Event::copy ? 1u : 0u;
    }
    check(copies == 3, "previous two rects and the new one");
}

void full_and_partial_transitions() {
    Fixture fixture(true);
    fixture.full(1, "full");
    fixture.damage(1, {kLeft}, "partial after full");
    fixture.full(1, "full after partial");
    fixture.damage(1, {kRight}, "partial after second full");
    fixture.damage(1, {kMiddle}, "partial after partial");
    fixture.full(1, "full again");
    fixture.full(1, "full twice");
    fixture.damage(1, {kLeft}, "partial after two fulls");
}

void a_replaced_surface_gets_a_full_copy() {
    Fixture fixture(true);
    fixture.full(1, "surface 1");
    fixture.damage(1, {kLeft}, "surface 1 partial");
    // Surface 2 has other content everywhere and presents only a corner: the
    // back buffer holds surface 1, so the whole of surface 2 must be copied.
    fixture.frame += 10;
    paint(fixture.surface, {0, 0, kWidth, kHeight}, fixture.frame);
    check(fixture.present(2, &kRight, 1, "another surface"), "another surface presented");
    fixture.damage(2, {kLeft}, "surface 2 partial");
}

void a_released_surface_forgets_its_damage() {
    Fixture fixture(true);
    fixture.full(1, "before release");
    fixture.damage(1, {kLeft}, "before release partial");
    fb_present::forget_surface(fixture.state, 2);
    check(!fixture.state.previous_full, "another surface's release keeps the history");
    fb_present::forget_surface(fixture.state, 1);
    check(fixture.state.previous_full, "own release forgets it");
    // The same id reused by a new surface with other content.
    fixture.frame += 10;
    paint(fixture.surface, {0, 0, kWidth, kHeight}, fixture.frame);
    check(fixture.present(1, &kMiddle, 1, "reused id"), "reused id presented");
}

void session_release_and_new_buffers() {
    Fixture fixture(true);
    fixture.full(1, "session one");
    fixture.damage(1, {kLeft}, "session one partial");
    // The session ends: one buffer at 0, which the console writes over.
    fb_present::set_buffers(fixture.state, false, 0);
    fixture.machine.shown_offset = 0;
    for (uint32_t& pixel : fixture.machine.aperture) {
        pixel = 0xDEADu;
    }
    // A new session double buffers again: nothing of the old one is trusted.
    fb_present::set_buffers(fixture.state, true, kBufferBytes);
    check(fixture.state.previous_full && fixture.state.front_offset == 0, "fresh buffers");
    fixture.frame += 10;
    paint(fixture.surface, {0, 0, kWidth, kHeight}, fixture.frame);
    check(fixture.present(1, &kLeft, 1, "after new session"), "after new session");
    fixture.damage(1, {kRight}, "after new session, partial");
}

void presents_outside_the_tracking_reset_it() {
    Fixture fixture(true);
    fixture.full(1, "tracked");
    fixture.damage(1, {kLeft}, "tracked partial");

    // GPU_IOC_PRESENT: a whole frame, flipped, then forgotten.
    ++fixture.frame;
    paint(fixture.surface, {0, 0, kWidth, kHeight}, fixture.frame);
    fixture.machine.events.clear();
    check(fb_present::present_frame(fixture.state, ops_for(fixture.machine), kWidth, kHeight), "frame");
    check_order(fixture.machine, true, "frame order");
    check(shown_equals(fixture.machine, fixture.surface), "frame shown");
    check(fixture.state.previous_full, "frame forgets the history");
    fixture.damage(1, {kRight}, "partial after frame");

    // GPU_IOC_PRESENT_REGION: written on the shown buffer, no flip.
    ++fixture.frame;
    paint(fixture.surface, kMiddle, fixture.frame);
    const uint64_t shown_before = fixture.machine.shown_offset;
    fixture.machine.events.clear();
    check(fb_present::present_shown(fixture.state, ops_for(fixture.machine), kMiddle), "region");
    check_order(fixture.machine, false, "region order");
    check(fixture.machine.shown_offset == shown_before, "region does not flip");
    check(shown_equals(fixture.machine, fixture.surface), "region shown");
    check(fixture.state.previous_full, "region forgets the history");
    fixture.damage(1, {kLeft}, "partial after region");
    fixture.damage(1, {kMiddle}, "partial after partial after region");
}

void a_failed_copy_does_not_flip_and_forgets() {
    Fixture fixture(true);
    fixture.full(1, "before failure");
    fixture.damage(1, {kLeft}, "before failure partial");
    const uint64_t shown_before = fixture.machine.shown_offset;

    ++fixture.frame;
    paint(fixture.surface, kRight, fixture.frame);
    paint(fixture.surface, kMiddle, fixture.frame);
    const Rect rects[2] = {kRight, kMiddle};
    fixture.machine.fail_copy = 2;
    fixture.machine.copies = 0;
    fixture.machine.events.clear();
    check(!fb_present::present_surface(
              fixture.state, ops_for(fixture.machine), 1, kWidth, kHeight, rects, 2),
        "the present fails");
    fixture.machine.fail_copy = 0;
    check(fixture.machine.shown_offset == shown_before, "no flip after a failed copy");
    for (Event event : fixture.machine.events) {
        check(event == Event::copy, "nothing but copies before the failure");
    }
    check(fixture.state.previous_full, "a failure forgets the history");
    // The back buffer now has half a frame; the next present must cover it.
    fixture.damage(1, {kLeft}, "after the failure");
    fixture.damage(1, {kMiddle}, "after the failure, again");
}

void the_single_buffer_path() {
    Fixture fixture(false);
    fixture.full(1, "single full");
    check(fixture.machine.shown_offset == 0, "single never flips");
    fixture.damage(1, {kLeft}, "single partial");
    fixture.damage(1, {kRight, kMiddle}, "single two rects");
    check(fixture.state.front_offset == 0 && fixture.state.back_offset == 0, "single offsets");
}

void rectangles_outside_the_surface_are_skipped() {
    Fixture fixture(true);
    fixture.full(1, "before noise");
    ++fixture.frame;
    paint(fixture.surface, kLeft, fixture.frame);
    const Rect rects[3] = {{kWidth, 0, 2, 2}, kLeft, {0, 0, 0, 5}};
    check(fixture.present(1, rects, 3, "noise skipped"), "noise skipped");
    fixture.damage(1, {kRight}, "after noise");
}

void the_timeline() {
    fb_present::State state;
    fb_present::initialize(state);
    uint64_t retired = 99;
    check(fb_present::wait(state, 0, retired) && retired == 0, "wait for nothing");
    check(!fb_present::wait(state, 1, retired), "a sequence never submitted");

    check(fb_present::retire(state, 0) == 1, "first sequence");
    check(fb_present::retire(state, 2) == 2, "the next one as a cookie");
    check(fb_present::retire(state, 7) == 3, "a cookie that is not next is ignored");
    check(state.submitted == 3 && state.retired == 3, "retired as it returns");
    check(fb_present::wait(state, 2, retired) && retired == 3, "an older sequence");
    check(fb_present::wait(state, 3, retired) && retired == 3, "the newest");
    check(!fb_present::wait(state, 4, retired), "one ahead");
}

} // namespace

int main() {
    alternating_disjoint_damage_leaves_no_stale_pixel();
    full_and_partial_transitions();
    a_replaced_surface_gets_a_full_copy();
    a_released_surface_forgets_its_damage();
    session_release_and_new_buffers();
    presents_outside_the_tracking_reset_it();
    a_failed_copy_does_not_flip_and_forgets();
    the_single_buffer_path();
    rectangles_outside_the_surface_are_skipped();
    the_timeline();
    std::printf("fb-present-test: %d checks passed\n", g_checks);
    return 0;
}
