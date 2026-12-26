/*
 * pnp_test.cpp -- Host test for D5 central PnP matching, orderly vs surprise
 * removal with Holder::handle, and generation-based event ring overflow.
 */

#include <stdint.h>
#include <cstdio>
#include <cstring>

#include "kernel/pnp_rules.hpp"

namespace {

int g_failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "pnp_test:%d: FAILED: %s\n", __LINE__, #expr); \
        ++g_failures; \
    } \
} while (0)

void test_central_binding() {
    pnp::DriverRegistry reg;

    static const pnp::MatchRule kGenericNet[] = {{pnp::kAnyId, pnp::kAnyId, 0x02, 0x00, pnp::kAnyClass}};
    static const pnp::MatchRule kRtl8139[] = {{0x10ec, 0x8139, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass}};
    static const pnp::MatchRule kTieA[] = {{0x1234, 0x5678, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass}};
    static const pnp::MatchRule kTieB[] = {{0x1234, 0x5678, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass}};

    CHECK(reg.register_driver({"generic_net", 10, kGenericNet, 1}));
    CHECK(reg.register_driver({"rtl8139", 5, kRtl8139, 1}));
    CHECK(reg.register_driver({"tie_a", 10, kTieA, 1}));
    CHECK(reg.register_driver({"tie_b", 10, kTieB, 1}));

    // Exact vendor+device beats generic class match even with lower priority.
    const pnp::DriverRecord* winner = nullptr;
    pnp::PciIdentity rtl = {0x10ec, 0x8139, 0x02, 0x00, 0x00};
    CHECK(reg.select_best(rtl, winner) == pnp::MatchStatus::matched);
    CHECK(winner != nullptr && std::strcmp(winner->name, "rtl8139") == 0);

    // Other NIC falls back to generic class match.
    pnp::PciIdentity other_nic = {0x8086, 0x100e, 0x02, 0x00, 0x00};
    CHECK(reg.select_best(other_nic, winner) == pnp::MatchStatus::matched);
    CHECK(winner != nullptr && std::strcmp(winner->name, "generic_net") == 0);

    // Unknown device returns no_match.
    pnp::PciIdentity unknown = {0xdead, 0xbeef, 0xff, 0x00, 0x00};
    CHECK(reg.select_best(unknown, winner) == pnp::MatchStatus::no_match);
    CHECK(winner == nullptr);

    // Exact tie is refused, never guessed.
    pnp::PciIdentity tied = {0x1234, 0x5678, 0x00, 0x00, 0x00};
    CHECK(reg.select_best(tied, winner) == pnp::MatchStatus::ambiguous);
    CHECK(winner == nullptr);

    // Subsystem matching (virtio transitional vs modern vs generic audio class).
    pnp::DriverRegistry virtio_reg;
    static const pnp::MatchRule kVirtioSound[] = {
        {0x1af4, 0x1059, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
        {0x1af4, pnp::kAnyId, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, 25},
    };
    static const pnp::MatchRule kAc97[] = {
        {pnp::kAnyId, pnp::kAnyId, 0x04, 0x01, pnp::kAnyClass},
    };
    CHECK(virtio_reg.register_driver({"virtio-sound", 100, kVirtioSound, 2}));
    CHECK(virtio_reg.register_driver({"ac97", 50, kAc97, 1}));

    // Modern virtio-sound with class 04/01 beats AC'97 (score 100 > 20).
    pnp::PciIdentity vs_modern = {0x1af4, 0x1059, 0x04, 0x01, 0x00, 0x1af4, 0x1100};
    CHECK(virtio_reg.select_best(vs_modern, winner) == pnp::MatchStatus::matched);
    CHECK(winner != nullptr && std::strcmp(winner->name, "virtio-sound") == 0);

    // Transitional virtio-sound matched by vendor + subsystem device (score 80 > 20).
    pnp::PciIdentity vs_trans = {0x1af4, 0x1018, 0x04, 0x01, 0x00, 0x1af4, 25};
    CHECK(virtio_reg.select_best(vs_trans, winner) == pnp::MatchStatus::matched);
    CHECK(winner != nullptr && std::strcmp(winner->name, "virtio-sound") == 0);

    // Intel ICH AC'97 matches ac97.
    pnp::PciIdentity ich_ac97 = {0x8086, 0x2415, 0x04, 0x01, 0x00, 0x8086, 0x0000};
    CHECK(virtio_reg.select_best(ich_ac97, winner) == pnp::MatchStatus::matched);
    CHECK(winner != nullptr && std::strcmp(winner->name, "ac97") == 0);
}

void test_orderly_and_surprise_removal() {
    // 1. Orderly removal refuses while handle or request is held, succeeds once dropped.
    pnp::RemovalTracker orderly;
    CHECK(orderly.acquire_holder(lifecycle::Holder::handle));
    CHECK(orderly.acquire_holder(lifecycle::Holder::request));
    CHECK(!orderly.request_orderly_remove());
    CHECK(orderly.phase == pnp::InstancePhase::started);
    CHECK(!orderly.resources_released);

    CHECK(orderly.release_holder(lifecycle::Holder::request));
    CHECK(!orderly.request_orderly_remove()); // handle still open
    CHECK(orderly.release_holder(lifecycle::Holder::handle));
    CHECK(orderly.request_orderly_remove());
    CHECK(orderly.phase == pnp::InstancePhase::stopped);
    CHECK(orderly.flush_attempted);
    CHECK(orderly.resources_released);
    // New opens refused after stop.
    CHECK(!orderly.acquire_holder(lifecycle::Holder::handle));

    // 2. Surprise removal while handle is open: no flush, blocks new opens,
    //    defers release until last handle closes.
    pnp::RemovalTracker surprise;
    CHECK(surprise.acquire_holder(lifecycle::Holder::handle));
    CHECK(surprise.acquire_holder(lifecycle::Holder::handle));
    surprise.trigger_surprise_remove();
    CHECK(surprise.phase == pnp::InstancePhase::removed_draining);
    CHECK(!surprise.flush_attempted);
    CHECK(!surprise.resources_released);
    CHECK(!surprise.acquire_holder(lifecycle::Holder::handle));

    CHECK(surprise.release_holder(lifecycle::Holder::handle));
    CHECK(surprise.phase == pnp::InstancePhase::removed_draining);
    CHECK(!surprise.resources_released);

    CHECK(surprise.release_holder(lifecycle::Holder::handle));
    CHECK(surprise.phase == pnp::InstancePhase::removed_freed);
    CHECK(surprise.resources_released);
}

void test_event_ring_and_overflow() {
    pnp::EventRing ring;
    for (uint64_t g = 1; g <= 5; ++g) {
        ring.push(g, static_cast<uint32_t>(10 + g), 1, 2, 0);
    }

    pnp::ChangeEvent out[8] = {};
    uint64_t cur = 0;
    bool overflow = false;
    CHECK(ring.read_since(2, out, 8, cur, overflow) == 3);
    CHECK(cur == 5 && !overflow);
    CHECK(out[0].generation == 3 && out[0].instance_id == 13);
    CHECK(out[2].generation == 5 && out[2].instance_id == 15);

    // Push past capacity so generation 2 falls off the ring.
    for (uint64_t g = 6; g <= 100; ++g) {
        ring.push(g, static_cast<uint32_t>(100 + g), 2, 3, 0);
    }
    const size_t total = ring.read_since(2, out, 8, cur, overflow);
    CHECK(cur == 100 && overflow && total == pnp::kEventRingCapacity);
    // Catching up from generation 98 has no overflow.
    CHECK(ring.read_since(98, out, 8, cur, overflow) == 2);
    CHECK(!overflow && out[0].generation == 99 && out[1].generation == 100);
}

} // namespace

int main() {
    test_central_binding();
    test_orderly_and_surprise_removal();
    test_event_ring_and_overflow();

    if (g_failures != 0) {
        std::fprintf(stderr, "pnp_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("pnp_test: ok");
    return 0;
}
