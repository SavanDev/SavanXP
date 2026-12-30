// uacpi_glue.cpp — the host layer (uacpi_kernel_*) uACPI needs from the kernel.
//
// Implements uACPI's kernel API on top of SavanXP's subsystems (heap, vmm, pci,
// timer, ioapic). uACPI itself is vendored in vendor/uacpi/.
//
// Assumptions that hold TODAY (if they change, revisit the marked blocks):
//   * Every uACPI call runs under the big kernel lock, or during the part of
//     boot where the APs are parked. The one unlocked caller is
//     timer::monotonic_ns()'s pure TSC fallback to
//     uacpi_kernel_get_nanoseconds_since_boot() when no PM timer port exists.
//     The spinlocks and mutexes below are real, but never contended while
//     that holds (SMP_ROADMAP.md, phase 4).
//   * The kernel is not preemptible: GPE/Notify work can run synchronously
//     (for now) without serious reentrancy problems.

extern "C" {
#include "uacpi/kernel_api.h"
#include "uacpi/namespace.h"
#include "uacpi/resources.h"
#include "uacpi/status.h"
#include "uacpi/uacpi.h"
#include "uacpi/utilities.h"
#include "uacpi/platform/arch_helpers.h"
}

#include <stddef.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "arch/x86/io.hpp"
#include "kernel/acpi.hpp"
#include "kernel/boot_screen.hpp"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"
#include "kernel/ioapic.hpp"
#include "kernel/panic.hpp"
#include "kernel/pci.hpp"
#include "kernel/process.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/timer.hpp"
#include "kernel/vmm.hpp"

namespace {

using namespace arch::x86::port_io;

using arch::cpu_relax;
using arch::read_timestamp_counter;

// --- A clock that does not depend on interrupts (TSC) ---
// Interrupts are disabled while uACPI comes up, so timer::ticks() (which the
// IRQ advances) stands still. The TSC is calibrated once against PIT channel 2
// by polling its OUT bit (port 0x61 bit 5), without an IRQ.
uint64_t g_tsc_per_us = 0;
uint64_t g_tsc_base = 0;

void calibrate_tsc() {
    if (g_tsc_per_us != 0) {
        return; // ya calibrado: el arranque lo pide antes que uACPI
    }
    constexpr uint16_t kPitCount = 11932; // ~10ms @ 1193182 Hz
    const uint8_t saved = in8(0x61);
    // Gate ch2 on (bit0=1), speaker off (bit1=0).
    out8(0x61, static_cast<uint8_t>((saved & ~0x02) | 0x01));
    // Ch2, lobyte/hibyte, modo 0 (interrupt on terminal count), binario.
    out8(0x43, 0xB0);
    out8(0x42, kPitCount & 0xFF);
    out8(0x42, static_cast<uint8_t>(kPitCount >> 8));
    const uint64_t start = read_timestamp_counter();
    while ((in8(0x61) & 0x20) == 0) { /* wait for terminal count */ }
    const uint64_t end = read_timestamp_counter();
    out8(0x61, saved);
    g_tsc_per_us = (end - start) / 10000; // 10ms = 10000us
    if (g_tsc_per_us == 0) g_tsc_per_us = 1;
    g_tsc_base = read_timestamp_counter();
}

// RSDP fisico, cacheado desde boot_info al inicializar (ver set_rsdp_physical).
uint64_t g_rsdp_physical = 0;

// A single SCI: uACPI's handler and context are kept here, and what gets
// registered is an argument-less trampoline, which is what
// arch::register_irq_handler takes.
uacpi_interrupt_handler g_sci_handler = nullptr;
uacpi_handle            g_sci_ctx = nullptr;
uint32_t                g_sci_irq = 0;

void sci_trampoline() {
    if (g_sci_handler) {
        g_sci_handler(g_sci_ctx);
    }
}

// PCI: empaquetamos bus/slot/func en el handle opaco (no hace falta heap).
struct PciAddr { uint8_t bus, slot, func; };
inline uacpi_handle pci_pack(uint8_t bus, uint8_t slot, uint8_t func) {
    return reinterpret_cast<uacpi_handle>(
        static_cast<uintptr_t>(bus) << 16 | static_cast<uintptr_t>(slot) << 8 | func);
}
inline PciAddr pci_unpack(uacpi_handle h) {
    uintptr_t v = reinterpret_cast<uintptr_t>(h);
    return PciAddr{ uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v) };
}

// I/O port range: empaquetamos la base en el handle (offset se suma al leer).
inline uacpi_handle io_pack(uacpi_io_addr base) { return reinterpret_cast<uacpi_handle>(uintptr_t(base)); }
inline uint16_t     io_base(uacpi_handle h)     { return uint16_t(reinterpret_cast<uintptr_t>(h)); }

// A counting semaphore; the count is only touched with atomics.
struct Event { uint32_t count; };

// A uACPI mutex: taken or not. Not recursive -- uACPI does its own recursion
// on top, keyed by uacpi_kernel_get_thread_id().
struct Mutex { uint32_t locked; };

// An infinite mutex wait that has not ended by then is a lock-order bug, not a
// slow firmware method: see uacpi_kernel_acquire_mutex.
constexpr uint64_t kMutexStallNs = 5000000000ull;

} // namespace

// Se llama una vez desde el bootstrap ACPI antes de uacpi_initialize().
// boot_info.acpi_rsdp_address viene HHDM-virtual (Limine); lo normalizamos a fisico.
namespace uacpi_glue {
void set_rsdp_physical(uint64_t rsdp_from_bootinfo, uint64_t hhdm_offset) {
    g_rsdp_physical = (rsdp_from_bootinfo >= hhdm_offset)
                        ? rsdp_from_bootinfo - hhdm_offset
                        : rsdp_from_bootinfo;
}

// Bringup de uACPI hasta cargar e inicializar el namespace (interpreta el AML de
// la DSDT/SSDTs). NO habilita GPEs ni instala el SCI todavia (eso es una etapa
// posterior; por ahora el boton de power lo sigue manejando acpi::start_sci).
bool bringup(uint64_t rsdp_from_bootinfo, uint64_t hhdm_offset) {
    // Reloj monotono independiente de IRQ, requerido por stall/sleep/timeouts.
    calibrate_tsc();
    set_rsdp_physical(rsdp_from_bootinfo, hhdm_offset);

    uacpi_status st = uacpi_initialize(0);
    if (uacpi_unlikely_error(st)) {
        console::printf("uacpi: initialize failed: %s\n", uacpi_status_to_string(st));
        return false;
    }

    st = uacpi_namespace_load();
    if (uacpi_unlikely_error(st)) {
        console::printf("uacpi: namespace_load failed: %s\n", uacpi_status_to_string(st));
        return false;
    }

    // NOTA: uacpi_namespace_initialize() (corre _INI/_STA) se difiere a la etapa
    // de eventos. Esos metodos acceden a campos con Lock rule y necesitan el
    // handshake del ACPI Global Lock, que a su vez requiere el subsistema de
    // GPE/SCI de uACPI activo y con interrupciones habilitadas. Aca corremos
    // pre-scheduler con IRQ off; el namespace ya cargado alcanza para consultas
    // (enumeracion, _CRS, _PRT). Ver [[uacpi-ioapic-work]].
    console::printf("uacpi: namespace loaded (%s), AML interpreted ok\n",
                    uacpi_status_to_string(st));

    // uacpi_initialize apaga TODOS los eventos fijos (initialize_fixed_events en
    // event.c), incluido el PWRBTN_EN que acpi::start_sci acababa de habilitar:
    // sin esto el boton de power no genera SCI y la maquina no se apaga. Mientras
    // la ACPI hand-rolled siga siendo la dueña del boton (uACPI todavia no toma
    // los eventos, ver la nota de arriba), el rearme va aca, pegado a la causa.
    // Cuando uACPI tome los eventos esto se invierte: el handler de PWRBTN pasa a
    // instalarse con uacpi_install_fixed_event_handler y esta llamada se va.
    acpi::enable_power_button();
    return true;
}

// IRQ resuelta desde el _CRS de un PCI link device.
struct LinkIrq {
    uint32_t gsi;
    uint8_t triggering; // UACPI_TRIGGERING_*
    uint8_t polarity;   // UACPI_POLARITY_*
    bool found;
};

// Callback de _CRS: captura la primera IRQ (descriptor IRQ o Extended IRQ).
uacpi_iteration_decision link_crs_cb(void* user, uacpi_resource* res) {
    LinkIrq* out = static_cast<LinkIrq*>(user);
    if (res->type == UACPI_RESOURCE_TYPE_IRQ && res->irq.num_irqs > 0) {
        out->gsi = res->irq.irqs[0];
        out->triggering = res->irq.triggering;
        out->polarity = res->irq.polarity;
        out->found = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    if (res->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && res->extended_irq.num_irqs > 0) {
        out->gsi = res->extended_irq.irqs[0];
        out->triggering = res->extended_irq.triggering;
        out->polarity = res->extended_irq.polarity;
        out->found = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

// Evalua el _CRS de un link device y extrae la GSI a la que esta ruteado ahora.
bool resolve_link_gsi(uacpi_namespace_node* link, LinkIrq& out) {
    uacpi_resources* res = nullptr;
    if (uacpi_unlikely_error(uacpi_get_current_resources(link, &res))) {
        return false;
    }
    out.found = false;
    uacpi_for_each_resource(res, link_crs_cb, &out);
    uacpi_free_resources(res);
    return out.found;
}

struct PrtDumpCtx {
    uacpi_namespace_node* seen[16];
    int seen_count;
};

// Callback por cada PCI root bridge: recorre su _PRT y resuelve cada link device
// unico a su GSI real (via _CRS). En q35 todas las entradas usan links (LNKx);
// las GSI directas (source==NULL) se saltean aca.
uacpi_iteration_decision prt_dump_cb(void* user, uacpi_namespace_node* node, uacpi_u32) {
    PrtDumpCtx* ctx = static_cast<PrtDumpCtx*>(user);
    uacpi_pci_routing_table* prt = nullptr;
    if (uacpi_unlikely_error(uacpi_get_pci_routing_table(node, &prt))) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }

    console::printf("uacpi: _PRT with %u entries, links:\n",
                    static_cast<unsigned>(prt->num_entries));
    for (uacpi_size i = 0; i < prt->num_entries; ++i) {
        const uacpi_pci_routing_table_entry& e = prt->entries[i];
        if (e.source == nullptr) {
            continue; // GSI directa (no ocurre en q35)
        }
        bool seen = false;
        for (int k = 0; k < ctx->seen_count; ++k) {
            if (ctx->seen[k] == e.source) { seen = true; break; }
        }
        if (seen) {
            continue;
        }
        if (ctx->seen_count < 16) {
            ctx->seen[ctx->seen_count++] = e.source;
        }

        char name[5] = {};
        const uacpi_object_name n = uacpi_namespace_node_name(e.source);
        for (int k = 0; k < 4; ++k) name[k] = n.text[k];

        LinkIrq irq = {};
        if (resolve_link_gsi(e.source, irq)) {
            console::printf("  %s -> GSI %u (%s, active-%s)\n", name,
                            static_cast<unsigned>(irq.gsi),
                            irq.triggering == UACPI_TRIGGERING_LEVEL ? "level" : "edge",
                            irq.polarity == UACPI_POLARITY_ACTIVE_LOW ? "low" : "high");
        } else {
            console::printf("  %s -> (no IRQ in _CRS)\n", name);
        }
    }

    uacpi_free_pci_routing_table(prt);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

// Recorre los root bridges PCI/PCIe y resuelve los link devices del _PRT a GSIs.
void dump_pci_routing() {
    PrtDumpCtx ctx = {};
    uacpi_find_devices("PNP0A03", prt_dump_cb, &ctx); // PCI root bridge
    uacpi_find_devices("PNP0A08", prt_dump_cb, &ctx); // PCIe root bridge
}

// Busca en el _PRT de un root la entrada (device, pin) y resuelve su GSI.
struct RouteCtx {
    uint32_t target_dev;
    uint8_t target_pin; // 0-based (0=INTA)
    LinkIrq result;
    bool found;
};

uacpi_iteration_decision route_find_cb(void* user, uacpi_namespace_node* node, uacpi_u32) {
    RouteCtx* ctx = static_cast<RouteCtx*>(user);
    uacpi_pci_routing_table* prt = nullptr;
    if (uacpi_unlikely_error(uacpi_get_pci_routing_table(node, &prt))) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    for (uacpi_size i = 0; i < prt->num_entries; ++i) {
        const uacpi_pci_routing_table_entry& e = prt->entries[i];
        if ((e.address >> 16) != ctx->target_dev || e.pin != ctx->target_pin) {
            continue;
        }
        if (e.source == nullptr) {
            // GSI directa: PCI INTx es level/active-low por electrica.
            ctx->result.gsi = e.index;
            ctx->result.triggering = UACPI_TRIGGERING_LEVEL;
            ctx->result.polarity = UACPI_POLARITY_ACTIVE_LOW;
            ctx->found = ctx->result.found = true;
        } else if (resolve_link_gsi(e.source, ctx->result)) {
            ctx->found = true;
        }
        break;
    }
    uacpi_free_pci_routing_table(prt);
    return ctx->found ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

uint8_t route_pci_intx(uint8_t bus, uint8_t dev, uint8_t func,
                       arch::IrqHandler handler, uint32_t* gsi_out,
                       bool requires_kernel_lock) {
    const uint8_t pin = pci::read_config_u8(bus, dev, func, 0x3D); // Interrupt Pin
    if (pin < 1 || pin > 4) {
        return 0; // el dispositivo no usa INTx
    }
    RouteCtx ctx = {};
    ctx.target_dev = dev;
    ctx.target_pin = static_cast<uint8_t>(pin - 1);
    uacpi_find_devices("PNP0A03", route_find_cb, &ctx);
    if (!ctx.found) {
        uacpi_find_devices("PNP0A08", route_find_cb, &ctx);
    }
    if (!ctx.found) {
        console::printf("uacpi: INTx dev %u has no _PRT entry\n", static_cast<unsigned>(dev));
        return 0;
    }
    // Programar el IOAPIC con la polaridad/trigger que declara el firmware (_CRS).
    const ioapic::Polarity pol = ctx.result.polarity == UACPI_POLARITY_ACTIVE_LOW
                                     ? ioapic::Polarity::active_low
                                     : ioapic::Polarity::active_high;
    const ioapic::Trigger trg = ctx.result.triggering == UACPI_TRIGGERING_LEVEL
                                    ? ioapic::Trigger::level
                                    : ioapic::Trigger::edge;
    const uint8_t vec = ioapic::route_gsi(ctx.result.gsi, pol, trg, handler, requires_kernel_lock);
    console::printf("uacpi: INTx dev %u INT%c -> GSI %u %s (vector %u)\n",
                    static_cast<unsigned>(dev), static_cast<char>('A' + ctx.target_pin),
                    static_cast<unsigned>(ctx.result.gsi), vec ? "routed" : "FAILED",
                    static_cast<unsigned>(vec));
    if (vec != 0 && gsi_out != nullptr) {
        *gsi_out = ctx.result.gsi;
    }
    return vec;
}
} // namespace uacpi_glue

extern "C" {

// ======================= Log =======================
// Pre-formateado (sin UACPI_FORMATTED_LOGGING). uACPI ya sufija "\n".
void uacpi_kernel_log(uacpi_log_level, const uacpi_char* msg) {
    console::write(msg);
}

// ======================= Tablas / RSDP =======================
uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr* out) {
    if (!g_rsdp_physical) return UACPI_STATUS_NOT_FOUND;
    *out = g_rsdp_physical;
    return UACPI_STATUS_OK;
}

// ======================= Mapeo de memoria =======================
void* uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
    void* virt = nullptr;
    // Flags: presente + escribible + cache-disable (registros ACPI son MMIO).
    if (!vm::map_kernel_mmio(addr, len,
            vm::kPagePresent | vm::kPageWrite | vm::kPageCacheDisable, &virt)) {
        return nullptr;
    }
    return virt;
}
void uacpi_kernel_unmap(void* addr, uacpi_size len) {
    const uint64_t pages = (len + 0xFFF) / 0x1000;
    vm::unmap_kernel_pages(addr, pages);
}

// ======================= MMIO directo =======================
uacpi_u8  uacpi_kernel_mmio_read8 (void* p) { return *reinterpret_cast<volatile uint8_t*>(p); }
uacpi_u16 uacpi_kernel_mmio_read16(void* p) { return *reinterpret_cast<volatile uint16_t*>(p); }
uacpi_u32 uacpi_kernel_mmio_read32(void* p) { return *reinterpret_cast<volatile uint32_t*>(p); }
uacpi_u64 uacpi_kernel_mmio_read64(void* p) { return *reinterpret_cast<volatile uint64_t*>(p); }
void uacpi_kernel_mmio_write8 (void* p, uacpi_u8  v) { *reinterpret_cast<volatile uint8_t*>(p)  = v; }
void uacpi_kernel_mmio_write16(void* p, uacpi_u16 v) { *reinterpret_cast<volatile uint16_t*>(p) = v; }
void uacpi_kernel_mmio_write32(void* p, uacpi_u32 v) { *reinterpret_cast<volatile uint32_t*>(p) = v; }
void uacpi_kernel_mmio_write64(void* p, uacpi_u64 v) { *reinterpret_cast<volatile uint64_t*>(p) = v; }

// ======================= I/O ports =======================
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size, uacpi_handle* out) {
    *out = io_pack(base);
    return UACPI_STATUS_OK;
}
void uacpi_kernel_io_unmap(uacpi_handle) { /* nada que liberar */ }

uacpi_status uacpi_kernel_io_read8 (uacpi_handle h, uacpi_size off, uacpi_u8*  v) { *v = in8 (io_base(h) + off); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size off, uacpi_u16* v) { *v = in16(io_base(h) + off); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size off, uacpi_u32* v) { *v = in32(io_base(h) + off); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write8 (uacpi_handle h, uacpi_size off, uacpi_u8  v) { out8 (io_base(h) + off, v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size off, uacpi_u16 v) { out16(io_base(h) + off, v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size off, uacpi_u32 v) { out32(io_base(h) + off, v); return UACPI_STATUS_OK; }

// ======================= PCI config =======================
// LIMITACION: pci.cpp usa CF8/CFC (256 bytes legacy). offset >= 256 (config
// PCIe extendida via ECAM) devolvera basura. Cubrir cuando exista ECAM/MCFG.
uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address a, uacpi_handle* out) {
    // a.segment se ignora (un solo segmento en SavanXP hoy).
    *out = pci_pack(a.bus, a.device, a.function);
    return UACPI_STATUS_OK;
}
void uacpi_kernel_pci_device_close(uacpi_handle) {}

uacpi_status uacpi_kernel_pci_read8 (uacpi_handle h, uacpi_size off, uacpi_u8*  v) { auto d=pci_unpack(h); *v=pci::read_config_u8 (d.bus,d.slot,d.func,off); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_read16(uacpi_handle h, uacpi_size off, uacpi_u16* v) { auto d=pci_unpack(h); *v=pci::read_config_u16(d.bus,d.slot,d.func,off); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_read32(uacpi_handle h, uacpi_size off, uacpi_u32* v) { auto d=pci_unpack(h); *v=pci::read_config_u32(d.bus,d.slot,d.func,off); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_write16(uacpi_handle h, uacpi_size off, uacpi_u16 v){ auto d=pci_unpack(h); pci::write_config_u16(d.bus,d.slot,d.func,off,v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_write32(uacpi_handle h, uacpi_size off, uacpi_u32 v){ auto d=pci_unpack(h); pci::write_config_u32(d.bus,d.slot,d.func,off,v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_write8 (uacpi_handle h, uacpi_size off, uacpi_u8  v){ auto d=pci_unpack(h); pci::write_config_u8 (d.bus,d.slot,d.func,off,v); return UACPI_STATUS_OK; }

// ======================= Heap =======================
// Cargar el namespace es el tramo mas largo del arranque (segundos bajo TCG)
// y no vuelve al kernel por ningun otro lado: sin interrupciones no hay tick
// que anime el splash y sin log no hay linea que lo pulse. Reservar memoria
// es lo unico que uACPI hace todo el tiempo mientras construye el arbol, asi
// que de ahi sale el pulso. animate() sale por derecha sola si la fase del
// reloj no cambio.
void* uacpi_kernel_alloc(uacpi_size size) {
    boot_screen::animate();
    return heap::allocate(size);
}
void* uacpi_kernel_alloc_zeroed(uacpi_size size) {
    void* p = heap::allocate(size);
    if (p) { for (uacpi_size i = 0; i < size; ++i) reinterpret_cast<uint8_t*>(p)[i] = 0; }
    return p;
}
void uacpi_kernel_free(void* mem) { heap::free(mem); }

// ======================= Time (TSC, no interrupts) =======================
uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
    if (g_tsc_per_us == 0) return 0;
    return ((read_timestamp_counter() - g_tsc_base) * 1000ULL) / g_tsc_per_us;
}
void uacpi_kernel_stall(uacpi_u8 usec) {
    const uint64_t target = read_timestamp_counter() + uint64_t(usec) * g_tsc_per_us;
    while (read_timestamp_counter() < target) { cpu_relax(); }
}
void uacpi_kernel_sleep(uacpi_u64 msec) {
    const uint64_t target = read_timestamp_counter() + msec * 1000ULL * g_tsc_per_us;
    while (read_timestamp_counter() < target) { cpu_relax(); }
}

// ======================= Interrupts (flags) =======================
uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
    return static_cast<uacpi_interrupt_state>(arch::save_and_disable_interrupts());
}
void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
    arch::restore_interrupts(static_cast<uint64_t>(state));
}

// ======================= Spinlocks =======================
// Ticket spinlocks (sync::SpinLock) that clear IF first, as the API asks.
// Apart from timer::monotonic_ns()'s pure TSC fallback when no PM timer port
// exists, every uACPI call runs under the big kernel lock or during the
// single-core part of boot, so these never wait; they are what keeps uACPI
// correct the day it runs outside that lock (SMP_ROADMAP.md, phase 4). Their
// rank, acpi, comes right after the kernel lock's (kernel/lock_rank.hpp).
uacpi_handle uacpi_kernel_create_spinlock(void) {
    auto* lock = static_cast<sync::SpinLock*>(heap::allocate(sizeof(sync::SpinLock)));
    if (lock != nullptr) *lock = sync::SpinLock{lock_rank::Rank::acpi};
    return lock;
}
void uacpi_kernel_free_spinlock(uacpi_handle handle) { heap::free(handle); }
uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
    const uint64_t flags = arch::save_and_disable_interrupts();
    (void)sync::acquire(*static_cast<sync::SpinLock*>(handle));
    return static_cast<uacpi_cpu_flags>(flags);
}
void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
    sync::release(*static_cast<sync::SpinLock*>(handle));
    arch::restore_interrupts(static_cast<uint64_t>(flags));
}

// ======================= Mutexes =======================
// The kernel cannot sleep inside a call, so a contended mutex spins until its
// timeout. Under the big kernel lock it is never contended: whoever holds it is
// inside uACPI, and so holds the kernel lock this core would need to get there.
// If an infinite wait outlasts kMutexStallNs anyway, two cores are waiting on
// each other; a panic says so instead of hanging both.
uacpi_handle uacpi_kernel_create_mutex(void) {
    Mutex* mutex = static_cast<Mutex*>(heap::allocate(sizeof(Mutex)));
    if (mutex != nullptr) mutex->locked = 0;
    return mutex;
}
void uacpi_kernel_free_mutex(uacpi_handle handle) { heap::free(handle); }
uacpi_status uacpi_kernel_acquire_mutex(uacpi_handle handle, uacpi_u16 timeout_ms) {
    Mutex* mutex = static_cast<Mutex*>(handle);
    const uint64_t start = uacpi_kernel_get_nanoseconds_since_boot();
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&mutex->locked, &expected, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return UACPI_STATUS_OK;
        }
        const uint64_t waited = uacpi_kernel_get_nanoseconds_since_boot() - start;
        if (timeout_ms != 0xFFFF && waited >= uint64_t(timeout_ms) * 1000000ULL) {
            return UACPI_STATUS_TIMEOUT;
        }
        if (timeout_ms == 0xFFFF && waited >= kMutexStallNs) {
            panic("uacpi: a mutex wait did not end; two cores wait on each other");
        }
        arch::lock_spin_hint();
    }
}
void uacpi_kernel_release_mutex(uacpi_handle handle) {
    __atomic_store_n(&static_cast<Mutex*>(handle)->locked, 0u, __ATOMIC_RELEASE);
}

// ======================= Events (semaphores) =======================
uacpi_handle uacpi_kernel_create_event(void) {
    Event* e = static_cast<Event*>(heap::allocate(sizeof(Event)));
    if (e) e->count = 0;
    return e;
}
void uacpi_kernel_free_event(uacpi_handle h) { heap::free(h); }
void uacpi_kernel_signal_event(uacpi_handle h) {
    if (h) __atomic_add_fetch(&static_cast<Event*>(h)->count, 1u, __ATOMIC_RELEASE);
}
void uacpi_kernel_reset_event(uacpi_handle h) {
    if (h) __atomic_store_n(&static_cast<Event*>(h)->count, 0u, __ATOMIC_RELEASE);
}
uacpi_bool uacpi_kernel_wait_for_event(uacpi_handle h, uacpi_u16 timeout_ms) {
    Event* e = static_cast<Event*>(h);
    // A timeout of 0xFFFF means forever. Nothing in the kernel signals an event
    // from another context while this one spins, so "forever" ends only if the
    // count is already there.
    const uint64_t deadline = uacpi_kernel_get_nanoseconds_since_boot()
                              + uint64_t(timeout_ms) * 1000000ULL;
    for (;;) {
        uint32_t count = __atomic_load_n(&e->count, __ATOMIC_ACQUIRE);
        while (count != 0) {
            if (__atomic_compare_exchange_n(&e->count, &count, count - 1, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                return UACPI_TRUE;
            }
        }
        if (timeout_ms != 0xFFFF &&
            uacpi_kernel_get_nanoseconds_since_boot() >= deadline) return UACPI_FALSE;
        cpu_relax();
    }
}

// ======================= Thread id =======================
// The kernel thread running this, which uACPI keys its recursive locks on.
// During boot there is none yet: then each core is its own thread, named by a
// small number no Thread pointer can take.
uacpi_thread_id uacpi_kernel_get_thread_id(void) {
    process::Thread* thread = process::current_thread();
    if (thread != nullptr) {
        return reinterpret_cast<uacpi_thread_id>(thread);
    }
    return reinterpret_cast<uacpi_thread_id>(static_cast<uintptr_t>(arch::cpu_index()) + 1);
}

// ======================= Firmware request =======================
uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request* req) {
    switch (req->type) {
        case UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT:
            console::printf("uacpi: AML breakpoint\n");
            break;
        case UACPI_FIRMWARE_REQUEST_TYPE_FATAL:
            console::printf("uacpi: AML fatal type=%u code=%u arg=%llu\n",
                            unsigned(req->fatal.type), unsigned(req->fatal.code),
                            (unsigned long long)req->fatal.arg);
            break;
    }
    return UACPI_STATUS_OK;
}

// ======================= Interrupt handler (SCI) =======================
// El SCI es level-triggered / active-low por spec ACPI. Se rutea por el IOAPIC
// (que ya descubre la MADT), con fallback al PIC si la GSI entra en 0..15 y no
// hay IOAPIC. Un solo slot: alcanza para el unico SCI.
uacpi_status uacpi_kernel_install_interrupt_handler(
        uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle ctx,
        uacpi_handle* out_handle) {
    if (g_sci_handler) return UACPI_STATUS_ALREADY_EXISTS;
    g_sci_handler = handler;
    g_sci_ctx = ctx;
    g_sci_irq = irq;

    bool routed = false;
    if (ioapic::ready()) {
        routed = ioapic::route_gsi(irq, ioapic::Polarity::active_low,
                                   ioapic::Trigger::level, sci_trampoline) != 0;
    } else if (irq < 16) {
        routed = arch::register_irq_handler(uint8_t(irq), sci_trampoline);
        if (routed) {
            arch::enable_irq(uint8_t(irq));
        }
    }
    if (!routed) {
        g_sci_handler = nullptr;
        g_sci_ctx = nullptr;
        return UACPI_STATUS_INTERNAL_ERROR;
    }
    *out_handle = reinterpret_cast<uacpi_handle>(uintptr_t(irq) + 1);
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler, uacpi_handle) {
    // TODO: arch no expone unregister_irq_handler todavia.
    g_sci_handler = nullptr;
    g_sci_ctx = nullptr;
    return UACPI_STATUS_OK;
}

// ======================= Trabajo diferido (GPE / Notify) =======================
// PRIMER CORTE: ejecutar sincrono. Correcto para monocore no-preemptivo mientras
// no se llame desde contexto de IRQ con locks tomados. Reemplazar por una cola
// diferida real (kthread / softirq) antes de habilitar GPEs pesados.
uacpi_status uacpi_kernel_schedule_work(uacpi_work_type, uacpi_work_handler handler, uacpi_handle ctx) {
    handler(ctx);
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    return UACPI_STATUS_OK; // sincrono: nada pendiente
}

} // extern "C"

namespace timer {

// --- Reloj de pared ---------------------------------------------------------
//
// Dos fuentes, y cual es la buena depende de donde corra el kernel. El TSC
// cuenta ciclos del procesador real; el PM timer de la ACPI es un contador del
// chipset a 3.579545 MHz. En metal desnudo miden lo mismo. Adentro de un
// hipervisor no: el tiempo de la maquina virtual no es el del reloj de pared
// del host, y el PM timer es el que va con el primero -- que es tambien el que
// mueve a los devices emulados. Ver timer::adopt_pm_timer() en timer.hpp.
//
// El acumulador no es reentrante. Alcanza mientras los syscalls corran con
// IF=0 (nadie puede entrar dos veces) y haya un solo core planificando; cuando
// Monotonic wall clock over the 32-bit ACPI PM timer. Protected by its own
// leaf spinlock (Rank::timer) so klog, the scheduler and unlocked clock
// syscalls can read monotonic time concurrently from any core.
uint16_t g_pm_port = 0;
uint32_t g_pm_last = 0;
uint64_t g_pm_ticks = 0;     // accumulated ticks since adoption, wrap-free
uint64_t g_pm_epoch_ns = 0;  // TSC timestamp at adoption, to avoid jumping
constinit sync::SpinLock g_pm_timer_lock{lock_rank::Rank::timer};

uint64_t pm_timer_ns(uint16_t port) {
    sync::ScopedInterruptsOffLock guard(g_pm_timer_lock);
    sync::assert_held(g_pm_timer_lock, "timer::pm_timer_ns");
    const uint32_t raw = in32(port);
    g_pm_ticks += static_cast<uint32_t>(raw - g_pm_last);
    g_pm_last = raw;
    // Split into whole seconds and remainder: ticks * 1e9 overflows uint64
    // after about an hour and a half of uptime.
    const uint64_t seconds = g_pm_ticks / acpi::kPmTimerHz;
    const uint64_t remainder = g_pm_ticks % acpi::kPmTimerHz;
    return g_pm_epoch_ns + seconds * 1000000000ull +
           (remainder * 1000000000ull) / acpi::kPmTimerHz;
}

void calibrate_monotonic() {
    calibrate_tsc();
}

void adopt_pm_timer() {
    if (g_pm_port != 0) {
        return;
    }
    if (!acpi::ready() || acpi::pm_timer_port() == 0) {
        console::printf("timer: no ACPI PM timer, the wall clock stays on the TSC\n");
        return;
    }
    // Con 24 bits el contador da la vuelta cada 4,7 s y no hay forma honesta de
    // saber cuantas dio si nadie lo leyo en ese rato. Mejor el TSC, que podra
    // irse de ritmo pero no pierde tiempo de golpe.
    if (!acpi::pm_timer_is_32bit()) {
        console::printf("timer: 24-bit ACPI PM timer (0x%x), the wall clock stays on the TSC\n",
                        static_cast<unsigned>(acpi::pm_timer_port()));
        return;
    }

    {
        sync::ScopedInterruptsOffLock guard(g_pm_timer_lock);
        g_pm_epoch_ns = uacpi_kernel_get_nanoseconds_since_boot();
        g_pm_last = acpi::pm_timer_read();
        g_pm_ticks = 0;
        __atomic_store_n(&g_pm_port, acpi::pm_timer_port(), __ATOMIC_RELEASE);
    }
    console::printf("timer: wall clock from the ACPI PM timer (0x%x, 32 bits)\n",
                    static_cast<unsigned>(__atomic_load_n(&g_pm_port, __ATOMIC_ACQUIRE)));
}

uint64_t monotonic_ns() {
    const uint16_t port = __atomic_load_n(&g_pm_port, __ATOMIC_ACQUIRE);
    if (port != 0) {
        return pm_timer_ns(port);
    }
    return uacpi_kernel_get_nanoseconds_since_boot();
}

uint64_t monotonic_ms() {
    return monotonic_ns() / 1000000ull;
}

uint32_t tsc_khz() {
    // g_tsc_per_us ES la frecuencia en MHz por construccion (ticks del TSC en
    // un microsegundo), asi que los kHz son eso por mil. El calibrado fuerza un
    // minimo de 1 para no dividir por cero; ese valor de relleno no es una
    // velocidad real y se reporta como "sin calibrar".
    if (g_tsc_per_us <= 1) {
        return 0;
    }
    return static_cast<uint32_t>(g_tsc_per_us * 1000ull);
}
} // namespace timer
