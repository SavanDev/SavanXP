#include "kernel/virtio_gpu.hpp"

#include <stddef.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/pnp.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/device.hpp"
#include "kernel/heap.hpp"
#include "kernel/input.hpp"
#include "kernel/object.hpp"
#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "kernel/ui.hpp"
#include "kernel/virtio_pci.hpp"
#include "kernel/vmm.hpp"

namespace {

constexpr uint16_t kVirtioGpuControlQueue = 0;
constexpr uint16_t kVirtioGpuCursorQueue = 1;
constexpr uint16_t kVirtioGpuQueueDescriptorLimit = 16;
constexpr uint16_t kVirtioGpuCursorQueueDescriptorLimit = 2;
constexpr uint32_t kVirtioGpuFormatB8G8R8A8Unorm = 1u;
constexpr uint32_t kVirtioGpuFormatB8G8R8X8Unorm = 2u;
constexpr uint32_t kVirtioGpuFlagFence = 1u << 0;
constexpr uint32_t kVirtioGpuCmdGetDisplayInfo = 0x0100u;
constexpr uint32_t kVirtioGpuCmdResourceCreate2d = 0x0101u;
constexpr uint32_t kVirtioGpuCmdResourceUnref = 0x0102u;
constexpr uint32_t kVirtioGpuCmdSetScanout = 0x0103u;
constexpr uint32_t kVirtioGpuCmdResourceFlush = 0x0104u;
constexpr uint32_t kVirtioGpuCmdTransferToHost2d = 0x0105u;
constexpr uint32_t kVirtioGpuCmdResourceAttachBacking = 0x0106u;
constexpr uint32_t kVirtioGpuCmdGetCapsetInfo = 0x0108u;
constexpr uint32_t kVirtioGpuCmdGetCapset = 0x0109u;
constexpr uint32_t kVirtioGpuCmdCtxCreate = 0x0200u;
constexpr uint32_t kVirtioGpuCmdCtxDestroy = 0x0201u;
constexpr uint32_t kVirtioGpuCmdCtxAttachResource = 0x0202u;
constexpr uint32_t kVirtioGpuCmdCtxDetachResource = 0x0203u;
constexpr uint32_t kVirtioGpuCmdResourceCreate3d = 0x0204u;
constexpr uint32_t kVirtioGpuCmdTransferToHost3d = 0x0205u;
constexpr uint32_t kVirtioGpuCmdTransferFromHost3d = 0x0206u;
constexpr uint32_t kVirtioGpuCmdSubmit3d = 0x0207u;
constexpr uint32_t kVirtioGpuCmdUpdateCursor = 0x0300u;
constexpr uint32_t kVirtioGpuCmdMoveCursor = 0x0301u;
constexpr uint32_t kVirtioGpuRespOkNoData = 0x1100u;
constexpr uint32_t kVirtioGpuRespOkDisplayInfo = 0x1101u;
constexpr uint32_t kVirtioGpuRespOkCapsetInfo = 0x1102u;
constexpr uint32_t kVirtioGpuRespOkCapset = 0x1103u;
// Feature word 0. The device offers virgl only when the host runs it with GL
// (QEMU's virtio-vga-gl); a plain virtio-vga never sets the bit.
constexpr uint32_t kVirtioGpuFeatureVirgl = 1u << 0;
constexpr uint32_t kVirtioGpuCapsetVirgl = 1u;
constexpr uint32_t kVirtioGpuCapsetVirgl2 = 2u;
// The largest capset kept. virglrenderer's virgl2 capset is well under this;
// a bigger one is reported and ignored rather than truncated.
constexpr uint32_t kVirglCapsetMaxBytes = 4096u;
constexpr uint32_t k3dContextCount = 16u;
constexpr uint32_t k3dResourceCount = 256u;
// 3D resource ids sit far above the 2D ones (surfaces, imports, cursor).
constexpr uint32_t kFirst3dResourceId = 0x10000u;
// A fenced 3D command answers when the host has finished it, which can take
// far longer than a 2D command (the first draw compiles shaders on the host).
constexpr uint64_t k3dCommandWaitMs = 2000u;
constexpr uint32_t kVirtioGpuEventDisplay = 1u << 0;
constexpr uint32_t kGpuSurfaceCount = 3u;
constexpr uint32_t kImportedSurfaceCount = 8u;
constexpr uint32_t kPendingPresentCapacity = kGpuSurfaceCount + kImportedSurfaceCount;
constexpr uint32_t kRetiredPresentHistoryCapacity = 64u;
constexpr uint32_t kFirstGpuResourceId = 1u;
constexpr size_t kRequestBufferBytes = 32768;
// Large enough for GET_CAPSET, the biggest response the driver asks for.
constexpr size_t kResponseBufferBytes = 64 + kVirglCapsetMaxBytes;
constexpr size_t kCommandSlotBytes = kRequestBufferBytes + kResponseBufferBytes;
constexpr uint16_t kCommandSlotCount = kVirtioGpuQueueDescriptorLimit / 2u;
constexpr size_t kQueueExtraBytes = kCommandSlotBytes * kCommandSlotCount;
constexpr size_t kResponseBufferOffset = kRequestBufferBytes;
constexpr size_t kCursorRequestBufferBytes = 256;
constexpr size_t kCursorResponseBufferBytes = 64;
constexpr size_t kCursorCommandSlotBytes = kCursorRequestBufferBytes + kCursorResponseBufferBytes;
constexpr size_t kCursorQueueExtraBytes = kCursorCommandSlotBytes;
constexpr size_t kCursorResponseBufferOffset = kCursorRequestBufferBytes;
// Backstop timeouts, expressed in wall-clock milliseconds and converted to
// ticks via the live timer frequency so they stay constant regardless of the
// kernel tick rate.
constexpr uint64_t kCommandWaitMs = 100u;
constexpr uint64_t kSurfaceWaitMs = 100u;
constexpr uint64_t kIdleWaitMs = 200u;
// Brief active spin to catch sub-millisecond completions before falling back to
// a halting tick-wait that the MSI-X completion interrupt wakes. Kept short so
// the CPU is yielded to other work instead of busy-polling the whole present.
constexpr uint32_t kCommandActivePollIterations = 2000u;
constexpr uint32_t kSurfaceActivePollIterations = 2000u;
constexpr uint32_t kIdleActivePollIterations = 2000u;
constexpr uint32_t kCursorMaxDimension = 64u;
constexpr uint32_t kCursorResourceId = kFirstGpuResourceId + kGpuSurfaceCount + kImportedSurfaceCount;

struct [[gnu::packed]] VirtioGpuCtrlHdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuRect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

struct [[gnu::packed]] VirtioGpuDisplayOne {
    VirtioGpuRect rect;
    uint32_t enabled;
    uint32_t flags;
};

struct [[gnu::packed]] VirtioGpuRespDisplayInfo {
    VirtioGpuCtrlHdr header;
    VirtioGpuDisplayOne scanouts[16];
};

struct [[gnu::packed]] VirtioGpuConfig {
    uint32_t events_read;
    uint32_t events_clear;
    uint32_t num_scanouts;
    uint32_t num_capsets;
};

struct [[gnu::packed]] VirtioGpuGetCapsetInfo {
    VirtioGpuCtrlHdr header;
    uint32_t capset_index;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuRespCapsetInfo {
    VirtioGpuCtrlHdr header;
    uint32_t capset_id;
    uint32_t capset_max_version;
    uint32_t capset_max_size;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuGetCapset {
    VirtioGpuCtrlHdr header;
    uint32_t capset_id;
    uint32_t capset_version;
};

struct [[gnu::packed]] VirtioGpuCtxCreate {
    VirtioGpuCtrlHdr header;
    uint32_t nlen;
    uint32_t context_init;
    char debug_name[64];
};

struct [[gnu::packed]] VirtioGpuCtxResource {
    VirtioGpuCtrlHdr header;
    uint32_t resource_id;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuResourceCreate3d {
    VirtioGpuCtrlHdr header;
    uint32_t resource_id;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuBox {
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
};

struct [[gnu::packed]] VirtioGpuTransferHost3d {
    VirtioGpuCtrlHdr header;
    VirtioGpuBox box;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
};

struct [[gnu::packed]] VirtioGpuCmdSubmit {
    VirtioGpuCtrlHdr header;
    uint32_t size;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuResourceCreate2d {
    VirtioGpuCtrlHdr header;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
};

struct [[gnu::packed]] VirtioGpuResourceUnref {
    VirtioGpuCtrlHdr header;
    uint32_t resource_id;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuMemEntry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuResourceAttachBacking {
    VirtioGpuCtrlHdr header;
    uint32_t resource_id;
    uint32_t nr_entries;
    VirtioGpuMemEntry entry;
};

struct [[gnu::packed]] VirtioGpuResourceAttachBackingHeader {
    VirtioGpuCtrlHdr header;
    uint32_t resource_id;
    uint32_t nr_entries;
};

struct [[gnu::packed]] VirtioGpuSetScanout {
    VirtioGpuCtrlHdr header;
    VirtioGpuRect rect;
    uint32_t scanout_id;
    uint32_t resource_id;
};

struct [[gnu::packed]] VirtioGpuTransferToHost2d {
    VirtioGpuCtrlHdr header;
    VirtioGpuRect rect;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuResourceFlush {
    VirtioGpuCtrlHdr header;
    VirtioGpuRect rect;
    uint32_t resource_id;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuCursorPos {
    uint32_t scanout_id;
    uint32_t x;
    uint32_t y;
    uint32_t padding;
};

struct [[gnu::packed]] VirtioGpuUpdateCursor {
    VirtioGpuCtrlHdr header;
    VirtioGpuCursorPos pos;
    uint32_t resource_id;
    uint32_t hot_x;
    uint32_t hot_y;
    uint32_t padding;
};

enum CommandStage : uint8_t {
    kCommandStageNone = 0,
    kCommandStageSync = 1,
    kCommandStagePresentTransfer = 2,
    kCommandStagePresentFlush = 3,
    kCommandStagePresentScanout = 4,
};

enum PendingPresentTarget : uint8_t {
    kPendingPresentTargetPrimary = 0,
    kPendingPresentTargetImported = 1,
};

enum SubmitPresentResult : uint8_t {
    kSubmitPresentFailed = 0,
    kSubmitPresentDeferred = 1,
    kSubmitPresentSubmitted = 2,
};

struct CommandSlot {
    bool in_use;
    bool completed;
    uint16_t head_descriptor;
    uint16_t response_bytes;
    uint32_t response_type;
    uint32_t request_type;
    CommandStage stage;
    uint32_t pending_present_index;
    uint64_t submit_tick;
};

struct PendingPresent {
    bool in_use;
    bool completed;
    bool failed;
    bool started;
    bool stage_in_flight;
    PendingPresentTarget target;
    CommandStage next_stage;
    uint32_t surface_index;
    uint32_t surface_id;
    uint32_t resource_id;
    savanxp_fb_info info;
    void* virtual_address;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t rect_count;
    uint32_t active_rect_index;
    savanxp_gpu_dirty_rect rects[SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS];
    uint64_t first_sequence;
    uint64_t requested_sequence;
    uint64_t sequence;
    uint64_t enqueue_tick;
};

struct RetiredPresentStatus {
    bool valid;
    bool failed;
    uint16_t reserved0;
    uint32_t reserved1;
    uint64_t first_sequence;
    uint64_t last_sequence;
};

struct CursorCommandSlot {
    bool in_use;
    bool completed;
    uint16_t head_descriptor;
    uint32_t request_type;
    uint32_t response_type;
    uint64_t submit_tick;
};

struct GpuScanoutState {
    bool valid;
    bool enabled;
    uint16_t reserved0;
    uint32_t scanout_id;
    uint32_t native_width;
    uint32_t native_height;
    uint32_t preferred_width;
    uint32_t preferred_height;
    uint32_t active_width;
    uint32_t active_height;
};

struct CursorPlane {
    bool image_loaded;
    bool visible;
    uint16_t reserved0;
    uint32_t x;
    uint32_t y;
    uint32_t hot_x;
    uint32_t hot_y;
    uint32_t resource_id;
    uint64_t page_count;
    uint64_t* physical_pages;
    void* virtual_address;
    savanxp_fb_info info;
};

struct Surface {
    uint32_t resource_id;
    uint32_t reserved0;
    uint64_t page_count;
    uint64_t* physical_pages;
    void* virtual_address;
};

struct ImportedSurface {
    bool in_use;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t surface_id;
    uint32_t resource_id;
    uint32_t flags;
    uint64_t page_count;
    savanxp_fb_info info;
    object::SectionObject* section;
    void* virtual_address;
};

struct TransportState {
    virtio_pci::Device device;
    virtio_pci::Queue control_queue;
    uint8_t irq_line;
    bool irq_registered;
    volatile uint32_t irq_work_pending;
    volatile uint32_t scanout_refresh_pending;
};

struct CursorState {
    virtio_pci::Queue queue;
    CursorCommandSlot command;
    CursorPlane plane;
};

struct DisplayState {
    Surface surfaces[kGpuSurfaceCount];
    ImportedSurface imported_surfaces[kImportedSurfaceCount];
    GpuScanoutState scanouts[16];
    savanxp_fb_info framebuffer_info;
    savanxp_gpu_info gpu_info;
    savanxp_gpu_scanout_state scanout_state;
    uint32_t scanout_id;
    uint32_t scanout_resource_id;
    uint32_t scanout_width;
    uint32_t scanout_height;
    uint32_t preferred_scanout_width;
    uint32_t preferred_scanout_height;
    uint32_t front_surface_index;
};

struct PresentState {
    savanxp_gpu_stats stats;
    uint64_t next_fence_id;
    uint32_t last_response_type;
    uint16_t command_slot_capacity;
    CommandSlot command_slots[kCommandSlotCount];
    PendingPresent pending_presents[kPendingPresentCapacity];
    uint32_t pending_present_order[kPendingPresentCapacity];
    uint32_t pending_present_count;
    RetiredPresentStatus retired_present_history[kRetiredPresentHistoryCapacity];
    uint32_t retired_present_history_next;
    uint64_t next_present_sequence;
    uint64_t last_submitted_present_sequence;
    uint64_t last_retired_present_sequence;
};

struct RuntimeState {
    bool present;
    bool ready;
    bool degraded;
    volatile uint32_t driver_busy_depth;
    volatile uint32_t background_service_active;
    volatile uint32_t control_queue_access_active;
    volatile uint32_t cursor_queue_access_active;
    volatile uint32_t recovery_active;
};

struct DriverEvents {
    object::EventObject* present_retire_event;
    object::EventObject* scanout_event;
};

struct ScanoutRefreshSnapshot {
    GpuScanoutState scanouts[16];
    savanxp_gpu_scanout_state scanout_state;
    uint32_t scanout_id;
    uint32_t scanout_resource_id;
    uint32_t scanout_width;
    uint32_t scanout_height;
};

// What the device said about 3D. Filled once at probe and kept across
// recovery: a reset renegotiates the same features.
struct Context3d {
    bool in_use;
    // The device was reset after this context was made: the host no longer
    // knows it. Every call on it fails until the owner destroys it.
    bool lost;
    uint32_t owner_pid;
};

struct Resource3d {
    bool in_use;
    uint32_t owner_pid;
    uint32_t context_index;
    object::SectionObject* section;
};

struct VirglState {
    Context3d contexts[k3dContextCount];
    Resource3d resources[k3dResourceCount];
    bool negotiated;
    bool capset_ready;
    uint32_t capset_count;
    uint32_t capset_id;
    uint32_t capset_version;
    uint32_t capset_size;
    uint8_t capset[kVirglCapsetMaxBytes];
};

struct Adapter {
    device::Device node;
    VirglState virgl;
    TransportState transport;
    CursorState cursor;
    DisplayState display;
    PresentState presents;
    RuntimeState runtime;
    DriverEvents events;
};

Adapter g_adapter = {};

// True once MSI-X is delivering completions; the IRQ then no longer gates on the
// ISR status register (which MSI-X does not update). Set once during init.
bool g_gpu_msix_enabled = false;

// Local-APIC interrupt vector for the GPU MSI-X message (timer uses 48).
constexpr uint8_t kGpuMsixVector = 49u;

// Keep stable aliases while the driver is migrated away from namespace globals.
virtio_pci::Device& g_device = g_adapter.transport.device;
virtio_pci::Queue& g_control_queue = g_adapter.transport.control_queue;
virtio_pci::Queue& g_cursor_queue = g_adapter.cursor.queue;
Surface (&g_surfaces)[kGpuSurfaceCount] = g_adapter.display.surfaces;
ImportedSurface (&g_imported_surfaces)[kImportedSurfaceCount] = g_adapter.display.imported_surfaces;
GpuScanoutState (&g_scanouts)[16] = g_adapter.display.scanouts;
CursorPlane& g_cursor_plane = g_adapter.cursor.plane;
savanxp_fb_info& g_framebuffer_info = g_adapter.display.framebuffer_info;
savanxp_gpu_info& g_gpu_info = g_adapter.display.gpu_info;
savanxp_gpu_scanout_state& g_scanout_state = g_adapter.display.scanout_state;
savanxp_gpu_stats& g_gpu_stats = g_adapter.presents.stats;
uint32_t& g_scanout_id = g_adapter.display.scanout_id;
uint32_t& g_scanout_resource_id = g_adapter.display.scanout_resource_id;
uint32_t& g_scanout_width = g_adapter.display.scanout_width;
uint32_t& g_scanout_height = g_adapter.display.scanout_height;
uint32_t& g_preferred_scanout_width = g_adapter.display.preferred_scanout_width;
uint32_t& g_preferred_scanout_height = g_adapter.display.preferred_scanout_height;
uint32_t& g_front_surface_index = g_adapter.display.front_surface_index;
uint64_t& g_next_fence_id = g_adapter.presents.next_fence_id;
bool& g_present = g_adapter.runtime.present;
bool& g_ready = g_adapter.runtime.ready;
bool& g_degraded = g_adapter.runtime.degraded;
uint32_t& g_last_response_type = g_adapter.presents.last_response_type;
uint16_t& g_command_slot_capacity = g_adapter.presents.command_slot_capacity;
CommandSlot (&g_command_slots)[kCommandSlotCount] = g_adapter.presents.command_slots;
CursorCommandSlot& g_cursor_command = g_adapter.cursor.command;
PendingPresent (&g_pending_presents)[kPendingPresentCapacity] = g_adapter.presents.pending_presents;
uint32_t (&g_pending_present_order)[kPendingPresentCapacity] = g_adapter.presents.pending_present_order;
uint32_t& g_pending_present_count = g_adapter.presents.pending_present_count;
RetiredPresentStatus (&g_retired_present_history)[kRetiredPresentHistoryCapacity] = g_adapter.presents.retired_present_history;
uint32_t& g_retired_present_history_next = g_adapter.presents.retired_present_history_next;
uint64_t& g_next_present_sequence = g_adapter.presents.next_present_sequence;
uint64_t& g_last_submitted_present_sequence = g_adapter.presents.last_submitted_present_sequence;
uint64_t& g_last_retired_present_sequence = g_adapter.presents.last_retired_present_sequence;
uint8_t& g_irq_line = g_adapter.transport.irq_line;
bool& g_irq_registered = g_adapter.transport.irq_registered;
volatile uint32_t& g_irq_work_pending = g_adapter.transport.irq_work_pending;
volatile uint32_t& g_scanout_refresh_pending = g_adapter.transport.scanout_refresh_pending;
volatile uint32_t& g_driver_busy_depth = g_adapter.runtime.driver_busy_depth;
volatile uint32_t& g_background_service_active = g_adapter.runtime.background_service_active;
volatile uint32_t& g_control_queue_access_active = g_adapter.runtime.control_queue_access_active;
volatile uint32_t& g_cursor_queue_access_active = g_adapter.runtime.cursor_queue_access_active;
volatile uint32_t& g_recovery_active = g_adapter.runtime.recovery_active;
object::EventObject*& g_present_retire_event = g_adapter.events.present_retire_event;
object::EventObject*& g_scanout_event = g_adapter.events.scanout_event;

void reset_adapter_state() {
    memset(&g_adapter.transport, 0, sizeof(g_adapter.transport));
    memset(&g_adapter.cursor, 0, sizeof(g_adapter.cursor));
    memset(&g_adapter.display, 0, sizeof(g_adapter.display));
    memset(&g_adapter.presents, 0, sizeof(g_adapter.presents));
    memset(&g_adapter.runtime, 0, sizeof(g_adapter.runtime));
    memset(&g_adapter.events, 0, sizeof(g_adapter.events));
    memset(&g_adapter.virgl, 0, sizeof(g_adapter.virgl));
    g_gpu_msix_enabled = false;
    g_next_fence_id = 1;
    g_next_present_sequence = 1;
    g_irq_line = 0xffu;
}

Surface* surface_at(uint32_t surface_index);
Surface* front_surface();
ImportedSurface* imported_surface_at(uint32_t surface_id);
bool imported_surface_is_critical(const ImportedSurface& surface);
void abandon_imported_surface(ImportedSurface& surface, const char* reason);
void release_imported_surface(ImportedSurface& surface);
void release_all_imported_surfaces();
bool any_imported_surface_in_use();
void release_surface_allocation(uint32_t surface_index);
bool set_scanout_surface(uint32_t surface_index);
bool resource_present_in_progress(uint32_t resource_id, uint32_t exclude_index);
bool current_present_rect(const PendingPresent& present, savanxp_gpu_dirty_rect& rect);
void reset_pending_present_rects(PendingPresent& present);
bool append_pending_present_rect(PendingPresent& present, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
void collapse_pending_present_to_bounds(PendingPresent& present);
void initialize_pending_present_batch_rects(PendingPresent& present, const ImportedSurface& surface, const savanxp_gpu_surface_present_batch& batch);
void merge_pending_present_payload(PendingPresent& destination, const PendingPresent& source);
void poll_command_completions();
void poll_cursor_completions();
void finalize_completed_presents();
uint64_t reserve_present_sequence(uint64_t requested_sequence);
void drain_present_pipeline();
void drain_transport_queues();
bool queue_progress_pending();
uint32_t consume_device_config_events();
void process_device_config_events(uint32_t events);
bool service_background_pass();
SubmitPresentResult submit_next_present_stage(uint32_t pending_index);
void log_command_failure(const char* stage);
void submit_ready_deferred_presents();
void service_queue_progress();
void service_background_work();
bool refresh_scanouts(bool explicit_refresh);
bool ensure_primary_scanout_restored();
void refresh_gpu_info_flags();
bool configure_primary_surface(uint32_t width, uint32_t height);
bool submit_cursor_plane_command(uint32_t type);
bool recover_device(const char* reason);
bool enter_degraded_mode(const char* reason);
void fail_device(const char* reason);
void gpu_irq();
void pause_briefly();

int negative_error(sx_status code) {
    return -static_cast<int>(code);
}

uint64_t page_count_for_bytes(uint32_t byte_count) {
    return (static_cast<uint64_t>(byte_count) + memory::kPageSize - 1u) / memory::kPageSize;
}

/* Resolve the physical page run backing an imported surface's pixels, honoring a
 * page-aligned byte offset into the section. pixels_offset == 0 maps the whole
 * section (the display surface); a non-zero offset skips a client surface's
 * header/command region so its pixels can back a scanout resource. Returns
 * nullptr (reject) on misalignment or out-of-bounds. */
uint64_t* resolve_import_pages(object::SectionObject* section_object,
                               const savanxp_fb_info& info,
                               uint32_t pixels_offset,
                               uint64_t page_count) {
    if (section_object == nullptr || section_object->physical_pages == nullptr) {
        return nullptr;
    }
    if ((pixels_offset % memory::kPageSize) != 0) {
        return nullptr;
    }
    const uint64_t page_offset = static_cast<uint64_t>(pixels_offset) / memory::kPageSize;
    if (static_cast<uint64_t>(pixels_offset) + info.buffer_size > section_object->size_bytes ||
        page_offset + page_count > section_object->page_count) {
        return nullptr;
    }
    return section_object->physical_pages + page_offset;
}

uint32_t atomic_load_u32(const volatile uint32_t& value) {
    return __atomic_load_n(&value, __ATOMIC_ACQUIRE);
}

void atomic_store_u32(volatile uint32_t& value, uint32_t next) {
    __atomic_store_n(&value, next, __ATOMIC_RELEASE);
}

uint32_t atomic_exchange_u32(volatile uint32_t& value, uint32_t next) {
    return __atomic_exchange_n(&value, next, __ATOMIC_ACQ_REL);
}

bool atomic_compare_exchange_u32(volatile uint32_t& value, uint32_t& expected, uint32_t desired) {
    return __atomic_compare_exchange_n(&value, &expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

uint32_t atomic_increment_u32(volatile uint32_t& value) {
    return __atomic_add_fetch(&value, 1u, __ATOMIC_ACQ_REL);
}

uint32_t atomic_decrement_u32(volatile uint32_t& value) {
    return __atomic_sub_fetch(&value, 1u, __ATOMIC_ACQ_REL);
}

bool atomic_try_lock_u32(volatile uint32_t& value) {
    uint32_t expected = 0;
    return atomic_compare_exchange_u32(value, expected, 1u);
}

bool atomic_wait_lock_u32(volatile uint32_t& value, uint32_t spin_limit) {
    if (atomic_try_lock_u32(value)) {
        return true;
    }

    for (uint32_t spin = 0; spin < spin_limit; ++spin) {
        pause_briefly();
        if (atomic_try_lock_u32(value)) {
            return true;
        }
    }
    return false;
}

void atomic_unlock_u32(volatile uint32_t& value) {
    atomic_store_u32(value, 0u);
}

void atomic_set_flag(volatile uint32_t& value, bool enabled) {
    atomic_store_u32(value, enabled ? 1u : 0u);
}

struct AtomicSectionGuard {
    volatile uint32_t* flag;
    bool entered;

    AtomicSectionGuard(volatile uint32_t& target, bool wait, uint32_t spin_limit)
        : flag(&target)
        , entered(wait ? atomic_wait_lock_u32(target, spin_limit) : atomic_try_lock_u32(target)) {
    }

    ~AtomicSectionGuard() {
        if (entered && flag != nullptr) {
            atomic_unlock_u32(*flag);
        }
    }

    bool locked() const { return entered; }
};

bool ensure_driver_event(object::EventObject*& event_object) {
    if (event_object != nullptr) {
        return true;
    }
    event_object = object::create_event(true, false);
    return event_object != nullptr;
}

void signal_driver_event(object::EventObject*& event_object) {
    if (!ensure_driver_event(event_object)) {
        return;
    }
    object::set_event(event_object);
    process::notify_object_signal(&event_object->header);
}

int export_driver_event_handle(object::EventObject*& event_object) {
    const uint32_t access = object::access_query | object::access_modify | object::access_synchronize;
    if (!ensure_driver_event(event_object)) {
        return negative_error(SX_ENOMEM);
    }
    return process::export_handle(&event_object->header, access, object::handle_none);
}

struct DriverBusyGuard {
    DriverBusyGuard() {
        atomic_increment_u32(g_driver_busy_depth);
    }

    ~DriverBusyGuard() {
        if (atomic_load_u32(g_driver_busy_depth) != 0) {
            (void)atomic_decrement_u32(g_driver_busy_depth);
        }
    }
};

const char* request_type_name(uint32_t type) {
    switch (type) {
        case kVirtioGpuCmdResourceCreate2d:
            return "RESOURCE_CREATE_2D";
        case kVirtioGpuCmdResourceAttachBacking:
            return "RESOURCE_ATTACH_BACKING";
        case kVirtioGpuCmdSetScanout:
            return "SET_SCANOUT";
        case kVirtioGpuCmdTransferToHost2d:
            return "TRANSFER_TO_HOST_2D";
        case kVirtioGpuCmdResourceFlush:
            return "RESOURCE_FLUSH";
        case kVirtioGpuCmdUpdateCursor:
            return "UPDATE_CURSOR";
        case kVirtioGpuCmdMoveCursor:
            return "MOVE_CURSOR";
        case kVirtioGpuCmdGetCapsetInfo:
            return "GET_CAPSET_INFO";
        case kVirtioGpuCmdGetCapset:
            return "GET_CAPSET";
        case kVirtioGpuCmdCtxCreate:
            return "CTX_CREATE";
        case kVirtioGpuCmdCtxDestroy:
            return "CTX_DESTROY";
        case kVirtioGpuCmdCtxAttachResource:
            return "CTX_ATTACH_RESOURCE";
        case kVirtioGpuCmdCtxDetachResource:
            return "CTX_DETACH_RESOURCE";
        case kVirtioGpuCmdResourceCreate3d:
            return "RESOURCE_CREATE_3D";
        case kVirtioGpuCmdTransferToHost3d:
            return "TRANSFER_TO_HOST_3D";
        case kVirtioGpuCmdTransferFromHost3d:
            return "TRANSFER_FROM_HOST_3D";
        case kVirtioGpuCmdSubmit3d:
            return "SUBMIT_3D";
        default:
            return nullptr;
    }
}

volatile VirtioGpuConfig* device_cfg() {
    return reinterpret_cast<volatile VirtioGpuConfig*>(virtio_pci::device_cfg_base(g_device));
}

uint32_t current_gpu_info_flags() {
    uint32_t flags = SAVANXP_GPU_INFO_FLAG_SCANOUT_ENUMERATION | SAVANXP_GPU_INFO_FLAG_HOTPLUG_REFRESH;
    if (g_irq_registered) {
        flags |= SAVANXP_GPU_INFO_FLAG_IRQ_DRIVEN;
    }
    if (g_cursor_queue.enabled) {
        flags |= SAVANXP_GPU_INFO_FLAG_CURSOR_PLANE;
    }
    flags |= SAVANXP_GPU_INFO_FLAG_ASYNC_PRESENT_EVENTS;
    if (g_adapter.virgl.capset_ready) {
        flags |= SAVANXP_GPU_INFO_FLAG_3D;
    }
    return flags;
}

void refresh_gpu_info_flags() {
    g_gpu_info.flags = current_gpu_info_flags();
}

void initialize_header(VirtioGpuCtrlHdr& header, uint32_t type) {
    memset(&header, 0, sizeof(header));
    header.type = type;
    header.flags = kVirtioGpuFlagFence;
    header.fence_id = g_next_fence_id++;
}

uint8_t* slot_request_buffer(uint16_t slot_index) {
    return virtio_pci::queue_extra(g_control_queue, static_cast<size_t>(slot_index) * kCommandSlotBytes);
}

uint8_t* slot_response_buffer(uint16_t slot_index) {
    return slot_request_buffer(slot_index) + kResponseBufferOffset;
}

uint64_t slot_request_physical(uint16_t slot_index) {
    return virtio_pci::queue_extra_physical(g_control_queue, static_cast<size_t>(slot_index) * kCommandSlotBytes);
}

uint64_t slot_response_physical(uint16_t slot_index) {
    return slot_request_physical(slot_index) + kResponseBufferOffset;
}

uint8_t* cursor_request_buffer() {
    return virtio_pci::queue_extra(g_cursor_queue, 0);
}

uint8_t* cursor_response_buffer() {
    return cursor_request_buffer() + kCursorResponseBufferOffset;
}

uint64_t cursor_request_physical() {
    return virtio_pci::queue_extra_physical(g_cursor_queue, 0);
}

uint64_t cursor_response_physical() {
    return cursor_request_physical() + kCursorResponseBufferOffset;
}

// Deadline por TSC (timer::monotonic_ns), no por timer::ticks(). Este wait se
// alcanza tambien durante el boot temprano, con interrupciones globalmente
// deshabilitadas (IF=0): ahi timer::ticks() nunca avanza (depende del IRQ del
// timer) y un timer::wait_ticks()/hlt jamas se despierta bajo un hipervisor
// fiel al hardware (confirmado bajo KVM: HLT con IF=0 solo despierta con
// NMI). El TSC es monotono independientemente de IF, asi que esta espera hace
// busy-spin en vez de halt.
uint64_t wait_deadline(uint64_t wait_ms) {
    return timer::monotonic_ns() + wait_ms * 1000000ULL;
}

bool wait_for_gpu_tick(uint64_t deadline_ns) {
    if (timer::monotonic_ns() >= deadline_ns) {
        return false;
    }
    pause_briefly();
    return timer::monotonic_ns() < deadline_ns;
}

void pause_briefly() {
    arch::cpu_relax();
}

uint32_t scanout_flags(const GpuScanoutState& scanout) {
    uint32_t flags = 0;
    if (scanout.enabled) {
        flags |= SAVANXP_GPU_SCANOUT_FLAG_ENABLED;
    }
    if (scanout.scanout_id == g_scanout_id) {
        flags |= SAVANXP_GPU_SCANOUT_FLAG_PRIMARY;
        if (scanout.active_width != 0 && scanout.active_height != 0) {
            flags |= SAVANXP_GPU_SCANOUT_FLAG_ACTIVE;
        }
        if (scanout.preferred_width != 0 && scanout.preferred_height != 0) {
            flags |= SAVANXP_GPU_SCANOUT_FLAG_PREFERRED;
        }
    }
    return flags;
}

void refresh_cached_scanout_state() {
    memset(&g_scanout_state, 0, sizeof(g_scanout_state));
    g_scanout_state.active_scanout_id = g_scanout_id;
    for (uint32_t index = 0; index < 16; ++index) {
        const GpuScanoutState& scanout = g_scanouts[index];
        if (!scanout.valid) {
            continue;
        }
        savanxp_gpu_scanout_info& out = g_scanout_state.scanouts[g_scanout_state.count++];
        out.scanout_id = scanout.scanout_id;
        out.flags = scanout_flags(scanout);
        out.native_width = scanout.native_width;
        out.native_height = scanout.native_height;
        out.preferred_width = scanout.preferred_width;
        out.preferred_height = scanout.preferred_height;
        out.active_width = scanout.active_width;
        out.active_height = scanout.active_height;
    }
}

void update_active_scanout_mode(uint32_t width, uint32_t height) {
    for (uint32_t index = 0; index < 16; ++index) {
        GpuScanoutState& scanout = g_scanouts[index];
        if (!scanout.valid) {
            continue;
        }
        if (scanout.scanout_id == g_scanout_id) {
            scanout.active_width = width;
            scanout.active_height = height;
        } else {
            scanout.active_width = 0;
            scanout.active_height = 0;
        }
    }
    refresh_cached_scanout_state();
}

uint32_t current_present_timeline_flags() {
    return g_degraded ? SAVANXP_GPU_PRESENT_TIMELINE_FLAG_DEGRADED : 0u;
}

void fill_present_timeline(savanxp_gpu_present_timeline& timeline) {
    timeline = {
        .submitted_sequence = g_last_submitted_present_sequence,
        .retired_sequence = g_last_retired_present_sequence,
        .pending_count = g_pending_present_count,
        .flags = current_present_timeline_flags(),
    };
}

constexpr uint32_t kMaxModeWidth = 2560;
constexpr uint32_t kMaxModeHeight = 1600;

void fill_connector_properties(savanxp_gpu_connector_properties& properties) {
    uint32_t flags = SAVANXP_GPU_CONNECTOR_FLAG_MUTABLE_MODE_SETTING |
        SAVANXP_GPU_CONNECTOR_FLAG_PARTIAL_PRESENT |
        SAVANXP_GPU_CONNECTOR_FLAG_SCANOUT_ENUMERATION |
        SAVANXP_GPU_CONNECTOR_FLAG_HOTPLUG_REFRESH |
        SAVANXP_GPU_CONNECTOR_FLAG_SAFE_MODE |
        SAVANXP_GPU_CONNECTOR_FLAG_ASYNC_PRESENT_EVENTS;

    if (g_cursor_queue.enabled) {
        flags |= SAVANXP_GPU_CONNECTOR_FLAG_CURSOR_PLANE;
    }

    refresh_cached_scanout_state();
    properties = {
        .flags = flags,
        .active_scanout_id = g_scanout_id,
        .preferred_width = g_preferred_scanout_width != 0 ? g_preferred_scanout_width : g_framebuffer_info.width,
        .preferred_height = g_preferred_scanout_height != 0 ? g_preferred_scanout_height : g_framebuffer_info.height,
        .batch_capacity = kPendingPresentCapacity,
        .max_dirty_rects = SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS,
        // The scanout is backed by the pages of an imported section, so any
        // size the importer can allocate works; the limit only keeps a mode
        // list finite.
        .max_width = kMaxModeWidth,
        .max_height = kMaxModeHeight,
        .max_bytes = kMaxModeWidth * kMaxModeHeight * static_cast<uint32_t>(sizeof(uint32_t)),
        .reserved = 0,
    };
}

bool normalize_present_batch_bounds(
    const savanxp_gpu_surface_present_batch& batch,
    const ImportedSurface& surface,
    uint32_t& x,
    uint32_t& y,
    uint32_t& width,
    uint32_t& height) {
    bool any = false;
    uint32_t min_x = surface.info.width;
    uint32_t min_y = surface.info.height;
    uint32_t max_x = 0;
    uint32_t max_y = 0;

    if ((batch.flags & SAVANXP_GPU_SURFACE_PRESENT_BATCH_FLAG_FULL_SURFACE) != 0) {
        x = 0;
        y = 0;
        width = surface.info.width;
        height = surface.info.height;
        return width != 0 && height != 0;
    }

    if (batch.rect_count == 0 || batch.rect_count > SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS) {
        return false;
    }

    for (uint32_t index = 0; index < batch.rect_count; ++index) {
        const savanxp_gpu_dirty_rect& rect = batch.rects[index];
        uint64_t rect_right = 0;
        uint64_t rect_bottom = 0;
        uint32_t clipped_x = rect.x;
        uint32_t clipped_y = rect.y;
        uint32_t clipped_right = 0;
        uint32_t clipped_bottom = 0;

        if (rect.width == 0 || rect.height == 0 ||
            rect.x >= surface.info.width || rect.y >= surface.info.height) {
            continue;
        }

        rect_right = static_cast<uint64_t>(rect.x) + rect.width;
        rect_bottom = static_cast<uint64_t>(rect.y) + rect.height;
        clipped_right = rect_right > surface.info.width ? surface.info.width : static_cast<uint32_t>(rect_right);
        clipped_bottom = rect_bottom > surface.info.height ? surface.info.height : static_cast<uint32_t>(rect_bottom);
        if (clipped_right <= clipped_x || clipped_bottom <= clipped_y) {
            continue;
        }

        if (!any) {
            min_x = clipped_x;
            min_y = clipped_y;
            max_x = clipped_right;
            max_y = clipped_bottom;
            any = true;
            continue;
        }

        if (clipped_x < min_x) {
            min_x = clipped_x;
        }
        if (clipped_y < min_y) {
            min_y = clipped_y;
        }
        if (clipped_right > max_x) {
            max_x = clipped_right;
        }
        if (clipped_bottom > max_y) {
            max_y = clipped_bottom;
        }
    }

    if (!any || max_x <= min_x || max_y <= min_y) {
        return false;
    }

    x = min_x;
    y = min_y;
    width = max_x - min_x;
    height = max_y - min_y;
    return true;
}

uint64_t reserve_present_sequence(uint64_t requested_sequence) {
    const uint64_t sequence =
        requested_sequence != 0 && requested_sequence == g_next_present_sequence
            ? requested_sequence
            : g_next_present_sequence;
    g_next_present_sequence = sequence + 1u;
    g_last_submitted_present_sequence = sequence;
    g_gpu_stats.present_enqueued += 1u;
    return sequence;
}

void remember_retired_present(uint64_t first_sequence, uint64_t last_sequence, bool failed) {
    if (first_sequence == 0 || last_sequence == 0 || last_sequence < first_sequence) {
        return;
    }

    RetiredPresentStatus& entry = g_retired_present_history[g_retired_present_history_next];
    entry = {
        .valid = true,
        .failed = failed,
        .reserved0 = 0,
        .reserved1 = 0,
        .first_sequence = first_sequence,
        .last_sequence = last_sequence,
    };
    g_retired_present_history_next =
        static_cast<uint32_t>((g_retired_present_history_next + 1u) % kRetiredPresentHistoryCapacity);
    if (last_sequence > g_last_retired_present_sequence) {
        g_last_retired_present_sequence = last_sequence;
    }
    signal_driver_event(g_present_retire_event);
}

bool query_retired_present(uint64_t sequence, bool& failed) {
    if (sequence == 0) {
        failed = false;
        return true;
    }

    for (uint32_t index = 0; index < kRetiredPresentHistoryCapacity; ++index) {
        const RetiredPresentStatus& entry = g_retired_present_history[index];
        if (entry.valid && sequence >= entry.first_sequence && sequence <= entry.last_sequence) {
            failed = entry.failed;
            return true;
        }
    }

    if (sequence <= g_last_retired_present_sequence) {
        failed = false;
        return true;
    }
    return false;
}

void retire_pending_presents_as_failed() {
    for (uint32_t index = 0; index < kPendingPresentCapacity; ++index) {
        const PendingPresent& present = g_pending_presents[index];
        if (!present.in_use || present.sequence == 0) {
            continue;
        }
        remember_retired_present(
            present.first_sequence != 0 ? present.first_sequence : present.sequence,
            present.sequence,
            true);
    }
}

void reset_present_tracking() {
    retire_pending_presents_as_failed();
    memset(g_command_slots, 0, sizeof(g_command_slots));
    memset(g_pending_presents, 0, sizeof(g_pending_presents));
    memset(g_pending_present_order, 0, sizeof(g_pending_present_order));
    g_pending_present_count = 0;
}

bool reserve_command_slot(uint16_t& slot_index) {
    for (uint16_t index = 0; index < g_command_slot_capacity; ++index) {
        if (g_command_slots[index].in_use) {
            continue;
        }
        g_command_slots[index] = {};
        g_command_slots[index].in_use = true;
        g_command_slots[index].head_descriptor = static_cast<uint16_t>(index * 2u);
        slot_index = index;
        return true;
    }
    return false;
}

bool wait_for_command_slot_reservation(uint16_t& slot_index) {
    if (reserve_command_slot(slot_index)) {
        return true;
    }

    for (uint32_t spin = 0; spin < kCommandActivePollIterations; ++spin) {
        service_queue_progress();
        if (reserve_command_slot(slot_index)) {
            return true;
        }
        pause_briefly();
    }

    const uint64_t deadline_tick = wait_deadline(kCommandWaitMs);
    for (;;) {
        service_queue_progress();
        if (reserve_command_slot(slot_index)) {
            return true;
        }
        if (!wait_for_gpu_tick(deadline_tick)) {
            break;
        }
    }

    g_gpu_stats.command_timeouts += 1u;
    console::write_line("virtio-gpu: wait timeout command slot reservation");
    enter_degraded_mode("wait timeout slot reservation");
    (void)recover_device("wait timeout slot reservation");
    return false;
}

void release_command_slot(uint16_t slot_index) {
    if (slot_index >= g_command_slot_capacity) {
        return;
    }
    g_command_slots[slot_index] = {};
}

bool command_slots_in_flight() {
    for (uint16_t index = 0; index < g_command_slot_capacity; ++index) {
        if (g_command_slots[index].in_use) {
            return true;
        }
    }
    return g_cursor_command.in_use;
}

bool reserve_pending_present_slot(uint32_t& pending_index) {
    for (uint32_t index = 0; index < kPendingPresentCapacity; ++index) {
        if (!g_pending_presents[index].in_use) {
            pending_index = index;
            return true;
        }
    }
    return false;
}

bool wait_for_pending_present_slot(uint32_t& pending_index) {
    if (reserve_pending_present_slot(pending_index)) {
        return true;
    }

    for (uint32_t spin = 0; spin < kSurfaceActivePollIterations; ++spin) {
        g_gpu_stats.wait_pending_slot_polls += 1u;
        service_queue_progress();
        if (reserve_pending_present_slot(pending_index)) {
            return true;
        }
        pause_briefly();
    }

    const uint64_t deadline_tick = wait_deadline(kSurfaceWaitMs);
    for (;;) {
        service_queue_progress();
        if (reserve_pending_present_slot(pending_index)) {
            return true;
        }
        if (!wait_for_gpu_tick(deadline_tick)) {
            break;
        }
        g_gpu_stats.wait_pending_slot_ticks += 1u;
    }

    g_gpu_stats.pending_slot_timeouts += 1u;
    console::write_line("virtio-gpu: wait timeout pending present slot");
    enter_degraded_mode("wait timeout pending slot");
    (void)recover_device("wait timeout pending slot");
    return false;
}

bool front_surface_ready_for_partial_present() {
    Surface* surface = front_surface();
    return surface != nullptr &&
        surface->resource_id != 0 &&
        surface->virtual_address != nullptr &&
        !resource_present_in_progress(surface->resource_id, kPendingPresentCapacity);
}

bool current_present_rect(const PendingPresent& present, savanxp_gpu_dirty_rect& rect) {
    if (present.rect_count != 0 && present.active_rect_index < present.rect_count) {
        rect = present.rects[present.active_rect_index];
        return rect.width != 0 && rect.height != 0;
    }

    rect = {
        .x = present.x,
        .y = present.y,
        .width = present.width,
        .height = present.height,
    };
    return rect.width != 0 && rect.height != 0;
}

void reset_pending_present_rects(PendingPresent& present) {
    present.rect_count = 0;
    present.active_rect_index = 0;
    memset(present.rects, 0, sizeof(present.rects));
}

bool append_pending_present_rect(PendingPresent& present, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) {
        return true;
    }

    if (present.rect_count >= SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS) {
        collapse_pending_present_to_bounds(present);
        return false;
    }

    present.rects[present.rect_count++] = {
        .x = x,
        .y = y,
        .width = width,
        .height = height,
    };
    return true;
}

void collapse_pending_present_to_bounds(PendingPresent& present) {
    reset_pending_present_rects(present);
    append_pending_present_rect(present, present.x, present.y, present.width, present.height);
}

void initialize_pending_present_batch_rects(PendingPresent& present, const ImportedSurface& surface, const savanxp_gpu_surface_present_batch& batch) {
    reset_pending_present_rects(present);
    if ((batch.flags & SAVANXP_GPU_SURFACE_PRESENT_BATCH_FLAG_FULL_SURFACE) != 0) {
        collapse_pending_present_to_bounds(present);
        return;
    }

    for (uint32_t rect_index = 0; rect_index < batch.rect_count; ++rect_index) {
        const savanxp_gpu_dirty_rect& rect = batch.rects[rect_index];
        uint64_t rect_right = 0;
        uint64_t rect_bottom = 0;
        uint32_t clipped_right = 0;
        uint32_t clipped_bottom = 0;

        if (rect.width == 0 || rect.height == 0 ||
            rect.x >= surface.info.width || rect.y >= surface.info.height) {
            continue;
        }

        rect_right = static_cast<uint64_t>(rect.x) + rect.width;
        rect_bottom = static_cast<uint64_t>(rect.y) + rect.height;
        clipped_right = rect_right > surface.info.width ? surface.info.width : static_cast<uint32_t>(rect_right);
        clipped_bottom = rect_bottom > surface.info.height ? surface.info.height : static_cast<uint32_t>(rect_bottom);
        if (clipped_right <= rect.x || clipped_bottom <= rect.y) {
            continue;
        }

        if (!append_pending_present_rect(present, rect.x, rect.y, clipped_right - rect.x, clipped_bottom - rect.y)) {
            return;
        }
    }

    if (present.rect_count == 0) {
        collapse_pending_present_to_bounds(present);
    }
}

void merge_pending_present_rect(PendingPresent& present, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    const uint32_t right = present.x + present.width;
    const uint32_t bottom = present.y + present.height;
    const uint32_t new_right = x + width;
    const uint32_t new_bottom = y + height;

    if (x < present.x) {
        present.x = x;
    }
    if (y < present.y) {
        present.y = y;
    }
    present.width = (new_right > right ? new_right : right) - present.x;
    present.height = (new_bottom > bottom ? new_bottom : bottom) - present.y;
}

void merge_pending_present_payload(PendingPresent& destination, const PendingPresent& source) {
    merge_pending_present_rect(destination, source.x, source.y, source.width, source.height);

    if (source.rect_count == 0) {
        if (destination.rect_count == 0) {
            collapse_pending_present_to_bounds(destination);
            return;
        }
        if (destination.rect_count < SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS) {
            if (!append_pending_present_rect(destination, source.x, source.y, source.width, source.height)) {
                return;
            }
        } else {
            collapse_pending_present_to_bounds(destination);
        }
        return;
    }

    if (destination.rect_count == 0) {
        reset_pending_present_rects(destination);
    }

    for (uint32_t rect_index = 0; rect_index < source.rect_count; ++rect_index) {
        const savanxp_gpu_dirty_rect& rect = source.rects[rect_index];
        if (destination.rect_count >= SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS) {
            collapse_pending_present_to_bounds(destination);
            return;
        }
        if (!append_pending_present_rect(destination, rect.x, rect.y, rect.width, rect.height)) {
            return;
        }
    }
}

void note_merged_present_submission(PendingPresent& present, uint64_t requested_sequence) {
    const uint64_t merged_sequence = reserve_present_sequence(requested_sequence);
    if (present.first_sequence == 0) {
        present.first_sequence = present.sequence != 0 ? present.sequence : merged_sequence;
    }
    present.sequence = merged_sequence;
    present.enqueue_tick = timer::ticks();
}

bool resource_present_in_progress(uint32_t resource_id, uint32_t exclude_index) {
    if (resource_id == 0) {
        return false;
    }

    for (uint32_t index = 0; index < kPendingPresentCapacity; ++index) {
        const PendingPresent& present = g_pending_presents[index];
        if (index == exclude_index ||
            !present.in_use ||
            present.resource_id != resource_id ||
            present.failed ||
            present.completed ||
            !present.started) {
            continue;
        }
        return true;
    }
    return false;
}

PendingPresent* latest_pending_present_for_resource(uint32_t resource_id) {
    if (resource_id == 0) {
        return nullptr;
    }

    for (uint32_t order_index = g_pending_present_count; order_index != 0; --order_index) {
        PendingPresent& present = g_pending_presents[g_pending_present_order[order_index - 1]];
        if (present.in_use && present.resource_id == resource_id) {
            return &present;
        }
    }
    return nullptr;
}

bool enqueue_pending_present(const PendingPresent& pending, uint32_t& pending_index) {
    if (!wait_for_pending_present_slot(pending_index) || g_pending_present_count >= kPendingPresentCapacity) {
        return false;
    }

    g_pending_presents[pending_index] = pending;
    if (g_pending_presents[pending_index].rect_count == 0) {
        collapse_pending_present_to_bounds(g_pending_presents[pending_index]);
    }
    g_pending_presents[pending_index].active_rect_index = 0;
    g_pending_presents[pending_index].in_use = true;
    g_pending_presents[pending_index].sequence = reserve_present_sequence(g_pending_presents[pending_index].requested_sequence);
    g_pending_presents[pending_index].first_sequence = g_pending_presents[pending_index].sequence;
    g_pending_presents[pending_index].enqueue_tick = timer::ticks();
    g_pending_present_order[g_pending_present_count++] = pending_index;
    if (g_pending_present_count > g_gpu_stats.pending_depth_max) {
        g_gpu_stats.pending_depth_max = g_pending_present_count;
    }
    return true;
}

void release_pending_head() {
    if (g_pending_present_count == 0) {
        return;
    }
    for (uint32_t index = 1; index < g_pending_present_count; ++index) {
        g_pending_present_order[index - 1] = g_pending_present_order[index];
    }
    g_pending_present_count -= 1;
}

bool submit_command_slot(uint16_t slot_index, const void* request, size_t request_bytes, size_t response_bytes) {
    AtomicSectionGuard queue_guard(g_control_queue_access_active, true, kCommandActivePollIterations);
    if (!g_ready || !g_control_queue.enabled || slot_index >= g_command_slot_capacity || request == nullptr ||
        request_bytes == 0 || response_bytes == 0 ||
        request_bytes > kRequestBufferBytes || response_bytes > kResponseBufferBytes || !queue_guard.locked()) {
        return false;
    }

    CommandSlot& slot = g_command_slots[slot_index];
    if (!slot.in_use) {
        return false;
    }

    const VirtioGpuCtrlHdr* header = reinterpret_cast<const VirtioGpuCtrlHdr*>(request);
    const uint32_t request_type = header != nullptr ? header->type : 0;

    void* request_buffer = slot_request_buffer(slot_index);
    void* response_buffer = slot_response_buffer(slot_index);
    memcpy(request_buffer, request, request_bytes);
    memset(response_buffer, 0, response_bytes);
    slot.completed = false;
    slot.response_bytes = static_cast<uint16_t>(response_bytes);
    slot.response_type = 0;
    slot.request_type = request_type;
    slot.submit_tick = timer::ticks();

    virtio_pci::Descriptor* descriptors = virtio_pci::queue_descriptors(g_control_queue);
    const uint16_t head = slot.head_descriptor;
    descriptors[head] = {
        .addr = slot_request_physical(slot_index),
        .len = static_cast<uint32_t>(request_bytes),
        .flags = virtio_pci::kDescriptorFlagNext,
        .next = static_cast<uint16_t>(head + 1u),
    };
    descriptors[head + 1u] = {
        .addr = slot_response_physical(slot_index),
        .len = static_cast<uint32_t>(response_bytes),
        .flags = virtio_pci::kDescriptorFlagWrite,
        .next = 0,
    };

    if (!virtio_pci::submit_descriptor_head(g_control_queue, head)) {
        return false;
    }
    virtio_pci::memory_barrier();
    virtio_pci::notify_queue(g_device, g_control_queue);
    if (slot.stage == kCommandStageSync) {
        g_gpu_stats.sync_command_submitted += 1u;
    }
    return true;
}

bool submit_cursor_command(const void* request, size_t request_bytes, size_t response_bytes) {
    AtomicSectionGuard queue_guard(g_cursor_queue_access_active, true, kCommandActivePollIterations);
    if (!g_ready || !g_cursor_queue.enabled || request == nullptr || request_bytes == 0 || response_bytes == 0 ||
        request_bytes > kCursorRequestBufferBytes || response_bytes > kCursorResponseBufferBytes ||
        g_cursor_command.in_use || !queue_guard.locked()) {
        return false;
    }

    VirtioGpuCtrlHdr const* header = reinterpret_cast<VirtioGpuCtrlHdr const*>(request);
    virtio_pci::Descriptor* descriptors = virtio_pci::queue_descriptors(g_cursor_queue);
    void* request_buffer = cursor_request_buffer();
    void* response_buffer = cursor_response_buffer();

    memcpy(request_buffer, request, request_bytes);
    memset(response_buffer, 0, response_bytes);

    g_cursor_command = {};
    g_cursor_command.in_use = true;
    g_cursor_command.head_descriptor = 0;
    g_cursor_command.request_type = header != nullptr ? header->type : 0;
    g_cursor_command.submit_tick = timer::ticks();

    descriptors[0] = {
        .addr = cursor_request_physical(),
        .len = static_cast<uint32_t>(request_bytes),
        .flags = virtio_pci::kDescriptorFlagNext,
        .next = 1,
    };
    descriptors[1] = {
        .addr = cursor_response_physical(),
        .len = static_cast<uint32_t>(response_bytes),
        .flags = virtio_pci::kDescriptorFlagWrite,
        .next = 0,
    };

    if (!virtio_pci::submit_descriptor_head(g_cursor_queue, 0)) {
        g_cursor_command = {};
        return false;
    }

    virtio_pci::memory_barrier();
    virtio_pci::notify_queue(g_device, g_cursor_queue);
    return true;
}

void poll_cursor_completions() {
    AtomicSectionGuard queue_guard(g_cursor_queue_access_active, false, 0);
    if (!g_ready || !g_cursor_queue.enabled || !g_cursor_command.in_use) {
        return;
    }
    if (!queue_guard.locked()) {
        return;
    }

    const volatile virtio_pci::UsedHeader* used = virtio_pci::queue_used_header(g_cursor_queue);
    const virtio_pci::UsedElement* ring = virtio_pci::queue_used_ring(g_cursor_queue);

    while (g_cursor_queue.last_used_index != used->idx) {
        virtio_pci::memory_barrier();
        const virtio_pci::UsedElement element = ring[g_cursor_queue.last_used_index % g_cursor_queue.size];
        g_cursor_queue.last_used_index = static_cast<uint16_t>(g_cursor_queue.last_used_index + 1u);
        if (element.id != 0 || !g_cursor_command.in_use) {
            continue;
        }

        VirtioGpuCtrlHdr const* response = reinterpret_cast<VirtioGpuCtrlHdr const*>(cursor_response_buffer());
        g_cursor_command.completed = true;
        /* QEMU consumes cursorq requests with a zero-length used entry and
         * no response header. Other devices may return OK_NODATA. A used
         * entry is still mandatory; a short nonempty response is invalid. */
        g_cursor_command.response_type = element.len == 0 ? kVirtioGpuRespOkNoData :
            (element.len >= sizeof(VirtioGpuCtrlHdr) ? response->type : 0u);
        g_last_response_type = g_cursor_command.response_type;
        g_gpu_stats.command_completions += 1u;
    }
}

void drain_present_pipeline() {
    finalize_completed_presents();
    submit_ready_deferred_presents();
    finalize_completed_presents();
}

void drain_transport_queues() {
    poll_command_completions();
    poll_cursor_completions();
}

void service_queue_progress() {
    drain_transport_queues();
    drain_present_pipeline();
}

bool wait_for_cursor_command() {
    for (uint32_t spin = 0; spin < kCommandActivePollIterations; ++spin) {
        poll_cursor_completions();
        if (!g_cursor_command.in_use || g_cursor_command.completed) {
            break;
        }
        pause_briefly();
    }

    if (g_cursor_command.in_use && !g_cursor_command.completed) {
        const uint64_t deadline_tick = wait_deadline(kCommandWaitMs);
        for (;;) {
            poll_cursor_completions();
            if (!g_cursor_command.in_use || g_cursor_command.completed) {
                break;
            }
            if (!wait_for_gpu_tick(deadline_tick)) {
                g_gpu_stats.command_timeouts += 1u;
                break;
            }
        }
    }

    if (!g_cursor_command.in_use) {
        return false;
    }

    const bool success = g_cursor_command.completed && g_cursor_command.response_type == kVirtioGpuRespOkNoData;
    if (!success) {
        const char* request_name = request_type_name(g_cursor_command.request_type);
        if (request_name != nullptr) {
            console::printf("virtio-gpu: cursor command failed request=%s\n", request_name);
        }
    }
    g_cursor_command = {};
    return success;
}

void finalize_completed_presents() {
    while (g_pending_present_count != 0) {
        PendingPresent& present = g_pending_presents[g_pending_present_order[0]];
        if (!present.in_use || !present.completed) {
            break;
        }

        remember_retired_present(
            present.first_sequence != 0 ? present.first_sequence : present.sequence,
            present.sequence,
            present.failed);
        if (!present.failed) {
            const uint64_t completion_tick = timer::ticks();
            const uint64_t elapsed_ticks =
                completion_tick >= present.enqueue_tick ? (completion_tick - present.enqueue_tick) : 0u;
            g_gpu_stats.present_completed += 1u;
            g_gpu_stats.present_end_to_end_ticks += elapsed_ticks;
            g_gpu_stats.present_end_to_end_samples += 1u;
            if (elapsed_ticks > g_gpu_stats.present_end_to_end_max_ticks) {
                g_gpu_stats.present_end_to_end_max_ticks = elapsed_ticks;
            }
            if (present.target == kPendingPresentTargetPrimary) {
                g_front_surface_index = present.surface_index;
            }
            g_scanout_resource_id = present.resource_id;
            if (present.virtual_address != nullptr) {
                console::set_external_framebuffer(present.virtual_address, present.info);
            }
        }

        present = {};
        release_pending_head();
    }
}

CommandStage next_present_stage(PendingPresent& present, CommandStage completed_stage) {
    switch (completed_stage) {
        case kCommandStagePresentTransfer:
            return kCommandStagePresentFlush;
        case kCommandStagePresentFlush:
            if (present.active_rect_index + 1u < present.rect_count) {
                present.active_rect_index += 1u;
                return kCommandStagePresentTransfer;
            }
            return present.resource_id != 0 && present.resource_id != g_scanout_resource_id
                ? kCommandStagePresentScanout
                : kCommandStageNone;
        default:
            return kCommandStageNone;
    }
}

void submit_ready_deferred_presents() {
    for (uint32_t order_index = 0; order_index < g_pending_present_count; ++order_index) {
        const uint32_t pending_index = g_pending_present_order[order_index];
        PendingPresent& present = g_pending_presents[pending_index];
        if (!present.in_use || present.completed || present.failed || present.stage_in_flight) {
            continue;
        }
        if (!present.started && resource_present_in_progress(present.resource_id, pending_index)) {
            continue;
        }

        const SubmitPresentResult submit_result = submit_next_present_stage(pending_index);
        if (submit_result == kSubmitPresentDeferred) {
            break;
        }
        if (submit_result == kSubmitPresentFailed) {
            present.failed = true;
            present.completed = true;
        }
    }
}

void poll_command_completions() {
    AtomicSectionGuard queue_guard(g_control_queue_access_active, false, 0);
    if (!g_ready || !g_control_queue.enabled) {
        return;
    }
    if (!queue_guard.locked()) {
        return;
    }

    const volatile virtio_pci::UsedHeader* used = virtio_pci::queue_used_header(g_control_queue);
    const virtio_pci::UsedElement* ring = virtio_pci::queue_used_ring(g_control_queue);

    while (true) {
        virtio_pci::memory_barrier();
        if (g_control_queue.last_used_index == used->idx) {
            break;
        }

        const virtio_pci::UsedElement element = ring[g_control_queue.last_used_index % g_control_queue.size];
        g_control_queue.last_used_index = static_cast<uint16_t>(g_control_queue.last_used_index + 1u);
        if (element.id >= g_control_queue.size || (element.id % 2u) != 0) {
            continue;
        }

        const uint16_t slot_index = static_cast<uint16_t>(element.id / 2u);
        if (slot_index >= g_command_slot_capacity) {
            continue;
        }

        CommandSlot& slot = g_command_slots[slot_index];
        if (!slot.in_use || slot.head_descriptor != element.id) {
            continue;
        }

        const uint64_t completion_tick = timer::ticks();
        const uint64_t elapsed_ticks = completion_tick >= slot.submit_tick ? (completion_tick - slot.submit_tick) : 0u;
        const VirtioGpuCtrlHdr* response = reinterpret_cast<const VirtioGpuCtrlHdr*>(slot_response_buffer(slot_index));
        slot.completed = true;
        slot.response_type = response->type;
        g_last_response_type = slot.response_type;
        g_gpu_stats.command_completions += 1u;
        switch (slot.stage) {
            case kCommandStageSync:
                g_gpu_stats.sync_command_ticks += elapsed_ticks;
                break;
            case kCommandStagePresentTransfer:
                g_gpu_stats.transfer_stage_ticks += elapsed_ticks;
                break;
            case kCommandStagePresentFlush:
                g_gpu_stats.flush_stage_ticks += elapsed_ticks;
                break;
            case kCommandStagePresentScanout:
                g_gpu_stats.scanout_stage_ticks += elapsed_ticks;
                break;
            default:
                break;
        }

        if (slot.stage != kCommandStageSync && slot.pending_present_index < kPendingPresentCapacity) {
            const uint32_t pending_present_index = slot.pending_present_index;
            const CommandStage completed_stage = slot.stage;
            const uint32_t response_type = slot.response_type;
            PendingPresent& present = g_pending_presents[pending_present_index];
            present.stage_in_flight = false;
            release_command_slot(slot_index);
            if (present.in_use) {
                if (response_type != kVirtioGpuRespOkNoData) {
                    present.failed = true;
                    present.completed = true;
                } else {
                    present.next_stage = next_present_stage(present, completed_stage);
                    if (present.next_stage == kCommandStageNone) {
                        present.completed = true;
                    }
                }
            }
        }
    }

}

bool queue_progress_pending() {
    return command_slots_in_flight() || g_pending_present_count != 0;
}

uint32_t consume_device_config_events() {
    const uint32_t events = device_cfg()->events_read;
    if (events != 0) {
        device_cfg()->events_clear = events;
    }
    return events;
}

void process_device_config_events(uint32_t events) {
    if ((events & kVirtioGpuEventDisplay) != 0) {
        if (!refresh_scanouts(false)) {
            if (!enter_degraded_mode("scanout refresh failed")) {
                (void)recover_device("scanout refresh failed");
            } else {
                signal_driver_event(g_scanout_event);
            }
        }
    }
}

bool service_background_pass() {
    const bool irq_work_pending = atomic_exchange_u32(g_irq_work_pending, 0u) != 0;
    const bool scanout_refresh_pending = atomic_exchange_u32(g_scanout_refresh_pending, 0u) != 0;
    if (!irq_work_pending && !queue_progress_pending() && !scanout_refresh_pending) {
        return false;
    }

    service_queue_progress();
    if (scanout_refresh_pending || irq_work_pending) {
        // A shared MSI-X vector cannot distinguish a config-change from a queue
        // completion, so check the device config events on any interrupt work.
        process_device_config_events(consume_device_config_events());
    }
    return true;
}

bool wait_for_command_slot(uint16_t slot_index, uint64_t wait_ms = kCommandWaitMs) {
    if (slot_index >= g_command_slot_capacity || !g_command_slots[slot_index].in_use) {
        return false;
    }

    for (uint32_t spin = 0; spin < kCommandActivePollIterations; ++spin) {
        g_gpu_stats.wait_command_polls += 1u;
        service_queue_progress();
        if (g_command_slots[slot_index].completed) {
            return true;
        }
        pause_briefly();
    }

    const uint64_t deadline_tick = wait_deadline(wait_ms);
    for (;;) {
        service_queue_progress();
        if (g_command_slots[slot_index].completed) {
            return true;
        }
        if (!wait_for_gpu_tick(deadline_tick)) {
            break;
        }
        g_gpu_stats.wait_command_ticks += 1u;
    }
    g_gpu_stats.command_timeouts += 1u;
    const char* request_name = request_type_name(g_command_slots[slot_index].request_type);
    if (request_name != nullptr) {
        console::printf("virtio-gpu: wait timeout request=%s slot=%u\n", request_name, static_cast<unsigned>(slot_index));
    }
    enter_degraded_mode("wait timeout command");
    (void)recover_device("wait timeout command");
    return false;
}

bool submit_command(const void* request, size_t request_bytes, void* response, size_t response_bytes,
                    uint64_t wait_ms = kCommandWaitMs) {
    if (response == nullptr) {
        return false;
    }

    uint16_t slot_index = 0;
    if (!wait_for_command_slot_reservation(slot_index)) {
        return false;
    }

    g_command_slots[slot_index].stage = kCommandStageSync;
    g_command_slots[slot_index].pending_present_index = 0;
    if (!submit_command_slot(slot_index, request, request_bytes, response_bytes) ||
        !wait_for_command_slot(slot_index, wait_ms)) {
        release_command_slot(slot_index);
        return false;
    }

    memcpy(response, slot_response_buffer(slot_index), response_bytes);
    release_command_slot(slot_index);
    return true;
}

bool send_ok_nodata_command(const void* request, size_t request_bytes) {
    VirtioGpuCtrlHdr response = {};
    if (!submit_command(request, request_bytes, &response, sizeof(response))) {
        g_last_response_type = 0;
        return false;
    }
    g_last_response_type = response.type;
    return response.type == kVirtioGpuRespOkNoData;
}

bool device_offers_virgl() {
    volatile virtio_pci::CommonCfg* cfg = virtio_pci::common_cfg(g_device);
    cfg->device_feature_select = 0;
    virtio_pci::memory_barrier();
    return (cfg->device_feature & kVirtioGpuFeatureVirgl) != 0;
}

uint32_t driver_features_word0() {
    return g_adapter.virgl.negotiated ? kVirtioGpuFeatureVirgl : 0u;
}

bool get_capset_info(uint32_t index, VirtioGpuRespCapsetInfo& info) {
    VirtioGpuGetCapsetInfo request = {};
    initialize_header(request.header, kVirtioGpuCmdGetCapsetInfo);
    request.capset_index = index;
    if (!submit_command(&request, sizeof(request), &info, sizeof(info))) {
        g_last_response_type = 0;
        return false;
    }
    g_last_response_type = info.header.type;
    return info.header.type == kVirtioGpuRespOkCapsetInfo;
}

// Picks the newest capset the device describes (virgl2 over virgl) and copies
// it. Without one the device still works, in 2D only.
bool load_virgl_capset() {
    VirglState& virgl = g_adapter.virgl;
    const uint32_t count = device_cfg()->num_capsets;
    virgl.capset_count = count;
    VirtioGpuRespCapsetInfo best = {};
    for (uint32_t index = 0; index < count; ++index) {
        VirtioGpuRespCapsetInfo info = {};
        if (!get_capset_info(index, info)) {
            log_command_failure("GET_CAPSET_INFO");
            continue;
        }
        if (info.capset_id != kVirtioGpuCapsetVirgl && info.capset_id != kVirtioGpuCapsetVirgl2) {
            continue;
        }
        if (info.capset_max_size == 0 || info.capset_max_size > kVirglCapsetMaxBytes) {
            console::printf("virtio-gpu: virgl capset=%u size=%u too large, ignored\n",
                static_cast<unsigned>(info.capset_id), static_cast<unsigned>(info.capset_max_size));
            continue;
        }
        if (info.capset_id > best.capset_id) {
            best = info;
        }
    }
    if (best.capset_id == 0) {
        return false;
    }

    VirtioGpuGetCapset request = {};
    initialize_header(request.header, kVirtioGpuCmdGetCapset);
    request.capset_id = best.capset_id;
    request.capset_version = best.capset_max_version;
    static uint8_t response[sizeof(VirtioGpuCtrlHdr) + kVirglCapsetMaxBytes];
    const size_t response_bytes = sizeof(VirtioGpuCtrlHdr) + best.capset_max_size;
    if (!submit_command(&request, sizeof(request), response, response_bytes)) {
        log_command_failure("GET_CAPSET");
        return false;
    }
    const VirtioGpuCtrlHdr* header = reinterpret_cast<const VirtioGpuCtrlHdr*>(response);
    g_last_response_type = header->type;
    if (header->type != kVirtioGpuRespOkCapset) {
        log_command_failure("GET_CAPSET");
        return false;
    }
    memcpy(virgl.capset, response + sizeof(VirtioGpuCtrlHdr), best.capset_max_size);
    virgl.capset_id = best.capset_id;
    virgl.capset_version = best.capset_max_version;
    virgl.capset_size = best.capset_max_size;
    virgl.capset_ready = true;
    return true;
}

bool destroy_resource(uint32_t resource_id);
bool attach_resource_backing(uint32_t resource_id, const uint64_t* physical_pages, uint64_t page_count);

// --- 3D (virgl) ------------------------------------------------------------
//
// Contexts and resources live in fixed tables. A context's virtio id is its
// index + 1; a resource's is kFirst3dResourceId + its index. Every command is
// fenced and waited for, so a call returns once the host has finished it.

int negative_status(sx_status code) {
    return -static_cast<int>(code);
}

bool send_3d_command(void* request, size_t request_bytes, uint32_t context_id) {
    VirtioGpuCtrlHdr* header = static_cast<VirtioGpuCtrlHdr*>(request);
    // initialize_header already fenced it: the answer waits for the host.
    header->ctx_id = context_id;
    VirtioGpuCtrlHdr response = {};
    if (!submit_command(request, request_bytes, &response, sizeof(response), k3dCommandWaitMs)) {
        g_last_response_type = 0;
        log_command_failure(request_type_name(header->type));
        return false;
    }
    g_last_response_type = response.type;
    if (response.type != kVirtioGpuRespOkNoData) {
        log_command_failure(request_type_name(header->type));
        return false;
    }
    return true;
}

// Resolves a context id the caller passed. SX_EIO for a context the device
// lost in a reset, SX_EINVAL for one that is not the caller's.
int lookup_context(uint32_t pid, uint32_t context_id, uint32_t& index) {
    if (context_id == 0 || context_id > k3dContextCount) {
        return negative_status(SX_EINVAL);
    }
    const Context3d& context = g_adapter.virgl.contexts[context_id - 1u];
    if (!context.in_use || context.owner_pid != pid) {
        return negative_status(SX_EINVAL);
    }
    if (context.lost) {
        return negative_status(SX_EIO);
    }
    index = context_id - 1u;
    return 0;
}

int lookup_resource(uint32_t pid, uint32_t context_index, uint32_t resource_id, uint32_t& index) {
    if (resource_id < kFirst3dResourceId || resource_id >= kFirst3dResourceId + k3dResourceCount) {
        return negative_status(SX_EINVAL);
    }
    const Resource3d& resource = g_adapter.virgl.resources[resource_id - kFirst3dResourceId];
    if (!resource.in_use || resource.owner_pid != pid || resource.context_index != context_index) {
        return negative_status(SX_EINVAL);
    }
    index = resource_id - kFirst3dResourceId;
    return 0;
}

void forget_resource(Resource3d& resource) {
    if (resource.section != nullptr) {
        object::Header* header = &resource.section->header;
        object::release(header);
    }
    memset(&resource, 0, sizeof(resource));
}

// Detach and unref on the host (unless the device was reset), then drop the
// section reference.
void destroy_resource_slot(uint32_t index, bool host_alive) {
    Resource3d& resource = g_adapter.virgl.resources[index];
    const uint32_t resource_id = kFirst3dResourceId + index;
    if (host_alive && g_ready) {
        VirtioGpuCtxResource detach = {};
        initialize_header(detach.header, kVirtioGpuCmdCtxDetachResource);
        detach.resource_id = resource_id;
        (void)send_3d_command(&detach, sizeof(detach), resource.context_index + 1u);
        (void)destroy_resource(resource_id);
    }
    forget_resource(resource);
}

void destroy_context_slot(uint32_t index) {
    Context3d& context = g_adapter.virgl.contexts[index];
    const bool host_alive = !context.lost;
    for (uint32_t resource = 0; resource < k3dResourceCount; ++resource) {
        const Resource3d& slot = g_adapter.virgl.resources[resource];
        if (slot.in_use && slot.context_index == index) {
            destroy_resource_slot(resource, host_alive);
        }
    }
    if (host_alive && g_ready) {
        VirtioGpuCtrlHdr request = {};
        initialize_header(request, kVirtioGpuCmdCtxDestroy);
        (void)send_3d_command(&request, sizeof(request), index + 1u);
    }
    memset(&context, 0, sizeof(context));
}

// A reset wipes every host object. The tables keep their entries so that the
// owners get SX_EIO instead of someone else's context, and free them later.
void mark_3d_contexts_lost() {
    uint32_t lost = 0;
    for (Context3d& context : g_adapter.virgl.contexts) {
        if (context.in_use && !context.lost) {
            context.lost = true;
            lost += 1u;
        }
    }
    if (lost != 0) {
        console::printf("virtio-gpu: reset lost %u 3d context(s)\n", static_cast<unsigned>(lost));
    }
}

bool virgl_available() {
    return g_ready && !g_degraded && g_adapter.virgl.capset_ready;
}


bool get_display_info(VirtioGpuRespDisplayInfo& display_info) {
    VirtioGpuCtrlHdr request = {};
    initialize_header(request, kVirtioGpuCmdGetDisplayInfo);
    if (!submit_command(&request, sizeof(request), &display_info, sizeof(display_info))) {
        g_last_response_type = 0;
        return false;
    }
    g_last_response_type = display_info.header.type;
    return display_info.header.type == kVirtioGpuRespOkDisplayInfo;
}

Surface* surface_at(uint32_t surface_index) {
    if (surface_index >= kGpuSurfaceCount) {
        return nullptr;
    }
    return &g_surfaces[surface_index];
}

Surface* front_surface() {
    return surface_at(g_front_surface_index);
}

ImportedSurface* imported_surface_at(uint32_t surface_id) {
    if (surface_id == 0) {
        return nullptr;
    }

    for (ImportedSurface& surface : g_imported_surfaces) {
        if (surface.in_use && surface.surface_id == surface_id) {
            return &surface;
        }
    }
    return nullptr;
}

bool imported_surface_is_critical(const ImportedSurface& surface) {
    return (surface.flags & SAVANXP_GPU_SURFACE_FLAG_SCANOUT) != 0 ||
        surface.resource_id == g_scanout_resource_id;
}

void abandon_imported_surface(ImportedSurface& surface, const char* reason) {
    if (!surface.in_use) {
        return;
    }

    const bool restore_front_surface = imported_surface_is_critical(surface);
    if (reason != nullptr) {
        console::printf(
            "virtio-gpu: drop imported surface=%u %s\n",
            static_cast<unsigned>(surface.surface_id),
            reason);
    }
    if (restore_front_surface) {
        g_scanout_resource_id = 0;
        (void)ensure_primary_scanout_restored();
    }
    if (surface.virtual_address != nullptr && surface.page_count != 0) {
        (void)vm::unmap_kernel_pages(surface.virtual_address, surface.page_count);
    }
    if (surface.section != nullptr) {
        object::Header* header = &surface.section->header;
        object::release(header);
    }
    memset(&surface, 0, sizeof(surface));
}

bool create_resource_with_format(uint32_t resource_id, const savanxp_fb_info& info, uint32_t format) {
    VirtioGpuResourceCreate2d request = {};
    initialize_header(request.header, kVirtioGpuCmdResourceCreate2d);
    request.resource_id = resource_id;
    request.format = format;
    request.width = info.width;
    request.height = info.height;
    if (send_ok_nodata_command(&request, sizeof(request))) {
        return true;
    }
    log_command_failure("RESOURCE_CREATE_2D");
    return false;
}

bool create_resource(uint32_t resource_id, const savanxp_fb_info& info) {
    return create_resource_with_format(resource_id, info, kVirtioGpuFormatB8G8R8X8Unorm);
}

bool destroy_resource(uint32_t resource_id) {
    if (resource_id == 0) {
        return false;
    }

    VirtioGpuResourceUnref request = {};
    initialize_header(request.header, kVirtioGpuCmdResourceUnref);
    request.resource_id = resource_id;
    if (resource_id == g_scanout_resource_id) {
        g_scanout_resource_id = 0;
    }
    return send_ok_nodata_command(&request, sizeof(request));
}

bool attach_resource_backing(uint32_t resource_id, const uint64_t* physical_pages, uint64_t page_count) {
    if (resource_id == 0 || physical_pages == nullptr || page_count == 0) {
        return false;
    }

    const size_t entry_capacity = (kRequestBufferBytes - sizeof(VirtioGpuResourceAttachBackingHeader)) / sizeof(VirtioGpuMemEntry);
    if (entry_capacity == 0) {
        return false;
    }

    VirtioGpuMemEntry* entries = static_cast<VirtioGpuMemEntry*>(
        heap::allocate(entry_capacity * sizeof(VirtioGpuMemEntry), alignof(VirtioGpuMemEntry)));
    if (entries == nullptr) {
        return false;
    }

    size_t entry_count = 0;
    uint64_t run_base = physical_pages[0];
    uint64_t run_length = memory::kPageSize;
    bool success = false;

    for (uint64_t page_index = 1; page_index < page_count; ++page_index) {
        if (physical_pages[page_index] == (run_base + run_length) &&
            run_length + memory::kPageSize <= 0xffffffffu) {
            run_length += memory::kPageSize;
            continue;
        }

        if (entry_count >= entry_capacity) {
            heap::free(entries);
            return false;
        }
        entries[entry_count++] = {
            .addr = run_base,
            .length = static_cast<uint32_t>(run_length),
            .padding = 0,
        };
        run_base = physical_pages[page_index];
        run_length = memory::kPageSize;
    }

    if (entry_count >= entry_capacity) {
        heap::free(entries);
        return false;
    }
    entries[entry_count++] = {
        .addr = run_base,
        .length = static_cast<uint32_t>(run_length),
        .padding = 0,
    };

    const size_t request_bytes = sizeof(VirtioGpuResourceAttachBackingHeader) + (entry_count * sizeof(VirtioGpuMemEntry));
    uint8_t* request_bytes_buffer = static_cast<uint8_t*>(heap::allocate(request_bytes, alignof(VirtioGpuMemEntry)));
    if (request_bytes_buffer == nullptr) {
        heap::free(entries);
        return false;
    }

    memset(request_bytes_buffer, 0, request_bytes);
    VirtioGpuResourceAttachBackingHeader* request = reinterpret_cast<VirtioGpuResourceAttachBackingHeader*>(request_bytes_buffer);
    initialize_header(request->header, kVirtioGpuCmdResourceAttachBacking);
    request->resource_id = resource_id;
    request->nr_entries = static_cast<uint32_t>(entry_count);
    memcpy(request_bytes_buffer + sizeof(*request), entries, entry_count * sizeof(VirtioGpuMemEntry));
    success = send_ok_nodata_command(request_bytes_buffer, request_bytes);

    heap::free(request_bytes_buffer);
    heap::free(entries);
    if (!success) {
        log_command_failure("RESOURCE_ATTACH_BACKING");
    }
    return success;
}

bool build_scanout_request_for_resource(uint32_t resource_id, const savanxp_fb_info& info, VirtioGpuSetScanout& request) {
    if (resource_id == 0) {
        return false;
    }

    request = {};
    initialize_header(request.header, kVirtioGpuCmdSetScanout);
    request.rect = {
        .x = 0,
        .y = 0,
        .width = info.width,
        .height = info.height,
    };
    request.scanout_id = g_scanout_id;
    request.resource_id = resource_id;
    return true;
}

bool set_scanout_resource(uint32_t resource_id, const savanxp_fb_info& info) {
    VirtioGpuSetScanout request = {};
    if (resource_id == g_scanout_resource_id) {
        return true;
    }
    if (!(build_scanout_request_for_resource(resource_id, info, request) &&
        send_ok_nodata_command(&request, sizeof(request)))) {
        return false;
    }
    g_scanout_resource_id = resource_id;
    return true;
}

bool build_transfer_request_for_resource(
    uint32_t resource_id,
    const savanxp_fb_info& info,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    VirtioGpuTransferToHost2d& request) {
    if (resource_id == 0) {
        return false;
    }

    request = {};
    initialize_header(request.header, kVirtioGpuCmdTransferToHost2d);
    request.rect = {
        .x = x,
        .y = y,
        .width = width,
        .height = height,
    };
    request.offset = (static_cast<uint64_t>(y) * info.pitch) + (static_cast<uint64_t>(x) * sizeof(uint32_t));
    request.resource_id = resource_id;
    return true;
}

bool transfer_rect_resource(
    uint32_t resource_id,
    const savanxp_fb_info& info,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height) {
    VirtioGpuTransferToHost2d request = {};
    return build_transfer_request_for_resource(resource_id, info, x, y, width, height, request) &&
        send_ok_nodata_command(&request, sizeof(request));
}

bool build_flush_request_for_resource(
    uint32_t resource_id,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    VirtioGpuResourceFlush& request) {
    if (resource_id == 0) {
        return false;
    }

    request = {};
    initialize_header(request.header, kVirtioGpuCmdResourceFlush);
    request.rect = {
        .x = x,
        .y = y,
        .width = width,
        .height = height,
    };
    request.resource_id = resource_id;
    return true;
}

bool flush_rect_resource(uint32_t resource_id, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    VirtioGpuResourceFlush request = {};
    return build_flush_request_for_resource(resource_id, x, y, width, height, request) &&
        send_ok_nodata_command(&request, sizeof(request));
}

bool present_resource_sync(
    uint32_t resource_id,
    const savanxp_fb_info& info,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height) {
    if (!transfer_rect_resource(resource_id, info, x, y, width, height)) {
        log_command_failure("TRANSFER_TO_HOST_2D");
        return false;
    }
    if (!flush_rect_resource(resource_id, x, y, width, height)) {
        log_command_failure("RESOURCE_FLUSH");
        return false;
    }
    if (!set_scanout_resource(resource_id, info)) {
        log_command_failure("SET_SCANOUT");
        return false;
    }
    return true;
}

bool surface_pending(uint32_t surface_index) {
    for (uint32_t index = 0; index < kPendingPresentCapacity; ++index) {
        if (g_pending_presents[index].in_use &&
            g_pending_presents[index].target == kPendingPresentTargetPrimary &&
            g_pending_presents[index].surface_index == surface_index) {
            return true;
        }
    }
    return false;
}

bool resource_pending(uint32_t resource_id) {
    if (resource_id == 0) {
        return false;
    }

    for (uint32_t index = 0; index < kPendingPresentCapacity; ++index) {
        if (g_pending_presents[index].in_use && g_pending_presents[index].resource_id == resource_id) {
            return true;
        }
    }
    return false;
}

bool surface_available(uint32_t surface_index) {
    return surface_index < kGpuSurfaceCount &&
        surface_index != g_front_surface_index &&
        !surface_pending(surface_index);
}

bool find_available_surface(uint32_t& surface_index) {
    service_queue_progress();
    for (uint32_t index = 0; index < kGpuSurfaceCount; ++index) {
        if (surface_available(index)) {
            surface_index = index;
            return true;
        }
    }
    return false;
}

bool wait_for_available_surface(uint32_t& surface_index) {
    if (find_available_surface(surface_index)) {
        return true;
    }

    for (uint32_t spin = 0; spin < kSurfaceActivePollIterations; ++spin) {
        g_gpu_stats.wait_surface_polls += 1u;
        service_queue_progress();
        if (find_available_surface(surface_index)) {
            return true;
        }
        pause_briefly();
    }

    const uint64_t deadline_tick = wait_deadline(kSurfaceWaitMs);
    for (;;) {
        service_queue_progress();
        if (find_available_surface(surface_index)) {
            return true;
        }
        if (!wait_for_gpu_tick(deadline_tick)) {
            break;
        }
        g_gpu_stats.wait_surface_ticks += 1u;
    }
    g_gpu_stats.surface_timeouts += 1u;
    console::write_line("virtio-gpu: wait timeout present surface");
    enter_degraded_mode("wait timeout surface");
    (void)recover_device("wait timeout surface");
    return false;
}

bool acquire_present_surface(uint32_t& surface_index) {
    return find_available_surface(surface_index) || wait_for_available_surface(surface_index);
}

void wait_for_idle_internal() {
    if (!g_ready) {
        return;
    }
    while (g_pending_present_count != 0) {
        bool progressed = false;
        for (uint32_t spin = 0; spin < kIdleActivePollIterations; ++spin) {
            const uint32_t before = g_pending_present_count;
            g_gpu_stats.wait_idle_polls += 1u;
            service_queue_progress();
            if (g_pending_present_count < before) {
                progressed = true;
                break;
            }
            pause_briefly();
        }
        if (progressed) {
            continue;
        }
        const uint64_t deadline_tick = wait_deadline(kIdleWaitMs);
        for (;;) {
            const uint32_t before = g_pending_present_count;
            service_queue_progress();
            if (g_pending_present_count < before) {
                progressed = true;
                break;
            }
            if (!wait_for_gpu_tick(deadline_tick)) {
                break;
            }
            g_gpu_stats.wait_idle_ticks += 1u;
        }
        if (!progressed) {
            g_gpu_stats.idle_timeouts += 1u;
            enter_degraded_mode("wait timeout idle");
            (void)recover_device("wait timeout idle");
            break;
        }
    }
}

bool wait_for_resource_idle(uint32_t resource_id) {
    if (!g_ready) {
        return false;
    }
    if (!resource_pending(resource_id)) {
        return true;
    }

    for (uint32_t spin = 0; spin < kIdleActivePollIterations; ++spin) {
        service_queue_progress();
        if (!resource_pending(resource_id)) {
            return true;
        }
        pause_briefly();
    }

    const uint64_t deadline_tick = wait_deadline(kIdleWaitMs);
    for (;;) {
        service_queue_progress();
        if (!resource_pending(resource_id)) {
            return true;
        }
        if (!wait_for_gpu_tick(deadline_tick)) {
            break;
        }
    }

    g_gpu_stats.resource_timeouts += 1u;
    console::printf("virtio-gpu: wait timeout resource=%u\n", static_cast<unsigned>(resource_id));
    enter_degraded_mode("wait timeout resource");
    (void)recover_device("wait timeout resource");
    return false;
}

bool wait_for_present_sequence_internal(uint64_t target_sequence, bool& target_failed) {
    if (!g_ready) {
        return false;
    }
    if (query_retired_present(target_sequence, target_failed)) {
        return true;
    }

    for (uint32_t spin = 0; spin < kIdleActivePollIterations; ++spin) {
        g_gpu_stats.wait_present_polls += 1u;
        service_queue_progress();
        if (query_retired_present(target_sequence, target_failed)) {
            return true;
        }
        pause_briefly();
    }

    const uint64_t deadline_tick = wait_deadline(kIdleWaitMs);
    for (;;) {
        service_queue_progress();
        if (query_retired_present(target_sequence, target_failed)) {
            return true;
        }
        if (!wait_for_gpu_tick(deadline_tick)) {
            break;
        }
        g_gpu_stats.wait_present_ticks += 1u;
    }

    g_gpu_stats.present_wait_timeouts += 1u;
    console::printf(
        "virtio-gpu: wait timeout present sequence=%llu\n",
        static_cast<unsigned long long>(target_sequence));
    enter_degraded_mode("wait timeout present");
    (void)recover_device("wait timeout present");
    return false;
}

bool any_imported_surface_in_use() {
    for (const ImportedSurface& surface : g_imported_surfaces) {
        if (surface.in_use) {
            return true;
        }
    }
    return false;
}

void release_page_backing(uint64_t*& physical_pages, uint64_t& page_count, void*& virtual_address) {
    if (virtual_address != nullptr && page_count != 0) {
        (void)vm::unmap_kernel_pages(virtual_address, page_count);
    }
    if (physical_pages != nullptr) {
        for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
            if (physical_pages[page_index] != 0) {
                (void)memory::free_pages(physical_pages[page_index], 1);
            }
        }
        heap::free(physical_pages);
    }
    physical_pages = nullptr;
    page_count = 0;
    virtual_address = nullptr;
}

bool allocate_page_backing(uint64_t page_count, uint64_t*& physical_pages, void*& virtual_address) {
    if (page_count == 0) {
        return false;
    }

    physical_pages = static_cast<uint64_t*>(
        heap::allocate(static_cast<size_t>(page_count * sizeof(uint64_t)), alignof(uint64_t)));
    if (physical_pages == nullptr) {
        return false;
    }
    memset(physical_pages, 0, static_cast<size_t>(page_count * sizeof(uint64_t)));

    for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
        memory::PageAllocation page = {};
        if (!memory::allocate_page(page)) {
            release_page_backing(physical_pages, page_count, virtual_address);
            return false;
        }

        memset(page.virtual_address, 0, memory::kPageSize);
        physical_pages[page_index] = page.physical_address;
    }

    if (!vm::map_kernel_pages(physical_pages, page_count, vm::kPageWrite, &virtual_address)) {
        release_page_backing(physical_pages, page_count, virtual_address);
        return false;
    }
    return true;
}

bool allocate_surface_backing(Surface& surface, uint64_t page_count) {
    surface.page_count = page_count;
    return allocate_page_backing(surface.page_count, surface.physical_pages, surface.virtual_address);
}

void release_imported_surface(ImportedSurface& surface) {
    if (!surface.in_use) {
        return;
    }

    if (surface.resource_id != 0) {
        (void)wait_for_resource_idle(surface.resource_id);
    }

    const bool restore_front_surface = surface.resource_id != 0 && surface.resource_id == g_scanout_resource_id;
    if (restore_front_surface) {
        g_scanout_resource_id = 0;
        (void)set_scanout_surface(g_front_surface_index);
        Surface* primary = front_surface();
        if (primary != nullptr && primary->virtual_address != nullptr) {
            g_scanout_resource_id = primary->resource_id;
            console::set_external_framebuffer(primary->virtual_address, g_framebuffer_info);
        }
    }

    if (surface.resource_id != 0) {
        (void)destroy_resource(surface.resource_id);
    }
    if (surface.virtual_address != nullptr && surface.page_count != 0) {
        (void)vm::unmap_kernel_pages(surface.virtual_address, surface.page_count);
    }
    if (surface.section != nullptr) {
        object::Header* header = &surface.section->header;
        object::release(header);
    }
    memset(&surface, 0, sizeof(surface));
}

void release_all_imported_surfaces() {
    wait_for_idle_internal();
    for (ImportedSurface& surface : g_imported_surfaces) {
        release_imported_surface(surface);
    }
}

void release_surface_allocation(uint32_t surface_index) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr) {
        return;
    }

    /* Unref the host resource before freeing its backing, otherwise re-running
     * configure_primary_surface (e.g. a runtime mode change via set_mode) tries
     * to RESOURCE_CREATE_2D an id that still exists and fails. */
    if (surface->resource_id != 0) {
        (void)destroy_resource(surface->resource_id);
    }
    release_page_backing(surface->physical_pages, surface->page_count, surface->virtual_address);
}

void release_surface_allocations() {
    wait_for_idle_internal();
    for (uint32_t surface_index = 0; surface_index < kGpuSurfaceCount; ++surface_index) {
        release_surface_allocation(surface_index);
        g_surfaces[surface_index].resource_id = 0;
    }
    reset_present_tracking();
    g_front_surface_index = 0;
    g_scanout_resource_id = 0;
}

void release_cursor_plane() {
    if (g_cursor_plane.resource_id != 0) {
        (void)destroy_resource(g_cursor_plane.resource_id);
    }
    release_page_backing(g_cursor_plane.physical_pages, g_cursor_plane.page_count, g_cursor_plane.virtual_address);
    memset(&g_cursor_plane, 0, sizeof(g_cursor_plane));
}

bool configure_cursor_plane(const savanxp_gpu_cursor_image& image) {
    uint64_t page_count = page_count_for_bytes(image.pitch * image.height);
    uint64_t* physical_pages = nullptr;
    void* virtual_address = nullptr;
    const uint32_t row_bytes = image.width * sizeof(uint32_t);
    uint8_t* destination = nullptr;
    const uint32_t previous_x = g_cursor_plane.x;
    const uint32_t previous_y = g_cursor_plane.y;
    const bool previous_visible = g_cursor_plane.visible;

    if (image.width == 0 || image.height == 0 || image.width > kCursorMaxDimension ||
        image.height > kCursorMaxDimension || image.pitch < row_bytes || image.pixels == 0) {
        return false;
    }
    if (!process::validate_user_range(image.pixels, static_cast<uint64_t>(image.pitch) * image.height, false)) {
        return false;
    }

    if (!allocate_page_backing(page_count, physical_pages, virtual_address)) {
        return false;
    }

    destination = static_cast<uint8_t*>(virtual_address);
    memset(destination, 0, static_cast<size_t>(page_count * memory::kPageSize));
    for (uint32_t row = 0; row < image.height; ++row) {
        if (!process::copy_from_user(
                destination + (static_cast<size_t>(row) * image.pitch),
                image.pixels + (static_cast<uint64_t>(row) * image.pitch),
                row_bytes)) {
            release_page_backing(physical_pages, page_count, virtual_address);
            return false;
        }
    }

    release_cursor_plane();
    g_cursor_plane.resource_id = kCursorResourceId;
    g_cursor_plane.page_count = page_count;
    g_cursor_plane.physical_pages = physical_pages;
    g_cursor_plane.virtual_address = virtual_address;
    g_cursor_plane.info = {
        .width = image.width,
        .height = image.height,
        .pitch = image.pitch,
        .bpp = 32,
        .buffer_size = image.pitch * image.height,
    };
    g_cursor_plane.hot_x = image.hotspot_x;
    g_cursor_plane.hot_y = image.hotspot_y;
    g_cursor_plane.x = previous_x;
    g_cursor_plane.y = previous_y;
    g_cursor_plane.visible = previous_visible;

    if (!create_resource_with_format(g_cursor_plane.resource_id, g_cursor_plane.info, kVirtioGpuFormatB8G8R8A8Unorm) ||
        !attach_resource_backing(g_cursor_plane.resource_id, g_cursor_plane.physical_pages, g_cursor_plane.page_count) ||
        !transfer_rect_resource(g_cursor_plane.resource_id, g_cursor_plane.info, 0, 0, g_cursor_plane.info.width, g_cursor_plane.info.height) ||
        !flush_rect_resource(g_cursor_plane.resource_id, 0, 0, g_cursor_plane.info.width, g_cursor_plane.info.height)) {
        release_cursor_plane();
        return false;
    }

    /* The command builder requires a loaded image. Publish it after the
     * resource is ready and before submitting its first UPDATE_CURSOR. */
    g_cursor_plane.image_loaded = true;
    if (!submit_cursor_plane_command(kVirtioGpuCmdUpdateCursor)) {
        release_cursor_plane();
        return false;
    }
    g_gpu_stats.cursor_updates += 1u;
    return true;
}

bool move_cursor_plane(const savanxp_gpu_cursor_position& position) {
    if (!g_cursor_plane.image_loaded) {
        return false;
    }

    const bool visibility_changed = g_cursor_plane.visible != (position.visible != 0);
    g_cursor_plane.x = position.x;
    g_cursor_plane.y = position.y;
    g_cursor_plane.visible = position.visible != 0;
    /* MOVE_CURSOR ignores the resource id. Hiding requires UPDATE_CURSOR
     * with resource id 0; repeat UPDATE on a hidden retry after a failure. */
    const uint32_t command = visibility_changed || !g_cursor_plane.visible
        ? kVirtioGpuCmdUpdateCursor : kVirtioGpuCmdMoveCursor;
    if (!submit_cursor_plane_command(command)) {
        return false;
    }
    g_gpu_stats.cursor_moves += 1u;
    return true;
}

bool create_surface_resource(uint32_t surface_index) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr) {
        return false;
    }
    return create_resource(surface->resource_id, g_framebuffer_info);
}

bool destroy_surface_resource(uint32_t surface_index) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr || surface->resource_id == 0) {
        return false;
    }
    return destroy_resource(surface->resource_id);
}

bool attach_surface_backing(uint32_t surface_index) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr) {
        return false;
    }
    return attach_resource_backing(surface->resource_id, surface->physical_pages, surface->page_count);
}

bool build_scanout_request(uint32_t surface_index, VirtioGpuSetScanout& request) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr) {
        return false;
    }
    return build_scanout_request_for_resource(surface->resource_id, g_framebuffer_info, request);
}

bool build_scanout_request_for_present(const PendingPresent& present, VirtioGpuSetScanout& request) {
    return build_scanout_request_for_resource(present.resource_id, present.info, request);
}

bool set_scanout_surface(uint32_t surface_index) {
    VirtioGpuSetScanout request = {};
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr) {
        return false;
    }
    if (!(build_scanout_request(surface_index, request) &&
        send_ok_nodata_command(&request, sizeof(request)))) {
        return false;
    }
    g_scanout_resource_id = surface->resource_id;
    return true;
}

bool build_cursor_command(uint32_t type, VirtioGpuUpdateCursor& request) {
    if (!g_cursor_plane.image_loaded || g_cursor_plane.resource_id == 0) {
        return false;
    }

    request = {};
    initialize_header(request.header, type);
    request.pos.scanout_id = g_scanout_id;
    request.pos.x = g_cursor_plane.x;
    request.pos.y = g_cursor_plane.y;
    request.resource_id = g_cursor_plane.visible ? g_cursor_plane.resource_id : 0;
    request.hot_x = g_cursor_plane.hot_x;
    request.hot_y = g_cursor_plane.hot_y;
    return true;
}

bool submit_cursor_plane_command(uint32_t type) {
    VirtioGpuUpdateCursor request = {};
    if (!build_cursor_command(type, request) ||
        !submit_cursor_command(&request, sizeof(request), sizeof(VirtioGpuCtrlHdr))) {
        return false;
    }
    return wait_for_cursor_command();
}

bool build_transfer_request(uint32_t surface_index, uint32_t x, uint32_t y, uint32_t width, uint32_t height, VirtioGpuTransferToHost2d& request) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr) {
        return false;
    }
    return build_transfer_request_for_resource(surface->resource_id, g_framebuffer_info, x, y, width, height, request);
}

bool build_transfer_request_for_present(const PendingPresent& present, VirtioGpuTransferToHost2d& request) {
    savanxp_gpu_dirty_rect rect = {};
    return current_present_rect(present, rect) &&
        build_transfer_request_for_resource(present.resource_id, present.info, rect.x, rect.y, rect.width, rect.height, request);
}

bool transfer_rect(uint32_t surface_index, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    VirtioGpuTransferToHost2d request = {};
    return build_transfer_request(surface_index, x, y, width, height, request) &&
        send_ok_nodata_command(&request, sizeof(request));
}

bool build_flush_request(uint32_t surface_index, uint32_t x, uint32_t y, uint32_t width, uint32_t height, VirtioGpuResourceFlush& request) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr) {
        return false;
    }
    return build_flush_request_for_resource(surface->resource_id, x, y, width, height, request);
}

bool build_flush_request_for_present(const PendingPresent& present, VirtioGpuResourceFlush& request) {
    savanxp_gpu_dirty_rect rect = {};
    return current_present_rect(present, rect) &&
        build_flush_request_for_resource(present.resource_id, rect.x, rect.y, rect.width, rect.height, request);
}

bool flush_rect_internal(uint32_t surface_index, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    VirtioGpuResourceFlush request = {};
    return build_flush_request(surface_index, x, y, width, height, request) &&
        send_ok_nodata_command(&request, sizeof(request));
}

bool copy_region_to_surface(uint32_t surface_index, const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr || surface->virtual_address == nullptr) {
        return false;
    }

    const uint8_t* source = static_cast<const uint8_t*>(pixels);
    uint8_t* destination = static_cast<uint8_t*>(surface->virtual_address);
    const size_t row_bytes = static_cast<size_t>(width) * sizeof(uint32_t);

    for (uint32_t row = 0; row < height; ++row) {
        const size_t source_offset = static_cast<size_t>(y + row) * source_pitch + (static_cast<size_t>(x) * sizeof(uint32_t));
        const size_t destination_offset = static_cast<size_t>(y + row) * g_framebuffer_info.pitch + (static_cast<size_t>(x) * sizeof(uint32_t));
        memcpy(destination + destination_offset, source + source_offset, row_bytes);
    }
    return true;
}

bool clone_surface(uint32_t destination_surface_index, uint32_t source_surface_index) {
    Surface* destination_surface = surface_at(destination_surface_index);
    Surface* source_surface = surface_at(source_surface_index);
    if (destination_surface == nullptr || source_surface == nullptr ||
        destination_surface->virtual_address == nullptr ||
        source_surface->virtual_address == nullptr) {
        return false;
    }

    memcpy(destination_surface->virtual_address, source_surface->virtual_address, g_framebuffer_info.buffer_size);
    return true;
}

bool present_surface_sync(uint32_t surface_index, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr ||
        !present_resource_sync(surface->resource_id, g_framebuffer_info, x, y, width, height)) {
        return false;
    }

    g_front_surface_index = surface_index;
    if (surface->virtual_address != nullptr) {
        g_scanout_resource_id = surface->resource_id;
        console::set_external_framebuffer(surface->virtual_address, g_framebuffer_info);
    }
    return true;
}

SubmitPresentResult submit_next_present_stage(uint32_t pending_index) {
    if (pending_index >= kPendingPresentCapacity) {
        return kSubmitPresentFailed;
    }

    PendingPresent& present = g_pending_presents[pending_index];
    if (!present.in_use || present.completed || present.failed) {
        return kSubmitPresentFailed;
    }

    uint16_t slot_index = 0;
    if (!reserve_command_slot(slot_index)) {
        return kSubmitPresentDeferred;
    }

    bool submitted = false;
    g_command_slots[slot_index].pending_present_index = pending_index;
    switch (present.next_stage) {
        case kCommandStagePresentTransfer: {
            VirtioGpuTransferToHost2d request = {};
            submitted = build_transfer_request_for_present(present, request);
            if (submitted) {
                g_command_slots[slot_index].stage = kCommandStagePresentTransfer;
                submitted = submit_command_slot(slot_index, &request, sizeof(request), sizeof(VirtioGpuCtrlHdr));
            }
            break;
        }
        case kCommandStagePresentFlush: {
            VirtioGpuResourceFlush request = {};
            submitted = build_flush_request_for_present(present, request);
            if (submitted) {
                g_command_slots[slot_index].stage = kCommandStagePresentFlush;
                submitted = submit_command_slot(slot_index, &request, sizeof(request), sizeof(VirtioGpuCtrlHdr));
            }
            break;
        }
        case kCommandStagePresentScanout: {
            VirtioGpuSetScanout request = {};
            submitted = build_scanout_request_for_present(present, request);
            if (submitted) {
                g_command_slots[slot_index].stage = kCommandStagePresentScanout;
                submitted = submit_command_slot(slot_index, &request, sizeof(request), sizeof(VirtioGpuCtrlHdr));
            }
            break;
        }
        default:
            break;
    }

    if (!submitted) {
        release_command_slot(slot_index);
        return kSubmitPresentFailed;
    }
    present.stage_in_flight = true;
    if (!present.started && present.next_stage == kCommandStagePresentTransfer) {
        present.started = true;
    }
    switch (g_command_slots[slot_index].stage) {
        case kCommandStagePresentTransfer:
            g_gpu_stats.transfer_stage_submitted += 1u;
            break;
        case kCommandStagePresentFlush:
            g_gpu_stats.flush_stage_submitted += 1u;
            break;
        case kCommandStagePresentScanout:
            g_gpu_stats.scanout_stage_submitted += 1u;
            break;
        default:
            break;
    }
    return kSubmitPresentSubmitted;
}

bool submit_pending_present(const PendingPresent& pending) {
    PendingPresent* existing = latest_pending_present_for_resource(pending.resource_id);
    if (existing != nullptr &&
        !existing->started &&
        !existing->stage_in_flight &&
        !existing->completed &&
        !existing->failed) {
        merge_pending_present_payload(*existing, pending);
        note_merged_present_submission(*existing, pending.requested_sequence);
        g_gpu_stats.present_coalesced += 1u;
        submit_ready_deferred_presents();
        finalize_completed_presents();
        return true;
    }

    uint32_t pending_index = 0;
    if (!enqueue_pending_present(pending, pending_index)) {
        return false;
    }

    submit_ready_deferred_presents();
    const bool failed = g_pending_presents[pending_index].failed;
    finalize_completed_presents();
    return !failed;
}

bool submit_present_surface(uint32_t surface_index, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    Surface* surface = surface_at(surface_index);
    PendingPresent pending = {};

    if (surface == nullptr) {
        return false;
    }

    pending = {
        .in_use = false,
        .completed = false,
        .failed = false,
        .started = false,
        .stage_in_flight = false,
        .target = kPendingPresentTargetPrimary,
        .next_stage = kCommandStagePresentTransfer,
        .surface_index = surface_index,
        .surface_id = 0,
        .resource_id = surface->resource_id,
        .info = g_framebuffer_info,
        .virtual_address = surface->virtual_address,
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .rect_count = 0,
        .active_rect_index = 0,
        .rects = {},
        .first_sequence = 0,
        .requested_sequence = 0,
        .sequence = 0,
        .enqueue_tick = 0,
    };
    append_pending_present_rect(pending, x, y, width, height);
    return submit_pending_present(pending);
}

bool submit_imported_present(
    const ImportedSurface& surface,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    uint64_t requested_sequence,
    const savanxp_gpu_surface_present_batch* batch) {
    PendingPresent pending = {
        .in_use = false,
        .completed = false,
        .failed = false,
        .started = false,
        .stage_in_flight = false,
        .target = kPendingPresentTargetImported,
        .next_stage = kCommandStagePresentTransfer,
        .surface_index = 0,
        .surface_id = surface.surface_id,
        .resource_id = surface.resource_id,
        .info = surface.info,
        .virtual_address = surface.virtual_address,
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .rect_count = 0,
        .active_rect_index = 0,
        .rects = {},
        .first_sequence = 0,
        .requested_sequence = requested_sequence,
        .sequence = 0,
        .enqueue_tick = 0,
    };

    if (batch != nullptr) {
        initialize_pending_present_batch_rects(pending, surface, *batch);
    } else {
        append_pending_present_rect(pending, x, y, width, height);
    }
    return submit_pending_present(pending);
}

bool choose_scanout(const VirtioGpuRespDisplayInfo& display_info, const boot::FramebufferInfo& boot_framebuffer) {
    uint32_t candidate_scanout_id = 0;
    bool have_candidate = false;

    memset(g_scanouts, 0, sizeof(g_scanouts));
    memset(&g_scanout_state, 0, sizeof(g_scanout_state));
    g_scanout_id = 0;
    g_scanout_width = 0;
    g_scanout_height = 0;

    const uint32_t scanout_count = device_cfg()->num_scanouts < 16 ? device_cfg()->num_scanouts : 16;
    for (uint32_t index = 0; index < scanout_count; ++index) {
        const VirtioGpuDisplayOne& scanout = display_info.scanouts[index];
        GpuScanoutState& state = g_scanouts[index];
        state.scanout_id = index;
        if (scanout.rect.width == 0 || scanout.rect.height == 0) {
            continue;
        }
        state.valid = true;
        state.enabled = scanout.enabled != 0;
        state.native_width = scanout.rect.width;
        state.native_height = scanout.rect.height;
        state.preferred_width = scanout.rect.width;
        state.preferred_height = scanout.rect.height;
        if (!have_candidate || state.enabled) {
            candidate_scanout_id = index;
            have_candidate = true;
        }
        if (state.enabled) {
            g_scanout_id = index;
            g_scanout_width = state.native_width;
            g_scanout_height = state.native_height;
        }
    }
    if ((g_scanout_width == 0 || g_scanout_height == 0) && have_candidate) {
        g_scanout_id = candidate_scanout_id;
        g_scanout_width = g_scanouts[candidate_scanout_id].native_width;
        g_scanout_height = g_scanouts[candidate_scanout_id].native_height;
    }
    if (g_scanout_width == 0 || g_scanout_height == 0) {
        return false;
    }

    (void)boot_framebuffer;
    const uint32_t width = g_scanout_width;
    const uint32_t height = g_scanout_height;

    g_framebuffer_info = {
        .width = width,
        .height = height,
        .pitch = static_cast<uint32_t>(width * sizeof(uint32_t)),
        .bpp = 32,
        .buffer_size = static_cast<uint32_t>(width * height * sizeof(uint32_t)),
    };
    g_gpu_info = {
        .width = width,
        .height = height,
        .pitch = static_cast<uint32_t>(width * sizeof(uint32_t)),
        .bpp = 32,
        .buffer_size = static_cast<uint32_t>(width * height * sizeof(uint32_t)),
        .backend = SAVANXP_GPU_BACKEND_VIRTIO,
        .flags = 0,
    };
    update_active_scanout_mode(width, height);
    refresh_gpu_info_flags();
    return true;
}

void set_framebuffer_mode(uint32_t width, uint32_t height) {
    g_framebuffer_info = {
        .width = width,
        .height = height,
        .pitch = static_cast<uint32_t>(width * sizeof(uint32_t)),
        .bpp = 32,
        .buffer_size = static_cast<uint32_t>(width * height * sizeof(uint32_t)),
    };
    g_gpu_info = {
        .width = width,
        .height = height,
        .pitch = static_cast<uint32_t>(width * sizeof(uint32_t)),
        .bpp = 32,
        .buffer_size = static_cast<uint32_t>(width * height * sizeof(uint32_t)),
        .backend = SAVANXP_GPU_BACKEND_VIRTIO,
        .flags = current_gpu_info_flags(),
    };
    update_active_scanout_mode(width, height);
}

bool ensure_primary_scanout_restored() {
    Surface* primary = front_surface();
    if (primary == nullptr || primary->virtual_address == nullptr || primary->resource_id == 0) {
        return false;
    }
    if (!set_scanout_surface(g_front_surface_index)) {
        return false;
    }
    console::set_external_framebuffer(primary->virtual_address, g_framebuffer_info);
    g_scanout_resource_id = primary->resource_id;
    return true;
}

ImportedSurface* imported_scanout_surface() {
    if (g_scanout_resource_id == 0) {
        return nullptr;
    }
    for (ImportedSurface& surface : g_imported_surfaces) {
        if (surface.in_use && surface.resource_id == g_scanout_resource_id) {
            return &surface;
        }
    }
    return nullptr;
}

/* Re-arma el scanout tras un refresh sin pisar un flip fullscreen: si el
 * scanout actual es una superficie importada viva se re-emite SET_SCANOUT
 * para ella (el scanout_id pudo cambiar con el hotplug); si no hay flip o el
 * host lo rechaza, vuelve a la superficie primaria. */
bool ensure_active_scanout_restored() {
    ImportedSurface* imported = imported_scanout_surface();
    if (imported != nullptr) {
        VirtioGpuSetScanout request = {};
        if (build_scanout_request_for_resource(imported->resource_id, imported->info, request) &&
            send_ok_nodata_command(&request, sizeof(request))) {
            return true;
        }
    }
    return ensure_primary_scanout_restored();
}

void snapshot_scanout_refresh_state(ScanoutRefreshSnapshot& snapshot) {
    memcpy(snapshot.scanouts, g_scanouts, sizeof(g_scanouts));
    snapshot.scanout_state = g_scanout_state;
    snapshot.scanout_id = g_scanout_id;
    snapshot.scanout_resource_id = g_scanout_resource_id;
    snapshot.scanout_width = g_scanout_width;
    snapshot.scanout_height = g_scanout_height;
}

void restore_scanout_refresh_state(const ScanoutRefreshSnapshot& snapshot) {
    memcpy(g_scanouts, snapshot.scanouts, sizeof(g_scanouts));
    g_scanout_state = snapshot.scanout_state;
    g_scanout_id = snapshot.scanout_id;
    g_scanout_resource_id = snapshot.scanout_resource_id;
    g_scanout_width = snapshot.scanout_width;
    g_scanout_height = snapshot.scanout_height;
}

bool refresh_scanouts(bool explicit_refresh) {
    ScanoutRefreshSnapshot snapshot = {};
    VirtioGpuRespDisplayInfo display_info = {};
    uint32_t candidate_scanout_id = g_scanout_id;
    bool have_candidate = false;

    snapshot_scanout_refresh_state(snapshot);

    if (!get_display_info(display_info)) {
        if (explicit_refresh) {
            log_command_failure("GET_DISPLAY_INFO refresh");
        }
        return false;
    }

    memset(g_scanouts, 0, sizeof(g_scanouts));
    const uint32_t scanout_count = device_cfg()->num_scanouts < 16 ? device_cfg()->num_scanouts : 16;
    for (uint32_t index = 0; index < scanout_count; ++index) {
        const VirtioGpuDisplayOne& scanout = display_info.scanouts[index];
        GpuScanoutState& state = g_scanouts[index];
        if (scanout.rect.width == 0 || scanout.rect.height == 0) {
            continue;
        }

        state.valid = true;
        state.enabled = scanout.enabled != 0;
        state.scanout_id = index;
        state.native_width = scanout.rect.width;
        state.native_height = scanout.rect.height;
        state.preferred_width = index == g_scanout_id && g_preferred_scanout_width != 0 ? g_preferred_scanout_width : scanout.rect.width;
        state.preferred_height = index == g_scanout_id && g_preferred_scanout_height != 0 ? g_preferred_scanout_height : scanout.rect.height;
        if (!have_candidate || state.enabled) {
            candidate_scanout_id = index;
            have_candidate = true;
        }
    }

    if (!have_candidate) {
        restore_scanout_refresh_state(snapshot);
        return false;
    }
    if (!g_scanouts[g_scanout_id].valid) {
        g_scanout_id = candidate_scanout_id;
    }

    g_scanout_width = g_scanouts[g_scanout_id].native_width;
    g_scanout_height = g_scanouts[g_scanout_id].native_height;
    update_active_scanout_mode(g_framebuffer_info.width, g_framebuffer_info.height);
    if (!ensure_active_scanout_restored()) {
        restore_scanout_refresh_state(snapshot);
        return false;
    }

    g_gpu_stats.scanout_refreshes += 1u;
    refresh_cached_scanout_state();
    refresh_gpu_info_flags();
    signal_driver_event(g_scanout_event);
    return true;
}

bool configure_primary_surface(uint32_t width, uint32_t height) {
    bool resource_created[kGpuSurfaceCount] = {};

    release_surface_allocations();
    g_preferred_scanout_width = width;
    g_preferred_scanout_height = height;
    set_framebuffer_mode(width, height);
    console::printf("virtio-gpu: primary mode %ux%u\n", static_cast<unsigned>(width), static_cast<unsigned>(height));

    const uint64_t page_count = page_count_for_bytes(g_framebuffer_info.buffer_size);
    console::printf("virtio-gpu: primary alloc %u pages/surface\n", static_cast<unsigned>(page_count));
    for (uint32_t surface_index = 0; surface_index < kGpuSurfaceCount; ++surface_index) {
        Surface* surface = surface_at(surface_index);
        if (surface == nullptr) {
            continue;
        }
        surface->resource_id = kFirstGpuResourceId + surface_index;
        if (!allocate_surface_backing(*surface, page_count)) {
            release_surface_allocations();
            return false;
        }
    }

    for (uint32_t surface_index = 0; surface_index < kGpuSurfaceCount; ++surface_index) {
        if (!create_surface_resource(surface_index)) {
            for (uint32_t destroy_index = 0; destroy_index < surface_index; ++destroy_index) {
                if (resource_created[destroy_index]) {
                    (void)destroy_surface_resource(destroy_index);
                }
            }
            release_surface_allocations();
            return false;
        }
        resource_created[surface_index] = true;
    }
    console::write_line("virtio-gpu: primary resources created");

    for (uint32_t surface_index = 0; surface_index < kGpuSurfaceCount; ++surface_index) {
        if (!attach_surface_backing(surface_index)) {
            for (uint32_t destroy_index = 0; destroy_index < kGpuSurfaceCount; ++destroy_index) {
                if (resource_created[destroy_index]) {
                    (void)destroy_surface_resource(destroy_index);
                }
            }
            release_surface_allocations();
            return false;
        }
    }
    console::write_line("virtio-gpu: primary backing attached");

    g_front_surface_index = 0;
    if (!present_surface_sync(g_front_surface_index, 0, 0, g_framebuffer_info.width, g_framebuffer_info.height)) {
        for (uint32_t surface_index = 0; surface_index < kGpuSurfaceCount; ++surface_index) {
            if (resource_created[surface_index]) {
                (void)destroy_surface_resource(surface_index);
            }
        }
        release_surface_allocations();
        return false;
    }
    console::write_line("virtio-gpu: primary scanout armed");
    signal_driver_event(g_scanout_event);

    return true;
}

bool fill_mode_info(savanxp_gpu_mode& mode) {
    mode = {
        .width = g_framebuffer_info.width,
        .height = g_framebuffer_info.height,
        .pitch = g_framebuffer_info.pitch,
        .bpp = g_framebuffer_info.bpp,
        .buffer_size = g_framebuffer_info.buffer_size,
    };
    return true;
}

bool normalize_import_info(const savanxp_gpu_surface_import& request, savanxp_fb_info& info) {
    const uint32_t width = request.width != 0 ? request.width : g_framebuffer_info.width;
    const uint32_t height = request.height != 0 ? request.height : g_framebuffer_info.height;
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
    if (width != g_framebuffer_info.width || height != g_framebuffer_info.height) {
        return false;
    }

    info = {
        .width = width,
        .height = height,
        .pitch = pitch,
        .bpp = static_cast<uint32_t>(bpp),
        .buffer_size = buffer_size,
    };
    return true;
}

ImportedSurface* allocate_imported_surface_slot() {
    for (uint32_t index = 0; index < kImportedSurfaceCount; ++index) {
        ImportedSurface& surface = g_imported_surfaces[index];
        if (!surface.in_use) {
            memset(&surface, 0, sizeof(surface));
            surface.in_use = true;
            surface.surface_id = index + 1u;
            surface.resource_id = kFirstGpuResourceId + kGpuSurfaceCount + index;
            return &surface;
        }
    }
    return nullptr;
}

bool setup_control_queue() {
    virtio_pci::release_queue(g_control_queue);
    if (!virtio_pci::setup_queue(g_device, kVirtioGpuControlQueue, kVirtioGpuQueueDescriptorLimit, kQueueExtraBytes, 16, g_control_queue)) {
        return false;
    }
    g_command_slot_capacity = g_control_queue.size / 2u;
    if (g_command_slot_capacity > kCommandSlotCount) {
        g_command_slot_capacity = kCommandSlotCount;
    }
    reset_present_tracking();
    return g_command_slot_capacity >= 3u;
}

bool setup_cursor_queue() {
    virtio_pci::release_queue(g_cursor_queue);
    if (!virtio_pci::setup_queue(g_device, kVirtioGpuCursorQueue, kVirtioGpuCursorQueueDescriptorLimit, kCursorQueueExtraBytes, 16, g_cursor_queue)) {
        return false;
    }
    g_cursor_command = {};
    return true;
}

bool rearm_primary_resources() {
    for (uint32_t surface_index = 0; surface_index < kGpuSurfaceCount; ++surface_index) {
        Surface* surface = surface_at(surface_index);
        if (surface == nullptr || surface->resource_id == 0 || surface->page_count == 0 || surface->physical_pages == nullptr) {
            continue;
        }
        if (!create_resource(surface->resource_id, g_framebuffer_info) ||
            !attach_resource_backing(surface->resource_id, surface->physical_pages, surface->page_count)) {
            return false;
        }
    }
    g_scanout_resource_id = 0;
    return ensure_primary_scanout_restored();
}

bool rearm_imported_resources() {
    for (ImportedSurface& surface : g_imported_surfaces) {
        if (!surface.in_use || surface.resource_id == 0 || surface.section == nullptr || surface.page_count == 0) {
            continue;
        }
        if (!create_resource(surface.resource_id, surface.info) ||
            !attach_resource_backing(surface.resource_id, surface.section->physical_pages, surface.page_count)) {
            if (imported_surface_is_critical(surface)) {
                return false;
            }
            abandon_imported_surface(surface, "optional rearm failed");
        }
    }
    return true;
}

bool rearm_cursor_resource() {
    if (!g_cursor_plane.image_loaded || g_cursor_plane.resource_id == 0 || g_cursor_plane.page_count == 0 || !g_cursor_queue.enabled) {
        return true;
    }
    if (create_resource_with_format(g_cursor_plane.resource_id, g_cursor_plane.info, kVirtioGpuFormatB8G8R8A8Unorm) &&
        attach_resource_backing(g_cursor_plane.resource_id, g_cursor_plane.physical_pages, g_cursor_plane.page_count) &&
        transfer_rect_resource(g_cursor_plane.resource_id, g_cursor_plane.info, 0, 0, g_cursor_plane.info.width, g_cursor_plane.info.height) &&
        flush_rect_resource(g_cursor_plane.resource_id, 0, 0, g_cursor_plane.info.width, g_cursor_plane.info.height) &&
        submit_cursor_plane_command(kVirtioGpuCmdUpdateCursor)) {
        return true;
    }

    console::write_line("virtio-gpu: cursor recovery failed, disabling cursor plane");
    virtio_pci::release_queue(g_cursor_queue);
    release_cursor_plane();
    return true;
}

bool enter_degraded_mode(const char* reason) {
    if (g_degraded) {
        Surface* primary = front_surface();
        return primary != nullptr && primary->resource_id != 0 && primary->resource_id == g_scanout_resource_id;
    }
    g_degraded = true;
    g_gpu_stats.degraded_entries += 1u;
    if (reason != nullptr) {
        console::printf("virtio-gpu: degraded %s\n", reason);
    }
    return ensure_primary_scanout_restored();
}

bool recover_device(const char* reason) {
    AtomicSectionGuard recovery_guard(g_recovery_active, false, 0);
    if (!g_present) {
        return false;
    }
    if (!recovery_guard.locked()) {
        const uint64_t deadline_tick = wait_deadline(kIdleWaitMs);
        while (atomic_load_u32(g_recovery_active) != 0) {
            if (!wait_for_gpu_tick(deadline_tick)) {
                break;
            }
        }
        return g_ready && !g_degraded;
    }

    g_gpu_stats.recovery_attempts += 1u;
    if (reason != nullptr) {
        console::printf("virtio-gpu: recovery %s\n", reason);
    }

    virtio_pci::set_device_status(g_device, 0);
    virtio_pci::memory_barrier();
    virtio_pci::set_device_status(g_device, static_cast<uint8_t>(virtio_pci::kStatusAcknowledge | virtio_pci::kStatusDriver));
    if (!virtio_pci::negotiate_features(g_device, driver_features_word0(), virtio_pci::kFeatureVersion1Bit) ||
        !setup_control_queue()) {
        fail_device("recovery failed to restore queues");
        return false;
    }
    if (!setup_cursor_queue()) {
        virtio_pci::release_queue(g_cursor_queue);
    }

    virtio_pci::set_device_status(g_device, static_cast<uint8_t>(virtio_pci::device_status(g_device) | virtio_pci::kStatusDriverOk));
    g_ready = true;
    atomic_set_flag(g_irq_work_pending, false);
    atomic_set_flag(g_scanout_refresh_pending, false);
    atomic_store_u32(g_control_queue_access_active, 0u);
    atomic_store_u32(g_cursor_queue_access_active, 0u);

    if (!rearm_primary_resources() || !rearm_imported_resources() || !rearm_cursor_resource()) {
        fail_device("recovery failed to rearm resources");
        return false;
    }

    g_degraded = false;
    mark_3d_contexts_lost();
    refresh_gpu_info_flags();
    g_gpu_stats.recovery_successes += 1u;
    return true;
}

void service_background_work() {
    if (!g_ready || atomic_load_u32(g_driver_busy_depth) != 0) {
        return;
    }

    uint32_t expected_active = 0;
    if (!atomic_compare_exchange_u32(g_background_service_active, expected_active, 1u)) {
        return;
    }

    for (;;) {
        if (!g_ready || atomic_load_u32(g_driver_busy_depth) != 0) {
            break;
        }

        if (!service_background_pass()) {
            break;
        }
    }

    atomic_store_u32(g_background_service_active, 0u);
}

void gpu_irq() {
    if (g_gpu_msix_enabled) {
        // MSI-X does not update the ISR status register; the message itself is
        // the signal. Keep the ISR minimal and defer all draining (including
        // config-change handling) to the background service acting as the DPC.
        g_gpu_stats.irq_notifications += 1u;
        atomic_set_flag(g_irq_work_pending, true);
        return;
    }

    const uint8_t status = virtio_pci::read_isr_status(g_device);
    if (status == 0) {
        return;
    }

    g_gpu_stats.irq_notifications += 1u;
    if ((status & 0x2u) != 0) {
        atomic_set_flag(g_scanout_refresh_pending, true);
        g_gpu_stats.irq_config_events += 1u;
    }
    atomic_set_flag(g_irq_work_pending, true);
}

void fail_device(const char* reason) {
    g_ready = false;
    atomic_set_flag(g_irq_work_pending, false);
    atomic_set_flag(g_scanout_refresh_pending, false);
    atomic_store_u32(g_background_service_active, 0u);
    atomic_store_u32(g_control_queue_access_active, 0u);
    atomic_store_u32(g_cursor_queue_access_active, 0u);
    release_all_imported_surfaces();
    release_cursor_plane();
    virtio_pci::fail_device(g_device);
    if (reason != nullptr) {
        console::printf("virtio-gpu: %s\n", reason);
    }
    g_degraded = true;
}

void log_command_failure(const char* stage) {
    if (stage == nullptr) {
        stage = "unknown stage";
    }

    if (g_last_response_type != 0) {
        console::printf(
            "virtio-gpu: %s failed (resp=0x%x)\n",
            stage,
            static_cast<unsigned>(g_last_response_type)
        );
    } else {
        console::printf("virtio-gpu: %s failed (no response)\n", stage);
    }
}

void log_init_stage(const char* stage) {
    if (stage != nullptr) {
        console::printf("virtio-gpu: init %s\n", stage);
    }
}

/* ---- start and stop (docs/kernel/DRIVER_LIFECYCLE.md) ---------------------
 *
 * start() takes the device up to DRIVER_OK with its interrupt, its queues
 * and its virgl capset. The scanout, the primary surface and the console
 * redirected to it come after, in initialize(): mapping a surface takes
 * address space the kernel never reuses, so a start that did it would grow
 * the kernel's mapping window every cycle. Only the self-test, which runs
 * before display:: probes, stops the device. */

constexpr char kDriverName[] = "virtio-gpu";
// transport, features, interrupt, queues, driver ok, capset.
constexpr unsigned kStartStages = 6;

lifecycle::Acquired g_acquired;
bool g_started = false;
// Set while a failed start unwinds: the function is then given back as a
// failed start, not as a clean stop.
bool g_start_failing = false;
bool g_removing = false;
// The PIC line the INTx fallback registered on; 0 when it did not.
uint8_t g_legacy_irq_line = 0;

void release_transport(void*) {
    virtio_pci::release_device(g_device, kDriverName, g_start_failing);
}

void release_msix(void*) {
    if (!g_removing) {
        virtio_pci::disable_msix(g_device);
    }
    (void)arch::unregister_interrupt_handler(kGpuMsixVector, gpu_irq);
    g_gpu_msix_enabled = false;
    g_irq_registered = false;
}

void release_queues(void*) {
    virtio_pci::release_queue(g_control_queue);
    virtio_pci::release_queue(g_cursor_queue);
}

void release_legacy_irq(void*) {
    (void)arch::unregister_irq_handler(g_legacy_irq_line, gpu_irq);
    g_legacy_irq_line = 0;
    g_irq_registered = false;
}

bool stage_failed(unsigned stage, const char* name) {
    if (!lifecycle::injected(kDriverName, stage)) {
        return false;
    }
    console::printf("virtio-gpu: start stage %u (%s) failed by injection\n", stage, name);
    return true;
}

// Everything a start or a stop leaves behind, back to nothing.
void reset_runtime() {
    reset_adapter_state();
    reset_present_tracking();
    atomic_set_flag(g_irq_work_pending, false);
    atomic_set_flag(g_scanout_refresh_pending, false);
    atomic_store_u32(g_background_service_active, 0u);
    atomic_store_u32(g_control_queue_access_active, 0u);
    atomic_store_u32(g_cursor_queue_access_active, 0u);
}

// The first virtio-gpu matched by central PnP and held by no other driver.
bool find_device(pci::DeviceInfo& found) {
    size_t index = 0;
    return pnp::find_pci_device(kDriverName, 0, found, index);
}

// The transport, the features, MSI-X when it can be had, the control and
// cursor queues, DRIVER_OK with the INTx fallback, and the virgl capset when
// virgl was negotiated. False with everything given back.
bool start(const pci::DeviceInfo& pci_device) {
    reset_runtime();
    unsigned stage = 1;
    if (stage_failed(stage, "transport")) {
        return false;
    }
    if (!virtio_pci::initialize_device(pci_device, true, g_device)) {
        console::write_line("virtio-gpu: missing required MMIO capabilities");
        // Given back if it was taken here; left alone if another driver has it.
        (void)inventory::pci_release_failed(pci_device, kDriverName);
        return false;
    }
    g_present = true;
    log_init_stage("mmio ready");
    bool ok = g_acquired.push("transport", &release_transport, nullptr);

    if (ok) {
        ++stage;
        ok = !stage_failed(stage, "features");
        if (ok) {
            virtio_pci::set_device_status(g_device, 0);
            virtio_pci::memory_barrier();
            virtio_pci::set_device_status(g_device,
                static_cast<uint8_t>(virtio_pci::kStatusAcknowledge | virtio_pci::kStatusDriver));
            g_adapter.virgl.negotiated = device_offers_virgl();
            ok = virtio_pci::negotiate_features(g_device, driver_features_word0(), virtio_pci::kFeatureVersion1Bit);
            if (!ok) {
                console::write_line("virtio-gpu: feature negotiation failed");
            } else {
                log_init_stage("features negotiated");
            }
        }
    }
    if (ok) {
        // MSI-X first: it delivers completions straight to a local-APIC
        // vector, and the queues must be set up after it to bind to it.
        // Without it the INTx fallback comes after DRIVER_OK, on the PIC
        // line, which this kernel cannot actually route on q35 (the IOAPIC
        // owns delivery there), so the driver ends up polling.
        ++stage;
        ok = !stage_failed(stage, "interrupt");
        if (ok && arch::register_interrupt_handler(kGpuMsixVector, gpu_irq, arch::InterruptEoi::local_apic)) {
            if (virtio_pci::enable_msix(g_device, kGpuMsixVector)) {
                g_gpu_msix_enabled = true;
                g_irq_registered = true;
                g_irq_line = kGpuMsixVector;
                console::printf("virtio-gpu: msi-x vector %u armed\n", static_cast<unsigned>(kGpuMsixVector));
                ok = g_acquired.push("interrupt", &release_msix, nullptr);
                if (!ok) {
                    release_msix(nullptr);
                }
            } else {
                (void)arch::unregister_interrupt_handler(kGpuMsixVector, gpu_irq);
            }
        }
    }
    if (ok) {
        ++stage;
        ok = !stage_failed(stage, "queues") && g_acquired.push("queues", &release_queues, nullptr);
        if (ok && !setup_control_queue()) {
            console::write_line("virtio-gpu: failed to setup control queue");
            ok = false;
        }
        if (ok) {
            log_init_stage("control queue ready");
            if (!setup_cursor_queue()) {
                virtio_pci::release_queue(g_cursor_queue);
                console::write_line("virtio-gpu: cursor queue unavailable, using software cursor fallback");
            } else {
                log_init_stage("cursor queue ready");
            }
        }
    }
    if (ok) {
        ++stage;
        ok = !stage_failed(stage, "driver ok");
        if (ok) {
            virtio_pci::set_device_status(g_device,
                static_cast<uint8_t>(virtio_pci::device_status(g_device) | virtio_pci::kStatusDriverOk));
            g_ready = true;
            if (g_gpu_msix_enabled) {
                // MSI-X already armed above; nothing else to wire up.
            } else if (g_device.isr_view.valid && pci_device.irq_line != 0 && pci_device.irq_line != 0xff &&
                pci_device.irq_line < 16 &&
                inventory::pci_claim_resource(pci_device, SXN_DEVICE_RESOURCE_IRQ, pci_device.irq_line, 1,
                    SXN_DEVICE_RESOURCE_SHARED) &&
                arch::register_irq_handler(pci_device.irq_line, gpu_irq)) {
                arch::enable_irq(pci_device.irq_line);
                g_irq_line = pci_device.irq_line;
                g_legacy_irq_line = pci_device.irq_line;
                g_irq_registered = true;
                console::printf("virtio-gpu: irq line %u armed\n", static_cast<unsigned>(g_irq_line));
                ok = g_acquired.push("legacy interrupt", &release_legacy_irq, nullptr);
                if (!ok) {
                    release_legacy_irq(nullptr);
                }
            } else {
                console::write_line("virtio-gpu: IRQ unavailable, keeping polling fallback");
            }
            log_init_stage("driver ok");
        }
    }
    if (ok) {
        ++stage;
        ok = !stage_failed(stage, "capset");
        if (ok) {
            if (!g_adapter.virgl.negotiated) {
                console::write_line("virtio-gpu: virgl not offered, 2d only");
            } else if (load_virgl_capset()) {
                console::printf("virtio-gpu: virgl capset=%u version=%u size=%u\n",
                    static_cast<unsigned>(g_adapter.virgl.capset_id),
                    static_cast<unsigned>(g_adapter.virgl.capset_version),
                    static_cast<unsigned>(g_adapter.virgl.capset_size));
            } else {
                console::printf("virtio-gpu: virgl negotiated but no usable capset (count=%u), 2d only\n",
                    static_cast<unsigned>(g_adapter.virgl.capset_count));
            }
        }
    }
    if (!ok) {
        console::printf("virtio-gpu: could not start at %x:%x.%u (stage %u); everything it took is given back\n",
            static_cast<unsigned>(pci_device.bus), static_cast<unsigned>(pci_device.slot),
            static_cast<unsigned>(pci_device.function), stage);
        // Reset first: a queue the device may still use is never freed.
        (void)virtio_pci::quiesce_device(g_device);
        g_start_failing = true;
        g_acquired.unwind();
        g_start_failing = false;
        reset_runtime();
        return false;
    }
    g_started = true;
    return true;
}

// Reset and read back, then the queues, the interrupt and the function
// given back. Only before the display was configured: see above.
bool stop() {
    if (!g_started) {
        return true;
    }
    g_ready = false;
    if (!virtio_pci::quiesce_device(g_device) || lifecycle::quiesce_injected(kDriverName)) {
        console::write_line("virtio-gpu: the device did not reset; it keeps its queues");
        inventory::pci_failed(g_device.pci_device);
        return false;
    }
    g_acquired.unwind();
    g_started = false;
    reset_runtime();
    return true;
}

// A device listed FAILED with everything kept
// (docs/kernel/DRIVER_LIFECYCLE.md#recover): the virtio reset again, which
// is the strongest the device has, read back. Quiet, everything is given
// back and the device started anew; still not quiet, it keeps it all.
bool recover(const pci::DeviceInfo& pci_device) {
    if (!g_started) {
        return false;
    }
    if (!virtio_pci::reset_device(g_device) || lifecycle::quiesce_injected(kDriverName)) {
        console::write_line("virtio-gpu: the device is still not reset; it keeps its queues");
        inventory::pci_failed(g_device.pci_device);
        return false;
    }
    g_acquired.unwind();
    g_started = false;
    reset_runtime();
    return start(pci_device);
}

bool idle() {
    return !g_started && g_acquired.count() == 0 && g_control_queue.allocation.physical_address == 0 &&
        g_cursor_queue.allocation.physical_address == 0 && !g_gpu_msix_enabled && g_legacy_irq_line == 0;
}

// One command through the control queue, with its completion: the display
// information, as initialize() asks for it next.
bool bring_up() {
    VirtioGpuRespDisplayInfo display_info = {};
    return get_display_info(display_info);
}

// One device: the self-test's calls on it.
bool subject_find(size_t nth, pci::DeviceInfo& device) {
    return nth == 0 && find_device(device);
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

// The MSI-X vector's chain is checked; the INTx fallback's PIC line is not
// (QEMU's device always has MSI-X).
uint8_t subject_vector(const pci::DeviceInfo&) {
    return g_gpu_msix_enabled ? kGpuMsixVector : 0;
}

bool subject_remove(const pci::DeviceInfo&) {
    if (!g_started) {
        return true;
    }
    g_ready = false;
    g_removing = true;
    g_acquired.unwind();
    g_removing = false;
    g_started = false;
    reset_runtime();
    return true;
}

const lifecycle::Subject kSubject = {
    kDriverName,
    kStartStages,
    &subject_find,
    &start,
    &subject_bring_up,
    &subject_stop,
    &subject_idle,
    &subject_vector,
    &recover,
    &subject_remove,
};

} // namespace

namespace virtio_gpu {

void initialize(const boot::FramebufferInfo& framebuffer) {
    DriverBusyGuard guard;
    log_init_stage("probe");
    pci::DeviceInfo pci_device = {};
    if (!find_device(pci_device)) {
        return;
    }
    log_init_stage("pci found");
    if (!start(pci_device)) {
        return;
    }
    // display:: scans out from it for good.
    (void)inventory::pci_reference(pci_device, lifecycle::Holder::session);

    // The display from here on: the scanout, the primary surface and the
    // console on it. Not part of start(): see DRIVER_LIFECYCLE.md.
    VirtioGpuRespDisplayInfo display_info = {};
    log_init_stage("query display info");
    if (!get_display_info(display_info)) {
        log_command_failure("GET_DISPLAY_INFO");
        fail_device("failed to query display info");
        return;
    }
    log_init_stage("display info ready");
    if (!choose_scanout(display_info, framebuffer)) {
        fail_device("failed to choose scanout");
        return;
    }
    console::printf(
        "virtio-gpu: selected scanout=%u native=%ux%u\n",
        static_cast<unsigned>(g_scanout_id),
        static_cast<unsigned>(g_scanout_width),
        static_cast<unsigned>(g_scanout_height));

    const uint32_t native_width = g_framebuffer_info.width;
    const uint32_t native_height = g_framebuffer_info.height;
    uint32_t preferred_width = native_width;
    uint32_t preferred_height = native_height;

    if (framebuffer.available &&
        (framebuffer.width > native_width || framebuffer.height > native_height)) {
        preferred_width = static_cast<uint32_t>(framebuffer.width);
        preferred_height = static_cast<uint32_t>(framebuffer.height);
    }

    if (!configure_primary_surface(preferred_width, preferred_height)) {
        if (preferred_width != native_width || preferred_height != native_height) {
            console::printf(
                "virtio-gpu: preferred mode %ux%u rejected, falling back to %ux%u\n",
                static_cast<unsigned>(preferred_width),
                static_cast<unsigned>(preferred_height),
                static_cast<unsigned>(native_width),
                static_cast<unsigned>(native_height)
            );
        } else {
            log_command_failure("initial RESOURCE_CREATE_2D/SET_SCANOUT");
        }

        if ((preferred_width != native_width || preferred_height != native_height) &&
            configure_primary_surface(native_width, native_height)) {
            console::printf(
                "virtio-gpu: using native scanout mode %ux%u\n",
                static_cast<unsigned>(native_width),
                static_cast<unsigned>(native_height)
            );
        } else {
            log_command_failure("initial RESOURCE_CREATE_2D/SET_SCANOUT");
            fail_device("failed to configure primary scanout");
            return;
        }
    }

    if (front_surface() == nullptr || front_surface()->virtual_address == nullptr) {
        fail_device("failed to allocate primary surface");
        return;
    }

    // El nodo /dev/gpu0 lo registra gpu_device.cpp (dispatcher agnostico de
    // backend); aca solo dejamos la consola apuntando a la superficie scanout.
    console::set_external_framebuffer(front_surface()->virtual_address, g_framebuffer_info);
    console::printf(
        "virtio-gpu: ready pci=%x:%x.%u scanout=%u mode=%ux%u\n",
        static_cast<unsigned>(g_device.pci_device.bus),
        static_cast<unsigned>(g_device.pci_device.slot),
        static_cast<unsigned>(g_device.pci_device.function),
        static_cast<unsigned>(g_scanout_id),
        static_cast<unsigned>(g_framebuffer_info.width),
        static_cast<unsigned>(g_framebuffer_info.height)
    );
}

bool ready() {
    return g_ready;
}

bool present() {
    return g_present;
}

void poll() {
    service_background_work();
}

const savanxp_fb_info& framebuffer_info() {
    return g_framebuffer_info;
}

void* framebuffer_address() {
    Surface* surface = front_surface();
    return surface != nullptr ? surface->virtual_address : nullptr;
}

void wait_for_idle() {
    DriverBusyGuard guard;
    if (!g_ready) {
        return;
    }
    wait_for_idle_internal();
}

bool flush() {
    DriverBusyGuard guard;
    return flush_rect(0, 0, g_framebuffer_info.width, g_framebuffer_info.height);
}

bool flush_rect(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    DriverBusyGuard guard;
    if (!g_ready || width == 0 || height == 0 ||
        x >= g_framebuffer_info.width || y >= g_framebuffer_info.height ||
        width > (g_framebuffer_info.width - x) || height > (g_framebuffer_info.height - y)) {
        return false;
    }
    return transfer_rect(g_front_surface_index, x, y, width, height) &&
        flush_rect_internal(g_front_surface_index, x, y, width, height);
}

bool present_from_kernel(const void* pixels, size_t byte_count) {
    DriverBusyGuard guard;
    if (!g_ready || pixels == nullptr || byte_count != g_framebuffer_info.buffer_size) {
        return false;
    }

    uint32_t surface_index = 0;
    if (!acquire_present_surface(surface_index)) {
        return false;
    }
    Surface* surface = surface_at(surface_index);
    if (surface == nullptr || surface->virtual_address == nullptr) {
        return false;
    }

    memcpy(surface->virtual_address, pixels, byte_count);
    if (!submit_present_surface(surface_index, 0, 0, g_framebuffer_info.width, g_framebuffer_info.height)) {
        return false;
    }
    uint32_t free_surface = 0;
    return acquire_present_surface(free_surface);
}

bool present_region_from_kernel(const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    DriverBusyGuard guard;
    if (!g_ready || pixels == nullptr || source_pitch == 0 || width == 0 || height == 0 ||
        x >= g_framebuffer_info.width || y >= g_framebuffer_info.height ||
        width > (g_framebuffer_info.width - x) || height > (g_framebuffer_info.height - y) ||
        source_pitch < (width * sizeof(uint32_t))) {
        return false;
    }

    // When the current scanout resource is idle, update it in place and transfer
    // only the dirty region. Falling back to a cloned surface is only needed
    // while the front resource already has host work in flight.
    if (front_surface_ready_for_partial_present()) {
        return copy_region_to_surface(g_front_surface_index, pixels, source_pitch, x, y, width, height) &&
            submit_present_surface(g_front_surface_index, x, y, width, height);
    }

    uint32_t surface_index = 0;
    if (!acquire_present_surface(surface_index)) {
        return false;
    }
    return clone_surface(surface_index, g_front_surface_index) &&
        copy_region_to_surface(surface_index, pixels, source_pitch, x, y, width, height) &&
        submit_present_surface(surface_index, 0, 0, g_framebuffer_info.width, g_framebuffer_info.height) &&
        acquire_present_surface(surface_index);
}

bool get_info(savanxp_gpu_info& info) {
    if (!g_ready) {
        return false;
    }
    info = g_gpu_info;
    return true;
}

bool set_mode(savanxp_gpu_mode& mode) {
    DriverBusyGuard guard;
    const uint32_t requested_width = mode.width != 0 ? mode.width : g_framebuffer_info.width;
    const uint32_t requested_height = mode.height != 0 ? mode.height : g_framebuffer_info.height;

    if (!g_ready || requested_width == 0 || requested_height == 0) {
        return false;
    }
    if (mode.bpp != 0 && mode.bpp != 32u) {
        return false;
    }
    if (any_imported_surface_in_use()) {
        return false;
    }

    if ((requested_width != g_framebuffer_info.width || requested_height != g_framebuffer_info.height) &&
        !configure_primary_surface(requested_width, requested_height)) {
        return false;
    }

    input::set_screen_extent(g_framebuffer_info.width, g_framebuffer_info.height);
    fill_mode_info(mode);
    return true;
}

bool import_surface(savanxp_gpu_surface_import& request) {
    DriverBusyGuard guard;
    process::Process* current = process::current();
    savanxp_fb_info info = {};
    ImportedSurface* imported = nullptr;

    if (!g_ready || current == nullptr || request.section_handle < 0) {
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
    object::SectionObject* section_object = object::as_section(entry.object);
    if (section_object == nullptr || !normalize_import_info(request, info)) {
        return false;
    }

    const uint64_t page_count = page_count_for_bytes(info.buffer_size);
    uint64_t* backing_pages = resolve_import_pages(section_object, info, request.pixels_offset, page_count);
    if (backing_pages == nullptr) {
        return false;
    }

    imported = allocate_imported_surface_slot();
    if (imported == nullptr) {
        return false;
    }

    imported->flags = request.flags;
    imported->page_count = page_count;
    imported->info = info;
    imported->section = section_object;
    object::retain(&section_object->header);

    if (!vm::map_kernel_pages(backing_pages, page_count, vm::kPageWrite, &imported->virtual_address)) {
        release_imported_surface(*imported);
        return false;
    }

    if (!create_resource(imported->resource_id, imported->info) ||
        !attach_resource_backing(imported->resource_id, backing_pages, page_count)) {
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
    DriverBusyGuard guard;
    ImportedSurface* surface = imported_surface_at(surface_id);
    if (surface == nullptr) {
        return false;
    }
    release_imported_surface(*surface);
    return true;
}

bool present_surface_region(const savanxp_gpu_surface_present& request) {
    DriverBusyGuard guard;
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

    if (!submit_imported_present(*surface, request.x, request.y, request.width, request.height, 0, nullptr)) {
        return false;
    }
    if (surface->resource_id != g_scanout_resource_id) {
        return wait_for_resource_idle(surface->resource_id);
    }
    service_queue_progress();
    return true;
}

bool get_stats(savanxp_gpu_stats& stats) {
    if (!g_ready) {
        return false;
    }
    stats = g_gpu_stats;
    return true;
}

bool get_scanouts(savanxp_gpu_scanout_state& state) {
    DriverBusyGuard guard;
    if (!g_ready) {
        return false;
    }
    refresh_cached_scanout_state();
    state = g_scanout_state;
    return true;
}

bool refresh_scanouts_now() {
    DriverBusyGuard guard;
    return refresh_scanouts(true);
}

bool get_connector_properties(savanxp_gpu_connector_properties& properties) {
    DriverBusyGuard guard;
    if (!g_ready) {
        return false;
    }
    fill_connector_properties(properties);
    return true;
}

bool set_cursor(const savanxp_gpu_cursor_image& image) {
    DriverBusyGuard guard;
    if (!g_ready || !g_cursor_queue.enabled) {
        return false;
    }
    return configure_cursor_plane(image);
}

bool move_cursor(const savanxp_gpu_cursor_position& position) {
    DriverBusyGuard guard;
    savanxp_gpu_cursor_position clamped = position;

    if (!g_ready || !g_cursor_queue.enabled) {
        return false;
    }
    if (clamped.x >= g_framebuffer_info.width) {
        clamped.x = g_framebuffer_info.width != 0 ? g_framebuffer_info.width - 1u : 0u;
    }
    if (clamped.y >= g_framebuffer_info.height) {
        clamped.y = g_framebuffer_info.height != 0 ? g_framebuffer_info.height - 1u : 0u;
    }
    return move_cursor_plane(clamped);
}

bool get_present_timeline(savanxp_gpu_present_timeline& timeline) {
    DriverBusyGuard guard;
    if (!g_ready) {
        return false;
    }
    fill_present_timeline(timeline);
    return true;
}

bool wait_present(savanxp_gpu_present_wait& request) {
    DriverBusyGuard guard;
    bool target_failed = false;

    if (!g_ready) {
        return false;
    }
    if (request.target_sequence != 0 &&
        request.target_sequence > g_last_submitted_present_sequence) {
        return false;
    }
    if (request.target_sequence != 0 &&
        !wait_for_present_sequence_internal(request.target_sequence, target_failed)) {
        return false;
    }

    request.retired_sequence = g_last_retired_present_sequence;
    request.pending_count = g_pending_present_count;
    request.flags = current_present_timeline_flags();
    if (target_failed) {
        request.flags |= SAVANXP_GPU_PRESENT_TIMELINE_FLAG_TARGET_FAILED;
    }
    return true;
}

bool present_surface_batch(const savanxp_gpu_surface_present_batch& request) {
    DriverBusyGuard guard;
    ImportedSurface* surface = imported_surface_at(request.surface_id);
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;

    if (surface == nullptr ||
        (request.flags & ~SAVANXP_GPU_SURFACE_PRESENT_BATCH_FLAG_FULL_SURFACE) != 0 ||
        request.rect_count > SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS) {
        return false;
    }
    if (!normalize_present_batch_bounds(request, *surface, x, y, width, height)) {
        return true;
    }

    if (!submit_imported_present(*surface, x, y, width, height, request.present_cookie, &request)) {
        return false;
    }
    if (surface->resource_id != g_scanout_resource_id) {
        return wait_for_resource_idle(surface->resource_id);
    }
    service_queue_progress();
    return true;
}

void release_session_resources() {
    DriverBusyGuard guard;
    release_all_imported_surfaces();
    release_cursor_plane();
}

int create_present_event() {
    return export_driver_event_handle(g_present_retire_event);
}

int create_scanout_event() {
    return export_driver_event_handle(g_scanout_event);
}

int gpu3d_capset(uint32_t& capset_id, uint32_t& capset_version, const uint8_t*& data, uint32_t& size) {
    if (!virgl_available()) {
        return negative_status(SX_ENODEV);
    }
    capset_id = g_adapter.virgl.capset_id;
    capset_version = g_adapter.virgl.capset_version;
    data = g_adapter.virgl.capset;
    size = g_adapter.virgl.capset_size;
    return 0;
}

int gpu3d_create_context(uint32_t pid, const char* debug_name, uint32_t& context_id) {
    DriverBusyGuard guard;
    if (!virgl_available()) {
        return negative_status(SX_ENODEV);
    }
    uint32_t index = k3dContextCount;
    for (uint32_t candidate = 0; candidate < k3dContextCount; ++candidate) {
        if (!g_adapter.virgl.contexts[candidate].in_use) {
            index = candidate;
            break;
        }
    }
    if (index == k3dContextCount) {
        return negative_status(SX_EBUSY);
    }

    VirtioGpuCtxCreate request = {};
    initialize_header(request.header, kVirtioGpuCmdCtxCreate);
    uint32_t length = 0;
    if (debug_name != nullptr) {
        while (length < sizeof(request.debug_name) - 1u && debug_name[length] != '\0') {
            request.debug_name[length] = debug_name[length];
            ++length;
        }
    }
    request.nlen = length;
    if (!send_3d_command(&request, sizeof(request), index + 1u)) {
        return negative_status(SX_EIO);
    }
    Context3d& context = g_adapter.virgl.contexts[index];
    context.in_use = true;
    context.lost = false;
    context.owner_pid = pid;
    context_id = index + 1u;
    return 0;
}

int gpu3d_destroy_context(uint32_t pid, uint32_t context_id) {
    DriverBusyGuard guard;
    if (context_id == 0 || context_id > k3dContextCount) {
        return negative_status(SX_EINVAL);
    }
    const Context3d& context = g_adapter.virgl.contexts[context_id - 1u];
    if (!context.in_use || context.owner_pid != pid) {
        return negative_status(SX_EINVAL);
    }
    destroy_context_slot(context_id - 1u);
    return 0;
}

int gpu3d_create_resource(uint32_t pid, savanxp_gpu_3d_resource& request) {
    DriverBusyGuard guard;
    uint32_t context_index = 0;
    const int context_status = lookup_context(pid, request.context_id, context_index);
    if (context_status != 0) {
        return context_status;
    }
    if (request.width == 0 || request.height == 0 || request.depth == 0 || request.array_size == 0 ||
        (request.section_offset % memory::kPageSize) != 0) {
        return negative_status(SX_EINVAL);
    }

    // No backing (backing_size 0) is a resource that lives only on the host,
    // like a depth buffer: it can be drawn to but never transferred.
    object::SectionObject* section = nullptr;
    uint64_t page_count = 0;
    uint64_t page_offset = 0;
    if (request.backing_size != 0) {
        process::Process* current = process::current();
        if (current == nullptr || request.section_handle < 0 ||
            static_cast<uint64_t>(request.section_handle) >= process::kMaxFileHandles) {
            return negative_status(SX_EINVAL);
        }
        process::HandleEntry entry = {};
        if (!process::detail::lookup_handle_entry(*current, static_cast<uint64_t>(request.section_handle), entry) ||
            (entry.granted_access & object::access_read) == 0) {
            return negative_status(SX_EINVAL);
        }
        section = object::as_section(entry.object);
        if (section == nullptr || section->physical_pages == nullptr) {
            return negative_status(SX_EINVAL);
        }
        page_count = page_count_for_bytes(request.backing_size);
        page_offset = request.section_offset / memory::kPageSize;
        if (page_offset + page_count > section->page_count) {
            return negative_status(SX_EINVAL);
        }
    }

    uint32_t index = k3dResourceCount;
    for (uint32_t candidate = 0; candidate < k3dResourceCount; ++candidate) {
        if (!g_adapter.virgl.resources[candidate].in_use) {
            index = candidate;
            break;
        }
    }
    if (index == k3dResourceCount) {
        return negative_status(SX_EBUSY);
    }
    const uint32_t resource_id = kFirst3dResourceId + index;

    VirtioGpuResourceCreate3d create = {};
    initialize_header(create.header, kVirtioGpuCmdResourceCreate3d);
    create.resource_id = resource_id;
    create.target = request.target;
    create.format = request.format;
    create.bind = request.bind;
    create.width = request.width;
    create.height = request.height;
    create.depth = request.depth;
    create.array_size = request.array_size;
    create.last_level = request.last_level;
    create.nr_samples = request.nr_samples;
    create.flags = request.flags;
    if (!send_3d_command(&create, sizeof(create), context_index + 1u)) {
        return negative_status(SX_EIO);
    }

    Resource3d& resource = g_adapter.virgl.resources[index];
    resource.in_use = true;
    resource.owner_pid = pid;
    resource.context_index = context_index;
    resource.section = section;
    if (section != nullptr) {
        object::retain(&section->header);
    }

    VirtioGpuCtxResource attach = {};
    initialize_header(attach.header, kVirtioGpuCmdCtxAttachResource);
    attach.resource_id = resource_id;
    if ((section != nullptr && !attach_resource_backing(resource_id, section->physical_pages + page_offset, page_count)) ||
        !send_3d_command(&attach, sizeof(attach), context_index + 1u)) {
        (void)destroy_resource(resource_id);
        forget_resource(resource);
        return negative_status(SX_EIO);
    }
    request.resource_id = resource_id;
    return 0;
}

int gpu3d_destroy_resource(uint32_t pid, uint32_t context_id, uint32_t resource_id) {
    DriverBusyGuard guard;
    if (context_id == 0 || context_id > k3dContextCount) {
        return negative_status(SX_EINVAL);
    }
    const Context3d& context = g_adapter.virgl.contexts[context_id - 1u];
    if (!context.in_use || context.owner_pid != pid) {
        return negative_status(SX_EINVAL);
    }
    uint32_t index = 0;
    const int status = lookup_resource(pid, context_id - 1u, resource_id, index);
    if (status != 0) {
        return status;
    }
    destroy_resource_slot(index, !context.lost);
    return 0;
}

int gpu3d_submit(uint32_t pid, uint32_t context_id, const void* commands, uint32_t size) {
    DriverBusyGuard guard;
    uint32_t context_index = 0;
    const int status = lookup_context(pid, context_id, context_index);
    if (status != 0) {
        return status;
    }
    if (commands == nullptr || size == 0 || (size % 4u) != 0 ||
        size > kRequestBufferBytes - sizeof(VirtioGpuCmdSubmit)) {
        return negative_status(SX_EINVAL);
    }
    const size_t request_bytes = sizeof(VirtioGpuCmdSubmit) + size;
    uint8_t* request_buffer = static_cast<uint8_t*>(heap::allocate(request_bytes, alignof(VirtioGpuCmdSubmit)));
    if (request_buffer == nullptr) {
        return negative_status(SX_ENOMEM);
    }
    VirtioGpuCmdSubmit* request = reinterpret_cast<VirtioGpuCmdSubmit*>(request_buffer);
    memset(request, 0, sizeof(*request));
    initialize_header(request->header, kVirtioGpuCmdSubmit3d);
    request->size = size;
    memcpy(request_buffer + sizeof(*request), commands, size);
    const bool ok = send_3d_command(request_buffer, request_bytes, context_index + 1u);
    heap::free(request_buffer);
    return ok ? 0 : negative_status(SX_EIO);
}

int gpu3d_transfer(uint32_t pid, const savanxp_gpu_3d_transfer& transfer) {
    DriverBusyGuard guard;
    uint32_t context_index = 0;
    int status = lookup_context(pid, transfer.context_id, context_index);
    if (status != 0) {
        return status;
    }
    uint32_t resource_index = 0;
    status = lookup_resource(pid, context_index, transfer.resource_id, resource_index);
    if (status != 0) {
        return status;
    }
    if (g_adapter.virgl.resources[resource_index].section == nullptr ||
        (transfer.direction != SAVANXP_GPU_3D_TRANSFER_TO_HOST &&
         transfer.direction != SAVANXP_GPU_3D_TRANSFER_FROM_HOST)) {
        return negative_status(SX_EINVAL);
    }
    VirtioGpuTransferHost3d request = {};
    initialize_header(request.header, transfer.direction == SAVANXP_GPU_3D_TRANSFER_TO_HOST
        ? kVirtioGpuCmdTransferToHost3d : kVirtioGpuCmdTransferFromHost3d);
    request.box = {transfer.x, transfer.y, transfer.z, transfer.width, transfer.height, transfer.depth};
    request.offset = transfer.offset;
    request.resource_id = transfer.resource_id;
    request.level = transfer.level;
    request.stride = transfer.stride;
    request.layer_stride = transfer.layer_stride;
    return send_3d_command(&request, sizeof(request), context_index + 1u) ? 0 : negative_status(SX_EIO);
}

void gpu3d_release_for(uint32_t pid) {
    DriverBusyGuard guard;
    for (uint32_t index = 0; index < k3dContextCount; ++index) {
        const Context3d& context = g_adapter.virgl.contexts[index];
        if (context.in_use && context.owner_pid == pid) {
            destroy_context_slot(index);
        }
    }
}

namespace {
const display::Backend kBackend = {
    ready,
    poll,
    framebuffer_info,
    framebuffer_address,
    wait_for_idle,
    flush,
    flush_rect,
    present_from_kernel,
    present_region_from_kernel,
    get_info,
    get_connector_properties,
    set_mode,
    import_surface,
    release_surface,
    present_surface_region,
    present_surface_batch,
    get_stats,
    get_scanouts,
    refresh_scanouts_now,
    set_cursor,
    move_cursor,
    get_present_timeline,
    wait_present,
    release_session_resources,
    create_present_event,
    create_scanout_event,
    gpu3d_capset,
    gpu3d_create_context,
    gpu3d_destroy_context,
    gpu3d_create_resource,
    gpu3d_destroy_resource,
    gpu3d_submit,
    gpu3d_transfer,
    gpu3d_release_for,
    // The console keeps its own scanout path; FB4 covers the firmware
    // framebuffer backend only.
    nullptr,
    []() -> uint32_t {
        return g_started ? inventory::pci_id(g_device.pci_device.bus, g_device.pci_device.slot,
            g_device.pci_device.function) : 0u;
    },
};
} // namespace

const display::Backend& backend() { return kBackend; }

namespace {
// Prioridad alta: si el device paravirtual esta, es el camino que queremos.
constexpr int kDriverPriority = 100;

bool driver_probe(const boot::FramebufferInfo& framebuffer) {
    initialize(framebuffer);
    return ready();
}

const display::Driver kDriver = {
    "virtio-gpu",
    kDriverPriority,
    &driver_probe,
    &backend,
};
} // namespace

const display::Driver& driver() { return kDriver; }

const lifecycle::Subject& lifecycle_subject() { return kSubject; }

} // namespace virtio_gpu
