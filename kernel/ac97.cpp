#include "kernel/ac97.hpp"

#include <stddef.h>
#include <stdint.h>

#include "arch/x86/io.hpp"
#include "kernel/audio.hpp"
#include "kernel/audio_device.hpp"
#include "kernel/console.hpp"
#include "kernel/dma.hpp"
#include "kernel/inventory.hpp"
#include "kernel/iommu.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/pci.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/pnp.hpp"
#include "kernel/process.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "abi/savanxp_abi.h"

namespace {

using namespace arch::x86::port_io;

// --- Formato fijo del ABI ----------------------------------------------------
// AC'97 corre nativamente a 48 kHz, asi que el formato fijo del ABI (S16 estereo
// 48 kHz) es exactamente el rate nativo del DAC frontal: sin VRA ni resampling.
constexpr uint32_t kSampleRateHz = 48000u;
constexpr uint32_t kChannels = 2u;
constexpr uint32_t kBitsPerSample = 16u;
constexpr uint32_t kFrameBytes = 4u;      // 2 canales * 16 bits
constexpr uint32_t kPeriodBytes = 4096u;  // ~21 ms por periodo

// El Buffer Descriptor List del hardware tiene 32 entradas fijas; CIV/LVI son
// indices de 5 bits que envuelven en 32. Usamos las 32 ranuras para que el wrap
// por hardware coincida con el nuestro, pero limitamos cuantos periodos dejamos
// en vuelo (kMaxInFlight) para acotar la latencia a ~170 ms en vez de ~680 ms.
constexpr uint32_t kRingSlots = 32u;
constexpr uint32_t kMaxInFlight = 8u;
// Colchon inicial de periodos de silencio encolados al preparar el stream. El
// productor (Doom) alimenta "lo que paso en tiempo real" por frame; sin colchon
// el ring se vacia entre rafagas y el DMA hace underrun (audio robotico). Como
// en regimen alimentacion == consumo, este offset persiste y absorbe el jitter.
constexpr uint32_t kPrimePeriods = 4u;
constexpr uint32_t kRingBytes = kRingSlots * kPeriodBytes;
// buffer_bytes del ABI es un hint de "cuanto bufferear por delante", no el ring
// fisico. Publicamos 4 periodos (igual que virtio) para que los consumidores que
// lo usan para dimensionar su escritura (audiotest) reciban un valor razonable;
// el ring DMA real es mucho mas grande y lo maneja el driver internamente.
constexpr uint32_t kAdvertisedBufferBytes = 4u * kPeriodBytes;

// --- Registros del mixer (NAM, Native Audio Mixer) ---------------------------
constexpr uint16_t kNamReset = 0x00u;
constexpr uint16_t kNamMasterVolume = 0x02u;
constexpr uint16_t kNamPcmOutVolume = 0x18u;

// --- Registros del bus master (NABM, Native Audio Bus Master) ----------------
// Caja del stream PCM OUT: base 0x10 dentro del NABM.
constexpr uint16_t kPoBdbar = 0x10u;  // dword: base fisica del BDL
constexpr uint16_t kPoCiv = 0x14u;    // byte:  current index value (RO)
constexpr uint16_t kPoLvi = 0x15u;    // byte:  last valid index (RW)
constexpr uint16_t kPoSr = 0x16u;     // word:  status
constexpr uint16_t kPoCr = 0x1Bu;     // byte:  control
constexpr uint16_t kGlobCnt = 0x2Cu;  // dword: control global
constexpr uint16_t kGlobSta = 0x30u;  // dword: status global

constexpr uint8_t kCrRunPause = 0x01u;   // RPBM: 1=corriendo
constexpr uint8_t kCrReset = 0x02u;      // RR: reset de registros del stream
constexpr uint16_t kSrStatusClear = 0x1Cu;  // bits RWC de status (LVBCI/BCIS/FIFOE)
constexpr uint32_t kGlobCntColdReset = 1u << 1;
constexpr uint32_t kGlobStaPrimaryReady = 1u << 8;
// Este driver reproduce por polling de CIV y NO registra un IRQ de AC'97. Por eso
// las entradas del BDL NO llevan el bit IOC (interrupt-on-completion): con IOC, la
// reproduccion continua dispararia una interrupcion por periodo que nadie atiende
// (tormenta de IRQ -> ~15x mas lento). CIV avanza igual sin IOC.
constexpr uint16_t kBdlControlNone = 0x0000u;

constexpr uint32_t kResetSpins = 50000000u;

struct [[gnu::packed]] BdlEntry {
    uint32_t address;    // direccion fisica del buffer (alineada a 2 bytes)
    uint16_t samples;    // cantidad de samples de 16 bits en el buffer
    uint16_t control;    // bit15 IOC, bit14 BUP
};

pci::DeviceInfo g_pci = {};
uint16_t g_nam_base = 0;   // Mixer I/O base (BAR0)
uint16_t g_nabm_base = 0;  // Bus master I/O base (BAR1)

dma::Context g_dma_ctx;
dma::Buffer g_dma_buf = {};
volatile BdlEntry* g_bdl = nullptr;  // 32 entries at the start of the DMA region
uint8_t* g_buffers = nullptr;        // 32 period buffers of kPeriodBytes
uint64_t g_buffers_dev = 0;          // Device (IOMMU or physical) base of buffers

savanxp_audio_info g_info = {};
uint32_t g_head = 0;       // proxima ranura del BDL a llenar
uint32_t g_tail = 0;       // ranura mas vieja aun no consumida por el hardware
uint32_t g_in_flight = 0;  // periodos entregados al hardware sin consumir
uint32_t g_underruns = 0;  // veces que el ring se vacio durante la reproduccion
// Instrumentacion de la alimentacion, en el mismo espiritu que las lineas
// windowd-stats: y timer-stats:. El productor de audio es un programa de
// userland que escribe "lo que paso en tiempo real" una vez por frame, asi que
// lo que se rompe cuando el scheduler o el reloj cambian no es el driver sino el
// RITMO con que le llega el dato. Sin medirlo desde adentro, un audio
// entrecortado se diagnostica adivinando.
uint32_t g_submitted = 0;      // periodos aceptados desde el ultimo reporte
uint64_t g_submitted_bytes = 0;// bytes aceptados: un periodo puede ir a medias
uint32_t g_dropped = 0;        // periodos descartados por ring lleno
uint64_t g_last_write_ms = 0;  // reloj de la ultima escritura del productor
uint32_t g_max_gap_ms = 0;     // hueco mas largo entre dos escrituras
uint64_t g_report_start_ms = 0;
bool g_ready = false;
bool g_prepared = false;   // motor DMA preparado para la sesion de escritura actual

inline void compiler_barrier() {
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

// The first AC'97 controller matched by central PnP and held by no other
// driver, with Intel ICH I/O BARs 0 and 1.
bool find_controller(pci::DeviceInfo& out) {
    size_t from = 0;
    size_t index = 0;
    pci::DeviceInfo info = {};
    while (pnp::find_pci_device("ac97", from, info, index)) {
        from = index + 1;
        if ((info.bar[0] & 0x1u) != 0 && (info.bar[1] & 0x1u) != 0) {
            out = info;
            return true;
        }
    }
    return false;
}

bool map_io_bars() {
    pci::BarInfo nam = {};
    pci::BarInfo nabm = {};
    if (!pci::bar_info(g_pci, 0, nam) || !pci::bar_info(g_pci, 1, nabm)) {
        return false;
    }
    if (!nam.present || !nam.io_space || !nabm.present || !nabm.io_space) {
        return false;
    }
    if (!inventory::pci_claim_bar(g_pci, nam) || !inventory::pci_claim_bar(g_pci, nabm)) {
        return false;
    }
    g_nam_base = static_cast<uint16_t>(nam.base);
    g_nabm_base = static_cast<uint16_t>(nabm.base);
    return g_nam_base != 0 && g_nabm_base != 0;
}

// Command register (offset 0x04): bit0 I/O space, bit2 bus master enable.
constexpr uint8_t kPciCommandOffset = 0x04u;
constexpr uint16_t kPciCommandIo = 0x0001u;
constexpr uint16_t kPciCommandBusMaster = 0x0004u;

uint16_t pci_command() {
    return pci::read_config_u16(g_pci.bus, g_pci.slot, g_pci.function, kPciCommandOffset);
}

void set_pci_command(uint16_t command) {
    pci::write_config_u16(g_pci.bus, g_pci.slot, g_pci.function, kPciCommandOffset, command);
}

// Saca al controlador del cold reset y espera a que el codec primario reporte
// listo. Sin esto los registros del mixer devuelven basura.
bool cold_reset_and_wait_codec() {
    const uint32_t control = in32(static_cast<uint16_t>(g_nabm_base + kGlobCnt));
    out32(static_cast<uint16_t>(g_nabm_base + kGlobCnt), control | kGlobCntColdReset);

    for (uint32_t spin = 0; spin < kResetSpins; ++spin) {
        if ((in32(static_cast<uint16_t>(g_nabm_base + kGlobSta)) & kGlobStaPrimaryReady) != 0) {
            return true;
        }
        compiler_barrier();
    }
    return false;
}

void unmute_mixer() {
    // Reset del mixer y volumenes al maximo sin mute (0x0000 = 0 dB, bit15 mute
    // en 0). Cubrimos master y PCM-out; el resto queda en su default.
    out16(static_cast<uint16_t>(g_nam_base + kNamReset), 0x0000u);
    out16(static_cast<uint16_t>(g_nam_base + kNamMasterVolume), 0x0000u);
    out16(static_cast<uint16_t>(g_nam_base + kNamPcmOutVolume), 0x0000u);
}

// Detiene el motor DMA y resetea sus registros de indice (RR solo aplica con el
// bus master parado). Deja CIV/LVI/SR en cero.
void halt_engine() {
    out8(static_cast<uint16_t>(g_nabm_base + kPoCr), 0x00u);
    for (uint32_t spin = 0; spin < kResetSpins; ++spin) {
        if ((in8(static_cast<uint16_t>(g_nabm_base + kPoCr)) & kCrRunPause) == 0) {
            break;
        }
        compiler_barrier();
    }
    out8(static_cast<uint16_t>(g_nabm_base + kPoCr), kCrReset);
    for (uint32_t spin = 0; spin < kResetSpins; ++spin) {
        if ((in8(static_cast<uint16_t>(g_nabm_base + kPoCr)) & kCrReset) == 0) {
            break;
        }
        compiler_barrier();
    }
}

// Reclama las ranuras que el hardware ya termino de reproducir. CIV apunta al
// buffer que se esta procesando ahora, asi que todo lo anterior (desde g_tail)
// esta consumido.
void reclaim_consumed() {
    const uint8_t civ = in8(static_cast<uint16_t>(g_nabm_base + kPoCiv));
    while (g_in_flight > 0 && g_tail != civ) {
        g_tail = (g_tail + 1u) & (kRingSlots - 1u);
        --g_in_flight;
    }
}

void set_bdl_descriptor(uint32_t index, uint32_t byte_count) {
    volatile BdlEntry& entry = g_bdl[index];
    entry.address = static_cast<uint32_t>(g_buffers_dev + static_cast<uint64_t>(index) * kPeriodBytes);
    entry.samples = static_cast<uint16_t>(byte_count / sizeof(int16_t));
    entry.control = kBdlControlNone;
}

// OJO con el tipo de `user_buffer`: es una direccion de userland completa, de
// 64 bits. Estuvo declarada uint32_t y el truncado no se notaba porque todo
// buffer de audio venia de la imagen ELF o de la BSS (por debajo de 4 GiB).
// Desde que el malloc de userland crece con arenas respaldadas por secciones,
// el buffer puede vivir en una vista mapeada en kSectionViewBase (64 GiB):
// truncar ahi da una direccion basura, copy_from_user falla, audio_write
// devuelve EINVAL y el cliente (Doom) apaga su audio para toda la sesion.
// OJO con el tipo de `user_buffer`: es una direccion de userland completa, de
// 64 bits. Estuvo declarada uint32_t y el truncado no se notaba porque todo
// buffer de audio venia de la imagen ELF o de la BSS (por debajo de 4 GiB).
// Desde que el malloc de userland crece con arenas respaldadas por secciones,
// el buffer puede vivir en una vista mapeada en kSectionViewBase (64 GiB):
// truncar ahi da una direccion basura, copy_from_user falla, audio_write
// devuelve EINVAL y el cliente (Doom) apaga su audio para toda la sesion.
bool copy_period(uint64_t user_buffer, uint32_t byte_count) {
    uint8_t* destination = g_buffers + static_cast<size_t>(g_head) * kPeriodBytes;
    if (!process::copy_from_user(destination, user_buffer, byte_count)) {
        return false;
    }
    // La ganancia maestra se aplica aca, sobre el PCM ya en memoria del
    // kernel: el backend no copia de mas y a 100 el periodo ni se recorre.
    audio::apply_playback_gain(destination, byte_count);
    set_bdl_descriptor(g_head, byte_count);
    return true;
}

// Publishes `lvi` as the last valid index and (re)starts the DMA engine:
// clears RWC status bits and ensures RPBM is set.
void publish(uint8_t lvi) {
    g_dma_ctx.sync(g_dma_buf, dma::SyncDirection::to_device);
    out8(static_cast<uint16_t>(g_nabm_base + kPoLvi), lvi);
    out16(static_cast<uint16_t>(g_nabm_base + kPoSr), kSrStatusClear);
    const uint8_t control = in8(static_cast<uint16_t>(g_nabm_base + kPoCr));
    if ((control & kCrRunPause) == 0) {
        out8(static_cast<uint16_t>(g_nabm_base + kPoCr), static_cast<uint8_t>(control | kCrRunPause));
    }
}

// Encola kPrimePeriods de silencio para arrancar con un colchon de audio.
void prime_silence() {
    uint8_t last = 0;
    for (uint32_t i = 0; i < kPrimePeriods; ++i) {
        memset(g_buffers + static_cast<size_t>(g_head) * kPeriodBytes, 0, kPeriodBytes);
        set_bdl_descriptor(g_head, kPeriodBytes);
        last = static_cast<uint8_t>(g_head);
        g_head = (g_head + 1u) & (kRingSlots - 1u);
        ++g_in_flight;
    }
    publish(last);
}

// --- Backend audio::Backend --------------------------------------------------

bool ac97_ready() {
    return g_ready;
}

bool ac97_get_info(savanxp_audio_info& info) {
    if (!g_ready) {
        return false;
    }
    info = g_info;
    return true;
}

bool ac97_configure() {
    if (!g_ready) {
        return false;
    }
    if (g_prepared) {
        return true;
    }

    halt_engine();
    memset(const_cast<BdlEntry*>(g_bdl), 0, sizeof(BdlEntry) * kRingSlots);
    out32(static_cast<uint16_t>(g_nabm_base + kPoBdbar), static_cast<uint32_t>(g_dma_buf.device_address));
    g_head = 0;
    g_tail = 0;
    g_in_flight = 0;
    g_underruns = 0;
    g_submitted = 0;
    g_submitted_bytes = 0;
    g_dropped = 0;
    g_max_gap_ms = 0;
    g_last_write_ms = 0;
    g_report_start_ms = 0;
    prime_silence();
    g_prepared = true;
    return true;
}

// Cada cuantos periodos aceptados sale la linea de estadisticas. 512 periodos
// son ~11 s de audio: bastante para promediar y poco para ver una racha mala.
constexpr uint32_t kStatsPeriodCount = 512u;

// Mide el hueco entre escrituras del productor y reporta cada tanto. El hueco
// es la mitad interesante: el ring aguanta ~170 ms, asi que un maximo por
// encima de eso explica solo un underrun.
void account_write() {
    const uint64_t now = timer::monotonic_ms();
    if (g_last_write_ms != 0 && now > g_last_write_ms) {
        const uint32_t gap = static_cast<uint32_t>(now - g_last_write_ms);
        if (gap > g_max_gap_ms) {
            g_max_gap_ms = gap;
        }
    }
    g_last_write_ms = now;
    if (g_report_start_ms == 0) {
        g_report_start_ms = now;
        return;
    }
    if (g_submitted < kStatsPeriodCount) {
        return;
    }
    console::printf(
        "ac97-stats: real=%u ms periods=%u audio=%u ms drops=%u underruns=%u max_gap=%u ms\n",
        static_cast<unsigned>(now - g_report_start_ms),
        static_cast<unsigned>(g_submitted),
        static_cast<unsigned>((g_submitted_bytes * 1000ull) / (kSampleRateHz * kFrameBytes)),
        static_cast<unsigned>(g_dropped),
        static_cast<unsigned>(g_underruns),
        static_cast<unsigned>(g_max_gap_ms));
    g_submitted = 0;
    g_submitted_bytes = 0;
    g_dropped = 0;
    g_underruns = 0;
    g_max_gap_ms = 0;
    g_report_start_ms = now;
}

int ac97_submit_period(uint64_t user_buffer, uint32_t byte_count) {
    if (!g_ready || !g_prepared) {
        return -static_cast<int>(SX_ENODEV);
    }
    if (byte_count == 0 || byte_count > kPeriodBytes || (byte_count % kFrameBytes) != 0) {
        return -static_cast<int>(SX_EINVAL);
    }

    reclaim_consumed();

    // No bloqueante: si el ring esta lleno, descartar este periodo en vez de
    // esperar. Bloquear aca seria un spin con interrupciones deshabilitadas (los
    // syscalls corren con IRQ off) que congelaria el timer y, con el, el reloj
    // del guest; el productor se guia por ese reloj para dosificar, asi que
    // colapsaria a casi-cero (underfeed catastrofico). Con el colchon y la
    // alimentacion en tiempo real, "lleno" casi nunca ocurre; un descarte
    // ocasional es un glitch inaudible, mejor que congelar el reloj.
    if (g_in_flight >= kMaxInFlight) {
        ++g_dropped;
        account_write();
        return 0;
    }

    // Si el ring quedo vacio (underrun por un hipo del productor), reinyectar el
    // colchon de silencio antes del dato real para no reproducir al borde y
    // volver a hacer underrun al siguiente hipo.
    if (g_in_flight == 0) {
        ++g_underruns;
        prime_silence();
    }

    if (!copy_period(user_buffer, byte_count)) {
        return -static_cast<int>(SX_EINVAL);
    }

    const uint8_t new_lvi = static_cast<uint8_t>(g_head);
    g_head = (g_head + 1u) & (kRingSlots - 1u);
    ++g_in_flight;

    publish(new_lvi);
    ++g_submitted;
    g_submitted_bytes += byte_count;
    account_write();
    return 0;
}

void ac97_stop() {
    if (!g_ready) {
        return;
    }
    halt_engine();
    if (g_underruns != 0 || g_dropped != 0) {
        console::printf("ac97: stop with %u underruns and %u drops since the last report\n",
                        static_cast<unsigned>(g_underruns), static_cast<unsigned>(g_dropped));
    }
    g_head = 0;
    g_tail = 0;
    g_in_flight = 0;
    g_prepared = false;
}

// AC97 has no capture backend; absent callbacks report ENODEV.
const audio::Backend g_backend = {
    .ready = [](void*) { return ac97_ready(); },
    .get_info = [](void*, savanxp_audio_info& info) { return ac97_get_info(info); },
    .configure = [](void*) { return ac97_configure(); },
    .submit_period = [](void*, uint64_t u, uint32_t n) { return ac97_submit_period(u,n); },
    .stop = [](void*) { ac97_stop(); },
    .capture_ready = nullptr,
    .capture_configure = nullptr,
    .capture_read_period = nullptr,
    .capture_stop = nullptr,
    .pci_id = [](void*) -> uint32_t {
        return g_ready ? inventory::pci_id(g_pci.bus, g_pci.slot, g_pci.function) : 0u;
    },
};

/* ---- start and stop (docs/kernel/DRIVER_LIFECYCLE.md) ---------------------
 *
 * start() takes the controller in stages, each pushing onto g_acquired how
 * to give back what it took; a failed stage unwinds exactly that, and stop()
 * unwinds the rest once quiesce() has proved the DMA engine halted. A stream
 * is set up later by ac97_configure(), as before. */

constexpr char kDriverName[] = "ac97";
// claim, registers, codec, buffers, engine.
constexpr unsigned kStartStages = 5;
// PCM out status: DMA controller halted.
constexpr uint16_t kSrDmaHalted = 0x0001u;

lifecycle::Acquired g_acquired;
bool g_started = false;
// Set while a failed start unwinds: the function is then given back as a
// failed start, not as a clean stop.
bool g_start_failing = false;

void release_function(void*) {
    if (g_start_failing) {
        (void)inventory::pci_release_failed(g_pci, kDriverName);
    } else {
        (void)inventory::pci_release(g_pci, kDriverName);
    }
    g_nam_base = 0;
    g_nabm_base = 0;
}

void ac97_dma_fault(void*, uint16_t, uint64_t device_address, bool write) {
    g_ready = false;
    g_prepared = false;
    if (g_nabm_base != 0) {
        halt_engine();
    }
    set_pci_command(static_cast<uint16_t>(pci_command() & ~kPciCommandBusMaster));
    iommu::block(g_pci);
    inventory::pci_failed(g_pci);
    console::printf("ac97: DMA %s fault at 0x%llx; controller stopped and blocked\n",
        write ? "write" : "read", device_address);
}

void release_buffers(void*) {
    if (g_dma_buf.valid()) {
        g_dma_ctx.free(g_dma_buf);
    }
    if (g_dma_ctx.active()) {
        g_dma_ctx.shutdown(true);
    }
    g_bdl = nullptr;
    g_buffers = nullptr;
    g_buffers_dev = 0;
}

bool stage_failed(unsigned stage, const char* name) {
    if (!lifecycle::injected(kDriverName, stage)) {
        return false;
    }
    console::printf("ac97: start stage %u (%s) failed by injection\n", stage, name);
    return true;
}

// The controller's registers, its codec, its DMA memory and its PCM out
// engine, in that order. False with everything given back; the controller
// is left alone if another driver holds it.
bool start(const pci::DeviceInfo& controller) {
    g_pci = controller;
    g_ready = false;
    g_prepared = false;
    g_head = 0;
    g_tail = 0;
    g_in_flight = 0;

    unsigned stage = 1;
    // Taken from here on; started once the codec answers and DMA is set.
    if (stage_failed(stage, "claim") || !inventory::pci_claim(g_pci, kDriverName)) {
        return false;
    }
    bool ok = g_acquired.push("claim", &release_function, nullptr);
    if (ok) {
        ++stage;
        ok = !stage_failed(stage, "registers");
        if (ok && !map_io_bars()) {
            console::write_line("ac97: I/O BARs missing or invalid");
            ok = false;
        }
        if (ok) {
            set_pci_command(static_cast<uint16_t>(pci_command() | kPciCommandIo));
        }
    }
    if (ok) {
        ++stage;
        ok = !stage_failed(stage, "codec");
        if (ok && !cold_reset_and_wait_codec()) {
            console::write_line("ac97: the primary codec never reported ready");
            ok = false;
        }
        if (ok) {
            unmute_mixer();
        }
    }
    if (ok) {
        // The BDL (256 bytes) and 32 buffers of kPeriodBytes allocated via
        // dma::Context with 32-bit DMA constraints (and per-device IOMMU
        // domain when translation is enabled). The BDL takes the first page
        // and the buffers start on the next, so each one is page aligned.
        ++stage;
        ok = !stage_failed(stage, "buffers") && g_acquired.push("buffers", &release_buffers, nullptr);
        if (ok) {
            const uint64_t needed_bytes = memory::kPageSize + kRingBytes;
            if (!g_dma_ctx.initialize(g_pci, &ac97_dma_fault, nullptr) ||
                !g_dma_ctx.allocate(needed_bytes, dma::Constraints::dma32(), dma::kDeviceReads, g_dma_buf)) {
                console::write_line("ac97: could not allocate DMA memory");
                ok = false;
            }
        }
    }
    if (ok) {
        ++stage;
        ok = !stage_failed(stage, "engine");
        if (ok) {
            g_bdl = reinterpret_cast<volatile BdlEntry*>(g_dma_buf.cpu_address);
            g_buffers = static_cast<uint8_t*>(g_dma_buf.cpu_address) + memory::kPageSize;
            g_buffers_dev = g_dma_buf.device_address + memory::kPageSize;
            memset(const_cast<BdlEntry*>(g_bdl), 0, sizeof(BdlEntry) * kRingSlots);
            set_pci_command(static_cast<uint16_t>(pci_command() | kPciCommandBusMaster));
            halt_engine();
            out32(static_cast<uint16_t>(g_nabm_base + kPoBdbar), static_cast<uint32_t>(g_dma_buf.device_address));
        }
    }
    if (!ok) {
        console::printf("ac97: could not start at %x:%x.%u (stage %u); everything it took is given back\n",
            static_cast<unsigned>(controller.bus), static_cast<unsigned>(controller.slot),
            static_cast<unsigned>(controller.function), stage);
        g_start_failing = true;
        g_acquired.unwind();
        g_start_failing = false;
        return false;
    }

    g_info = {
        .sample_rate_hz = kSampleRateHz,
        .channels = kChannels,
        .bits_per_sample = kBitsPerSample,
        .frame_bytes = kFrameBytes,
        .period_bytes = kPeriodBytes,
        .buffer_bytes = kAdvertisedBufferBytes,
        .backend = SAVANXP_AUDIO_BACKEND_AC97,
        .flags = 0,
    };
    g_ready = true;
    g_started = true;
    inventory::pci_started(g_pci);

    console::printf(
        "ac97: ready pci=%x:%x.%u nam=0x%x nabm=0x%x pcm=%uHz/%uch/%ubit\n",
        static_cast<unsigned>(g_pci.bus),
        static_cast<unsigned>(g_pci.slot),
        static_cast<unsigned>(g_pci.function),
        static_cast<unsigned>(g_nam_base),
        static_cast<unsigned>(g_nabm_base),
        static_cast<unsigned>(kSampleRateHz),
        static_cast<unsigned>(kChannels),
        static_cast<unsigned>(kBitsPerSample)
    );
    return true;
}

// The PCM out engine halted and bus mastering off, both read back: true only
// when the controller can no longer reach memory. It raises no interrupt:
// the driver polls and no BDL entry asks for one.
bool quiesce() {
    g_ready = false;
    g_prepared = false;
    halt_engine();
    set_pci_command(static_cast<uint16_t>(pci_command() & ~kPciCommandBusMaster));
    const bool stopped = (in8(static_cast<uint16_t>(g_nabm_base + kPoCr)) & kCrRunPause) == 0;
    const bool halted = (in16(static_cast<uint16_t>(g_nabm_base + kPoSr)) & kSrDmaHalted) != 0;
    const bool no_master = (pci_command() & kPciCommandBusMaster) == 0;
    return stopped && halted && no_master && !lifecycle::quiesce_injected(kDriverName);
}

// Everything start() took given back, and what a stream leaves behind.
void forget() {
    g_acquired.unwind();
    g_started = false;
    g_head = 0;
    g_tail = 0;
    g_in_flight = 0;
}

// Quiet, then everything start() took given back. A controller that will
// not quiesce keeps all of it and is listed as failed: its buffers may still
// be read.
bool stop() {
    {
        audio_device::ScopedAudioLock guard;
        if (!g_started) {
            return true;
        }
        if (!quiesce()) {
            console::write_line("ac97: the controller did not quiesce; it keeps its buffers");
            g_dma_ctx.shutdown(false);
            inventory::pci_failed(g_pci);
            return false;
        }
        g_ready = false;
        g_prepared = false;
    }
    forget();
    return true;
}

// Surprise removal (D5): detach without touching absent hardware registers.
bool subject_remove(const pci::DeviceInfo&) {
    {
        audio_device::ScopedAudioLock guard;
        if (!g_started) {
            return true;
        }
        g_ready = false;
        g_prepared = false;
        if (g_dma_ctx.isolated()) {
            iommu::block(g_pci);
        }
    }
    forget();
    return true;
}

// A controller listed FAILED with everything kept
// (docs/kernel/DRIVER_LIFECYCLE.md#recover): its own reset (GLOB_CNT's cold
// reset held, which resets the AC-link and the codec; start() lets it go),
// then quiesce read back, which resets the PCM out engine's registers.
// Quiet, everything is given back and the controller started anew; still
// not quiet, it keeps it all.
bool recover(const pci::DeviceInfo& controller) {
    {
        audio_device::ScopedAudioLock guard;
        if (!g_started) {
            return false;
        }
        const uint32_t control = in32(static_cast<uint16_t>(g_nabm_base + kGlobCnt));
        out32(static_cast<uint16_t>(g_nabm_base + kGlobCnt), control & ~kGlobCntColdReset);
        // The reset is held for at least 1 us; each port read takes about that.
        for (uint32_t read = 0; read < 1000u; ++read) {
            (void)in32(static_cast<uint16_t>(g_nabm_base + kGlobCnt));
        }
        if (!quiesce()) {
            console::write_line("ac97: the controller is still not quiet after its reset; it keeps its buffers");
            inventory::pci_failed(g_pci);
            return false;
        }
        g_ready = false;
        g_prepared = false;
    }
    forget();
    return start(controller);
}

bool idle() {
    return !g_started && g_acquired.count() == 0 && !g_dma_buf.valid() && !g_dma_ctx.active();
}

bool bring_up() {
    // A stream as audio:: would set one up: the engine playing silence.
    return ac97_configure();
}

// One device each: the self-test's calls on that device.
bool subject_find(size_t nth, pci::DeviceInfo& device) {
    return nth == 0 && find_controller(device);
}

bool subject_bring_up(const pci::DeviceInfo&) {
    return bring_up();
}

bool subject_stop(const pci::DeviceInfo&) {
    return stop();
}

bool subject_idle(const pci::DeviceInfo&) {
    return idle();
}

const lifecycle::Subject kSubject = {
    kDriverName,
    kStartStages,
    &subject_find,
    &start,
    &subject_bring_up,
    &subject_stop,
    &subject_idle,
    nullptr,
    &recover,
    &subject_remove,
};

} // namespace

namespace ac97 {

void initialize() {
    pci::DeviceInfo controller = {};
    if (pci::ready() && find_controller(controller) && start(controller)) {
        // audio:: keeps every backend that probes.
        (void)inventory::pci_reference(controller, lifecycle::Holder::session);
    }
}

bool ready() {
    return g_ready;
}

const audio::Backend& backend() {
    return g_backend;
}

namespace {
// Prioridad media: fallback de audio cuando no hay virtio-sound (VirtualBox).
constexpr int kDriverPriority = 50;

bool driver_probe() {
    initialize();
    return ready();
}

const audio::Driver kDriver = {
    "ac97",
    kDriverPriority,
    &driver_probe,
    &backend,
};
} // namespace

const audio::Driver& driver() { return kDriver; }

const lifecycle::Subject& lifecycle_subject() { return kSubject; }

} // namespace ac97
