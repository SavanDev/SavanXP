#include "kernel/pnp_rules.hpp"

namespace pnp {

int match_score(const MatchRule& rule, const PciIdentity& id) {
    if (rule.vendor_id != kAnyId && rule.vendor_id != id.vendor_id) {
        return 0;
    }
    if (rule.device_id != kAnyId && rule.device_id != id.device_id) {
        return 0;
    }
    if (rule.subsystem_vendor_id != kAnyId && rule.subsystem_vendor_id != id.subsystem_vendor_id) {
        return 0;
    }
    if (rule.subsystem_device_id != kAnyId && rule.subsystem_device_id != id.subsystem_device_id) {
        return 0;
    }
    if (rule.class_code != kAnyClass && rule.class_code != id.class_code) {
        return 0;
    }
    if (rule.subclass != kAnyClass && rule.subclass != id.subclass) {
        return 0;
    }
    if (rule.prog_if != kAnyClass && rule.prog_if != id.prog_if) {
        return 0;
    }
    if (rule.vendor_id != kAnyId && rule.device_id != kAnyId && rule.subsystem_device_id != kAnyId) {
        return 120;
    }
    if (rule.vendor_id != kAnyId && rule.device_id != kAnyId) {
        return 100;
    }
    if (rule.vendor_id != kAnyId && rule.subsystem_device_id != kAnyId) {
        return 80;
    }
    if (rule.class_code != kAnyClass && rule.subclass != kAnyClass && rule.prog_if != kAnyClass) {
        return 30;
    }
    if (rule.class_code != kAnyClass && rule.subclass != kAnyClass) {
        return 20;
    }
    if (rule.class_code != kAnyClass) {
        return 10;
    }
    return 0;
}

bool DriverRegistry::register_driver(const DriverRecord& driver) {
    if (driver.name == nullptr || driver.name[0] == '\0' || driver.rules == nullptr || driver.rule_count == 0) {
        return false;
    }
    if (count_ >= kMaxRegisteredDrivers) {
        return false;
    }
    drivers_[count_++] = driver;
    return true;
}

MatchStatus DriverRegistry::select_best(const PciIdentity& id, const DriverRecord*& out) const {
    out = nullptr;
    int best_score = 0;
    int best_priority = 0;
    const DriverRecord* best = nullptr;
    bool tied = false;

    for (size_t i = 0; i < count_; ++i) {
        int drv_score = 0;
        for (size_t r = 0; r < drivers_[i].rule_count; ++r) {
            const int s = match_score(drivers_[i].rules[r], id);
            if (s > drv_score) {
                drv_score = s;
            }
        }
        if (drv_score == 0) {
            continue;
        }
        if (best == nullptr || drv_score > best_score ||
            (drv_score == best_score && drivers_[i].priority > best_priority)) {
            best = &drivers_[i];
            best_score = drv_score;
            best_priority = drivers_[i].priority;
            tied = false;
        } else if (drv_score == best_score && drivers_[i].priority == best_priority) {
            tied = true;
        }
    }

    if (best == nullptr) {
        return MatchStatus::no_match;
    }
    if (tied) {
        return MatchStatus::ambiguous;
    }
    out = best;
    return MatchStatus::matched;
}

bool RemovalTracker::acquire_holder(lifecycle::Holder h) {
    if (phase != InstancePhase::started) {
        return false;
    }
    return refs.take(h);
}

bool RemovalTracker::release_holder(lifecycle::Holder h) {
    if (!refs.drop(h)) {
        return false;
    }
    if (phase == InstancePhase::removed_draining && !refs.held()) {
        phase = InstancePhase::removed_freed;
        resources_released = true;
    }
    return true;
}

bool RemovalTracker::request_orderly_remove() {
    if (phase != InstancePhase::started) {
        return false;
    }
    if (refs.held()) {
        return false;
    }
    phase = InstancePhase::quiescing;
    flush_attempted = true;
    phase = InstancePhase::stopped;
    resources_released = true;
    return true;
}

void RemovalTracker::trigger_surprise_remove() {
    if (phase == InstancePhase::removed_freed) {
        return;
    }
    // Surprise removal never flushes nonexistent hardware.
    flush_attempted = false;
    if (!refs.held()) {
        phase = InstancePhase::removed_freed;
        resources_released = true;
    } else {
        phase = InstancePhase::removed_draining;
        resources_released = false;
    }
}

void EventRing::push(uint64_t generation, uint32_t instance_id, uint32_t kind, uint32_t state, uint32_t reason) {
    ring_[write_pos_] = {generation, instance_id, kind, state, reason};
    write_pos_ = (write_pos_ + 1) % kEventRingCapacity;
    if (count_ < kEventRingCapacity) {
        ++count_;
    }
    if (generation > latest_gen_) {
        latest_gen_ = generation;
    }
}

size_t EventRing::read_since(uint64_t since_generation, ChangeEvent* out, size_t capacity,
    uint64_t& current_generation, bool& overflow) const {
    current_generation = latest_gen_;
    overflow = false;
    if (count_ == 0 || since_generation >= latest_gen_) {
        return 0;
    }
    const size_t oldest_idx = (write_pos_ + kEventRingCapacity - count_) % kEventRingCapacity;
    const uint64_t oldest_gen = ring_[oldest_idx].generation;
    if (since_generation > 0 && since_generation + 1 < oldest_gen) {
        overflow = true;
    } else if (since_generation == 0 && count_ == kEventRingCapacity && oldest_gen > 1) {
        overflow = true;
    }
    size_t written = 0;
    for (size_t i = 0; i < count_; ++i) {
        const ChangeEvent& ev = ring_[(oldest_idx + i) % kEventRingCapacity];
        if (ev.generation <= since_generation) {
            continue;
        }
        if (out != nullptr && written < capacity) {
            out[written] = ev;
        }
        ++written;
    }
    return written;
}

} // namespace pnp
