#include "kernel/fb_gpu.hpp"

#include <stddef.h>
#include <stdint.h>

#include "abi/savanxp_abi.h"
#include "arch/cpu.hpp"
#include "arch/x86/io.hpp"
#include "kernel/console.hpp"
#include "kernel/fb_present.hpp"
#include "kernel/framebuffer_layout.hpp"
#include "kernel/memory_type.hpp"
#include "kernel/object.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/string.hpp"
#include "kernel/vmm.hpp"

namespace fb_gpu {
namespace {

using namespace arch::x86::port_io;

constexpr uint32_t kImportedSurfaceCount = 8u;

struct ImportedSurface {
    bool in_use;
    uint32_t surface_id;
    uint32_t flags;
    uint64_t page_count;
    savanxp_fb_info info;
    object::SectionObject* section;
    void* virtual_address;
};

// Pixeles del scanout: el framebuffer lineal del firmware. Las escrituras van
// directo aca, no hay paso de "flush al dispositivo".
void* g_fb_base = nullptr;
savanxp_fb_info g_fb_info = {};
savanxp_gpu_info g_gpu_info = {};
ImportedSurface g_imported[kImportedSurfaceCount] = {};
savanxp_gpu_stats g_gpu_stats = {};

// Modo que dejo el firmware: el modo al que se vuelve.
savanxp_fb_info g_native_info = {};
// Bytes mapeados detras del scanout (la apertura de VRAM, no solo el modo
// nativo). Es el techo real de mode_fits_mapping.
uint64_t g_mapped_bytes = 0;

// --- Presenting --------------------------------------------------------------
// The buffers, the damage history and the present timeline live in
// fb_present (FB3, docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md), which says what
// a present promises. With DISPI the aperture can hold two frames: the one
// shown, chosen by the Y_OFFSET register, and the one composed into. A flip is
// that one register write; it is not tied to the monitor's refresh, so it
// keeps a half-written buffer off the screen but cannot rule out tearing.
// Double buffering is on whenever both buffers fit in what is mapped, which
// since the aperture remap includes the native mode.
fb_present::State g_present = {};

// How the scanout stores a pixel. Surfaces are XRGB8888; the final copy
// converts (FB5). The firmware's mode keeps the boot descriptor's format; a
// mode programmed through DISPI is XRGB.
framebuffer::Format g_scanout_format = framebuffer::Format::xrgb8888;

// El adaptador expone la interfaz VBE de Bochs y podemos cambiar de modo.
bool g_dispi_available = false;

// --- VBE de Bochs (dispi) ---------------------------------------------------
// Par de puertos indice/dato del "Bochs Graphics Adaptor", que implementan
// tanto la VGA estandar de QEMU (-device VGA) como VBoxVGA. Es la unica palanca
// de mode-setting cuando no hay virtio-gpu: el scanout que entrega el firmware
// es lineal pero de resolucion fija.
constexpr uint16_t kDispiIndexPort = 0x01CE;
constexpr uint16_t kDispiDataPort = 0x01CF;

constexpr uint16_t kDispiRegisterId = 0x0;
constexpr uint16_t kDispiRegisterXres = 0x1;
constexpr uint16_t kDispiRegisterYres = 0x2;
constexpr uint16_t kDispiRegisterBpp = 0x3;
constexpr uint16_t kDispiRegisterEnable = 0x4;
constexpr uint16_t kDispiRegisterVirtWidth = 0x6;
constexpr uint16_t kDispiRegisterVirtHeight = 0x7;
constexpr uint16_t kDispiRegisterXOffset = 0x8;
constexpr uint16_t kDispiRegisterYOffset = 0x9;
constexpr uint16_t kDispiRegisterVideoMemory64K = 0xa;

// Los ID validos van de ID0 a ID5; VirtualBox reporta uno de los bajos y QEMU
// el mas alto, asi que se acepta el rango entero.
constexpr uint16_t kDispiIdMin = 0xB0C0;
constexpr uint16_t kDispiIdMax = 0xB0C5;

constexpr uint16_t kDispiDisabled = 0x00;
constexpr uint16_t kDispiEnabled = 0x01;
constexpr uint16_t kDispiLfbEnabled = 0x40;

void dispi_write(uint16_t index, uint16_t value) {
    out16(kDispiIndexPort, index);
    out16(kDispiDataPort, value);
}

uint16_t dispi_read(uint16_t index) {
    out16(kDispiIndexPort, index);
    return in16(kDispiDataPort);
}

bool detect_dispi() {
    const uint16_t id = dispi_read(kDispiRegisterId);
    return id >= kDispiIdMin && id <= kDispiIdMax;
}

// The largest mode the adapter takes, read once at start-up. With GETCAPS set
// in the enable register, XRES and YRES read back the maximum instead of the
// current mode. The enabled bits are written back as they were, so the live
// scanout is not touched: the device only reprograms on a change of them.
constexpr uint16_t kDispiGetCaps = 0x02;
uint32_t g_dispi_max_width = 0;
uint32_t g_dispi_max_height = 0;

void read_dispi_caps() {
    const uint16_t enable = dispi_read(kDispiRegisterEnable);
    dispi_write(kDispiRegisterEnable, static_cast<uint16_t>(enable | kDispiGetCaps));
    g_dispi_max_width = dispi_read(kDispiRegisterXres);
    g_dispi_max_height = dispi_read(kDispiRegisterYres);
    dispi_write(kDispiRegisterEnable, static_cast<uint16_t>(enable & ~kDispiGetCaps));
}

// El firmware mapea solo el modo visible, pero detras hay toda la apertura de
// VRAM: dispi dice cuanta hay. Mapear el resto es lo que habilita el doble
// buffer en resoluciones grandes, donde dos buffers no entran en lo que dejo
// Limine.
//
// Tipo de memoria: se prefiere write-combining, que es lo que corresponde a un
// framebuffer -- escrituras en rafaga que nadie relee. El indice de IA32_PAT
// configurado asi se busca en runtime en vez de asumirlo. Si no hay ninguno se
// copia el tipo que el firmware le puso al scanout, que es lo seguro.
//
// Queda un alias: los primeros bytes de la apertura estan mapeados dos veces,
// por el firmware y por nosotros, y si elegimos WC los dos tipos difieren.
// Despues del cambio de vista no se vuelve a tocar la del firmware, y la
// consola se muda con nosotros, asi que en la practica hay un solo escritor.
// Quedo la apertura mapeada write-combining (lo deseable) o con el tipo que le
// puso el firmware al scanout (el repliegue).
bool g_aperture_write_combining = false;
// El modo activo lo programamos nosotros (y por lo tanto tiene el alto virtual
// del doble buffer), o es el que dejo el firmware y todavia no lo tocamos.
bool g_mode_configured = false;

bool remap_vram_aperture() {
    const uint64_t vram_blocks = dispi_read(kDispiRegisterVideoMemory64K);
    const uint64_t aperture_bytes = vram_blocks * 64u * 1024u;
    if (vram_blocks == 0 || aperture_bytes <= g_mapped_bytes) {
        return false;
    }

    void* const firmware_view = g_fb_base;
    const uint64_t firmware_virtual = reinterpret_cast<uint64_t>(firmware_view);
    if (firmware_virtual <= vm::hhdm_offset()) {
        return false;
    }

    uint64_t cache_flags = 0;
    const bool write_combining = vm::write_combining_page_flags(cache_flags);
    if (!write_combining && !vm::kernel_page_cache_flags(firmware_virtual, cache_flags)) {
        return false;
    }

    void* aperture = nullptr;
    if (!vm::map_kernel_device_memory(
            firmware_virtual - vm::hhdm_offset(), aperture_bytes, cache_flags, &aperture) ||
        aperture == nullptr) {
        return false;
    }

    // Confirmar que la vista nueva es de verdad la misma memoria antes de
    // confiar en ella: escribir por una y leer por la otra. Si la direccion
    // fisica que dedujimos no era la del scanout, no coinciden. El sfence esta
    // porque con write-combining la escritura puede quedar en un buffer y no
    // verse todavia desde el otro mapeo.
    auto* firmware_pixels = static_cast<volatile uint32_t*>(firmware_view);
    auto* aperture_pixels = static_cast<volatile uint32_t*>(aperture);
    const uint32_t saved = firmware_pixels[0];
    const uint32_t probe = saved ^ 0xA5A5A5A5u;
    aperture_pixels[0] = probe;
    arch::store_barrier();
    const bool aliases_same_memory = firmware_pixels[0] == probe;
    firmware_pixels[0] = saved;
    arch::store_barrier();

    if (!aliases_same_memory) {
        (void)vm::unmap_kernel_pages(
            aperture, (aperture_bytes + memory::kPageSize - 1u) / memory::kPageSize);
        return false;
    }

    g_fb_base = aperture;
    g_mapped_bytes = aperture_bytes;
    g_aperture_write_combining = write_combining;
    return true;
}

bool ready() {
    return __atomic_load_n(&g_fb_base, __ATOMIC_ACQUIRE) != nullptr && g_fb_info.bpp == 32u && g_fb_info.buffer_size != 0;
}

const savanxp_fb_info& framebuffer_info() {
    return g_fb_info;
}

void* framebuffer_address() {
    return __atomic_load_n(&g_fb_base, __ATOMIC_ACQUIRE);
}

void wait_for_idle() {}

void retire_synchronous_present(uint64_t cookie) {
    (void)fb_present::retire(g_present, cookie);
    g_gpu_stats.present_enqueued += 1u;
    g_gpu_stats.present_completed += 1u;
}

// Copia un rectangulo (en coordenadas del scanout) desde una superficie origen
// al framebuffer. source == nullptr usa el propio framebuffer como origen (no-op
// util para los flush, que aca no necesitan transferir nada al hardware).
bool blit_rect(uint64_t destination_offset, const void* source, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (!ready()) {
        return false;
    }
    if (width == 0 || height == 0 ||
        x >= g_fb_info.width || y >= g_fb_info.height ||
        width > (g_fb_info.width - x) || height > (g_fb_info.height - y)) {
        return false;
    }
    if (source == nullptr) {
        return true;
    }
    if (source_pitch < (width * sizeof(uint32_t))) {
        return false;
    }

    auto* destination = static_cast<uint8_t*>(g_fb_base) + destination_offset;
    const auto* origin = static_cast<const uint8_t*>(source);
    uint8_t* destination_origin = destination + (static_cast<uint64_t>(y) * g_fb_info.pitch) +
        (static_cast<uint64_t>(x) * sizeof(uint32_t));

    // Contiguous rows go in one copy, and another channel order is converted
    // on the way out (FB5); the destination and source pitches stay apart.
    framebuffer::copy_rect(g_scanout_format, destination_origin, g_fb_info.pitch, origin, source_pitch, width, height);
    return true;
}

// What fb_present copies from: a full source image of the screen's size.
struct CopySource {
    const uint8_t* pixels;
    uint32_t pitch;
};

bool copy_from_source(void* context, uint64_t buffer_offset, const fb_present::Rect& rect) {
    const auto* source = static_cast<const CopySource*>(context);
    if (source->pixels == nullptr) {
        return false;
    }
    const uint8_t* origin = source->pixels + (static_cast<uint64_t>(rect.y) * source->pitch) +
        (static_cast<uint64_t>(rect.x) * sizeof(uint32_t));
    return blit_rect(buffer_offset, origin, source->pitch, rect.x, rect.y, rect.width, rect.height);
}

// The presentation boundary: the copies above may be write-combining stores,
// which are weakly ordered, and the flip is a port write. The barrier is what
// the contract relies on, not whatever the I/O instruction happens to drain.
void order_stores(void*) {
    arch::store_barrier();
}

void show_buffer(void*, uint64_t buffer_offset) {
    if (g_fb_info.pitch == 0) {
        return;
    }
    dispi_write(kDispiRegisterYOffset, static_cast<uint16_t>(buffer_offset / g_fb_info.pitch));
}

fb_present::Ops ops_for(CopySource& source) {
    return {&source, &copy_from_source, &order_stores, &show_buffer};
}

bool flush() {
    return ready();
}

bool flush_rect(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    // No device to flush to: writing the framebuffer already presents. This
    // only validates the rectangle.
    return blit_rect(g_present.front_offset, nullptr, 0, x, y, width, height);
}

bool present(const void* pixels, size_t byte_count) {
    if (!ready() || pixels == nullptr || byte_count != g_fb_info.buffer_size) {
        return false;
    }
    CopySource source = {static_cast<const uint8_t*>(pixels), g_fb_info.pitch};
    if (!fb_present::present_frame(g_present, ops_for(source), g_fb_info.width, g_fb_info.height)) {
        return false;
    }
    retire_synchronous_present(0);
    return true;
}

bool present_region(const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (!ready() || pixels == nullptr || source_pitch == 0) {
        return false;
    }
    // The ioctl's contract (the same as virtio's and the console's): `pixels`
    // is the base of a whole surface and the rectangle is read at its (x, y).
    CopySource source = {static_cast<const uint8_t*>(pixels), source_pitch};
    const fb_present::Rect rect = {x, y, width, height};
    if (!fb_present::present_shown(g_present, ops_for(source), rect)) {
        return false;
    }
    retire_synchronous_present(0);
    return true;
}

bool get_info(savanxp_gpu_info& info) {
    if (!ready()) {
        return false;
    }
    info = g_gpu_info;
    return true;
}

bool get_connector_properties(savanxp_gpu_connector_properties& properties) {
    if (!ready()) {
        return false;
    }
    // No hardware cursor plane: the compositor falls back to its software
    // cursor. PARTIAL_PRESENT is announced so it uses present_surface_batch
    // with dirty rects, and MUTABLE_MODE_SETTING only when the adapter exposes
    // dispi -- with the bare framebuffer the resolution stays fixed, and the
    // largest mode is the current one.
    properties = {
        .flags = SAVANXP_GPU_CONNECTOR_FLAG_PARTIAL_PRESENT | SAVANXP_GPU_CONNECTOR_FLAG_SAFE_MODE |
            (g_dispi_available ? SAVANXP_GPU_CONNECTOR_FLAG_MUTABLE_MODE_SETTING : 0u),
        .active_scanout_id = 0,
        // The preferred mode is the native one, not the one set right now.
        .preferred_width = g_native_info.width,
        .preferred_height = g_native_info.height,
        .batch_capacity = kImportedSurfaceCount,
        .max_dirty_rects = SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS,
        .max_width = g_fb_info.width,
        .max_height = g_fb_info.height,
        .max_bytes = g_fb_info.buffer_size,
        .reserved = 0,
    };
    // With dispi, any mode under the adapter's maximum whose frame fits in
    // the mapped VRAM (apply_dispi_mode checks the same bound).
    if (g_dispi_available && g_dispi_max_width != 0 && g_dispi_max_height != 0) {
        properties.max_width = g_dispi_max_width;
        properties.max_height = g_dispi_max_height;
        properties.max_bytes = g_mapped_bytes > 0xffffffffull
            ? 0xffffffffu
            : static_cast<uint32_t>(g_mapped_bytes);
    }
    return true;
}

bool has_live_imports() {
    for (const ImportedSurface& surface : g_imported) {
        if (surface.in_use) {
            return true;
        }
    }
    return false;
}

// Techo de cualquier modo: los bytes que el mapa de memoria dice que hay
// mapeados detras del scanout. Escribir mas alla de eso saldria del mapeo.
bool mode_fits_mapping(uint32_t pitch, uint64_t height) {
    if (pitch == 0 || height == 0) {
        return false;
    }
    const uint64_t bytes = static_cast<uint64_t>(pitch) * height;
    return bytes != 0 && bytes <= g_mapped_bytes;
}

// Programa el modo por dispi y devuelve en `result` la geometria que quedo de
// verdad. Se relee del dispositivo en vez de confiar en lo pedido: la
// implementacion puede redondear el ancho virtual (o sea el pitch) o rechazar
// la resolucion sin avisar.
bool apply_dispi_mode(uint32_t width, uint32_t height, savanxp_fb_info& result) {
    // Se pide alto virtual doble de entrada: si la VRAM no da, la propia
    // implementacion lo recorta y el readback de abajo lo delata.
    dispi_write(kDispiRegisterEnable, kDispiDisabled);
    dispi_write(kDispiRegisterXres, static_cast<uint16_t>(width));
    dispi_write(kDispiRegisterYres, static_cast<uint16_t>(height));
    dispi_write(kDispiRegisterBpp, 32u);
    dispi_write(kDispiRegisterVirtWidth, static_cast<uint16_t>(width));
    dispi_write(kDispiRegisterVirtHeight, static_cast<uint16_t>(height * 2u));
    dispi_write(kDispiRegisterXOffset, 0);
    dispi_write(kDispiRegisterYOffset, 0);
    dispi_write(kDispiRegisterEnable, kDispiEnabled | kDispiLfbEnabled);

    const uint32_t actual_width = dispi_read(kDispiRegisterXres);
    const uint32_t actual_height = dispi_read(kDispiRegisterYres);
    const uint32_t actual_bpp = dispi_read(kDispiRegisterBpp);
    const uint32_t virtual_width = dispi_read(kDispiRegisterVirtWidth);

    if (actual_width != width || actual_height != height || actual_bpp != 32u) {
        return false;
    }
    // El ancho virtual manda sobre el pitch, y nunca puede ser menor al visible.
    const uint32_t pitch_pixels = virtual_width >= actual_width ? virtual_width : actual_width;
    const uint32_t pitch = static_cast<uint32_t>(pitch_pixels * sizeof(uint32_t));
    if (!mode_fits_mapping(pitch, actual_height)) {
        return false;
    }

    result = {
        .width = actual_width,
        .height = actual_height,
        .pitch = pitch,
        .bpp = 32u,
        .buffer_size = pitch * actual_height,
    };

    // Double buffering needs both: the device scanning out from the second
    // half (the virtual height) and the two buffers fitting in what is mapped,
    // so that the second one can be written.
    const uint32_t virtual_height = dispi_read(kDispiRegisterVirtHeight);
    bool double_buffered =
        virtual_height >= (actual_height * 2u) &&
        mode_fits_mapping(pitch, static_cast<uint64_t>(actual_height) * 2u);

    if (double_buffered) {
        // Test the panning before trusting it. A device that accepts the
        // virtual height but ignores Y_OFFSET would leave every flip without
        // effect and the screen frozen on one buffer, which is worse than
        // tearing. Showing the lower half for an instant falls inside the mode
        // change, while the screen is being rebuilt anyway.
        dispi_write(kDispiRegisterYOffset, static_cast<uint16_t>(actual_height));
        const bool panning_works = dispi_read(kDispiRegisterYOffset) == actual_height;
        dispi_write(kDispiRegisterYOffset, 0);
        double_buffered = panning_works;
    }

    // New buffers: whatever the back one held has nothing to do with the
    // current frame.
    fb_present::set_buffers(g_present, double_buffered, result.buffer_size);
    g_scanout_format = framebuffer::Format::xrgb8888;
    g_mode_configured = true;
    return true;
}

// A mode programmed through DISPI goes through the same check as the boot
// descriptor before publish_mode hands its geometry to the console (FB1b in
// docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md). DISPI's 32 bpp is XRGB8888.
framebuffer::Reject check_mode(const savanxp_fb_info& info) {
    boot::FramebufferInfo candidate = {};
    candidate.address = g_fb_base;
    candidate.width = info.width;
    candidate.height = info.height;
    candidate.pitch = info.pitch;
    candidate.bpp = static_cast<uint16_t>(info.bpp);
    candidate.available = true;
    candidate.delivered = true;
    candidate.memory_model = framebuffer::kMemoryModelRgb;
    candidate.red_mask_size = 8;
    candidate.red_mask_shift = 16;
    candidate.green_mask_size = 8;
    candidate.green_mask_shift = 8;
    candidate.blue_mask_size = 8;
    candidate.blue_mask_shift = 0;
    candidate.region_bytes = g_mapped_bytes;
    return framebuffer::validate(candidate).reason;
}

bool programmed_mode_valid(const savanxp_fb_info& info) {
    const framebuffer::Reject reason = check_mode(info);
    if (reason != framebuffer::Reject::none) {
        console::printf("fb_gpu: mode %ux%u pitch=%u rejected (%s)\n",
            info.width, info.height, info.pitch, framebuffer::reject_name(reason));
        return false;
    }
    return true;
}

// The mode the adapter is scanning out now, read back from its registers
// rather than from g_fb_info, which a panic may have caught mid-change.
bool read_programmed_mode(savanxp_fb_info& result) {
    const uint16_t enable = dispi_read(kDispiRegisterEnable);
    const uint32_t width = dispi_read(kDispiRegisterXres);
    const uint32_t height = dispi_read(kDispiRegisterYres);
    const uint32_t bpp = dispi_read(kDispiRegisterBpp);
    const uint32_t virtual_width = dispi_read(kDispiRegisterVirtWidth);
    if ((enable & kDispiEnabled) == 0 || bpp != 32u || width == 0 || height == 0) {
        return false;
    }
    const uint32_t pitch = (virtual_width >= width ? virtual_width : width) * 4u;
    result = {
        .width = width,
        .height = height,
        .pitch = pitch,
        .bpp = 32u,
        .buffer_size = pitch * height,
    };
    return check_mode(result) == framebuffer::Reject::none;
}

// FB4: panic() calls this with the other cores stopped and interrupts off.
// The console always writes from the start of the aperture, so that buffer is
// made the visible one, and the console gets the geometry the adapter really
// has. When the registers describe no usable mode (a panic in the middle of
// apply_dispi_mode), the firmware's mode is programmed again, single
// buffered; if even that does not read back, the console stops drawing and
// serial output is all that is left. Port I/O and plain stores only: no
// allocation, no lock, no wait. Without DISPI the firmware's scanout never
// moves, so there is nothing to do.
void emergency_console() {
    if (!g_dispi_available || g_fb_base == nullptr) {
        return;
    }
    savanxp_fb_info shown = {};
    if (!read_programmed_mode(shown)) {
        dispi_write(kDispiRegisterEnable, kDispiDisabled);
        dispi_write(kDispiRegisterXres, static_cast<uint16_t>(g_native_info.width));
        dispi_write(kDispiRegisterYres, static_cast<uint16_t>(g_native_info.height));
        dispi_write(kDispiRegisterBpp, 32u);
        dispi_write(kDispiRegisterVirtWidth, static_cast<uint16_t>(g_native_info.width));
        dispi_write(kDispiRegisterVirtHeight, static_cast<uint16_t>(g_native_info.height));
        dispi_write(kDispiRegisterEnable, kDispiEnabled | kDispiLfbEnabled);
        if (!read_programmed_mode(shown)) {
            console::detach_framebuffer();
            return;
        }
    }
    dispi_write(kDispiRegisterXOffset, 0);
    dispi_write(kDispiRegisterYOffset, 0);
    fb_present::set_buffers(g_present, false, 0);
    // A mode read back from DISPI's registers is XRGB.
    g_scanout_format = framebuffer::Format::xrgb8888;
    g_fb_info = shown;
    g_gpu_info.width = shown.width;
    g_gpu_info.height = shown.height;
    g_gpu_info.pitch = shown.pitch;
    g_gpu_info.buffer_size = shown.buffer_size;
    console::set_external_framebuffer(g_fb_base, shown, g_scanout_format);
}

void publish_mode(const savanxp_fb_info& info) {
    console::printf("fb_gpu: mode %ux%u pitch=%u, double buffer %s\n",
        info.width, info.height, info.pitch,
        g_present.double_buffered ? "yes" : "no (does not fit in the mapping)");
    g_fb_info = info;
    g_gpu_info.width = info.width;
    g_gpu_info.height = info.height;
    g_gpu_info.pitch = info.pitch;
    g_gpu_info.bpp = info.bpp;
    g_gpu_info.buffer_size = info.buffer_size;
    // Misma juntura que usa virtio-gpu: la consola cachea su propia geometria y
    // con el pitch viejo dibujaria torcido (importa en un panic despues de un
    // cambio de modo, que es cuando la consola vuelve a aparecer).
    console::set_external_framebuffer(g_fb_base, g_fb_info, g_scanout_format);
}

bool set_mode(savanxp_gpu_mode& mode) {
    if (!ready()) {
        return false;
    }
    const uint32_t requested_width = mode.width != 0 ? mode.width : g_fb_info.width;
    const uint32_t requested_height = mode.height != 0 ? mode.height : g_fb_info.height;
    if (mode.bpp != 0 && mode.bpp != 32u) {
        return false;
    }

    // Pedir el modo que ya esta puesto no es un no-op la primera vez: el que
    // dejo el firmware no tiene el alto virtual que necesita el doble buffer.
    // Sin esto el escritorio nunca lo activaria, porque el compositor arranca
    // pidiendo exactamente la resolucion nativa.
    const bool needs_initial_programming =
        g_dispi_available && !g_mode_configured && !has_live_imports();

    if (requested_width != g_fb_info.width || requested_height != g_fb_info.height ||
        needs_initial_programming) {
        // Sin dispi la resolucion es la que dejo el firmware y punto.
        if (!g_dispi_available) {
            return false;
        }
        // Mismo contrato que virtio: cambiar de modo rehace el scanout, asi que
        // no puede haber superficies importadas apuntando al anterior.
        if (has_live_imports()) {
            return false;
        }

        savanxp_fb_info applied = {};
        if (!apply_dispi_mode(requested_width, requested_height, applied) ||
            !programmed_mode_valid(applied)) {
            // Put back what was there: staying in a half-programmed mode
            // leaves the screen unusable with no way back.
            savanxp_fb_info restored = {};
            if (apply_dispi_mode(g_fb_info.width, g_fb_info.height, restored) &&
                programmed_mode_valid(restored)) {
                publish_mode(restored);
            }
            return false;
        }
        publish_mode(applied);
    }

    mode = {
        .width = g_fb_info.width,
        .height = g_fb_info.height,
        .pitch = g_fb_info.pitch,
        .bpp = g_fb_info.bpp,
        .buffer_size = g_fb_info.buffer_size,
    };
    return true;
}

ImportedSurface* imported_surface_at(uint32_t surface_id) {
    if (surface_id == 0) {
        return nullptr;
    }
    for (ImportedSurface& surface : g_imported) {
        if (surface.in_use && surface.surface_id == surface_id) {
            return &surface;
        }
    }
    return nullptr;
}

ImportedSurface* allocate_surface_slot() {
    for (uint32_t index = 0; index < kImportedSurfaceCount; ++index) {
        ImportedSurface& surface = g_imported[index];
        if (!surface.in_use) {
            memset(&surface, 0, sizeof(surface));
            surface.in_use = true;
            surface.surface_id = index + 1u;
            return &surface;
        }
    }
    return nullptr;
}

void release_imported_surface(ImportedSurface& surface) {
    if (!surface.in_use) {
        return;
    }
    if (surface.virtual_address != nullptr && surface.page_count != 0) {
        display::defer_kernel_unmap(
            surface.virtual_address,
            surface.page_count,
            surface.section != nullptr ? &surface.section->header : nullptr);
    } else if (surface.section != nullptr) {
        object::Header* header = &surface.section->header;
        object::release(header);
    }
    memset(&surface, 0, sizeof(surface));
}

bool normalize_import_info(const savanxp_gpu_surface_import& request, savanxp_fb_info& info) {
    const uint32_t width = request.width != 0 ? request.width : g_fb_info.width;
    const uint32_t height = request.height != 0 ? request.height : g_fb_info.height;
    const uint32_t bpp = request.bpp != 0 ? request.bpp : 32u;
    const uint64_t row_bytes = static_cast<uint64_t>(width) * sizeof(uint32_t);
    if (row_bytes > UINT32_MAX) {
        return false;
    }
    const uint32_t pitch = request.pitch != 0 ? request.pitch : static_cast<uint32_t>(row_bytes);
    const uint64_t required_bytes = static_cast<uint64_t>(pitch) * height;
    const uint64_t requested_buffer_size = request.buffer_size != 0
        ? request.buffer_size
        : required_bytes;

    if (width == 0 || height == 0 || bpp != 32u || pitch < row_bytes ||
        required_bytes > UINT32_MAX || requested_buffer_size > UINT32_MAX) {
        return false;
    }
    const uint32_t buffer_size = static_cast<uint32_t>(requested_buffer_size);
    if (required_bytes > buffer_size) {
        return false;
    }
    if (width != g_fb_info.width || height != g_fb_info.height) {
        return false;
    }

    info = {
        .width = width,
        .height = height,
        .pitch = pitch,
        .bpp = bpp,
        .buffer_size = buffer_size,
    };
    return true;
}

bool import_surface(savanxp_gpu_surface_import& request) {
    process::Process* current = process::current();
    if (!ready() || current == nullptr || request.section_handle < 0) {
        return false;
    }
    if (static_cast<uint64_t>(request.section_handle) >= process::kMaxFileHandles) {
        return false;
    }

    process::HandleEntry entry = {};
    if (!process::detail::lookup_handle_entry(*current, static_cast<uint64_t>(request.section_handle), entry) ||
        (entry.granted_access & object::access_read) == 0) {
        return false;
    }
    object::SectionObject* section = object::as_section(entry.object);
    if (section == nullptr || section->physical_pages == nullptr) {
        return false;
    }

    savanxp_fb_info info = {};
    if (!normalize_import_info(request, info)) {
        return false;
    }
    if ((request.pixels_offset % memory::kPageSize) != 0) {
        return false;
    }
    const uint64_t page_count = (static_cast<uint64_t>(info.buffer_size) + memory::kPageSize - 1u) / memory::kPageSize;
    const uint64_t page_offset = static_cast<uint64_t>(request.pixels_offset) / memory::kPageSize;
    if (static_cast<uint64_t>(request.pixels_offset) + info.buffer_size > section->size_bytes ||
        page_offset + page_count > section->page_count) {
        return false;
    }
    uint64_t* backing_pages = section->physical_pages + page_offset;

    ImportedSurface* imported = allocate_surface_slot();
    if (imported == nullptr) {
        return false;
    }

    imported->flags = request.flags;
    imported->page_count = page_count;
    imported->info = info;
    imported->section = section;
    object::retain(&section->header);

    if (!vm::map_kernel_pages(backing_pages, page_count, vm::kPageWrite, &imported->virtual_address)) {
        release_imported_surface(*imported);
        return false;
    }

    request.surface_id = static_cast<int32_t>(imported->surface_id);
    request.width = imported->info.width;
    request.height = imported->info.height;
    request.pitch = imported->info.pitch;
    request.bpp = imported->info.bpp;
    request.buffer_size = imported->info.buffer_size;
    return true;
}

bool release_surface(uint32_t surface_id) {
    ImportedSurface* surface = imported_surface_at(surface_id);
    if (surface == nullptr) {
        return false;
    }
    release_imported_surface(*surface);
    fb_present::forget_surface(g_present, surface_id);
    return true;
}

bool present_surface_damage(
    uint32_t surface_id,
    const ImportedSurface& surface,
    const savanxp_gpu_dirty_rect* rects,
    uint32_t rect_count) {
    if (surface.virtual_address == nullptr) {
        return false;
    }
    CopySource source = {static_cast<const uint8_t*>(surface.virtual_address), surface.info.pitch};
    return fb_present::present_surface(g_present, ops_for(source), surface_id,
        surface.info.width, surface.info.height, rects, rect_count);
}

bool present_surface_region(const savanxp_gpu_surface_present& request) {
    ImportedSurface* surface = imported_surface_at(request.surface_id);
    if (surface == nullptr) {
        return false;
    }
    if (request.width == 0 || request.height == 0 ||
        request.x >= surface->info.width || request.y >= surface->info.height ||
        request.width > (surface->info.width - request.x) ||
        request.height > (surface->info.height - request.y)) {
        return false;
    }
    const savanxp_gpu_dirty_rect rect = {
        .x = request.x,
        .y = request.y,
        .width = request.width,
        .height = request.height,
    };
    if (!present_surface_damage(request.surface_id, *surface, &rect, 1)) {
        return false;
    }
    retire_synchronous_present(0);
    return true;
}

bool present_surface_batch(const savanxp_gpu_surface_present_batch& request) {
    if ((request.flags & ~SAVANXP_GPU_SURFACE_PRESENT_BATCH_FLAG_FULL_SURFACE) != 0 ||
        request.rect_count > SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS) {
        return false;
    }
    ImportedSurface* surface = imported_surface_at(request.surface_id);
    if (surface == nullptr) {
        return false;
    }

    const bool full_surface =
        (request.flags & SAVANXP_GPU_SURFACE_PRESENT_BATCH_FLAG_FULL_SURFACE) != 0 ||
        request.rect_count == 0;
    if (!present_surface_damage(
            request.surface_id,
            *surface,
            full_surface ? nullptr : request.rects,
            full_surface ? 0u : request.rect_count)) {
        return false;
    }
    retire_synchronous_present(request.present_cookie);
    return true;
}

bool get_stats(savanxp_gpu_stats& stats) {
    if (!ready()) {
        return false;
    }
    stats = g_gpu_stats;
    return true;
}

bool get_scanouts(savanxp_gpu_scanout_state& state) {
    if (!ready()) {
        return false;
    }
    memset(&state, 0, sizeof(state));
    state.count = 1;
    state.active_scanout_id = 0;
    state.scanouts[0] = {
        .scanout_id = 0,
        .flags = SAVANXP_GPU_SCANOUT_FLAG_ENABLED | SAVANXP_GPU_SCANOUT_FLAG_ACTIVE |
            SAVANXP_GPU_SCANOUT_FLAG_PRIMARY | SAVANXP_GPU_SCANOUT_FLAG_PREFERRED,
        .native_width = g_native_info.width,
        .native_height = g_native_info.height,
        .preferred_width = g_native_info.width,
        .preferred_height = g_native_info.height,
        .active_width = g_fb_info.width,
        .active_height = g_fb_info.height,
    };
    return true;
}

bool refresh_scanouts() {
    return ready();
}

bool set_cursor(const savanxp_gpu_cursor_image& /*image*/) {
    // Sin plano de cursor de hardware: el compositor dibuja el cursor por software.
    return false;
}

bool move_cursor(const savanxp_gpu_cursor_position& /*position*/) {
    return false;
}

bool get_present_timeline(savanxp_gpu_present_timeline& timeline) {
    if (!ready()) {
        return false;
    }
    // Synchronous: what was submitted is retired, nothing is pending. Retired
    // means copied and ordered, not scanned out (fb_present.hpp).
    timeline = {
        .submitted_sequence = g_present.submitted,
        .retired_sequence = g_present.retired,
        .pending_count = 0,
        .flags = 0,
    };
    return true;
}

bool wait_present(savanxp_gpu_present_wait& request) {
    if (!ready()) {
        return false;
    }
    uint64_t retired = 0;
    if (!fb_present::wait(g_present, request.target_sequence, retired)) {
        return false;
    }
    request.retired_sequence = retired;
    request.pending_count = 0;
    request.flags = 0;
    return true;
}

void release_session_resources() {
    for (ImportedSurface& surface : g_imported) {
        release_imported_surface(surface);
    }
    // Show the lower buffer again and stop double buffering: outside the
    // graphics session the console draws, straight at the start of the
    // scanout, and knows nothing of alternate pages.
    if (g_present.double_buffered) {
        dispi_write(kDispiRegisterYOffset, 0);
    }
    fb_present::set_buffers(g_present, false, 0);
    // El modo es propiedad de la sesion grafica: si el cliente la suelta (o se
    // muere y el kernel la reclama por el) la pantalla vuelve a la resolucion
    // del firmware, en vez de quedar en el modo bajo de la app que se fue.
    if (g_dispi_available && ready() &&
        (g_fb_info.width != g_native_info.width || g_fb_info.height != g_native_info.height)) {
        savanxp_fb_info restored = {};
        if (apply_dispi_mode(g_native_info.width, g_native_info.height, restored)) {
            publish_mode(restored);
        }
    }
}

int create_present_event() {
    return -static_cast<int>(SX_ENOSYS);
}

int create_scanout_event() {
    return -static_cast<int>(SX_ENOSYS);
}

const display::Backend kBackend = {
    ready,
    nullptr,
    framebuffer_info,
    framebuffer_address,
    wait_for_idle,
    flush,
    flush_rect,
    present,
    present_region,
    get_info,
    get_connector_properties,
    set_mode,
    import_surface,
    release_surface,
    present_surface_region,
    present_surface_batch,
    get_stats,
    get_scanouts,
    refresh_scanouts,
    set_cursor,
    move_cursor,
    get_present_timeline,
    wait_present,
    release_session_resources,
    create_present_event,
    create_scanout_event,
    // A plain framebuffer has no 3D.
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    emergency_console,
};

} // namespace

void initialize(const boot::FramebufferInfo& framebuffer) {
    g_fb_base = framebuffer.address;
    g_scanout_format = framebuffer::format_of(framebuffer);
    g_fb_info = {
        .width = static_cast<uint32_t>(framebuffer.width),
        .height = static_cast<uint32_t>(framebuffer.height),
        .pitch = static_cast<uint32_t>(framebuffer.pitch),
        .bpp = framebuffer.bpp,
        .buffer_size = static_cast<uint32_t>(framebuffer.pitch * framebuffer.height),
    };
    g_gpu_info = {
        .width = g_fb_info.width,
        .height = g_fb_info.height,
        .pitch = g_fb_info.pitch,
        .bpp = g_fb_info.bpp,
        .buffer_size = g_fb_info.buffer_size,
        .backend = SAVANXP_GPU_BACKEND_FRAMEBUFFER,
        .flags = 0,
    };
    // El modo del firmware es el techo y el punto de retorno de cualquier
    // cambio posterior, asi que se guarda antes de tocar nada.
    g_native_info = g_fb_info;
    g_mapped_bytes = framebuffer.mapped_bytes;
    g_dispi_available = detect_dispi();
    if (g_dispi_available) {
        read_dispi_caps();
    }
    if (g_dispi_available && remap_vram_aperture()) {
        // Solo con dispi tiene sentido: es quien reporta el tamano de la VRAM y
        // el unico camino que puede usar lo que hay de mas. Si el scanout se
        // mudo a la vista nueva, la consola tiene que seguirlo o dibujaria en
        // el mapeo viejo.
        console::set_external_framebuffer(g_fb_base, g_fb_info, g_scanout_format);
    }
    console::printf("fb_gpu: %ux%u native, %u KiB mapped (%s), mode-setting %s\n",
        g_native_info.width,
        g_native_info.height,
        static_cast<uint32_t>(g_mapped_bytes / 1024u),
        g_aperture_write_combining ? "write-combining requested" : "the firmware's mapping",
        g_dispi_available ? "via VBE dispi" : "unavailable");
    // What the view the backend writes through really gets (FB2). The aperture
    // starts where the firmware's view does, which the remap's probe checked;
    // either way the physical address is only as known as the boot log's.
    const uint64_t boot_virtual = reinterpret_cast<uint64_t>(framebuffer.address);
    const bool physical_known = framebuffer.region_bytes != 0 && boot_virtual > vm::hhdm_offset();
    memory_type::log_audit("fb_gpu:",
        memory_type::audit_kernel_range(reinterpret_cast<uint64_t>(g_fb_base), g_mapped_bytes,
            physical_known, boot_virtual - vm::hhdm_offset()));

    memset(&g_gpu_stats, 0, sizeof(g_gpu_stats));
    g_present.next_sequence = 1;
    g_present.submitted = 0;
    g_present.retired = 0;
}

const display::Backend& backend() {
    return kBackend;
}

namespace {
// Prioridad baja: es el fallback, solo gana si no hubo nada paravirtual.
constexpr int kDriverPriority = 10;

bool driver_probe(const boot::FramebufferInfo& framebuffer) {
    // framebuffer::adopt already decided whether the boot descriptor is
    // usable; on a machine where it is not, this driver declines instead of
    // binding anyway and leaving a dead backend.
    if (!framebuffer.available) {
        return false;
    }
    initialize(framebuffer);
    return ready();
}

const display::Driver kDriver = {
    "framebuffer",
    kDriverPriority,
    &driver_probe,
    &backend,
};
} // namespace

const display::Driver& driver() { return kDriver; }

} // namespace fb_gpu
