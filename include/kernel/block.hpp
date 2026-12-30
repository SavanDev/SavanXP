#pragma once

#include <stddef.h>
#include <stdint.h>

namespace block {

constexpr uint32_t kSectorSize = 512;

// What the device says it is. A driver that can ask (ATA IDENTIFY) fills it;
// one that cannot uses a fixed description. Kept by pointer, like the name, so
// it lives in the driver's own storage.
struct DeviceIdentity {
    char model[48];
    char serial[24];
    // The size the device reports, before block:: clamps it to 32-bit sector
    // numbers. Larger than DeviceInfo::sector_count on a disk past 2 TiB, which
    // a partition editor must refuse to touch (its end is out of reach).
    uint64_t full_sectors;
    // The device is memory, not a disk (the LiveCD's volume).
    bool memory;
};

struct DeviceInfo {
    bool present;
    // Stable for the device's life and never reused, unlike its index.
    uint32_t id;
    uint32_t sector_count;
    bool writable;
    const char* name;
    // nullptr when the driver gave none (a partition: ask partition::info).
    const DeviceIdentity* identity;
};

// Operaciones dependientes del medio. Cada driver llena una instancia estatica
// y la entrega junto a cada device que registra; block:: solo despacha, igual
// que display::Backend para la GPU. El context es opaco para el core: cada
// driver guarda ahi lo suyo (el slot ATA, la base del ramdisk). La validacion
// comun (indice, rango de LBA, solo-lectura) la hace el core antes de llamar,
// asi que los drivers se quedan solo con lo especifico de su protocolo.
struct DeviceOps {
    bool (*read)(void* context, uint32_t lba, uint32_t sector_count, void* buffer);
    // May be nullptr: the device is then read-only. Returns once the device
    // has the data, which may still be in its volatile write cache.
    bool (*write)(void* context, uint32_t lba, uint32_t sector_count, const void* buffer);
    // Commits the device's write cache to the medium. nullptr when there is
    // no cache to commit (a ramdisk).
    bool (*flush)(void* context);
    // Physical disks set this: block:: then queues their writes in memory and
    // writes them back in the background (see write_cached). A device that
    // forwards to another (a partition) or is memory (a ramdisk) leaves it
    // false and is written through.
    bool deferred_writes;
    // A disk that writes through but may still be read without the kernel
    // lock, the way a disk with deferred_writes is (read() below): a USB
    // stick, which can be pulled out and so keeps no writes in memory. Its
    // driver must touch nothing the kernel lock guards while it waits, and
    // keep everything else off its hardware meanwhile
    // (unlocked_read_context()).
    bool unlocked_reads = false;
    // A disk that writes through whose writes and flushes may also run without
    // the kernel lock (via set_unlocked_wait(), publishing unlocked_read_context()
    // so USB controllers stay off its hardware meanwhile; POLISH_ROADMAP K-9).
    bool unlocked_writes = false;
};

// Driver de almacenamiento. A diferencia de display y audio, aca NO se elige un
// driver: los devices de todos coexisten (los ATA y el ramdisk del LiveCD a la
// vez), asi que probe_all() corre TODOS los enumerate en vez de cortar en el
// primero que reclama el hardware.
struct Driver {
    const char* name;
    // Mayor enumera primero. Define el orden de los indices de device y con eso
    // a quien termina montando sxfs: ATA antes que ramdisk hace que un disco
    // IDE persistente (dev) le gane a la imagen del LiveCD.
    int priority;
    // Registra con register_device() cada device que encuentre.
    void (*enumerate)();
    // Optional diagnostics. Filesystems call block::report_health(false) as
    // writes go by and (true) when one failed; a driver with something to say
    // about its devices (ATA's polling margins) prints it, at most once per
    // condition.
    void (*report_health)(bool failed);
    // Optional. Called once by block::shutdown_all() right before power-off or
    // reboot, after the writeback queue has drained: tells the hardware the
    // power is going away (NVMe's shutdown notification). Nothing is read or
    // written through the driver afterwards.
    void (*shutdown)() = nullptr;
};

constexpr size_t kMaxDrivers = 8;

// false si la tabla esta llena o el driver viene incompleto.
bool register_driver(const Driver& driver);
// Corre los enumerate de todos los drivers registrados, por prioridad
// descendente. Devuelve cuantos devices quedaron registrados.
size_t probe_all();
constexpr size_t kInvalidDevice = static_cast<size_t>(-1);

// Drivers call it from their enumerate(); partition:: also calls it when a
// disk's table is read again. Takes the first free slot and returns its
// index, or kInvalidDevice. The core does not interpret the context. `name`
// and `identity` are kept by pointer and must outlive the device.
size_t register_device(
    const DeviceOps& ops,
    void* context,
    uint32_t sector_count,
    bool writable,
    const char* name,
    const DeviceIdentity* identity = nullptr);

// Removes a device, leaving a hole its index can be reused for. Refused while
// the writeback queue still holds writes for it. The caller makes sure
// nothing else (a mount, a partition) still uses the index.
bool unregister_device(size_t index);

// Associates a registered block device (or partition) with the hardware
// inventory instance id of its backing PCI controller, so open file handles
// on volumes mounted from it take Holder::handle references (D5).
void set_pci_id(size_t index, uint32_t pci_id);
uint32_t device_pci_id(size_t index);

// Copies an ATA IDENTIFY string (`word_count` words from `first_word`, two
// characters per word, high byte first) into `out`, without the padding
// spaces. Shared by the AHCI and ATA drivers.
void copy_ata_string(const uint16_t* identify, size_t first_word, size_t word_count, char* out, size_t capacity);

bool ready();
// Bumps whenever a device is registered or removed.
uint32_t generation();
// One past the highest slot in use: iterate [0, device_count()) and skip the
// holes device_info() reports as absent.
size_t device_count();
bool device_info(size_t index, DeviceInfo& info);
// Sees every write issued so far, including those still queued. A read of up
// to 8 sectors of a physical disk is answered from the read cache when it
// holds them all; the cache is refreshed by every write, so it never returns
// older bytes than the device and the queue together would.
bool read(size_t index, uint32_t lba, uint32_t sector_count, void* buffer);
// How a read of a physical disk waits for it without the kernel lock. The
// kernel installs `wait`, which runs `work` with the lock released and returns
// true, or returns false having run nothing; the read then waits under the
// lock, as on one core or outside a system call. While `work` runs, the read
// owns storage: waiting_unlocked() is true, and nothing else may run storage
// code until it ends (docs/kernel/BLOCK_WRITEBACK.md, "Reads outside the
// kernel lock").
using UnlockedWait = bool (*)(void (*work)(void* context), void* context);
void set_unlocked_wait(UnlockedWait wait);
bool waiting_unlocked();
// Non-spinning storage ownership gate (SMP_ROADMAP.md, slice 5.6a): at most
// one core owns storage (VFS, filesystems and disk I/O) at a time without
// holding the big kernel lock or spinning with IF=0. Other storage callers
// park at the door (WaitReason::storage) and wake when ownership is released.
bool try_acquire_storage_owner();
void release_storage_owner();
bool storage_owned_here();
bool storage_owned_by_other_cpu();
bool storage_busy();
void report_block_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);
// The DeviceOps context of the disk such a read is waiting for, or nullptr
// when no read waits without the lock. A driver that shares its hardware
// with code still running under the lock (USB) keeps that code off it while
// this names one of its disks.
const void* unlocked_read_context();
// Durable write: on the medium when it returns (write_cached + flush + sync).
bool write(size_t index, uint32_t lba, uint32_t sector_count, const void* buffer);
// Write that may land in any order relative to other writes until the next
// flush(). On a device with deferred_writes it is copied to the writeback
// queue and returns at once; the queue reaches the disk in the background, in
// order, with a device flush at every ordering point. See
// docs/kernel/BLOCK_WRITEBACK.md.
bool write_cached(size_t index, uint32_t lba, uint32_t sector_count, const void* buffer);
// Ordering point: every write issued before it reaches the medium before any
// write issued after it. It does not wait: durability is sync()'s job.
bool flush(size_t index);
// Everything issued so far is on the medium when it returns. Drains the whole
// writeback queue, whatever device `index` is.
bool sync(size_t index);
bool sync_all();
// Drains the writeback queue, then runs every driver's shutdown hook, even
// when the drain failed. For power::shutdown/reboot, right before S5 or a
// reset. False if the queue did not drain.
bool shutdown_all();
// A nonblocking durability frontier. Later writes do not delay this ticket;
// the caller may park while background steps reach its device flushes.
enum class WritebackCompletion { pending, complete, failed, invalid };
bool writeback_checkpoint(uint64_t& ticket);
WritebackCompletion writeback_completion(uint64_t ticket);
void report_health(bool failed);

// Background writeback. writeback_step() moves one bounded piece of the queue
// to its disk (up to 64 KiB of adjacent writes, or one device flush) and says
// whether it did anything; the idle task calls it instead of halting.
// writeback_tick() feeds the clock and, if queued data has waited too long
// because no CPU went idle, does a step itself.
bool writeback_step();
// The same step with its device wait outside the kernel lock, for an idle
// core of an SMP machine. Under the lock, begin_writeback_step() picks the
// command; if it says in_flight, the same core calls run_writeback_step()
// without the lock (the device wait), then finish_writeback_step() under it
// again. Meanwhile the queue stays consistent and readable, and any path that
// needs a driver waits for that one command first. See
// docs/kernel/BLOCK_WRITEBACK.md.
enum class BackgroundStep {
    none,      // nothing to do, or another core's command is still running
    finished,  // done without the device (an ordering point with nothing to flush)
    in_flight, // run it, then finish it
};
// `command` names the command begun, for finish_writeback_step().
BackgroundStep begin_writeback_step(uint64_t& command);
void run_writeback_step();
void finish_writeback_step(uint64_t command);
void writeback_tick(uint64_t now_ms);
bool writeback_pending();
// True when queued writes have waited half the forced-step interval without
// background progress, so an AP leaving an unlocked storage syscall can step
// the queue without the BKL before the BSP tick falls back to a synchronous
// step (POLISH_ROADMAP K-3).
bool writeback_overdue();
// The system call door's throttle (docs/kernel/BLOCK_WRITEBACK.md,
// "Draining"): while the queue is past its park mark, a call that may reach
// storage parks before it starts, and it starts again once the queue is back
// under its resume mark. The queue drains meanwhile without the kernel lock,
// from the idle cores, instead of from the writer under it. A queue that
// cannot move (its device failed) holds back nobody.
bool storage_callers_should_wait();
bool storage_callers_may_resume();

struct WritebackStats {
    uint64_t queued_bytes;      // waiting in the queue now
    uint64_t peak_queued_bytes;
    uint64_t steps;
    uint64_t device_writes;
    uint64_t device_flushes;
    uint64_t forced_drains;     // writes that had to wait for room in the queue
    uint32_t failures;
};
WritebackStats writeback_stats();

struct ReadCacheStats {
    uint64_t hits;   // small reads answered without the device
    uint64_t misses; // small reads that went to the device and filled the cache
};
ReadCacheStats read_cache_stats();

} // namespace block
