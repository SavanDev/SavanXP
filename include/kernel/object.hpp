#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/credentials.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/vfs.hpp"

namespace device {
struct Device;
}

namespace net {
struct Socket;
}



namespace process {
enum class HandleKind : uint8_t;
struct Pipe;
}

namespace object {

constexpr size_t kMaxIoObjects = 256;
constexpr size_t kMaxEventObjects = 128;
constexpr size_t kMaxTimerObjects = 128;
/* The system's sections: one GLOBAL table, not per process.
 *
 * Two budgets set it (docs/kernel/SECTIONS.md#the-budget). The heap: each
 * process may hold SX_ARENA_CAPACITY (8) arenas, so a session of 8-12
 * processes with ~10 libraries and its surfaces sits near 115. And the Win32
 * subsystem: winhost makes one section per view, about 50 for Solitaire
 * before its surfaces. 512 holds a session plus several Win32 programs.
 * Running out is a clean ENOMEM, never corruption. sizeof(SectionObject) is
 * 80 bytes, so the table is 40 KiB of BSS.
 *
 * Whoever writes a library loader should first read docs/kernel/SECTIONS.md:
 * why this table -- and not a separate one for images -- is where the
 * identity of a file-backed section lives. */
constexpr size_t kMaxSectionObjects = 512;
constexpr size_t kMaxSemaphoreObjects = 64;
/* Ports: named rendezvous points (docs/desktop/DESKTOP_ARCHITECTURE.md, phase
 * 3). A handful of system services, not one per program. */
constexpr size_t kMaxPortObjects = 16;
// Ports whose creator does not act as the system share this many slots, so
// the user's processes cannot take the table from the services
// (docs/kernel/KERNEL_SECURITY.md, E3).
constexpr size_t kMaxUserPortObjects = 8;
/* One per thread slot (process::kMaxThreads): every thread has its object
 * from the moment it exists, and a handle can keep it after the thread ends. */
constexpr size_t kMaxThreadObjects = 256;
constexpr size_t kMaxDirWatchObjects = 64;
constexpr size_t kPortNameCapacity = 32;
constexpr size_t kPortPendingCapacity = 8;

enum class Type : uint8_t {
    none = 0,
    io = 1,
    process = 2,
    thread = 3,
    event = 4,
    semaphore = 5,
    timer = 6,
    section = 7,
    port = 8,
    device_claim = 9,
    dir_watch = 10,
};

enum Access : uint32_t {
    access_none = 0,
    access_read = 1u << 0,
    access_write = 1u << 1,
    access_execute = 1u << 2,
    access_query = 1u << 3,
    access_modify = 1u << 4,
    access_synchronize = 1u << 5,
};

enum HandleFlags : uint32_t {
    handle_none = 0,
    handle_inherit = 1u << 0,
    handle_protect_close = 1u << 1,
};

struct Header {
    Type type;
    uint16_t attributes;
    uint32_t refcount;
    void (*destroy)(Header* self);

    // Estado de espera genérico: cualquier objeto con waitable=true puede
    // pasarse a can_satisfy_wait()/try_acquire_wait() sin que estas funciones
    // conozcan el tipo concreto. signal_count > 0 == satisfecho; manual_reset
    // controla si try_acquire_wait lo consume (auto-reset) o lo deja intacto.
    bool waitable;
    bool manual_reset;
    int32_t signal_count;
};

struct IoObject {
    Header header;
    bool in_use;
    process::HandleKind kind;
    uint32_t open_flags;
    vfs::Vnode* node;
    device::Device* device;
    net::Socket* socket;
    process::Pipe* pipe;
    size_t offset;
    // A directory's listing position (readdir), open while the handle is.
    vfs::DirCursor cursor;
    // A device's word of per-descriptor state (device::Device's *_state
    // hooks), zero when the handle is opened.
    uint64_t device_state;
    // Hardware inventory PCI instance id held via lifecycle::Holder::handle
    // while this I/O object is open (0 when not backed by a PCI device).
    uint32_t held_pci_id;
};

struct EventObject {
    Header header;
    bool in_use;
};

struct DirWatchObject {
    Header header;
    bool in_use;
    bool subtree;
    uint32_t mask;
    uint32_t pending_mask;
    vfs::Vnode* directory;
};

struct TimerObject {
    Header header;
    bool in_use;
    bool armed;
    uint64_t due_ms;
    uint64_t period_ms;
};

struct SectionObject {
    Header header;
    bool in_use;
    // The section comes from a file (section_open), not from section_create.
    // File-backed ones are shared across processes by source file; anonymous
    // ones never are.
    uint8_t file_backed;
    uint8_t external_memory;
    uint8_t uncached;
    uint32_t access_mask;
    // Valid only with file_backed. The cache key: two requests for the same
    // file find the same section and so the same physical pages. The vnode is
    // unique across volumes, and the section holds it (vfs::retain), so its
    // slot is not reused while the section lives. See docs/kernel/SECTIONS.md
    // for what it does NOT cover.
    vfs::Vnode* source_node;
    /* Offset and length of the part of the file backing the section. They are
     * part of the cache key with source_node: the whole file and one slice of
     * it are different sections, and mixing them up returns a section larger
     * than the one asked for. */
    uint64_t source_offset;
    uint64_t source_length;
    // The file's content generation (vfs::Vnode::content_generation) the pages
    // were read at, the last part of the cache key: a file written since is
    // read again instead of served from a stale copy. Views already mapped
    // keep the bytes they were mapped with.
    uint32_t source_generation;
    uint64_t size_bytes;
    uint64_t page_count;
    memory::PageAllocation allocation;
    uint64_t* physical_pages;
    // Views of this section unmapped from an address space that other cores
    // had loaded: their references wait on vm's deferred list until those
    // cores flush their TLB (docs/roadmaps/done/THREADS_ROADMAP.md, phase 2).
    SectionObject* deferred_next;
    uint32_t deferred_refs;
    uint32_t deferred_cpus;
    uint64_t deferred_sequence;
};

struct SemaphoreObject {
    Header header;
    bool in_use;
    int32_t max_count;
};

/* What a handle to a thread names (docs/roadmaps/done/THREADS_ROADMAP.md). The
 * thread holds one reference while it exists and each handle another, so the
 * object outlives the thread: it is how a waiter learns the thread ended and
 * with which code. Waitable and manual-reset: signaled once, at the end, and
 * waiting consumes nothing -- pthread_join and WaitForSingleObject(hThread). */
struct ThreadObject {
    Header header;
    bool in_use;
    bool ended;
    uint32_t tid;
    uint32_t pid;
    int32_t exit_code;
};

/*
 * A port is how a process finds a service without inheriting a channel from it:
 * the service creates the port under a name, a client connects by that name.
 * Connecting creates two pipes; the client keeps one end of each and the other
 * two wait in the port, with the client's pid, until the service accepts. The
 * port is waitable: signaled while connections are pending. Closing the last
 * handle to it frees the name and drops what was never accepted, which the
 * client sees as end of stream.
 */
struct PortConnection {
    uint32_t client_pid;
    cred::Credentials client; /* when it connected: it may lower itself later */
    Header* server_read;  /* client -> server pipe, read end */
    Header* server_write; /* server -> client pipe, write end */
};

struct PortObject {
    Header header;
    bool in_use;
    char name[kPortNameCapacity];
    /* Who created it, as they were then. Names are first come, first served,
     * so a client that trusts the answers checks this (PORT_CONNECT_EX). */
    cred::Credentials creator;
    uint32_t pending_head;
    uint32_t pending_count;
    PortConnection pending[kPortPendingCapacity];
};

void retain(Header* object);
// Increments the reference count only if it is currently non-zero (atomic CAS).
// Returns false if the object is already being destroyed.
bool try_retain(Header* object);
// Decrements refcount atomically only when it is > 1 (never runs destroy).
// Clears `object` and returns true on success; returns false leaving `object`
// untouched if this is the last reference.
bool release_if_not_last(Header*& object);
void release(Header*& object);
IoObject* as_io(Header* object);
const IoObject* as_io(const Header* object);
EventObject* as_event(Header* object);
const EventObject* as_event(const Header* object);
DirWatchObject* as_dir_watch(Header* object);
const DirWatchObject* as_dir_watch(const Header* object);
TimerObject* as_timer(Header* object);
const TimerObject* as_timer(const Header* object);
SectionObject* as_section(Header* object);
const SectionObject* as_section(const Header* object);
SemaphoreObject* as_semaphore(Header* object);
const SemaphoreObject* as_semaphore(const Header* object);
EventObject* create_event(bool manual_reset, bool initial_state);
DirWatchObject* create_dir_watch(vfs::Vnode& directory, uint32_t mask, bool subtree);
// Clears pending changes and returns the bitmask observed since creation or
// the previous reset.
uint32_t reset_dir_watch(DirWatchObject* watch);
// Signals matching directory watches after a VFS mutation. Invokes on_signal
// after releasing g_dir_watch_lock and g_scheduler_lock.
void notify_directory_change(const vfs::Vnode& directory, uint32_t mask, void (*on_signal)(Header* object));
TimerObject* create_timer(bool manual_reset);
SectionObject* create_section(uint64_t size_bytes, uint32_t access_mask);
// Section backed by contiguous physical pages (DMA buffer, shared ring, or
// MMIO BAR). When `own_pages` is false (MMIO), destroy_section() does not free
// the pages; when `own_pages` is true (RAM), destroy_section() frees them once
// all handles, views and TLB shootdowns have completed. Never executable.
SectionObject* create_external_section(uint64_t physical_base, uint64_t page_count,
    uint32_t access_mask, bool uncached, bool own_pages = false);
// Devuelve una seccion respaldada por el archivo, REUSANDO la existente si ya
// hay una para ese inode. Devuelve nullptr solo si no se pudo crear ninguna.
// No deja referencia puesta, igual que create_section: la que instala el handle
// la toma. Retener aqui seria una referencia de mas y la seccion no muere nunca.
SectionObject* acquire_file_section(vfs::Vnode& node, uint32_t access_mask);
/* Idem pero solo un rango del archivo: [offset, offset+length). Un PT_LOAD es
 * un tramo del archivo, no el archivo entero, y mapear la seccion completa por
 * segmento pondria los bytes en la direccion que no les corresponde. offset==0
 * con length==0 significa "el archivo entero", igual que acquire_file_section. */
SectionObject* acquire_file_range_section(
    vfs::Vnode& node,
    uint64_t offset,
    uint64_t length,
    uint32_t access_mask);
SectionObject* clone_section(const SectionObject& source,
                             bool (*should_abort)(void*) = nullptr,
                             void (*yield_point)(void*) = nullptr,
                             void* callback_context = nullptr);
SemaphoreObject* create_semaphore(int32_t initial_count, int32_t max_count);
PortObject* as_port(Header* object);
ThreadObject* as_thread(Header* object);
/* nullptr if the table is full. No reference is left on the object, as with
 * create_event: whoever keeps it takes one. */
ThreadObject* create_thread_object(uint32_t tid, uint32_t pid);
/* Marks the thread ended with `exit_code` and signals the object. The caller
 * wakes the waiters (process::notify_object_signal). Once only. */
void end_thread_object(ThreadObject* thread_object, int32_t exit_code);
/* nullptr if the name is taken or the table is full. No reference is left on
 * the object, as with create_section: the handle that installs it takes one. */
PortObject* create_port(const char* name);
PortObject* find_port(const char* name);
// Whether only a creator that acts as the system may take `name`: the names
// of the system's services, and everything under "sys.".
bool port_name_is_reserved(const char* name);
// How many live ports were created by someone who does not act as the system.
size_t user_port_count();
/* Takes over the references in `connection`. false if the queue is full. */
bool port_enqueue(PortObject* port, const PortConnection& connection);
/* Hands over the oldest pending connection's references. false if none. */
bool port_dequeue(PortObject* port, PortConnection& connection);
void set_event(EventObject* event_object);
void reset_event(EventObject* event_object);
void set_event_locked(EventObject* event_object);
void reset_event_locked(EventObject* event_object);
void set_timer(TimerObject* timer_object, uint64_t due_tick, uint64_t period_ticks);
void cancel_timer(TimerObject* timer_object);
void poll_timers(uint64_t now_ms, void (*on_signal)(Header* object));
// Adds release_count (>0) to the semaphore count without exceeding max_count.
// Returns false without modifying state if the result would exceed max_count.
bool release_semaphore(SemaphoreObject* semaphore_object, int32_t release_count, int32_t* previous_count);
bool release_semaphore_locked(SemaphoreObject* semaphore_object, int32_t release_count, int32_t* previous_count);
bool can_satisfy_wait(const Header* object);
// Live sections in the table and how many are file-backed.
void section_live_counts(uint32_t& live, uint32_t& file_backed);
bool try_acquire_wait(Header* object);
// Reports object-pool and port lock stats for the current smp-stats window.
void report_object_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);

} // namespace object
