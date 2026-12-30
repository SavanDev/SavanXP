#include "kernel/block.hpp"

#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/string.hpp"

namespace {

// Guards the block device table, writeback queue, read cache and in-flight
// command metadata (SMP_ROADMAP.md, slice 5.6a). NEVER held across a device
// driver call (read/write/flush/enumerate/shutdown) or g_unlocked_wait, so
// partition devices can forward to their parent disk without recursing and
// disk waits never hold a spinlock.
sync::SpinLock g_block_lock{lock_rank::Rank::block};

struct BlockLockStats {
    uint64_t acquisitions;
    uint64_t contended;
    uint64_t wait_cycles;
    uint64_t wait_max;
    uint64_t hold_cycles;
    uint64_t hold_max;
};

BlockLockStats g_block_lock_stats = {};

void record_block_lock_acquire(bool waited, uint64_t wait_cycles) {
    __atomic_fetch_add(&g_block_lock_stats.acquisitions, 1u, __ATOMIC_RELAXED);
    if (waited) {
        __atomic_fetch_add(&g_block_lock_stats.contended, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_block_lock_stats.wait_cycles, wait_cycles, __ATOMIC_RELAXED);
        uint64_t cur = __atomic_load_n(&g_block_lock_stats.wait_max, __ATOMIC_RELAXED);
        while (wait_cycles > cur &&
               !__atomic_compare_exchange_n(&g_block_lock_stats.wait_max, &cur, wait_cycles,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }
}

void record_block_lock_release(uint64_t hold_cycles) {
    __atomic_fetch_add(&g_block_lock_stats.hold_cycles, hold_cycles, __ATOMIC_RELAXED);
    uint64_t cur = __atomic_load_n(&g_block_lock_stats.hold_max, __ATOMIC_RELAXED);
    while (hold_cycles > cur &&
           !__atomic_compare_exchange_n(&g_block_lock_stats.hold_max, &cur, hold_cycles,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

class ScopedBlockLock {
public:
    ScopedBlockLock() : saved_if_(arch::save_and_disable_interrupts()), start_(0), locked_(true) {
        const uint64_t before = arch::read_timestamp_counter();
        const bool waited = sync::acquire(g_block_lock);
        const uint64_t now = arch::read_timestamp_counter();
        start_ = now;
        record_block_lock_acquire(waited, waited ? (now - before) : 0);
    }

    ~ScopedBlockLock() {
        if (locked_) {
            unlock();
        }
    }

    void unlock() {
        if (!locked_) {
            return;
        }
        const uint64_t hold = arch::read_timestamp_counter() - start_;
        record_block_lock_release(hold);
        sync::release(g_block_lock);
        arch::restore_interrupts(saved_if_);
        locked_ = false;
    }

    void relock() {
        if (locked_) {
            return;
        }
        saved_if_ = arch::save_and_disable_interrupts();
        const uint64_t before = arch::read_timestamp_counter();
        const bool waited = sync::acquire(g_block_lock);
        const uint64_t now = arch::read_timestamp_counter();
        start_ = now;
        record_block_lock_acquire(waited, waited ? (now - before) : 0);
        locked_ = true;
    }

    ScopedBlockLock(const ScopedBlockLock&) = delete;
    ScopedBlockLock& operator=(const ScopedBlockLock&) = delete;

private:
    uint64_t saved_if_;
    uint64_t start_;
    bool locked_;
};

// Non-spinning storage ownership gate: holds the CPU index of the core that
// currently owns VFS/filesystem/storage execution, or kNoStorageOwner when
// free. Other storage callers park at the door (WaitReason::storage) rather
// than spinning with IF=0.
constexpr uint32_t kNoStorageOwner = 0xffffffffu;
uint32_t g_storage_owner_cpu = kNoStorageOwner;

// Physical disks, the LiveCD ramdisk and up to 32 partition devices share
// this table. Keep room for both when increasing the partition capacity.
constexpr size_t kMaxBlockDevices = 64;

struct Device {
    bool present;
    uint32_t id;
    const block::DeviceOps* ops;
    void* context;
    uint32_t sector_count;
    bool writable;
    const char* name;
    const block::DeviceIdentity* identity;
    // Writeback state: the device took writes since its last flush, or a
    // background write failed and the queue for it is stuck (see fail()).
    bool unflushed;
    bool failed;
    // Hardware inventory instance id of the backing PCI controller (0 if none).
    uint32_t pci_id;
};

Device g_devices[kMaxBlockDevices] = {};
size_t g_device_count = 0;
uint32_t g_next_id = 1;
uint32_t g_generation = 1;
bool g_ready = false;

const block::Driver* g_drivers[block::kMaxDrivers] = {};
size_t g_driver_count = 0;

bool device_for_index(size_t index, Device*& device) {
    if (index >= g_device_count) {
        device = nullptr;
        return false;
    }
    device = &g_devices[index];
    return device->present;
}

// Validacion comun a cualquier medio. La hace el core una sola vez y los
// drivers se quedan solo con lo suyo: el tope de 255 sectores por comando, por
// ejemplo, es del protocolo ATA y no del contrato de block::.
bool request_in_range(const Device& device, uint32_t lba, uint32_t sector_count, const void* buffer) {
    if (!device.present || device.ops == nullptr || buffer == nullptr || sector_count == 0) {
        return false;
    }
    return lba < device.sector_count && sector_count <= (device.sector_count - lba);
}

// --- Writeback queue ----------------------------------------------------
//
// One FIFO for every device with deferred_writes. A record is a write (its
// data copied in) or an ordering point (sector_count == 0). Records reach their
// device in queue order, and an ordering point becomes a device flush, so the
// medium sees exactly the order a synchronous caller would have produced, only
// later. See docs/kernel/BLOCK_WRITEBACK.md.

struct Pending {
    Pending* next;
    size_t device;
    uint32_t lba;
    uint32_t sector_count; // 0: an ordering point
    uint32_t written;      // sectors already on the device, for a record split across steps
    uint64_t queued_ms;
    uint64_t ticket;
    uint8_t* data;         // right after the record, in the same allocation
};

// Beyond this a writer waits, draining the queue itself, so a fast writer
// cannot fill kernel memory faster than the disk empties it. It is the
// fallback: the system call door parks callers that may reach storage well
// before it (kParkCallersBytes), so only a call that queues more than the gap
// between the two drains under the lock.
constexpr uint64_t kMaxQueuedBytes = 8u * 1024u * 1024u;
// The door's throttle: past kParkCallersBytes a system call that may reach
// storage parks before it starts, and the queue lets it go again once it is
// back under kResumeCallersBytes. The gap between the two is what a writer
// gets to queue per turn.
constexpr uint64_t kParkCallersBytes = 4u * 1024u * 1024u;
constexpr uint64_t kResumeCallersBytes = 2u * 1024u * 1024u;
// One step moves at most this much, so an idle CPU hands the processor back
// within one device command.
constexpr uint32_t kStepSectors = 128;
// A queue nobody drains because no CPU goes idle is drained from the timer:
// once the oldest record is this old and no other step has moved the queue
// for as long, one step per kForcedStepIntervalMs.
constexpr uint64_t kMaxAgeMs = 1000;
constexpr uint64_t kForcedStepIntervalMs = 100;

Pending* g_queue_head = nullptr;
Pending* g_queue_tail = nullptr;
uint64_t g_clock_ms = 0;
uint64_t g_last_forced_ms = 0;
// When a step the timer did not force last moved the queue. A queue whose
// oldest record is old while an idle core or a read keeps stepping it is
// waiting for a slow disk, not starving: forcing a step then only takes the
// next command from that core and runs it in the tick, under the kernel lock
// with interrupts off, for as long as the disk takes.
uint64_t g_background_progress_ms = 0;
bool g_forcing_step = false;
block::WritebackStats g_stats = {};
uint64_t g_last_ticket = 0, g_completed_ticket = 0;
uint8_t g_stage[static_cast<size_t>(kStepSectors) * block::kSectorSize];

bool defers(const Device& device) {
    return device.ops->deferred_writes;
}

// A disk whose reads wait without the kernel lock: every one that queues its
// writes, and a written-through one that asks for it (a USB stick).
bool reads_unlocked(const Device& device) {
    return defers(device) || device.ops->unlocked_reads;
}

// --- Read cache ---------------------------------------------------------
//
// Small reads of a physical disk (a directory block, an ELF header, 64 bytes
// of a section table) are answered from memory the second time. Direct
// mapped, one sector per slot, for devices with deferred_writes only: a
// partition forwards to its disk and is served by the disk's slots, so one
// sector has one copy whatever name it is read under.
//
// Coherence is one rule: a slot always holds the newest bytes ISSUED for its
// sector, queued or landed. Every write to such a device passes through
// write_cached(), which refreshes the slots it covers before it returns, and
// a miss fills its slots from the device with the queue laid over it. So a
// hit needs no look at the queue. See docs/kernel/BLOCK_WRITEBACK.md.
constexpr size_t kCacheSlots = 2048; // 1 MiB of sectors
// Longer requests are bulk file data: they bypass the cache instead of
// evicting the small records it is for.
constexpr uint32_t kCacheMaxRequest = 8;

struct CacheSlot {
    bool valid;
    uint16_t device;
    uint32_t lba;
};

CacheSlot g_cache_slots[kCacheSlots] = {};
uint8_t g_cache_data[kCacheSlots][block::kSectorSize];
block::ReadCacheStats g_cache_stats = {};

size_t cache_slot_for(size_t device, uint32_t lba) {
    return (static_cast<size_t>(lba) * 2654435761u + device * 40503u) % kCacheSlots;
}

const uint8_t* cache_find(size_t device, uint32_t lba) {
    const size_t slot = cache_slot_for(device, lba);
    const CacheSlot& entry = g_cache_slots[slot];
    return entry.valid && entry.device == device && entry.lba == lba ? g_cache_data[slot] : nullptr;
}

void cache_store(size_t device, uint32_t lba, const uint8_t* sector) {
    const size_t slot = cache_slot_for(device, lba);
    g_cache_slots[slot] = {true, static_cast<uint16_t>(device), lba};
    memcpy(g_cache_data[slot], sector, block::kSectorSize);
}

// A write: the slots that hold one of its sectors get the new bytes. A small
// write also takes the slots it does not hold, since what was just written is
// what is read next (a directory block, then its lookup).
void cache_note_write(size_t device, uint32_t lba, uint32_t sector_count, const uint8_t* data) {
    for (uint32_t offset = 0; offset < sector_count; ++offset) {
        const uint8_t* sector = data + static_cast<size_t>(offset) * block::kSectorSize;
        if (sector_count <= kCacheMaxRequest || cache_find(device, lba + offset) != nullptr) {
            cache_store(device, lba + offset, sector);
        }
    }
}

void cache_forget_device(size_t device) {
    for (CacheSlot& entry : g_cache_slots) {
        if (entry.valid && entry.device == device) {
            entry.valid = false;
        }
    }
}

void enqueue(Pending* record) {
    record->next = nullptr;
    record->queued_ms = g_clock_ms;
    record->ticket = ++g_last_ticket;
    if (g_queue_tail != nullptr) {
        g_queue_tail->next = record;
    } else {
        g_queue_head = record;
    }
    g_queue_tail = record;
}

void pop_head() {
    if (!g_forcing_step) {
        g_background_progress_ms = g_clock_ms;
    }
    Pending* record = g_queue_head;
    g_queue_head = record->next;
    if (g_queue_head == nullptr) {
        g_queue_tail = nullptr;
    }
    g_stats.queued_bytes -= static_cast<uint64_t>(record->sector_count - record->written) * block::kSectorSize;
    g_completed_ticket = record->ticket;
    heap::free(record);
}

// A device that refused a background write keeps its queue: dropping the
// record and going on would let later records land without it, which is the
// one thing the ordering promises not to do. Its writers start failing.
void fail(Device& device, const char* what) {
    if (!device.failed) {
        console::printf("block: %s: background %s failed; queued writes kept, device now refuses writes\n",
            device.name, what);
    }
    device.failed = true;
    ++g_stats.failures;
}

// --- One step, in three parts -------------------------------------------
//
// A step is one device command: prepare() picks it under the kernel lock,
// execute() sends it and waits for the device, complete() applies the result
// under the lock. Synchronous callers do all three at once (step()). The idle
// core of an SMP machine runs execute() with the kernel lock released
// (begin/run/finish_writeback_step), so the disk wait stops every other core
// no longer; see docs/kernel/BLOCK_WRITEBACK.md.
//
// While a command is in flight the queue is consistent: its records stay
// queued until complete() pops them, so reads still lay them over the device
// data, and the bytes the device is given (the record's own buffer or
// g_stage) are not touched by anyone else. Only the device is busy: every
// path that calls into a driver settles the command first.

struct InFlight {
    // Which command this is. A core that ran one without the lock finishes
    // it only if nobody completed it meanwhile: by then g_in_flight may hold
    // another core's command.
    uint64_t sequence;
    bool active;   // prepared and not yet completed; written under the lock
    bool done;     // execute() returned; atomic, written by the executing core
    bool ok;
    bool flush;
    size_t device;
    const block::DeviceOps* ops;
    void* context;
    uint32_t lba;
    uint32_t count;
    uint32_t remaining;
    size_t merged;
    const uint8_t* source;
};

InFlight g_in_flight = {};
uint64_t g_command_sequence = 0;

// A read waiting for its disk with the kernel lock released. No command is
// begun meanwhile, so the one it waited for is the last before its own.
block::UnlockedWait g_unlocked_wait = nullptr;
bool g_reading_unlocked = false;
// The context of the disk that read waits for (unlocked_read_context).
const void* g_unlocked_read_context = nullptr;
// The newest durability frontier a caller asked to wait for.
uint64_t g_wanted_ticket = 0;

enum class Prepared {
    nothing,   // the queue is empty, or stuck behind a failed device
    finished,  // an ordering point with nothing to flush: popped already
    command,   // g_in_flight holds a device command to execute
};

Prepared prepare() {
    sync::assert_held(g_block_lock, "block::prepare");
    Pending* record = g_queue_head;
    if (record == nullptr) {
        return Prepared::nothing;
    }
    Device& device = g_devices[record->device];
    if (device.failed) {
        return Prepared::nothing;
    }
    ++g_stats.steps;

    InFlight& command = g_in_flight;
    command = {};
    command.sequence = ++g_command_sequence;
    command.device = record->device;
    command.ops = device.ops;
    command.context = device.context;
    if (record->sector_count == 0) {
        if (!device.unflushed || device.ops->flush == nullptr) {
            device.unflushed = false;
            pop_head();
            return Prepared::finished;
        }
        command.flush = true;
        command.active = true;
        return Prepared::command;
    }

    // The head record, from where an earlier step left it, plus any whole
    // records right behind it that continue it on the same device, up to one
    // step's worth. A lone record is written from its own buffer.
    const uint32_t remaining = record->sector_count - record->written;
    uint32_t count = remaining < kStepSectors ? remaining : kStepSectors;
    const uint32_t lba = record->lba + record->written;
    const uint8_t* source = record->data + static_cast<size_t>(record->written) * block::kSectorSize;
    size_t merged = 0;
    if (count == remaining) {
        for (Pending* next = record->next; next != nullptr && next->sector_count != 0 &&
             next->device == record->device && next->lba == lba + count &&
             count + next->sector_count <= kStepSectors; next = next->next) {
            if (merged == 0) {
                memcpy(g_stage, source, static_cast<size_t>(count) * block::kSectorSize);
                source = g_stage;
            }
            memcpy(g_stage + static_cast<size_t>(count) * block::kSectorSize, next->data,
                static_cast<size_t>(next->sector_count) * block::kSectorSize);
            count += next->sector_count;
            ++merged;
        }
    }
    command.lba = lba;
    command.count = count;
    command.remaining = remaining;
    command.merged = merged;
    command.source = source;
    command.active = true;
    return Prepared::command;
}

// The device wait. Runs with g_block_lock NOT held; touches only the driver
// and the bytes prepare() chose.
void execute() {
    InFlight& command = g_in_flight;
    command.ok = command.flush
        ? command.ops->flush(command.context)
        : command.ops->write(command.context, command.lba, command.count, command.source);
    __atomic_store_n(&command.done, true, __ATOMIC_RELEASE);
}

bool complete() {
    sync::assert_held(g_block_lock, "block::complete");
    InFlight& command = g_in_flight;
    command.active = false;
    Device& device = g_devices[command.device];
    if (command.flush) {
        if (!command.ok) {
            fail(device, "flush");
            return false;
        }
        ++g_stats.device_flushes;
        device.unflushed = false;
        pop_head();
        return true;
    }
    if (!command.ok) {
        fail(device, "write");
        return false;
    }
    ++g_stats.device_writes;
    device.unflushed = true;
    if (!g_forcing_step) {
        g_background_progress_ms = g_clock_ms;
    }
    if (command.count < command.remaining) {
        g_queue_head->written += command.count;
        g_stats.queued_bytes -= static_cast<uint64_t>(command.count) * block::kSectorSize;
        return true;
    }
    pop_head();
    for (size_t index = 0; index < command.merged; ++index) {
        pop_head();
    }
    return true;
}

// Settles any in-flight command without spinning under g_block_lock.
void settle_locked(ScopedBlockLock& guard) {
    while (g_in_flight.active) {
        if (!__atomic_load_n(&g_in_flight.done, __ATOMIC_ACQUIRE)) {
            guard.unlock();
            while (!__atomic_load_n(&g_in_flight.done, __ATOMIC_ACQUIRE)) {
                arch::lock_spin_hint();
            }
            guard.relock();
            continue;
        }
        (void)complete();
    }
}

bool step_locked(ScopedBlockLock& guard) {
    settle_locked(guard);
    switch (prepare()) {
        case Prepared::nothing:
            return false;
        case Prepared::finished:
            return true;
        case Prepared::command:
            break;
    }
    guard.unlock();
    execute();
    guard.relock();
    return complete();
}

bool step() {
    ScopedBlockLock guard;
    return step_locked(guard);
}

// Drains until `bytes` more fit in the queue. False if the queue is stuck.
bool make_room_locked(ScopedBlockLock& guard, uint64_t bytes) {
    bool waited = false;
    while (g_queue_head != nullptr && g_stats.queued_bytes + bytes > kMaxQueuedBytes) {
        waited = true;
        if (!step_locked(guard)) {
            return false;
        }
    }
    if (waited) {
        ++g_stats.forced_drains;
    }
    return true;
}

bool drain_all() {
    ScopedBlockLock guard;
    settle_locked(guard);
    while (g_queue_head != nullptr) {
        if (!step_locked(guard)) {
            return false;
        }
    }
    bool ok = true;
    for (size_t index = 0; index < g_device_count; ++index) {
        Device& device = g_devices[index];
        if (!device.present || !defers(device) || !device.unflushed) {
            continue;
        }
        if (device.ops->flush != nullptr) {
            const Device snapshot = device;
            guard.unlock();
            const bool flushed = snapshot.ops->flush(snapshot.context);
            guard.relock();
            if (!flushed) {
                if (index < g_device_count && g_devices[index].present) {
                    fail(g_devices[index], "flush");
                }
                ok = false;
                continue;
            }
        }
        ++g_stats.device_flushes;
        if (index < g_device_count && g_devices[index].present) {
            g_devices[index].unflushed = false;
        }
    }
    return ok;
}

// Lays every queued write for `index` that overlaps the range over what the
// device returned, oldest first, so the newest copy of each sector wins.
void overlay_queued(size_t index, uint32_t lba, uint32_t sector_count, uint8_t* buffer) {
    const uint32_t end = lba + sector_count;
    for (Pending* record = g_queue_head; record != nullptr; record = record->next) {
        if (record->device != index || record->sector_count == 0) {
            continue;
        }
        const uint32_t record_end = record->lba + record->sector_count;
        const uint32_t first = record->lba > lba ? record->lba : lba;
        const uint32_t last = record_end < end ? record_end : end;
        if (first >= last) {
            continue;
        }
        memcpy(buffer + static_cast<size_t>(first - lba) * block::kSectorSize,
            record->data + static_cast<size_t>(first - record->lba) * block::kSectorSize,
            static_cast<size_t>(last - first) * block::kSectorSize);
    }
}

bool queue_has_device(size_t index) {
    for (Pending* record = g_queue_head; record != nullptr; record = record->next) {
        if (record->device == index) {
            return true;
        }
    }
    return false;
}

} // namespace

namespace block {

bool register_driver(const Driver& driver) {
    ScopedBlockLock guard;
    if (g_driver_count >= kMaxDrivers || driver.enumerate == nullptr) {
        return false;
    }
    g_drivers[g_driver_count] = &driver;
    ++g_driver_count;
    return true;
}

size_t register_device(
    const DeviceOps& ops,
    void* context,
    uint32_t sector_count,
    bool writable,
    const char* name,
    const DeviceIdentity* identity)
{
    ScopedBlockLock guard;
    if (ops.read == nullptr || sector_count == 0) {
        return kInvalidDevice;
    }
    size_t slot = 0;
    while (slot < kMaxBlockDevices && g_devices[slot].present) {
        ++slot;
    }
    if (slot >= kMaxBlockDevices) {
        return kInvalidDevice;
    }

    Device& device = g_devices[slot];
    device = {};
    cache_forget_device(slot); // the index may have been another disk's
    device.present = true;
    device.id = g_next_id++;
    device.ops = &ops;
    device.context = context;
    device.sector_count = sector_count;
    // A driver with no write op is read-only even if it asks to be writable.
    device.writable = writable && ops.write != nullptr;
    device.name = name;
    device.identity = identity;
    if (slot + 1 > g_device_count) {
        g_device_count = slot + 1;
    }
    ++g_generation;
    g_ready = true;
    return slot;
}

bool unregister_device(size_t index) {
    ScopedBlockLock guard;
    Device* device = nullptr;
    if (!device_for_index(index, device) || queue_has_device(index)) {
        return false;
    }
    *device = {};
    cache_forget_device(index);
    while (g_device_count > 0 && !g_devices[g_device_count - 1].present) {
        --g_device_count;
    }
    ++g_generation;
    return true;
}

void set_pci_id(size_t index, uint32_t pci_id) {
    ScopedBlockLock guard;
    Device* device = nullptr;
    if (device_for_index(index, device)) {
        device->pci_id = pci_id;
    }
}

uint32_t device_pci_id(size_t index) {
    ScopedBlockLock guard;
    Device* device = nullptr;
    return device_for_index(index, device) ? device->pci_id : 0;
}

size_t probe_all() {
    const Driver* ordered[kMaxDrivers] = {};
    size_t count = 0;
    {
        ScopedBlockLock guard;
        settle_locked(guard);
        memset(g_devices, 0, sizeof(g_devices));
        g_device_count = 0;
        g_ready = false;

        // Direct selection over the array instead of sorting, like
        // display::bind_best; all drivers enumerate so their devices coexist.
        bool enumerated[kMaxDrivers] = {};
        for (size_t attempt = 0; attempt < g_driver_count; ++attempt) {
            size_t best = kMaxDrivers;
            for (size_t i = 0; i < g_driver_count; ++i) {
                if (enumerated[i]) {
                    continue;
                }
                if (best == kMaxDrivers || g_drivers[i]->priority > g_drivers[best]->priority) {
                    best = i;
                }
            }
            if (best == kMaxDrivers) {
                break;
            }
            enumerated[best] = true;
            ordered[count++] = g_drivers[best];
        }
    }
    for (size_t i = 0; i < count; ++i) {
        ordered[i]->enumerate();
    }
    ScopedBlockLock guard;
    return g_device_count;
}

bool ready() {
    ScopedBlockLock guard;
    return g_ready;
}

uint32_t generation() {
    ScopedBlockLock guard;
    return g_generation;
}

size_t device_count() {
    ScopedBlockLock guard;
    return g_device_count;
}

bool device_info(size_t index, DeviceInfo& info) {
    ScopedBlockLock guard;
    Device* device = nullptr;
    if (!device_for_index(index, device)) {
        return false;
    }

    info.present = device->present;
    info.id = device->id;
    info.sector_count = device->sector_count;
    info.writable = device->writable;
    info.name = device->name;
    info.identity = device->identity;
    return true;
}

void copy_ata_string(const uint16_t* identify, size_t first_word, size_t word_count, char* out, size_t capacity) {
    if (out == nullptr || capacity == 0) {
        return;
    }
    size_t length = 0;
    for (size_t word = 0; word < word_count && length + 2 < capacity; ++word) {
        const uint16_t value = identify[first_word + word];
        out[length++] = static_cast<char>(value >> 8);
        out[length++] = static_cast<char>(value & 0xff);
    }
    // Keep printable ASCII only; firmware pads with spaces (and some with NULs).
    size_t kept = 0;
    for (size_t index = 0; index < length; ++index) {
        const char c = out[index];
        out[kept++] = (c >= 0x20 && c < 0x7f) ? c : ' ';
    }
    size_t start = 0;
    while (start < kept && out[start] == ' ') {
        ++start;
    }
    while (kept > start && out[kept - 1] == ' ') {
        --kept;
    }
    if (start > 0) {
        memmove(out, out + start, kept - start);
    }
    out[kept - start] = 0;
}

namespace {

struct UnlockedRead {
    Device device;
    uint32_t lba;
    uint32_t count;
    void* buffer;
    bool command_running;
    bool command_ours;
    bool ok;
};

// Without g_block_lock (and without the kernel lock): the command another core
// was executing ends first (its records stay queued until completed, so the
// overlay still sees them), then the read.
void run_unlocked_read(void* context) {
    UnlockedRead& job = *static_cast<UnlockedRead*>(context);
    if (job.command_ours) {
        execute();
    } else if (job.command_running) {
        while (!__atomic_load_n(&g_in_flight.done, __ATOMIC_ACQUIRE)) {
            arch::lock_spin_hint();
        }
    }
    job.ok = job.device.ops->read(job.device.context, job.lba, job.count, job.buffer);
}

// The queue must move although a reader keeps the disk: somebody waits for it
// to be durable, or its oldest record is past the age the tick forces a step
// at.
bool drain_wanted() {
    return g_queue_head != nullptr &&
        (g_wanted_ticket > g_completed_ticket || g_clock_ms - g_queue_head->queued_ms >= kMaxAgeMs);
}

// The device read of a disk that queues its writes, or asks for unlocked
// reads: always runs device.ops->read outside g_block_lock, and outside the
// kernel lock when the kernel allows it here. Without the lock it carries one
// writeback command first when the queue must move.
bool read_device_locked(ScopedBlockLock& guard, const Device& device_snapshot,
                        uint32_t lba, uint32_t sector_count, void* buffer) {
    const UnlockedWait wait = g_unlocked_wait;
    if (wait != nullptr && !__atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE)) {
        UnlockedRead job = {device_snapshot, lba, sector_count, buffer,
                            g_in_flight.active && !__atomic_load_n(&g_in_flight.done, __ATOMIC_ACQUIRE), false, false};
        if (!job.command_running && drain_wanted()) {
            settle_locked(guard);
            job.command_ours = prepare() == Prepared::command;
        }
        __atomic_store_n(&g_unlocked_read_context, device_snapshot.context, __ATOMIC_RELEASE);
        __atomic_store_n(&g_reading_unlocked, true, __ATOMIC_SEQ_CST);
        guard.unlock();
        const bool waited = wait(run_unlocked_read, &job);
        guard.relock();
        __atomic_store_n(&g_unlocked_read_context, static_cast<const void*>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&g_reading_unlocked, false, __ATOMIC_SEQ_CST);
        if (waited) {
            // A command that finished meanwhile is completed here if the core
            // that ran it has not done so yet.
            settle_locked(guard);
            return job.ok;
        }
        if (job.command_ours) {
            // Not run, so nothing of it is done: its records are still queued.
            g_in_flight.active = false;
        }
    }
    settle_locked(guard);
    guard.unlock();
    const bool ok = device_snapshot.ops->read(device_snapshot.context, lba, sector_count, buffer);
    guard.relock();
    return ok;
}

struct UnlockedWrite {
    Device device;
    uint32_t lba;
    uint32_t count;
    const void* buffer;
    bool ok;
};

void run_unlocked_write(void* context) {
    UnlockedWrite& job = *static_cast<UnlockedWrite*>(context);
    job.ok = job.device.ops->write(job.device.context, job.lba, job.count, job.buffer);
}

struct UnlockedFlush {
    Device device;
    bool ok;
};

void run_unlocked_flush(void* context) {
    UnlockedFlush& job = *static_cast<UnlockedFlush*>(context);
    job.ok = job.device.ops->flush == nullptr || job.device.ops->flush(job.device.context);
}

bool write_device_locked(ScopedBlockLock& guard, const Device& device_snapshot,
                         uint32_t lba, uint32_t sector_count, const void* buffer) {
    settle_locked(guard);
    const UnlockedWait wait = g_unlocked_wait;
    if (device_snapshot.ops->unlocked_writes && wait != nullptr &&
        !__atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE)) {
        UnlockedWrite job = {device_snapshot, lba, sector_count, buffer, false};
        __atomic_store_n(&g_unlocked_read_context, device_snapshot.context, __ATOMIC_RELEASE);
        __atomic_store_n(&g_reading_unlocked, true, __ATOMIC_SEQ_CST);
        guard.unlock();
        const bool waited = wait(run_unlocked_write, &job);
        guard.relock();
        __atomic_store_n(&g_unlocked_read_context, static_cast<const void*>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&g_reading_unlocked, false, __ATOMIC_SEQ_CST);
        if (waited) {
            return job.ok;
        }
    }
    guard.unlock();
    const bool ok = device_snapshot.ops->write(device_snapshot.context, lba, sector_count, buffer);
    guard.relock();
    return ok;
}

bool flush_device_locked(ScopedBlockLock& guard, const Device& device_snapshot) {
    if (device_snapshot.ops->flush == nullptr) {
        return true;
    }
    settle_locked(guard);
    const UnlockedWait wait = g_unlocked_wait;
    if (device_snapshot.ops->unlocked_writes && wait != nullptr &&
        !__atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE)) {
        UnlockedFlush job = {device_snapshot, false};
        __atomic_store_n(&g_unlocked_read_context, device_snapshot.context, __ATOMIC_RELEASE);
        __atomic_store_n(&g_reading_unlocked, true, __ATOMIC_SEQ_CST);
        guard.unlock();
        const bool waited = wait(run_unlocked_flush, &job);
        guard.relock();
        __atomic_store_n(&g_unlocked_read_context, static_cast<const void*>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&g_reading_unlocked, false, __ATOMIC_SEQ_CST);
        if (waited) {
            return job.ok;
        }
    }
    guard.unlock();
    const bool ok = device_snapshot.ops->flush(device_snapshot.context);
    guard.relock();
    return ok;
}

} // namespace

void set_unlocked_wait(UnlockedWait wait) {
    ScopedBlockLock guard;
    g_unlocked_wait = wait;
}

bool waiting_unlocked() {
    return __atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE);
}

bool try_acquire_storage_owner() {
    if (__atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE)) {
        return false;
    }
    uint32_t expected = kNoStorageOwner;
    const uint32_t self = arch::cpu_index();
    return __atomic_compare_exchange_n(&g_storage_owner_cpu, &expected, self,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE);
}

void release_storage_owner() {
    __atomic_store_n(&g_storage_owner_cpu, kNoStorageOwner, __ATOMIC_SEQ_CST);
}

bool storage_owned_here() {
    return __atomic_load_n(&g_storage_owner_cpu, __ATOMIC_ACQUIRE) == arch::cpu_index();
}

bool storage_owned_by_other_cpu() {
    const uint32_t self = arch::cpu_index();
    const uint32_t owner = __atomic_load_n(&g_storage_owner_cpu, __ATOMIC_ACQUIRE);
    if (owner != kNoStorageOwner && owner != self) {
        return true;
    }
    return __atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE) && owner != self;
}

bool storage_busy() {
    return __atomic_load_n(&g_storage_owner_cpu, __ATOMIC_ACQUIRE) != kNoStorageOwner ||
           __atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE);
}

void report_block_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    const uint64_t acq = __atomic_exchange_n(&g_block_lock_stats.acquisitions, 0u, __ATOMIC_RELAXED);
    const uint64_t cont = __atomic_exchange_n(&g_block_lock_stats.contended, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_c = __atomic_exchange_n(&g_block_lock_stats.wait_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_m = __atomic_exchange_n(&g_block_lock_stats.wait_max, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_c = __atomic_exchange_n(&g_block_lock_stats.hold_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_m = __atomic_exchange_n(&g_block_lock_stats.hold_max, 0u, __ATOMIC_RELAXED);
    if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || acq == 0) {
        return;
    }
    auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
    const uint64_t core_cycles = window_cycles * core_count;
    console::printf(
        "smp-stats: block-lock acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
        "held=%llu%% (max %llu us)\n",
        (unsigned long long)acq,
        (unsigned long long)((cont * 100ull) / acq),
        (unsigned long long)(core_cycles != 0 ? (wait_c * 100ull) / core_cycles : 0),
        (unsigned long long)to_us(wait_m),
        (unsigned long long)((hold_c * 100ull) / window_cycles),
        (unsigned long long)to_us(hold_m));
}

const void* unlocked_read_context() {
    return __atomic_load_n(&g_reading_unlocked, __ATOMIC_ACQUIRE)
        ? __atomic_load_n(&g_unlocked_read_context, __ATOMIC_ACQUIRE)
        : nullptr;
}

bool read(size_t index, uint32_t lba, uint32_t sector_count, void* buffer) {
    ScopedBlockLock guard;
    Device* device = nullptr;
    if (!device_for_index(index, device) ||
        !request_in_range(*device, lba, sector_count, buffer)) {
        return false;
    }
    uint8_t* out = static_cast<uint8_t*>(buffer);
    const Device snapshot = *device;
    const bool deferred = defers(snapshot);
    const bool cached = deferred && sector_count <= kCacheMaxRequest;
    if (cached) {
        uint32_t held = 0;
        while (held < sector_count && cache_find(index, lba + held) != nullptr) {
            ++held;
        }
        if (held == sector_count) {
            for (uint32_t offset = 0; offset < sector_count; ++offset) {
                memcpy(out + static_cast<size_t>(offset) * kSectorSize, cache_find(index, lba + offset), kSectorSize);
            }
            ++g_cache_stats.hits;
            return true;
        }
        ++g_cache_stats.misses;
    }
    if (!reads_unlocked(snapshot)) {
        // A partition forwards to its disk's read, which re-enters block::read
        // and settles/waits itself; release g_block_lock before forwarding.
        guard.unlock();
        const bool ok = snapshot.ops->read(snapshot.context, lba, sector_count, buffer);
        if (!ok) {
            return false;
        }
        if (!deferred) {
            return true;
        }
        guard.relock();
    } else if (!read_device_locked(guard, snapshot, lba, sector_count, buffer)) {
        return false;
    }
    if (deferred) {
        overlay_queued(index, lba, sector_count, out);
    }
    if (cached) {
        // What the caller gets is the newest view, which is what a slot holds.
        for (uint32_t offset = 0; offset < sector_count; ++offset) {
            cache_store(index, lba + offset, out + static_cast<size_t>(offset) * kSectorSize);
        }
    }
    return true;
}

bool write_cached(size_t index, uint32_t lba, uint32_t sector_count, const void* buffer) {
    ScopedBlockLock guard;
    Device* device = nullptr;
    if (!device_for_index(index, device) || !device->writable ||
        !request_in_range(*device, lba, sector_count, buffer)) {
        return false;
    }
    const Device snapshot = *device;
    if (!defers(snapshot)) {
        return write_device_locked(guard, snapshot, lba, sector_count, buffer);
    }
    if (device->failed) {
        return false;
    }

    const uint64_t bytes = static_cast<uint64_t>(sector_count) * kSectorSize;
    if (!make_room_locked(guard, bytes)) {
        return false;
    }
    // From here the write is issued, whichever way it travels: reads must see
    // it. If the write-through below fails, its sectors are dropped instead.
    cache_note_write(index, lba, sector_count, static_cast<const uint8_t*>(buffer));
    void* memory = heap::allocate(sizeof(Pending) + static_cast<size_t>(bytes));
    if (memory == nullptr) {
        // No heap for the copy: empty the queue and write through, which keeps
        // the order because nothing is left in front of this write.
        guard.unlock();
        const bool drain_ok = drain_all();
        const bool wrote = drain_ok && snapshot.ops->write(snapshot.context, lba, sector_count, buffer);
        guard.relock();
        if (!wrote) {
            // Not issued after all: the device may hold either copy.
            cache_forget_device(index);
            return false;
        }
        if (device_for_index(index, device)) {
            device->unflushed = true;
        }
        return true;
    }
    Pending* record = static_cast<Pending*>(memory);
    record->device = index;
    record->lba = lba;
    record->sector_count = sector_count;
    record->written = 0;
    record->data = reinterpret_cast<uint8_t*>(record + 1);
    memcpy(record->data, buffer, static_cast<size_t>(bytes));
    enqueue(record);
    g_stats.queued_bytes += bytes;
    if (g_stats.queued_bytes > g_stats.peak_queued_bytes) {
        g_stats.peak_queued_bytes = g_stats.queued_bytes;
    }
    return true;
}

bool flush(size_t index) {
    ScopedBlockLock guard;
    Device* device = nullptr;
    if (!device_for_index(index, device) || !device->writable) {
        return false;
    }
    const Device snapshot = *device;
    if (!defers(snapshot)) {
        return flush_device_locked(guard, snapshot);
    }
    if (device->failed) {
        return false;
    }
    // Nothing of this device is queued or waiting in its cache: there is
    // nothing to order. Two ordering points in a row are one.
    if (!device->unflushed && !queue_has_device(index)) {
        return true;
    }
    if (g_queue_tail != nullptr && g_queue_tail->device == index && g_queue_tail->sector_count == 0) {
        return true;
    }
    void* memory = heap::allocate(sizeof(Pending));
    if (memory == nullptr) {
        // An ordering point that cannot be queued is honoured by draining.
        guard.unlock();
        return drain_all();
    }
    Pending* record = static_cast<Pending*>(memory);
    record->device = index;
    record->lba = 0;
    record->sector_count = 0;
    record->written = 0;
    record->data = nullptr;
    enqueue(record);
    return true;
}

bool sync(size_t index) {
    {
        ScopedBlockLock guard;
        Device* device = nullptr;
        if (!device_for_index(index, device)) {
            return false;
        }
    }
    return drain_all();
}

void report_health(bool failed) {
    const Driver* drivers[kMaxDrivers] = {};
    size_t count = 0;
    {
        ScopedBlockLock guard;
        count = g_driver_count;
        for (size_t i = 0; i < count; ++i) {
            drivers[i] = g_drivers[i];
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (drivers[i]->report_health != nullptr) {
            drivers[i]->report_health(failed);
        }
    }
}

bool sync_all() {
    return drain_all();
}

bool shutdown_all() {
    // drain_all() settles a command in flight on another core first: power-off
    // from the SCI waits for it rather than cutting it off.
    const bool drained = drain_all();
    const Driver* drivers[kMaxDrivers] = {};
    size_t count = 0;
    {
        ScopedBlockLock guard;
        count = g_driver_count;
        for (size_t i = 0; i < count; ++i) {
            drivers[i] = g_drivers[i];
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (drivers[i]->shutdown != nullptr) {
            drivers[i]->shutdown();
        }
    }
    return drained;
}

bool writeback_checkpoint(uint64_t& ticket) {
    size_t count = 0;
    {
        ScopedBlockLock guard;
        count = g_device_count;
    }
    for (size_t i = 0; i < count; ++i) {
        bool need_flush = false;
        {
            ScopedBlockLock guard;
            if (i < g_device_count) {
                const Device& device = g_devices[i];
                need_flush = device.present && device.writable && defers(device);
            }
        }
        if (need_flush && !flush(i)) {
            return false;
        }
    }
    ScopedBlockLock guard;
    ticket = g_last_ticket;
    if (ticket > g_wanted_ticket) {
        g_wanted_ticket = ticket;
    }
    return true;
}

WritebackCompletion writeback_completion(uint64_t ticket) {
    ScopedBlockLock guard;
    if (ticket > g_last_ticket) return WritebackCompletion::invalid;
    if (ticket <= g_completed_ticket) return WritebackCompletion::complete;
    if (g_queue_head && g_devices[g_queue_head->device].failed) return WritebackCompletion::failed;
    return WritebackCompletion::pending;
}

bool write(size_t index, uint32_t lba, uint32_t sector_count, const void* buffer) {
    return write_cached(index, lba, sector_count, buffer) && flush(index) && sync(index);
}

bool writeback_step() {
    return step();
}

BackgroundStep begin_writeback_step(uint64_t& command) {
    ScopedBlockLock guard;
    // Storage is owned by a reader or unlocked file syscall; its overlay of
    // the queue must see no command land between its device read and return.
    if (storage_busy()) {
        return BackgroundStep::none;
    }
    // Another core's command still running makes that core the drain; waiting
    // for it here would wait with the kernel lock held.
    if (g_in_flight.active && !__atomic_load_n(&g_in_flight.done, __ATOMIC_ACQUIRE)) {
        return BackgroundStep::none;
    }
    settle_locked(guard);
    switch (prepare()) {
        case Prepared::nothing:
            return BackgroundStep::none;
        case Prepared::finished:
            return BackgroundStep::finished;
        case Prepared::command:
            break;
    }
    command = g_in_flight.sequence;
    return BackgroundStep::in_flight;
}

void run_writeback_step() {
    execute();
}

void finish_writeback_step(uint64_t command) {
    ScopedBlockLock guard;
    // Another core may have needed the device meanwhile and completed it, and
    // a third may already have begun the next command.
    if (g_in_flight.active && g_in_flight.sequence == command) {
        (void)complete();
    }
}

void writeback_tick(uint64_t now_ms) {
    ScopedBlockLock guard;
    g_clock_ms = now_ms;
    // A command in flight is the drain already running on another core; a
    // core owning storage owns the disk.
    if (g_in_flight.active || storage_busy()) {
        return;
    }
    if (g_queue_head == nullptr || now_ms - g_queue_head->queued_ms < kMaxAgeMs ||
        now_ms - g_background_progress_ms < kMaxAgeMs || now_ms - g_last_forced_ms < kForcedStepIntervalMs) {
        return;
    }
    g_last_forced_ms = now_ms;
    g_forcing_step = true;
    (void)step_locked(guard);
    g_forcing_step = false;
}

bool writeback_pending() {
    ScopedBlockLock guard;
    return g_queue_head != nullptr && !g_devices[g_queue_head->device].failed;
}

bool writeback_overdue() {
    ScopedBlockLock guard;
    if (g_in_flight.active || storage_busy() || g_queue_head == nullptr ||
        g_devices[g_queue_head->device].failed) {
        return false;
    }
    constexpr uint64_t kOverdueAgeMs = kMaxAgeMs / 2u;
    return g_clock_ms - g_queue_head->queued_ms >= kOverdueAgeMs &&
           g_clock_ms - g_background_progress_ms >= kOverdueAgeMs;
}

bool storage_callers_should_wait() {
    ScopedBlockLock guard;
    return g_queue_head != nullptr && !g_devices[g_queue_head->device].failed &&
           g_stats.queued_bytes >= kParkCallersBytes;
}

bool storage_callers_may_resume() {
    ScopedBlockLock guard;
    return g_queue_head == nullptr || g_devices[g_queue_head->device].failed ||
           g_stats.queued_bytes <= kResumeCallersBytes;
}

WritebackStats writeback_stats() {
    ScopedBlockLock guard;
    return g_stats;
}

ReadCacheStats read_cache_stats() {
    ScopedBlockLock guard;
    return g_cache_stats;
}

} // namespace block
