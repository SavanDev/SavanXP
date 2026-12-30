#pragma once

#include <stddef.h>
#include <stdint.h>

#include "abi/savanxp_abi.h"

// Solo se pasa por referencia a los probes: los consumidores de display.hpp no
// necesitan arrastrar la definicion completa de boot_info.
namespace boot {
struct FramebufferInfo;
}
namespace object {
struct Header;
}

namespace display {

// Vtable de operaciones dependientes de hardware. Cada backend (virtio-gpu, framebuffer
// plano) llena una instancia estática con punteros a sus propias funciones públicas;
// display:: solo despacha. Las funciones de sesión (acquire/release/owns) no están acá
// porque gestionan quién tiene la sesión gráfica, no el hardware, y van directo a ui::.
struct Backend {
    bool (*ready)();
    void (*poll)();
    const savanxp_fb_info& (*framebuffer_info)();
    void* (*framebuffer_address)();
    void (*wait_for_idle)();
    bool (*flush)();
    bool (*flush_rect)(uint32_t x, uint32_t y, uint32_t width, uint32_t height);
    bool (*present)(const void* pixels, size_t byte_count);
    bool (*present_region)(const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
    bool (*get_info)(savanxp_gpu_info& info);
    bool (*get_connector_properties)(savanxp_gpu_connector_properties& properties);
    bool (*set_mode)(savanxp_gpu_mode& mode);
    bool (*import_surface)(savanxp_gpu_surface_import& request);
    bool (*release_surface)(uint32_t surface_id);
    bool (*present_surface_region)(const savanxp_gpu_surface_present& request);
    bool (*present_surface_batch)(const savanxp_gpu_surface_present_batch& request);
    bool (*get_stats)(savanxp_gpu_stats& stats);
    bool (*get_scanouts)(savanxp_gpu_scanout_state& state);
    bool (*refresh_scanouts)();
    bool (*set_cursor)(const savanxp_gpu_cursor_image& image);
    bool (*move_cursor)(const savanxp_gpu_cursor_position& position);
    bool (*get_present_timeline)(savanxp_gpu_present_timeline& timeline);
    bool (*wait_present)(savanxp_gpu_present_wait& request);
    // Limpieza de recursos atados a la sesión gráfica (superficies importadas,
    // plano de cursor). La llaman GPU_IOC_RELEASE y el close del device.
    void (*release_session_resources)();
    // Exportan un handle de evento al proceso actual para presentación/scanout
    // asíncronos. Backends síncronos (framebuffer plano) devuelven -ENOSYS.
    int (*create_present_event)();
    int (*create_scanout_event)();
    // 3D (virgl), docs/roadmaps/open/VIRGL_ROADMAP.md. Optional: a backend
    // without 3D leaves them null and display:: answers SX_ENODEV. They return
    // 0 or a negative sx_status, and take the calling pid because contexts and
    // resources belong to a process, not to the display session.
    int (*gpu3d_capset)(uint32_t& capset_id, uint32_t& capset_version, const uint8_t*& data, uint32_t& size);
    int (*gpu3d_create_context)(uint32_t pid, const char* debug_name, uint32_t& context_id);
    int (*gpu3d_destroy_context)(uint32_t pid, uint32_t context_id);
    int (*gpu3d_create_resource)(uint32_t pid, savanxp_gpu_3d_resource& request);
    int (*gpu3d_destroy_resource)(uint32_t pid, uint32_t context_id, uint32_t resource_id);
    int (*gpu3d_submit)(uint32_t pid, uint32_t context_id, const void* commands, uint32_t size);
    int (*gpu3d_transfer)(uint32_t pid, const savanxp_gpu_3d_transfer& request);
    void (*gpu3d_release_for)(uint32_t pid);
    // Emergency output (FB4, docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md):
    // panic() calls it with every other core stopped and interrupts off, before
    // drawing its text, and power:: with the big kernel lock held, before the
    // power-off screen. It makes the buffer the console writes into the
    // visible one and hands the console the geometry the hardware really has.
    // It must not allocate, wait or take a lock. Optional: null when the
    // console's buffer is always the one shown.
    void (*emergency_console)();
    // Optional hardware inventory instance id of the backing PCI GPU (0 for firmware FB).
    uint32_t (*pci_id)() = nullptr;
};

// Un driver de display candidato. El core no conoce a ninguno por nombre: cada
// driver se registra y bind_best() corre los probes en orden de prioridad,
// quedandose con el primero que reclame el hardware. Agregar un backend nuevo
// pasa a ser una linea de register_driver() en vez de una rama en kernel_main.
struct Driver {
    const char* name;
    // Mayor gana. El orden de registro no importa.
    int priority;
    // Inicializa el driver y responde si reclama el hardware. bind_best() corta
    // en el primer true, asi que un driver descartado por prioridad nunca llega
    // a inicializarse: es exactamente lo que hoy hace a mano el else de
    // kernel_main al no tocar fb_gpu cuando virtio-gpu esta presente.
    bool (*probe)(const boot::FramebufferInfo& framebuffer);
    // Solo valido despues de un probe() que devolvio true.
    const Backend& (*backend)();
};

constexpr size_t kMaxDrivers = 8;

// false si la tabla esta llena o el driver viene incompleto.
bool register_driver(const Driver& driver);
// Corre los probes por prioridad descendente y ata el backend del primero que
// reclama el hardware. Devuelve el driver elegido, o nullptr si ninguno lo hizo
// (en cuyo caso no queda backend atado y display::ready() sigue en false).
const Driver* bind_best(const boot::FramebufferInfo& framebuffer);
// El driver que ato bind_best(), o nullptr.
const Driver* bound_driver();

// Mecanismo de bajo nivel detras de bind_best(). Queda expuesto para los
// caminos que atan un backend a mano (arranques headless, pruebas).
void set_backend(const Backend& backend);

bool ready();
void poll();

const savanxp_fb_info& framebuffer_info();
// Thread-safe snapshot of the current framebuffer geometry under Rank::gpu.
bool framebuffer_info_copy(savanxp_fb_info& out);
void* framebuffer_address();
bool gpu_lock_held();
// Queues an object-signal wakeup (process::notify_object_signal) to run right
// after Rank::gpu is released, so driver event signals never nest BKL
// subsystem rechecks inside Rank::gpu.
void defer_object_signal(object::Header* header);
// Queues vm::unmap_kernel_pages() (and optional section release or physical
// page-array free) to run right after Rank::gpu is released, so
// vm::wait_for_kernel_tlb() never waits while holding Rank::gpu.
void defer_kernel_unmap(void* virtual_address, uint64_t page_count,
                        object::Header* release_object = nullptr,
                        uint64_t* free_physical_pages = nullptr);
void report_gpu_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);

bool acquire_session(uint32_t pid);
void release_session(uint32_t pid);
bool owns_session(uint32_t pid);
/* Release the graphics session and its backend resources, but only if `pid`
   currently owns the session. Safe to call for any exiting process: it is a
   no-op unless that pid held the session, so it reclaims the GPU when a client
   (e.g. the compositor daemon) is killed instead of closing its fd cleanly. */
void release_session_for(uint32_t pid);

bool wait_for_idle();
bool flush();
bool flush_rect(uint32_t x, uint32_t y, uint32_t width, uint32_t height);

bool present(const void* pixels, size_t byte_count);
bool present_region(const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height);

bool get_info(savanxp_gpu_info& info);
bool get_connector_properties(savanxp_gpu_connector_properties& properties);
bool set_mode(savanxp_gpu_mode& mode);
bool import_surface(savanxp_gpu_surface_import& request);
bool release_surface(uint32_t surface_id);
bool present_surface_region(const savanxp_gpu_surface_present& request);
bool present_surface_batch(const savanxp_gpu_surface_present_batch& request);
bool get_stats(savanxp_gpu_stats& stats);
bool get_scanouts(savanxp_gpu_scanout_state& state);
bool refresh_scanouts();
bool set_cursor(const savanxp_gpu_cursor_image& image);
bool move_cursor(const savanxp_gpu_cursor_position& position);
bool get_present_timeline(savanxp_gpu_present_timeline& timeline);
bool wait_present(savanxp_gpu_present_wait& request);
void release_session_resources();
int create_present_event();
int create_scanout_event();

// 3D (virgl). SX_ENODEV when the bound backend has no 3D.
int gpu3d_capset(uint32_t& capset_id, uint32_t& capset_version, const uint8_t*& data, uint32_t& size);
int gpu3d_create_context(uint32_t pid, const char* debug_name, uint32_t& context_id);
int gpu3d_destroy_context(uint32_t pid, uint32_t context_id);
int gpu3d_create_resource(uint32_t pid, savanxp_gpu_3d_resource& request);
int gpu3d_destroy_resource(uint32_t pid, uint32_t context_id, uint32_t resource_id);
int gpu3d_submit(uint32_t pid, uint32_t context_id, const void* commands, uint32_t size);
int gpu3d_transfer(uint32_t pid, const savanxp_gpu_3d_transfer& request);
// Destroys every 3D context and resource `pid` owns. Called on process exit.
void gpu3d_release_for(uint32_t pid);

// The bound backend's emergency_console, if it has one. For panic() and the
// power-off screen.
void emergency_console();
uint32_t backing_pci_id();

} // namespace display
