#pragma once

// Central Plug and Play match rules, removal state machine, and bounded
// generation-based device event ring (D5 of docs/roadmaps/open/DRIVERS_ROADMAP.md).
//
// Freestanding, zero hardware access so host tests (pnp-test) compile and
// exercise the exact same logic the kernel runs.

#include <stddef.h>
#include <stdint.h>

#include "kernel/lifecycle.hpp"

namespace pnp {

constexpr uint16_t kAnyId = 0xffffu;
constexpr uint8_t kAnyClass = 0xffu;

struct PciIdentity {
    uint16_t vendor_id = 0;
    uint16_t device_id = 0;
    uint8_t class_code = 0;
    uint8_t subclass = 0;
    uint8_t prog_if = 0;
    uint16_t subsystem_vendor_id = 0;
    uint16_t subsystem_device_id = 0;
};

struct MatchRule {
    uint16_t vendor_id = kAnyId;
    uint16_t device_id = kAnyId;
    uint8_t class_code = kAnyClass;
    uint8_t subclass = kAnyClass;
    uint8_t prog_if = kAnyClass;
    uint16_t subsystem_vendor_id = kAnyId;
    uint16_t subsystem_device_id = kAnyId;
};

// Returns specificity score (> 0 on match, 0 on no match):
//   exact vendor + device + subsystem device = 120
//   exact vendor + device = 100
//   exact vendor + subsystem device = 80 (e.g. transitional virtio-pci)
//   class + subclass + prog_if = 30
//   class + subclass = 20
//   class only = 10
int match_score(const MatchRule& rule, const PciIdentity& id);

struct DriverRecord {
    const char* name = nullptr;
    int priority = 0;
    const MatchRule* rules = nullptr;
    size_t rule_count = 0;
};

enum class MatchStatus : uint8_t {
    matched = 0,
    no_match = 1,
    ambiguous = 2, // two distinct drivers tied on (score, priority); refused, never guessed
};

constexpr size_t kMaxRegisteredDrivers = 32;

class DriverRegistry {
public:
    bool register_driver(const DriverRecord& driver);
    MatchStatus select_best(const PciIdentity& id, const DriverRecord*& out) const;
    size_t count() const { return count_; }

private:
    DriverRecord drivers_[kMaxRegisteredDrivers] = {};
    size_t count_ = 0;
};

// Orderly vs surprise removal state machine for a device instance (D5).
enum class InstancePhase : uint8_t {
    started = 0,
    quiescing = 1,
    stopped = 2,
    removed_draining = 3, // surprise-removed: detached from new opens, waiting for final holder
    removed_freed = 4,    // all holders dropped, final resources released
};

struct RemovalTracker {
    InstancePhase phase = InstancePhase::started;
    lifecycle::References refs;
    bool flush_attempted = false;
    bool resources_released = false;

    // New opens/requests are only allowed while started.
    bool acquire_holder(lifecycle::Holder h);
    // Dropping the last holder of a surprise-removed instance completes teardown.
    bool release_holder(lifecycle::Holder h);
    // Orderly removal: refuses if any handle or session is held; flushes and stops if quiet.
    bool request_orderly_remove();
    // Surprise removal: never attempts to flush nonexistent hardware; immediately
    // blocks new holders and releases resources once all existing holders drop.
    void trigger_surprise_remove();
};

// Bounded generation-based device change event ring (D5).
// Slow consumers whose `since_generation` fell behind the ring's oldest entry
// get `overflow = true` and must refresh a full snapshot.
constexpr size_t kEventRingCapacity = 64;

struct ChangeEvent {
    uint64_t generation = 0;
    uint32_t instance_id = 0;
    uint32_t kind = 0;
    uint32_t state = 0;
    uint32_t reason = 0;
};

class EventRing {
public:
    void push(uint64_t generation, uint32_t instance_id, uint32_t kind, uint32_t state, uint32_t reason);
    size_t read_since(uint64_t since_generation, ChangeEvent* out, size_t capacity,
        uint64_t& current_generation, bool& overflow) const;
    uint64_t latest_generation() const { return latest_gen_; }

private:
    ChangeEvent ring_[kEventRingCapacity] = {};
    size_t write_pos_ = 0;
    size_t count_ = 0;
    uint64_t latest_gen_ = 0;
};

} // namespace pnp
