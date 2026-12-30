#pragma once

#include <stdint.h>

#include "arch/cpu.hpp"
#include "boot/boot_info.hpp"

/* The application processors and the state of each core.
 *
 * Phase 0 of docs/roadmaps/open/SMP_ROADMAP.md: the APs start, identify themselves and
 * stay parked in a hlt loop, and an IPI ping checks that the ICR delivers.
 *
 * Phase 1: each core has its own TSS and its own smp::Cpu entry, indexed by
 * that TSS's selector (arch::cpu_index()). The running process, the idle one
 * and the reschedule request live there instead of in globals.
 *
 * Phase 2: every core runs processes, one at a time inside the kernel. The
 * big kernel lock (see below) is what turned the non-preemptible single-core
 * kernel into a correct multi-core one. It is still the default lock for
 * unconverted paths; phase 5 (docs/roadmaps/open/SMP_ROADMAP.md) has moved a
 * first set of system calls and device waits onto finer locks.
 */
namespace smp {

constexpr uint32_t kMaxCpus = arch::kMaxCpus;

struct Cpu {
    uint32_t index;
    uint32_t lapic_id;
    // The thread running on this core. Null while the core does not schedule.
    process::Thread* current;
    // What to fall back to when nothing is ready. One per scheduling core,
    // and of that core only: it never migrates. It is the thread of a process
    // like any other (a yield loop in ring 3) for the same reason as on the
    // BSP: the scheduler cannot return to anything but a SavedContext.
    process::Thread* idle;
    // A thread that ended on this core while its process lives on. It cannot
    // free its own kernel stack, which is the one in use until the scheduler
    // switches away; the next pass through the scheduler here frees it.
    process::Thread* retired;
    // The outgoing thread whose kernel stack this core is still executing on
    // after choose_next_context() switched `current` to the next thread.
    // savanxp_kernel_leave() clears `leaving->on_cpu` once %rsp has switched
    // onto the incoming thread's stack.
    process::Thread* leaving;
    // Una syscall de este core desperto a otro proceso: la vuelta de esa
    // syscall tiene que entregarle la CPU ya, en vez de esperar al proximo tick.
    bool resched_pending;
    // Ya se le mando un IPI de replanificar y todavia no paso por el scheduler.
    // Evita repetirlo mientras el primero esta en vuelo.
    bool kicked;
    // In smp::run_without_kernel_lock(): the core waits for a device with
    // interrupts off and takes up no thread until that ends, whether its
    // idle is current (a writeback step) or a system call's thread (a read).
    // Written by the core itself.
    bool waiting_on_device;
    // True while this core is inside smp::interrupt_window(): a nested timer
    // or device IRQ returns to this same kernel stack, so storage ownership is
    // expected to remain held across savanxp_kernel_leave().
    bool in_interrupt_window;
    // 1 while this core runs kernel code that may touch kernel memory an
    // unmap can take away; 0 while it is outside: in ring 3, asleep in
    // wait_for_interrupt(), spinning for the kernel lock, or waiting for a
    // device in run_without_kernel_lock(). Written by the core itself, read
    // by a core that unmaps kernel pages (vm::wait_for_kernel_tlb), always
    // with atomics. See enter_kernel().
    uint32_t in_kernel;
};

// Una entrada por core posible, indexada por cpu_index(). Estatica y en cero
// desde el arranque, asi que this_cpu() ya es valida en el BSP antes de
// initialize(): el boot no tiene que ordenarse alrededor de SMP.
extern Cpu g_cpu_state[kMaxCpus];

// El estado del core que ejecuta esto. No guardar la referencia mas alla de una
// entrada al kernel: un proceso puede volver a entrar por otro core.
inline Cpu& this_cpu() {
    return g_cpu_state[arch::cpu_index()];
}

// Cores que el bootloader reporto, BSP incluido. 1 si no hubo informacion de MP.
uint32_t cpu_count();

// Cores que respondieron al arranque, BSP incluido. Siempre >= 1.
uint32_t online_count();

uint32_t bsp_lapic_id();

// LAPIC id del core de indice denso `index` (el de cpu_index()). 0 si el indice
// se va de rango o si ese core no arranco.
uint32_t lapic_id_of(uint32_t index);

// How many online APs map memory differently from the calling core: another
// IA32_PAT or other MTRRs (FB2, docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md).
// Each AP records its registers as it starts; `checked` is how many were
// compared. Called on the BSP after initialize.
uint32_t memory_type_mismatches(uint32_t& checked);

// Arranca los APs, les asigna indice y TSS propio, y los deja estacionados.
// false si el bootloader no reporto informacion de MP o si ningun AP respondio;
// en los dos casos el sistema sigue andando normalmente sobre el BSP.
bool initialize(const boot::BootInfo& boot_info);

// Manda un ping a cada AP en linea y espera el acuse. Es lo que comprueba que el
// ICR entrega de verdad, que es el prerrequisito del reschedule y del shootdown
// de TLB. true tambien cuando no hay APs: no hay nada que probar.
bool selftest_ipi();

// Comprueba en un AP que la TLB perezosa del kernel funciona (vm::sync_kernel_tlb):
// el AP lee una pagina del kernel, el BSP la apunta a otra pagina fisica en la
// misma direccion, y el AP la vuelve a leer sin sincronizar y sincronizando. La
// segunda lectura tiene que ver la pagina nueva. true tambien sin APs.
bool selftest_tlb();

/* --- planificar en todos los cores ------------------------------------------
 *
 * El BSP arranca el scheduler en process::start_init(). Ahi pregunta que cores
 * pueden planificar, les crea un idle a cada uno y recien entonces los suelta
 * con start_scheduling(). Un AP que no planifica sigue estacionado como en la
 * fase 0: no molesta, no cuenta como en linea y no tiene idle.
 */

// Este core (por indice denso) puede correr procesos: el BSP siempre, y un AP
// si respondio al arranque, el ping IPI llego y hay timer del APIC local para
// preemptarlo. Es la pregunta que hace start_init() para decidir a quien
// crearle un idle.
bool may_schedule(uint32_t index);

// Este core corre procesos: podia (may_schedule) y tiene idle. Hasta
// start_scheduling(), solo el BSP.
bool can_schedule(uint32_t index);

// Cores que corren procesos, BSP incluido. Es el numero de idles que hay.
uint32_t scheduling_count();

// Suelta a los APs estacionados hacia el scheduler. Lo llama el BSP con el lock
// del kernel tomado y los idles ya creados: cada AP lo espera antes de entrar.
void start_scheduling();

// Asks core `index` to enter the kernel now instead of at its next tick.
// terminate_process() uses it so the core of a process killed from another
// one ends it right away, and the user TLB shootdown so a core sharing an
// address space flushes (vm::sync_user_tlb, on taking the lock). Does nothing
// if the core already has a request in flight or is this core.
void kick(uint32_t index);

/* --- stopping the machine ---------------------------------------------------
 *
 * A panic, or an exception in ring 0, ends the system: the core that hit it
 * reports and halts. The others must halt too, or they keep running against
 * the state that just proved broken -- or spin forever for the kernel lock
 * the stopped core still holds, with nothing on screen saying why. They are
 * stopped with an NMI, which arrives even with IF=0.
 */

// Claims the stop and halts every other core. Returns how many of them
// acknowledged; `targets` gets how many were sent the NMI. If another core
// already claimed the stop (two cores failing at once), this one does not
// return: it halts silently and leaves the report to the first.
uint32_t stop_other_cores(uint32_t& targets);

// The line that says whether the other cores stopped, after the panic
// message: "smp: other cores stopped (n/n)", or "smp: other cores NOT
// stopped (k/n)" when some did not acknowledge. panic-smoke waits for it.
void report_stop(uint32_t stopped, uint32_t targets);

// A stop is in progress. The NMI handler asks this to tell a stop request
// from any other NMI.
bool stopping();

// Acknowledges the stop and halts this core for good. For the NMI handler.
[[noreturn]] void park_stopped_core();

/* --- the big kernel lock ----------------------------------------------------
 *
 * The default lock for kernel state. The timer, external IRQ, ring 3
 * exception and reschedule IPI entries take it at the door. The syscall entry
 * only calls enter_kernel(): handle_syscall() takes the lock for every call
 * that phase 5 has not converted to the finer locks described in
 * docs/roadmaps/open/SMP_ROADMAP.md. It is released at the exit, after the
 * stack switch: releasing it earlier would let another core resume the
 * outgoing process on the stack this core is still using. It is also released
 * around waits (wait_for_interrupt, run_without_kernel_lock).
 *
 * The ping vector (and any IPI that touches no kernel state) does NOT take it:
 * the BSP sends it during boot, while already running kernel code, and waits
 * for the acknowledgement.
 *
 * Boot code in kernel_main runs WITHOUT the lock: the APs are parked and
 * there is nobody to compete with. That is why the helpers below ask whether
 * this core holds the lock instead of assuming it.
 */
// Where the lock was taken, for its contention counters. The stubs in
// context.S pass syscall, timer and reschedule by number: keep the values.
enum class Door : uint32_t {
    syscall = 0,
    timer = 1,
    reschedule = 2,
    device_irq = 3,
    exception = 4,  // a fault from ring 3
    wake = 5,       // taken again after wait_for_interrupt()
    other = 6,      // the scheduler's start on each core
    count = 7,
};

void lock_kernel(Door door = Door::other);
void unlock_kernel();
bool kernel_locked_here();

/* --- entering and leaving the kernel (SMP slice 5.4) -------------------------
 *
 * Every door calls enter_kernel() before it takes the lock and leave_kernel()
 * after it releases it: the stubs in context.S, dispatch_external_vector()
 * for device vectors and handle_exception() for faults from ring 3. Entering
 * marks this core inside (Cpu::in_kernel) and brings its TLB up to date with
 * the kernel pages and the user pages other cores unmapped
 * (vm::sync_kernel_tlb, vm::sync_user_tlb); leaving marks it outside.
 *
 * That is what lets kernel code run without the kernel lock and still touch
 * memory an unmap can take away: an unmap of kernel pages waits until every
 * other core is outside or synced since (vm::wait_for_kernel_tlb). The wait
 * is bounded because an entry runs to completion with interrupts off. Every
 * place where a core waits counts as outside, so nobody waits on a core that
 * waits for the unmapper: spinning for the kernel lock (lock_kernel takes
 * the core out while it spins and syncs it again once it holds the lock),
 * asleep in wait_for_interrupt(), or waiting for a device in
 * run_without_kernel_lock(). None of those touches unmappable memory, and
 * each syncs when the lock is taken again.
 */
void enter_kernel();
void leave_kernel();
// Core `index` is inside the kernel (Cpu::in_kernel), read with acquire.
bool inside_kernel(uint32_t index);

// Prints the kernel lock's contention since the previous call, in the lines
// that start with `smp-stats:`, and starts a new window. The finer locks
// print their own lines after those. The BSP's tick calls it next to
// `timer-stats:`, with the lock held. Silent on one core. What it measures,
// and how to read it: docs/roadmaps/open/SMP_ROADMAP.md, phase 4.
void report_lock_stats();
// Counts a system call dispatched through the unlocked fast path. The call
// may still take the kernel lock briefly for a subsystem recheck or to finish
// a stopping or user-resume path; this is not a strict "never acquired" count.
void note_unlocked_syscall();
// Counts a device interrupt vector dispatched without taking the big kernel
// lock (slice 5.7b).
void note_unlocked_irq();

// Names what the current holder is doing, for the longest hold in the report:
// handle_syscall() and handle_invalid_opcode() tag each system call with its
// subsystem and number.
void tag_lock_hold(uint32_t subsystem, uint32_t number);

// Counts the current hold against `door` instead of the one it came in by,
// with its wait. A Linux system call enters through the invalid-opcode trap,
// the fault door; once the kernel knows it is a call, it is one.
void reclassify_lock_hold(Door door);

// Esperar la proxima interrupcion desde adentro del kernel: suelta el lock si
// este core lo tiene, `sti; hlt`, `cli`, y lo vuelve a tomar. Vuelve siempre con
// IF=0. Es el reemplazo de cualquier `sti; hlt` en el kernel: dormir con el lock
// tomado deja a todos los demas cores girando hasta la proxima interrupcion.
//
// Un proceso que se duerme aca puede ser desalojado por el tick con su contexto
// en ring 0. Ese contexto solo se retoma en este mismo core (ver
// runnable_here() en process.cpp): el codigo del kernel en la mitad de una
// syscall no esta preparado para despertarse en otro.
void wait_for_interrupt();

// Runs `work` with the kernel lock released and interrupts still off, then
// takes the lock again: for a wait on a device that nothing else on this core
// needs to end (block reads and writeback steps, serial batches). With
// interrupts off nothing else runs on this core meanwhile, so neither an
// interrupt handler nor another
// thread here can wait for the lock while a core holding it waits for `work`.
// What `work` prints is held back until the lock is taken again
// (console::begin_deferred_output). `work` must touch only state no other
// core reaches while it runs, and no kernel memory that can be unmapped.
void run_without_kernel_lock(void (*work)(void*), void* context);
// This core holds the lock for a system call (handle_syscall, or a Linux
// call once handle_invalid_opcode knew it for one), not for a tick, an
// interrupt or a wakeup.
bool lock_held_for_system_call();
// run_without_kernel_lock() inside a system call: the hold taken again goes
// on counting against the call and its name in smp-stats.
void run_system_call_without_kernel_lock(void (*work)(void*), void* context);
// run_without_kernel_lock() for port I/O that prints nothing (the serial
// port's writes, console::serial_tick): the core's output is not deferred,
// because another core may be deferring its own while it waits for the disk
// and there is one deferral buffer, and the hold taken again keeps the door
// and the name of the one released. `work` must not write to the console.
void run_quietly_without_kernel_lock(void (*work)(void*), void* context);
// Runs long BKL-free work (`fork`'s page copy, slice 5.8) inside a system
// call: drops the big kernel lock while keeping in_kernel=1 across IF=0
// batches, and lets `work` open brief interrupt windows via interrupt_window()
// with zero spinlocks held. Reacquires the big kernel lock on return and
// preserves the caller's door and syscall tag. Caller must not own storage.
void run_interruptible_without_kernel_lock(void (*work)(void*), void* context);
// Opens a brief interrupt/preemption window during BKL-free work: panics if
// any spinlock is held, leaves the kernel for phase 3's TLB rule, enables
// interrupts past the `sti` shadow so pending timers/IRQs/IPIs can run,
// disables interrupts again, and re-enters the kernel (syncing TLBs).
void interrupt_window();

// Another scheduling core is in its idle and free to take up a thread now
// (not waiting for a device); it is sent a reschedule IPI so it does so at
// once. False when every other core is busy.
bool kick_free_core();

} // namespace smp
