// The common part of a driver's start and stop. See
// docs/kernel/DRIVER_LIFECYCLE.md.

#include "kernel/lifecycle.hpp"

namespace {

const char* g_injected_driver = nullptr;
unsigned g_injected_stage = 0;
const char* g_quiesce_driver = nullptr;

bool same_name(const char* left, const char* right) {
    if (left == nullptr || right == nullptr) {
        return false;
    }
    size_t index = 0;
    while (left[index] != 0 && left[index] == right[index]) {
        ++index;
    }
    return left[index] == right[index];
}

} // namespace

namespace lifecycle {

bool Acquired::push(const char* stage, Release release, void* context) {
    if (count_ >= kMaxSteps || release == nullptr) {
        return false;
    }
    steps_[count_++] = {stage, release, context};
    return true;
}

void Acquired::unwind() {
    while (count_ != 0) {
        const Step step = steps_[--count_];
        steps_[count_] = {};
        step.release(step.context);
    }
}

const char* Acquired::stage(size_t index) const {
    return index < count_ ? steps_[index].stage : nullptr;
}

const char* holder_name(Holder holder) {
    switch (holder) {
    case Holder::handle: return "handle";
    case Holder::session: return "session";
    case Holder::request: return "request";
    case Holder::callback: return "callback";
    }
    return "?";
}

bool References::take(Holder holder) {
    const size_t kind = static_cast<size_t>(holder);
    if (kind >= kHolderKinds || counts_[kind] == UINT32_MAX) {
        return false;
    }
    ++counts_[kind];
    return true;
}

bool References::drop(Holder holder) {
    const size_t kind = static_cast<size_t>(holder);
    if (kind >= kHolderKinds || counts_[kind] == 0) {
        return false;
    }
    --counts_[kind];
    return true;
}

uint32_t References::count(Holder holder) const {
    const size_t kind = static_cast<size_t>(holder);
    return kind < kHolderKinds ? counts_[kind] : 0;
}

uint64_t References::total() const {
    uint64_t total = 0;
    for (uint32_t count : counts_) {
        total += count;
    }
    return total;
}

void inject_failure(const char* driver, unsigned stage) {
    g_injected_driver = stage != 0 ? driver : nullptr;
    g_injected_stage = stage;
}

bool injected(const char* driver, unsigned stage) {
    if (g_injected_stage == 0 || stage != g_injected_stage || !same_name(driver, g_injected_driver)) {
        return false;
    }
    g_injected_driver = nullptr;
    g_injected_stage = 0;
    return true;
}

void inject_quiesce_failure(const char* driver) {
    g_quiesce_driver = driver;
}

bool quiesce_injected(const char* driver) {
    if (g_quiesce_driver == nullptr || !same_name(driver, g_quiesce_driver)) {
        return false;
    }
    g_quiesce_driver = nullptr;
    return true;
}

} // namespace lifecycle
