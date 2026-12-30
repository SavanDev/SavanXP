#include "kernel/display.hpp"

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/object.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/ui.hpp"
#include "kernel/vmm.hpp"

namespace display {

namespace {
const Backend* g_backend = nullptr;
savanxp_fb_info g_empty_fb_info = {};

const Driver* g_drivers[kMaxDrivers] = {};
size_t g_driver_count = 0;
const Driver* g_bound_driver = nullptr;

// Serializes the active display/GPU backend across cores (SMP_ROADMAP.md,
// slice 5.7a). Rank::gpu sits below handle_table/object/scheduler/console so
// backend paths can retain handles, signal driver events, map kernel pages,
// and log diagnostics while holding it.
constinit sync::SpinLock g_gpu_lock{lock_rank::Rank::gpu};

struct GpuLockStats {
    uint64_t acquisitions = 0;
    uint64_t contended = 0;
    uint64_t wait_cycles = 0;
    uint64_t wait_max = 0;
    uint64_t hold_cycles = 0;
    uint64_t hold_max = 0;
};

GpuLockStats g_gpu_lock_stats = {};

constexpr size_t kMaxDeferredSignals = 4;
object::Header* g_deferred_signals[kMaxDeferredSignals] = {};
size_t g_deferred_signal_count = 0;

constexpr size_t kMaxDeferredUnmaps = 16;
struct DeferredUnmap {
    void* virtual_address = nullptr;
    uint64_t page_count = 0;
    object::Header* release_object = nullptr;
    uint64_t* free_physical_pages = nullptr;
};
DeferredUnmap g_deferred_unmaps[kMaxDeferredUnmaps] = {};
size_t g_deferred_unmap_count = 0;

void finish_unmap_unlocked(const DeferredUnmap& item) {
    if (item.virtual_address != nullptr && item.page_count != 0) {
        (void)vm::unmap_kernel_pages(item.virtual_address, item.page_count);
    }
    if (item.release_object != nullptr) {
        object::Header* header = item.release_object;
        object::release(header);
    }
    if (item.free_physical_pages != nullptr) {
        for (uint64_t page_index = 0; page_index < item.page_count; ++page_index) {
            if (item.free_physical_pages[page_index] != 0) {
                (void)memory::free_pages(item.free_physical_pages[page_index], 1);
            }
        }
        heap::free(item.free_physical_pages);
    }
}

struct DeferredSignalBatch {
    object::Header* objects[kMaxDeferredSignals] = {};
    size_t count = 0;
    DeferredUnmap unmaps[kMaxDeferredUnmaps] = {};
    size_t unmap_count = 0;

    void take_locked() {
        count = g_deferred_signal_count;
        for (size_t i = 0; i < count; ++i) {
            objects[i] = g_deferred_signals[i];
            g_deferred_signals[i] = nullptr;
        }
        g_deferred_signal_count = 0;

        unmap_count = g_deferred_unmap_count;
        for (size_t i = 0; i < unmap_count; ++i) {
            unmaps[i] = g_deferred_unmaps[i];
            g_deferred_unmaps[i] = {};
        }
        g_deferred_unmap_count = 0;
    }

    void dispatch_unlocked() {
        for (size_t i = 0; i < unmap_count; ++i) {
            finish_unmap_unlocked(unmaps[i]);
        }
        unmap_count = 0;
        for (size_t i = 0; i < count; ++i) {
            object::Header* header = objects[i];
            if (header != nullptr) {
                process::notify_object_signal(header);
                object::release(header);
            }
        }
        count = 0;
    }
};

void atomic_max(uint64_t& slot, uint64_t value) {
    uint64_t current = __atomic_load_n(&slot, __ATOMIC_RELAXED);
    while (value > current &&
           !__atomic_compare_exchange_n(
               &slot, &current, value, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

class ScopedGpuLock {
public:
    ScopedGpuLock()
        : flags_(arch::save_and_disable_interrupts())
        , taken_(!smp::stopping()) {
        if (!taken_) {
            return;
        }
        const uint64_t before = arch::read_timestamp_counter();
        const bool waited = sync::acquire(g_gpu_lock);
        const uint64_t after = arch::read_timestamp_counter();
        hold_start_ = after;
        __atomic_fetch_add(&g_gpu_lock_stats.acquisitions, 1u, __ATOMIC_RELAXED);
        if (waited) {
            const uint64_t wait = after - before;
            __atomic_fetch_add(&g_gpu_lock_stats.contended, 1u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_gpu_lock_stats.wait_cycles, wait, __ATOMIC_RELAXED);
            atomic_max(g_gpu_lock_stats.wait_max, wait);
        }
    }

    ~ScopedGpuLock() {
        DeferredSignalBatch signals;
        if (taken_) {
            signals.take_locked();
            const uint64_t held = arch::read_timestamp_counter() - hold_start_;
            __atomic_fetch_add(&g_gpu_lock_stats.hold_cycles, held, __ATOMIC_RELAXED);
            atomic_max(g_gpu_lock_stats.hold_max, held);
            sync::release(g_gpu_lock);
        }
        arch::restore_interrupts(flags_);
        if (signals.count != 0 || signals.unmap_count != 0) {
            signals.dispatch_unlocked();
        }
    }

    ScopedGpuLock(const ScopedGpuLock&) = delete;
    ScopedGpuLock& operator=(const ScopedGpuLock&) = delete;

private:
    uint64_t flags_ = 0;
    uint64_t hold_start_ = 0;
    bool taken_ = false;
};

class ScopedTryGpuLock {
public:
    ScopedTryGpuLock()
        : flags_(arch::save_and_disable_interrupts()) {
        if (smp::stopping()) {
            locked_ = true;
            return;
        }
        if (sync::try_acquire(g_gpu_lock)) {
            locked_ = true;
            taken_ = true;
            hold_start_ = arch::read_timestamp_counter();
            __atomic_fetch_add(&g_gpu_lock_stats.acquisitions, 1u, __ATOMIC_RELAXED);
        }
    }

    ~ScopedTryGpuLock() {
        DeferredSignalBatch signals;
        if (taken_) {
            signals.take_locked();
            const uint64_t held = arch::read_timestamp_counter() - hold_start_;
            __atomic_fetch_add(&g_gpu_lock_stats.hold_cycles, held, __ATOMIC_RELAXED);
            atomic_max(g_gpu_lock_stats.hold_max, held);
            sync::release(g_gpu_lock);
        }
        arch::restore_interrupts(flags_);
        if (signals.count != 0 || signals.unmap_count != 0) {
            signals.dispatch_unlocked();
        }
    }

    bool locked() const { return locked_; }

    ScopedTryGpuLock(const ScopedTryGpuLock&) = delete;
    ScopedTryGpuLock& operator=(const ScopedTryGpuLock&) = delete;

private:
    uint64_t flags_ = 0;
    uint64_t hold_start_ = 0;
    bool locked_ = false;
    bool taken_ = false;
};
} // namespace

void set_backend(const Backend& backend) { __atomic_store_n(&g_backend, &backend, __ATOMIC_RELEASE); }

bool register_driver(const Driver& driver) {
    if (g_driver_count >= kMaxDrivers || driver.probe == nullptr || driver.backend == nullptr) {
        return false;
    }
    g_drivers[g_driver_count] = &driver;
    ++g_driver_count;
    return true;
}

const Driver* bind_best(const boot::FramebufferInfo& framebuffer) {
    // Direct selection over the array instead of sorting: there are only a
    // handful of drivers and this keeps the registered table intact. Each pass
    // picks the highest-priority driver not probed yet.
    bool probed[kMaxDrivers] = {};
    for (size_t attempt = 0; attempt < g_driver_count; ++attempt) {
        size_t best = kMaxDrivers;
        for (size_t i = 0; i < g_driver_count; ++i) {
            if (probed[i]) {
                continue;
            }
            if (best == kMaxDrivers || g_drivers[i]->priority > g_drivers[best]->priority) {
                best = i;
            }
        }
        if (best == kMaxDrivers) {
            break;
        }

        probed[best] = true;
        const Driver* candidate = g_drivers[best];
        if (candidate->probe(framebuffer)) {
            set_backend(candidate->backend());
            g_bound_driver = candidate;
            return candidate;
        }
    }
    return nullptr;
}

const Driver* bound_driver() { return g_bound_driver; }

bool ready() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    return backend != nullptr && backend->ready();
}

void poll() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->poll == nullptr) {
        return;
    }
    ScopedTryGpuLock guard;
    if (!guard.locked()) {
        return;
    }
    backend->poll();
}

const savanxp_fb_info& framebuffer_info() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    return backend != nullptr ? backend->framebuffer_info() : g_empty_fb_info;
}

bool framebuffer_info_copy(savanxp_fb_info& out) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        out = g_empty_fb_info;
        return false;
    }
    ScopedGpuLock guard;
    if (!backend->ready()) {
        out = g_empty_fb_info;
        return false;
    }
    out = backend->framebuffer_info();
    return true;
}

void* framebuffer_address() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    return backend != nullptr ? backend->framebuffer_address() : nullptr;
}

bool gpu_lock_held() {
    return sync::held_by_this_cpu(g_gpu_lock);
}

void defer_object_signal(object::Header* header) {
    if (header == nullptr) {
        return;
    }
    if (!sync::held_by_this_cpu(g_gpu_lock)) {
        process::notify_object_signal(header);
        return;
    }
    for (size_t i = 0; i < g_deferred_signal_count; ++i) {
        if (g_deferred_signals[i] == header) {
            return;
        }
    }
    if (g_deferred_signal_count < kMaxDeferredSignals) {
        object::retain(header);
        g_deferred_signals[g_deferred_signal_count++] = header;
    }
}

void defer_kernel_unmap(void* virtual_address, uint64_t page_count,
                        object::Header* release_object,
                        uint64_t* free_physical_pages) {
    const DeferredUnmap item = {virtual_address, page_count, release_object, free_physical_pages};
    if (!sync::held_by_this_cpu(g_gpu_lock)) {
        finish_unmap_unlocked(item);
        return;
    }
    if (g_deferred_unmap_count < kMaxDeferredUnmaps) {
        g_deferred_unmaps[g_deferred_unmap_count++] = item;
    }
}

void report_gpu_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    const uint64_t acq = __atomic_exchange_n(&g_gpu_lock_stats.acquisitions, 0u, __ATOMIC_RELAXED);
    const uint64_t cont = __atomic_exchange_n(&g_gpu_lock_stats.contended, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_c = __atomic_exchange_n(&g_gpu_lock_stats.wait_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_m = __atomic_exchange_n(&g_gpu_lock_stats.wait_max, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_c = __atomic_exchange_n(&g_gpu_lock_stats.hold_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_m = __atomic_exchange_n(&g_gpu_lock_stats.hold_max, 0u, __ATOMIC_RELAXED);
    if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || acq == 0) {
        return;
    }
    auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
    const uint64_t core_cycles = window_cycles * core_count;
    console::printf(
        "smp-stats: gpu-lock acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
        "held=%llu%% (max %llu us)\n",
        (unsigned long long)acq,
        (unsigned long long)((cont * 100ull) / acq),
        (unsigned long long)(core_cycles != 0 ? (wait_c * 100ull) / core_cycles : 0),
        (unsigned long long)to_us(wait_m),
        (unsigned long long)((hold_c * 100ull) / window_cycles),
        (unsigned long long)to_us(hold_m));
}

bool acquire_session(uint32_t pid) { return ui::acquire_graphics_session(pid); }
void release_session(uint32_t pid) { ui::release_graphics_session(pid); }
bool owns_session(uint32_t pid) { return ui::owns_graphics_session(pid); }

void release_session_for(uint32_t pid) {
    if (!ui::owns_graphics_session(pid)) {
        return;
    }
    release_session_resources();
    ui::release_graphics_session(pid);
}

bool wait_for_idle() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend != nullptr) {
        ScopedGpuLock guard;
        backend->wait_for_idle();
    }
    return true;
}

bool flush() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->flush();
}

bool flush_rect(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->flush_rect(x, y, width, height);
}

bool present(const void* pixels, size_t byte_count) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->present(pixels, byte_count);
}

bool present_region(const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->present_region(pixels, source_pitch, x, y, width, height);
}

bool get_info(savanxp_gpu_info& info) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->get_info(info);
}

bool get_connector_properties(savanxp_gpu_connector_properties& properties) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->get_connector_properties(properties);
}

bool set_mode(savanxp_gpu_mode& mode) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->set_mode(mode);
}

bool import_surface(savanxp_gpu_surface_import& request) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->import_surface(request);
}

bool release_surface(uint32_t surface_id) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->release_surface(surface_id);
}

bool present_surface_region(const savanxp_gpu_surface_present& request) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->present_surface_region(request);
}

bool present_surface_batch(const savanxp_gpu_surface_present_batch& request) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->present_surface_batch(request);
}

bool get_stats(savanxp_gpu_stats& stats) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->get_stats(stats);
}

bool get_scanouts(savanxp_gpu_scanout_state& state) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->get_scanouts(state);
}

bool refresh_scanouts() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->refresh_scanouts();
}

bool set_cursor(const savanxp_gpu_cursor_image& image) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->set_cursor(image);
}

bool move_cursor(const savanxp_gpu_cursor_position& position) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->move_cursor(position);
}

bool get_present_timeline(savanxp_gpu_present_timeline& timeline) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->get_present_timeline(timeline);
}

bool wait_present(savanxp_gpu_present_wait& request) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return false;
    }
    ScopedGpuLock guard;
    return backend->wait_present(request);
}

void emergency_console() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend != nullptr && backend->emergency_console != nullptr) {
        backend->emergency_console();
    }
}

uint32_t backing_pci_id() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    return (backend != nullptr && backend->pci_id != nullptr) ? backend->pci_id() : 0u;
}

void release_session_resources() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend != nullptr) {
        ScopedGpuLock guard;
        backend->release_session_resources();
    }
}

int create_present_event() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return -static_cast<int>(SX_ENOSYS);
    }
    ScopedGpuLock guard;
    return backend->create_present_event();
}

int create_scanout_event() {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr) {
        return -static_cast<int>(SX_ENOSYS);
    }
    ScopedGpuLock guard;
    return backend->create_scanout_event();
}

namespace {

constexpr int kNo3d = -static_cast<int>(SX_ENODEV);

} // namespace

int gpu3d_capset(uint32_t& capset_id, uint32_t& capset_version, const uint8_t*& data, uint32_t& size) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->gpu3d_capset == nullptr) {
        return kNo3d;
    }
    ScopedGpuLock guard;
    return backend->gpu3d_capset(capset_id, capset_version, data, size);
}

int gpu3d_create_context(uint32_t pid, const char* debug_name, uint32_t& context_id) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->gpu3d_create_context == nullptr) {
        return kNo3d;
    }
    ScopedGpuLock guard;
    return backend->gpu3d_create_context(pid, debug_name, context_id);
}

int gpu3d_destroy_context(uint32_t pid, uint32_t context_id) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->gpu3d_destroy_context == nullptr) {
        return kNo3d;
    }
    ScopedGpuLock guard;
    return backend->gpu3d_destroy_context(pid, context_id);
}

int gpu3d_create_resource(uint32_t pid, savanxp_gpu_3d_resource& request) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->gpu3d_create_resource == nullptr) {
        return kNo3d;
    }
    ScopedGpuLock guard;
    return backend->gpu3d_create_resource(pid, request);
}

int gpu3d_destroy_resource(uint32_t pid, uint32_t context_id, uint32_t resource_id) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->gpu3d_destroy_resource == nullptr) {
        return kNo3d;
    }
    ScopedGpuLock guard;
    return backend->gpu3d_destroy_resource(pid, context_id, resource_id);
}

int gpu3d_submit(uint32_t pid, uint32_t context_id, const void* commands, uint32_t size) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->gpu3d_submit == nullptr) {
        return kNo3d;
    }
    ScopedGpuLock guard;
    return backend->gpu3d_submit(pid, context_id, commands, size);
}

int gpu3d_transfer(uint32_t pid, const savanxp_gpu_3d_transfer& request) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend == nullptr || backend->gpu3d_transfer == nullptr) {
        return kNo3d;
    }
    ScopedGpuLock guard;
    return backend->gpu3d_transfer(pid, request);
}

void gpu3d_release_for(uint32_t pid) {
    const Backend* backend = __atomic_load_n(&g_backend, __ATOMIC_ACQUIRE);
    if (backend != nullptr && backend->gpu3d_release_for != nullptr) {
        ScopedGpuLock guard;
        backend->gpu3d_release_for(pid);
    }
}

} // namespace display
