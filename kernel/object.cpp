#include "kernel/object.hpp"

#include "kernel/heap.hpp"
#include "kernel/physical_memory.hpp"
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
constexpr uint64_t kMaxSectionBytes = 64ULL << 20;

uint64_t align_up(uint64_t value, uint64_t alignment) {
    const uint64_t mask = alignment - 1;
    return (value + mask) & ~mask;
}

void destroy_event(Header* header) {
    EventObject* event_object = as_event(header);
    if (event_object == nullptr) {
        return;
    }
    memset(event_object, 0, sizeof(*event_object));
}

void destroy_thread_object(Header* header) {
    ThreadObject* thread_object = as_thread(header);
    if (thread_object == nullptr) {
        return;
    }
    memset(thread_object, 0, sizeof(*thread_object));
}

void destroy_timer(Header* header) {
    TimerObject* timer_object = as_timer(header);
    if (timer_object == nullptr) {
        return;
    }
    memset(timer_object, 0, sizeof(*timer_object));
}

void destroy_section(Header* header) {
    SectionObject* section_object = as_section(header);
    if (section_object == nullptr) {
        return;
    }

    if (section_object->physical_pages != nullptr) {
        if (section_object->external_memory == 0) {
            for (uint64_t page_index = 0; page_index < section_object->page_count; ++page_index) {
                if (section_object->physical_pages[page_index] != 0) {
                    (void)memory::free_pages(section_object->physical_pages[page_index], 1);
                }
            }
        }
        heap::free(section_object->physical_pages);
    }

    vfs::Vnode* released = section_object->file_backed != 0 ? section_object->source_node : nullptr;
    memset(section_object, 0, sizeof(*section_object));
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
    // sees end of stream instead of waiting forever.
    while (port_dequeue(port, connection)) {
        release(connection.server_read);
        release(connection.server_write);
    }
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
    memset(semaphore_object, 0, sizeof(*semaphore_object));
}

} // namespace

void retain(Header* object) {
    if (object != nullptr) {
        object->refcount += 1;
    }
}

void release(Header*& object) {
    Header* current = object;
    object = nullptr;
    if (current == nullptr) {
        return;
    }

    if (current->refcount != 0) {
        current->refcount -= 1;
    }
    if (current->refcount == 0 && current->destroy != nullptr) {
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

/* Reserva una ranura de seccion y sus paginas fisicas, con el grant pedido.
 * No borra las paginas: el que llama decide si las deja en cero (una seccion
 * anonima) o si las llena desde otro lado (una respaldada por archivo). */
static SectionObject* allocate_section(uint64_t aligned_size, uint64_t page_count, uint32_t access_mask) {
    for (SectionObject& section_object : g_section_objects) {
        if (section_object.in_use) {
            continue;
        }

        memset(&section_object, 0, sizeof(section_object));
        section_object.physical_pages = static_cast<uint64_t*>(
            heap::allocate(static_cast<size_t>(page_count * sizeof(uint64_t)), alignof(uint64_t)));
        if (section_object.physical_pages == nullptr) {
            return nullptr;
        }
        memset(section_object.physical_pages, 0, static_cast<size_t>(page_count * sizeof(uint64_t)));

        for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
            memory::PageAllocation page = {};
            if (!memory::allocate_page(page)) {
                for (uint64_t rollback = 0; rollback < page_index; ++rollback) {
                    if (section_object.physical_pages[rollback] != 0) {
                        (void)memory::free_pages(section_object.physical_pages[rollback], 1);
                    }
                }
                heap::free(section_object.physical_pages);
                memset(&section_object, 0, sizeof(section_object));
                return nullptr;
            }

            memset(page.virtual_address, 0, memory::kPageSize);
            section_object.physical_pages[page_index] = page.physical_address;
        }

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
    for (SectionObject& section_object : g_section_objects) {
        if (section_object.in_use) {
            continue;
        }
        memset(&section_object, 0, sizeof(section_object));
        section_object.physical_pages = static_cast<uint64_t*>(
            heap::allocate(static_cast<size_t>(page_count * sizeof(uint64_t)), alignof(uint64_t)));
        if (section_object.physical_pages == nullptr) {
            return nullptr;
        }
        for (uint64_t i = 0; i < page_count; ++i) {
            section_object.physical_pages[i] = physical_base + (i * memory::kPageSize);
        }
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
    return nullptr;
}

/* Devuelve la seccion ya cargada para este inode, o nullptr. Solo hay una por * inode: la tabla tiene 256 lugares y el punto de este cache es no multiplicar
 * las paginas fisicas de una libreria entre procesos. */
void section_live_counts(uint32_t& live, uint32_t& file_backed) {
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

static SectionObject* find_file_section(const vfs::Vnode* source, uint64_t offset, uint64_t length) {
    if (source == nullptr) {
        return nullptr;
    }
    for (SectionObject& section_object : g_section_objects) {
        if (!section_object.in_use || section_object.file_backed == 0) {
            continue;
        }
        /* The key includes the range. With the file alone, asking for a slice
         * returned the whole file's section and the segment ended up mapped
         * with the complete image instead of its own. */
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
        if (SectionObject* existing = find_file_section(source, offset, size_bytes)) {
            /* NO se retiene aca. create_section tampoco deja referencia puesta:
             * la establish el llamador al instalar el handle (install_handle
             * hace retain). Retener aqui y dejar que install_handle retenga
             * otra vez deja una referencia de mas y la seccion no muere nunca. */
            return existing;
        }
    }

    SectionObject* section_object = allocate_section(aligned_size, page_count, access_mask);
    if (section_object == nullptr) {
        return nullptr;
    }

    section_object->file_backed = 1;
    // The section holds its file for as long as it lives (destroy_section
    // releases it), so the node and its slot are not reused under it.
    section_object->source_node = source;
    if (source != nullptr) {
        vfs::retain(*source);
    }
    section_object->source_offset = offset;
    section_object->source_length = size_bytes;
    section_object->source_generation = node.content_generation;

    /* The whole file is read into the pages just reserved. If the file turns
     * out shorter than vnode.size promised, the section keeps zeros in its
     * tail and is returned anyway: a binary truncated mid-read is no reason
     * to bring down the process that asked, and the loader will fail when it
     * validates the ELF. A real read error is not tolerated: it is reported. */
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
                /* A read error, not a short file: no section is handed out
                 * with pages the device never filled. */
                destroy_section(&section_object->header);
                return nullptr;
            }
            /* The file ended before its promised size: the rest stays zero. */
            break;
        }
        filled += got;
    }

    return section_object;
}

SectionObject* clone_section(const SectionObject& source) {
    if (!source.in_use || source.external_memory != 0) {
        return nullptr;
    }

    SectionObject* section_object = create_section(source.size_bytes, source.access_mask);
    if (section_object == nullptr) {
        return nullptr;
    }

    uint64_t remaining = source.size_bytes;
    for (uint64_t page_index = 0; page_index < source.page_count; ++page_index) {
        const size_t page_bytes = static_cast<size_t>(remaining > memory::kPageSize ? memory::kPageSize : remaining);
        memcpy(
            vm::physical_to_virtual(section_object->physical_pages[page_index]),
            vm::physical_to_virtual(source.physical_pages[page_index]),
            page_bytes);
        if (remaining <= memory::kPageSize) {
            break;
        }
        remaining -= memory::kPageSize;
    }
    return section_object;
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

    if (name == nullptr || name[0] == '\0' || find_port(name) != nullptr) {
        return nullptr;
    }
    while (name[length] != '\0') {
        if (length + 1u >= kPortNameCapacity) {
            return nullptr;
        }
        ++length;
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
    if (port == nullptr || port->pending_count >= kPortPendingCapacity) {
        return false;
    }
    const uint32_t tail = (port->pending_head + port->pending_count) % kPortPendingCapacity;
    port->pending[tail] = connection;
    port->pending_count += 1u;
    port->header.signal_count = static_cast<int32_t>(port->pending_count);
    return true;
}

bool port_dequeue(PortObject* port, PortConnection& connection) {
    if (port == nullptr || port->pending_count == 0) {
        return false;
    }
    connection = port->pending[port->pending_head];
    port->pending[port->pending_head] = {};
    port->pending_head = (port->pending_head + 1u) % kPortPendingCapacity;
    port->pending_count -= 1u;
    port->header.signal_count = static_cast<int32_t>(port->pending_count);
    return true;
}

SemaphoreObject* create_semaphore(int32_t initial_count, int32_t max_count) {
    if (max_count <= 0 || initial_count < 0 || initial_count > max_count) {
        return nullptr;
    }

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

bool release_semaphore(SemaphoreObject* semaphore_object, int32_t release_count, int32_t* previous_count) {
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

void set_event(EventObject* event_object) {
    if (event_object != nullptr && event_object->in_use) {
        event_object->header.signal_count = 1;
    }
}

void reset_event(EventObject* event_object) {
    if (event_object != nullptr && event_object->in_use) {
        event_object->header.signal_count = 0;
    }
}

void set_timer(TimerObject* timer_object, uint64_t due_ms, uint64_t period_ms) {
    if (timer_object == nullptr || !timer_object->in_use) {
        return;
    }
    timer_object->armed = true;
    timer_object->header.signal_count = 0;
    timer_object->due_ms = due_ms;
    timer_object->period_ms = period_ms;
}

void cancel_timer(TimerObject* timer_object) {
    if (timer_object == nullptr || !timer_object->in_use) {
        return;
    }
    timer_object->armed = false;
    timer_object->header.signal_count = 0;
    timer_object->due_ms = 0;
    timer_object->period_ms = 0;
}

void poll_timers(uint64_t now_ms, void (*on_signal)(Header* object)) {
    for (TimerObject& timer_object : g_timer_objects) {
        if (!timer_object.in_use || !timer_object.armed || timer_object.due_ms > now_ms) {
            continue;
        }

        timer_object.header.signal_count = 1;
        if (timer_object.period_ms != 0) {
            do {
                timer_object.due_ms += timer_object.period_ms;
            } while (timer_object.due_ms <= now_ms);
        } else {
            timer_object.armed = false;
            timer_object.due_ms = 0;
        }

        if (on_signal != nullptr) {
            on_signal(&timer_object.header);
        }
    }
}

ThreadObject* as_thread(Header* object) {
    if (object == nullptr || object->type != Type::thread) {
        return nullptr;
    }
    return reinterpret_cast<ThreadObject*>(object);
}

ThreadObject* create_thread_object(uint32_t tid, uint32_t pid) {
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
    if (thread_object == nullptr || thread_object->ended) {
        return;
    }
    thread_object->ended = true;
    thread_object->exit_code = exit_code;
    thread_object->header.signal_count = 1;
}

bool can_satisfy_wait(const Header* object) {
    return object != nullptr && object->waitable && object->signal_count > 0;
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

} // namespace object
