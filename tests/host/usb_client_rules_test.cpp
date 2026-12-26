// Host tests for USB client confinement scoping and concurrent interrupt slots
// (include/kernel/usb_client_rules.hpp, F4 of DRIVER_FRAMEWORK_ROADMAP.md).

#include <stdint.h>
#include <cstdio>
#include <cstring>

#include "kernel/usb_client_rules.hpp"

namespace {

int g_failures = 0;

void fail(const char* expr, int line) {
    std::fprintf(stderr, "usb_client_rules_test:%d: FAILED: %s\n", line, expr);
    ++g_failures;
}

#define CHECK(expr) do { if (!(expr)) fail(#expr, __LINE__); } while (0)

void test_scoping() {
    const uint8_t eps[] = {0x81u, 0x02u};

    // Endpoint membership (clear_halt & endpoint-scoped control).
    CHECK(usb::client::endpoint_allowed(eps, 2, 0x81u));
    CHECK(usb::client::endpoint_allowed(eps, 2, 0x02u));
    CHECK(!usb::client::endpoint_allowed(eps, 2, 0x83u));
    CHECK(!usb::client::endpoint_allowed(eps, 2, 0x00u));
    CHECK(!usb::client::endpoint_allowed(nullptr, 2, 0x81u));
    CHECK(!usb::client::endpoint_allowed(eps, 0, 0x81u));

    // Device-wide control requests (recipient = 0: SET_ADDRESS, SET_CONFIGURATION) refused.
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x00u, 0));
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x80u, 1));
    // Vendor device request (recipient = 0) refused.
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x40u, 1));
    // Recipient OTHER (3) and reserved recipients refused.
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x83u, 1));
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x84u, 1));

    // Interface-scoped requests: only the claimed interface number (low byte of wIndex) allowed.
    CHECK(usb::client::control_request_allowed(1, eps, 2, 0x81u, 0x0001u));
    CHECK(usb::client::control_request_allowed(1, eps, 2, 0x21u, 0x0501u));
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x81u, 0x0000u));
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x21u, 0x0002u));

    // Endpoint-scoped requests: only endpoints belonging to the claimed interface allowed.
    CHECK(usb::client::control_request_allowed(1, eps, 2, 0x82u, 0x0081u));
    CHECK(usb::client::control_request_allowed(1, eps, 2, 0x02u, 0x0002u));
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x82u, 0x0083u));
    CHECK(!usb::client::control_request_allowed(1, eps, 2, 0x02u, 0x0000u));
}

void test_concurrent_interrupt_slots() {
    usb::client::InterruptSlotTable table;
    table.reset();
    CHECK(table.active_count() == 0);

    uint8_t buf_a[8] = {};
    uint8_t buf_b[4] = {};
    auto* slot_a = table.acquire(0x1000u, 1u, 0x81u, buf_a, sizeof(buf_a));
    auto* slot_b = table.acquire(0x2000u, 5u, 0x82u, buf_b, sizeof(buf_b));
    CHECK(slot_a != nullptr && slot_b != nullptr && slot_a != slot_b);
    CHECK(table.active_count() == 2);

    // Stale generation or wrong endpoint must not complete either slot.
    const uint8_t stray[4] = {0xFF, 0xEE, 0xDD, 0xCC};
    CHECK(!table.complete(0x1000u, 2u, 0x81u, 0, 0, stray, sizeof(stray)));
    CHECK(!table.complete(0x1000u, 1u, 0x82u, 0, 0, stray, sizeof(stray)));
    CHECK(!slot_a->done && !slot_b->done);

    // Out-of-order completion: slot B completes first with truncation to capacity (4 bytes).
    const uint8_t payload_b[6] = {1, 2, 3, 4, 5, 6};
    CHECK(table.complete(0x2000u, 5u, 0x82u, 0, 0, payload_b, sizeof(payload_b)));
    CHECK(slot_b->done && slot_b->status == 0 && slot_b->actual == 4);
    CHECK(std::memcmp(buf_b, payload_b, 4) == 0);
    CHECK(!slot_a->done);

    // Slot A completes with error status: no bytes copied into buf_a.
    const uint8_t payload_a[4] = {9, 9, 9, 9};
    CHECK(table.complete(0x1000u, 1u, 0x81u, -5, 0, payload_a, sizeof(payload_a)));
    CHECK(slot_a->done && slot_a->status == -5 && slot_a->actual == 0);
    CHECK(buf_a[0] == 0);

    // Duplicate completion on an already-done slot is ignored.
    CHECK(!table.complete(0x1000u, 1u, 0x81u, 0, 0, payload_a, sizeof(payload_a)));

    // Timeout/cancel release prevents late callback from corrupting the caller buffer.
    table.release(slot_a);
    table.release(slot_b);
    CHECK(table.active_count() == 0);
    CHECK(!table.complete(0x1000u, 1u, 0x81u, 0, 0, payload_a, sizeof(payload_a)));

    // Exhausting all kMaxSyncInterrupts slots returns nullptr cleanly.
    usb::client::InterruptSlot* all[usb::client::kMaxSyncInterrupts] = {};
    for (size_t i = 0; i < usb::client::kMaxSyncInterrupts; ++i) {
        all[i] = table.acquire(0x3000u + i, 1u, 0x81u, buf_a, sizeof(buf_a));
        CHECK(all[i] != nullptr);
    }
    CHECK(table.active_count() == usb::client::kMaxSyncInterrupts);
    CHECK(table.acquire(0x4000u, 1u, 0x81u, buf_a, sizeof(buf_a)) == nullptr);
    for (size_t i = 0; i < usb::client::kMaxSyncInterrupts; ++i) {
        table.release(all[i]);
    }
    CHECK(table.active_count() == 0);
}

} // namespace

int main() {
    test_scoping();
    test_concurrent_interrupt_slots();
    if (g_failures != 0) {
        std::fprintf(stderr, "usb_client_rules_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("usb_client_rules_test: ok");
    return 0;
}
