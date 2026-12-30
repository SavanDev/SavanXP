#pragma once

#include <stddef.h>
#include <stdint.h>

#include "boot/boot_info.hpp"

namespace sync {
struct SpinLock;
}

namespace object {
struct Header;
struct SectionObject;
}

namespace region {
struct List;
}

namespace vm {

// The lowest user address the kernel accepts, for every subsystem: pointers,
// PT_LOAD segments and caller-placed views. 64 KiB, so null and small
// offsets from it still fault, and a Linux ET_EXEC linked below 4 MiB (lld
// puts one at 0x200000) loads (docs/kernel/USER_ADDRESS_SPACE.md).
constexpr uint64_t kUserFloor = 0x0000000000010000ULL;
// Where a position-independent (ET_DYN) image is placed, and where the SDK's
// linker script puts an ET_EXEC: the x86-64 and PE32 default. No longer the
// floor: that is kUserFloor.
constexpr uint64_t kUserBase = 0x0000000000400000ULL;
constexpr uint64_t kUserStackTop = 0x0000007000000000ULL;

/* Region del stack de usuario.
 *
 * kUserStackPages es lo RESERVADO, no lo mapeado: al arrancar el proceso solo
 * existen kUserStackInitialPages y el resto aparece por demanda, cuando el
 * fault handler ve un acceso adentro de la region (process::grow_user_stack).
 * Asi un tope de 1 MiB no le cuesta 1 MiB residente a cada proceso, que sobre
 * ~133 MiB utiles seria el gasto mas grande de todos.
 *
 * Debajo de todo queda una pagina de guarda que NUNCA se mapea: sin ella un
 * desborde de stack no fallaba, se comia lo que hubiera abajo en silencio.
 * Con ella el acceso cae fuera de la region, no lo atiende grow_user_stack y
 * el proceso muere con un #PF, que es un sintoma que se puede leer. */
constexpr uint64_t kPageSizeBytes = 4096;
constexpr uint64_t kUserStackPages = 256;
constexpr uint64_t kUserStackInitialPages = 8;
constexpr uint64_t kUserStackGuardPages = 1;
constexpr uint64_t kUserStackBottom = kUserStackTop - (kUserStackPages * kPageSizeBytes);
constexpr uint64_t kUserStackGuardBottom =
    kUserStackBottom - (kUserStackGuardPages * kPageSizeBytes);

constexpr uint64_t kSectionViewBase = 0x0000001000000000ULL;

// Anonymous regions (docs/kernel/MEMORY_REGIONS.md): where one goes when its
// caller does not choose, the lowest free range from here up to the stack's
// guard page. Above the section views' window, so the two rarely meet; when
// they do, each avoids the other.
constexpr uint64_t kRegionBase = 0x0000002000000000ULL;
// Regions of one address space. Adjacent regions with the same access are
// one, so a heap that maps and unmaps blocks stays far below it.
constexpr uint32_t kMaxRegions = 4096;

/* View slots PER PROCESS.
 *
 * The array is inline in VmSpace, which is a member of Process, so each slot
 * costs sizeof(SectionView) = 32 bytes in every one of the kMaxProcesses
 * processes: 256 views x 32 bytes x 64 processes is 512 KiB of kernel BSS.
 *
 * The budget it covers (docs/kernel/SECTIONS.md#the-budget):
 *   - a POSIX or SUN program: up to SX_ARENA_CAPACITY (8) heap arenas, up to
 *     3 views per library, and a handful of mmaps and GPU surfaces; ~40 in
 *     the realistic worst case;
 *   - winhost: one view per protection run of each PE image, about 5 per
 *     image, plus the stacks, the TEB, the heaps and two per window surface.
 *     Solitaire takes about 50; WordPad holds 104 before its first window.
 * 128 covered Solitaire and not WordPad. */
constexpr size_t kMaxSectionViews = 256;

enum PageFlags : uint64_t {
    kPagePresent = 1ULL << 0,
    kPageWrite = 1ULL << 1,
    kPageUser = 1ULL << 2,
    kPageWriteThrough = 1ULL << 3,
    kPageCacheDisable = 1ULL << 4,
    // Bit 63 de las entradas de paging x86-64. Con EFER.NXE activo vuelve
    // NX un permiso de solo paginas, no un flag de CPU completo: la CPU
    // aplica el permiso durante la traduccion de la direccion.
    kPageNoExecute = 1ULL << 63,
    // Bit PAT. SOLO valido en la entrada de ultimo nivel: en un PDE/PDPTE el
    // mismo bit es PS y crearia una pagina grande. map_kernel_page lo aplica
    // unicamente a la hoja, que es lo que lo hace seguro de pasar aca.
    kPagePat = 1ULL << 7,
};

// Los tres bits que eligen el tipo de memoria (indice en IA32_PAT).
constexpr uint64_t kPageCacheMask = kPageWriteThrough | kPageCacheDisable | kPagePat;

struct VmSpace {
    struct SectionView {
        uint64_t base_address;
        uint64_t size_bytes;
        object::SectionObject* section;
        uint32_t access_mask;
        uint8_t share_on_fork;
        /* What protect_section_view may raise the view to: the grant it was
         * mapped with, the handle's and the section's together. The view
         * outlives the handle, so it carries its own ceiling. */
        uint8_t max_access;
        uint16_t reserved1;
    };

    uint64_t pml4_physical;
    uint64_t* pml4_virtual;
    uint64_t next_section_base;
    SectionView section_views[kMaxSectionViews];
    // The anonymous regions, from the kernel heap on first use: nullptr in
    // a space that never had one, which is every space but a Linux
    // program's today.
    region::List* regions;
    // The page-aligned end of the highest segment of the image loaded into
    // the space: where a program break begins. 0 before a load.
    uint64_t image_end;
    // Per-process address-space lock (Rank::address_space, slice 5.5). Owned by
    // the process slot's parallel lock array so memset/transfer never clobbers
    // ticket state. nullptr for private/unshared temporary spaces.
    sync::SpinLock* lock;
    // Mask of other cores holding this address space whose TLBs must be
    // flushed at the end of the current unmap/protect batch. Guarded by `lock`.
    uint32_t stale_cpus;
};

// Guards a VmSpace with its Rank::address_space spinlock (no-op when lock is
// nullptr, e.g. private temporary spaces during exec/fork). Tracks contention
// stats reported in smp-stats:.
class ScopedSpaceLock {
public:
    explicit ScopedSpaceLock(const VmSpace& space);
    ~ScopedSpaceLock();
    ScopedSpaceLock(const ScopedSpaceLock&) = delete;
    ScopedSpaceLock& operator=(const ScopedSpaceLock&) = delete;

private:
    sync::SpinLock* lock_;
    uint64_t start_;
};

// Moves the address-space fields from `src` into `dst` without disturbing
// either space's `lock` pointer, and clears `src` (preserving `src.lock`).
void transfer_address_space(VmSpace& dst, VmSpace& src);
void report_space_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);
void report_tlb_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);

void initialize(const boot::BootInfo& boot_info);
bool ready();
uint32_t last_view_failure();
bool create_address_space(VmSpace& space);
void destroy_address_space(VmSpace& space);
// Cambia el punto de partida de las vistas de seccion para este espacio. El
// rango es una ventana de 16 GiB reservada para mappings compartidos; el kernel
// lo siembra con entropia de CPU para que dos procesos no-usarios no reciban
// siempre la misma secuencia de direcciones.
void randomize_section_base(VmSpace& space, uint64_t seed);
bool map_page(VmSpace& space, uint64_t virtual_address, uint64_t physical_address, uint64_t flags);
// Only for pages of section views: the other cores holding the space are
// asked to flush when the view is released (see "TLB coherence" below).
bool unmap_page(VmSpace& space, uint64_t virtual_address, uint64_t* physical_address);
struct CloneOptions {
    // True when `destination` was already created with create_address_space().
    bool destination_ready = false;
    // Called with zero spinlocks held between page batches; true aborts copy.
    bool (*should_abort)(void*) = nullptr;
    // Called with zero spinlocks held between page batches for interrupts.
    void (*yield_point)(void*) = nullptr;
    void* context = nullptr;
    // Optional buffer to defer releasing retained source sections back to the
    // caller (e.g. under the BKL so file-backed releases never touch VFS
    // outside storage ownership).
    object::Header** deferred_releases = nullptr;
    size_t* deferred_release_count = nullptr;
    size_t deferred_release_capacity = 0;
};

bool clone_address_space(const VmSpace& source, VmSpace& destination, const CloneOptions* options = nullptr);
// Bytes de usuario mapeados en este espacio ahora mismo. Es lo que el
// administrador de tareas muestra como uso de memoria de un proceso: paginas
// presentes con el bit de usuario, contadas recorriendo las tablas.
uint64_t resident_user_bytes(const VmSpace& space);
/* max_access is the most the view may later be given (see SectionView); it
 * holds access_mask. */
bool map_section_view(VmSpace& space, object::SectionObject& section, uint32_t access_mask, uint32_t max_access,
                      uint64_t& base_address, bool share_on_fork);
enum class UnmapViewStatus : uint8_t {
    ok,
    not_found,
    needs_bkl,
};

bool unmap_section_view(VmSpace& space, uint64_t base_address);
// When `allow_file_backed` is false (the unlocked syscall fast path before
// VFS locking), a view backed by a file section returns UnmapViewStatus::needs_bkl
// without modifying the address space so the caller falls back to the BKL.
UnmapViewStatus unmap_section_view_ex(VmSpace& space, uint64_t base_address, bool allow_file_backed);

/* Gives the whole view that starts at base_address a new access, within its
 * max_access and never writable and executable at once. */
enum class ViewProtect : uint8_t { ok, not_a_view, denied, invalid };
ViewProtect protect_section_view(VmSpace& space, uint64_t base_address, uint32_t access_mask);

/* Why a view at a caller-chosen base cannot go there: the range is outside
 * the user half below the stack guard (or empty, or wraps), or something is
 * already mapped in it. Lets MAP_VIEW_AT answer EINVAL or EEXIST instead of
 * map_section_view's bare false. */
enum class FixedRange : uint8_t { free, outside, occupied };
FixedRange classify_fixed_range(const VmSpace& space, uint64_t base_address, uint64_t size);
bool map_kernel_pages(const uint64_t* physical_pages, uint64_t page_count, uint64_t flags, void** virtual_base);
bool unmap_kernel_pages(void* virtual_base, uint64_t page_count);
bool map_kernel_mmio(uint64_t physical_base, size_t size, uint64_t flags, void** virtual_base);
// A device's registers, mapped for as long as the system runs, uncached like
// map_kernel_mmio. A range inside one mapped this way before, with the same
// flags, gets that window back instead of a new one: a driver stopped and
// started again (docs/kernel/DRIVER_LIFECYCLE.md) reuses its window, so the
// MMIO area does not grow with every start and no VA is ever reused. Never
// unmapped: passing one to unmap_kernel_pages is a misuse, since another
// start may hold the same window.
bool map_device_registers(uint64_t physical_base, size_t size, uint64_t flags, void** virtual_base);
// Como map_kernel_mmio pero sin forzar cache-disable: el que llama elige el
// tipo de memoria via los bits de kPageCacheMask. Para un framebuffer eso
// importa -- mapearlo UC lo vuelve inutilizablemente lento.
bool map_kernel_device_memory(uint64_t physical_base, size_t size, uint64_t flags, void** virtual_base);
// Bits de cacheo (kPageCacheMask) de un mapeo de kernel que ya existe. Sirve
// para mapear mas de un dispositivo exactamente como lo dejo el firmware, sin
// tener que interpretar el layout de IA32_PAT que este haya elegido.
bool kernel_page_cache_flags(uint64_t virtual_address, uint64_t& flags);
// Bits de pagina que seleccionan write-combining, buscando en IA32_PAT que
// indice quedo configurado asi. false si ninguno lo esta.
bool write_combining_page_flags(uint64_t& flags);
uint64_t current_pml4();
uint64_t hhdm_offset();
uint64_t* physical_to_virtual(uint64_t physical_address);
// Materializa la pagina de la region del stack que contiene `address`. Devuelve
// true si quedo mapeada (o ya lo estaba), false si la direccion cae afuera de la
// region -- por ejemplo en la pagina de guarda -- o no habia memoria.
// Suma permisos a una pagina de usuario ya mapeada; false si no lo esta. La
// usa el cargador de ELF cuando dos PT_LOAD comparten una pagina.
bool add_user_page_flags(VmSpace& space, uint64_t address, uint64_t flags);
bool ensure_user_stack_page(VmSpace& space, uint64_t address);
bool is_user_range_accessible(const VmSpace& space, uint64_t virtual_address, size_t size, bool require_write);
// Same as is_user_range_accessible, with `space`'s Rank::address_space lock
// already held by the caller (used by sx::read_user_memory / write_user_memory
// and wait_on_address to keep the mapping pinned across the access).
bool is_user_range_accessible_locked(const VmSpace& space, uint64_t virtual_address, size_t size, bool require_write);

/* --- Anonymous regions (S2a, docs/kernel/MEMORY_REGIONS.md) ------------------
 *
 * A region is a page range with an access (region::kRead, kWrite, kExecute)
 * and nothing behind it. Its pages appear zeroed on first touch: from the page
 * fault handler, or from a kernel access to user memory. The list is
 * region_list.hpp; these do the page work around it. Writable and executable
 * at once is refused, as everywhere else. Every range is page aligned. */

enum class RegionPlacement : uint8_t {
    // At `address` when that range is free (a hint; 0 is none), otherwise the
    // lowest free range from kRegionBase.
    anywhere,
    // At `address` or nowhere: anything already in the range refuses it.
    exact,
    // At `address`, taking out the regions there first. A mapping that is not
    // a region (the image, the stack, a view) refuses it.
    replace,
};

enum class RegionStatus : uint8_t {
    ok,
    // Unaligned, empty, wrapping, outside the user range, or writable and
    // executable.
    invalid,
    // No free range that size, the list is full, or no memory for the pages'
    // bookkeeping.
    no_memory,
    // `exact` over something already there.
    occupied,
    // The range holds a mapping that is not a region.
    foreign,
    // A remap of a range that is not inside one region.
    not_mapped,
    io_error, // an eager backing read failed
};

// A new region of `size` bytes. `address` is the hint or the place, and the
// result on success.
RegionStatus map_region(VmSpace& space, uint64_t& address, uint64_t size, uint8_t access,
                        RegionPlacement placement);
// Takes [address, address + size) out of every region it overlaps and frees
// the pages that were there. A range that holds no region is not an error; one
// that holds a mapping that is not a region is `foreign`, and nothing changes.
// Changes access on a fully mapped region range, preserving resident pages.
RegionStatus protect_regions(VmSpace& space, uint64_t address, uint64_t size, uint8_t access);
// Eager private snapshot. Missing whole pages beyond EOF stay inaccessible.
using RegionReader = bool (*)(void*, uint64_t, void*, size_t);
RegionStatus map_private_file(VmSpace& space, uint64_t& address, uint64_t size, uint8_t access,
                              RegionPlacement placement, RegionReader reader, void* context,
                              uint64_t file_size, uint64_t offset);
RegionStatus unmap_regions(VmSpace& space, uint64_t address, uint64_t size);
// Resizes [address, address + old_size), which must lie inside one region. A
// shrink frees the tail; a growth takes the range after it when that is free,
// otherwise, with `may_move`, moves the pages to a free range of the new
// size, the page table entries and not their contents. `new_address` is
// where it ended.
RegionStatus remap_region(VmSpace& space, uint64_t address, uint64_t old_size, uint64_t new_size,
                          bool may_move, uint64_t& new_address);
// Maps the page of a region that holds `address`, zeroed, when the region
// allows the access (`write`, `execute`, otherwise a read). True when the
// page is there now. The page fault handler and is_user_range_accessible call
// it.
bool fault_in_region(VmSpace& space, uint64_t address, bool write, bool execute);

/* --- TLB coherence across cores ----------------------------------------------
 *
 * KERNEL HALF (docs/roadmaps/open/SMP_ROADMAP.md, phase 3 and slice 5.4).
 * Every core shares it, and an invlpg only clears the TLB of the core that
 * runs it. It is solved without IPIs. Unmapping bumps a global generation,
 * and every entry to the kernel (smp::enter_kernel, at each door, and
 * smp::lock_kernel once it holds the lock) calls sync_kernel_tlb(), which
 * flushes this core's TLB when its generation is behind. A core inside the
 * kernel synced before the unmap may still hold the old translations, so
 * unmap_kernel_pages() then waits for every such core to leave
 * (wait_for_kernel_tlb). Only a core that runs kernel code counts: one in
 * ring 3, asleep, spinning for a lock or waiting for a device is outside,
 * and syncs when it comes back. An IPI waiting for an acknowledgement would
 * deadlock instead: a core inside the kernel has interrupts off and never
 * takes it.
 *
 * USER HALF (docs/roadmaps/done/THREADS_ROADMAP.md, phase 2). Threads of one process
 * run on several cores at once, so one address space can be loaded on several
 * cores. Every CR3 load of a thread's space goes through load_address_space(),
 * which records which space each core holds. Unmapping a user page from a
 * space that other cores hold marks those cores stale and sends each one a
 * reschedule IPI, without waiting: every entry to the kernel calls
 * sync_user_tlb(), which reloads CR3 when this core was marked, and so does
 * smp::lock_kernel(). A core in user mode takes the IPI; one spinning for the
 * lock or asleep in the kernel catches up when it gets the lock, before it can
 * touch user memory. (sx's copy to or from another process's memory loads that
 * space for one memcpy and reloads the previous one, all within one hold of
 * the lock, so no unmap can fall in between and nothing is recorded.)
 *
 * Since nobody waits, the physical pages are freed late. The unmapped view's
 * reference to its section goes on a deferred list with the cores that must
 * flush, and is released by reclaim_deferred_views() only once they all
 * have. Until then a stale translation on another core still points at
 * memory the section owns, never at a page handed to someone else. A space
 * loaded on no other core -- every single-threaded process -- releases right
 * away, as before.
 *
 * Mapping needs none of this: x86 never caches a translation that is not
 * present. Nor does destroying a space: its process runs on no core by then
 * (terminate_process defers until it does not), which destroy_address_space
 * asserts. */

// Flushes this core's TLB if a kernel page was unmapped since its last sync.
// smp::enter_kernel() calls it, at every door and again once the kernel lock
// is held.
void sync_kernel_tlb();

// How many kernel unmaps there have been: the generation every core's TLB is
// measured against.
uint64_t kernel_tlb_generation();

// Core `cpu` is inside the kernel with a TLB synced before `generation`, so
// it may still hold translations of pages unmapped since.
bool kernel_tlb_behind(uint32_t cpu, uint64_t generation);

// Waits until no other core is inside the kernel with a TLB older than the
// unmaps done so far. unmap_kernel_pages() and retarget_kernel_page() call
// it, so a caller may free what it unmapped once they return. Panics if this
// core holds any lock but the kernel lock: a core waited on may be spinning
// for that lock.
void wait_for_kernel_tlb();

// Loads `space` into CR3 on this core unless it already is, and records it.
// The only way a thread's address space is loaded (process::switch_to_thread).
void load_address_space(const VmSpace& space);

// Reloads CR3 if another core unmapped user pages of the space loaded here.
// smp::enter_kernel() calls it right after sync_kernel_tlb().
void sync_user_tlb();

// Releases the section references of unmapped views whose pages no core can
// still reach through its TLB. The BSP's timer tick calls it; unmapping a view
// does too.
void reclaim_deferred_views();

// Points an already mapped kernel page at another physical page, at the same
// virtual address. That is exactly the case that leaves a stale translation on
// the other cores, and today only the boot self-test that checks it uses it
// (smp::selftest_tlb): the rest of the kernel never reuses a VA.
bool retarget_kernel_page(void* virtual_address, uint64_t physical_address, uint64_t flags);

} // namespace vm
