#include "kernel/object.hpp"

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/string.hpp"
#include "kernel/vfs.hpp"
#include "kernel/vmm.hpp"

namespace object {

namespace {

EventObject g_event_objects[kMaxEventObjects] = {};
TimerObject g_timer_objects[kMaxTimerObjects] = {};
SectionObject g_section_objects[kMaxSectionObjects] = {};
SemaphoreObject g_semaphore_objects[kMaxSemaphoreObjects] = {};
PortObject g_port_objects[kMaxPortObjects] = {};
ThreadObject g_thread_objects[kMaxThreadObjects] = {};
DirWatchObject g_dir_watch_objects[kMaxDirWatchObjects] = {};
constexpr uint64_t kMaxSectionBytes = 64ULL << 20;

// Per-pool table locks and per-port locks (Rank::object, slice 5.5). Parallel
// to the slot arrays so memset on slot allocation/destruction never touches
// ticket state.
constinit sync::SpinLock g_event_table_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_timer_table_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_section_table_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_semaphore_table_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_port_table_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_thread_object_table_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_dir_watch_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_port_locks[kMaxPortObjects] = {
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
    sync::SpinLock{lock_rank::Rank::object}, sync::SpinLock{lock_rank::Rank::object},
};
static_assert(kMaxPortObjects == 16, "g_port_locks matches kMaxPortObjects");

struct ObjectLockStats {
    uint64_t acquisitions;
    uint64_t contended;
    uint64_t wait_cycles;
    uint64_t wait_max;
    uint64_t hold_cycles;
    uint64_t hold_max;
};

ObjectLockStats g_obj_lock_stats = {};

class ScopedObjectLock {
public:
    explicit ScopedObjectLock(sync::SpinLock& lock) : lock_(lock), start_(0) {
        const uint64_t before = arch::read_timestamp_counter();
        const bool waited = sync::acquire(lock_);
        const uint64_t now = arch::read_timestamp_counter();
        start_ = now;
        __atomic_fetch_add(&g_obj_lock_stats.acquisitions, 1u, __ATOMIC_RELAXED);
        if (waited) {
            const uint64_t wait = now - before;
            __atomic_fetch_add(&g_obj_lock_stats.contended, 1u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_obj_lock_stats.wait_cycles, wait, __ATOMIC_RELAXED);
            uint64_t cur = __atomic_load_n(&g_obj_lock_stats.wait_max, __ATOMIC_RELAXED);
            while (wait > cur &&
                   !__atomic_compare_exchange_n(&g_obj_lock_stats.wait_max, &cur, wait,
                                                true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            }
        }
    }

    ~ScopedObjectLock() {
        const uint64_t hold = arch::read_timestamp_counter() - start_;
        __atomic_fetch_add(&g_obj_lock_stats.hold_cycles, hold, __ATOMIC_RELAXED);
        uint64_t cur = __atomic_load_n(&g_obj_lock_stats.hold_max, __ATOMIC_RELAXED);
        while (hold > cur &&
               !__atomic_compare_exchange_n(&g_obj_lock_stats.hold_max, &cur, hold,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        sync::release(lock_);
    }

    ScopedObjectLock(const ScopedObjectLock&) = delete;
    ScopedObjectLock& operator=(const ScopedObjectLock&) = delete;

private:
    sync::SpinLock& lock_;
    uint64_t start_;
};

sync::SpinLock& port_lock_for(const PortObject& port) {
    const size_t index = static_cast<size_t>(&port - &g_port_objects[0]);
    return g_port_locks[index < kMaxPortObjects ? index : 0];
}

uint64_t align_up(uint64_t value, uint64_t alignment) {
    const uint64_t mask = alignment - 1;
    return (value + mask) & ~mask;
}

void destroy_event(Header* header) {
    EventObject* event_object = as_event(header);
    if (event_object == nullptr) {
        return;
    }
    ScopedObjectLock guard(g_event_table_lock);
    memset(event_object, 0, sizeof(*event_object));
}

void destroy_thread_object(Header* header) {
    ThreadObject* thread_object = as_thread(header);
    if (thread_object == nullptr) {
        return;
    }
    ScopedObjectLock guard(g_thread_object_table_lock);
    memset(thread_object, 0, sizeof(*thread_object));
}

void destroy_timer(Header* header) {
    TimerObject* timer_object = as_timer(header);
    if (timer_object == nullptr) {
        return;
    }
    ScopedObjectLock guard(g_timer_table_lock);
    memset(timer_object, 0, sizeof(*timer_object));
}

void destroy_section(Header* header) {
    SectionObject* section_object = as_section(header);
    if (section_object == nullptr) {
        return;
    }

    uint64_t* physical_pages = nullptr;
    uint64_t page_count = 0;
    uint8_t external_memory = 0;
    vfs::Vnode* released = nullptr;
    {
        ScopedObjectLock guard(g_section_table_lock);
        physical_pages = section_object->physical_pages;
        page_count = section_object->page_count;
        external_memory = section_object->external_memory;
        released = section_object->file_backed != 0 ? section_object->source_node : nullptr;
        memset(section_object, 0, sizeof(*section_object));
    }

    if (physical_pages != nullptr) {
        if (external_memory == 0) {
            for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
                if (physical_pages[page_index] != 0) {
                    (void)memory::free_pages(physical_pages[page_index], 1);
                }
            }
        }
        heap::free(physical_pages);
    }

    // After the section is gone, as for a handle: the last holder of an
    // unlinked file frees it.
    if (released != nullptr) {
        vfs::release(*released);
    }
}

void destroy_port(Header* header) {
    PortObject* port = reinterpret_cast<PortObject*>(header);
    PortConnection connection = {};

    // What was never accepted goes with the port: the client reading its pipe
    // sees end of stream instead of waiting forever. port_dequeue acquires and
    // releases the per-port lock before we release the pipe ends.
    while (port_dequeue(port, connection)) {
        release(connection.server_read);
        release(connection.server_write);
    }
    ScopedObjectLock guard(g_port_table_lock);
    memset(port, 0, sizeof(*port));
}

bool names_equal(const char* left, const char* right) {
    size_t index = 0;

    for (; index < kPortNameCapacity; ++index) {
        if (left[index] != right[index]) {
            return false;
        }
        if (left[index] == '\0') {
            return true;
        }
    }
    return true;
}

void destroy_semaphore(Header* header) {
    SemaphoreObject* semaphore_object = as_semaphore(header);
    if (semaphore_object == nullptr) {
        return;
    }
    ScopedObjectLock guard(g_semaphore_table_lock);
    memset(semaphore_object, 0, sizeof(*semaphore_object));
}

void destroy_dir_watch(Header* header) {
    DirWatchObject* watch = as_dir_watch(header);
    if (watch == nullptr) {
        return;
    }
    vfs::Vnode* dir = nullptr;
    {
        ScopedObjectLock guard(g_dir_watch_lock);
        dir = watch->directory;
        memset(watch, 0, sizeof(*watch));
    }
    // Release the VFS node outside g_dir_watch_lock (Rank::object).
    if (dir != nullptr) {
        vfs::release(*dir);
    }
}

} // namespace

void retain(Header* object) {
    if (object != nullptr) {
        __atomic_add_fetch(&object->refcount, 1u, __ATOMIC_RELAXED);
    }
}

bool try_retain(Header* object) {
    if (object == nullptr) {
        return false;
    }
    uint32_t old = __atomic_load_n(&object->refcount, __ATOMIC_RELAXED);
    while (old != 0) {
        if (__atomic_compare_exchange_n(&object->refcount, &old, old + 1u,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return true;
        }
    }
    return false;
}

bool release_if_not_last(Header*& object) {
    Header* current = object;
    if (current == nullptr) {
        return true;
    }
    uint32_t old = __atomic_load_n(&current->refcount, __ATOMIC_RELAXED);
    while (old > 1u) {
        if (__atomic_compare_exchange_n(&current->refcount, &old, old - 1u,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            object = nullptr;
            return true;
        }
    }
    return false;
}

void release(Header*& object) {
    Header* current = object;
    object = nullptr;
    if (current == nullptr) {
        return;
    }

    uint32_t old = __atomic_load_n(&current->refcount, __ATOMIC_RELAXED);
    while (old != 0) {
        if (__atomic_compare_exchange_n(&current->refcount, &old, old - 1u,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (old == 1u && current->destroy != nullptr) {
                current->destroy(current);
            }
            return;
        }
    }
    if (current->destroy != nullptr) {
        current->destroy(current);
    }
}

IoObject* as_io(Header* object) {
    if (object == nullptr || object->type != Type::io) {
        return nullptr;
    }
    return reinterpret_cast<IoObject*>(object);
}

const IoObject* as_io(const Header* object) {
    if (object == nullptr || object->type != Type::io) {
        return nullptr;
    }
    return reinterpret_cast<const IoObject*>(object);
}

EventObject* as_event(Header* object) {
    if (object == nullptr || object->type != Type::event) {
        return nullptr;
    }
    return reinterpret_cast<EventObject*>(object);
}

const EventObject* as_event(const Header* object) {
    if (object == nullptr || object->type != Type::event) {
        return nullptr;
    }
    return reinterpret_cast<const EventObject*>(object);
}

DirWatchObject* as_dir_watch(Header* object) {
    if (object == nullptr || object->type != Type::dir_watch) {
        return nullptr;
    }
    return reinterpret_cast<DirWatchObject*>(object);
}

const DirWatchObject* as_dir_watch(const Header* object) {
    if (object == nullptr || object->type != Type::dir_watch) {
        return nullptr;
    }
    return reinterpret_cast<const DirWatchObject*>(object);
}

TimerObject* as_timer(Header* object) {
    if (object == nullptr || object->type != Type::timer) {
        return nullptr;
    }
    return reinterpret_cast<TimerObject*>(object);
}

const TimerObject* as_timer(const Header* object) {
    if (object == nullptr || object->type != Type::timer) {
        return nullptr;
    }
    return reinterpret_cast<const TimerObject*>(object);
}

SectionObject* as_section(Header* object) {
    if (object == nullptr || object->type != Type::section) {
        return nullptr;
    }
    return reinterpret_cast<SectionObject*>(object);
}

const SectionObject* as_section(const Header* object) {
    if (object == nullptr || object->type != Type::section) {
        return nullptr;
    }
    return reinterpret_cast<const SectionObject*>(object);
}

SemaphoreObject* as_semaphore(Header* object) {
    if (object == nullptr || object->type != Type::semaphore) {
        return nullptr;
    }
    return reinterpret_cast<SemaphoreObject*>(object);
}

const SemaphoreObject* as_semaphore(const Header* object) {
    if (object == nullptr || object->type != Type::semaphore) {
        return nullptr;
    }
    return reinterpret_cast<const SemaphoreObject*>(object);
}

EventObject* create_event(bool manual_reset, bool initial_state) {
    ScopedObjectLock guard(g_event_table_lock);
    for (EventObject& event_object : g_event_objects) {
        if (event_object.in_use) {
            continue;
        }
        memset(&event_object, 0, sizeof(event_object));
        event_object.header.type = Type::event;
        event_object.header.destroy = destroy_event;
        event_object.header.waitable = true;
        event_object.header.manual_reset = manual_reset;
        event_object.header.signal_count = initial_state ? 1 : 0;
        event_object.in_use = true;
        return &event_object;
    }
    return nullptr;
}

TimerObject* create_timer(bool manual_reset) {
    ScopedObjectLock guard(g_timer_table_lock);
    for (TimerObject& timer_object : g_timer_objects) {
        if (timer_object.in_use) {
            continue;
        }
        memset(&timer_object, 0, sizeof(timer_object));
        timer_object.header.type = Type::timer;
        timer_object.header.destroy = destroy_timer;
        timer_object.header.waitable = true;
        timer_object.header.manual_reset = manual_reset;
        timer_object.in_use = true;
        return &timer_object;
    }
    return nullptr;
}

// Reserves a section slot and its physical pages with the requested grant.
static SectionObject* allocate_section(uint64_t aligned_size, uint64_t page_count, uint32_t access_mask) {
    uint64_t* pages = static_cast<uint64_t*>(
        heap::allocate(static_cast<size_t>(page_count * sizeof(uint64_t)), alignof(uint64_t)));
    if (pages == nullptr) {
        return nullptr;
    }
    memset(pages, 0, static_cast<size_t>(page_count * sizeof(uint64_t)));

    for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
        memory::PageAllocation page = {};
        if (!memory::allocate_page(page)) {
            for (uint64_t rollback = 0; rollback < page_index; ++rollback) {
                if (pages[rollback] != 0) {
                    (void)memory::free_pages(pages[rollback], 1);
                }
            }
            heap::free(pages);
            return nullptr;
        }
        memset(page.virtual_address, 0, memory::kPageSize);
        pages[page_index] = page.physical_address;
    }

    {
        ScopedObjectLock guard(g_section_table_lock);
        for (SectionObject& section_object : g_section_objects) {
            if (section_object.in_use) {
                continue;
            }
            memset(&section_object, 0, sizeof(section_object));
            section_object.physical_pages = pages;
            section_object.header.type = Type::section;
            section_object.header.destroy = destroy_section;
            section_object.in_use = true;
            section_object.access_mask = access_mask;
            section_object.size_bytes = aligned_size;
            section_object.page_count = page_count;
            section_object.allocation = {
                .physical_address = 0,
                .virtual_address = nullptr,
                .page_count = page_count,
            };
            return &section_object;
        }
    }

    for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
        if (pages[page_index] != 0) {
            (void)memory::free_pages(pages[page_index], 1);
        }
    }
    heap::free(pages);
    return nullptr;
}

SectionObject* create_section(uint64_t size_bytes, uint32_t access_mask) {
    if (size_bytes == 0 || size_bytes > kMaxSectionBytes) {
        return nullptr;
    }

    const uint64_t aligned_size = align_up(size_bytes, memory::kPageSize);
    if (aligned_size < size_bytes) {
        return nullptr;
    }
    const uint64_t page_count = aligned_size / memory::kPageSize;
    if (page_count == 0 || page_count > SIZE_MAX / sizeof(uint64_t)) {
        return nullptr;
    }
    if (page_count == 0) {
        return nullptr;
    }

    return allocate_section(aligned_size, page_count, access_mask);
}

SectionObject* create_external_section(uint64_t physical_base, uint64_t page_count,
    uint32_t access_mask, bool uncached, bool own_pages) {
    if (page_count == 0 || (physical_base & (memory::kPageSize - 1)) != 0 ||
        page_count > (kMaxSectionBytes / memory::kPageSize)) {
        return nullptr;
    }
    const uint32_t safe_access = access_mask & (access_read | access_write);
    if (safe_access == 0) {
        return nullptr;
    }
    uint64_t* pages = static_cast<uint64_t*>(
        heap::allocate(static_cast<size_t>(page_count * sizeof(uint64_t)), alignof(uint64_t)));
    if (pages == nullptr) {
        return nullptr;
    }
    for (uint64_t i = 0; i < page_count; ++i) {
        pages[i] = physical_base + (i * memory::kPageSize);
    }
    {
        ScopedObjectLock guard(g_section_table_lock);
        for (SectionObject& section_object : g_section_objects) {
            if (section_object.in_use) {
                continue;
            }
            memset(&section_object, 0, sizeof(section_object));
            section_object.physical_pages = pages;
            section_object.header.type = Type::section;
            section_object.header.destroy = destroy_section;
            section_object.in_use = true;
            section_object.external_memory = own_pages ? 0 : 1;
            section_object.uncached = uncached ? 1 : 0;
            section_object.access_mask = safe_access;
            section_object.size_bytes = page_count * memory::kPageSize;
            section_object.page_count = page_count;
            section_object.allocation = {
                .physical_address = physical_base,
                .virtual_address = nullptr,
                .page_count = page_count,
            };
            return &section_object;
        }
    }
    heap::free(pages);
    return nullptr;
}

void section_live_counts(uint32_t& live, uint32_t& file_backed) {
    ScopedObjectLock guard(g_section_table_lock);
    live = 0;
    file_backed = 0;
    for (const SectionObject& section_object : g_section_objects) {
        if (!section_object.in_use) {
            continue;
        }
        live++;
        if (section_object.file_backed != 0) {
            file_backed++;
        }
    }
}

static SectionObject* find_file_section_locked(const vfs::Vnode* source, uint64_t offset, uint64_t length) {
    sync::assert_held(g_section_table_lock, "object::find_file_section_locked");
    if (source == nullptr) {
        return nullptr;
    }
    for (SectionObject& section_object : g_section_objects) {
        if (!section_object.in_use || section_object.file_backed == 0) {
            continue;
        }
        if (section_object.source_node != source ||
            section_object.source_offset != offset ||
            section_object.source_length != length ||
            section_object.source_generation != source->content_generation) {
            continue;
        }
        return &section_object;
    }
    return nullptr;
}

SectionObject* acquire_file_range_section(
    vfs::Vnode& node,
    uint64_t offset,
    uint64_t length,
    uint32_t access_mask) {
    uint64_t size_bytes = length != 0 ? length : node.size;
    if (offset > node.size || size_bytes > node.size - offset) {
        return nullptr;
    }
    if (size_bytes == 0 || size_bytes > kMaxSectionBytes) {
        return nullptr;
    }

    const uint64_t aligned_size = align_up(size_bytes, memory::kPageSize);
    if (aligned_size < size_bytes) {
        return nullptr;
    }
    const uint64_t page_count = aligned_size / memory::kPageSize;
    if (page_count == 0 || page_count > SIZE_MAX / sizeof(uint64_t)) {
        return nullptr;
    }

    /* The identity key is the vnode of a file on a mounted volume. An
     * initramfs file is read the same way but not cached: it has no volume
     * behind it, and the cache has only ever served volume files. */
    vfs::Vnode* source = nullptr;
    if (node.backend == vfs::Backend::volume) {
        source = &node;
        ScopedObjectLock guard(g_section_table_lock);
        if (SectionObject* existing = find_file_section_locked(source, offset, size_bytes)) {
            return existing;
        }
    }

    SectionObject* section_object = allocate_section(aligned_size, page_count, access_mask);
    if (section_object == nullptr) {
        return nullptr;
    }

    // Read the file contents BEFORE publishing file_backed = 1 in the cache
    // table so no concurrent lookup observes partially filled pages.
    if (source != nullptr) {
        vfs::retain(*source);
    }
    const uint32_t generation = node.content_generation;

    uint64_t filled = 0;
    while (filled < size_bytes) {
        const uint64_t chunk = (size_bytes - filled) > memory::kPageSize
            ? static_cast<uint64_t>(memory::kPageSize)
            : (size_bytes - filled);
        void* buffer = vm::physical_to_virtual(section_object->physical_pages[filled / memory::kPageSize]);
        const vfs::Transfer transfer = vfs::read(node, static_cast<size_t>(offset + filled), buffer, static_cast<size_t>(chunk));
        const size_t got = transfer.length;
        if (got == 0) {
            if (transfer.error != 0) {
                if (source != nullptr) {
                    vfs::release(*source);
                }
                destroy_section(&section_object->header);
                return nullptr;
            }
            break;
        }
        filled += got;
    }

    {
        ScopedObjectLock guard(g_section_table_lock);
        section_object->source_node = source;
        section_object->source_offset = offset;
        section_object->source_length = size_bytes;
        section_object->source_generation = generation;
        section_object->file_backed = 1;
    }

    return section_object;
}

SectionObject* clone_section(const SectionObject& source,
                             bool (*should_abort)(void*),
                             void (*yield_point)(void*),
                             void* callback_context) {
    if (!source.in_use || source.external_memory != 0 || source.page_count == 0 ||
        source.physical_pages == nullptr) {
        return nullptr;
    }

    const uint64_t page_count = source.page_count;
    uint64_t* pages = static_cast<uint64_t*>(
        heap::allocate(static_cast<size_t>(page_count * sizeof(uint64_t)), alignof(uint64_t)));
    if (pages == nullptr) {
        return nullptr;
    }
    memset(pages, 0, static_cast<size_t>(page_count * sizeof(uint64_t)));

    constexpr uint64_t kBatchPages = 16;
    uint64_t remaining = source.size_bytes;
    uint64_t allocated = 0;
    bool ok = true;
    for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
        if ((page_index % kBatchPages) == 0u) {
            if (page_index != 0u && yield_point != nullptr) {
                yield_point(callback_context);
            }
            if (should_abort != nullptr && should_abort(callback_context)) {
                ok = false;
                break;
            }
        }
        memory::PageAllocation page = {};
        if (!memory::allocate_page(page)) {
            ok = false;
            break;
        }
        const size_t page_bytes = static_cast<size_t>(remaining > memory::kPageSize ? memory::kPageSize : remaining);
        memcpy(page.virtual_address, vm::physical_to_virtual(source.physical_pages[page_index]), page_bytes);
        if (page_bytes < memory::kPageSize) {
            memset(static_cast<uint8_t*>(page.virtual_address) + page_bytes, 0, memory::kPageSize - page_bytes);
        }
        pages[page_index] = page.physical_address;
        allocated = page_index + 1;
        remaining = remaining > memory::kPageSize ? (remaining - memory::kPageSize) : 0;
    }

    if (ok && (should_abort == nullptr || !should_abort(callback_context))) {
        ScopedObjectLock guard(g_section_table_lock);
        for (SectionObject& section_object : g_section_objects) {
            if (section_object.in_use) {
                continue;
            }
            memset(&section_object, 0, sizeof(section_object));
            section_object.physical_pages = pages;
            section_object.header.type = Type::section;
            section_object.header.destroy = destroy_section;
            section_object.in_use = true;
            section_object.access_mask = source.access_mask;
            section_object.size_bytes = source.size_bytes;
            section_object.page_count = page_count;
            section_object.allocation = {
                .physical_address = 0,
                .virtual_address = nullptr,
                .page_count = page_count,
            };
            return &section_object;
        }
    }

    for (uint64_t page_index = 0; page_index < allocated; ++page_index) {
        if (pages[page_index] != 0) {
            (void)memory::free_pages(pages[page_index], 1);
        }
    }
    heap::free(pages);
    return nullptr;
}

PortObject* as_port(Header* object) {
    if (object == nullptr || object->type != Type::port) {
        return nullptr;
    }
    return reinterpret_cast<PortObject*>(object);
}

PortObject* find_port(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return nullptr;
    }
    ScopedObjectLock guard(g_port_table_lock);
    for (PortObject& port : g_port_objects) {
        if (port.in_use && names_equal(port.name, name)) {
            return &port;
        }
    }
    return nullptr;
}

// The services a client finds by name and then trusts: windowd reads the
// keyboard for whoever connects, elevationd and windowd.consent decide an
// elevation, audiod and compositord own their devices. A new service takes a
// name under "sys." instead of growing this table; the names here predate the
// prefix and stay, because programs already installed on a volume connect to
// them.
const char* const kReservedPortNames[] = {
    "windowd",
    "windowd.consent",
    "compositord",
    "elevation",
    "audiod",
    "effects-settings",
    "cursor-settings",
};
constexpr char kReservedPortPrefix[] = "sys.";

bool port_name_is_reserved(const char* name) {
    if (name == nullptr) {
        return false;
    }
    if (strncmp(name, kReservedPortPrefix, sizeof(kReservedPortPrefix) - 1u) == 0) {
        return true;
    }
    for (const char* reserved : kReservedPortNames) {
        if (names_equal(reserved, name)) {
            return true;
        }
    }
    return false;
}

size_t user_port_count() {
    ScopedObjectLock guard(g_port_table_lock);
    size_t count = 0;
    for (const PortObject& port : g_port_objects) {
        if (port.in_use && !cred::acts_as_system(port.creator)) {
            ++count;
        }
    }
    return count;
}

PortObject* create_port(const char* name) {
    size_t length = 0;

    if (name == nullptr || name[0] == '\0') {
        return nullptr;
    }
    while (name[length] != '\0') {
        if (length + 1u >= kPortNameCapacity) {
            return nullptr;
        }
        ++length;
    }
    ScopedObjectLock guard(g_port_table_lock);
    for (PortObject& existing : g_port_objects) {
        if (existing.in_use && names_equal(existing.name, name)) {
            return nullptr;
        }
    }
    for (PortObject& port : g_port_objects) {
        if (port.in_use) {
            continue;
        }
        memset(&port, 0, sizeof(port));
        port.header.type = Type::port;
        port.header.destroy = destroy_port;
        port.header.waitable = true;
        // Waiting does not consume: the count is the pending connections, and
        // only accepting one takes it down.
        port.header.manual_reset = true;
        port.header.signal_count = 0;
        memcpy(port.name, name, length);
        port.in_use = true;
        return &port;
    }
    return nullptr;
}

bool port_enqueue(PortObject* port, const PortConnection& connection) {
    if (port == nullptr) {
        return false;
    }
    ScopedObjectLock port_guard(port_lock_for(*port));
    if (port->pending_count >= kPortPendingCapacity) {
        return false;
    }
    const uint32_t tail = (port->pending_head + port->pending_count) % kPortPendingCapacity;
    port->pending[tail] = connection;
    port->pending_count += 1u;
    {
        process::detail::ScopedSchedulerLock sched_guard;
        port->header.signal_count = static_cast<int32_t>(port->pending_count);
    }
    return true;
}

bool port_dequeue(PortObject* port, PortConnection& connection) {
    if (port == nullptr) {
        return false;
    }
    ScopedObjectLock port_guard(port_lock_for(*port));
    if (port->pending_count == 0) {
        return false;
    }
    connection = port->pending[port->pending_head];
    port->pending[port->pending_head] = {};
    port->pending_head = (port->pending_head + 1u) % kPortPendingCapacity;
    port->pending_count -= 1u;
    {
        process::detail::ScopedSchedulerLock sched_guard;
        port->header.signal_count = static_cast<int32_t>(port->pending_count);
    }
    return true;
}

SemaphoreObject* create_semaphore(int32_t initial_count, int32_t max_count) {
    if (max_count <= 0 || initial_count < 0 || initial_count > max_count) {
        return nullptr;
    }

    ScopedObjectLock guard(g_semaphore_table_lock);
    for (SemaphoreObject& semaphore_object : g_semaphore_objects) {
        if (semaphore_object.in_use) {
            continue;
        }
        memset(&semaphore_object, 0, sizeof(semaphore_object));
        semaphore_object.header.type = Type::semaphore;
        semaphore_object.header.destroy = destroy_semaphore;
        semaphore_object.header.waitable = true;
        semaphore_object.header.manual_reset = false;
        semaphore_object.header.signal_count = initial_count;
        semaphore_object.in_use = true;
        semaphore_object.max_count = max_count;
        return &semaphore_object;
    }
    return nullptr;
}

bool release_semaphore_locked(SemaphoreObject* semaphore_object, int32_t release_count, int32_t* previous_count) {
    lock_rank::assert_held(lock_rank::Rank::scheduler, "object::release_semaphore_locked");
    if (semaphore_object == nullptr || !semaphore_object->in_use || release_count <= 0) {
        return false;
    }

    const int32_t previous = semaphore_object->header.signal_count;
    if (release_count > semaphore_object->max_count - previous) {
        return false;
    }

    if (previous_count != nullptr) {
        *previous_count = previous;
    }
    semaphore_object->header.signal_count = previous + release_count;
    return true;
}

bool release_semaphore(SemaphoreObject* semaphore_object, int32_t release_count, int32_t* previous_count) {
    process::detail::ScopedSchedulerLock sched_guard;
    return release_semaphore_locked(semaphore_object, release_count, previous_count);
}

void set_event_locked(EventObject* event_object) {
    lock_rank::assert_held(lock_rank::Rank::scheduler, "object::set_event_locked");
    if (event_object != nullptr && event_object->in_use) {
        event_object->header.signal_count = 1;
    }
}

void reset_event_locked(EventObject* event_object) {
    lock_rank::assert_held(lock_rank::Rank::scheduler, "object::reset_event_locked");
    if (event_object != nullptr && event_object->in_use) {
        event_object->header.signal_count = 0;
    }
}

void set_event(EventObject* event_object) {
    process::detail::ScopedSchedulerLock sched_guard;
    set_event_locked(event_object);
}

void reset_event(EventObject* event_object) {
    process::detail::ScopedSchedulerLock sched_guard;
    reset_event_locked(event_object);
}

void set_timer(TimerObject* timer_object, uint64_t due_ms, uint64_t period_ms) {
    if (timer_object == nullptr) {
        return;
    }
    ScopedObjectLock guard(g_timer_table_lock);
    if (!timer_object->in_use) {
        return;
    }
    timer_object->armed = true;
    timer_object->due_ms = due_ms;
    timer_object->period_ms = period_ms;
    process::detail::ScopedSchedulerLock sched_guard;
    timer_object->header.signal_count = 0;
}

void cancel_timer(TimerObject* timer_object) {
    if (timer_object == nullptr) {
        return;
    }
    ScopedObjectLock guard(g_timer_table_lock);
    if (!timer_object->in_use) {
        return;
    }
    timer_object->armed = false;
    timer_object->due_ms = 0;
    timer_object->period_ms = 0;
    process::detail::ScopedSchedulerLock sched_guard;
    timer_object->header.signal_count = 0;
}

void poll_timers(uint64_t now_ms, void (*on_signal)(Header* object)) {
    Header* fired[kMaxTimerObjects] = {};
    size_t fired_count = 0;
    {
        ScopedObjectLock guard(g_timer_table_lock);
        for (TimerObject& timer_object : g_timer_objects) {
            if (!timer_object.in_use || !timer_object.armed || timer_object.due_ms > now_ms) {
                continue;
            }
            if (!try_retain(&timer_object.header)) {
                continue;
            }
            if (timer_object.period_ms != 0) {
                do {
                    timer_object.due_ms += timer_object.period_ms;
                } while (timer_object.due_ms <= now_ms);
            } else {
                timer_object.armed = false;
                timer_object.due_ms = 0;
            }
            {
                process::detail::ScopedSchedulerLock sched_guard;
                timer_object.header.signal_count = 1;
            }
            fired[fired_count++] = &timer_object.header;
        }
    }
    for (size_t i = 0; i < fired_count; ++i) {
        if (on_signal != nullptr) {
            on_signal(fired[i]);
        }
        release(fired[i]);
    }
}

ThreadObject* as_thread(Header* object) {
    if (object == nullptr || object->type != Type::thread) {
        return nullptr;
    }
    return reinterpret_cast<ThreadObject*>(object);
}

ThreadObject* create_thread_object(uint32_t tid, uint32_t pid) {
    ScopedObjectLock guard(g_thread_object_table_lock);
    for (ThreadObject& thread_object : g_thread_objects) {
        if (thread_object.in_use) {
            continue;
        }
        memset(&thread_object, 0, sizeof(thread_object));
        thread_object.header.type = Type::thread;
        thread_object.header.destroy = destroy_thread_object;
        thread_object.header.waitable = true;
        thread_object.header.manual_reset = true;
        thread_object.in_use = true;
        thread_object.tid = tid;
        thread_object.pid = pid;
        return &thread_object;
    }
    return nullptr;
}

void end_thread_object(ThreadObject* thread_object, int32_t exit_code) {
    if (thread_object == nullptr) {
        return;
    }
    process::detail::ScopedSchedulerLock sched_guard;
    if (thread_object->ended) {
        return;
    }
    thread_object->ended = true;
    thread_object->exit_code = exit_code;
    thread_object->header.signal_count = 1;
}

bool can_satisfy_wait(const Header* object) {
    return object != nullptr && object->waitable && object->signal_count > 0;
}

DirWatchObject* create_dir_watch(vfs::Vnode& directory, uint32_t mask, bool subtree) {
    if (directory.type != vfs::NodeType::directory || mask == 0) {
        return nullptr;
    }
    vfs::retain(directory);
    {
        ScopedObjectLock guard(g_dir_watch_lock);
        for (DirWatchObject& watch : g_dir_watch_objects) {
            if (watch.in_use) {
                continue;
            }
            memset(&watch, 0, sizeof(watch));
            watch.header.type = Type::dir_watch;
            watch.header.destroy = destroy_dir_watch;
            watch.header.waitable = true;
            watch.header.manual_reset = true;
            watch.header.signal_count = 0;
            watch.in_use = true;
            watch.subtree = subtree;
            watch.mask = mask;
            watch.pending_mask = 0;
            watch.directory = &directory;
            return &watch;
        }
    }
    vfs::release(directory);
    return nullptr;
}

uint32_t reset_dir_watch(DirWatchObject* watch) {
    if (watch == nullptr) {
        return 0;
    }
    ScopedObjectLock guard(g_dir_watch_lock);
    if (!watch->in_use) {
        return 0;
    }
    process::detail::ScopedSchedulerLock sched_guard;
    const uint32_t observed = watch->pending_mask;
    watch->pending_mask = 0;
    watch->header.signal_count = 0;
    return observed;
}

void notify_directory_change(const vfs::Vnode& directory, uint32_t mask, void (*on_signal)(Header* object)) {
    if (mask == 0) {
        return;
    }
    Header* woken[kMaxDirWatchObjects] = {};
    size_t woken_count = 0;
    {
        ScopedObjectLock guard(g_dir_watch_lock);
        for (DirWatchObject& watch : g_dir_watch_objects) {
            if (!watch.in_use || (watch.mask & mask) == 0) {
                continue;
            }
            bool matched = (watch.directory == &directory);
            if (!matched && watch.subtree) {
                for (const vfs::Vnode* cur = vfs::parent_of(directory); cur != nullptr; cur = vfs::parent_of(*cur)) {
                    if (cur == watch.directory) {
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched || !try_retain(&watch.header)) {
                continue;
            }
            {
                process::detail::ScopedSchedulerLock sched_guard;
                watch.pending_mask |= (watch.mask & mask);
                watch.header.signal_count = 1;
            }
            woken[woken_count++] = &watch.header;
        }
    }
    for (size_t i = 0; i < woken_count; ++i) {
        if (on_signal != nullptr) {
            on_signal(woken[i]);
        }
        release(woken[i]);
    }
}

bool try_acquire_wait(Header* object) {
    if (!can_satisfy_wait(object)) {
        return false;
    }
    if (!object->manual_reset) {
        object->signal_count -= 1;
    }
    return true;
}

SectionObject* acquire_file_section(vfs::Vnode& node, uint32_t access_mask) {
    return acquire_file_range_section(node, 0, 0, access_mask);
}

void report_object_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    const uint64_t acq = __atomic_exchange_n(&g_obj_lock_stats.acquisitions, 0u, __ATOMIC_RELAXED);
    const uint64_t cont = __atomic_exchange_n(&g_obj_lock_stats.contended, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_c = __atomic_exchange_n(&g_obj_lock_stats.wait_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_m = __atomic_exchange_n(&g_obj_lock_stats.wait_max, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_c = __atomic_exchange_n(&g_obj_lock_stats.hold_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_m = __atomic_exchange_n(&g_obj_lock_stats.hold_max, 0u, __ATOMIC_RELAXED);
    if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || acq == 0) {
        return;
    }
    auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
    const uint64_t core_cycles = window_cycles * core_count;
    console::printf(
        "smp-stats: obj-pool-lock acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
        "held=%llu%% (max %llu us)\n",
        (unsigned long long)acq,
        (unsigned long long)((cont * 100ull) / acq),
        (unsigned long long)(core_cycles != 0 ? (wait_c * 100ull) / core_cycles : 0),
        (unsigned long long)to_us(wait_m),
        (unsigned long long)((hold_c * 100ull) / window_cycles),
        (unsigned long long)to_us(hold_m));
}

} // namespace object
