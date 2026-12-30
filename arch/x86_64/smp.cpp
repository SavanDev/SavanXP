#include "kernel/smp.hpp"

#include "abi/savanxp_native_abi.h"
#include "arch/cpu.hpp"
#include "kernel/audio_device.hpp"
#include "kernel/block.hpp"
#include "kernel/console.hpp"
#include "kernel/display.hpp"
#include "kernel/input.hpp"
#include "kernel/ioapic.hpp"
#include "kernel/memory_type.hpp"
#include "kernel/net.hpp"
#include "kernel/object.hpp"
#include "kernel/panic.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/subsystem.hpp"
#include "kernel/timer.hpp"
#include "kernel/vmm.hpp"

namespace smp {

Cpu g_cpu_state[kMaxCpus] = {};

} // namespace smp

namespace {

// Cuanto se espera a que un AP se reporte, y cuanto a que llegue un ping. Son
// vueltas de spin, no tiempo: esto corre con las interrupciones apagadas y sin
// timer, asi que no hay reloj del que colgarse. El orden de magnitud alcanza
// para el peor caso razonable (TCG) sin colgar el boot si un core no arranca.
constexpr uint64_t kStartupSpinLimit = 200000000ull;
constexpr uint64_t kPingSpinLimit = 100000000ull;

// kernel_index de un core que no se arranca (no entra en kMaxCpus).
constexpr uint32_t kNoIndex = 0xffffffffu;

// Un core tal como lo reporto el bootloader, en su orden. No confundir con
// smp::Cpu: esto es la libreta del arranque, en el orden de Limine; el estado de
// cada core se indexa por cpu_index(), que es otro orden.
struct BootSlot {
    uint32_t processor_id;
    uint32_t lapic_id;
    volatile uint64_t* start_slot;
    // Indice denso que le toca (0 = BSP), o kNoIndex si no se arranca.
    uint32_t kernel_index;
    // Lo que leyo `str` el propio AP despues de cargar su TSS. El BSP lo compara
    // con el esperado: es la prueba de que cpu_index() identifica bien al core.
    volatile uint16_t loaded_selector;
    // Escrita por el AP cuando ya acepta interrupciones; leida por el BSP.
    volatile uint32_t online;
    // memory_type::fingerprint of the AP's IA32_PAT and MTRRs, written before
    // `online`: whether it maps memory as the BSP does (FB2).
    uint64_t memory_type_fingerprint;
};

BootSlot g_slots[smp::kMaxCpus] = {};
uint32_t g_slot_count = 0;
uint64_t g_reported_cpu_count = 1;
uint32_t g_bsp_lapic_id = 0;
uint32_t g_online = 1;
bool g_ready = false;

// Pings recibidos entre todos los APs. Solo la comprueba el autotest de arranque.
volatile uint64_t g_ping_count = 0;
bool g_ipi_ok = false;

// The big kernel lock. See smp.hpp.
constinit sync::SpinLock g_kernel_lock{lock_rank::Rank::kernel};

// The kernel lock's contention counters, per door (smp::Door). Every field is
// written only by the core holding the lock, so the lock itself protects them.
// In TSC cycles; report_lock_stats() turns them into time.
struct DoorStats {
    uint64_t acquisitions;
    uint64_t contended;
    uint64_t wait_cycles;
    uint64_t wait_max;
    uint64_t hold_cycles;
    uint64_t hold_max;
};

constexpr uint32_t kDoorCount = static_cast<uint32_t>(smp::Door::count);
constexpr const char* kDoorNames[kDoorCount] = {
    "syscall", "timer", "resched", "irq", "fault", "wake", "other",
};

DoorStats g_door_stats[kDoorCount] = {};
// The current holder's door and when it took the lock.
uint32_t g_hold_door = 0;
uint64_t g_hold_start = 0;
// What the current holder waited for the lock, 0 when it did not.
uint64_t g_hold_wait = 0;
// What the holder tagged itself with (tag_lock_hold), and the same for the
// longest hold of the window. kNoTag when it did not say.
constexpr uint32_t kNoTag = 0xffffffffu;
uint32_t g_hold_tag = kNoTag;
uint32_t g_hold_max_tag = kNoTag;
uint64_t g_stats_window_start = 0;

// Time held per tagged syscall, so the report can name who holds the lock the
// most in total and not only the one longest hold. Indexed by subsystem and
// by the low bits of the syscall number: POSIX numbers are small and native
// ones are 0x1000 plus a small one, so neither collides with itself.
struct TagStats {
    uint64_t holds;
    uint64_t hold_cycles;
    uint64_t hold_max;
};

// One row per subsystem, named below. Linux numbers reach about 470, so the
// slots cover 512 of them; POSIX numbers and native ones (0x1000 plus a
// small one) fit as well.
constexpr uint32_t kTagSubsystems = static_cast<uint32_t>(subsystem::Id::count);
constexpr const char* kTagSubsystemNames[kTagSubsystems] = {"posix", "native", "linux"};
static_assert(static_cast<uint32_t>(subsystem::Id::posix) == 0 &&
              static_cast<uint32_t>(subsystem::Id::native) == 1 &&
              static_cast<uint32_t>(subsystem::Id::linux) == 2 && kTagSubsystems == 3,
              "kTagSubsystemNames names every subsystem, in Id order");
constexpr uint32_t kTagSlots = 512;
constexpr uint32_t kTopHolders = 4;
TagStats g_tag_stats[kTagSubsystems][kTagSlots] = {};
// How long the previous report path took, from the tick's lock acquisition to
// the end of printing: the next report calls it `report=`.
uint64_t g_report_cycles = 0;
// Syscalls dispatched through the unlocked fast path in the current window.
// Some still take the kernel lock briefly for a subsystem recheck or to finish
// a stopping or user-resume path, so this is not a strict "never acquired"
// count.
uint64_t g_unlocked_syscalls = 0;
uint64_t g_unlocked_irqs = 0;

// Que cores planifican, por indice denso. El BSP siempre.
bool g_can_schedule[smp::kMaxCpus] = {true};
uint32_t g_scheduling_count = 1;

// La senal para que los APs estacionados entren al scheduler. La escribe el BSP
// una sola vez, con los idles ya creados.
volatile uint32_t g_scheduling_started = 0;

// Sonda del autotest de TLB: si hay una direccion cargada, el AP que recibe el
// ping lee un byte de ahi, opcionalmente despues de ponerse al dia con la TLB
// del kernel. Solo corre durante el arranque, con el BSP esperando el acuse y
// sin nadie mas en el kernel: por eso puede tocar memoria del kernel sin lock.
volatile uint64_t g_probe_address = 0;
volatile uint32_t g_probe_sync = 0;
volatile uint32_t g_probe_value = 0;
// The TLB wait's probe (selftest_tlb): with g_probe_enter set, the AP that
// takes the ping enters the kernel as a door does (smp::enter_kernel), says
// so in g_probe_inside, and stays inside until g_probe_leave is set.
volatile uint32_t g_probe_enter = 0;
volatile uint32_t g_probe_inside = 0;
volatile uint32_t g_probe_leave = 0;

// Fatal stop (smp::stop_other_cores). The claimant's index plus one, so 0
// means no stop; and how many other cores have acknowledged it.
uint32_t g_stop_owner = 0;
uint32_t g_stop_acks = 0;

void ping_handler() {
    if (__atomic_load_n(&g_probe_enter, __ATOMIC_ACQUIRE) != 0) {
        smp::enter_kernel();
        __atomic_store_n(&g_probe_inside, 1u, __ATOMIC_RELEASE);
        for (uint64_t spin = 0; spin < kPingSpinLimit; ++spin) {
            if (__atomic_load_n(&g_probe_leave, __ATOMIC_ACQUIRE) != 0) {
                break;
            }
            asm volatile("pause");
        }
        smp::leave_kernel();
    }
    const uint64_t address = __atomic_load_n(&g_probe_address, __ATOMIC_ACQUIRE);
    if (address != 0) {
        if (__atomic_load_n(&g_probe_sync, __ATOMIC_ACQUIRE) != 0) {
            vm::sync_kernel_tlb();
        }
        __atomic_store_n(
            &g_probe_value,
            static_cast<uint32_t>(*reinterpret_cast<const uint8_t*>(address)),
            __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&g_ping_count, 1ull, __ATOMIC_ACQ_REL);
}

// Un ping a un AP con la sonda cargada, esperando el acuse. -1 si no llego.
int probe_on(uint32_t lapic_id, uint64_t address, bool sync) {
    __atomic_store_n(&g_probe_sync, sync ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_probe_address, address, __ATOMIC_RELEASE);
    const uint64_t before = __atomic_load_n(&g_ping_count, __ATOMIC_ACQUIRE);
    int result = -1;
    if (arch::send_ipi(lapic_id, arch::kIpiPingVector)) {
        for (uint64_t spin = 0; spin < kPingSpinLimit; ++spin) {
            if (__atomic_load_n(&g_ping_count, __ATOMIC_ACQUIRE) > before) {
                result = static_cast<int>(__atomic_load_n(&g_probe_value, __ATOMIC_ACQUIRE));
                break;
            }
            asm volatile("pause");
        }
    }
    __atomic_store_n(&g_probe_address, 0ull, __ATOMIC_RELEASE);
    return result;
}

void spin_hint() {
    asm volatile("pause");
}

// The wait of vm::wait_for_kernel_tlb, on an AP held inside the kernel by the
// ping (g_probe_enter). Inside and synced to the current generation it is not
// behind; it would be behind the next unmap; once it leaves, it is behind
// nothing. The predicate is asked without unmapping: an unmap would wait for
// the AP, which waits for this core. Prints "smp: TLB wait ok" or FAILED.
bool selftest_tlb_wait(uint32_t lapic_id, uint32_t ap_index) {
    __atomic_store_n(&g_probe_inside, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_probe_leave, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_probe_enter, 1u, __ATOMIC_RELEASE);
    const uint64_t before = __atomic_load_n(&g_ping_count, __ATOMIC_ACQUIRE);
    bool inside = false;
    if (arch::send_ipi(lapic_id, arch::kIpiPingVector)) {
        for (uint64_t spin = 0; spin < kPingSpinLimit; ++spin) {
            if (__atomic_load_n(&g_probe_inside, __ATOMIC_ACQUIRE) != 0) {
                inside = true;
                break;
            }
            spin_hint();
        }
    }
    const uint64_t generation = vm::kernel_tlb_generation();
    const bool synced = inside && !vm::kernel_tlb_behind(ap_index, generation);
    const bool behind = inside && vm::kernel_tlb_behind(ap_index, generation + 1);
    __atomic_store_n(&g_probe_leave, 1u, __ATOMIC_RELEASE);
    bool acknowledged = false;
    for (uint64_t spin = 0; spin < kPingSpinLimit; ++spin) {
        if (__atomic_load_n(&g_ping_count, __ATOMIC_ACQUIRE) > before) {
            acknowledged = true;
            break;
        }
        spin_hint();
    }
    __atomic_store_n(&g_probe_enter, 0u, __ATOMIC_RELEASE);
    const bool left = acknowledged && !vm::kernel_tlb_behind(ap_index, generation + 1);
    const bool ok = synced && behind && left;
    console::printf(
        "smp: TLB wait %s (inside %s, behind the next unmap %s, outside after %s)\n",
        ok ? "ok" : "FAILED",
        synced ? "synced" : "NOT synced",
        behind ? "yes" : "NO",
        left ? "yes" : "NO");
    return ok;
}

uint16_t expected_selector(uint32_t kernel_index) {
    return static_cast<uint16_t>(
        arch::kTssSelectorBase + kernel_index * arch::kTssDescriptorSize);
}

[[noreturn]] void park() {
    for (;;) {
        arch::halt_once();
    }
}

} // namespace

// Punto de entrada de cada AP. Lo llama el bootloader con la struct del core en
// RDI, que no se usa: el core se identifica leyendo su propio APIC local.
//
// Todo lo que corre aca tiene que ser seguro sin ningun lock, porque todavia no
// hay ninguno. En particular NO se puede imprimir: la consola es estado global
// compartido. El AP solo toca registros de su propio core, su BootSlot y
// atomicos. Su smp::Cpu ya la dejo lista el BSP antes de lanzarlo.
extern "C" void savanxp_ap_entry(void*) {
    arch::ap_initialize_cpu();
    arch::ap_initialize_local_apic();

    const uint32_t lapic_id = arch::local_apic_id();

    BootSlot* slot = nullptr;
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        if (g_slots[index].lapic_id == lapic_id) {
            slot = &g_slots[index];
            break;
        }
    }

    // Sin su entrada no sabe que TSS le toca, y cargar uno ajeno le pisaria el
    // rsp0 a otro core. Se queda dormido, con las interrupciones apagadas y sin
    // reportarse: el BSP lo cuenta como que no respondio.
    if (slot == nullptr || slot->kernel_index == kNoIndex) {
        park();
    }

    memory_type::Registers memory_types;
    arch::read_memory_type_registers(memory_types);
    slot->memory_type_fingerprint = memory_type::fingerprint(memory_types);

    arch::load_task_register(slot->kernel_index);
    // TR leido de verdad y no cpu_index(): aquel asm el compilador lo puede
    // adelantar por encima del `ltr`, y esto es justo lo que el BSP verifica.
    slot->loaded_selector = arch::read_task_register();

    // Habilitar antes de reportarse, para que "online" signifique tambien "ya
    // acepta IPIs". Mientras esta estacionado, el unico vector que puede
    // llegarle es un IPI: los GSI del IOAPIC estan ruteados al BSP y su timer
    // local todavia no arranco.
    arch::enable_interrupts();
    __atomic_store_n(&slot->online, 1u, __ATOMIC_RELEASE);

    // Estacionado hasta que el BSP arranque el scheduler. `cli` antes de mirar
    // y `sti; hlt` juntos: si la senal y su IPI llegan entre la lectura y el
    // hlt, el IPI queda pendiente y despierta al hlt en vez de perderse. Un AP
    // no tiene timer que lo despierte despues.
    for (;;) {
        arch::disable_interrupts();
        if (__atomic_load_n(&g_scheduling_started, __ATOMIC_ACQUIRE) != 0) {
            break;
        }
        arch::enable_interrupts_and_halt();
    }

    // Un AP que no planifica (sin idle, sin timer o sin IPIs) sigue dormido.
    if (!smp::can_schedule(slot->kernel_index)) {
        arch::enable_interrupts();
        park();
    }

    smp::lock_kernel();
    if (!timer::start_on_secondary()) {
        // El BSP ya comprobo el backend antes de crearle el idle; si igual no
        // arranca, este core no puede preemptar a nadie.
        panic("smp: an AP's local timer did not start");
    }
    process::run_secondary_core();
}

extern "C" void savanxp_syscall_enter() {
    smp::enter_kernel();
}

extern "C" void savanxp_kernel_enter(uint32_t door) {
    smp::enter_kernel();
    smp::lock_kernel(door < kDoorCount ? static_cast<smp::Door>(door) : smp::Door::other);
}

extern "C" void savanxp_kernel_leave() {
    process::finish_context_switch();
    if (smp::kernel_locked_here()) {
        smp::unlock_kernel();
    }
    smp::leave_kernel();
}

extern "C" process::SavedContext* savanxp_handle_reschedule_ipi(process::SavedContext* context) {
    arch::acknowledge_local_apic_interrupt();
    return process::handle_reschedule_ipi(context);
}

namespace smp {

uint32_t cpu_count() {
    return static_cast<uint32_t>(g_reported_cpu_count);
}

uint32_t online_count() {
    return g_online;
}

uint32_t bsp_lapic_id() {
    return g_bsp_lapic_id;
}

uint32_t lapic_id_of(uint32_t index) {
    return index < kMaxCpus ? g_cpu_state[index].lapic_id : 0;
}

uint32_t memory_type_mismatches(uint32_t& checked) {
    memory_type::Registers registers;
    arch::read_memory_type_registers(registers);
    const uint64_t own = memory_type::fingerprint(registers);
    checked = 0;
    uint32_t differ = 0;
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        const BootSlot& slot = g_slots[index];
        // The BSP has no start slot, and is the core this compares against.
        if (slot.start_slot == nullptr || __atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        ++checked;
        if (slot.memory_type_fingerprint != own) {
            ++differ;
        }
    }
    return differ;
}

bool initialize(const boot::BootInfo& boot_info) {
    if (g_ready) {
        return g_online > 1;
    }
    g_ready = true;

    // El BSP es el core 0 haya o no informacion de MP: cargo el TSS 0 en
    // initialize_cpu(), asi que this_cpu() ya lo resolvia desde entonces.
    g_cpu_state[0].index = 0;
    g_cpu_state[0].lapic_id = arch::local_apic_id();
    if (arch::read_task_register() != expected_selector(0)) {
        console::printf("smp: the BSP does not have TSS 0 loaded\n");
    }

    const boot::SmpInfo& info = boot_info.smp;
    if (!info.available || info.cpus == nullptr || info.cpu_entries == 0) {
        console::printf("smp: the bootloader reported no MP, single core\n");
        return false;
    }

    g_reported_cpu_count = info.cpu_count;
    g_bsp_lapic_id = info.bsp_lapic_id;
    g_slot_count = static_cast<uint32_t>(
        info.cpu_entries < kMaxCpus ? info.cpu_entries : kMaxCpus);

    // Indices densos: el BSP es el 0 y los APs siguen en el orden en que los
    // reporto el bootloader. El que no entra en kMaxCpus se reporta y no arranca.
    uint32_t next_index = 1;
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        BootSlot& slot = g_slots[index];
        slot.processor_id = info.cpus[index].processor_id;
        slot.lapic_id = info.cpus[index].lapic_id;
        slot.start_slot = info.cpus[index].start_slot;
        slot.loaded_selector = 0;

        if (slot.start_slot == nullptr) {
            slot.kernel_index = 0; // el BSP
            slot.online = 1;
            continue;
        }

        slot.online = 0;
        if (next_index >= kMaxCpus) {
            slot.kernel_index = kNoIndex;
            continue;
        }
        slot.kernel_index = next_index++;
        g_cpu_state[slot.kernel_index].index = slot.kernel_index;
        g_cpu_state[slot.kernel_index].lapic_id = slot.lapic_id;
    }

    // Las dos tablas tienen que estar enteras antes de que arranque el primer
    // AP: en cuanto se escribe una casilla, ese core ya las esta leyendo.
    __atomic_thread_fence(__ATOMIC_RELEASE);

    uint32_t launched = 0;
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        BootSlot& slot = g_slots[index];
        if (slot.start_slot == nullptr || slot.kernel_index == kNoIndex) {
            continue;
        }
        __atomic_store_n(
            slot.start_slot,
            reinterpret_cast<uint64_t>(&savanxp_ap_entry),
            __ATOMIC_RELEASE);
        ++launched;
    }

    // Esperar a que se reporten. Un core que no contesta no cuelga el boot: se
    // lo deja afuera y se sigue con los que hay.
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        BootSlot& slot = g_slots[index];
        if (slot.start_slot == nullptr || slot.kernel_index == kNoIndex) {
            continue;
        }
        for (uint64_t spin = 0; spin < kStartupSpinLimit; ++spin) {
            if (__atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) != 0) {
                break;
            }
            spin_hint();
        }
    }

    g_online = 0;
    uint32_t aps_online = 0;
    uint32_t tss_verified = 0;
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        BootSlot& slot = g_slots[index];
        if (__atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        ++g_online;
        if (slot.start_slot == nullptr) {
            continue; // el BSP, ya verificado arriba
        }
        ++aps_online;
        if (slot.loaded_selector == expected_selector(slot.kernel_index)) {
            ++tss_verified;
        }
    }

    console::printf(
        "smp: %u cores reported, %u online (bsp lapic %u, %s)\n",
        static_cast<unsigned>(g_reported_cpu_count),
        static_cast<unsigned>(g_online),
        static_cast<unsigned>(g_bsp_lapic_id),
        info.x2apic ? "x2APIC" : "xAPIC");

    // Estrictamente menor, no distinto: contar hacia abajo desde un g_online
    // inesperadamente alto daria la vuelta y reportaria un numero absurdo.
    if (g_online < launched + 1) {
        console::printf(
            "smp: %u of %u APs did not respond\n",
            static_cast<unsigned>(launched + 1 - g_online),
            static_cast<unsigned>(launched));
    }

    if (aps_online != 0) {
        if (tss_verified == aps_online) {
            console::printf(
                "smp: own TSS on %u/%u APs ok\n",
                static_cast<unsigned>(tss_verified),
                static_cast<unsigned>(aps_online));
        } else {
            console::printf(
                "smp: own TSS on %u/%u APs -- cpu_index() does not identify the core\n",
                static_cast<unsigned>(tss_verified),
                static_cast<unsigned>(aps_online));
        }
    }

    return g_online > 1;
}

bool selftest_ipi() {
    if (g_online <= 1) {
        return true; // nada que probar
    }

    if (!arch::register_interrupt_handler(
            arch::kIpiPingVector,
            ping_handler,
            arch::InterruptEoi::local_apic)) {
        console::printf("smp: could not register the ping vector\n");
        return false;
    }

    uint32_t expected = 0;
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        BootSlot& slot = g_slots[index];
        if (slot.start_slot == nullptr ||
            __atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        if (!arch::send_ipi(slot.lapic_id, arch::kIpiPingVector)) {
            console::printf(
                "smp: IPI to lapic %u failed\n",
                static_cast<unsigned>(slot.lapic_id));
            continue;
        }
        ++expected;
    }

    for (uint64_t spin = 0; spin < kPingSpinLimit; ++spin) {
        if (__atomic_load_n(&g_ping_count, __ATOMIC_ACQUIRE) >= expected) {
            break;
        }
        spin_hint();
    }

    const uint64_t received = __atomic_load_n(&g_ping_count, __ATOMIC_ACQUIRE);
    if (received < expected) {
        console::printf(
            "smp: ping IPI %u/%u -- the ICR does not deliver\n",
            static_cast<unsigned>(received),
            static_cast<unsigned>(expected));
        return false;
    }

    console::printf(
        "smp: ping IPI %u/%u ok\n",
        static_cast<unsigned>(received),
        static_cast<unsigned>(expected));
    g_ipi_ok = true;
    return true;
}

bool selftest_tlb() {
    if (!g_ipi_ok) {
        return true; // sin APs, o sin IPIs: no hay otro core con TLB propia
    }

    uint32_t lapic_id = 0;
    uint32_t ap_index = kNoIndex;
    bool found = false;
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        const BootSlot& slot = g_slots[index];
        if (slot.start_slot != nullptr && __atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) != 0) {
            lapic_id = slot.lapic_id;
            ap_index = slot.kernel_index;
            found = true;
            break;
        }
    }
    if (!found) {
        return true;
    }

    constexpr uint8_t kOldMarker = 0xa1;
    constexpr uint8_t kNewMarker = 0xb2;
    memory::PageAllocation old_page = {};
    memory::PageAllocation new_page = {};
    if (!memory::allocate_page(old_page) || !memory::allocate_page(new_page)) {
        console::printf("smp: TLB selftest out of memory\n");
        if (old_page.physical_address != 0) {
            (void)memory::free_allocation(old_page);
        }
        return false;
    }
    *static_cast<uint8_t*>(old_page.virtual_address) = kOldMarker;
    *static_cast<uint8_t*>(new_page.virtual_address) = kNewMarker;

    const uint64_t physical = old_page.physical_address;
    void* window = nullptr;
    bool ok = false;
    if (vm::map_kernel_pages(&physical, 1, vm::kPageWrite, &window)) {
        const uint64_t address = reinterpret_cast<uint64_t>(window);
        // El AP lee la pagina vieja: ahora la tiene en su TLB.
        const int before = probe_on(lapic_id, address, true);
        // El BSP la apunta a la nueva. Su invlpg no llega al AP.
        const bool retargeted = vm::retarget_kernel_page(window, new_page.physical_address, vm::kPageWrite);
        // Sin sincronizar puede leer todavia la vieja; que lo haga depende de si
        // la TLB del AP conservo la entrada, asi que se informa y no se exige.
        const int stale = probe_on(lapic_id, address, false);
        // Sincronizando tiene que leer la nueva. Esto es lo que se exige.
        const int synced = probe_on(lapic_id, address, true);

        ok = retargeted && before == kOldMarker && synced == kNewMarker;
        console::printf(
            "smp: lazy TLB %s (before 0x%x, unsynchronized 0x%x, synchronized 0x%x)\n",
            ok ? "ok" : "FAILED",
            static_cast<unsigned>(before),
            static_cast<unsigned>(stale),
            static_cast<unsigned>(synced));
        // El AP se entera de este desmapeo como de cualquier otro: al tomar el
        // lock por primera vez, antes de que estas paginas se puedan reusar.
        (void)vm::unmap_kernel_pages(window, 1);
    }

    (void)memory::free_allocation(old_page);
    (void)memory::free_allocation(new_page);
    return selftest_tlb_wait(lapic_id, ap_index) && ok;
}

bool may_schedule(uint32_t index) {
    if (index == 0) {
        return true;
    }
    if (index >= kMaxCpus || g_online <= 1 || !g_ipi_ok ||
        timer::backend() != timer::Backend::local_apic) {
        return false;
    }
    for (uint32_t slot_index = 0; slot_index < g_slot_count; ++slot_index) {
        const BootSlot& slot = g_slots[slot_index];
        if (slot.start_slot != nullptr && slot.kernel_index == index) {
            return __atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) != 0;
        }
    }
    return false;
}

bool can_schedule(uint32_t index) {
    return index < kMaxCpus && g_can_schedule[index];
}

uint32_t scheduling_count() {
    return g_scheduling_count;
}

void start_scheduling() {
    g_scheduling_count = 0;
    for (uint32_t index = 0; index < kMaxCpus; ++index) {
        g_can_schedule[index] = may_schedule(index) && g_cpu_state[index].idle != nullptr;
        if (g_can_schedule[index]) {
            ++g_scheduling_count;
        }
    }

    // La tabla tiene que estar entera antes de la senal: cada AP la lee en
    // cuanto se despierta.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&g_scheduling_started, 1u, __ATOMIC_RELEASE);

    // Despertarlos a todos, planifiquen o no: el que no planifica vuelve a
    // dormirse solo. Y un AP que no despierta no tiene arreglo: sin IPIs no
    // hay forma de moverlo.
    for (uint32_t slot_index = 0; slot_index < g_slot_count; ++slot_index) {
        const BootSlot& slot = g_slots[slot_index];
        if (slot.start_slot == nullptr ||
            __atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        (void)arch::send_ipi(slot.lapic_id, arch::kIpiPingVector);
    }

    if (g_online > 1) {
        console::printf(
            "smp: scheduling on %u of %u cores\n",
            static_cast<unsigned>(g_scheduling_count),
            static_cast<unsigned>(g_online));
    }

    // Device IRQs go to the APs: the BSP's tick already does the system's
    // periodic work (sleepers, timeouts, input polling). An AP the IOAPIC
    // cannot name in 8 bits keeps out of the rotation. With no AP, they stay
    // on the BSP.
    uint32_t targets[kMaxCpus] = {};
    uint32_t target_count = 0;
    for (uint32_t index = 1; index < kMaxCpus; ++index) {
        if (g_can_schedule[index] && g_cpu_state[index].lapic_id <= ioapic::kMaxDestination) {
            targets[target_count++] = g_cpu_state[index].lapic_id;
        }
    }
    if (ioapic::ready()) {
        (void)ioapic::spread(targets, target_count);
    }
}

uint32_t stop_other_cores(uint32_t& targets) {
    targets = 0;
    const uint32_t self = arch::cpu_index();
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(
            &g_stop_owner, &expected, self + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (expected != self + 1) {
            park_stopped_core();
        }
        // The same core failing again while it reports (a fault inside the
        // panic path): the others are already stopped.
        return __atomic_load_n(&g_stop_acks, __ATOMIC_ACQUIRE);
    }

    // Every core that answered start-up, parked or scheduling: a parked AP
    // has IF=1 in its hlt loop and would otherwise wake for the next IPI.
    for (uint32_t index = 0; index < g_slot_count; ++index) {
        const BootSlot& slot = g_slots[index];
        if (slot.start_slot == nullptr || slot.kernel_index == kNoIndex ||
            slot.kernel_index == self ||
            __atomic_load_n(&slot.online, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        if (arch::send_nmi(slot.lapic_id)) {
            ++targets;
        }
    }
    // The BSP has no BootSlot with a start_slot; an AP that fails stops it too.
    if (self != 0 && g_online > 1 && arch::send_nmi(g_bsp_lapic_id)) {
        ++targets;
    }

    for (uint64_t spin = 0; spin < kPingSpinLimit; ++spin) {
        if (__atomic_load_n(&g_stop_acks, __ATOMIC_ACQUIRE) >= targets) {
            break;
        }
        spin_hint();
    }
    return __atomic_load_n(&g_stop_acks, __ATOMIC_ACQUIRE);
}

void report_stop(uint32_t stopped, uint32_t targets) {
    console::printf(
        stopped >= targets ? "smp: other cores stopped (%u/%u)\n"
                           : "smp: other cores NOT stopped (%u/%u)\n",
        static_cast<unsigned>(stopped),
        static_cast<unsigned>(targets));
}

bool stopping() {
    return __atomic_load_n(&g_stop_owner, __ATOMIC_ACQUIRE) != 0;
}

[[noreturn]] void park_stopped_core() {
    arch::disable_interrupts();
    __atomic_add_fetch(&g_stop_acks, 1u, __ATOMIC_ACQ_REL);
    // NMIs stay blocked until an iretq that never comes, and IF=0 keeps out
    // the rest: hlt does not wake again.
    for (;;) {
        arch::halt_once();
    }
}

void kick(uint32_t index) {
    if (!can_schedule(index) || index == arch::cpu_index()) {
        return;
    }
    Cpu& cpu = g_cpu_state[index];
    if (__atomic_exchange_n(&cpu.kicked, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (!arch::send_ipi(cpu.lapic_id, arch::kIpiRescheduleVector)) {
        __atomic_store_n(&cpu.kicked, false, __ATOMIC_RELEASE);
    }
}

void lock_kernel(Door door) {
    if (sync::held_by_this_cpu(g_kernel_lock)) {
        // Taking it twice on the same core never comes undone. Better a panic
        // that says what happened than a core spinning in silence.
        panic("smp: the kernel lock was taken twice on the same core");
    }
    // Outside while it spins: a holder that unmaps kernel pages waits for the
    // cores inside (vm::wait_for_kernel_tlb), and must not wait for this one,
    // which waits for it. Spinning touches nothing an unmap can take away.
    Cpu& self = this_cpu();
    __atomic_store_n(&self.in_kernel, 0u, __ATOMIC_RELEASE);
    const uint64_t before = arch::read_timestamp_counter();
    const bool waited = sync::acquire(g_kernel_lock);
    const uint64_t now = arch::read_timestamp_counter();

    const uint32_t index = static_cast<uint32_t>(door);
    DoorStats& stats = g_door_stats[index];
    ++stats.acquisitions;
    if (waited) {
        const uint64_t wait = now - before;
        ++stats.contended;
        stats.wait_cycles += wait;
        if (wait > stats.wait_max) {
            stats.wait_max = wait;
        }
    }
    g_hold_door = index;
    g_hold_start = now;
    g_hold_wait = waited ? now - before : 0;
    // A new hold starts untagged; a wait_for_interrupt() retake therefore
    // loses the syscall tag of the call that slept.
    g_hold_tag = kNoTag;

    // Before touching anything: pages another core unmapped while this one
    // spun may still be in this core's TLB -- kernel pages, or user pages of
    // the address space it shares with a thread over there.
    enter_kernel();
}

void enter_kernel() {
    // Inside first, then the generation: a core that unmaps bumps the
    // generation first, then looks at who is inside. One of the two sees
    // the other (both are sequentially consistent), so either this core
    // flushes now or the unmapper waits for it to leave.
    __atomic_store_n(&this_cpu().in_kernel, 1u, __ATOMIC_SEQ_CST);
    vm::sync_kernel_tlb();
    vm::sync_user_tlb();
}

void leave_kernel() {
    __atomic_store_n(&this_cpu().in_kernel, 0u, __ATOMIC_RELEASE);
}

bool inside_kernel(uint32_t index) {
    return index < kMaxCpus && __atomic_load_n(&g_cpu_state[index].in_kernel, __ATOMIC_SEQ_CST) != 0;
}

void unlock_kernel() {
    const uint64_t hold = arch::read_timestamp_counter() - g_hold_start;
    DoorStats& stats = g_door_stats[g_hold_door];
    stats.hold_cycles += hold;
    if (hold > stats.hold_max) {
        stats.hold_max = hold;
        uint64_t longest = 0;
        for (const DoorStats& other : g_door_stats) {
            if (other.hold_max > longest) {
                longest = other.hold_max;
            }
        }
        if (hold >= longest) {
            g_hold_max_tag = g_hold_tag;
        }
    }
    if (g_hold_tag != kNoTag && (g_hold_tag >> 16) < kTagSubsystems) {
        TagStats& tagged = g_tag_stats[g_hold_tag >> 16][(g_hold_tag & 0xffffu) % kTagSlots];
        ++tagged.holds;
        tagged.hold_cycles += hold;
        if (hold > tagged.hold_max) {
            tagged.hold_max = hold;
        }
    }
    sync::release(g_kernel_lock);
}

void tag_lock_hold(uint32_t subsystem, uint32_t number) {
    // A native number (SXN_SYS_BASE and up) is a native call whoever makes
    // it: a POSIX or Linux process reaches the object calls as they are. It
    // is filed under native, or its slot (number modulo kTagSlots) would
    // print as that subsystem's own call with the same low bits.
    if (number >= SXN_SYS_BASE) {
        subsystem = static_cast<uint32_t>(subsystem::Id::native);
    }
    g_hold_tag = (subsystem << 16) | (number & 0xffffu);
}

void reclassify_lock_hold(Door door) {
    const uint32_t index = static_cast<uint32_t>(door);
    if (index >= kDoorCount || index == g_hold_door) {
        return;
    }
    // The acquisition and its wait move; a maximum cannot be taken back, so
    // the old door may keep a wait_max this hold set.
    DoorStats& from = g_door_stats[g_hold_door];
    DoorStats& to = g_door_stats[index];
    --from.acquisitions;
    ++to.acquisitions;
    if (g_hold_wait != 0) {
        --from.contended;
        from.wait_cycles -= g_hold_wait;
        ++to.contended;
        to.wait_cycles += g_hold_wait;
        if (g_hold_wait > to.wait_max) {
            to.wait_max = g_hold_wait;
        }
    }
    g_hold_door = index;
}

void note_unlocked_syscall() {
    __atomic_fetch_add(&g_unlocked_syscalls, 1u, __ATOMIC_RELAXED);
}

void note_unlocked_irq() {
    __atomic_fetch_add(&g_unlocked_irqs, 1u, __ATOMIC_RELAXED);
}

void report_lock_stats() {
    const uint64_t now = arch::read_timestamp_counter();
    const uint64_t window = now - g_stats_window_start;
    const bool first = g_stats_window_start == 0;
    g_stats_window_start = now;
    const uint64_t khz = timer::tsc_khz();
    if (first || khz == 0 || g_scheduling_count <= 1) {
        for (DoorStats& stats : g_door_stats) {
            stats = {};
        }
        for (auto& subsystem_stats : g_tag_stats) {
            for (TagStats& tagged : subsystem_stats) {
                tagged = {};
            }
        }
        g_hold_max_tag = kNoTag;
        __atomic_exchange_n(&g_unlocked_syscalls, 0u, __ATOMIC_RELAXED);
        __atomic_exchange_n(&g_unlocked_irqs, 0u, __ATOMIC_RELAXED);
        process::report_scheduler_lock_stats(0, 0, 0);
        process::report_object_and_handle_lock_stats(0, 0, 0);
        object::report_object_lock_stats(0, 0, 0);
        vm::report_space_lock_stats(0, 0, 0);
        vm::report_tlb_lock_stats(0, 0, 0);
        block::report_block_lock_stats(0, 0, 0);
        display::report_gpu_lock_stats(0, 0, 0);
        audio_device::report_audio_lock_stats(0, 0, 0);
        input::report_input_lock_stats(0, 0, 0);
        net::report_net_lock_stats(0, 0, 0);
        return;
    }

    auto to_us = [khz](uint64_t cycles) { return (cycles * 1000ull) / khz; };

    uint64_t acquisitions = 0;
    uint64_t contended = 0;
    uint64_t wait_cycles = 0;
    uint64_t wait_max = 0;
    uint64_t hold_cycles = 0;
    uint64_t hold_max = 0;
    uint32_t hold_max_door = 0;
    for (uint32_t index = 0; index < kDoorCount; ++index) {
        const DoorStats& stats = g_door_stats[index];
        acquisitions += stats.acquisitions;
        contended += stats.contended;
        wait_cycles += stats.wait_cycles;
        hold_cycles += stats.hold_cycles;
        if (stats.wait_max > wait_max) {
            wait_max = stats.wait_max;
        }
        if (stats.hold_max > hold_max) {
            hold_max = stats.hold_max;
            hold_max_door = index;
        }
    }

    // Waiting is measured against every scheduling core's time: 100% would
    // be every core spinning for the whole window. Holding is measured against
    // one core's: the lock is held by one core at a time, so 100% is a lock
    // that was never free.
    const uint64_t core_cycles = window * g_scheduling_count;
    console::printf(
        "smp-stats: window=%llu ms acq=%llu contended=%llu%% wait=%llu%% of %u cores (max %llu us) "
        "held=%llu%% (max %llu us, %s",
        (unsigned long long)(to_us(window) / 1000ull),
        (unsigned long long)acquisitions,
        (unsigned long long)(acquisitions != 0 ? (contended * 100ull) / acquisitions : 0),
        (unsigned long long)(core_cycles != 0 ? (wait_cycles * 100ull) / core_cycles : 0),
        static_cast<unsigned>(g_scheduling_count),
        (unsigned long long)to_us(wait_max),
        (unsigned long long)(window != 0 ? (hold_cycles * 100ull) / window : 0),
        (unsigned long long)to_us(hold_max),
        kDoorNames[hold_max_door]);
    // The syscall behind the longest hold, when it was a tagged one. The
    // console is serialized by the lock this core holds, so the line is not
    // interleaved with anyone else's.
    if (g_hold_max_tag != kNoTag) {
        const uint32_t tag_subsystem = g_hold_max_tag >> 16;
        console::printf(" #%u %s",
            static_cast<unsigned>(g_hold_max_tag & 0xffffu),
            tag_subsystem < kTagSubsystems ? kTagSubsystemNames[tag_subsystem] : "?");
    }
    console::printf(")\n");
    g_hold_max_tag = kNoTag;

    // Per door: acquisitions / milliseconds waited / milliseconds held.
    unsigned long long cells[kDoorCount][3] = {};
    for (uint32_t index = 0; index < kDoorCount; ++index) {
        const DoorStats& stats = g_door_stats[index];
        cells[index][0] = stats.acquisitions;
        cells[index][1] = to_us(stats.wait_cycles) / 1000ull;
        cells[index][2] = to_us(stats.hold_cycles) / 1000ull;
    }
    static_assert(kDoorCount == 7, "the line below names every door");
    console::printf(
        "smp-stats: doors acq/wait ms/held ms: syscall=%llu/%llu/%llu timer=%llu/%llu/%llu "
        "resched=%llu/%llu/%llu irq=%llu/%llu/%llu fault=%llu/%llu/%llu wake=%llu/%llu/%llu "
        "other=%llu/%llu/%llu\n",
        cells[0][0], cells[0][1], cells[0][2], cells[1][0], cells[1][1], cells[1][2],
        cells[2][0], cells[2][1], cells[2][2], cells[3][0], cells[3][1], cells[3][2],
        cells[4][0], cells[4][1], cells[4][2], cells[5][0], cells[5][1], cells[5][2],
        cells[6][0], cells[6][1], cells[6][2]);

    // The syscalls that held the lock the most in total: milliseconds held,
    // longest hold in microseconds, and how many times. Then what the previous
    // report cost, which is the one hold this report cannot see: its own.
    console::printf("smp-stats: top held ms/max us/calls:");
    for (uint32_t rank = 0; rank < kTopHolders; ++rank) {
        TagStats* best = nullptr;
        uint32_t best_subsystem = 0;
        uint32_t best_slot = 0;
        for (uint32_t subsystem = 0; subsystem < kTagSubsystems; ++subsystem) {
            for (uint32_t slot = 0; slot < kTagSlots; ++slot) {
                TagStats& tagged = g_tag_stats[subsystem][slot];
                if (tagged.hold_cycles != 0 && (best == nullptr || tagged.hold_cycles > best->hold_cycles)) {
                    best = &tagged;
                    best_subsystem = subsystem;
                    best_slot = slot;
                }
            }
        }
        if (best == nullptr) {
            break;
        }
        // The slot is the number modulo kTagSlots: a native number gets its
        // 0x1000 back.
        const bool native = best_subsystem == static_cast<uint32_t>(subsystem::Id::native);
        console::printf(" %s#%u=%llu/%llu/%llu",
            kTagSubsystemNames[best_subsystem],
            static_cast<unsigned>(native ? 0x1000u + best_slot : best_slot),
            (unsigned long long)(to_us(best->hold_cycles) / 1000ull),
            (unsigned long long)to_us(best->hold_max),
            (unsigned long long)best->holds);
        *best = {};
    }
    const uint64_t unlocked = __atomic_exchange_n(&g_unlocked_syscalls, 0u, __ATOMIC_RELAXED);
    const uint64_t unlocked_irq = __atomic_exchange_n(&g_unlocked_irqs, 0u, __ATOMIC_RELAXED);
    if (unlocked_irq != 0) {
        console::printf(" report=%llu us unlocked=%llu unlocked_irq=%llu\n",
            (unsigned long long)to_us(g_report_cycles),
            (unsigned long long)unlocked,
            (unsigned long long)unlocked_irq);
    } else {
        console::printf(" report=%llu us unlocked=%llu\n",
            (unsigned long long)to_us(g_report_cycles),
            (unsigned long long)unlocked);
    }
    process::report_scheduler_lock_stats(window, g_scheduling_count, khz);
    process::report_object_and_handle_lock_stats(window, g_scheduling_count, khz);
    object::report_object_lock_stats(window, g_scheduling_count, khz);
    vm::report_space_lock_stats(window, g_scheduling_count, khz);
    vm::report_tlb_lock_stats(window, g_scheduling_count, khz);
    block::report_block_lock_stats(window, g_scheduling_count, khz);
    display::report_gpu_lock_stats(window, g_scheduling_count, khz);
    audio_device::report_audio_lock_stats(window, g_scheduling_count, khz);
    input::report_input_lock_stats(window, g_scheduling_count, khz);
    net::report_net_lock_stats(window, g_scheduling_count, khz);

    for (DoorStats& stats : g_door_stats) {
        stats = {};
    }
    for (auto& subsystem_stats : g_tag_stats) {
        for (TagStats& tagged : subsystem_stats) {
            tagged = {};
        }
    }
    // Printing is slow (the serial port, a character at a time) and happens
    // with the lock held. Restarting the hold here keeps this tick's and its
    // reports' hold time out of the hold totals of the window it opens, where
    // they would be the longest hold of every quiet one; `report=` carries
    // them instead. The elapsed printing time remains in that window's
    // denominator because g_stats_window_start was set at report entry, and
    // the other cores' wait behind it stays in `wait`.
    const uint64_t end = arch::read_timestamp_counter();
    g_report_cycles = end - g_hold_start;
    g_hold_start = end;
}

bool kernel_locked_here() {
    return sync::held_by_this_cpu(g_kernel_lock);
}

bool lock_held_for_system_call() {
    return kernel_locked_here() && g_hold_door == static_cast<uint32_t>(Door::syscall);
}

void run_system_call_without_kernel_lock(void (*work)(void*), void* context) {
    const uint32_t tag = g_hold_tag;
    run_without_kernel_lock(work, context);
    // Taken again for the same call: its hold and its name go on counting
    // against it, not against a wakeup.
    reclassify_lock_hold(Door::syscall);
    g_hold_tag = tag;
}

void run_without_kernel_lock(void (*work)(void*), void* context) {
    arch::disable_interrupts();
    if (!kernel_locked_here()) {
        work(context);
        return;
    }
    console::begin_deferred_output();
    this_cpu().waiting_on_device = true;
    unlock_kernel();
    // A device wait touches no memory an unmap can take away: an unmapper
    // need not wait for it (enter_kernel in smp.hpp). lock_kernel brings the
    // core back inside, synced.
    leave_kernel();
    work(context);
    lock_kernel(Door::wake);
    this_cpu().waiting_on_device = false;
    console::end_deferred_output();
}

void run_quietly_without_kernel_lock(void (*work)(void*), void* context) {
    arch::disable_interrupts();
    if (!kernel_locked_here()) {
        work(context);
        return;
    }
    const uint32_t door = g_hold_door;
    const uint32_t tag = g_hold_tag;
    this_cpu().waiting_on_device = true;
    unlock_kernel();
    leave_kernel();
    work(context);
    lock_kernel(Door::wake);
    this_cpu().waiting_on_device = false;
    reclassify_lock_hold(static_cast<Door>(door));
    g_hold_tag = tag;
}

void run_interruptible_without_kernel_lock(void (*work)(void*), void* context) {
    arch::disable_interrupts();
    if (!kernel_locked_here()) {
        work(context);
        return;
    }
    if (lock_rank::held_here() != lock_rank::bit(lock_rank::Rank::kernel)) {
        panic("smp: run_interruptible_without_kernel_lock called holding nested locks");
    }
    const uint32_t door = g_hold_door;
    const uint32_t tag = g_hold_tag;
    unlock_kernel();
    // Keep in_kernel=1 while `work` touches kernel memory with IF=0; it drops
    // in_kernel around each interrupt_window() so TLB shootdowns and timers
    // never stall, and we drop in_kernel before spinning on lock_kernel().
    work(context);
    arch::disable_interrupts();
    leave_kernel();
    lock_kernel(Door::wake);
    reclassify_lock_hold(static_cast<Door>(door));
    g_hold_tag = tag;
}

void interrupt_window() {
    if (g_scheduling_count == 0u) {
        return;
    }
    if (lock_rank::held_here() != 0u) {
        panic("smp: interrupt_window called while holding a spinlock");
    }
    Cpu& self = this_cpu();
    const bool was_in_kernel = __atomic_load_n(&self.in_kernel, __ATOMIC_RELAXED) != 0u;
    self.in_interrupt_window = true;
    if (was_in_kernel) {
        leave_kernel();
    }
    // `sti` inhibits interrupts for the immediately following instruction, so
    // `pause` exits the shadow and lets any pending timer/IRQ/IPI fire before
    // `cli` closes the window again.
    asm volatile("sti; pause; cli" : : : "memory");
    if (was_in_kernel) {
        enter_kernel();
    }
    self.in_interrupt_window = false;
}

bool kick_free_core() {
    const uint32_t self = arch::cpu_index();
    for (uint32_t index = 0; index < kMaxCpus; ++index) {
        if (index == self || !can_schedule(index)) {
            continue;
        }
        const Cpu& cpu = g_cpu_state[index];
        process::Thread* const cur = __atomic_load_n(&cpu.current, __ATOMIC_ACQUIRE);
        if (cur == nullptr || cur != cpu.idle ||
            __atomic_load_n(&cpu.waiting_on_device, __ATOMIC_ACQUIRE)) {
            continue;
        }
        kick(index);
        return true;
    }
    return false;
}

// The retake is recorded against Door::wake. lock_kernel() clears the current
// tag, so a system call that sleeps here loses its syscall attribution for the
// part after the wake; that is why `top held` does not see that part.
void wait_for_interrupt() {
    arch::disable_interrupts();
    const bool held = kernel_locked_here();
    if (held) {
        unlock_kernel();
        // Asleep it touches nothing; it syncs when it takes the lock again.
        leave_kernel();
    }
    arch::enable_interrupts_and_halt();
    arch::disable_interrupts();
    if (held) {
        lock_kernel(Door::wake);
    }
}

} // namespace smp
