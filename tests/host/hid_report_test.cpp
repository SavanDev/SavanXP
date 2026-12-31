// Host tests for the USB HID report descriptor parser (kernel/usb/hid_report.cpp):
// standard boot keyboard, 3-button mouse, multi-report-ID tablet, bit-field
// sign/zero extension, and adversarial/malformed descriptors under ASan+UBSan+LSan.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "hid_types.hpp"
#include "hid_report.h"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"

namespace {
int g_checks = 0;

void check(bool ok, const char* why) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "hid-report-test: FAIL %s\n", why);
        std::exit(1);
    }
}
} // namespace

namespace heap {
void* allocate(size_t size, size_t) { return std::malloc(size); }
void free(void* p) { std::free(p); }
} // namespace heap

namespace console {
void printf(const char*, ...) {}
} // namespace console

namespace {

void drain_all(const uint8_t* desc, int len, enum hid_kind kind) {
    hid_data* d = hid_start_parse(desc, len, kind);
    check(d != nullptr, "hid_start_parse succeeds");
    hid_item item = {};
    int guard = 0;
    while (hid_get_item(d, &item) > 0 && ++guard < 8192) {
    }
    hid_end_parse(d);
}

void test_boot_keyboard() {
    static const uint8_t kKbd[] = {
        0x05, 0x01, // Usage Page (Generic Desktop)
        0x09, 0x06, // Usage (Keyboard)
        0xa1, 0x01, // Collection (Application)
        0x05, 0x07, //   Usage Page (Keyboard/Keypad)
        0x19, 0xe0, //   Usage Minimum (Left Control)
        0x29, 0xe7, //   Usage Maximum (Right GUI)
        0x15, 0x00, //   Logical Minimum (0)
        0x25, 0x01, //   Logical Maximum (1)
        0x75, 0x01, //   Report Size (1)
        0x95, 0x08, //   Report Count (8)
        0x81, 0x02, //   Input (Data,Var,Abs)
        0x95, 0x01, //   Report Count (1)
        0x75, 0x08, //   Report Size (8)
        0x81, 0x01, //   Input (Const)
        0x95, 0x05, //   Report Count (5)
        0x75, 0x01, //   Report Size (1)
        0x05, 0x08, //   Usage Page (LEDs)
        0x19, 0x01, //   Usage Minimum (Num Lock)
        0x29, 0x05, //   Usage Maximum (Kana)
        0x91, 0x02, //   Output (Data,Var,Abs)
        0x95, 0x01, //   Report Count (1)
        0x75, 0x03, //   Report Size (3)
        0x91, 0x01, //   Output (Const)
        0x95, 0x06, //   Report Count (6)
        0x75, 0x08, //   Report Size (8)
        0x15, 0x00, //   Logical Minimum (0)
        0x25, 0x65, //   Logical Maximum (101)
        0x05, 0x07, //   Usage Page (Keyboard/Keypad)
        0x19, 0x00, //   Usage Minimum (0)
        0x29, 0x65, //   Usage Maximum (101)
        0x81, 0x00, //   Input (Data,Ary,Abs)
        0xc0,       // End Collection
    };
    check(hid_is_collection(kKbd, sizeof(kKbd), 0, HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_KEYBOARD)) != 0,
          "boot keyboard collection detected");
    check(hid_report_size(kKbd, sizeof(kKbd), hid_input, 0) == 8, "keyboard input report size == 8");
    check(hid_report_size(kKbd, sizeof(kKbd), hid_output, 0) == 1, "keyboard output report size == 1");

    hid_location loc = {};
    uint32_t flags = 0;
    check(hid_locate(kKbd, sizeof(kKbd), HID_USAGE2(HUP_KEYBOARD, 0xe0), 0, hid_input, &loc, &flags) != 0,
          "locate Left Control modifier");
    check(loc.pos == 0 && loc.size == 1 && loc.count == 1, "Left Control at bit 0, size 1");
    check(hid_locate(kKbd, sizeof(kKbd), HID_USAGE2(HUP_LED, 0x02), 0, hid_output, &loc, &flags) != 0,
          "locate Caps Lock LED");
    check(loc.pos == 1 && loc.size == 1, "Caps Lock LED at bit 1");

    uint8_t report[8] = {0x05, 0, 0x04, 0, 0, 0, 0, 0};
    loc = {1, 1, 0};
    check(hid_get_udata(report, sizeof(report), &loc) == 1, "Left Ctrl pressed");
    loc = {1, 1, 2};
    check(hid_get_udata(report, sizeof(report), &loc) == 1, "Left Alt pressed");
}

void test_mouse_and_multi_report_tablet() {
    static const uint8_t kMouse[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, // Generic Desktop / Mouse / Collection
        0x09, 0x01, 0xa1, 0x00,             // Pointer / Physical
        0x85, 0x01,                         // Report ID 1
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, // Buttons 1..3
        0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
        0x95, 0x01, 0x75, 0x05, 0x81, 0x01, // 5-bit padding
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, // X, Y
        0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
        0x85, 0x02,                         // Report ID 2 (12-bit abs)
        0x09, 0x30, 0x16, 0x01, 0xf8, 0x26, 0xff, 0x07,
        0x75, 0x0c, 0x95, 0x01, 0x81, 0x02,
        0xc0, 0xc0,
    };
    check(hid_report_size(kMouse, sizeof(kMouse), hid_input, 1) == 3, "mouse report ID 1 size == 3");
    check(hid_report_size(kMouse, sizeof(kMouse), hid_input, 2) == 2, "tablet report ID 2 size == 2");
    check(hid_get_id_of_collection(kMouse, sizeof(kMouse),
                                   HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_MOUSE), HCOLL_APPLICATION) == 0,
          "hid_get_id_of_collection finds mouse application collection");
    check(hid_get_id_of_collection(kMouse, sizeof(kMouse),
                                   HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_MOUSE), HCOLL_PHYSICAL) == -1,
          "hid_get_id_of_collection returns -1 when missing");

    hid_location lx = {}, ly = {};
    uint32_t flags = 0;
    check(hid_locate(kMouse, sizeof(kMouse), HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_X), 1, hid_input, &lx, &flags) != 0,
          "locate X in report 1");
    check(hid_locate(kMouse, sizeof(kMouse), HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_Y), 1, hid_input, &ly, &flags) != 0,
          "locate Y in report 1");
    uint8_t rpt1[3] = {0x01, 0xfb, 0x0a}; // X = -5, Y = +10
    check(hid_get_data(rpt1, sizeof(rpt1), &lx) == -5, "signed 8-bit X == -5");
    check(hid_get_data(rpt1, sizeof(rpt1), &ly) == 10, "signed 8-bit Y == +10");
    check(hid_get_udata(rpt1, sizeof(rpt1), &lx) == 0xfb, "unsigned 8-bit X == 0xfb");

    // 12-bit signed at unaligned bit offset 3: value = -256 (0xf00).
    uint8_t rpt2[3] = {0x00, 0x78, 0x00}; // bits [3..14] = 0xf00
    hid_location l12 = {12, 1, 3};
    check(hid_get_data(rpt2, sizeof(rpt2), &l12) == -256, "unaligned 12-bit sign extension == -256");
    check(hid_get_udata(rpt2, sizeof(rpt2), &l12) == 0xf00u, "unaligned 12-bit unsigned == 0xf00");
}

void test_malformed_and_edges() {
    hid_end_parse(nullptr);
    hid_item item = {};
    check(hid_get_item(nullptr, &item) == 0, "hid_get_item(nullptr) == 0");

    // Empty descriptor.
    drain_all(nullptr, 0, hid_all);

    // Truncated 1/2/4-byte short items and truncated long item (0xfe).
    const uint8_t trunc1[] = {0x05};
    const uint8_t trunc2[] = {0x06, 0x01};
    const uint8_t trunc4[] = {0x07, 0x01, 0x02};
    const uint8_t truncl[] = {0xfe, 0x10, 0x01, 0xaa};
    drain_all(trunc1, sizeof(trunc1), hid_all);
    drain_all(trunc2, sizeof(trunc2), hid_all);
    drain_all(trunc4, sizeof(trunc4), hid_all);
    drain_all(truncl, sizeof(truncl), hid_all);

    // Excessive PUSH (> MAXPUSH=4) and unmatched POP at level 0.
    const uint8_t deep_push[] = {0xa4, 0xa4, 0xa4, 0xa4, 0xa4, 0xa4, 0x81, 0x00};
    const uint8_t under_pop[] = {0xb4, 0xb4, 0x81, 0x00};
    drain_all(deep_push, sizeof(deep_push), hid_all);
    drain_all(under_pop, sizeof(under_pop), hid_all);

    // > MAXID (16) report IDs and > MAXUSAGE (64) usages + huge REPORT_COUNT/SIZE.
    std::vector<uint8_t> flood;
    for (int id = 1; id <= 20; ++id) {
        flood.push_back(0x85);
        flood.push_back(static_cast<uint8_t>(id));
        flood.push_back(0x75);
        flood.push_back(0x08);
        flood.push_back(0x95);
        flood.push_back(0x01);
        flood.push_back(0x81);
        flood.push_back(0x02);
    }
    for (int u = 0; u < 80; ++u) {
        flood.push_back(0x09);
        flood.push_back(static_cast<uint8_t>(u));
    }
    // REPORT_SIZE = 0, 32, 64, 255 and REPORT_COUNT = 3000 (> MAXLOCCNT=2048).
    const uint8_t sizes[] = {0x75, 0x00, 0x81, 0x00, 0x75, 0x20, 0x81, 0x00,
                             0x75, 0x40, 0x81, 0x00, 0x75, 0xff, 0x81, 0x00,
                             0x96, 0xb8, 0x0b, 0x75, 0x01, 0x81, 0x00};
    flood.insert(flood.end(), sizes, sizes + sizeof(sizes));
    drain_all(flood.data(), static_cast<int>(flood.size()), hid_all);

    // hid_get_data / hid_get_udata edge cases.
    uint8_t buf[4] = {0x12, 0x34, 0x56, 0x78};
    hid_location l0 = {0, 1, 0};
    hid_location l32 = {32, 1, 0};
    hid_location loob = {16, 1, 32};
    check(hid_get_udata(buf, sizeof(buf), &l0) == 0, "size 0 yields 0");
    check(hid_get_data(buf, sizeof(buf), &l0) == 0, "signed size 0 yields 0");
    check(hid_get_udata(buf, sizeof(buf), &l32) == 0x78563412u, "32-bit little-endian read");
    check(hid_get_udata(buf, sizeof(buf), &loob) == 0, "out-of-bounds bit offset yields 0");
}

} // namespace

int main() {
    test_boot_keyboard();
    test_mouse_and_multi_report_tablet();
    test_malformed_and_edges();
    std::printf("hid-report-test: PASS (%d checks)\n", g_checks);
    return 0;
}
