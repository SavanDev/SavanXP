#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"

#include "abi/savanxp_native_abi.h"

#include <stdarg.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/audio_device.hpp"
#include "kernel/block.hpp"
#include "kernel/console.hpp"
#include "kernel/device.hpp"
#include "kernel/display.hpp"
#include "kernel/elf.hpp"
#include "kernel/file_lock.hpp"
#include "kernel/fs.hpp"
#include "kernel/heap.hpp"
#include "kernel/inventory.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/input.hpp"
#include "kernel/iommu.hpp"
#include "kernel/iud.hpp"
#include "kernel/net.hpp"
#include "kernel/nic.hpp"
#include "kernel/random.hpp"
#include "kernel/panic.hpp"
#include "kernel/pci.hpp"
#include "kernel/pcspeaker.hpp"
#include "kernel/power.hpp"
#include "kernel/pty.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/rtc.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
#include "kernel/tty.hpp"
#include "kernel/ui.hpp"
#include "kernel/vfs.hpp"

namespace {

constexpr uint16_t kUserDataSelector = arch::kUserDataSelector;
constexpr uint16_t kUserCodeSelector = arch::kUserCodeSelector;
// Clase PCI de un controlador de red, para reportar el hardware que existe
// aunque ningun driver lo haya reclamado.
constexpr uint8_t kPciClassNetwork = 0x02;
constexpr uint64_t kIdleCodeAddress = 0x0000000000800000ULL;
// Round-robin quantum in timer ticks. Sized to ~20 ms of wall clock at the
// 1000 Hz tick rate so raising the tick frequency does not multiply the
// preemptive context-switch rate for CPU-bound threads.
constexpr uint32_t kDefaultTimeSlice = 20;
constexpr bool kLogProc = false;
constexpr uint8_t kIdleCode[] = {
    0xb8, static_cast<uint8_t>(SAVANXP_SYS_YIELD), 0x00, 0x00, 0x00,
    0xcd, 0x80,
    0xeb, 0xf7,
};

// (process::ImageFailure vive en include/kernel/process.hpp: es parte de la frontera de
// traduccion POSIX que usa el dispatcher en su propia unidad.)

process::Process g_processes[process::kMaxProcesses] = {};
process::Thread g_threads[process::kMaxThreads] = {};
// One past the highest thread slot ever handed out. The table is sized for
// many threads per process, but the scheduler and every waker walk it under
// the big kernel lock on each tick and each pipe write: stopping here keeps
// those walks as long as the live population, not as the table.
size_t g_thread_bound = 0;

struct ThreadSlots {
    process::Thread* first;
    process::Thread* last;
    process::Thread* begin() const { return first; }
    process::Thread* end() const { return last; }
};

ThreadSlots used_thread_slots() {
    return {&g_threads[0], &g_threads[0] + g_thread_bound};
}
process::Pipe g_pipes[process::detail::kMaxPipeCount] = {};
uint8_t g_pipe_storage[process::detail::kMaxPipeCount][process::detail::kPipeCapacity] = {};
object::IoObject g_io_objects[object::kMaxIoObjects] = {};
// One counter for pids and tids: a process's first thread takes the pid as
// its tid, and every other thread draws a fresh id, so no tid ever equals
// another process's pid (docs/roadmaps/done/THREADS_ROADMAP.md).
uint32_t g_next_pid = 1;
uint32_t g_init_pid = 0;
// Shared between cores on purpose: it is the cursor of the single ready queue
// (an index into g_threads), guarded by g_scheduler_lock (slice 5.4b).
size_t g_schedule_cursor = 0;

// The scheduler's spinlock (SMP_ROADMAP.md, slice 5.4b/5.5): guards thread
// states, wait queues, waitable object signal counts, pipe readiness summaries,
// g_schedule_cursor, g_thread_bound and per-CPU scheduling fields.
constinit sync::SpinLock g_scheduler_lock{lock_rank::Rank::scheduler};

// Parallel per-slot spinlocks (slice 5.5): kept separate from g_processes and
// g_pipes so memset on slot allocation/reset never clobbers ticket state.
template <lock_rank::Rank R>
struct RankedSpinLock {
    sync::SpinLock lock{R};
};

constinit RankedSpinLock<lock_rank::Rank::handle_table> g_process_handle_locks[process::kMaxProcesses] = {};
constinit RankedSpinLock<lock_rank::Rank::address_space> g_process_space_locks[process::kMaxProcesses] = {};
constinit RankedSpinLock<lock_rank::Rank::object> g_pipe_locks[process::detail::kMaxPipeCount] = {};
constinit sync::SpinLock g_pipe_table_lock{lock_rank::Rank::object};
constinit sync::SpinLock g_io_table_lock{lock_rank::Rank::object};

struct LockStats {
    uint64_t acquisitions;
    uint64_t contended;
    uint64_t wait_cycles;
    uint64_t wait_max;
    uint64_t hold_cycles;
    uint64_t hold_max;
};

LockStats g_sched_stats = {};
LockStats g_handle_lock_stats = {};
LockStats g_pipe_lock_stats = {};

void record_atomic_lock_acquire(LockStats& stats, bool waited, uint64_t wait) {
    __atomic_fetch_add(&stats.acquisitions, 1u, __ATOMIC_RELAXED);
    if (waited) {
        __atomic_fetch_add(&stats.contended, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&stats.wait_cycles, wait, __ATOMIC_RELAXED);
        uint64_t cur = __atomic_load_n(&stats.wait_max, __ATOMIC_RELAXED);
        while (wait > cur &&
               !__atomic_compare_exchange_n(&stats.wait_max, &cur, wait,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }
}

void record_atomic_lock_release(LockStats& stats, uint64_t hold) {
    __atomic_fetch_add(&stats.hold_cycles, hold, __ATOMIC_RELAXED);
    uint64_t cur = __atomic_load_n(&stats.hold_max, __ATOMIC_RELAXED);
    while (hold > cur &&
           !__atomic_compare_exchange_n(&stats.hold_max, &cur, hold,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

size_t process_index(const process::Process& proc) {
    const size_t idx = static_cast<size_t>(&proc - &g_processes[0]);
    return idx < process::kMaxProcesses ? idx : 0;
}

sync::SpinLock& handle_lock_for(const process::Process& proc) {
    return g_process_handle_locks[process_index(proc)].lock;
}

sync::SpinLock* space_lock_for(const process::Process& proc) {
    return &g_process_space_locks[process_index(proc)].lock;
}

sync::SpinLock& pipe_lock_for(const process::Pipe& pipe) {
    const size_t idx = static_cast<size_t>(&pipe - &g_pipes[0]);
    return g_pipe_locks[idx < process::detail::kMaxPipeCount ? idx : 0].lock;
}

using ScopedSchedulerLock = process::detail::ScopedSchedulerLock;

class ScopedHandleTableLock {
public:
    explicit ScopedHandleTableLock(const process::Process& proc)
        : lock_(handle_lock_for(proc)), start_(0) {
        const uint64_t before = arch::read_timestamp_counter();
        const bool waited = sync::acquire(lock_);
        const uint64_t now = arch::read_timestamp_counter();
        start_ = now;
        record_atomic_lock_acquire(g_handle_lock_stats, waited, waited ? (now - before) : 0);
    }

    ~ScopedHandleTableLock() {
        record_atomic_lock_release(g_handle_lock_stats, arch::read_timestamp_counter() - start_);
        sync::release(lock_);
    }

    ScopedHandleTableLock(const ScopedHandleTableLock&) = delete;
    ScopedHandleTableLock& operator=(const ScopedHandleTableLock&) = delete;

private:
    sync::SpinLock& lock_;
    uint64_t start_;
};

class ScopedPipeLock {
public:
    explicit ScopedPipeLock(sync::SpinLock& lock) : lock_(lock), start_(0) {
        const uint64_t before = arch::read_timestamp_counter();
        const bool waited = sync::acquire(lock_);
        const uint64_t now = arch::read_timestamp_counter();
        start_ = now;
        record_atomic_lock_acquire(g_pipe_lock_stats, waited, waited ? (now - before) : 0);
    }
    explicit ScopedPipeLock(const process::Pipe& pipe) : ScopedPipeLock(pipe_lock_for(pipe)) {}

    ~ScopedPipeLock() {
        record_atomic_lock_release(g_pipe_lock_stats, arch::read_timestamp_counter() - start_);
        sync::release(lock_);
    }

    ScopedPipeLock(const ScopedPipeLock&) = delete;
    ScopedPipeLock& operator=(const ScopedPipeLock&) = delete;

private:
    sync::SpinLock& lock_;
    uint64_t start_;
};

struct DetachedObjects {
    static constexpr size_t kCapacity = 64;
    object::Header* items[kCapacity] = {};
    size_t count = 0;

    bool has_room(size_t needed) const {
        return count + needed <= kCapacity;
    }

    void push(object::Header* obj) {
        if (obj != nullptr && count < kCapacity) {
            items[count++] = obj;
        }
    }

    void release_all() {
        for (size_t i = 0; i < count; ++i) {
            object::release(items[i]);
        }
        count = 0;
    }
};
// Ticks that found a thread running, on any core. It is the denominator of
// CPU accounting (cpu_ticks_total): each one increments exactly one process's
// cpu_ticks, so both sides add up the same with N cores. It is not
// timer::ticks(), which counts only the BSP's because it is a clock.
uint64_t g_cpu_ticks_total = 0;
bool g_ready = false;
savanxp_system_info g_boot_system_info = {};
bool g_boot_system_info_ready = false;

// The current thread, the idle and the reschedule request belong to each core
// and live in smp::Cpu (kernel/smp.hpp). This shortcut lets the scheduler and
// the syscalls say "this core's" without repeating the namespace every line.
smp::Cpu& this_cpu() {
    return smp::this_cpu();
}

int negative_error(sx_status code) {
    return -static_cast<int>(code);
}

/*
 * Reloj de pared del kernel, en milisegundos desde el arranque.
 *
 * Sale del TSC y NO del contador de interrupciones del timer. La diferencia es
 * la que hizo que Doom se arrastrara en VirtualBox: con la maquina halteando,
 * la entrega del tick del APIC se vuelve a rafagas -- medido entre 151 Hz y
 * 4000 Hz con el timer programado a 1000 --, y el total se promedia bien pero
 * el ritmo instantaneo no. Todo lo que pacea tiempo contra eso se traba y
 * despues se adelanta. El TSC, medido contra el RTC en los dos hipervisores,
 * no hace eso.
 *
 * timer::ticks() se queda para lo unico que mide bien: la contabilidad de CPU,
 * donde un tick ES un proceso (docs/userland/SYSTEM_MONITORING.md).
 *
 * El contador de interrupciones queda de reserva por si el TSC no llego a
 * calibrarse; como el calibrado corre al principio del arranque, eso solo pasa
 * antes de que exista userland.
 */

void process_assert(bool condition, const char* message) {
    if (!condition) {
        panic(message);
    }
}


uint32_t exported_state(process::State state) {
    switch (state) {
        case process::State::unused: return SAVANXP_PROC_UNUSED;
        case process::State::ready: return SAVANXP_PROC_READY;
        case process::State::running: return SAVANXP_PROC_RUNNING;
        case process::State::blocked_read: return SAVANXP_PROC_BLOCKED_READ;
        case process::State::blocked_write: return SAVANXP_PROC_BLOCKED_WRITE;
        case process::State::blocked_wait: return SAVANXP_PROC_BLOCKED_WAIT;
        case process::State::sleeping: return SAVANXP_PROC_SLEEPING;
        case process::State::zombie: return SAVANXP_PROC_ZOMBIE;
        default: return SAVANXP_PROC_UNUSED;
    }
}

uint32_t exported_timer_backend(timer::Backend backend) {
    switch (backend) {
        case timer::Backend::local_apic:
            return SAVANXP_TIMER_LOCAL_APIC;
        case timer::Backend::pit:
            return SAVANXP_TIMER_PIT;
        case timer::Backend::none:
        default:
            return SAVANXP_TIMER_NONE;
    }
}



size_t thread_index(const process::Thread* thread) {
    return thread != nullptr ? static_cast<size_t>(thread - &g_threads[0]) : 0;
}



uint32_t object_access_for_section_flags(uint32_t flags, uint32_t default_access) {
    uint32_t access = object::access_none;
    if ((flags & SAVANXP_SECTION_READ) != 0) {
        access |= object::access_read;
    }
    if ((flags & SAVANXP_SECTION_WRITE) != 0) {
        access |= object::access_write;
    }
    if ((flags & SAVANXP_SECTION_EXEC) != 0) {
        access |= object::access_execute;
    }
    return access != object::access_none ? access : default_access;
}

void clear_handle_entry(process::HandleEntry& entry) {
    entry.object = nullptr;
    entry.granted_access = object::access_none;
    entry.flags = object::handle_none;
}

void set_process_name(process::Process& proc, const char* path) {
    memset(proc.name, 0, sizeof(proc.name));
    if (path == nullptr) {
        strcpy(proc.name, "task");
        return;
    }

    const char* name = path;
    for (const char* cursor = path; *cursor != '\0'; ++cursor) {
        if (*cursor == '/') {
            name = cursor + 1;
        }
    }

    size_t index = 0;
    while (name[index] != '\0' && index + 1 < sizeof(proc.name)) {
        proc.name[index] = name[index];
        ++index;
    }
    proc.name[index] = '\0';
}

/*
 * Estado privado del subsistema (rebanada B de aislamiento).
 *
 * El kernel reserva y libera estos bytes y NO mira dentro: lo unico que sabe
 * es cuanto pide cada subsistema, declarado en
 * subsystem::register_process_state_size. Por eso Process ya no tiene campo
 * cwd: el directorio actual es estado de resolucion de rutas de POSIX y vive
 * en el estado que POSIX declara (subsystems/posix/kernel/
 * posix_process_state.hpp). Un kernel sin POSIX no gasta un byte en esto.
 *
 * ensure_subsystem_state, free_subsystem_state y copy_subsystem_state viven
 * en namespace process, mas abajo, con el resto de la superficie publicada.
 */

void release_kernel_stack(process::Thread& thread) {
    if (thread.kernel_stack_base == 0 || thread.kernel_stack_size == 0) {
        return;
    }

    const uint64_t physical_base = thread.kernel_stack_base - vm::hhdm_offset();
    const uint64_t page_count = thread.kernel_stack_size / memory::kPageSize;
    (void)memory::free_pages(physical_base, page_count);
    thread.kernel_stack_base = 0;
    thread.kernel_stack_size = 0;
    thread.context = nullptr;
}



bool read_user_pointer(const process::Process& proc, uint64_t user_address, uint64_t& value) {
    return read_from_process_memory(proc, &value, user_address, sizeof(value));
}



// Detaches handles still in flight into `out` while holding pipe's lock, so
// callers release them after unlocking without nesting Rank::object locks.
void detach_pipe_handles_locked(process::Pipe& pipe, DetachedObjects& out) {
    sync::assert_held(pipe_lock_for(pipe), "process::detach_pipe_handles_locked");
    while (pipe.handle_count != 0) {
        out.push(pipe.handles[pipe.handle_head]);
        pipe.handles[pipe.handle_head] = nullptr;
        pipe.handle_access[pipe.handle_head] = object::access_none;
        pipe.handle_head = (pipe.handle_head + 1u) % process::kPipeHandleQueueCapacity;
        pipe.handle_count -= 1u;
    }
    pipe.handle_head = 0;
}

void recheck_parked_threads(uint64_t current_tick, bool honour_deadline);
void release_all_handles(process::Process& proc);
void maybe_bkl_subsystem_recheck(bool need_bkl_recheck);

// Fair storage turn (POLISH_ROADMAP K-2): when storage is released while other
// threads are parked in WaitReason::storage, the next waiter in round-robin
// order is woken and named here so the releasing thread yields rather than
// monopolizing storage across back-to-back calls. Bounded by a short tick
// deadline and cleared immediately if the reserved thread exits or is killed.
process::Thread* g_storage_turn_owner = nullptr;
uint64_t g_storage_turn_deadline_tick = 0;
size_t g_storage_wake_cursor = 0;

void clear_wait_state_locked(process::Thread& thread, DetachedObjects& detached) {
    sync::assert_held(g_scheduler_lock, "process::clear_wait_state_locked");
    if (g_storage_turn_owner == &thread) {
        g_storage_turn_owner = nullptr;
    }
    if (thread.wait_reserved == 1) {
        for (size_t index = 0; index < thread.wait_handle_count; ++index) {
            detached.push(thread.waited_objects[index]);
        }
    }
    if (thread.blocked_io != nullptr) {
        detached.push(&thread.blocked_io->header);
        thread.blocked_io = nullptr;
    }
    thread.wait_reason = process::WaitReason::none;
    thread.wait_handle_count = 0;
    thread.wait_all = 0;
    thread.wait_reserved = 0;
    thread.waiting_for_pid = 0;
    thread.waiting_for_group = 0;
    thread.child_wait_events = 0;
    thread.wait_status_address = 0;
    thread.wait_address = 0;
    thread.wait_ticket = 0;
    memset(&thread.lock_request, 0, sizeof(thread.lock_request));
    for (size_t index = 0; index < process::kMaxWaitHandles; ++index) {
        thread.waited_objects[index] = nullptr;
        thread.wait_io_interests[index] = 0;
    }
    thread.wake_deadline_ms = 0;
}

void clear_wait_state_locked(process::Thread& thread, object::Header* (&retained)[process::kMaxWaitHandles]) {
    sync::assert_held(g_scheduler_lock, "process::clear_wait_state_locked");
    if (g_storage_turn_owner == &thread) {
        g_storage_turn_owner = nullptr;
    }
    if (thread.wait_reserved == 1) {
        for (size_t index = 0; index < thread.wait_handle_count; ++index) {
            retained[index] = thread.waited_objects[index];
        }
    }
    thread.wait_reason = process::WaitReason::none;
    thread.wait_handle_count = 0;
    thread.wait_all = 0;
    thread.wait_reserved = 0;
    thread.waiting_for_pid = 0;
    thread.waiting_for_group = 0;
    thread.child_wait_events = 0;
    thread.wait_status_address = 0;
    thread.wait_address = 0;
    thread.wait_ticket = 0;
    memset(&thread.lock_request, 0, sizeof(thread.lock_request));
    for (size_t index = 0; index < process::kMaxWaitHandles; ++index) {
        thread.waited_objects[index] = nullptr;
        thread.wait_io_interests[index] = 0;
    }
    thread.wake_deadline_ms = 0;
}








object::IoObject* create_tty_io_object(uint32_t flags) {
    object::IoObject* file = process::detail::allocate_io_object();
    if (file == nullptr) {
        return nullptr;
    }
    file->kind = process::HandleKind::tty;
    file->open_flags = flags;
    file->header.destroy = process::detail::destroy_io_object;
    return file;
}

bool initialize_standard_handles(process::Process& proc) {
    for (size_t index = 0; index < process::kMaxFileHandles; ++index) {
        clear_handle_entry(proc.handles[index]);
    }

    object::IoObject* stdin_file = create_tty_io_object(process::open_read);
    object::IoObject* stdout_file = create_tty_io_object(process::open_write);
    object::IoObject* stderr_file = create_tty_io_object(process::open_write);
    if (stdin_file == nullptr || stdout_file == nullptr || stderr_file == nullptr) {
        process::detail::discard_io_object(stdin_file);
        process::detail::discard_io_object(stdout_file);
        process::detail::discard_io_object(stderr_file);
        return false;
    }

    if (process::detail::install_handle(proc, 0, &stdin_file->header, process::detail::object_access_for_open_flags(stdin_file->open_flags), object::handle_none) < 0) {
        process::detail::discard_io_object(stdin_file);
        process::detail::discard_io_object(stdout_file);
        process::detail::discard_io_object(stderr_file);
        return false;
    }
    stdin_file = nullptr;

    if (process::detail::install_handle(proc, 1, &stdout_file->header, process::detail::object_access_for_open_flags(stdout_file->open_flags), object::handle_none) < 0) {
        release_all_handles(proc);
        process::detail::discard_io_object(stdout_file);
        process::detail::discard_io_object(stderr_file);
        return false;
    }
    stdout_file = nullptr;

    if (process::detail::install_handle(proc, 2, &stderr_file->header, process::detail::object_access_for_open_flags(stderr_file->open_flags), object::handle_none) < 0) {
        release_all_handles(proc);
        process::detail::discard_io_object(stdin_file);
        process::detail::discard_io_object(stdout_file);
        process::detail::discard_io_object(stderr_file);
        return false;
    }
    stderr_file = nullptr;

    return true;
}

bool inherit_handle(process::Process& child, int child_fd, const process::Process& parent, int parent_fd) {
    if (parent_fd < 0 || parent_fd >= static_cast<int>(process::kMaxFileHandles)) {
        return false;
    }
    object::Header* handle_object = nullptr;
    uint32_t granted_access = object::access_none;
    uint32_t flags = object::handle_none;
    {
        ScopedHandleTableLock guard(parent);
        handle_object = parent.handles[parent_fd].object;
        if (handle_object == nullptr) {
            return false;
        }
        object::retain(handle_object);
        granted_access = parent.handles[parent_fd].granted_access;
        flags = parent.handles[parent_fd].flags;
    }
    const bool ok = process::detail::install_handle(child, child_fd, handle_object, granted_access, flags) >= 0;
    object::release(handle_object);
    return ok;
}

void release_all_handles(process::Process& proc) {
    object::Header* dropped[process::kMaxFileHandles] = {};
    {
        ScopedHandleTableLock guard(proc);
        for (size_t index = 0; index < process::kMaxFileHandles; ++index) {
            dropped[index] = proc.handles[index].object;
            clear_handle_entry(proc.handles[index]);
        }
    }
    for (object::Header*& obj : dropped) {
        if (obj != nullptr) {
            file_lock::handle_dropped(proc, obj);
            object::release(obj);
        }
    }
}

uint64_t initial_stack_guard() {
    uint64_t value = arch::random_u64();
    // The stack-protector ABI reserves the least-significant byte for string
    // termination, so a canary must never contain a zero there.
    if ((value & 0xffu) == 0) {
        value ^= 0xa5u;
    }
    return value;
}

process::SavedContext* fabricate_initial_context(
    process::Thread& thread,
    uint64_t entry_point,
    uint64_t stack_pointer,
    int argc,
    uint64_t argv_pointer,
    uint64_t interpreter_address,
    uint64_t image_base
) {
    auto* stack_top = reinterpret_cast<uint8_t*>(thread.kernel_stack_base + thread.kernel_stack_size);
    auto* context = reinterpret_cast<process::SavedContext*>(stack_top - sizeof(process::SavedContext));
    memset(context, 0, sizeof(*context));
    context->rip = entry_point;
    context->cs = kUserCodeSelector;
    context->rflags = 0x202;
    context->rsp = stack_pointer;
    context->ss = kUserDataSelector;
    context->rdi = static_cast<uint64_t>(argc);
    context->rsi = argv_pointer;
    // crt0 consumes this otherwise-unused startup register to install a fresh
    // process canary before calling main. Fork copies the full context and
    // address space, so children inherit their parent's guard.
    context->rdx = initial_stack_guard();
    // rcx queda libre para la ruta del interprete (PT_INTERP), que el loader
    // copio al stack inicial. rcx no forma parte del ABI de entrada a main.
    context->rcx = interpreter_address;
    // r8 lleva la direccion de la cabecera ELF de la imagen. crt0 la guarda y el
    // cargador la usa en vez de buscarla: el recorrido hacia atras que se hacia
    // antes leia paginas que un PT_LOAD puede dejar sin mapear.
    context->r8 = image_base;
    thread.context = context;
    return context;
}

// Origen de la imagen de un ejecutable para elf::load_user_image.
//
// Antes la imagen se copiaba ENTERA a un bloque de paginas fisicamente
// contiguas y de ahi el loader la volvia a copiar segmento por segmento. Eso
// costaba el doble de memoria durante el exec y, sobre todo, pedia N paginas
// seguidas: un binario de 5 MB son 1280, y con la memoria fragmentada eso falla
// aunque haya de sobra. Ahora el loader lee de aca directo sobre las paginas
// del proceso.
struct ImageSource {
    const uint8_t* bytes; // != nullptr si la imagen ya vive en memoria
    vfs::Vnode* node;     // si no, se lee del vnode
    size_t size;
};

bool read_image_from_memory(void* context, uint64_t offset, void* destination, size_t size) {
    const auto* source = static_cast<const ImageSource*>(context);
    if (offset > source->size || size > source->size - offset) {
        return false;
    }
    memcpy(destination, source->bytes + offset, size);
    return true;
}

bool read_image_from_vnode(void* context, uint64_t offset, void* destination, size_t size) {
    auto* source = static_cast<ImageSource*>(context);
    if (offset > source->size || size > source->size - offset) {
        return false;
    }
    if (size == 0) {
        return true;
    }
    return vfs::read(*source->node, offset, destination, size).length == size;
}

// Prepara el origen. No reserva memoria: el camino de disco lee por demanda y
// el de memoria (initramfs) usa los bytes donde ya estan.
bool open_image_source(const vfs::Vnode& image, ImageSource& source, elf::ImageReader& reader, process::ImageFailure& failure) {
    source = {};
    reader = nullptr;
    failure = process::ImageFailure::none;

    if (image.type != vfs::NodeType::file || image.size == 0) {
        failure = process::ImageFailure::not_a_file;
        return false;
    }

    source.size = image.size;
    if (image.backend == vfs::Backend::memory && image.data != nullptr) {
        source.bytes = static_cast<const uint8_t*>(image.data);
        reader = read_image_from_memory;
        return true;
    }

    source.node = const_cast<vfs::Vnode*>(&image);
    reader = read_image_from_vnode;
    return true;
}

// Traduce el motivo de fallo a un errno con sentido. Sin esto, exec/spawn
// devolvian ENOENT ("no such file or directory") para cualquier fallo, lo que
// hacia indistinguible un binario ausente de uno que no entra en memoria.
const char* image_failure_string(process::ImageFailure failure) {
    switch (failure) {
        case process::ImageFailure::none:
            return "ok";
        case process::ImageFailure::not_found:
            return "path not found";
        case process::ImageFailure::not_a_file:
            return "not a regular file";
        case process::ImageFailure::permission_denied:
            return "permission denied";
        case process::ImageFailure::read_failed:
            return "image read failed";
        case process::ImageFailure::bad_image:
            return "bad elf image";
        case process::ImageFailure::no_staging_memory:
            return "no contiguous memory to stage the image";
        case process::ImageFailure::no_address_space:
            return "no memory for the address space";
        case process::ImageFailure::no_load_memory:
            return "no memory to map the image";
        case process::ImageFailure::no_process_slot:
            return "no free process slot";
        case process::ImageFailure::no_handles:
            return "handle setup failed";
        case process::ImageFailure::threads_running:
            return "other threads still running";
    }
    return "unknown";
}

// Un fallo de carga se loguea siempre: es la unica traza de por que un binario
// que existe no arranca (el errno llega al proceso, pero el detalle no).
void report_image_failure(const char* what, const char* path, process::ImageFailure failure, size_t image_size) {
    console::printf(
        "process: %s of '%s' failed: %s (image %u bytes, %u free pages)\n",
        what,
        path,
        image_failure_string(failure),
        static_cast<unsigned>(image_size),
        static_cast<unsigned>(memory::free_page_count()));
}

process::Thread* create_idle_process() {
    process::Process* proc = process::detail::allocate_process_slot(true);
    if (proc == nullptr) {
        return nullptr;
    }

    if (!vm::create_address_space(proc->address_space)) {
        process::detail::reset_process_slot(*proc);
        return nullptr;
    }

    process::Thread* thread = process::detail::allocate_thread(*proc);
    if (thread == nullptr) {
        process::detail::release_address_space(*proc);
        process::detail::reset_process_slot(*proc);
        return nullptr;
    }
    set_process_name(*proc, "idle");
    process::ensure_subsystem_state(*proc);

    memory::PageAllocation code_page = {};
    memory::PageAllocation stack_page = {};
    if (!memory::allocate_page(code_page) || !memory::allocate_page(stack_page)) {
        if (code_page.physical_address != 0) {
            (void)memory::free_allocation(code_page);
        }
        if (stack_page.physical_address != 0) {
            (void)memory::free_allocation(stack_page);
        }
        process::detail::release_process_resources(*proc);
        process::detail::reset_process_slot(*proc);
        return nullptr;
    }

    memset(code_page.virtual_address, 0, memory::kPageSize);
    memcpy(code_page.virtual_address, kIdleCode, sizeof(kIdleCode));
    memset(stack_page.virtual_address, 0, memory::kPageSize);

    const bool code_mapped = vm::map_page(proc->address_space, kIdleCodeAddress, code_page.physical_address, vm::kPageUser);
    const bool stack_mapped = code_mapped &&
        vm::map_page(proc->address_space,
            vm::kUserStackTop - memory::kPageSize,
            stack_page.physical_address,
            vm::kPageUser | vm::kPageWrite | vm::kPageNoExecute);
    if (!code_mapped || !stack_mapped) {
        if (!code_mapped) {
            (void)memory::free_allocation(code_page);
            (void)memory::free_allocation(stack_page);
        } else if (!stack_mapped) {
            (void)memory::free_allocation(stack_page);
        }
        process::detail::release_process_resources(*proc);
        process::detail::reset_process_slot(*proc);
        return nullptr;
    }

    fabricate_initial_context(*thread, kIdleCodeAddress, vm::kUserStackTop, 0, 0, 0, 0);
    return thread;
}

// A thread of the child's own parent, if it is blocked in a waitpid that this
// child satisfies. Only the parent: a waitpid(-1) somewhere else (init and
// sessiond sit in one all the time) must not take a child that is not theirs,
// or the real parent waits forever for a pid that was reaped under it.
process::Thread* find_waiting_parent_for(const process::Process& child, uint8_t event = 0) {
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::blocked_wait || (thread.wait_reason != process::WaitReason::child && thread.wait_reason != process::WaitReason::linux_child)) {
            continue;
        }
        if (thread.process->pid != child.parent_pid || (event && !(thread.child_wait_events & event))) {
            continue;
        }
        if (thread.waiting_for_pid == child.pid ||
            (thread.waiting_for_pid == process::kWaitAnyPid &&
             (!thread.waiting_for_group ||
              subsystem::process_group(child) == thread.waiting_for_group))) {
            return &thread;
        }
    }
    return nullptr;
}

void reparent_orphaned_children(uint32_t parent_pid) {
    for (process::Process& proc : g_processes) {
        if (proc.life == process::Lifecycle::unused || proc.parent_pid != parent_pid) {
            continue;
        }
        if (proc.life == process::Lifecycle::zombie) {
            reap_process(proc);
            continue;
        }
        proc.parent_pid = g_init_pid;
        proc.orphaned = true;
    }
}

// Ready to run on THIS core. There is a single queue and any core takes from
// it, with one exception: a thread preempted while asleep inside the kernel
// (smp::wait_for_interrupt) has its context in ring 0, halfway through a
// syscall, and only the core where it went to sleep resumes it.
//
// Threads running on another core need no filtering: they are in
// State::running, not ready. Siblings of a running thread are not filtered
// either: threads of one process run on several cores at once, which the user
// TLB shootdown makes safe (THREADS_ROADMAP.md, phase 2). And idles never
// enter, each core returns to its own separately.
//
// A thread whose process is ending would only run user code it must not run:
// it waits in ready until the process is torn down. Unless it is halfway
// through a syscall in ring 0, which must finish to release what it holds;
// handle_syscall then ends it.
// Preempted while asleep inside a syscall (smp::wait_for_interrupt): ready,
// but with its context in ring 0, halfway through kernel code.
bool stopped_in_kernel(const process::Thread& thread) {
    return thread.state == process::State::ready && thread.context != nullptr &&
        (thread.context->cs & 0x3) == 0;
}

bool runnable_here(const process::Thread& thread) {
    sync::assert_held(g_scheduler_lock, "process::runnable_here");
    if (thread.state != process::State::ready || thread.process->idle) {
        return false;
    }
    // Skip any thread whose kernel stack is still active on another core (or
    // leaving this core) until savanxp_kernel_leave() clears on_cpu after
    // switching %rsp away. The thread currently running on this core may be
    // re-selected directly (no stack switch occurs).
    if (__atomic_load_n(&thread.on_cpu, __ATOMIC_ACQUIRE) &&
        (&thread != this_cpu().current || &thread == this_cpu().leaving)) {
        return false;
    }
    // A thread is ready from allocate_thread on, but has nothing to run until
    // its creator gives it a context. Under the lock nobody saw that gap; a
    // spawn that reads its image from disk now waits without the lock in it.
    if (thread.context == nullptr) {
        return false;
    }
    const bool in_kernel = thread.context != nullptr && (thread.context->cs & 0x3) == 0;
    if (in_kernel && thread.cpu != this_cpu().index) {
        return false;
    }
    return in_kernel || (!__atomic_load_n(&thread.process->exit_requested, __ATOMIC_ACQUIRE) &&
                         !__atomic_load_n(&thread.end_requested, __ATOMIC_ACQUIRE) &&
                         !__atomic_load_n(&thread.process->stop_signal, __ATOMIC_ACQUIRE));
}

process::Thread* pick_next_runnable() {
    sync::assert_held(g_scheduler_lock, "process::pick_next_runnable");
    for (size_t offset = 1; offset <= g_thread_bound; ++offset) {
        const size_t index = (g_schedule_cursor + offset) % g_thread_bound;
        process::Thread& thread = g_threads[index];
        if (runnable_here(thread)) {
            g_schedule_cursor = index;
            return &thread;
        }
    }

    if (this_cpu().idle != nullptr &&
        (this_cpu().idle->state == process::State::ready || this_cpu().idle->state == process::State::running)) {
        g_schedule_cursor = thread_index(this_cpu().idle);
        return this_cpu().idle;
    }

    return nullptr;
}

void note_woken(process::Thread& thread) {
    if (&thread == this_cpu().current) {
        return;
    }
    this_cpu().resched_pending = true;
}

// Los tres complete_blocked_* piden el mismo wakeup preemptivo. Al principio
// solo lo hacia complete_blocked_wait, y eso dejaba a los PIPES sin el: un RPC
// sincrono -- escribir la request y bloquearse leyendo la reply, que es como
// habla windowd con compositord -- despertaba al que esperaba pero lo dejaba
// esperando su turno del round-robin. Medido en el camino de display eso era el
// 99% del costo de poner un frame en pantalla (ver docs/desktop/GRAPHICS_PERF.md), con
// el trabajo de GPU real en dos ordenes de magnitud menos.
int complete_blocked_read(process::Thread& thread, int result) {
    object::Header* detached_io = nullptr;
    {
        ScopedSchedulerLock sched_guard;
        detached_io = thread.blocked_io != nullptr ? &thread.blocked_io->header : nullptr;
        thread.blocked_io = nullptr;
        thread.blocked_io_fd = 0;
        thread.blocked_read_buffer = 0;
        thread.blocked_read_capacity = 0;
        thread.context->rax = static_cast<uint64_t>(result);
        thread.state = process::State::ready;
        process::detail::reset_time_slice(thread);
        note_woken(thread);
    }
    object::release(detached_io);
    return result;
}

bool object_is_unlocked_wait_target(const object::Header* obj) {
    if (obj == nullptr) {
        return true;
    }
    if (obj->waitable) {
        return true;
    }
    const object::IoObject* file = object::as_io(obj);
    return file != nullptr && file->kind == process::HandleKind::pipe;
}

bool all_wait_targets_unlocked(const process::Thread& thread) {
    for (size_t index = 0; index < thread.wait_handle_count; ++index) {
        if (!object_is_unlocked_wait_target(thread.waited_objects[index])) {
            return false;
        }
    }
    return true;
}

bool pipe_wait_entry_ready_locked(const object::IoObject& file, uint32_t interests) {
    sync::assert_held(g_scheduler_lock, "process::pipe_wait_entry_ready_locked");
    if (interests == 0) {
        const short rev = process::detail::pipe_poll_revents_locked(file, SAVANXP_POLLIN);
        return (rev & (SAVANXP_POLLIN | SAVANXP_POLLHUP)) != 0;
    }
    short events = 0;
    if ((interests & SXN_IO_READ) != 0) {
        events = static_cast<short>(events | SAVANXP_POLLIN);
    }
    if ((interests & SXN_IO_WRITE) != 0) {
        events = static_cast<short>(events | SAVANXP_POLLOUT);
    }
    const short rev = process::detail::pipe_poll_revents_locked(file, events);
    return (rev & (events | SAVANXP_POLLHUP)) != 0;
}

size_t pipe_copy_out_locked(process::Process& proc, process::Pipe& pipe, uint64_t user_address, size_t count) {
    sync::assert_held(pipe_lock_for(pipe), "process::pipe_copy_out_locked");
    const size_t to_copy = count < pipe.size ? count : pipe.size;
    if (to_copy == 0) {
        return 0;
    }

    const size_t first = (pipe.read_pos + to_copy <= process::detail::kPipeCapacity)
        ? to_copy
        : (process::detail::kPipeCapacity - pipe.read_pos);
    if (!process::write_to_process_memory(proc, user_address, pipe.buffer + pipe.read_pos, first)) {
        return 0;
    }
    if (to_copy > first) {
        if (!process::write_to_process_memory(proc, user_address + first, pipe.buffer, to_copy - first)) {
            return 0;
        }
    }

    pipe.read_pos = (pipe.read_pos + to_copy) % process::detail::kPipeCapacity;
    pipe.size -= to_copy;
    return to_copy;
}

int pipe_copy_in_locked(process::Process& proc, process::Pipe& pipe, uint64_t user_address, size_t count, size_t progress) {
    sync::assert_held(pipe_lock_for(pipe), "process::pipe_copy_in_locked");
    if (pipe.reader_refs == 0) {
        return negative_error(SX_EPIPE);
    }
    if (count == 0 || progress >= count) {
        return 0;
    }
    if (pipe.size == process::detail::kPipeCapacity) {
        return process::kBlockedResult;
    }

    const size_t remaining = count - progress;
    const size_t writable = process::detail::kPipeCapacity - pipe.size;
    const size_t total = writable < remaining ? writable : remaining;
    uint8_t scratch[process::detail::kPipeChunkSize] = {};
    size_t written = 0;

    while (written < total) {
        const size_t step = (total - written) < sizeof(scratch) ? (total - written) : sizeof(scratch);
        if (!process::read_from_process_memory(proc, scratch, user_address + progress + written, step)) {
            return negative_error(SX_EINVAL);
        }

        size_t copied = 0;
        while (copied < step) {
            const size_t contiguous = pipe.write_pos + (step - copied) <= process::detail::kPipeCapacity
                ? (step - copied)
                : (process::detail::kPipeCapacity - pipe.write_pos);
            memcpy(pipe.buffer + pipe.write_pos, scratch + copied, contiguous);
            pipe.write_pos = (pipe.write_pos + contiguous) % process::detail::kPipeCapacity;
            pipe.size += contiguous;
            copied += contiguous;
        }

        written += step;
    }
    return static_cast<int>(written);
}

// Non-recursive pipe waker (slice 5.5): holds pipe.lock (Rank::object) and
// g_scheduler_lock (Rank::scheduler), taking each woken sleeper's VmSpace::lock
// (Rank::address_space) to transfer bytes directly into/out of its user buffer.
void pump_pipe_waiters_locked(process::Pipe& pipe, DetachedObjects& detached, bool& need_bkl_recheck) {
    sync::assert_held(pipe_lock_for(pipe), "process::pump_pipe_waiters_locked");
    sync::assert_held(g_scheduler_lock, "process::pump_pipe_waiters_locked");

    bool progressed = true;
    while (progressed) {
        progressed = false;

        if (pipe.size != 0 || pipe.writer_refs == 0) {
            for (process::Thread& thread : used_thread_slots()) {
                if (thread.state != process::State::blocked_read || !detached.has_room(1)) {
                    continue;
                }
                if (thread.blocked_io == nullptr || thread.blocked_io->pipe != &pipe) {
                    continue;
                }
                if (pipe.size == 0 && pipe.writer_refs != 0) {
                    break;
                }
                int result = 0;
                if (pipe.size != 0) {
                    const size_t cap = static_cast<size_t>(thread.blocked_read_capacity);
                    const size_t copied = pipe_copy_out_locked(*thread.process, pipe, thread.blocked_read_buffer, cap);
                    result = (copied == 0 && cap != 0) ? negative_error(SX_EINVAL) : static_cast<int>(copied);
                }
                detached.push(&thread.blocked_io->header);
                thread.blocked_io = nullptr;
                thread.blocked_io_fd = 0;
                thread.blocked_read_buffer = 0;
                thread.blocked_read_capacity = 0;
                thread.context->rax = static_cast<uint64_t>(result);
                thread.state = process::State::ready;
                process::detail::reset_time_slice(thread);
                note_woken(thread);
                if (result > 0) {
                    progressed = true;
                }
            }
        }

        if (pipe.reader_refs == 0 || pipe.size < process::detail::kPipeCapacity) {
            for (process::Thread& thread : used_thread_slots()) {
                if (thread.state != process::State::blocked_write || !detached.has_room(1)) {
                    continue;
                }
                if (thread.blocked_io == nullptr || thread.blocked_io->pipe != &pipe) {
                    continue;
                }
                if (pipe.reader_refs != 0 && pipe.size == process::detail::kPipeCapacity) {
                    break;
                }
                if (pipe.reader_refs == 0) {
                    detached.push(&thread.blocked_io->header);
                    thread.blocked_io = nullptr;
                    thread.blocked_io_fd = 0;
                    thread.blocked_write_buffer = 0;
                    thread.blocked_write_length = 0;
                    thread.blocked_write_progress = 0;
                    thread.context->rax = static_cast<uint64_t>(negative_error(SX_EPIPE));
                    thread.state = process::State::ready;
                    process::detail::reset_time_slice(thread);
                    note_woken(thread);
                    continue;
                }
                const int step = pipe_copy_in_locked(
                    *thread.process,
                    pipe,
                    thread.blocked_write_buffer,
                    static_cast<size_t>(thread.blocked_write_length),
                    static_cast<size_t>(thread.blocked_write_progress));
                if (step == process::kBlockedResult) {
                    continue;
                }
                if (step < 0) {
                    detached.push(&thread.blocked_io->header);
                    thread.blocked_io = nullptr;
                    thread.blocked_io_fd = 0;
                    thread.blocked_write_buffer = 0;
                    thread.blocked_write_length = 0;
                    thread.blocked_write_progress = 0;
                    thread.context->rax = static_cast<uint64_t>(step);
                    thread.state = process::State::ready;
                    process::detail::reset_time_slice(thread);
                    note_woken(thread);
                    continue;
                }
                thread.blocked_write_progress += static_cast<uint64_t>(step);
                if (step > 0) {
                    progressed = true;
                }
                if (thread.blocked_write_progress >= thread.blocked_write_length) {
                    const int total = static_cast<int>(thread.blocked_write_length);
                    detached.push(&thread.blocked_io->header);
                    thread.blocked_io = nullptr;
                    thread.blocked_io_fd = 0;
                    thread.blocked_write_buffer = 0;
                    thread.blocked_write_length = 0;
                    thread.blocked_write_progress = 0;
                    thread.context->rax = static_cast<uint64_t>(total);
                    thread.state = process::State::ready;
                    process::detail::reset_time_slice(thread);
                    note_woken(thread);
                }
            }
        }
    }

    // Mirror readiness summary under g_scheduler_lock before checking waiters.
    pipe.sched_size = pipe.size;
    pipe.sched_reader_refs = pipe.reader_refs;
    pipe.sched_writer_refs = pipe.writer_refs;

    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::blocked_wait) {
            continue;
        }
        if (thread.wait_reason == process::WaitReason::none) {
            need_bkl_recheck = true;
            continue;
        }
        if (!detached.has_room(process::kMaxWaitHandles)) {
            continue;
        }
        if (thread.wait_reason == process::WaitReason::object) {
            int matched_index = -1;
            for (size_t i = 0; i < thread.wait_handle_count; ++i) {
                const object::IoObject* io = object::as_io(thread.waited_objects[i]);
                if (io != nullptr && io->kind == process::HandleKind::pipe && io->pipe == &pipe) {
                    if (pipe_wait_entry_ready_locked(*io, thread.wait_io_interests[i])) {
                        matched_index = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (matched_index < 0) {
                continue;
            }
            int result = matched_index;
            if (thread.wait_all != 0) {
                if (!all_wait_targets_unlocked(thread)) {
                    need_bkl_recheck = true;
                    continue;
                }
                if (!sx::can_complete_object_wait(thread)) {
                    continue;
                }
                result = sx::consume_object_wait(thread);
                if (result < 0) {
                    continue;
                }
            }
            clear_wait_state_locked(thread, detached);
            thread.context->rax = static_cast<uint64_t>(result);
            thread.state = process::State::ready;
            process::detail::reset_time_slice(thread);
            note_woken(thread);
        }
    }
}

void wake_waiters_for_object_locked(object::Header* handle_object, DetachedObjects& detached, bool& need_bkl_recheck) {
    sync::assert_held(g_scheduler_lock, "process::wake_waiters_for_object_locked");
    if (!sx::is_waitable(handle_object)) {
        return;
    }

    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::blocked_wait) {
            continue;
        }
        if (thread.wait_reason == process::WaitReason::none) {
            need_bkl_recheck = true;
            continue;
        }
        if (!detached.has_room(process::kMaxWaitHandles)) {
            continue;
        }
        if (thread.wait_reason == process::WaitReason::object) {
            int matched_index = -1;
            for (size_t i = 0; i < thread.wait_handle_count; ++i) {
                if (thread.waited_objects[i] == handle_object) {
                    matched_index = static_cast<int>(i);
                    break;
                }
            }
            if (matched_index < 0) {
                continue;
            }
            int result = -1;
            if (thread.wait_all == 0) {
                if (object::try_acquire_wait(handle_object)) {
                    result = matched_index;
                }
            } else {
                if (!all_wait_targets_unlocked(thread)) {
                    need_bkl_recheck = true;
                    continue;
                }
                if (sx::can_complete_object_wait(thread)) {
                    result = sx::consume_object_wait(thread);
                }
            }
            if (result < 0) {
                continue;
            }
            clear_wait_state_locked(thread, detached);
            thread.context->rax = static_cast<uint64_t>(result);
            thread.state = process::State::ready;
            process::detail::reset_time_slice(thread);
            note_woken(thread);
        }
    }
}

void maybe_bkl_subsystem_recheck(bool need_bkl_recheck) {
    if (!need_bkl_recheck) {
        return;
    }
    if (smp::kernel_locked_here()) {
        recheck_parked_threads(0, false);
        return;
    }
    smp::lock_kernel(smp::Door::wake);
    recheck_parked_threads(0, false);
    smp::unlock_kernel();
}



int linux_exit_status(const process::Process& child) {
    return child.exit_signal ? child.exit_signal : (child.exit_code & 255) << 8;
}

void announce_child_event(process::Process& child, bool exited) {
    if (auto* parent = process::find(child.parent_pid); parent && parent->life == process::Lifecycle::alive)
        subsystem::notify_child_event(*parent, child, exited);
}

void wake_waiting_parent(process::Process& child) {
    process::Thread* parent = find_waiting_parent_for(child);
    if (parent == nullptr) {
        if (child.orphaned) {
            reap_process(child);
        }
        return;
    }

    const int status = parent->wait_reason == process::WaitReason::linux_child ? linux_exit_status(child) : child.exit_code;
    write_int_to_process_memory(*parent->process, parent->wait_status_address, status);
    clear_wait_state(*parent);
    parent->context->rax = child.pid;
    parent->state = process::State::ready;
    process::detail::reset_time_slice(*parent);
    reap_process(child);
}

void wake_sleepers(uint64_t current_tick) {
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::unused && thread.state != process::State::zombie &&
            thread.process != nullptr && thread.process->life == process::Lifecycle::alive) {
            subsystem::tick_thread(thread, current_tick);
        }
        ScopedSchedulerLock sched_guard;
        if (thread.state != process::State::sleeping || thread.wake_deadline_ms > current_tick) {
            continue;
        }

        thread.wake_deadline_ms = 0;
        thread.context->rax = 0;
        thread.state = process::State::ready;
        process::detail::reset_time_slice(thread);
        note_woken(thread);
    }
}

void wake_wait_timeouts(uint64_t current_tick) {
    for (process::Thread& thread : used_thread_slots()) {
        DetachedObjects detached;
        {
            ScopedSchedulerLock sched_guard;
            if (thread.state != process::State::blocked_wait ||
                thread.wake_deadline_ms == 0 ||
                thread.wake_deadline_ms > current_tick) {
                continue;
            }
            if (thread.wait_reason == process::WaitReason::object ||
                thread.wait_reason == process::WaitReason::address) {
                clear_wait_state_locked(thread, detached);
                thread.context->rax = static_cast<uint64_t>(negative_error(SX_ETIMEDOUT));
                thread.state = process::State::ready;
                process::detail::reset_time_slice(thread);
                note_woken(thread);
            }
        }
        detached.release_all();
    }
}

bool open_file_can_read(const object::IoObject& file) {
    switch (file.kind) {
        case process::HandleKind::tty:
            return tty::main().line_ready;
        case process::HandleKind::vnode:
            return file.node != nullptr;
        case process::HandleKind::pipe:
            return file.pipe != nullptr && (file.pipe->size != 0 || file.pipe->writer_refs == 0);
        case process::HandleKind::device:
            return pty::is_device(file.device) ? (file.open_flags & process::open_read) && pty::readable(file.device_state) :
                device::can_read(file.device, file.device_state);
        case process::HandleKind::socket:
            return net::socket_can_read(file.socket);
        default:
            return false;
    }
}

bool open_file_can_write(const object::IoObject& file) {
    switch (file.kind) {
        case process::HandleKind::tty:
            return true;
        case process::HandleKind::vnode:
            return file.node != nullptr;
        case process::HandleKind::pipe:
            return file.pipe != nullptr && file.pipe->reader_refs != 0 && file.pipe->size < process::detail::kPipeCapacity;
        case process::HandleKind::device:
            return !pty::is_device(file.device) || ((file.open_flags & process::open_write) && pty::writable(file.device_state));
        case process::HandleKind::socket:
            return net::socket_can_write(file.socket);
        default:
            return false;
    }
}

bool open_file_has_hangup(const object::IoObject& file) {
    switch (file.kind) {
        case process::HandleKind::pipe:
            return file.pipe != nullptr && (file.pipe->reader_refs == 0 || file.pipe->writer_refs == 0);
        case process::HandleKind::socket:
            return net::socket_has_hangup(file.socket);
        case process::HandleKind::device:
            return pty::is_device(file.device) && pty::hungup(file.device_state);
        default:
            return false;
    }
}





/*
 * poll() bloquea al proceso, no gira en su contexto.
 *
 * Hasta sep 2026 este syscall era un bucle con hlt: el proceso nunca salia de
 * State::running, asi que cada tick del timer de la espera se le cargaba a EL
 * -- cualquier programa que hiciera poll se veia al 100% de CPU, y el proceso
 * ocioso, lo unico que hace visible la ociosidad, casi no corria. windowd daba
 * 97-99% en QEMU y en VirtualBox mientras su propia instrumentacion media ~1%
 * de trabajo real. Ver docs/userland/SYSTEM_MONITORING.md.
 *
 * Ahora se prueba una vez y, si no hay nada listo, el proceso se estaciona con
 * su subsistema y lo despierta wake_parked_waiters() desde el tick. La
 * granularidad de la espera no cambia: el bucle viejo tampoco miraba mas
 * seguido que eso, porque entre chequeo y chequeo estaba halteado.
 */
void recheck_parked_threads(uint64_t current_tick, bool honour_deadline) {
    for (process::Thread& thread : used_thread_slots()) {
        // The kernel only knows the thread is parked with a deadline: WHAT it
        // waits for belongs to the layer that parked it (slice C). It used to
        // say wait_reason == poll and re-evaluate the descriptors right here.
        if (thread.state != process::State::blocked_wait) {
            continue;
        }
        if (thread.wait_reason == process::WaitReason::pty_read || thread.wait_reason == process::WaitReason::pty_write) {
            pty::recheck(thread);
            continue;
        }
        // Only a wake or its deadline ends an address wait, only a grant a
        // file-lock wait, and only the end of the read a storage park.
        if (thread.wait_reason == process::WaitReason::address ||
            thread.wait_reason == process::WaitReason::file_lock ||
            thread.wait_reason == process::WaitReason::storage) {
            continue;
        }
        // A call parked at the door for room in the writeback queue starts
        // again from its `syscall`: nothing to complete, only to run it.
        if (thread.wait_reason == process::WaitReason::queue_room) {
            if (block::storage_callers_may_resume()) {
                ScopedSchedulerLock sched_guard;
                if (thread.state == process::State::blocked_wait &&
                    thread.wait_reason == process::WaitReason::queue_room) {
                    thread.wait_reason = process::WaitReason::none;
                    thread.state = process::State::ready;
                    process::detail::reset_time_slice(thread);
                }
            }
            continue;
        }
        // The queue's progress signals nobody: the tick looks, as it does for
        // POSIX's sync.
        if (thread.wait_reason == process::WaitReason::writeback) {
            uint64_t ticket = 0;
            {
                ScopedSchedulerLock sched_guard;
                if (thread.state != process::State::blocked_wait ||
                    thread.wait_reason != process::WaitReason::writeback) {
                    continue;
                }
                ticket = thread.wait_ticket;
            }
            const auto completion = block::writeback_completion(ticket);
            if (completion != block::WritebackCompletion::pending) {
                DetachedObjects detached;
                {
                    ScopedSchedulerLock sched_guard;
                    if (thread.state == process::State::blocked_wait &&
                        thread.wait_reason == process::WaitReason::writeback &&
                        thread.wait_ticket == ticket) {
                        clear_wait_state_locked(thread, detached);
                        thread.context->rax = static_cast<uint64_t>(
                            completion == block::WritebackCompletion::complete ? 0 : negative_error(SX_EIO));
                        thread.state = process::State::ready;
                        process::detail::reset_time_slice(thread);
                        note_woken(thread);
                    }
                }
                detached.release_all();
            }
            continue;
        }
        // An object wait that names a stream has no signal to wake it: the
        // stream becoming readable is noticed here, where pipe writes, object
        // signals and the tick already come to look.
        if (thread.wait_reason == process::WaitReason::object) {
            DetachedObjects detached;
            bool completed = false;
            {
                ScopedSchedulerLock sched_guard;
                if (thread.state == process::State::blocked_wait &&
                    thread.wait_reason == process::WaitReason::object &&
                    sx::can_complete_object_wait(thread)) {
                    const int result = sx::consume_object_wait(thread);
                    if (result >= 0) {
                        clear_wait_state_locked(thread, detached);
                        thread.context->rax = static_cast<uint64_t>(result);
                        thread.state = process::State::ready;
                        process::detail::reset_time_slice(thread);
                        note_woken(thread);
                        completed = true;
                    }
                }
            }
            detached.release_all();
            if (completed) {
                continue;
            }
        }
        subsystem::recheck_parked_thread(thread, current_tick, honour_deadline);
    }
}

/*
 * Despertar por EVENTO: lo llaman los mismos lugares donde el kernel ya
 * despierta a un lector o a un waiter -- un pipe que recibe datos, un objeto
 * que se senaliza --, en el contexto del que provoco el cambio.
 *
 * Sin esto, un proceso parado en poll no se entera hasta el proximo tick, y esa
 * latencia entra ENTERA en cada vuelta del compositor: el cliente publica su
 * frame, windowd lo espera por poll, y el frame se queda esperando el tick. El
 * bucle viejo no tenia el problema porque su hlt se despertaba con CUALQUIER
 * interrupcion y volvia a mirar en el acto; un tick de 1 ms nominal, ademas, es
 * mucho mas que 1 ms de reloj real cuando el hipervisor junta interrupciones.
 * Esto lo devuelve, y de paso mejor que antes: se despierta por el evento y no
 * por la siguiente interrupcion cualquiera.
 */
void wake_parked_waiters(uint64_t current_tick) {
    bool any_waiting = false;

    for (const process::Thread& thread : used_thread_slots()) {
        if (thread.state == process::State::blocked_wait) {
            any_waiting = true;
            break;
        }
    }
    if (!any_waiting) {
        return;
    }

    recheck_parked_threads(current_tick, true);
}

// Retry parked socket reads after the independent network heartbeat. Bytes
// stay in kernel scratch until copied into the blocked reader's address space.
constexpr size_t kSocketReadChunk = 1024;

void wake_blocked_socket_readers(uint64_t current_tick) {
    bool any_waiting = false;

    for (const process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::blocked_read || thread.blocked_io_fd >= process::kMaxFileHandles) {
            continue;
        }
        const object::IoObject* file = object::as_io(thread.process->handles[thread.blocked_io_fd].object);
        if (file != nullptr && file->kind == process::HandleKind::socket) {
            any_waiting = true;
            break;
        }
    }
    if (!any_waiting) {
        return;
    }

    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::blocked_read || thread.blocked_io_fd >= process::kMaxFileHandles) {
            continue;
        }
        process::Process& proc = *thread.process;
        object::IoObject* file = object::as_io(proc.handles[thread.blocked_io_fd].object);
        if (file == nullptr || file->kind != process::HandleKind::socket || file->socket == nullptr) {
            continue;
        }

        uint8_t scratch[kSocketReadChunk] = {};
        const size_t want = thread.blocked_read_capacity < sizeof(scratch)
            ? static_cast<size_t>(thread.blocked_read_capacity)
            : sizeof(scratch);
        int result = net::read_socket_bytes(file->socket, scratch, want, true);
        if (result > 0 &&
            !write_to_process_memory(proc, thread.blocked_read_buffer, scratch, static_cast<size_t>(result))) {
            result = negative_error(SX_EINVAL);
        }
        if (result == negative_error(SX_EAGAIN)) {
            if (thread.wake_deadline_ms != 0 && thread.wake_deadline_ms <= current_tick) {
                thread.wake_deadline_ms = 0;
                complete_blocked_read(thread, negative_error(SX_ETIMEDOUT));
            }
            continue;
        }
        thread.wake_deadline_ms = 0;
        complete_blocked_read(thread, result);
    }
}


} // namespace

namespace process {
namespace detail {
// Forward declarations; definitions follow in file order.
uint64_t now_ms();
void proc_log(const char* format, ...);
void reset_time_slice(Thread& thread);
void wake_storage_waiters();
uint32_t init_pid();
Process* allocate_process_slot(bool idle);
Thread* allocate_thread(Process& proc);
void drain_retired_threads();
void retire_active_thread(Thread& thread, bool detach_process);
void release_thread(Thread& thread);
void reset_process_slot(Process& proc);
void release_address_space(Process& proc);
void release_process_resources(Process& proc);
bool inherit_all_handles(Process& child, const Process& parent);
object::IoObject* allocate_io_object();
void discard_io_object(object::IoObject*& file_ptr);
uint32_t object_access_for_open_flags(uint32_t open_flags);
int allocate_fd(Process& proc, object::Header* handle_object, uint32_t access, uint32_t flags);
int install_handle(Process& proc, int fd, object::Header* handle_object, uint32_t access, uint32_t flags);
object::IoObject* fd_to_io_object(Process& proc, uint64_t fd, uint32_t desired_access);
object::Header* lookup_handle(Process& proc, uint64_t fd, uint32_t desired_access);
Pipe* allocate_pipe();
int try_pipe_read(Process& proc, object::IoObject& file, uint64_t user_address, size_t count);
int pipe_write_chunk(Process& proc, Pipe& pipe, uint64_t user_address, size_t count, size_t progress);
int begin_object_wait(Thread& self, object::Header* const* handles, size_t count, bool wait_all, int64_t timeout_ms, const uint32_t* interests);
// The POSIX translation uses these too: the end of a poll and the evaluation
// of a descriptor (slice C).
int complete_blocked_wait(Thread& thread, int result);
short poll_open_file(const object::IoObject* file, short events);
void wake_waiters_for_object(object::Header* handle_object);
void terminate_process(Process& proc, int exit_code);
bool give_back_lent_space(Process& child, vm::VmSpace& space);
void destroy_io_object(object::Header* header);

uint64_t now_ms() {
    const uint64_t monotonic = timer::monotonic_ms();
    if (monotonic != 0) {
        return monotonic;
    }
    return (timer::ticks() * 1000ULL) / (timer::frequency_hz() != 0 ? timer::frequency_hz() : 1);
}

void proc_log(const char* format, ...) {
    if (!kLogProc) {
        return;
    }

    va_list args;
    va_start(args, format);
    console::vprintf(format, args);
    va_end(args);
}


void reset_time_slice(process::Thread& thread) {
    thread.time_slice = thread.process->idle ? 1 : kDefaultTimeSlice;
}

uint64_t lock_scheduler() {
    const uint64_t before = arch::read_timestamp_counter();
    const bool waited = sync::acquire(g_scheduler_lock);
    const uint64_t now = arch::read_timestamp_counter();
    ++g_sched_stats.acquisitions;
    if (waited) {
        const uint64_t wait = now - before;
        ++g_sched_stats.contended;
        g_sched_stats.wait_cycles += wait;
        if (wait > g_sched_stats.wait_max) {
            g_sched_stats.wait_max = wait;
        }
    }
    return now;
}

void unlock_scheduler(uint64_t start_tsc) {
    const uint64_t hold = arch::read_timestamp_counter() - start_tsc;
    g_sched_stats.hold_cycles += hold;
    if (hold > g_sched_stats.hold_max) {
        g_sched_stats.hold_max = hold;
    }
    sync::release(g_scheduler_lock);
}

uint32_t object_access_for_open_flags(uint32_t open_flags) {
    uint32_t access = object::access_query | object::access_synchronize;
    if ((open_flags & process::open_read) != 0) {
        access |= object::access_read;
    }
    if ((open_flags & process::open_write) != 0) {
        access |= object::access_write;
    }
    return access;
}

process::Process* allocate_process_slot(bool idle) {
    for (process::Process& slot : g_processes) {
        if (slot.life == process::Lifecycle::unused) {
            memset(&slot, 0, sizeof(slot));
            slot.address_space.lock = space_lock_for(slot);
            slot.pid = g_next_pid++;
            slot.life = process::Lifecycle::alive;
            slot.idle = idle;
            return &slot;
        }
    }
    return nullptr;
}

void reset_process_slot(process::Process& proc) {
    const bool idle = proc.idle;
    // A creation that failed after its state was copied: free it, and what it
    // holds, instead of losing it to the memset. A no-op once freed.
    process::free_subsystem_state(proc);
    file_lock::process_ended(proc);
    memset(&proc, 0, sizeof(proc));
    proc.address_space.lock = space_lock_for(proc);
    proc.idle = idle;
    proc.life = process::Lifecycle::unused;
}

process::Thread* allocate_thread(process::Process& proc) {
    drain_retired_threads();
    for (process::Thread& slot : g_threads) {
        if (slot.state != process::State::unused) {
            continue;
        }

        const uint32_t tid = proc.thread_count == 0 ? proc.pid : g_next_pid;
        object::ThreadObject* const thread_object = object::create_thread_object(tid, proc.pid);
        if (thread_object == nullptr) {
            return nullptr;
        }
        memory::PageAllocation kernel_stack = {};
        if (!memory::allocate_contiguous_pages(kKernelStackPages, kernel_stack)) {
            // Nobody holds a reference yet: destroy it the way the last
            // release would.
            thread_object->header.destroy(&thread_object->header);
            return nullptr;
        }
        // The frames held anything before, another process's code included: a
        // new stack carries none of it. Under QEMU's TCG it matters for speed
        // too: a frame that still holds translated code makes every write to
        // it take the self-modifying-code path, and a stack is written all the
        // time (docs/kernel/KERNEL_SECURITY.md, F2).
        memset(kernel_stack.virtual_address, 0, kKernelStackPages * memory::kPageSize);
        if (tid == g_next_pid) {
            g_next_pid += 1;
        }
        {
            ScopedSchedulerLock sched_guard;
            memset(&slot, 0, sizeof(slot));
            slot.tid = tid;
            slot.object = thread_object;
            object::retain(&thread_object->header);
            slot.state = process::State::ready;
            slot.process = &proc;
            slot.kernel_stack_base = reinterpret_cast<uint64_t>(kernel_stack.virtual_address);
            slot.kernel_stack_size = kKernelStackPages * memory::kPageSize;
            reset_time_slice(slot);
            arch::fpu_init_area(slot.fpu_state);
            proc.thread_count += 1;
            const size_t index = thread_index(&slot);
            if (index >= g_thread_bound) {
                g_thread_bound = index + 1;
            }
        }
        return &slot;
    }
    return nullptr;
}

// The thread whose kernel stack %rsp is currently executing on `cpu`:
// while a context switch is in progress (`leaving != nullptr`), %rsp stays on
// `leaving`'s stack until context.S / resume_context switches %rsp and
// savanxp_kernel_leave() clears `leaving` and `leaving->on_cpu`.
process::Thread* active_stack_thread(const smp::Cpu& cpu) {
    return cpu.leaving != nullptr ? cpu.leaving : cpu.current;
}

void drain_retired_threads() {
    if (!smp::kernel_locked_here()) {
        return;
    }
    for (smp::Cpu& cpu : smp::g_cpu_state) {
        process::Thread* const retired = cpu.retired;
        if (retired == nullptr || __atomic_load_n(&retired->on_cpu, __ATOMIC_ACQUIRE)) {
            continue;
        }
        bool still_referenced = false;
        for (const smp::Cpu& other : smp::g_cpu_state) {
            if (other.current == retired || other.leaving == retired) {
                still_referenced = true;
                break;
            }
        }
        if (still_referenced) {
            continue;
        }
        cpu.retired = nullptr;
        release_thread(*retired);
    }
}

void retire_active_thread(process::Thread& thread, bool detach_process) {
    if (detach_process && thread.process != nullptr) {
        if (thread.process->thread_count != 0) {
            thread.process->thread_count -= 1;
        }
        thread.process = nullptr;
    }
    if (this_cpu().retired == &thread) {
        return;
    }
    drain_retired_threads();
    process_assert(this_cpu().retired == nullptr,
        "process: retiring a thread while another retired thread is still active on this cpu");
    this_cpu().retired = &thread;
}

// Frees a thread's kernel stack, objects and slot once no core is executing on
// its stack. A self-reaping process (or a thread exiting on its own) must
// retire its active stack via retire_active_thread() instead of calling this
// directly: physical page allocation runs outside the BKL (SMP phase 5.3+),
// so freeing an in-use stack would let another core allocate and zero it while
// this core is still returning down it.
void release_thread(process::Thread& thread) {
    for (uint32_t index = 0; index < smp::kMaxCpus; ++index) {
        const smp::Cpu& cpu = smp::g_cpu_state[index];
        process_assert(active_stack_thread(cpu) != &thread,
            "process: releasing a thread whose kernel stack is still active");
        process_assert(index == this_cpu().index || cpu.current != &thread,
            "process: releasing a thread another core is running");
        process_assert(index == this_cpu().index || cpu.leaving != &thread,
            "process: releasing a thread another core is leaving");
    }
    if (this_cpu().current == &thread) {
        __atomic_store_n(&this_cpu().current, nullptr, __ATOMIC_RELEASE);
    }
    if (thread.sleep_timer != nullptr) {
        object::Header* header = &thread.sleep_timer->header;
        object::release(header);
        thread.sleep_timer = nullptr;
    }
    release_kernel_stack(thread);
    process::free_thread_subsystem_state(thread);
    if (thread.object != nullptr) {
        object::Header* header = &thread.object->header;
        object::release(header);
        thread.object = nullptr;
    }
    for (smp::Cpu& cpu : smp::g_cpu_state) {
        if (cpu.retired == &thread) {
            cpu.retired = nullptr;
        }
        if (cpu.leaving == &thread) {
            cpu.leaving = nullptr;
        }
    }
    if (thread.process != nullptr && thread.process->thread_count != 0) {
        thread.process->thread_count -= 1;
    }
    {
        ScopedSchedulerLock sched_guard;
        memset(&thread, 0, sizeof(thread));
        thread.state = process::State::unused;
    }
}

void release_address_space(process::Process& proc) {
    vm::destroy_address_space(proc.address_space);
}

void release_process_resources(process::Process& proc) {
    drain_retired_threads();
    process::Thread* const active_stack = active_stack_thread(this_cpu());
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::unused && thread.process == &proc) {
            if (&thread == active_stack) {
                retire_active_thread(thread, true);
            } else {
                release_thread(thread);
            }
        }
    }
    free_subsystem_state(proc);
    process::detail::release_address_space(proc);
}

object::IoObject* allocate_io_object() {
    ScopedPipeLock guard(g_io_table_lock);
    for (object::IoObject& file : g_io_objects) {
        if (!file.in_use) {
            memset(&file, 0, sizeof(file));
            file.in_use = true;
            file.header.type = object::Type::io;
            return &file;
        }
    }
    return nullptr;
}

process::Pipe* allocate_pipe() {
    ScopedPipeLock guard(g_pipe_table_lock);
    for (size_t index = 0; index < process::detail::kMaxPipeCount; ++index) {
        process::Pipe& pipe = g_pipes[index];
        if (!pipe.in_use) {
            memset(&pipe, 0, sizeof(pipe));
            pipe.in_use = true;
            pipe.buffer = &g_pipe_storage[index][0];
            return &pipe;
        }
    }
    return nullptr;
}

bool create_pipe_pair(object::IoObject*& reader, object::IoObject*& writer) {
    process::Pipe* pipe = allocate_pipe();

    reader = nullptr;
    writer = nullptr;
    if (pipe == nullptr) {
        return false;
    }
    reader = allocate_io_object();
    writer = allocate_io_object();
    if (reader == nullptr || writer == nullptr) {
        discard_io_object(reader);
        discard_io_object(writer);
        ScopedPipeLock guard(g_pipe_table_lock);
        memset(pipe, 0, sizeof(*pipe));
        return false;
    }
    reader->kind = process::HandleKind::pipe;
    reader->open_flags = process::open_read;
    reader->pipe = pipe;
    reader->header.destroy = destroy_io_object;
    writer->kind = process::HandleKind::pipe;
    writer->open_flags = process::open_write;
    writer->pipe = pipe;
    writer->header.destroy = destroy_io_object;
    pipe->reader_refs = 1;
    pipe->writer_refs = 1;
    pipe->sched_size = 0;
    pipe->sched_reader_refs = 1;
    pipe->sched_writer_refs = 1;
    object::retain(&reader->header);
    object::retain(&writer->header);
    return true;
}

void discard_io_object(object::IoObject*& file_ptr) {
    if (file_ptr == nullptr) {
        return;
    }
    process_assert(file_ptr->header.refcount == 0, "process: discard referenced io object");
    vfs::Vnode* released = file_ptr->kind == process::HandleKind::vnode ? file_ptr->node : nullptr;
    if (file_ptr->kind == process::HandleKind::device && file_ptr->device != nullptr &&
        file_ptr->device->open_state != nullptr) {
        released = file_ptr->node;
        if (file_ptr->device->close_state != nullptr) file_ptr->device->close_state(file_ptr->device_state);
    }
    const uint32_t held_pci_id = file_ptr->held_pci_id;
    vfs::close_cursor(file_ptr->cursor);
    {
        ScopedPipeLock guard(g_io_table_lock);
        memset(file_ptr, 0, sizeof(*file_ptr));
    }
    if (held_pci_id != 0) {
        (void)inventory::pci_unreference_by_id(held_pci_id, lifecycle::Holder::handle);
    }
    if (released != nullptr) {
        vfs::release(*released);
    }
    file_ptr = nullptr;
}

int install_handle(process::Process& proc, int fd, object::Header* handle_object, uint32_t access, uint32_t flags) {
    if (fd < 0 || fd >= static_cast<int>(process::kMaxFileHandles) || handle_object == nullptr) {
        return negative_error(SX_EBADF);
    }

    object::Header* previous = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        previous = proc.handles[fd].object;
        object::retain(handle_object);
        proc.handles[fd].object = handle_object;
        proc.handles[fd].granted_access = access;
        proc.handles[fd].flags = flags;
    }
    if (previous != nullptr) {
        file_lock::handle_dropped(proc, previous);
        object::release(previous);
    }
    return fd;
}

int allocate_fd(process::Process& proc, object::Header* handle_object, uint32_t access, uint32_t flags) {
    if (handle_object == nullptr) {
        return negative_error(SX_EBADF);
    }
    ScopedHandleTableLock guard(proc);
    for (size_t fd = 0; fd < process::kMaxFileHandles; ++fd) {
        if (proc.handles[fd].object == nullptr) {
            object::retain(handle_object);
            proc.handles[fd].object = handle_object;
            proc.handles[fd].granted_access = access;
            proc.handles[fd].flags = flags;
            return static_cast<int>(fd);
        }
    }
    return negative_error(SX_EBADF);
}

short pipe_poll_revents_locked(const object::IoObject& file, short events) {
    sync::assert_held(g_scheduler_lock, "process::pipe_poll_revents_locked");
    if (file.pipe == nullptr) {
        return 0;
    }
    short revents = 0;
    if ((events & SAVANXP_POLLIN) != 0 &&
        (file.pipe->sched_size != 0 || file.pipe->sched_writer_refs == 0)) {
        revents = static_cast<short>(revents | SAVANXP_POLLIN);
    }
    if ((events & SAVANXP_POLLOUT) != 0 &&
        file.pipe->sched_reader_refs != 0 &&
        file.pipe->sched_size < process::detail::kPipeCapacity) {
        revents = static_cast<short>(revents | SAVANXP_POLLOUT);
    }
    if (file.pipe->sched_reader_refs == 0 || file.pipe->sched_writer_refs == 0) {
        revents = static_cast<short>(revents | SAVANXP_POLLHUP);
    }
    return revents;
}

int evaluate_unlocked_poll_handles(const short* events, short* revents,
                                   object::Header* const* retained, size_t count) {
    int ready = 0;
    ScopedSchedulerLock sched_guard;
    for (size_t i = 0; i < count; ++i) {
        short mask = 0;
        object::Header* const header = retained[i];
        if (header != nullptr) {
            const object::IoObject* io = object::as_io(header);
            if (io != nullptr) {
                if (io->kind == HandleKind::pipe) {
                    mask = pipe_poll_revents_locked(*io, events[i]);
                } else if (io->kind == HandleKind::vnode && io->node != nullptr) {
                    if ((events[i] & SAVANXP_POLLIN) != 0) {
                        mask = static_cast<short>(mask | SAVANXP_POLLIN);
                    }
                    if ((events[i] & SAVANXP_POLLOUT) != 0) {
                        mask = static_cast<short>(mask | SAVANXP_POLLOUT);
                    }
                } else if (io->kind == HandleKind::socket) {
                    if ((events[i] & SAVANXP_POLLIN) != 0 && net::socket_can_read(io->socket)) {
                        mask = static_cast<short>(mask | SAVANXP_POLLIN);
                    }
                    if ((events[i] & SAVANXP_POLLOUT) != 0 && net::socket_can_write(io->socket)) {
                        mask = static_cast<short>(mask | SAVANXP_POLLOUT);
                    }
                    if (net::socket_has_hangup(io->socket)) {
                        mask = static_cast<short>(mask | SAVANXP_POLLHUP);
                    }
                    if (net::socket_has_error(io->socket)) {
                        mask = static_cast<short>(mask | SAVANXP_POLLERR);
                    }
                }
            } else if ((events[i] & SAVANXP_POLLIN) != 0 && object::can_satisfy_wait(header)) {
                mask = static_cast<short>(SAVANXP_POLLIN);
            }
        }
        revents[i] = mask;
        if (mask != 0) {
            ++ready;
        }
    }
    return ready;
}

int pipe_read_op(process::Thread& self, uint64_t fd, object::IoObject* file, uint64_t user_address, size_t count) {
    process::Process& proc = *self.process;
    process::Pipe* pipe = file != nullptr ? file->pipe : nullptr;
    if (pipe == nullptr || !pipe->in_use) {
        return negative_error(SX_EBADF);
    }
    if (count == 0) {
        return 0;
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_address, count, true)) {
        return negative_error(SX_EINVAL);
    }

    DetachedObjects detached;
    bool need_bkl_recheck = false;
    int result = 0;
    {
        ScopedPipeLock pipe_guard(*pipe);
        if (!pipe->in_use) {
            return negative_error(SX_EBADF);
        }
        const bool nonblocking = (__atomic_load_n(&file->open_flags, __ATOMIC_ACQUIRE) & process::open_nonblock) != 0;
        if (pipe->size == 0) {
            if (pipe->writer_refs == 0) {
                return 0;
            }
            if (nonblocking) {
                return negative_error(SX_EAGAIN);
            }
            ScopedSchedulerLock sched_guard;
            object::retain(&file->header);
            self.blocked_io_fd = fd;
            self.blocked_io = file;
            self.blocked_read_buffer = user_address;
            self.blocked_read_capacity = count;
            self.state = process::State::blocked_read;
            return process::kBlockedResult;
        }

        const size_t copied = pipe_copy_out_locked(proc, *pipe, user_address, count);
        if (copied == 0) {
            return negative_error(SX_EINVAL);
        }
        result = static_cast<int>(copied);
        {
            ScopedSchedulerLock sched_guard;
            pump_pipe_waiters_locked(*pipe, detached, need_bkl_recheck);
        }
    }
    detached.release_all();
    maybe_bkl_subsystem_recheck(need_bkl_recheck);
    return result;
}

int pipe_write_op(process::Thread& self, uint64_t fd, object::IoObject* file, uint64_t user_address, size_t count,
                  bool may_block) {
    process::Process& proc = *self.process;
    process::Pipe* pipe = file != nullptr ? file->pipe : nullptr;
    if (pipe == nullptr || !pipe->in_use) {
        return negative_error(SX_EBADF);
    }
    if (count == 0) {
        return 0;
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_address, count, false)) {
        return negative_error(SX_EINVAL);
    }

    DetachedObjects detached;
    bool need_bkl_recheck = false;
    int result = 0;
    {
        ScopedPipeLock pipe_guard(*pipe);
        if (!pipe->in_use) {
            return negative_error(SX_EBADF);
        }
        const bool nonblocking =
            !may_block || (__atomic_load_n(&file->open_flags, __ATOMIC_ACQUIRE) & process::open_nonblock) != 0;
        if (pipe->reader_refs == 0) {
            return negative_error(SX_EPIPE);
        }
        // Records up to the pipe's capacity are written whole or not at all on
        // non-blocking handles so fixed-size record readers never see splits.
        if (nonblocking && count <= process::detail::kPipeCapacity &&
            (process::detail::kPipeCapacity - pipe->size) < count) {
            return negative_error(SX_EAGAIN);
        }

        size_t progress = 0;
        if (pipe->size < process::detail::kPipeCapacity) {
            const int step = pipe_copy_in_locked(proc, *pipe, user_address, count, 0);
            if (step < 0 && step != process::kBlockedResult) {
                return step;
            }
            if (step > 0) {
                progress = static_cast<size_t>(step);
            }
        } else if (nonblocking) {
            return negative_error(SX_EAGAIN);
        }

        {
            ScopedSchedulerLock sched_guard;
            if (progress > 0) {
                pump_pipe_waiters_locked(*pipe, detached, need_bkl_recheck);
            }
            // If readers drained room while we still have bytes to write, keep
            // copying in place before deciding whether to park.
            while (progress < count && !nonblocking && pipe->reader_refs != 0 &&
                   pipe->size < process::detail::kPipeCapacity) {
                const int more = pipe_copy_in_locked(proc, *pipe, user_address, count, progress);
                if (more < 0 && more != process::kBlockedResult) {
                    result = more;
                    goto done_locked;
                }
                if (more <= 0) {
                    break;
                }
                progress += static_cast<size_t>(more);
                pump_pipe_waiters_locked(*pipe, detached, need_bkl_recheck);
            }

            if (progress == count || nonblocking) {
                result = static_cast<int>(progress);
            } else if (pipe->reader_refs == 0) {
                result = progress > 0 ? static_cast<int>(progress) : negative_error(SX_EPIPE);
            } else {
                object::retain(&file->header);
                self.blocked_io_fd = fd;
                self.blocked_io = file;
                self.blocked_write_buffer = user_address;
                self.blocked_write_length = count;
                self.blocked_write_progress = progress;
                self.state = process::State::blocked_write;
                result = process::kBlockedResult;
            }
        done_locked:;
        }
    }
    detached.release_all();
    maybe_bkl_subsystem_recheck(need_bkl_recheck);
    return result;
}

int try_pipe_read(process::Process& proc, object::IoObject& file, uint64_t user_address, size_t count) {
    process::Pipe* pipe = file.pipe;
    if (pipe == nullptr || !pipe->in_use) {
        return negative_error(SX_EBADF);
    }
    if (count == 0) {
        return 0;
    }
    DetachedObjects detached;
    bool need_bkl_recheck = false;
    int result = 0;
    {
        ScopedPipeLock pipe_guard(*pipe);
        if (!pipe->in_use) {
            return negative_error(SX_EBADF);
        }
        if (pipe->size == 0) {
            return pipe->writer_refs == 0 ? 0 : process::kBlockedResult;
        }
        const size_t copied = pipe_copy_out_locked(proc, *pipe, user_address, count);
        if (copied == 0) {
            return negative_error(SX_EINVAL);
        }
        result = static_cast<int>(copied);
        ScopedSchedulerLock sched_guard;
        pump_pipe_waiters_locked(*pipe, detached, need_bkl_recheck);
    }
    detached.release_all();
    maybe_bkl_subsystem_recheck(need_bkl_recheck);
    return result;
}

int pipe_write_chunk(process::Process& proc, process::Pipe& pipe, uint64_t user_address, size_t count, size_t progress) {
    DetachedObjects detached;
    bool need_bkl_recheck = false;
    int written = 0;
    {
        ScopedPipeLock pipe_guard(pipe);
        written = pipe_copy_in_locked(proc, pipe, user_address, count, progress);
        if (written > 0) {
            ScopedSchedulerLock sched_guard;
            pump_pipe_waiters_locked(pipe, detached, need_bkl_recheck);
        }
    }
    detached.release_all();
    maybe_bkl_subsystem_recheck(need_bkl_recheck);
    return written;
}

int pipe_enqueue_handle(process::Pipe& pipe, object::Header* target, uint32_t access) {
    ScopedPipeLock pipe_guard(pipe);
    if (!pipe.in_use || pipe.reader_refs == 0) {
        return negative_error(SX_EPIPE);
    }
    if (pipe.handle_count >= process::kPipeHandleQueueCapacity) {
        return negative_error(SX_EAGAIN);
    }
    const uint32_t tail = (pipe.handle_head + pipe.handle_count) % process::kPipeHandleQueueCapacity;
    object::retain(target);
    pipe.handles[tail] = target;
    pipe.handle_access[tail] = access;
    pipe.handle_count += 1u;
    return 0;
}

int pipe_dequeue_handle(process::Pipe& pipe, object::Header*& target, uint32_t& access) {
    ScopedPipeLock pipe_guard(pipe);
    if (!pipe.in_use || pipe.handle_count == 0) {
        return negative_error(SX_EAGAIN);
    }
    target = pipe.handles[pipe.handle_head];
    access = pipe.handle_access[pipe.handle_head];
    pipe.handles[pipe.handle_head] = nullptr;
    pipe.handle_access[pipe.handle_head] = object::access_none;
    pipe.handle_head = (pipe.handle_head + 1u) % process::kPipeHandleQueueCapacity;
    pipe.handle_count -= 1u;
    return 0;
}

void wake_waiters_for_object(object::Header* handle_object) {
    if (!sx::is_waitable(handle_object)) {
        return;
    }
    DetachedObjects detached;
    bool need_bkl_recheck = false;
    {
        ScopedSchedulerLock sched_guard;
        wake_waiters_for_object_locked(handle_object, detached, need_bkl_recheck);
    }
    detached.release_all();
    maybe_bkl_subsystem_recheck(need_bkl_recheck);
}

object::Header* lookup_handle(process::Process& proc, uint64_t fd, uint32_t desired_access) {
    if (fd >= process::kMaxFileHandles) {
        return nullptr;
    }
    ScopedHandleTableLock guard(proc);
    process::HandleEntry& entry = proc.handles[fd];
    if (entry.object == nullptr) {
        return nullptr;
    }
    if ((entry.granted_access & desired_access) != desired_access) {
        return nullptr;
    }
    return entry.object;
}

object::Header* lookup_handle_retained(process::Process& proc, uint64_t fd, uint32_t desired_access,
                                       uint32_t* out_access, uint32_t* out_flags) {
    if (fd >= process::kMaxFileHandles) {
        return nullptr;
    }
    ScopedHandleTableLock guard(proc);
    process::HandleEntry& entry = proc.handles[fd];
    if (entry.object == nullptr) {
        return nullptr;
    }
    if ((entry.granted_access & desired_access) != desired_access) {
        return nullptr;
    }
    object::retain(entry.object);
    if (out_access != nullptr) {
        *out_access = entry.granted_access;
    }
    if (out_flags != nullptr) {
        *out_flags = entry.flags;
    }
    return entry.object;
}

bool lookup_handle_entry(process::Process& proc, uint64_t fd, process::HandleEntry& out_entry) {
    if (fd >= process::kMaxFileHandles) {
        return false;
    }
    ScopedHandleTableLock guard(proc);
    if (proc.handles[fd].object == nullptr) {
        return false;
    }
    out_entry = proc.handles[fd];
    return true;
}

sx_status close_handle_entry(process::Process& proc, uint64_t fd) {
    if (fd >= process::kMaxFileHandles) {
        return SX_EBADF;
    }
    object::Header* dropped = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        dropped = proc.handles[fd].object;
        if (dropped == nullptr) {
            return SX_EBADF;
        }
        clear_handle_entry(proc.handles[fd]);
    }
    file_lock::handle_dropped(proc, dropped);
    object::release(dropped);
    return sx::kStatusOk;
}

uint32_t open_handle_count(const process::Process& proc) {
    ScopedHandleTableLock guard(proc);
    uint32_t count = 0;
    for (const process::HandleEntry& entry : proc.handles) {
        if (entry.object != nullptr) {
            ++count;
        }
    }
    return count;
}

object::IoObject* fd_to_io_object(process::Process& proc, uint64_t fd, uint32_t desired_access) {
    return object::as_io(process::detail::lookup_handle(proc, fd, desired_access));
}

bool inherit_all_handles(process::Process& child, const process::Process& parent) {
    process::HandleEntry snapshot[process::kMaxFileHandles] = {};
    {
        ScopedHandleTableLock guard(parent);
        for (size_t fd = 0; fd < process::kMaxFileHandles; ++fd) {
            snapshot[fd] = parent.handles[fd];
            if (snapshot[fd].object != nullptr) {
                object::retain(snapshot[fd].object);
            }
        }
    }
    {
        ScopedHandleTableLock child_guard(child);
        for (size_t fd = 0; fd < process::kMaxFileHandles; ++fd) {
            clear_handle_entry(child.handles[fd]);
        }
    }
    bool ok = true;
    for (size_t fd = 0; fd < process::kMaxFileHandles; ++fd) {
        if (snapshot[fd].object == nullptr) {
            continue;
        }
        if (ok && process::detail::install_handle(
                      child,
                      static_cast<int>(fd),
                      snapshot[fd].object,
                      snapshot[fd].granted_access,
                      snapshot[fd].flags) < 0) {
            ok = false;
        }
        object::release(snapshot[fd].object);
    }
    if (!ok) {
        release_all_handles(child);
    }
    return ok;
}

// The child of a vfork is done with the space it borrowed: `space` (the one
// it ran on) goes back to the lender, whose thread resumes with the child's
// pid. The lender is found by its parked thread, not by pid alone, so a pid
// reused meanwhile never receives a space. False when the lender ended in
// the meantime: `space` then stays where it was, for the caller to dispose
// of as a space of its own.
bool give_back_lent_space(process::Process& child, vm::VmSpace& space) {
    const uint32_t lender_pid = child.vfork_lender;
    if (lender_pid == 0) {
        return false;
    }
    child.vfork_lender = 0;
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::blocked_wait || thread.wait_reason != process::WaitReason::vfork ||
            thread.waiting_for_pid != child.pid || thread.process->pid != lender_pid) {
            continue;
        }
        vm::transfer_address_space(thread.process->address_space, space);
        process::detail::proc_log("proc: vfork space back to pid=%u from pid=%u\n", lender_pid, child.pid);
        complete_blocked_wait(thread, static_cast<int>(child.pid));
        return true;
    }
    return false;
}

void terminate_process(process::Process& proc, int exit_code) {
    if (proc.idle || proc.life != process::Lifecycle::alive) {
        return;
    }
    // The first request decides the code, whichever thread finishes the job.
    if (!__atomic_load_n(&proc.exit_requested, __ATOMIC_ACQUIRE)) {
        proc.exit_code = exit_code;
        __atomic_store_n(&proc.exit_requested, true, __ATOMIC_RELEASE);
    }
    exit_code = proc.exit_code;

    // A thread running on another core: its kernel stack and the process's
    // page tables are in use right there, and releasing them now would pull
    // them out from under it. That core stops it at its next entry to the
    // kernel (tick, IPI or end of syscall) and calls back here; the last
    // thread to stop finds none running and finishes the process.
    //
    // So does one preempted while asleep inside a syscall (ready, with its
    // context in ring 0): it resumes on its own core, gives up the call
    // (current_thread_must_stop) and releases what the call held -- a socket
    // call holds a reference to its handle's object -- before it stops.
    bool deferred = false;
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.process != &proc || &thread == this_cpu().current || &thread == this_cpu().leaving ||
            (thread.state != process::State::running && !stopped_in_kernel(thread) &&
             !__atomic_load_n(&thread.on_cpu, __ATOMIC_ACQUIRE))) {
            continue;
        }
        smp::kick(thread.cpu);
        deferred = true;
    }
    if (deferred) {
        return;
    }

    // Running on a lent space: it goes back now, not at the reap, because the
    // lender waits for it. A lender that ended leaves it here for the reap.
    (void)give_back_lent_space(proc, proc.address_space);

    const uint32_t exiting_pid = proc.pid;
    process::detail::proc_log("proc: terminate pid=%u status=%d\n", proc.pid, exit_code);
    release_all_handles(proc);
    /* A clean exit releases the GPU via the device close handler in the owner's
       own context; a kill runs that handler in the killer's context, where the
       owner check fails. Reclaim the session here by pid so a crashed compositor
       does not leave the GPU acquired forever. */
    display::release_session_for(exiting_pid);
    // 3D contexts belong to the process, not to the display session.
    display::gpu3d_release_for(exiting_pid);
    /* Same for audio and input reader claims: /dev/audio0 has a single owner
       per direction and /dev/input0|/dev/mouse0 can be claimed by windowd.
       Reclaim by PID here so a killed owner never leaves them busy. */
    audio_device::release_session_for(exiting_pid);
    ui::release_input_claims_for(exiting_pid);
    // Every thread ends with the process. Their slots and kernel stacks stay
    // until the reap: one of them may be the stack this code is running on.
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state == process::State::unused || thread.process != &proc) {
            continue;
        }
        clear_wait_state(thread);
        {
            ScopedSchedulerLock sched_guard;
            thread.state = process::State::zombie;
        }
        object::end_thread_object(thread.object, exit_code);
    }
    proc.life = process::Lifecycle::zombie;
    // A handle to one of these threads may be waited on elsewhere: another
    // process that inherited it, or nobody yet. Only after every thread is a
    // zombie, so a sibling cannot be woken by its own process's end.
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state == process::State::zombie && thread.process == &proc && thread.object != nullptr) {
            wake_waiters_for_object(&thread.object->header);
        }
    }
    announce_child_event(proc, true);
    wake_waiting_parent(proc);
    reparent_orphaned_children(exiting_pid);
}

int begin_object_wait(process::Thread& self, object::Header* const* handles, size_t count, bool wait_all, int64_t timeout_ms, const uint32_t* interests) {
    if (count == 0 || count > process::kMaxWaitHandles) {
        return negative_error(SX_EINVAL);
    }
    const uint64_t deadline = timeout_ms > 0 ? (process::detail::now_ms() + static_cast<uint64_t>(timeout_ms)) : 0;

    DetachedObjects detached;
    int result = process::kBlockedResult;
    {
        ScopedSchedulerLock sched_guard;
        clear_wait_state_locked(self, detached);
        self.wait_reason = process::WaitReason::object;
        self.wait_handle_count = static_cast<uint8_t>(count);
        self.wait_all = wait_all ? 1u : 0u;
        self.wait_reserved = 0;
        for (size_t index = 0; index < count; ++index) {
            self.waited_objects[index] = handles[index];
            self.wait_io_interests[index] = interests != nullptr ? interests[index] : 0;
        }
        if (sx::can_complete_object_wait(self)) {
            result = sx::consume_object_wait(self);
            clear_wait_state_locked(self, detached);
        } else if (timeout_ms == 0) {
            clear_wait_state_locked(self, detached);
            result = negative_error(SX_ETIMEDOUT);
        } else {
            for (size_t index = 0; index < count; ++index) {
                object::retain(handles[index]);
            }
            self.wait_reserved = 1;
            self.wake_deadline_ms = deadline;
            self.state = process::State::blocked_wait;
            result = process::kBlockedResult;
        }
    }
    detached.release_all();
    return result;
}

int complete_blocked_wait(process::Thread& thread, int result) {
    clear_wait_state(thread);
    {
        ScopedSchedulerLock sched_guard;
        thread.context->rax = static_cast<uint64_t>(result);
        thread.state = process::State::ready;
        process::detail::reset_time_slice(thread);
        note_woken(thread);
    }
    return result;
}

int park_for_writeback(process::Thread& self, uint64_t ticket) {
    DetachedObjects detached;
    {
        ScopedSchedulerLock sched_guard;
        clear_wait_state_locked(self, detached);
        self.wait_reason = process::WaitReason::writeback;
        self.wait_ticket = ticket;
        self.state = process::State::blocked_wait;
    }
    detached.release_all();
    return process::kBlockedResult;
}

short poll_open_file(const object::IoObject* file, short events) {
    if (file == nullptr) {
        return static_cast<short>(SAVANXP_POLLNVAL);
    }

    short revents = 0;
    if ((events & SAVANXP_POLLIN) != 0 && open_file_can_read(*file)) {
        revents = static_cast<short>(revents | SAVANXP_POLLIN);
    }
    if ((events & SAVANXP_POLLOUT) != 0 && open_file_can_write(*file)) {
        revents = static_cast<short>(revents | SAVANXP_POLLOUT);
    }
    if (open_file_has_hangup(*file)) {
        revents = static_cast<short>(revents | SAVANXP_POLLHUP);
    }
    // Errors are reported even with no requested interests, as poll requires.
    if (file->kind == process::HandleKind::socket && net::socket_has_error(file->socket)) {
        revents = static_cast<short>(revents | SAVANXP_POLLERR);
    }
    return revents;
}

uint32_t init_pid() {
    return g_init_pid;
}
void destroy_io_object(object::Header* header) {
    object::IoObject* file = object::as_io(header);
    if (file == nullptr) {
        return;
    }
    if (file->kind == process::HandleKind::vnode) {
        file_lock::open_file_destroyed(*file);
    }

    vfs::Vnode* released = file->kind == process::HandleKind::vnode ? file->node : nullptr;
    if (file->kind == process::HandleKind::pipe && file->pipe != nullptr) {
        process::Pipe* pipe = file->pipe;
        const uint32_t flags = __atomic_load_n(&file->open_flags, __ATOMIC_ACQUIRE);
        DetachedObjects detached;
        bool need_bkl_recheck = false;
        bool free_pipe = false;
        {
            ScopedPipeLock pipe_guard(*pipe);
            if ((flags & process::open_read) != 0) {
                process_assert(pipe->reader_refs != 0, "process: pipe reader underflow");
                pipe->reader_refs -= 1;
            }
            if ((flags & process::open_write) != 0) {
                process_assert(pipe->writer_refs != 0, "process: pipe writer underflow");
                pipe->writer_refs -= 1;
            }
            if (pipe->reader_refs == 0) {
                detach_pipe_handles_locked(*pipe, detached);
            }
            {
                ScopedSchedulerLock sched_guard;
                pump_pipe_waiters_locked(*pipe, detached, need_bkl_recheck);
            }
            free_pipe = (pipe->reader_refs == 0 && pipe->writer_refs == 0);
        }
        detached.release_all();
        if (free_pipe) {
            ScopedPipeLock table_guard(g_pipe_table_lock);
            memset(pipe, 0, sizeof(*pipe));
        }
        {
            ScopedPipeLock io_guard(g_io_table_lock);
            memset(file, 0, sizeof(*file));
        }
        maybe_bkl_subsystem_recheck(need_bkl_recheck);
        return;
    } else if (file->kind == process::HandleKind::device && file->device != nullptr) {
        const uint32_t access = ((file->open_flags & process::open_read) ? object::access_read : 0u) |
            ((file->open_flags & process::open_write) ? object::access_write : 0u);
        if (file->device->open_state != nullptr) {
            released = file->node;
            if (file->device->close_state != nullptr) file->device->close_state(file->device_state);
        } else {
            device::close(file->device, access);
        }
    } else if (file->kind == process::HandleKind::socket && file->socket != nullptr) {
        net::close_socket(file->socket);
    }

    const uint32_t held_pci_id = file->held_pci_id;
    vfs::close_cursor(file->cursor);
    {
        ScopedPipeLock io_guard(g_io_table_lock);
        memset(file, 0, sizeof(*file));
    }
    if (held_pci_id != 0) {
        (void)inventory::pci_unreference_by_id(held_pci_id, lifecycle::Holder::handle);
    }
    // After the handle is gone: the last close of an unlinked file is what
    // frees it.
    if (released != nullptr) {
        vfs::release(*released);
    }
}
int park_on_file_lock(process::Thread& self, const file_lock::Request& request) {
    clear_wait_state(self);
    self.wait_reason = process::WaitReason::file_lock;
    self.lock_request = request;
    self.state = process::State::blocked_wait;
    return process::kBlockedResult;
}

process::Thread* file_lock_waiter_after(uint64_t ticket) {
    process::Thread* next = nullptr;
    for (process::Thread& thread : used_thread_slots()) {
        if (thread.state != process::State::blocked_wait || thread.wait_reason != process::WaitReason::file_lock ||
            thread.lock_request.ticket <= ticket) {
            continue;
        }
        if (next == nullptr || thread.lock_request.ticket < next->lock_request.ticket) {
            next = &thread;
        }
    }
    return next;
}
} // namespace detail
} // namespace process

namespace process {
uint64_t current_uptime_ms() {
    return process::detail::now_ms();
}

/*
 * Estado privado del subsistema: el kernel reserva, copia y libera estos bytes
 * sin interpretarlos (isolation slice B). Ver el comentario de la seccion
 * anonima de arriba y subsystems/posix/kernel/posix_process_state.hpp.
 *
 * Las tres se llaman entre si y se declaran en process.hpp, asi que no hace
 * falta adelantar nada aqui.
 */

void ensure_subsystem_state(Process& proc) {
    const size_t needed = subsystem::process_state_size(proc.subsystem_id);
    if (needed == 0) {
        free_subsystem_state(proc);
        return;
    }
    // Kept only when it is this subsystem's own: bytes of the same size from
    // another subsystem are not its state.
    if (proc.subsystem_state != nullptr && proc.subsystem_state_bytes == needed &&
        proc.subsystem_state_owner == proc.subsystem_id) {
        return;
    }

    uint8_t* fresh = static_cast<uint8_t*>(heap::allocate(needed));
    // No memory is no reason not to create the process: the subsystem sees
    // no state (nullptr), which POSIX reads as "/".
    if (fresh != nullptr) {
        memset(fresh, 0, needed);
    }
    free_subsystem_state(proc);
    proc.subsystem_state = fresh;
    proc.subsystem_state_bytes = fresh != nullptr ? needed : 0;
    proc.subsystem_state_owner = proc.subsystem_id;
}

void free_subsystem_state(Process& proc) {
    if (proc.subsystem_state != nullptr) {
        // What the state holds goes before its bytes do.
        subsystem::process_state_released(proc.subsystem_state_owner, proc);
        heap::free(proc.subsystem_state);
        proc.subsystem_state = nullptr;
    }
    proc.subsystem_state_bytes = 0;
}

uint8_t* thread_subsystem_state(Thread& thread) {
    const size_t needed = subsystem::thread_state_size(thread.process->subsystem_id);
    if (needed == 0) {
        free_thread_subsystem_state(thread);
        return nullptr;
    }
    if (thread.subsystem_state != nullptr && thread.subsystem_state_bytes == needed) {
        return thread.subsystem_state;
    }
    free_thread_subsystem_state(thread);
    uint8_t* fresh = static_cast<uint8_t*>(heap::allocate(needed));
    if (fresh != nullptr) {
        memset(fresh, 0, needed);
        thread.subsystem_state = fresh;
        thread.subsystem_state_bytes = needed;
    }
    return fresh;
}

void free_thread_subsystem_state(Thread& thread) {
    if (thread.subsystem_state != nullptr) {
        heap::free(thread.subsystem_state);
        thread.subsystem_state = nullptr;
    }
    thread.subsystem_state_bytes = 0;
}

// fork and spawn inherit the private state as it is: the child starts where
// the parent stood, which for POSIX is the same current directory. The copied
// hook then takes the child's own references on what the bytes name.
void copy_subsystem_state(Process& child, const process::Process& parent) {
    child.subsystem_id = parent.subsystem_id;
    ensure_subsystem_state(child);
    if (child.subsystem_state != nullptr && parent.subsystem_state != nullptr &&
        child.subsystem_state_bytes == parent.subsystem_state_bytes) {
        memcpy(child.subsystem_state, parent.subsystem_state, parent.subsystem_state_bytes);
        subsystem::process_state_copied(child.subsystem_state_owner, child);
    }
}

// Connect a named service using kernel buffers. Each subsystem owns its ABI.
int connect_port(Process& proc, const char* name, int32_t handles[2], cred::Credentials* creator,
    bool (*publish)(void*, const int32_t*, const cred::Credentials&), void* context) {
    object::IoObject* request_reader = nullptr;
    object::IoObject* request_writer = nullptr;
    object::IoObject* reply_reader = nullptr;
    object::IoObject* reply_writer = nullptr;
    object::PortObject* port = object::find_port(name);
    if (port == nullptr) {
        return sx::negative_error(SX_ENOENT);
    }
    if (port->pending_count >= object::kPortPendingCapacity) {
        return sx::negative_error(SX_EAGAIN);
    }
    if (!detail::create_pipe_pair(request_reader, request_writer)) {
        return sx::negative_error(SX_ENOMEM);
    }
    if (!detail::create_pipe_pair(reply_reader, reply_writer)) {
        object::Header* a = &request_reader->header;
        object::Header* b = &request_writer->header;
        object::release(a);
        object::release(b);
        return sx::negative_error(SX_ENOMEM);
    }

    const int write_handle = detail::allocate_fd(
        proc, &request_writer->header, detail::object_access_for_open_flags(open_write), object::handle_none);
    const int read_handle = write_handle < 0 ? write_handle : detail::allocate_fd(
        proc, &reply_reader->header, detail::object_access_for_open_flags(open_read), object::handle_none);
    // The handle table took its own references; the creation ones go.
    object::Header* owned_request_writer = &request_writer->header;
    object::Header* owned_reply_reader = &reply_reader->header;
    object::release(owned_request_writer);
    object::release(owned_reply_reader);

    object::PortConnection connection = {};
    connection.client_pid = proc.pid;
    connection.client = proc.credentials;
    connection.server_read = &request_reader->header;
    connection.server_write = &reply_writer->header;

    const int32_t values[2] = {write_handle, read_handle};
    const bool publish_failed = write_handle >= 0 && read_handle >= 0 && publish &&
        !publish(context, values, port->creator);
    if (write_handle < 0 || read_handle < 0 || publish_failed ||
        !object::port_enqueue(port, connection)) {
        if (write_handle >= 0) {
            (void)sx::close_handle(proc, static_cast<uint64_t>(write_handle));
        }
        if (read_handle >= 0) {
            (void)sx::close_handle(proc, static_cast<uint64_t>(read_handle));
        }
        object::release(connection.server_read);
        object::release(connection.server_write);
        return write_handle < 0 ? write_handle : (read_handle < 0 ? read_handle : sx::negative_error(publish_failed ? SX_EINVAL : SX_EAGAIN));
    }
    handles[0] = write_handle;
    handles[1] = read_handle;
    if (creator != nullptr) *creator = port->creator;
    detail::wake_waiters_for_object(&port->header);
    return 0;
}

void clear_wait_state(process::Thread& thread) {
    // Detach under g_scheduler_lock first: releasing a pipe after unlocking
    // can wake and recheck other waiters without re-entering g_scheduler_lock.
    DetachedObjects detached;
    bool dropped_storage_turn = false;
    {
        ScopedSchedulerLock sched_guard;
        if (g_storage_turn_owner == &thread) {
            g_storage_turn_owner = nullptr;
            dropped_storage_turn = true;
        }
        clear_wait_state_locked(thread, detached);
    }
    detached.release_all();
    if (dropped_storage_turn && !block::storage_busy()) {
        process::detail::wake_storage_waiters();
    }
}

void switch_to_thread_locked(process::Thread* target) {
    sync::assert_held(g_scheduler_lock, "process::switch_to_thread");
    if (target == nullptr) {
        return;
    }

    process::Thread* const prev = this_cpu().current;
    // A real thread switch: save the outgoing thread's FPU/SSE state and
    // restore the incoming one's. If target already is this_cpu().current, it
    // keeps running and its FPU is still live in the registers -- an FXRSTOR
    // here would overwrite it with a stale copy, so it is skipped. The kernel
    // is -mno-sse and does not touch the FPU in between.
    // The user FS/GS bases go the same way, for the same reason.
    if (prev != target) {
        if (prev != nullptr && prev->state != process::State::unused) {
            arch::fpu_save(prev->fpu_state);
            arch::save_user_segment_bases(prev->fs_base, prev->gs_base);
            arch::save_user_selectors(prev->selectors);
            // Keep prev->on_cpu set while this core is still executing on its
            // kernel stack; savanxp_kernel_leave() clears it once %rsp leaves.
            // If we already recorded an earlier `leaving` thread in this kernel
            // entry (e.g. prepare_user_return switching again), `prev`'s stack
            // was never entered so its on_cpu can be cleared immediately.
            if (this_cpu().leaving == nullptr) {
                this_cpu().leaving = prev;
            } else if (this_cpu().leaving != prev) {
                __atomic_store_n(&prev->on_cpu, false, __ATOMIC_RELEASE);
            }
        }
        arch::fpu_restore(target->fpu_state);
        // Selectors first: loading one resets its segment's base.
        arch::load_user_selectors(target->selectors);
        arch::load_user_segment_bases(target->fs_base, target->gs_base);
    }

    __atomic_store_n(&target->on_cpu, true, __ATOMIC_RELEASE);
    __atomic_store_n(&this_cpu().current, target, __ATOMIC_RELEASE);
    target->state = process::State::running;
    target->cpu = this_cpu().index;
    arch::set_kernel_stack(target->kernel_stack_base + target->kernel_stack_size);
    // Two threads of one process share the address space: switching between
    // them keeps CR3, and with it the TLB. load_address_space compares against
    // the live CR3, not against the previous thread's process, which also
    // covers an exec swapping the space under the same thread; and it records
    // the space for the TLB shootdown.
    vm::load_address_space(target->process->address_space);
}

void switch_to_thread(process::Thread* target) {
    ScopedSchedulerLock sched_guard;
    switch_to_thread_locked(target);
}

// Resolucion NEUTRAL de una ruta: absoluta, o relativa a la raiz. No hay cwd
// en el kernel (rebanada B), asi que esta es la unica resolucion que el
// kernel ofrece, y la que usa el spawn nativo. La version con directorio
// actual es de POSIX y vive en subsystems/posix/kernel/.
bool resolve_path_from_root(const char* input, char* output, size_t capacity) {
    return vfs::normalize_path("/", input, output, capacity);
}

bool read_from_process_memory(const process::Process& proc, void* destination, uint64_t user_address, size_t count, bool require_write) {
    return sx::read_user_memory(proc, destination, user_address, count, require_write);
}

bool write_to_process_memory(process::Process& proc, uint64_t user_address, const void* source, size_t count) {
    return sx::write_user_memory(proc, user_address, source, count);
}

bool copy_user_string(const process::Process& proc, uint64_t user_address, char* buffer, size_t capacity) {
    return sx::copy_user_string_from(proc, user_address, buffer, capacity);
}

void write_int_to_process_memory(process::Process& proc, uint64_t user_address, int value) {
    if (user_address != 0) {
        (void)write_to_process_memory(proc, user_address, &value, sizeof(value));
    }
}

sx_status image_failure_errno(process::ImageFailure failure) {
    switch (failure) {
        case process::ImageFailure::none:
            return SX_EIO;
        case process::ImageFailure::not_found:
            return SX_ENOENT;
        case process::ImageFailure::not_a_file:
        case process::ImageFailure::permission_denied:
            return SX_EACCES;
        case process::ImageFailure::read_failed:
            return SX_EIO;
        case process::ImageFailure::bad_image:
            return SX_ENOEXEC;
        case process::ImageFailure::no_staging_memory:
        case process::ImageFailure::no_address_space:
        case process::ImageFailure::no_load_memory:
        case process::ImageFailure::no_process_slot:
            return SX_ENOMEM;
        case process::ImageFailure::no_handles:
            return SX_EBADF;
        case process::ImageFailure::threads_running:
            return SX_EAGAIN;
    }
    return SX_EIO;
}

namespace {

// fork and vfork alike, but for the address space: fork gives the child a
// copy, vfork lends it the parent's own (lend). Either way the child is a
// process with one thread, resuming where the caller made the call
// (THREADS_ROADMAP.md).
process::Process* make_child(process::Thread& parent_thread, const process::SavedContext& parent_context,
                             process::Thread** child_main, bool lend) {
    process::Process& parent = *parent_thread.process;
    if (current_thread_must_stop()) {
        return nullptr;
    }

    // For fork (slice 5.8), prepare the child's private VmSpace under the BKL,
    // copy pages and private sections outside the BKL with brief interrupt
    // windows between batches, and only allocate/publish the child process
    // slot once the copy finishes cleanly under the BKL.
    vm::VmSpace* cloned_space = nullptr;
    if (!lend) {
        cloned_space = static_cast<vm::VmSpace*>(heap::allocate(sizeof(vm::VmSpace), alignof(vm::VmSpace)));
        if (cloned_space == nullptr) {
            return nullptr;
        }
        memset(cloned_space, 0, sizeof(*cloned_space));
        if (!vm::create_address_space(*cloned_space)) {
            heap::free(cloned_space);
            return nullptr;
        }

        auto* deferred_releases = static_cast<object::Header**>(
            heap::allocate(vm::kMaxSectionViews * sizeof(object::Header*), alignof(object::Header*)));
        if (deferred_releases == nullptr) {
            vm::destroy_address_space(*cloned_space);
            heap::free(cloned_space);
            return nullptr;
        }
        size_t deferred_count = 0;

        struct ForkCloneContext {
            const vm::VmSpace* source;
            vm::VmSpace* destination;
            object::Header** deferred_releases;
            size_t* deferred_count;
            bool interruptible;
            bool ok;
        };
        const bool can_unlock = smp::kernel_locked_here() && !block::storage_owned_here();
        ForkCloneContext clone_ctx = {
            .source = &parent.address_space,
            .destination = cloned_space,
            .deferred_releases = deferred_releases,
            .deferred_count = &deferred_count,
            .interruptible = can_unlock,
            .ok = false,
        };
        auto run_clone = [](void* raw) {
            auto* ctx = static_cast<ForkCloneContext*>(raw);
            vm::CloneOptions opts = {};
            opts.destination_ready = true;
            opts.should_abort = [](void*) -> bool { return process::current_thread_must_stop(); };
            opts.yield_point = ctx->interruptible ? [](void*) { smp::interrupt_window(); } : nullptr;
            opts.deferred_releases = ctx->deferred_releases;
            opts.deferred_release_count = ctx->deferred_count;
            opts.deferred_release_capacity = vm::kMaxSectionViews;
            ctx->ok = vm::clone_address_space(*ctx->source, *ctx->destination, &opts);
        };
        if (can_unlock) {
            smp::run_interruptible_without_kernel_lock(run_clone, &clone_ctx);
        } else {
            run_clone(&clone_ctx);
        }

        for (size_t i = 0; i < deferred_count; ++i) {
            object::Header* header = deferred_releases[i];
            if (header != nullptr) {
                object::release(header);
            }
        }
        heap::free(deferred_releases);

        if (!clone_ctx.ok || current_thread_must_stop()) {
            vm::destroy_address_space(*cloned_space);
            heap::free(cloned_space);
            return nullptr;
        }
    }

    process::Process* child = detail::allocate_process_slot(false);
    if (child == nullptr) {
        if (cloned_space != nullptr) {
            vm::destroy_address_space(*cloned_space);
            heap::free(cloned_space);
        }
        return nullptr;
    }

    child->parent_pid = parent.pid;
    // A fork acts as its parent did (USERS_AND_PERMISSIONS.md, "The token").
    child->credentials = parent.credentials;
    memcpy(child->name, parent.name, sizeof(child->name));
    // fork inherits the subsystem's private state (including cwd) via the hook.
    process::copy_subsystem_state(*child, parent);

    if (cloned_space != nullptr) {
        vm::transfer_address_space(child->address_space, *cloned_space);
        heap::free(cloned_space);
    }

    process::Thread* const child_thread = detail::allocate_thread(*child);
    if (child_thread == nullptr) {
        detail::release_process_resources(*child);
        detail::reset_process_slot(*child);
        return nullptr;
    }

    // The child inherits the floating-point registers the way it inherits the
    // integer ones. While the parent runs, its FPU lives in the registers and
    // the saved area is stale (switch_to_thread only dumps it on a real
    // switch), so it has to be dumped before it is copied.
    if (this_cpu().current == &parent_thread) {
        arch::fpu_save(parent_thread.fpu_state);
    }
    memcpy(child_thread->fpu_state, parent_thread.fpu_state, sizeof(child_thread->fpu_state));
    // So do the segment bases and selectors: the child's thread-local storage
    // is the parent's, at the same addresses of the copied address space.
    process::thread_selectors(parent_thread, child_thread->selectors);
    process::thread_bases(parent_thread, child_thread->fs_base, child_thread->gs_base);

    if (!detail::inherit_all_handles(*child, parent)) {
        detail::release_process_resources(*child);
        detail::reset_process_slot(*child);
        return nullptr;
    }

    auto* stack_top = reinterpret_cast<uint8_t*>(child_thread->kernel_stack_base + child_thread->kernel_stack_size);
    auto* child_context = reinterpret_cast<process::SavedContext*>(stack_top - sizeof(process::SavedContext));
    memcpy(child_context, &parent_context, sizeof(*child_context));
    child_context->rax = 0;
    child_thread->context = child_context;
    if (lend) {
        // A move, whatever the size of the space: nothing is walked or copied.
        vm::transfer_address_space(child->address_space, parent.address_space);
        child->vfork_lender = parent.pid;
    }
    if (child_main) *child_main = child_thread;
    detail::proc_log("proc: %s parent=%u child=%u\n", lend ? "vfork" : "fork", parent.pid, child->pid);
    return child;
}

} // namespace

process::Process* fork_process(process::Thread& parent_thread, const process::SavedContext& parent_context, Thread** child_main) {
    return make_child(parent_thread, parent_context, child_main, false);
}

// docs/kernel/USER_ADDRESS_SPACE.md, "Lending the space: vfork".
int vfork_process(process::Thread& parent_thread, const process::SavedContext& parent_context, Thread** child_main) {
    // Other threads run on the space: it cannot be lent away from them.
    if (live_thread_count(*parent_thread.process) > 1) {
        return negative_error(SX_EAGAIN);
    }
    process::Process* const child = make_child(parent_thread, parent_context, child_main, true);
    if (child == nullptr) {
        return negative_error(SX_ENOMEM);
    }
    clear_wait_state(parent_thread);
    parent_thread.wait_reason = process::WaitReason::vfork;
    parent_thread.waiting_for_pid = child->pid;
    parent_thread.state = process::State::blocked_wait;
    return process::kBlockedResult;
}

bool prepare_exec_image(
    process::Thread& self,
    const char* path,
    int argc,
    const char* const* argv,
    process::ImageFailure& failure,
    const process::LinuxLaunch* linux_launch
) {
    failure = process::ImageFailure::none;
    process::Process& proc = *self.process;

    const vfs::Vnode* image = vfs::resolve(path);
    if (image == nullptr) {
        failure = process::ImageFailure::not_found;
        report_image_failure("exec", path, failure, 0);
        return false;
    }
    if (image->type != vfs::NodeType::file) {
        failure = process::ImageFailure::not_a_file;
        report_image_failure("exec", path, failure, image->size);
        return false;
    }
    if (!vfs::may_execute(proc.credentials, path)) {
        failure = process::ImageFailure::permission_denied;
        report_image_failure("exec", path, failure, image->size);
        return false;
    }

    // Every other thread ends before the image goes, so none can be running
    // on the address space about to be destroyed. After the cheap checks, so
    // a path that does not exist leaves the threads alone; a load that fails
    // past this point returns to a process left with only the caller.
    if (!end_other_threads(self)) {
        failure = process::ImageFailure::threads_running;
        return false;
    }

    const size_t reported_size = image->size;
    ImageSource image_source = {};
    elf::ImageReader image_reader = nullptr;
    if (!open_image_source(*image, image_source, image_reader, failure)) {
        report_image_failure("exec", path, failure, reported_size);
        return false;
    }

    // The new space and the old one live on the heap, not the kernel stack:
    // a VmSpace is 8 KiB, and loading a dynamic program's interpreter below
    // this frame already takes most of the 32 KiB stack.
    auto* const spaces = static_cast<vm::VmSpace*>(heap::allocate(2 * sizeof(vm::VmSpace)));
    if (spaces == nullptr) {
        failure = process::ImageFailure::no_address_space;
        report_image_failure("exec", path, failure, reported_size);
        return false;
    }
    memset(spaces, 0, 2 * sizeof(vm::VmSpace));
    vm::VmSpace& new_space = spaces[0];
    vm::VmSpace& old_space = spaces[1];
    if (!vm::create_address_space(new_space)) {
        heap::free(spaces);
        failure = process::ImageFailure::no_address_space;
        report_image_failure("exec", path, failure, reported_size);
        return false;
    }
    vm::randomize_section_base(new_space, arch::random_u64() ^ proc.pid);

    elf::LoadResult load_result = {};
    elf::LoadFailure load_failure = elf::LoadFailure::none;
    elf::LinuxStartup linux_startup = {};
    if (linux_launch != nullptr) {
        linux_startup.envp = linux_launch->envp;
        linux_startup.envc = linux_launch->envc;
        linux_startup.execfn = linux_launch->execfn;
        linux_startup.uid = proc.credentials.uid;
        linux_startup.euid = proc.credentials.euid;
        linux_startup.gid = proc.credentials.gid;
        linux_startup.egid = proc.credentials.gid;
        linux_startup.interpreter_provider = &process::linux_interpreter_source;
        linux_startup.interpreter_context = &proc.credentials;
    }
    if (!elf::load_user_image(image_reader, &image_source, image_source.size, new_space, argc, argv, load_result, load_failure,
                              linux_launch != nullptr ? &linux_startup : nullptr)) {
        vm::destroy_address_space(new_space);
        heap::free(spaces);
        failure = load_failure == elf::LoadFailure::out_of_memory ? process::ImageFailure::no_load_memory
            : load_failure == elf::LoadFailure::missing_interpreter ? process::ImageFailure::not_found
            : load_failure == elf::LoadFailure::interpreter_denied ? process::ImageFailure::permission_denied
            : process::ImageFailure::bad_image;
        console::printf("process: elf of '%s': %s (phdr %u)\n", path, elf::load_failure_string(load_failure), load_result.fail_index);
        report_image_failure("exec", path, failure, reported_size);
        return false;
    }

    vm::transfer_address_space(old_space, proc.address_space);
    vm::transfer_address_space(proc.address_space, new_space);
    // A space lent by vfork goes back to its lender instead of being destroyed.
    if (!process::detail::give_back_lent_space(proc, old_space)) {
        vm::destroy_address_space(old_space);
    }
    heap::free(spaces);
    // El exec reemplaza la imagen: el subsistema pasa a ser el del binario nuevo.
    proc.subsystem_id = linux_launch != nullptr ? subsystem::Id::linux
        : load_result.os_abi == elf::kOsAbiNative ? subsystem::Id::native : subsystem::Id::posix;
    // El exec puede cambiar de subsistema, asi que el estado privado se
    // revisa: si el tamano no cambio se conserva (exec no cambia el cwd de
    // POSIX), y si cambio llega a cero, que POSIX lee como "/".
    ensure_subsystem_state(proc);
    set_process_name(proc, path);
    // The image is replaced under the calling thread, which starts over at the
    // new entry point; end_other_threads already ended the rest.
    process::free_thread_subsystem_state(self);
    self.blocked_io_fd = 0;
    self.blocked_read_buffer = 0;
    self.blocked_read_capacity = 0;
    self.blocked_write_buffer = 0;
    self.blocked_write_length = 0;
    self.blocked_write_progress = 0;
    clear_wait_state(self);
    process::detail::reset_time_slice(self);
    // The new image starts without thread-local storage, as a new thread does,
    // and with null data selectors.
    self.fs_base = 0;
    self.gs_base = 0;
    for (uint16_t& selector : self.selectors) {
        selector = 0;
    }
    if (this_cpu().current == &self) {
        arch::load_user_selectors(self.selectors);
        arch::load_user_segment_bases(0, 0);
    }
    fabricate_initial_context(self, load_result.entry_point, load_result.stack_pointer, load_result.accepted_argc, load_result.stack_pointer, load_result.interpreter_address, load_result.image_base);
    return true;
}

process::Process* create_process_internal(
    const char* path,
    int argc,
    const char* const* argv,
    process::Process* parent,
    int stdin_fd,
    int stdout_fd,
    int stderr_fd,
    process::ImageFailure& failure,
    const cred::Credentials* identity,
    const process::LinuxLaunch* linux_launch
) {
    failure = process::ImageFailure::none;

    const vfs::Vnode* image = vfs::resolve(path);
    if (image == nullptr) {
        failure = process::ImageFailure::not_found;
        report_image_failure("spawn", path, failure, 0);
        return nullptr;
    }
    if (image->type != vfs::NodeType::file) {
        failure = process::ImageFailure::not_a_file;
        report_image_failure("spawn", path, failure, image->size);
        return nullptr;
    }
    // Whoever spawns has to be allowed to run it; the first process (init) is
    // the kernel's, and the kernel may.
    const cred::Credentials spawner = parent != nullptr ? parent->credentials : cred::system();
    if (!vfs::may_execute(spawner, path)) {
        failure = process::ImageFailure::permission_denied;
        report_image_failure("spawn", path, failure, image->size);
        return nullptr;
    }

    const size_t reported_size = image->size;
    ImageSource image_source = {};
    elf::ImageReader image_reader = nullptr;
    if (!open_image_source(*image, image_source, image_reader, failure)) {
        report_image_failure("spawn", path, failure, reported_size);
        return nullptr;
    }

    process::Process* proc = process::detail::allocate_process_slot(false);
    if (proc == nullptr) {
        failure = process::ImageFailure::no_process_slot;
        report_image_failure("spawn", path, failure, reported_size);
        return nullptr;
    }

    proc->parent_pid = parent != nullptr ? parent->pid : 0;
    proc->subsystem_id = parent != nullptr ? parent->subsystem_id : subsystem::Id::posix;
    // Set before the thread exists: on another core it may run as soon as it
    // does, and it must never run with the spawner's token by mistake.
    proc->credentials = identity != nullptr ? *identity : spawner;
    set_process_name(*proc, path);
    if (parent != nullptr) {
        // El hijo hereda el estado privado del padre, que para POSIX incluye
        // el directorio actual.
        process::copy_subsystem_state(*proc, *parent);
    }
    else
    {
        process::ensure_subsystem_state(*proc);
    }
    if (!vm::create_address_space(proc->address_space)) {
        process::detail::reset_process_slot(*proc);
        failure = process::ImageFailure::no_address_space;
        report_image_failure("spawn", path, failure, reported_size);
        return nullptr;
    }
    vm::randomize_section_base(proc->address_space,
        arch::random_u64() ^ static_cast<uint64_t>(proc->pid));

    process::Thread* thread = process::detail::allocate_thread(*proc);
    if (thread == nullptr) {
        process::detail::release_process_resources(*proc);
        process::detail::reset_process_slot(*proc);
        failure = process::ImageFailure::no_address_space;
        report_image_failure("spawn", path, failure, reported_size);
        return nullptr;
    }

    if (parent == nullptr) {
        if (!initialize_standard_handles(*proc)) {
            process::detail::release_process_resources(*proc);
            process::detail::reset_process_slot(*proc);
            failure = process::ImageFailure::no_handles;
            report_image_failure("spawn", path, failure, reported_size);
            return nullptr;
        }
    } else {
        if (!inherit_handle(*proc, 0, *parent, stdin_fd >= 0 ? stdin_fd : 0) ||
            !inherit_handle(*proc, 1, *parent, stdout_fd >= 0 ? stdout_fd : 1) ||
            !inherit_handle(*proc, 2, *parent, stderr_fd >= 0 ? stderr_fd : 2)) {
            release_all_handles(*proc);
            process::detail::release_process_resources(*proc);
            process::detail::reset_process_slot(*proc);
            failure = process::ImageFailure::no_handles;
            report_image_failure("spawn", path, failure, reported_size);
            return nullptr;
        }
    }

    elf::LoadResult load_result = {};
    elf::LoadFailure load_failure = elf::LoadFailure::none;
    elf::LinuxStartup linux_startup = {};
    if (linux_launch != nullptr) {
        linux_startup.envp = linux_launch->envp;
        linux_startup.envc = linux_launch->envc;
        linux_startup.execfn = linux_launch->execfn;
        linux_startup.uid = proc->credentials.uid;
        linux_startup.euid = proc->credentials.euid;
        linux_startup.gid = proc->credentials.gid;
        linux_startup.egid = proc->credentials.gid;
        linux_startup.interpreter_provider = &process::linux_interpreter_source;
        linux_startup.interpreter_context = &proc->credentials;
    }
    if (!elf::load_user_image(image_reader, &image_source, image_source.size, proc->address_space, argc, argv,
                              load_result, load_failure, linux_launch != nullptr ? &linux_startup : nullptr)) {
        release_all_handles(*proc);
        process::detail::release_process_resources(*proc);
        process::detail::reset_process_slot(*proc);
        failure = load_failure == elf::LoadFailure::out_of_memory ? process::ImageFailure::no_load_memory
            : load_failure == elf::LoadFailure::missing_interpreter ? process::ImageFailure::not_found
            : load_failure == elf::LoadFailure::interpreter_denied ? process::ImageFailure::permission_denied
            : process::ImageFailure::bad_image;
        console::printf("process: elf of '%s': %s (phdr %u)\n", path, elf::load_failure_string(load_failure), load_result.fail_index);
        report_image_failure("spawn", path, failure, reported_size);
        return nullptr;
    }

    // The subsystem is the one the spawn asked for (Linux), or else the
    // binary's ABI (e_ident[EI_OSABI]) decides, not inheritance: the value
    // from allocate_process_slot or the parent was only a default.
    if (linux_launch != nullptr) {
        proc->subsystem_id = subsystem::Id::linux;
    } else {
        proc->subsystem_id = load_result.os_abi == elf::kOsAbiNative
            ? subsystem::Id::native
            : subsystem::Id::posix;
    }
    // The state copied from the parent belongs to the parent's subsystem. A
    // POSIX program started by a native one (sessiond starting windowd) would
    // otherwise run with no POSIX state at all, and poll fails on it. Same
    // subsystem: kept as copied, which for POSIX is the parent's cwd.
    process::ensure_subsystem_state(*proc);
    if (proc->subsystem_id == subsystem::Id::native) {
        console::printf("process: pid=%u marked native\n", static_cast<unsigned>(proc->pid));
    }

    process::SavedContext* const start = fabricate_initial_context(*thread, load_result.entry_point,
        load_result.stack_pointer, load_result.accepted_argc, load_result.stack_pointer,
        load_result.interpreter_address, load_result.image_base);
    if (linux_launch != nullptr) {
        // A Linux process finds everything on its stack, and every register
        // but RSP starts at zero (the psABI leaves them unspecified, and
        // Linux clears them).
        start->rdi = 0;
        start->rsi = 0;
        start->rdx = 0;
        start->rcx = 0;
        start->r8 = 0;
        console::printf("process: pid=%u started as Linux\n", static_cast<unsigned>(proc->pid));
    }
    return proc;
}

process::Process* child_of(uint32_t parent_pid, uint32_t pid) {
    for (process::Process& proc : g_processes) {
        if (proc.life == process::Lifecycle::unused) {
            continue;
        }
        if (proc.parent_pid == parent_pid && proc.pid == pid) {
            return &proc;
        }
    }
    return nullptr;
}

bool has_child(uint32_t parent_pid) {
    for (const process::Process& proc : g_processes) {
        if (proc.life != process::Lifecycle::unused && proc.parent_pid == parent_pid) {
            return true;
        }
    }
    return false;
}

// Whether `proc` is a child a wait for `waited_pid` (or any, within `group`
// when it is not 0) selects.
bool wait_selects(process::Process& proc, uint32_t waited_pid, uint32_t group) {
    if (waited_pid != process::kWaitAnyPid) return proc.pid == waited_pid;
    return !group || subsystem::process_group(proc) == group;
}

process::Process* find_zombie_child(uint32_t parent_pid, uint32_t waited_pid, uint32_t group = 0) {
    for (process::Process& proc : g_processes) {
        if (proc.life != process::Lifecycle::zombie || proc.parent_pid != parent_pid) {
            continue;
        }
        if (wait_selects(proc, waited_pid, group)) {
            return &proc;
        }
    }
    return nullptr;
}

bool has_child_in_group(uint32_t parent_pid, uint32_t group) {
    for (process::Process& proc : g_processes) {
        if (proc.life != process::Lifecycle::unused && proc.parent_pid == parent_pid &&
            subsystem::process_group(proc) == group) {
            return true;
        }
    }
    return false;
}

void reap_process(process::Process& proc) {
    process::detail::proc_log("proc: reap pid=%u\n", proc.pid);
    release_all_handles(proc);
    process::detail::release_process_resources(proc);
    process::detail::reset_process_slot(proc);
}

// Shared child-wait core for the POSIX and native WAITPID paths: reports a
// zombie child, rejects an unrelated pid, or parks the caller until a child
// appears. Returns the child pid (or negative errno), or kBlockedResult when
// the caller was parked and the scheduler already picked the next context.
int waitpid_child(process::Thread& self, int64_t waited, uint64_t status_address, bool nohang, bool linux_status, uint8_t events, uint32_t group) {
    process::Process& proc = *self.process;
    const uint32_t waited_pid = waited == -1 ? process::kWaitAnyPid : static_cast<uint32_t>(waited);
    if (waited_pid != process::kWaitAnyPid) group = 0;
    process::Process* child = find_zombie_child(proc.pid, waited_pid, group);
    if (child != nullptr) {
        write_int_to_process_memory(proc, status_address, linux_status ? linux_exit_status(*child) : child->exit_code);
        const int pid = static_cast<int>(child->pid);
        reap_process(*child);
        return pid;
    }

    if (waited_pid != process::kWaitAnyPid && child_of(proc.pid, waited_pid) == nullptr) {
        return negative_error(SX_ECHILD);
    }
    if (waited_pid == process::kWaitAnyPid && !(group ? has_child_in_group(proc.pid, group) : has_child(proc.pid))) {
        return negative_error(SX_ECHILD);
    }

    if (events) {
        for (auto& candidate : g_processes) {
            if (candidate.life != process::Lifecycle::alive || candidate.parent_pid != proc.pid ||
                !wait_selects(candidate, waited_pid, group) || !candidate.child_event) continue;
            const uint8_t event = candidate.child_event == 0xffff ? 8 : 2;
            if (!(events & event)) continue;
            write_int_to_process_memory(proc, status_address, candidate.child_event);
            candidate.child_event = 0;
            return candidate.pid;
        }
    }
    if (nohang) return 0;
    clear_wait_state(self);
    self.wait_reason = linux_status ? process::WaitReason::linux_child : process::WaitReason::child;
    self.waiting_for_pid = waited_pid;
    self.waiting_for_group = group;
    self.child_wait_events = events;
    self.wait_status_address = status_address;
    self.state = process::State::blocked_wait;
    return process::kBlockedResult;
}

// Native spawn clones the caller's whole handle table into the child (the
// POSIX spawn only takes stdio): without a native fork this is the only
// channel that carries handles across, and per-handle opt-in stays future
// work next to FD_CLOEXEC (see docs/kernel/KERNEL_SECURITY.md). On failure the
// fully created child is reaped here, so the caller only sees ENOMEM.
bool clone_handles_for_spawn(process::Process& proc, const process::Process& parent) {
    if (!process::detail::inherit_all_handles(proc, parent)) {
        reap_process(proc);
        return false;
    }
    return true;
}

bool add_spawn_handles(process::Process& proc, const process::Process& parent, const int32_t* handles, uint32_t count) {
    for (uint32_t index = 0; index < count; ++index) {
        if (!inherit_handle(proc, static_cast<int>(3 + index), parent, handles[index])) {
            reap_process(proc);
            return false;
        }
    }
    return true;
}

// The child can already run here, and a refusal reaps it, so a read the
// lookup needs must not let it: it waits for the disk under the kernel lock.
bool g_keep_lock_for_reads = false;

int set_spawn_directory(process::Process& proc, const char* directory) {
    g_keep_lock_for_reads = true;
    const int result = subsystem::set_start_directory(proc.subsystem_id, proc, directory);
    g_keep_lock_for_reads = false;
    if (result != 0) {
        reap_process(proc);
    }
    return result;
}

bool has_runnable_non_idle() {
    ScopedSchedulerLock sched_guard;
    for (const process::Thread& thread : used_thread_slots()) {
        if (runnable_here(thread)) {
            return true;
        }
    }
    return false;
}

process::SavedContext* choose_next_context(process::SavedContext* current_context) {
    // Release any retired thread whose core has already switched off its
    // kernel stack, BEFORE taking g_scheduler_lock (freeing a stack takes
    // Rank::memory and may interact with object/heap locks).
    process::detail::drain_retired_threads();

    ScopedSchedulerLock sched_guard;
    if (this_cpu().current != nullptr && current_context != nullptr) {
        this_cpu().current->context = current_context;
    }

    // Running the scheduler satisfies any reschedule IPI in flight: a later
    // arrival finds the decision already taken.
    __atomic_store_n(&this_cpu().kicked, false, __ATOMIC_RELEASE);

    process::Thread* next = pick_next_runnable();
    if (next == nullptr) {
        panic("scheduler: no runnable thread");
    }

    process::detail::reset_time_slice(*next);
    switch_to_thread_locked(next);
    return next->context;
}

// Un proceso paso a listo: este core le entrega la CPU a la vuelta de la
// syscall, en vez de dejarlo esperando al proximo tick. Es lo mismo que con un
// solo core, y a proposito no se le pasa el despertado a un core ocioso por IPI:
// en un RPC sincrono el que despierta se bloquea enseguida esperando la
// respuesta, y cederle este core es el camino mas corto. El que queda
// desplazado lo toma cualquier core ocioso en su proximo tick.
int create_event_handle(process::Process& proc, uint32_t flags) {
    object::EventObject* event_object = sx::create_event(
        (flags & SAVANXP_EVENT_MANUAL_RESET) != 0,
        (flags & SAVANXP_EVENT_INITIAL_SET) != 0);
    if (event_object == nullptr) {
        return negative_error(SX_ENOMEM);
    }

    const uint32_t access = object::access_query | object::access_modify | object::access_synchronize;
    const int handle = process::detail::allocate_fd(proc, &event_object->header, access, object::handle_none);
    if (handle < 0) {
        object::Header* header = &event_object->header;
        object::release(header);
        return handle;
    }
    return handle;
}

int set_event_handle(process::Process& proc, uint64_t fd) {
    int result = 0;
    (void)process::detail::try_unlocked_event_set(proc, fd, result);
    return result;
}

int reset_event_handle(process::Process& proc, uint64_t fd) {
    int result = 0;
    (void)process::detail::try_unlocked_event_reset(proc, fd, result);
    return result;
}

int create_section_handle(process::Process& proc, uint64_t size, uint32_t flags) {
    if (size == 0) {
        return negative_error(SX_EINVAL);
    }

    const uint32_t section_access = object_access_for_section_flags(
        flags,
        object::access_read | object::access_write);
    object::SectionObject* section_object = sx::create_section(size, section_access);
    if (section_object == nullptr) {
        return negative_error(SX_ENOMEM);
    }

    const uint32_t handle_access = object::access_query | object::access_synchronize | section_access;
    const int handle = process::detail::allocate_fd(proc, &section_object->header, handle_access, object::handle_none);
    if (handle < 0) {
        object::Header* header = &section_object->header;
        object::release(header);
        return handle;
    }
    return handle;
}

int open_range_section_handle(process::Process& proc, uint64_t fd, uint64_t offset, uint64_t length, uint32_t flags) {
    object::Header* handle_object = process::detail::lookup_handle(proc, fd, object::access_read);
    object::IoObject* file = object::as_io(handle_object);
    if (file == nullptr || file->node == nullptr) {
        return negative_error(SX_EBADF);
    }
    if (file->node->type != vfs::NodeType::file) {
        return negative_error(SX_EINVAL);
    }
    if ((flags & SAVANXP_SECTION_WRITE) != 0) {
        return negative_error(SX_EINVAL);
    }
    /* A range outside the file is the caller's mistake, not a lack of memory:
     * say so before acquire_file_range_section folds it into its nullptr. */
    const uint64_t file_size = file->node->size;
    const uint64_t range_length = length != 0 ? length : (offset <= file_size ? file_size - offset : 0);
    if (offset > file_size || range_length == 0 || range_length > file_size - offset) {
        return negative_error(SX_EINVAL);
    }
    uint32_t section_access = object_access_for_section_flags(flags, object::access_read);
    section_access |= object::access_read;

    object::SectionObject* section_object =
        sx::open_file_section(*file->node, offset, length, section_access);
    if (section_object == nullptr) {
        return negative_error(SX_ENOMEM);
    }
    const uint32_t handle_access = object::access_query | object::access_synchronize | section_access;
    const int handle = process::detail::allocate_fd(proc, &section_object->header, handle_access, object::handle_none);
    if (handle < 0) {
        object::Header* header = &section_object->header;
        object::release(header);
        return handle;
    }
    return handle;
}

int open_section_handle(process::Process& proc, uint64_t fd, uint32_t flags) {
    return open_range_section_handle(proc, fd, 0, 0, flags);
}

int64_t map_view_base_handle(process::Process& proc, uint64_t fd, uint64_t base, uint32_t flags) {
    uint32_t granted_access = object::access_none;
    object::Header* handle_object = process::detail::lookup_handle_retained(proc, fd, object::access_query, &granted_access);
    object::SectionObject* section_object = object::as_section(handle_object);
    if (section_object == nullptr) {
        object::release(handle_object);
        return negative_error(SX_EBADF);
    }

    const uint32_t requested_access = object_access_for_section_flags(flags, section_object->access_mask);
    const bool share_on_fork = (flags & SAVANXP_VIEW_PRIVATE) == 0;
    const int64_t result = sx::map_view(proc, *section_object, requested_access, granted_access, base, share_on_fork);
    object::release(handle_object);
    return result;
}

int64_t map_view_handle(process::Process& proc, uint64_t fd, uint32_t flags) {
    return map_view_base_handle(proc, fd, 0, flags);
}

int unmap_view_address(process::Process& proc, uint64_t base_address) {
    return sx::unmap_view(proc, base_address);
}

/* flags are SAVANXP_SECTION_READ, _WRITE and _EXEC only: no default access,
 * and no view flag, since sharing on fork was decided at the map. */
int protect_view_address(process::Process& proc, uint64_t base_address, uint32_t flags) {
    const uint32_t known = SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE | SAVANXP_SECTION_EXEC;
    if (flags == 0 || (flags & ~known) != 0) {
        return negative_error(SX_EINVAL);
    }
    return sx::protect_view(proc, base_address, object_access_for_section_flags(flags, object::access_none));
}

namespace {

// The thread's own timer for sleep_via_timer, made on its first sleep and
// released with the thread.
object::TimerObject* ensure_sleep_timer(process::Thread& thread) {
    if (thread.sleep_timer != nullptr) {
        return thread.sleep_timer;
    }

    object::TimerObject* timer_object = object::create_timer(false);
    if (timer_object == nullptr) {
        return nullptr;
    }
    object::retain(&timer_object->header);
    thread.sleep_timer = timer_object;
    return timer_object;
}

} // namespace

// Moved here from the POSIX translation: any subsystem's sleep is a wait on
// the thread's timer, and SSLX's nanosleep is one.
int sleep_via_timer(process::Thread& self, uint64_t milliseconds) {
    object::TimerObject* timer_object = ensure_sleep_timer(self);
    if (timer_object == nullptr) {
        return negative_error(SX_ENOMEM);
    }

    const uint64_t now = process::detail::now_ms();
    object::set_timer(timer_object, now + milliseconds, 0);
    object::Header* handle_object = &timer_object->header;
    if (milliseconds == 0) {
        object::poll_timers(now, process::detail::wake_waiters_for_object);
    }
    return process::detail::begin_object_wait(self, &handle_object, 1, false, -1);
}

int wait_on_handle(process::Thread& self, uint64_t fd, int64_t timeout_ms) {
    object::Header* handle_object = process::detail::lookup_handle_retained(*self.process, fd, object::access_synchronize);
    if (handle_object == nullptr) {
        return negative_error(SX_EBADF);
    }
    if (!sx::is_wait_target(handle_object)) {
        object::release(handle_object);
        return negative_error(SX_EINVAL);
    }

    object::Header* handles[1] = {handle_object};
    const int result = process::detail::begin_object_wait(self, handles, 1, false, timeout_ms);
    object::release(handle_object);
    return result;
}


/* Los argumentos de spawn/exec se copian a un buffer del heap del kernel, no
 * al stack.
 *
 * Antes eran `char argv_storage[16][64]` sobre el stack de kernel, que son 4
 * paginas en total: de ahi salian los dos topes que habia, 15 argumentos y 63
 * caracteres por argumento. El segundo era el peor de los dos -- una ruta un
 * poco larga hacia fallar el spawn entero -- y ninguno se podia levantar sin
 * comerse el stack. Con el buffer afuera, el limite pasa a ser el total de
 * bytes, que es lo que de verdad importa, y ya no lo paga cada llamada.
 * (Los topes y el struct viven en include/kernel/process.hpp, junto al resto
 * de la frontera de traduccion.) */

bool copy_spawn_arguments(
    const process::Process& proc,
    const process::SavedContext& context,
    char* path,
    size_t path_capacity,
    process::SpawnArguments& arguments
) {
    const int requested = static_cast<int>(static_cast<int64_t>(context.rdx));

    arguments.argc = 0;
    arguments.argv[0] = nullptr;

    if (requested < 0 || requested > process::kMaxSpawnArguments) {
        return false;
    }
    if (!copy_user_string(proc, context.rdi, path, path_capacity)) {
        return false;
    }
    return process::copy_spawn_strings(proc, context.rsi, requested, arguments);
}

bool copy_spawn_strings(const Process& proc, uint64_t user_array, int count, SpawnArguments& strings) {
    size_t used = 0;

    strings.argc = 0;
    strings.argv[0] = nullptr;
    if (count < 0 || count > kMaxSpawnArguments) {
        return false;
    }
    if (count != 0 && !vm::is_user_range_accessible(proc.address_space, user_array,
                                                    static_cast<size_t>(count) * sizeof(uint64_t), false)) {
        return false;
    }

    for (int index = 0; index < count; ++index) {
        uint64_t string_address = 0;
        if (!read_user_pointer(proc, user_array + static_cast<uint64_t>(index) * sizeof(uint64_t), string_address)) {
            return false;
        }
        /* What does not fit fails, it is not truncated: a cut argument is a
         * different path, and the program has no way to find out. */
        if (used >= sizeof(strings.storage) ||
            !copy_user_string(proc, string_address, &strings.storage[used], sizeof(strings.storage) - used)) {
            return false;
        }
        strings.argv[index] = &strings.storage[used];
        used += strlen(&strings.storage[used]) + 1;
    }

    strings.argc = count;
    strings.argv[count] = nullptr;
    return true;
}


namespace {
bool wait_for_disk_unlocked(void (*work)(void*), void* context);
} // namespace

void initialize() {
    memset(g_processes, 0, sizeof(g_processes));
    for (process::Process& proc : g_processes) {
        proc.address_space.lock = space_lock_for(proc);
    }
    memset(g_threads, 0, sizeof(g_threads));
    g_thread_bound = 0;
    memset(g_pipes, 0, sizeof(g_pipes));
    memset(g_pipe_storage, 0, sizeof(g_pipe_storage));
    memset(g_io_objects, 0, sizeof(g_io_objects));
    memset(&g_boot_system_info, 0, sizeof(g_boot_system_info));
    this_cpu().current = nullptr;
    this_cpu().idle = nullptr;
    g_next_pid = 1;
    g_schedule_cursor = 0;
    this_cpu().resched_pending = false;
    g_boot_system_info_ready = false;

    subsystem::reset();
    subsystem::register_dispatcher(subsystem::Id::posix, &dispatch_posix_syscall);
    subsystem::register_dispatcher(subsystem::Id::native, &dispatch_native_syscall);
    // Each subsystem declares how much private per-process state it needs;
    // the kernel allocates and frees it without looking inside (isolation
    // slice B). Linux registers its own dispatchers there.
    initialize_posix_subsystem();
    initialize_native_subsystem();
    initialize_linux_subsystem();
    block::set_unlocked_wait(&wait_for_disk_unlocked);

    g_ready = true;
}

bool ready() {
    return g_ready;
}

Process* current() {
    return this_cpu().current != nullptr ? this_cpu().current->process : nullptr;
}

Thread* current_thread() {
    return this_cpu().current;
}

uint32_t current_pid() {
    Process* const proc = current();
    return proc != nullptr ? proc->pid : 0;
}

Thread* primary_thread(const Process& proc) {
    Thread* ended = nullptr;
    for (Thread& thread : used_thread_slots()) {
        if (thread.state == State::unused || thread.process != &proc) {
            continue;
        }
        if (thread.state != State::zombie) {
            return &thread;
        }
        if (ended == nullptr) {
            ended = &thread;
        }
    }
    return ended;
}

Process* find(uint32_t pid) {
    for (Process& proc : g_processes) {
        if (proc.life != Lifecycle::unused && proc.pid == pid) {
            return &proc;
        }
    }
    return nullptr;
}

// PROC_INFO hands POSIX callers this prefix; it must end where kernel_ticks
// begins.
static_assert(offsetof(savanxp_process_info, kernel_ticks) == SAVANXP_PROCESS_INFO_V1_SIZE,
    "SAVANXP_PROCESS_INFO_V1_SIZE no longer matches the v1 layout");

bool snapshot_process(size_t index, savanxp_process_info& info) {
    size_t visible = 0;
    for (const Process& proc : g_processes) {
        if (proc.life == Lifecycle::unused) {
            continue;
        }
        if (visible++ != index) {
            continue;
        }

        memset(&info, 0, sizeof(info));
        info.pid = proc.pid;
        info.parent_pid = proc.parent_pid;
        info.exit_code = proc.exit_code;
        // A live process shows what its first thread is doing.
        const Thread* const thread = primary_thread(proc);
        info.state = exported_state(proc.life == Lifecycle::zombie || thread == nullptr
            ? State::zombie
            : thread->state);
        memcpy(info.name, proc.name, sizeof(info.name));
        info.cpu_ticks = proc.cpu_ticks;
        // A zombie already let go of its address space: asking it for memory
        // would return 0 anyway, but walking tables that are no longer its own
        // is not worth even trying.
        info.memory_bytes = proc.life == Lifecycle::zombie
            ? 0
            : vm::resident_user_bytes(proc.address_space);
        info.handle_count = process::detail::open_handle_count(proc);
        info.flags = (proc.idle ? SAVANXP_PROC_FLAG_IDLE : 0u) |
            (cred::acts_as_system(proc.credentials) ? SAVANXP_PROC_FLAG_SYSTEM : 0u);
        info.kernel_ticks = proc.kernel_ticks;
        info.thread_count = proc.life == Lifecycle::zombie ? 0u : live_thread_count(proc);
        info.uid = proc.credentials.uid;
        return true;
    }
    return false;
}

void set_boot_system_info(const savanxp_system_info& info) {
    memcpy(&g_boot_system_info, &info, sizeof(g_boot_system_info));
    g_boot_system_info_ready = true;
}

bool snapshot_system_info(savanxp_system_info& info) {
    memset(&info, 0, sizeof(info));
    if (g_boot_system_info_ready) {
        memcpy(&info, &g_boot_system_info, sizeof(info));
    }

    info.input_ready = input::keyboard_available() ? 1u : 0u;
    info.framebuffer_ready = ui::framebuffer_available() ? 1u : 0u;
    info.net_present = net::present() ? 1u : 0u;
    info.speaker_ready = pcspeaker::ready() ? 1u : 0u;
    info.block_ready = block::ready() ? 1u : 0u;
    // The sxfs_* fields describe the system disk, whatever its format.
    fs::VolumeStats root_stats = {};
    info.sxfs_mounted = fs::stats(fs::find(fs::kRootMountPoint), root_stats) ? 1u : 0u;
    info.timer_backend = exported_timer_backend(timer::backend());
    info.timer_frequency_hz = timer::frequency_hz();
    info.pci_device_count = static_cast<uint32_t>(pci::device_count());
    info.sxfs_file_count = static_cast<uint32_t>(root_stats.file_count);
    object::section_live_counts(info.sections_live, info.file_sections_live);
    info.last_view_failure = vm::last_view_failure();
    info.memory_total_pages = memory::total_page_count();
    info.sxfs_total_bytes = root_stats.total_bytes;
    info.sxfs_used_bytes = root_stats.used_bytes;
    info.sxfs_free_bytes = root_stats.free_bytes;
    info.uptime_ms = current_uptime_ms();

    info.memory_free_bytes = memory::free_page_count() * memory::kPageSize;
    info.cpu_ticks_total = g_cpu_ticks_total;
    info.process_count = 0;
    for (const Process& proc : g_processes) {
        if (proc.life != Lifecycle::unused) {
            info.process_count += 1;
        }
    }
    info.cpu_count = smp::cpu_count();
    info.cpu_online = smp::scheduling_count();
    info.cpu_khz = timer::tsc_khz();

    // Placa de red enchufada, la reclame un driver o no: clase PCI 0x02. Se
    // busca aca y no en nic:: porque nic:: solo conoce el hardware que alguno
    // de sus drivers reclamo, y justamente lo que falta saber es lo otro.
    info.net_hardware = 0;
    info.net_hardware_vendor = 0;
    info.net_hardware_device = 0;
    for (size_t index = 0; index < pci::device_count(); ++index) {
        pci::DeviceInfo device = {};
        if (!pci::device_info(index, device) || device.class_code != kPciClassNetwork) {
            continue;
        }
        info.net_hardware = 1;
        info.net_hardware_vendor = device.vendor_id;
        info.net_hardware_device = device.device_id;
        break;
    }

    arch::CpuIdentity identity = {};
    arch::query_cpu_identity(identity);
    memcpy(info.cpu_vendor, identity.vendor, sizeof(info.cpu_vendor));
    memcpy(info.cpu_brand, identity.brand, sizeof(info.cpu_brand));
    info.cpu_vendor[sizeof(info.cpu_vendor) - 1] = '\0';
    info.cpu_brand[sizeof(info.cpu_brand) - 1] = '\0';
    info.cpu_features = 0;
    if ((identity.features & arch::kCpuFeatureSse2) != 0) {
        info.cpu_features |= SAVANXP_CPU_FEATURE_SSE2;
    }
    if ((identity.features & arch::kCpuFeaturePae) != 0) {
        info.cpu_features |= SAVANXP_CPU_FEATURE_PAE;
    }
    if ((identity.features & arch::kCpuFeatureNx) != 0) {
        info.cpu_features |= SAVANXP_CPU_FEATURE_NX;
    }
    if ((identity.features & arch::kCpuFeatureLongMode) != 0) {
        info.cpu_features |= SAVANXP_CPU_FEATURE_LONG_MODE;
    }
    if ((identity.features & arch::kCpuFeatureX2Apic) != 0) {
        info.cpu_features |= SAVANXP_CPU_FEATURE_X2APIC;
    }
    if ((identity.features & arch::kCpuFeatureHypervisor) != 0) {
        info.cpu_features |= SAVANXP_CPU_FEATURE_HYPERVISOR;
    }
    return true;
}

bool copy_from_user(void* destination, uint64_t user_address, size_t count) {
    return sx::copy_from_user(destination, user_address, count);
}

bool copy_to_user(uint64_t user_address, const void* source, size_t count) {
    return sx::copy_to_user(user_address, source, count);
}

bool validate_user_range(uint64_t user_address, size_t count, bool require_write) {
    return sx::validate_user_range(user_address, count, require_write);
}

int export_handle(object::Header* handle_object, uint32_t access, uint32_t flags) {
    Process* const proc = current();
    if (proc == nullptr || handle_object == nullptr) {
        return negative_error(SX_EBADF);
    }
    return process::detail::allocate_fd(*proc, handle_object, access, flags);
}

void notify_object_signal(object::Header* handle_object) {
    process::detail::wake_waiters_for_object(handle_object);
}

void notify_device_readable() {
    recheck_parked_threads(0, false);
}

Process* create_user_process(const char* path, int argc, const char* const* argv, uint32_t parent_pid) {
    process::ImageFailure failure = process::ImageFailure::none;
    return create_process_internal(path, argc, argv, find(parent_pid), -1, -1, -1, failure);
}

[[noreturn]] void start_init(const char* path) {
    // Desde aca el kernel deja de ser solo del BSP. El arranque corrio sin el
    // lock porque no habia con quien competir; lo que sigue ya no. IF=0 antes
    // de tomarlo: un tick con el lock tomado por este mismo core no entra.
    arch::disable_interrupts();
    smp::lock_kernel();

    // Un idle por core que pueda planificar. El del BSP es imprescindible; el
    // de un AP que no se pudo crear deja a ese AP estacionado, nada mas.
    for (uint32_t index = 0; index < smp::kMaxCpus; ++index) {
        if (!smp::may_schedule(index)) {
            continue;
        }
        Thread* idle = create_idle_process();
        if (idle == nullptr) {
            if (index == 0) {
                panic("scheduler: unable to create idle task");
            }
            console::printf("smp: no idle for core %u, left parked\n", static_cast<unsigned>(index));
            continue;
        }
        idle->cpu = index;
        smp::g_cpu_state[index].idle = idle;
    }

    const char* argv[] = {path, nullptr};
    process::ImageFailure init_failure = process::ImageFailure::none;
    Process* init = create_process_internal(path, 1, argv, nullptr, -1, -1, -1, init_failure);
    if (init == nullptr) {
        panic("process: unable to start init");
    }
    g_init_pid = init->pid;

    // Los APs salen a buscar trabajo en cuanto el lock se libere, que es al
    // retomar init.
    smp::start_scheduling();

    Thread* const init_thread = primary_thread(*init);
    {
        ScopedSchedulerLock sched_guard;
        g_schedule_cursor = thread_index(init_thread);
        switch_to_thread_locked(init_thread);
    }
    arch::resume_context(init_thread->context, init->address_space.pml4_physical);
}

void finish_context_switch() {
    if (block::storage_owned_here() && !smp::this_cpu().in_interrupt_window) {
        panic("process: storage owner leaked across kernel leave");
    }
    Thread* const leaving = this_cpu().leaving;
    if (leaving != nullptr) {
        this_cpu().leaving = nullptr;
        __atomic_store_n(&leaving->on_cpu, false, __ATOMIC_RELEASE);
    }
}

void report_scheduler_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    LockStats snap = {};
    {
        ScopedSchedulerLock sched_guard;
        snap = g_sched_stats;
        g_sched_stats = {};
    }
    if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || snap.acquisitions == 0) {
        return;
    }
    auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
    const uint64_t core_cycles = window_cycles * core_count;
    console::printf(
        "smp-stats: sched-lock acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
        "held=%llu%% (max %llu us)\n",
        (unsigned long long)snap.acquisitions,
        (unsigned long long)((snap.contended * 100ull) / snap.acquisitions),
        (unsigned long long)(core_cycles != 0 ? (snap.wait_cycles * 100ull) / core_cycles : 0),
        (unsigned long long)to_us(snap.wait_max),
        (unsigned long long)((snap.hold_cycles * 100ull) / window_cycles),
        (unsigned long long)to_us(snap.hold_max));
}

void report_object_and_handle_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    auto report_atomic = [window_cycles, core_count, tsc_khz](const char* label, LockStats& stats) {
        const uint64_t acq = __atomic_exchange_n(&stats.acquisitions, 0u, __ATOMIC_RELAXED);
        const uint64_t cont = __atomic_exchange_n(&stats.contended, 0u, __ATOMIC_RELAXED);
        const uint64_t wait_c = __atomic_exchange_n(&stats.wait_cycles, 0u, __ATOMIC_RELAXED);
        const uint64_t wait_m = __atomic_exchange_n(&stats.wait_max, 0u, __ATOMIC_RELAXED);
        const uint64_t hold_c = __atomic_exchange_n(&stats.hold_cycles, 0u, __ATOMIC_RELAXED);
        const uint64_t hold_m = __atomic_exchange_n(&stats.hold_max, 0u, __ATOMIC_RELAXED);
        if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || acq == 0) {
            return;
        }
        auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
        const uint64_t core_cycles = window_cycles * core_count;
        console::printf(
            "smp-stats: %s acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
            "held=%llu%% (max %llu us)\n",
            label,
            (unsigned long long)acq,
            (unsigned long long)((cont * 100ull) / acq),
            (unsigned long long)(core_cycles != 0 ? (wait_c * 100ull) / core_cycles : 0),
            (unsigned long long)to_us(wait_m),
            (unsigned long long)((hold_c * 100ull) / window_cycles),
            (unsigned long long)to_us(hold_m));
    };
    report_atomic("handle-lock", g_handle_lock_stats);
    report_atomic("pipe-lock", g_pipe_lock_stats);
}

// Every return to user mode goes through it, a switch to another thread
// included: it is where a subsystem delivers the signals a thread has
// pending (sslx::resume_for_signal). Defined with the system-call entry.
static SavedContext* prepare_user_return(SavedContext* context);

[[noreturn]] void run_secondary_core() {
    SavedContext* next = prepare_user_return(choose_next_context(nullptr));
    arch::resume_context(next, this_cpu().current->process->address_space.pml4_physical);
}

void visit_processes(void (*visitor)(Process&, void*), void* data) {
    for (auto& proc : g_processes)
        if (!proc.idle && proc.life != Lifecycle::unused) visitor(proc, data);
}

void set_process_stopped(Process& proc, uint8_t signal) {
    if (proc.life != Lifecycle::alive || __atomic_load_n(&proc.exit_requested, __ATOMIC_ACQUIRE) ||
        bool(__atomic_load_n(&proc.stop_signal, __ATOMIC_ACQUIRE)) == bool(signal)) return;
    __atomic_store_n(&proc.stop_signal, signal, __ATOMIC_RELEASE);
    proc.child_event = signal ? (static_cast<uint16_t>(signal) << 8) | 0x7f : 0xffff;
    if (auto* parent = find_waiting_parent_for(proc, signal ? 2 : 8)) {
        write_int_to_process_memory(*parent->process, parent->wait_status_address, proc.child_event);
        proc.child_event = 0;
        detail::complete_blocked_wait(*parent, proc.pid);
    }
    announce_child_event(proc, false);
    for (auto& thread : used_thread_slots()) {
        if (thread.process != &proc) continue;
        if (signal && thread.state == State::running && &thread != this_cpu().current) smp::kick(thread.cpu);
        if (!signal && thread.state == State::ready) note_woken(thread);
    }
}

[[noreturn]] void terminate_current_by_signal(uint8_t signal) {
    auto* proc = current();
    if (proc && !proc->exit_requested) proc->exit_signal = signal;
    terminate_current(128 + signal);
    __builtin_unreachable();
}

void terminate_current(int exit_code) {
    Thread* const self = this_cpu().current;
    Process* const proc = self != nullptr ? self->process : nullptr;
    if (proc == nullptr || proc->idle) {
        panic("process: invalid current task on exit");
    }

    process::detail::terminate_process(*proc, exit_code);
    // A sibling still runs on another core, so the process lives on until it
    // stops. This thread stops here: it is a zombie whose object is signaled
    // with the others when the last one finishes the process, and it never
    // runs again. Its slot and stack stay until the reap.
    if (proc->life == Lifecycle::alive) {
        clear_wait_state(*self);
        self->state = State::zombie;
    }

    // The next thread may be one this exit just woke (a parent in wait4):
    // its pending signals are delivered before it reaches user mode.
    if (block::storage_owned_here()) {
        process::detail::leave_unlocked_storage();
    }
    SavedContext* next = prepare_user_return(choose_next_context(nullptr));
    arch::resume_context(next, this_cpu().current->process->address_space.pml4_physical);
}

bool exit_pending(const Process& proc, int& exit_code) {
    if (proc.life != Lifecycle::alive || !proc.exit_requested) {
        return false;
    }
    exit_code = proc.exit_code;
    return true;
}

/*
 * Wait on an address: the primitive user-space locks park on (a futex,
 * WaitOnAddress). The fast path never enters the kernel; a thread comes here
 * only to sleep until another one changes the word and says so.
 *
 * No wake is lost because wait_on_address() and wake_address() serialize on
 * g_scheduler_lock: a waker stores the new value and then takes the lock, so
 * either it finds this thread already parked, or this thread reads the word
 * after the store and does not park. The caller's address space stays locked
 * across validation and the word load. Parked threads are a scan of the
 * thread table keyed by (process, address): one address space per process, so
 * that is the (address space, virtual address) of the roadmap. Threads of two
 * processes sharing a section never meet here.
 */
namespace {

uint64_t g_address_wait_tickets = 0;

uint64_t load_wait_word_unchecked(uint64_t address, uint64_t size) {
    // Caller holds g_scheduler_lock and the caller's VmSpace lock: it has
    // already validated the range under that space lock and keeps the space
    // locked across this load, so the page stays mapped. One aligned atomic
    // load inside a SMAP user-access window.
    const arch::UserAccess user_access;
    switch (size) {
        case 1: return __atomic_load_n(reinterpret_cast<const volatile uint8_t*>(address), __ATOMIC_SEQ_CST);
        case 2: return __atomic_load_n(reinterpret_cast<const volatile uint16_t*>(address), __ATOMIC_SEQ_CST);
        case 4: return __atomic_load_n(reinterpret_cast<const volatile uint32_t*>(address), __ATOMIC_SEQ_CST);
        default: return __atomic_load_n(reinterpret_cast<const volatile uint64_t*>(address), __ATOMIC_SEQ_CST);
    }
}

} // namespace

int wait_on_address(Thread& self, uint64_t address, uint64_t expected, uint64_t size, int64_t timeout_ms) {
    if ((size != 1 && size != 2 && size != 4 && size != 8) || (address & (size - 1)) != 0) {
        return negative_error(SX_EINVAL);
    }
    if (&self != this_cpu().current) {
        return negative_error(SX_EINVAL);
    }
    const uint64_t mask = size == 8 ? ~0ULL : ((1ULL << (size * 8)) - 1);
    const uint64_t deadline = timeout_ms > 0 ? (process::detail::now_ms() + static_cast<uint64_t>(timeout_ms)) : 0;

    // Serialize the address-space check, word load and park against unlocked
    // wake_address() on g_scheduler_lock (Rank::scheduler < Rank::address_space)
    // so no wake can land between reading the word and becoming visible in
    // State::blocked_wait, and no concurrent unmap can race the word load.
    DetachedObjects detached;
    int immediate = 0;
    bool parked = false;
    {
        ScopedSchedulerLock sched_guard;
        uint64_t value = 0;
        bool accessible = false;
        {
            vm::ScopedSpaceLock space_guard(self.process->address_space);
            accessible = vm::is_user_range_accessible_locked(
                self.process->address_space, address, static_cast<size_t>(size), false);
            if (accessible) {
                value = load_wait_word_unchecked(address, size);
            }
        }
        if (!accessible) {
            immediate = negative_error(SX_EINVAL);
        } else if (value != (expected & mask)) {
            immediate = negative_error(SX_EAGAIN);
        } else if (timeout_ms == 0) {
            immediate = negative_error(SX_ETIMEDOUT);
        } else {
            clear_wait_state_locked(self, detached);
            self.wait_reason = WaitReason::address;
            self.wait_address = address;
            self.wait_ticket = ++g_address_wait_tickets;
            self.wake_deadline_ms = deadline;
            self.state = State::blocked_wait;
            parked = true;
        }
    }
    detached.release_all();
    return parked ? kBlockedResult : immediate;
}

int wake_address(Process& proc, uint64_t address, uint32_t count) {
    uint32_t woken = 0;
    auto complete_address_waiter_locked = [](Thread& thread) {
        sync::assert_held(g_scheduler_lock, "process::wake_address");
        object::Header* unused_retained[process::kMaxWaitHandles] = {};
        clear_wait_state_locked(thread, unused_retained);
        thread.context->rax = 0;
        thread.state = State::ready;
        process::detail::reset_time_slice(thread);
        if (!smp::kick_free_core()) {
            note_woken(thread);
        }
    };

    ScopedSchedulerLock sched_guard;
    // Releasing them all needs no order: one pass.
    if (count == SXN_WAKE_ALL) {
        for (Thread& thread : used_thread_slots()) {
            if (thread.state == State::blocked_wait && thread.wait_reason == WaitReason::address &&
                thread.process == &proc && thread.wait_address == address) {
                complete_address_waiter_locked(thread);
                ++woken;
            }
        }
        return static_cast<int>(woken);
    }
    while (woken < count) {
        Thread* oldest = nullptr;
        for (Thread& thread : used_thread_slots()) {
            if (thread.state != State::blocked_wait || thread.wait_reason != WaitReason::address ||
                thread.process != &proc || thread.wait_address != address) {
                continue;
            }
            if (oldest == nullptr || thread.wait_ticket < oldest->wait_ticket) {
                oldest = &thread;
            }
        }
        if (oldest == nullptr) {
            break;
        }
        complete_address_waiter_locked(*oldest);
        ++woken;
    }
    return static_cast<int>(woken);
}

bool end_other_threads(Thread& self) {
    // Two threads calling exec at once: the one asked to end first loses,
    // and ends on its way out of the call instead of taking the process.
    if (__atomic_load_n(&self.end_requested, __ATOMIC_ACQUIRE)) {
        return false;
    }
    bool waiting = false;
    for (Thread& thread : used_thread_slots()) {
        if (&thread == &self || thread.process != self.process ||
            thread.state == State::unused || thread.state == State::zombie) {
            continue;
        }
        // Running elsewhere, leaving its stack, or asleep in a syscall: only it
        // can stop itself.
        if (thread.state == State::running || stopped_in_kernel(thread) ||
            __atomic_load_n(&thread.on_cpu, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&thread.end_requested, true, __ATOMIC_RELEASE);
            smp::kick(thread.cpu);
            waiting = true;
            continue;
        }
        // Stopped in user mode, or parked by a syscall that blocked the
        // kBlockedResult way: nothing of it is on any core, so it ends here.
        clear_wait_state(thread);
        {
            ScopedSchedulerLock sched_guard;
            thread.state = State::zombie;
        }
        object::end_thread_object(thread.object, 0);
        process::detail::wake_waiters_for_object(&thread.object->header);
        process::detail::release_thread(thread);
    }
    return !waiting;
}

bool current_thread_must_stop() {
    const Thread* const thread = this_cpu().current;
    return thread != nullptr &&
           ((thread->process != nullptr &&
             __atomic_load_n(&thread->process->exit_requested, __ATOMIC_ACQUIRE)) ||
            __atomic_load_n(&thread->end_requested, __ATOMIC_ACQUIRE));
}

uint32_t live_thread_count(const Process& proc) {
    uint32_t live = 0;
    for (const Thread& thread : used_thread_slots()) {
        if (thread.process == &proc && thread.state != State::unused && thread.state != State::zombie) {
            live += 1;
        }
    }
    return live;
}

int create_thread(Process& proc, uint64_t entry, uint64_t argument, uint64_t stack_top, uint32_t& tid) {
    // The entry is reached as if by a call: rsp is 8 below a 16-byte boundary,
    // where the return address would be. A thread that returns from its entry
    // has nowhere to go; it ends with SXN_SYS_THREAD_EXIT.
    const uint64_t stack_pointer = (stack_top & ~static_cast<uint64_t>(0xf)) - sizeof(uint64_t);

    if (proc.idle || proc.life != Lifecycle::alive || entry == 0 || stack_top < 16) {
        return negative_error(SX_EINVAL);
    }
    if (!vm::is_user_range_accessible(proc.address_space, entry, 1, false) ||
        !vm::is_user_range_accessible(proc.address_space, stack_pointer, sizeof(uint64_t), true)) {
        return negative_error(SX_EINVAL);
    }

    Thread* const thread = process::detail::allocate_thread(proc);
    if (thread == nullptr) {
        return negative_error(SX_ENOMEM);
    }
    const int handle = process::detail::allocate_fd(
        proc, &thread->object->header, object::access_synchronize | object::access_query, object::handle_none);
    if (handle < 0) {
        process::detail::release_thread(*thread);
        return handle;
    }

    SavedContext* const context = fabricate_initial_context(*thread, entry, stack_pointer, 0, 0, 0, 0);
    context->rdi = argument;
    context->rdx = 0;
    tid = thread->tid;
    process::detail::proc_log("proc: thread %u of pid %u created\n", thread->tid, proc.pid);
    return handle;
}

void exit_current_thread(int exit_code) {
    Thread* const self = this_cpu().current;
    if (self == nullptr || self->process->idle) {
        panic("process: invalid current thread on thread exit");
    }

    // A process already ending decides the code. Otherwise the last live
    // thread takes the process with it, as returning from main or ExitThread
    // on the last thread does.
    if (self->process->exit_requested) {
        terminate_current(self->process->exit_code);
    }
    if (live_thread_count(*self->process) <= 1) {
        terminate_current(exit_code);
    }

    clear_wait_state(*self);
    self->state = State::zombie;
    object::end_thread_object(self->object, exit_code);
    process::detail::wake_waiters_for_object(&self->object->header);
    process::detail::proc_log("proc: thread %u of pid %u exited %d\n", self->tid, self->process->pid, exit_code);

    // Its kernel stack is the one in use: the next pass through the scheduler
    // on this core frees it, from another stack.
    process::detail::retire_active_thread(*self, false);
    if (block::storage_owned_here()) {
        process::detail::leave_unlocked_storage();
    }
    SavedContext* next = prepare_user_return(choose_next_context(nullptr));
    arch::resume_context(next, this_cpu().current->process->address_space.pml4_physical);
}

int set_thread_base(Thread& self, uint32_t which, uint64_t address) {
    // wrmsr of a non-canonical base is a #GP in the kernel; a kernel address
    // would be harmless (user accesses through it fault) but means nothing.
    if (address >= (1ULL << 47) || (which != SXN_THREAD_BASE_FS && which != SXN_THREAD_BASE_GS)) {
        return negative_error(SX_EINVAL);
    }
    if (which == SXN_THREAD_BASE_FS) {
        self.fs_base = address;
    } else {
        self.gs_base = address;
    }
    if (this_cpu().current == &self) {
        arch::load_user_segment_bases(self.fs_base, self.gs_base);
    }
    return 0;
}

static_assert(sizeof(Thread::selectors) / sizeof(Thread::selectors[0]) == arch::kUserSelectorCount,
              "a thread keeps DS, ES, FS and GS");

void thread_selectors(const Thread& thread, uint16_t (&selectors)[4]) {
    if (this_cpu().current == &thread) {
        arch::save_user_selectors(selectors);
        return;
    }
    for (uint32_t index = 0; index < arch::kUserSelectorCount; ++index) {
        selectors[index] = thread.selectors[index];
    }
}

void thread_bases(const Thread& thread, uint64_t& fs_base, uint64_t& gs_base) {
    if (this_cpu().current == &thread) {
        arch::save_user_segment_bases(fs_base, gs_base);
        return;
    }
    fs_base = thread.fs_base;
    gs_base = thread.gs_base;
}

int thread_exit_code(Process& proc, uint64_t handle, int& exit_code) {
    object::ThreadObject* const thread_object =
        object::as_thread(process::detail::lookup_handle(proc, handle, object::access_query));
    if (thread_object == nullptr) {
        return negative_error(SX_EBADF);
    }
    if (!thread_object->ended) {
        return negative_error(SX_EAGAIN);
    }
    exit_code = thread_object->exit_code;
    return 0;
}

/* Crecimiento por demanda del stack.
 *
 * La region esta reservada entera (vm::kUserStackBottom..kUserStackTop) pero al
 * arrancar el proceso solo se mapea la punta. El primer acceso mas abajo llega
 * aca como #PF de no-presente y se resuelve mapeando esa pagina.
 *
 * Lo que NO entra: la pagina de guarda, que queda debajo de kUserStackBottom.
 * Un desborde de verdad cae ahi, no lo atiende nadie y el proceso muere con un
 * fault legible en vez de pisar en silencio lo que hubiera abajo.
 */
bool grow_user_stack(uint64_t fault_address) {
    process::Process* proc = current();
    uint64_t page_address = 0;

    if (proc == nullptr || proc->life == process::Lifecycle::unused) {
        return false;
    }
    if (fault_address < vm::kUserStackBottom || fault_address >= vm::kUserStackTop) {
        return false;
    }

    page_address = fault_address & ~(memory::kPageSize - 1);
    /* map_page ya invalida la TLB cuando el espacio destino es el activo, que
     * es siempre el caso aca. */
    return vm::ensure_user_stack_page(proc->address_space, page_address);
}

bool fault_in_user_region(uint64_t fault_address, uint64_t error_code) {
    process::Process* proc = current();
    if (proc == nullptr || proc->life == process::Lifecycle::unused) {
        return false;
    }
    // Bit 1 of a #PF's error code is a write, bit 4 an instruction fetch.
    constexpr uint64_t kFaultWrite = 1u << 1;
    constexpr uint64_t kFaultFetch = 1u << 4;
    return vm::fault_in_region(proc->address_space, fault_address, (error_code & kFaultWrite) != 0,
                               (error_code & kFaultFetch) != 0);
}

void terminate_current_from_exception(uint8_t vector) {
    console::printf(
        "user: exception #%u killed pid=%u\n",
        static_cast<unsigned>(vector),
        current_pid()
    );
    terminate_current(128 + vector);
}

namespace {

// What follows a subsystem's dispatcher, whichever way the call came in: the
// caller asked to end, a sibling's exec, and the handover to a thread the
// call woke.
SavedContext* finish_user_call(Thread* caller, SavedContext* result);

} // namespace

namespace {

// --- Reads outside the kernel lock ------------------------------------------
//
// A read of a disk waits for it with the kernel lock released when it comes
// from a system call on an SMP machine (block::set_unlocked_wait). For that
// long it owns storage: the VFS, the filesystems and the block layer may be
// halfway through something on its core, so nothing else may run them. The
// doors keep them out: a system call that might reach them parks before it
// has done anything (park_for_storage) and starts again when the read ends;
// the tick and the idle skip their storage work; the releases and power-offs
// that come from elsewhere wait for a safe point (storage_safe_point). See
// docs/kernel/BLOCK_WRITEBACK.md, "Reads outside the kernel lock".

bool storage_turn_owner_alive_locked() {
    sync::assert_held(g_scheduler_lock, "process::storage_turn_owner_alive_locked");
    Thread* const owner = g_storage_turn_owner;
    if (owner == nullptr) {
        return false;
    }
    const bool expired = timer::ticks() >= g_storage_turn_deadline_tick;
    if (expired ||
        (owner->state != State::ready && owner->state != State::running) ||
        owner->process == nullptr ||
        __atomic_load_n(&owner->process->exit_requested, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&owner->end_requested, __ATOMIC_ACQUIRE)) {
        g_storage_turn_owner = nullptr;
        return false;
    }
    return true;
}

bool wait_for_disk_unlocked(void (*work)(void*), void* context) {
    Thread* const self = this_cpu().current;
    if (g_keep_lock_for_reads || smp::online_count() <= 1 || self == nullptr || self->process->idle) {
        return false;
    }
    if (smp::lock_held_for_system_call()) {
        smp::run_system_call_without_kernel_lock(work, context);
        // They run once this call gives the lock up; by then the read is over.
        process::detail::wake_storage_waiters();
        return true;
    }
    // Unlocked 5.6 storage syscall: the BKL is already not held and this core
    // owns the storage gate, so run the device read directly without locks.
    if (!smp::kernel_locked_here() && block::storage_owned_here()) {
        work(context);
        return true;
    }
    return false;
}

// Atomically acquires storage ownership for `self` under g_scheduler_lock (if
// storage is free and no other live waiter holds the reserved fair turn), or
// parks `self` on WaitReason::storage with rip rewound to retry its syscall.
SavedContext* acquire_storage_or_park(Thread& self, SavedContext* context) {
    DetachedObjects detached;
    bool parked = false;
    {
        ScopedSchedulerLock sched_guard;
        const bool yielded_turn = storage_turn_owner_alive_locked() && g_storage_turn_owner != &self;
        if (!yielded_turn && block::try_acquire_storage_owner()) {
            if (g_storage_turn_owner == &self) {
                g_storage_turn_owner = nullptr;
            }
        } else {
            context->rip -= 2;
            clear_wait_state_locked(self, detached);
            self.wait_reason = WaitReason::storage;
            self.wake_deadline_ms = 0;
            self.state = State::blocked_wait;
            parked = true;
        }
    }
    detached.release_all();
    return parked ? choose_next_context(context) : nullptr;
}

bool try_acquire_storage_opportunistic() {
    ScopedSchedulerLock sched_guard;
    if (storage_turn_owner_alive_locked()) {
        return false;
    }
    return block::try_acquire_storage_owner();
}

// A call that may reach storage while the writeback queue is past its park
// mark waits here, before it has done anything, instead of draining the queue
// itself under the kernel lock from inside the filesystem (make_room). It
// starts again from its `int 0x80` or `syscall` once the queue is under its
// resume mark; the idle cores drain it meanwhile without the lock.
bool must_wait_for_queue_room(const Thread* caller, subsystem::Id id, const SavedContext& context) {
    return caller != nullptr && !caller->process->idle && block::storage_callers_should_wait() &&
           !subsystem::runs_without_storage(id, *caller->process, context);
}

SavedContext* park_for_queue_room(Thread& self, SavedContext* context) {
    DetachedObjects detached;
    {
        ScopedSchedulerLock sched_guard;
        context->rip -= 2;
        clear_wait_state_locked(self, detached);
        self.wait_reason = WaitReason::queue_room;
        self.wake_deadline_ms = 0;
        self.state = State::blocked_wait;
    }
    detached.release_all();
    return choose_next_context(context);
}

// No code is halfway through storage here: no read or unlocked syscall owns
// it, and every other path into it runs to the end under the gate. What was
// put off while storage was busy runs now.
void storage_safe_point() {
    vfs::release_deferred();
    rtc::run_deferred();
    power::run_deferred();
}

} // namespace

bool handle_avoids_storage(Process& proc, uint64_t handle) {
    object::Header* const header = process::detail::lookup_handle(proc, handle, 0);
    if (header == nullptr) {
        return false;
    }
    // Closing a dir watch calls vfs::release(), which must not bypass storage.
    if (header->type == object::Type::dir_watch) {
        return false;
    }
    const object::IoObject* const file = object::as_io(header);
    if (file == nullptr) {
        return true;
    }
    switch (file->kind) {
        case HandleKind::tty:
        case HandleKind::pipe:
        case HandleKind::socket:
            return true;
        case HandleKind::device:
            return file->device != nullptr && !file->device->reaches_storage;
        default:
            return false;
    }
}

static SavedContext* prepare_user_return(SavedContext* context) {
    while (Thread* thread = this_cpu().current) {
        if (!context || thread->state != State::running || (context->cs & 3u) != 3u) break;
        if (!thread->process->stop_signal) subsystem::prepare_user_resume(*thread, *context);
        if (!thread->process->stop_signal) break;
        thread->state = State::ready;
        context = choose_next_context(context);
    }
    return context;
}

namespace detail {

bool try_unlocked_pipe_read(Thread& self, uint64_t fd, uint64_t user_address, size_t count,
                            SavedContext* context, SavedContext*& out_context) {
    Process& proc = *self.process;
    object::IoObject* file = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles || proc.handles[fd].object == nullptr ||
            (proc.handles[fd].granted_access & object::access_read) == 0) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
            out_context = context;
            return true;
        }
        file = object::as_io(proc.handles[fd].object);
        if (file == nullptr) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
            out_context = context;
            return true;
        }
        if (file->kind != HandleKind::pipe) {
            return false;
        }
        if ((__atomic_load_n(&file->open_flags, __ATOMIC_ACQUIRE) & open_read) == 0) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
            out_context = context;
            return true;
        }
        object::retain(&file->header);
    }

    const int result = pipe_read_op(self, fd, file, user_address, count);
    object::Header* held = &file->header;
    object::release(held);
    if (result == kBlockedResult) {
        out_context = choose_next_context(context);
        return true;
    }
    context->rax = static_cast<uint64_t>(result);
    out_context = context;
    return true;
}

bool try_unlocked_pipe_write(Thread& self, uint64_t fd, uint64_t user_address, size_t count,
                             bool may_block, SavedContext* context, SavedContext*& out_context) {
    Process& proc = *self.process;
    object::IoObject* file = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles || proc.handles[fd].object == nullptr ||
            (proc.handles[fd].granted_access & object::access_write) == 0) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
            out_context = context;
            return true;
        }
        file = object::as_io(proc.handles[fd].object);
        if (file == nullptr) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
            out_context = context;
            return true;
        }
        if (file->kind != HandleKind::pipe) {
            return false;
        }
        if ((__atomic_load_n(&file->open_flags, __ATOMIC_ACQUIRE) & open_write) == 0) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
            out_context = context;
            return true;
        }
        object::retain(&file->header);
    }

    const int result = pipe_write_op(self, fd, file, user_address, count, may_block);
    object::Header* held = &file->header;
    object::release(held);
    if (result == kBlockedResult) {
        out_context = choose_next_context(context);
        return true;
    }
    context->rax = static_cast<uint64_t>(result);
    out_context = context;
    return true;
}

bool try_unlocked_event_set(Process& proc, uint64_t fd, int& result) {
    object::Header* handle_object = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles || proc.handles[fd].object == nullptr ||
            (proc.handles[fd].granted_access & object::access_modify) == 0 ||
            proc.handles[fd].object->type != object::Type::event) {
            result = negative_error(SX_EBADF);
            return true;
        }
        handle_object = proc.handles[fd].object;
        object::retain(handle_object);
    }

    DetachedObjects detached;
    bool need_bkl_recheck = false;
    {
        ScopedSchedulerLock sched_guard;
        object::set_event_locked(object::as_event(handle_object));
        wake_waiters_for_object_locked(handle_object, detached, need_bkl_recheck);
    }
    detached.release_all();
    object::release(handle_object);
    maybe_bkl_subsystem_recheck(need_bkl_recheck);
    result = 0;
    return true;
}

bool try_unlocked_event_reset(Process& proc, uint64_t fd, int& result) {
    object::Header* handle_object = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles || proc.handles[fd].object == nullptr ||
            (proc.handles[fd].granted_access & object::access_modify) == 0 ||
            proc.handles[fd].object->type != object::Type::event) {
            result = negative_error(SX_EBADF);
            return true;
        }
        handle_object = proc.handles[fd].object;
        object::retain(handle_object);
    }

    {
        ScopedSchedulerLock sched_guard;
        object::reset_event_locked(object::as_event(handle_object));
    }
    object::release(handle_object);
    result = 0;
    return true;
}

bool try_unlocked_semaphore_release(Process& proc, uint64_t fd, uint32_t release_count, int& result) {
    if (release_count == 0 || release_count > 0x7fffffffu) {
        result = negative_error(SX_EINVAL);
        return true;
    }
    object::Header* handle_object = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles || proc.handles[fd].object == nullptr ||
            (proc.handles[fd].granted_access & object::access_modify) == 0 ||
            proc.handles[fd].object->type != object::Type::semaphore) {
            result = negative_error(SX_EBADF);
            return true;
        }
        handle_object = proc.handles[fd].object;
        object::retain(handle_object);
    }

    DetachedObjects detached;
    bool need_bkl_recheck = false;
    int32_t previous = 0;
    bool ok = false;
    {
        ScopedSchedulerLock sched_guard;
        ok = object::release_semaphore_locked(
            object::as_semaphore(handle_object), static_cast<int32_t>(release_count), &previous);
        if (ok) {
            wake_waiters_for_object_locked(handle_object, detached, need_bkl_recheck);
        }
    }
    detached.release_all();
    object::release(handle_object);
    if (!ok) {
        result = negative_error(SX_EINVAL);
        return true;
    }
    maybe_bkl_subsystem_recheck(need_bkl_recheck);
    result = previous;
    return true;
}

bool try_unlocked_wait_one(Thread& self, uint64_t fd, int64_t timeout_ms,
                           SavedContext* context, SavedContext*& out_context) {
    Process& proc = *self.process;
    object::Header* handle_object = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles || proc.handles[fd].object == nullptr ||
            (proc.handles[fd].granted_access & object::access_synchronize) == 0) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
            out_context = context;
            return true;
        }
        object::Header* obj = proc.handles[fd].object;
        if (obj->type == object::Type::io) {
            const object::IoObject* file = object::as_io(obj);
            if (file == nullptr || file->kind != HandleKind::pipe) {
                return false;
            }
            if ((__atomic_load_n(&file->open_flags, __ATOMIC_ACQUIRE) & open_read) == 0) {
                context->rax = static_cast<uint64_t>(negative_error(SX_EINVAL));
                out_context = context;
                return true;
            }
        } else if (!obj->waitable) {
            context->rax = static_cast<uint64_t>(negative_error(SX_EINVAL));
            out_context = context;
            return true;
        }
        handle_object = obj;
        object::retain(handle_object);
    }

    object::Header* handles[1] = {handle_object};
    const int result = begin_object_wait(self, handles, 1, false, timeout_ms);
    object::release(handle_object);
    if (result == kBlockedResult) {
        out_context = choose_next_context(context);
        return true;
    }
    context->rax = static_cast<uint64_t>(result);
    out_context = context;
    return true;
}

bool try_unlocked_wait_many(Thread& self, uint64_t user_handles, size_t count, bool wait_all,
                            int64_t timeout_ms, SavedContext* context, SavedContext*& out_context) {
    Process& proc = *self.process;
    if (count == 0 || count > kMaxWaitHandles) {
        context->rax = static_cast<uint64_t>(negative_error(SX_EINVAL));
        out_context = context;
        return true;
    }
    int32_t raw[kMaxWaitHandles] = {};
    if (!read_from_process_memory(proc, raw, user_handles, count * sizeof(raw[0]))) {
        context->rax = static_cast<uint64_t>(negative_error(SX_EINVAL));
        out_context = context;
        return true;
    }

    object::Header* handles[kMaxWaitHandles] = {};
    {
        ScopedHandleTableLock guard(proc);
        for (size_t i = 0; i < count; ++i) {
            if (raw[i] < 0 || static_cast<uint64_t>(raw[i]) >= kMaxFileHandles) {
                context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
                out_context = context;
                return true;
            }
            const HandleEntry& entry = proc.handles[static_cast<uint64_t>(raw[i])];
            if (entry.object == nullptr || (entry.granted_access & object::access_synchronize) == 0) {
                context->rax = static_cast<uint64_t>(negative_error(SX_EBADF));
                out_context = context;
                return true;
            }
            if (entry.object->type == object::Type::io) {
                const object::IoObject* file = object::as_io(entry.object);
                if (file == nullptr || file->kind != HandleKind::pipe) {
                    return false;
                }
                if ((__atomic_load_n(&file->open_flags, __ATOMIC_ACQUIRE) & open_read) == 0) {
                    context->rax = static_cast<uint64_t>(negative_error(SX_EINVAL));
                    out_context = context;
                    return true;
                }
            } else if (!entry.object->waitable) {
                context->rax = static_cast<uint64_t>(negative_error(SX_EINVAL));
                out_context = context;
                return true;
            }
            handles[i] = entry.object;
        }
        for (size_t i = 0; i < count; ++i) {
            object::retain(handles[i]);
        }
    }

    const int result = begin_object_wait(self, handles, count, wait_all, timeout_ms);
    for (size_t i = 0; i < count; ++i) {
        object::release(handles[i]);
    }
    if (result == kBlockedResult) {
        out_context = choose_next_context(context);
        return true;
    }
    context->rax = static_cast<uint64_t>(result);
    out_context = context;
    return true;
}

bool try_unlocked_section_create(Process& proc, uint64_t size, uint32_t flags, int& result) {
    result = create_section_handle(proc, size, flags);
    return true;
}

bool try_unlocked_map_view(Process& proc, uint64_t fd, uint64_t base, uint32_t flags, int64_t& result) {
    uint32_t granted_access = object::access_none;
    object::SectionObject* section_object = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles) {
            result = negative_error(SX_EBADF);
            return true;
        }
        const HandleEntry& entry = proc.handles[fd];
        if (entry.object == nullptr || (entry.granted_access & object::access_query) == 0) {
            result = negative_error(SX_EBADF);
            return true;
        }
        section_object = object::as_section(entry.object);
        if (section_object == nullptr) {
            result = negative_error(SX_EBADF);
            return true;
        }
        // File-backed sections call vfs::release() if their last reference is
        // dropped; stay on the BKL until slice 5.6 locks the VFS.
        if (section_object->file_backed != 0) {
            return false;
        }
        granted_access = entry.granted_access;
        object::retain(&section_object->header);
    }

    const uint32_t requested_access = object_access_for_section_flags(flags, section_object->access_mask);
    const bool share_on_fork = (flags & SAVANXP_VIEW_PRIVATE) == 0;
    result = sx::map_view(proc, *section_object, requested_access, granted_access, base, share_on_fork);
    object::Header* header = &section_object->header;
    object::release(header);
    return true;
}

bool try_unlocked_unmap_view(Process& proc, uint64_t base_address, int& result) {
    return sx::try_unmap_view_unlocked(proc, base_address, result);
}

bool try_unlocked_protect_view(Process& proc, uint64_t base_address, uint32_t flags, int& result) {
    result = protect_view_address(proc, base_address, flags);
    return true;
}

bool try_unlocked_close(Process& proc, uint64_t fd, int& result) {
    object::Header* dropped = nullptr;
    {
        ScopedHandleTableLock guard(proc);
        if (fd >= kMaxFileHandles || proc.handles[fd].object == nullptr) {
            result = negative_error(SX_EBADF);
            return true;
        }
        object::Header* candidate = proc.handles[fd].object;
        const bool safe_socket =
            candidate->type == object::Type::io &&
            object::as_io(candidate)->kind == HandleKind::socket &&
            !nic::requires_kernel_lock();
        const bool safe_without_bkl =
            candidate->type == object::Type::event ||
            candidate->type == object::Type::semaphore ||
            candidate->type == object::Type::timer ||
            (candidate->type == object::Type::section &&
             object::as_section(candidate)->file_backed == 0) ||
            safe_socket;
        if (!safe_without_bkl) {
            return false;
        }
        dropped = candidate;
        clear_handle_entry(proc.handles[fd]);
    }
    object::release(dropped);
    result = 0;
    return true;
}

bool try_enter_unlocked_storage(Thread& self, SavedContext* context, SavedContext*& out_context,
                                bool check_queue_room) {
    if (SavedContext* parked = acquire_storage_or_park(self, context)) {
        out_context = parked;
        return false;
    }
    // We now own storage exclusively; drain deferred VFS releases and trim the
    // VFS node cache if low. RTC/power deferred work stay on the BKL safe point.
    vfs::release_deferred();
    vfs::trim_if_low();
    if (check_queue_room && block::storage_callers_should_wait()) {
        leave_unlocked_storage();
        out_context = park_for_queue_room(self, context);
        return false;
    }
    out_context = context;
    return true;
}

// Fair round-robin storage wakeup (POLISH_ROADMAP K-2): wakes the next parked
// waiter in slot order and reserves the upcoming turn for it so a releasing
// reader looping on storage yields once instead of starving parked callers.
void wake_storage_waiters() {
    Thread* woken = nullptr;
    {
        ScopedSchedulerLock sched_guard;
        if (storage_turn_owner_alive_locked()) {
            return;
        }
        const size_t bound = g_thread_bound;
        for (size_t offset = 0; offset < bound; ++offset) {
            const size_t idx = (g_storage_wake_cursor + offset) % bound;
            Thread& thread = g_threads[idx];
            if (thread.state != State::blocked_wait || thread.wait_reason != WaitReason::storage) {
                continue;
            }
            thread.wait_reason = WaitReason::none;
            thread.state = State::ready;
            reset_time_slice(thread);
            g_storage_turn_owner = &thread;
            g_storage_turn_deadline_tick = timer::ticks() + 2u;
            g_storage_wake_cursor = (idx + 1u) % bound;
            woken = &thread;
            break;
        }
    }
    if (woken != nullptr && !smp::kick_free_core()) {
        note_woken(*woken);
    }
}

void leave_unlocked_storage() {
    block::release_storage_owner();
    wake_storage_waiters();
    // On a saturated SMP machine where no AP goes idle, step overdue writeback
    // here on an AP without the BKL before the BSP tick has to force a
    // synchronous step with IF=0 (POLISH_ROADMAP K-3).
    if (!smp::kernel_locked_here() && smp::online_count() > 1 && smp::this_cpu().index != 0 &&
        block::writeback_overdue()) {
        uint64_t command = 0;
        if (block::begin_writeback_step(command) == block::BackgroundStep::in_flight) {
            smp::leave_kernel();
            block::run_writeback_step();
            smp::enter_kernel();
            block::finish_writeback_step(command);
        }
    }
}

void release_object_with_bkl_if_last(object::Header*& object) {
    if (object == nullptr || object::release_if_not_last(object)) {
        return;
    }
    if (smp::kernel_locked_here()) {
        object::release(object);
        return;
    }
    smp::lock_kernel(smp::Door::syscall);
    object::release(object);
    smp::unlock_kernel();
}

} // namespace detail

namespace {

SavedContext* yield_current_unlocked(SavedContext* context) {
    ScopedSchedulerLock sched_guard;
    Thread* const cur = this_cpu().current;
    if (cur != nullptr && cur->state == State::running) {
        cur->context = context;
        cur->state = State::ready;
        __atomic_store_n(&this_cpu().kicked, false, __ATOMIC_RELEASE);
        Thread* next = pick_next_runnable();
        if (next == nullptr) {
            panic("scheduler: no runnable thread");
        }
        process::detail::reset_time_slice(*next);
        switch_to_thread_locked(next);
        return next->context;
    }
    return context;
}

// System calls that run without taking the big kernel lock (SMP_ROADMAP.md,
// phase 5): slices 5.4b (clock, thread id/base, wake_address), 5.5
// (wait_address, events, wait_one, wait_many, pipe read/write, and POSIX
// equivalents), 5.5b (anonymous section/view operations and non-file close),
// 5.6a (file I/O, path/metadata mutations and wall-clock reads), and 5.7a
// (/dev/gpu0 control, gfx info, and ready/non-blocking POSIX pipe/waitable poll).
bool try_unlocked_syscall(Thread& caller, subsystem::Id id, SavedContext* context, SavedContext*& out_context) {
    out_context = context;
    const uint64_t number = context->rax;
    switch (number) {
        case SXN_SYS_CLOCK:
            context->rax = timer::monotonic_ns();
            return true;
        case SXN_SYS_THREAD_ID:
            context->rax = caller.tid;
            return true;
        case SXN_SYS_SET_THREAD_BASE:
            context->rax = static_cast<uint64_t>(
                set_thread_base(caller, static_cast<uint32_t>(context->rdi), context->rsi));
            return true;
        case SXN_SYS_WAKE_ADDRESS:
            context->rax = static_cast<uint64_t>(
                wake_address(*caller.process, context->rdi, static_cast<uint32_t>(context->rsi)));
            return true;
        case SXN_SYS_WAIT_ADDRESS: {
            const int result = wait_on_address(caller, context->rdi, context->rsi, context->rdx,
                static_cast<int64_t>(context->r10));
            if (result == kBlockedResult) {
                out_context = choose_next_context(context);
                return true;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_EVENT_SET: {
            int result = 0;
            (void)detail::try_unlocked_event_set(*caller.process, context->rdi, result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_EVENT_RESET: {
            int result = 0;
            (void)detail::try_unlocked_event_reset(*caller.process, context->rdi, result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_WAIT_ONE:
            return detail::try_unlocked_wait_one(
                caller, context->rdi, static_cast<int64_t>(context->rsi), context, out_context);
        case SXN_SYS_WAIT_MANY:
            return detail::try_unlocked_wait_many(
                caller, context->rdi, static_cast<size_t>(context->rsi), false,
                static_cast<int64_t>(context->rdx), context, out_context);
        case SXN_SYS_SECTION_CREATE: {
            int result = 0;
            (void)detail::try_unlocked_section_create(
                *caller.process, context->rdi, static_cast<uint32_t>(context->rsi), result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_MAP_VIEW: {
            int64_t result = 0;
            if (!detail::try_unlocked_map_view(
                    *caller.process, context->rdi, 0, static_cast<uint32_t>(context->rsi), result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_MAP_VIEW_AT: {
            int64_t result = 0;
            if (!detail::try_unlocked_map_view(
                    *caller.process, context->rdi, context->rsi, static_cast<uint32_t>(context->rdx), result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_UNMAP_VIEW: {
            int result = 0;
            if (!detail::try_unlocked_unmap_view(*caller.process, context->rdi, result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_PROTECT_VIEW: {
            int result = 0;
            (void)detail::try_unlocked_protect_view(
                *caller.process, context->rdi, static_cast<uint32_t>(context->rsi), result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_CLOSE: {
            int result = 0;
            if (!detail::try_unlocked_close(*caller.process, context->rdi, result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_READ:
            if (detail::try_unlocked_pipe_read(
                    caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx), context, out_context)) {
                return true;
            }
            return detail::try_unlocked_native_file_syscall(caller, context, out_context);
        case SXN_SYS_WRITE:
            if (detail::try_unlocked_pipe_write(
                    caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx), true, context, out_context)) {
                return true;
            }
            return detail::try_unlocked_native_file_syscall(caller, context, out_context);
        default:
            break;
    }
    if (detail::try_unlocked_native_file_syscall(caller, context, out_context)) {
        return true;
    }
    return subsystem::dispatch_unlocked(id, caller, context, out_context);
}

} // namespace

SavedContext* handle_syscall(SavedContext* context) {
    // The system call ABI is defined for 64-bit callers only. From 32-bit code
    // the upper halves of the registers are undefined, so none of them is
    // read: the call is refused before any subsystem sees it.
    if (context->cs == arch::kUserCode32Selector) {
        context->rax = static_cast<uint64_t>(negative_error(SX_ENOSYS));
        return context;
    }

    // Core-local current thread is written only by this core (IF=0 here), so
    // converted syscalls can dispatch without taking the big kernel lock at
    // the door; some may still take it briefly for a subsystem recheck or to
    // finish a stopping or user-resume path.
    Thread* const caller = this_cpu().current;
    const subsystem::Id id = caller != nullptr ? caller->process->subsystem_id : subsystem::Id::posix;
    const uint64_t syscall_number = context->rax;
    SavedContext* out_context = context;
    if (caller != nullptr && !caller->process->idle) {
        // Publish context before any unlocked path can park `caller` so a
        // concurrent waker on another core always writes the live frame's rax.
        caller->context = context;
        if (try_unlocked_syscall(*caller, id, context, out_context)) {
            smp::note_unlocked_syscall();
            const bool caller_stopping =
                __atomic_load_n(&caller->process->exit_requested, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&caller->end_requested, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&caller->process->stop_signal, __ATOMIC_ACQUIRE);
            if (!caller_stopping && this_cpu().resched_pending) {
                this_cpu().resched_pending = false;
                if (this_cpu().current == caller && caller->state == State::running) {
                    out_context = yield_current_unlocked(out_context);
                }
            }
            Thread* const next = this_cpu().current;
            const bool next_needs_bkl =
                next == nullptr ||
                __atomic_load_n(&next->process->exit_requested, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&next->end_requested, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&next->process->stop_signal, __ATOMIC_ACQUIRE) ||
                subsystem::has_user_resume(next->process->subsystem_id);
            if (!caller_stopping && !next_needs_bkl) {
                return out_context;
            }
            smp::lock_kernel(smp::Door::syscall);
            smp::tag_lock_hold(static_cast<uint32_t>(id), static_cast<uint32_t>(syscall_number));
            return prepare_user_return(finish_user_call(caller, out_context));
        }
    }

    smp::lock_kernel(smp::Door::syscall);
    smp::tag_lock_hold(static_cast<uint32_t>(id), static_cast<uint32_t>(syscall_number));
    bool owns_storage = false;
    if (caller != nullptr && !caller->process->idle &&
        !subsystem::runs_without_storage(id, *caller->process, *context)) {
        if (SavedContext* parked = acquire_storage_or_park(*caller, context)) {
            return parked;
        }
        owns_storage = true;
        storage_safe_point();
        // The one point where no kernel code is halfway through a lookup with
        // an unretained Vnode pointer: published directories are given back
        // here when the tree runs low (docs/roadmaps/open/VFS_ROADMAP.md,
        // VFS-C).
        vfs::trim_if_low();
        if (must_wait_for_queue_room(caller, id, *context)) {
            detail::leave_unlocked_storage();
            return park_for_queue_room(*caller, context);
        }
    } else if (try_acquire_storage_opportunistic()) {
        storage_safe_point();
        vfs::trim_if_low();
        detail::leave_unlocked_storage();
    }
    SavedContext* const dispatched = subsystem::dispatch(id, context);
    if (owns_storage && block::storage_owned_here()) {
        detail::leave_unlocked_storage();
    }
    return prepare_user_return(finish_user_call(caller, dispatched));
}

SavedContext* handle_invalid_opcode(SavedContext* context) {
    Thread* const caller = this_cpu().current;
    if (caller == nullptr) {
        panic("user: invalid opcode from ring 3 with no current thread");
    }
    Process& proc = *caller->process;
    const subsystem::Dispatcher trap = subsystem::trap_dispatcher_for(proc.subsystem_id);
    // Only 64-bit code: in a 32-bit segment the same bytes are not the 64-bit
    // instruction, and no subsystem offers a 32-bit ABI.
    if (trap != nullptr && context->cs == arch::kUserCodeSelector) {
        uint8_t opcode[2] = {};
        if (read_from_process_memory(proc, opcode, context->rip, sizeof(opcode)) &&
            opcode[0] == 0x0f && opcode[1] == 0x05) {
            // What the instruction itself does before entering the kernel.
            context->rip += sizeof(opcode);
            context->rcx = context->rip;
            context->r11 = context->rflags;
            // It came in by the fault door; for the lock's report it is a
            // system call, tagged like one.
            smp::reclassify_lock_hold(smp::Door::syscall);
            smp::tag_lock_hold(static_cast<uint32_t>(proc.subsystem_id), static_cast<uint32_t>(context->rax));
            bool owns_storage = false;
            if (!subsystem::runs_without_storage(proc.subsystem_id, proc, *context)) {
                if (SavedContext* parked = acquire_storage_or_park(*caller, context)) {
                    return parked;
                }
                owns_storage = true;
                storage_safe_point();
                vfs::trim_if_low();
                if (must_wait_for_queue_room(caller, proc.subsystem_id, *context)) {
                    detail::leave_unlocked_storage();
                    return park_for_queue_room(*caller, context);
                }
            } else if (try_acquire_storage_opportunistic()) {
                storage_safe_point();
                vfs::trim_if_low();
                detail::leave_unlocked_storage();
            }
            SavedContext* const dispatched = trap(context);
            if (owns_storage && block::storage_owned_here()) {
                detail::leave_unlocked_storage();
            }
            return prepare_user_return(finish_user_call(caller, dispatched));
        }
    }
    // The line the ordinary exception path prints, without CR2, which only a
    // page fault sets.
    console::printf(
        "user: exception #6 pid=%u name=%s rip=0x%llx\n",
        proc.pid,
        proc.name,
        context->rip
    );
    terminate_current_from_exception(6);
    return context;  // Not reached: the process ended and this core moved on.
}

namespace {

SavedContext* finish_user_call(Thread* caller, SavedContext* result) {
    // Its process was asked to end while it was in this syscall. If it is
    // still the thread running here, it stops now, before returning to ring
    // 3. If the syscall blocked it or gave the CPU to someone else, it no
    // longer runs anywhere, which may be what the process was waiting for.
    if (caller != nullptr && caller->state != State::unused && caller->process != nullptr &&
        caller->process->exit_requested) {
        if (caller == this_cpu().current && caller->state == State::running) {
            terminate_current(caller->process->exit_code);
        }
        process::detail::terminate_process(*caller->process, caller->process->exit_code);
        // The syscall blocked the caller and handed this core to a sibling of
        // the same process, which just ended with it (or was released with it,
        // if the parent was already waiting). Resuming it would run a dead
        // thread in user mode, and its process may be reaped from another core
        // while it is still the one on this core.
        if (this_cpu().current == nullptr || this_cpu().current->state != State::running) {
            return choose_next_context(nullptr);
        }
    }

    // An exec of a sibling asked this thread to end while it was in this
    // syscall. Running here: it exits now. Blocked or parked by the call: it
    // runs nowhere, so it ends in place and the next thread here goes on.
    if (caller != nullptr && caller->state != State::unused && caller->state != State::zombie &&
        caller->end_requested) {
        if (caller == this_cpu().current && caller->state == State::running) {
            exit_current_thread(0);
        }
        clear_wait_state(*caller);
        {
            ScopedSchedulerLock sched_guard;
            caller->state = State::zombie;
        }
        object::end_thread_object(caller->object, 0);
        process::detail::wake_waiters_for_object(&caller->object->header);
        if (caller == this_cpu().leaving) {
            process::detail::retire_active_thread(*caller, false);
        } else {
            process::detail::release_thread(*caller);
        }
    }

    // Preemptive event wakeup: if this syscall made another process runnable
    // and we are still the running caller (i.e. the syscall did not itself
    // block), hand the CPU over now so the woken waiter runs without waiting
    // for the next timer tick. Mirrors the SYS_YIELD path.
    if (this_cpu().resched_pending) {
        this_cpu().resched_pending = false;
        if (this_cpu().current != nullptr && this_cpu().current->state == State::running) {
            this_cpu().current->context = result;
            this_cpu().current->state = State::ready;
            return choose_next_context(result);
        }
    }
    return result;
}

} // namespace

static SavedContext* schedule_timer_tick(SavedContext* context) {
    process::detail::drain_retired_threads();
    if (this_cpu().current == nullptr) {
        return context;
    }

    this_cpu().current->context = context;
    // This tick was consumed by whoever was running when it arrived, before
    // anything below can replace it.
    this_cpu().current->process->cpu_ticks += 1;
    if ((context->cs & 3u) == 0u) {
        this_cpu().current->process->kernel_ticks += 1;
    }
    g_cpu_ticks_total += 1;

    // Los vencimientos se miden con el reloj monotono, no con el contador de
    // ticks: ver process::detail::now_ms(). El tick sigue siendo el que los revisa -- es el
    // latido que ya existe -- pero no es la regla con la que se miden. Y los
    // revisa uno solo, el del BSP: son del sistema, no de cada core.
    if (this_cpu().index == 0) {
        const uint64_t current_tick = process::detail::now_ms();
        object::poll_timers(current_tick, process::detail::wake_waiters_for_object);
        net::tick();
        random::tick(current_tick);
        wake_sleepers(current_tick);
        wake_wait_timeouts(current_tick);
        wake_parked_waiters(current_tick);
        wake_blocked_socket_readers(current_tick);
        // The writeback queue's clock, and its drain of last resort when no
        // core has gone idle for a while.
        block::writeback_tick(current_tick);
        // Releases and a power-off put off while storage was busy, when no
        // system call comes to run them. Also wakes a parked storage waiter if
        // an expired reserved turn left storage free.
        if (try_acquire_storage_opportunistic()) {
            storage_safe_point();
            process::detail::leave_unlocked_storage();
        } else if (!block::storage_busy()) {
            process::detail::wake_storage_waiters();
        }
        // What the IOMMU logged since the last look: faults, mostly.
        iommu::tick(current_tick);
        // Check IUD masked-interrupt deadlines (F3).
        iud::tick(current_tick);
        // Sections of views unmapped while another core shared the address
        // space, once every such core has flushed.
        vm::reclaim_deferred_views();
    }
    // The tick makes its own reschedule decision below, so any wakeups above
    // must not leak a preemptive-resched request into the next syscall return.
    // What they woke still counts: a sleeper the tick woke (audiod's 10 ms
    // sleep) runs now, on a free core if there is one, or here, rather than
    // after the rest of this core's time slice. With an AP waiting for the
    // disk and this core busy, that slice was the 20-40 ms audio gap of
    // SMP_ROADMAP.md, slice 5.2.
    const bool woke_someone = this_cpu().resched_pending && !smp::kick_free_core();
    this_cpu().resched_pending = false;

    if (this_cpu().current->process->exit_requested && (context->cs & 0x3) == 0x3) {
        terminate_current(this_cpu().current->process->exit_code);
    }
    if (this_cpu().current->end_requested && (context->cs & 0x3) == 0x3) {
        exit_current_thread(0);
    }

    if (this_cpu().current->state != State::running) {
        return choose_next_context(context);
    }

    // Never preempt a thread executing in ring 0 (for example inside an
    // smp::interrupt_window() during fork or an unlocked disk wait): switching
    // away from an active kernel stack could migrate per-CPU state or leave a
    // device command in flight on the idle thread. Only an idle core halted in
    // wait_for_interrupt() (waiting_on_device == false) yields from ring 0.
    if (smp::this_cpu().in_interrupt_window ||
        ((context->cs & 0x3) == 0 &&
         (!this_cpu().current->process->idle || smp::this_cpu().waiting_on_device))) {
        return context;
    }

    if (this_cpu().current->process->idle) {
        if (has_runnable_non_idle()) {
            this_cpu().current->state = State::ready;
            return choose_next_context(context);
        }
        return context;
    }

    if (this_cpu().current->time_slice > 1 && !woke_someone) {
        this_cpu().current->time_slice -= 1;
        return context;
    }

    this_cpu().current->state = State::ready;
    return choose_next_context(context);
}

SavedContext* handle_timer_tick(SavedContext* context) {
    return prepare_user_return(schedule_timer_tick(context));
}

SavedContext* handle_reschedule_ipi(SavedContext* context) {
    __atomic_store_n(&this_cpu().kicked, false, __ATOMIC_RELEASE);
    if (this_cpu().current == nullptr) {
        return context;
    }

    this_cpu().current->context = context;
    // Only from ring 3: in ring 0 it is asleep inside a syscall, and the end
    // of that syscall is what stops it.
    if (this_cpu().current->process->exit_requested && (context->cs & 0x3) == 0x3) {
        terminate_current(this_cpu().current->process->exit_code);
    }
    if (this_cpu().current->end_requested && (context->cs & 0x3) == 0x3) {
        exit_current_thread(0);
    }
    if (!smp::this_cpu().in_interrupt_window && this_cpu().current->process->idle &&
        !smp::this_cpu().waiting_on_device && has_runnable_non_idle()) {
        this_cpu().current->state = State::ready;
        return prepare_user_return(choose_next_context(context));
    }
    return prepare_user_return(context);
}

void notify_tty_line_ready() {
    for (Thread& thread : used_thread_slots()) {
        if (thread.state != State::blocked_read) {
            continue;
        }
        if (thread.blocked_io_fd >= kMaxFileHandles) {
            continue;
        }

        Process& proc = *thread.process;
        object::IoObject* file = object::as_io(proc.handles[thread.blocked_io_fd].object);
        if (file == nullptr || file->kind != HandleKind::tty) {
            continue;
        }

        const size_t to_copy = tty::main().pending_length < thread.blocked_read_capacity
            ? tty::main().pending_length
            : static_cast<size_t>(thread.blocked_read_capacity);
        if (!write_to_process_memory(proc, thread.blocked_read_buffer, tty::main().pending_line, to_copy)) {
            complete_blocked_read(thread, negative_error(SX_EINVAL));
        } else {
            memset(tty::main().pending_line, 0, sizeof(tty::main().pending_line));
            tty::main().pending_length = 0;
            tty::main().line_ready = false;
            complete_blocked_read(thread, static_cast<int>(to_copy));
        }
        break;
    }
}

} // namespace process
