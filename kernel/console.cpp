#include "kernel/boot_screen.hpp"
#include "kernel/console.hpp"

#include <stddef.h>
#include <stdint.h>

#include "arch/x86/io.hpp"
#include "arch/cpu.hpp"
#include "kernel/display.hpp"
#include "kernel/framebuffer_layout.hpp"
#include "kernel/klog.hpp"
#include "kernel/output_lock.hpp"
#include "kernel/smp.hpp"
#include "kernel/timer.hpp"
#include "kernel/string.hpp"

namespace {

using namespace arch::x86::port_io;

constexpr uint16_t kCom1Port = 0x3f8;
constexpr uint16_t kDebugConPort = 0x00e9;
constexpr uint32_t kBackground = 0x00060b10U;
constexpr uint32_t kText = 0x00d5f4dfU;
constexpr uint32_t kCursor = 0x0027d37bU;
constexpr uint32_t kPaddingX = 16;
constexpr uint32_t kPaddingY = 18;
constexpr uint32_t kScale = 1;

#include "kernel/console_font_unifont.inc"

constexpr uint32_t kGlyphWidth = SX_CONSOLE_GLYPH_W;
constexpr uint32_t kGlyphHeight = SX_CONSOLE_GLYPH_H;
constexpr uint32_t kCellWidth = kGlyphWidth * kScale;
constexpr uint32_t kCellHeight = kGlyphHeight * kScale;
constexpr size_t kMaxColumns = 128;
constexpr size_t kMaxRows = 64;

bool g_serial_ready = false;

// Everything below: the text screen, the serial queue and the deferred
// output (SMP_ROADMAP.md, slice 5.3). Every entry in the console namespace
// takes it through ScopedConsoleLock, which a core already inside the console,
// or a panic, goes through without taking it again. The system log (klog, the
// next rank) is called with it held; framebuffer flushes to display::
// (Rank::gpu < Rank::console) are coalesced under g_console_lock and
// dispatched after releasing it (slice 5.7a).
constinit sync::SpinLock g_console_lock{lock_rank::Rank::console};

struct PendingFlush {
    bool full = false;
    bool has_rect = false;
    uint32_t x0 = 0;
    uint32_t y0 = 0;
    uint32_t x1 = 0;
    uint32_t y1 = 0;
};

PendingFlush g_pending_flush = {};
bool g_has_pending_flush = false;
bool g_in_display_flush = false;

// Output of the one core that runs without the kernel lock (a disk wait,
// smp::run_without_kernel_lock): its characters wait here until it holds the
// kernel lock again, so what it prints keeps its place among the lines of the
// call it belongs to. kNoCore when no core defers.
constexpr uint32_t kNoCore = 0xffffffffu;
uint32_t g_deferring_core = kNoCore;
char g_deferred[1024];
size_t g_deferred_length = 0;
bool g_deferred_lost = false;
boot::FramebufferInfo g_framebuffer = {};
boot::FramebufferInfo g_boot_framebuffer = {};
// How g_framebuffer stores a pixel. The colours above are XRGB8888 and are
// packed through it as they are written (FB5).
framebuffer::Format g_format = framebuffer::Format::xrgb8888;
bool g_console_visible = true;
char g_cells[kMaxRows][kMaxColumns] = {};
size_t g_columns = 0;
size_t g_rows = 0;
size_t g_cursor_row = 0;
size_t g_cursor_column = 0;
bool g_cursor_drawn = false;
bool g_batch_redraw = false;
// What each cell shows on screen right now, so a redraw only touches what
// changed. A scroll used to repaint the whole framebuffer -- the background
// and then every cell, one call per pixel -- straight into video memory; when
// that memory is slow to write (it varies under emulation), one log line cost
// seconds with nothing else running. g_drawn_known[r][c] false means "unknown,
// paint the whole cell"; g_screen_known false means the background is not ours
// either (the console was hidden, the geometry changed, someone else drew).
char g_drawn[kMaxRows][kMaxColumns] = {};
bool g_drawn_known[kMaxRows][kMaxColumns] = {};
bool g_screen_known = false;

bool using_gpu_backend() {
    return display::ready() &&
        g_framebuffer.address != nullptr &&
        g_framebuffer.address == display::framebuffer_address();
}

void flush_region(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (!g_console_visible || !using_gpu_backend() || g_batch_redraw || width == 0 || height == 0) {
        return;
    }
    if (!g_pending_flush.full) {
        const uint32_t x1 = x + width;
        const uint32_t y1 = y + height;
        if (!g_pending_flush.has_rect) {
            g_pending_flush.has_rect = true;
            g_pending_flush.x0 = x;
            g_pending_flush.y0 = y;
            g_pending_flush.x1 = x1;
            g_pending_flush.y1 = y1;
        } else {
            if (x < g_pending_flush.x0) {
                g_pending_flush.x0 = x;
            }
            if (y < g_pending_flush.y0) {
                g_pending_flush.y0 = y;
            }
            if (x1 > g_pending_flush.x1) {
                g_pending_flush.x1 = x1;
            }
            if (y1 > g_pending_flush.y1) {
                g_pending_flush.y1 = y1;
            }
        }
    }
    __atomic_store_n(&g_has_pending_flush, true, __ATOMIC_RELEASE);
}

void flush_full() {
    if (!g_console_visible || !using_gpu_backend()) {
        return;
    }
    g_pending_flush.full = true;
    __atomic_store_n(&g_has_pending_flush, true, __ATOMIC_RELEASE);
}

void dispatch_pending_flush() {
    if (!__atomic_load_n(&g_has_pending_flush, __ATOMIC_ACQUIRE)) {
        return;
    }
    const bool stopping = smp::stopping();
    if (stopping && g_in_display_flush) {
        return;
    }
    if (!stopping &&
        lock_rank::conflict(lock_rank::held_here(), lock_rank::Rank::gpu) != lock_rank::Rank::count) {
        return;
    }
    PendingFlush pending = {};
    {
        sync::ScopedOutputLock lock(g_console_lock);
        pending = g_pending_flush;
        g_pending_flush = {};
        __atomic_store_n(&g_has_pending_flush, false, __ATOMIC_RELEASE);
    }
    if (stopping) {
        g_in_display_flush = true;
    }
    if (pending.full) {
        (void)display::flush();
    } else if (pending.has_rect && pending.x1 > pending.x0 && pending.y1 > pending.y0) {
        (void)display::flush_rect(
            pending.x0,
            pending.y0,
            pending.x1 - pending.x0,
            pending.y1 - pending.y0);
    }
    if (stopping) {
        g_in_display_flush = false;
    }
}

class ScopedConsoleLock {
public:
    ScopedConsoleLock()
        : flags_(arch::save_and_disable_interrupts())
        , taken_(!sync::held_by_this_cpu(g_console_lock) && !smp::stopping()) {
        if (taken_) {
            (void)sync::acquire(g_console_lock);
        }
    }

    ~ScopedConsoleLock() {
        if (taken_) {
            sync::release(g_console_lock);
        }
        arch::restore_interrupts(flags_);
        if (taken_ || smp::stopping()) {
            dispatch_pending_flush();
        }
    }

    ScopedConsoleLock(const ScopedConsoleLock&) = delete;
    ScopedConsoleLock& operator=(const ScopedConsoleLock&) = delete;

private:
    uint64_t flags_;
    bool taken_;
};

constexpr uint16_t kUartLineStatus = 5;
constexpr uint8_t kUartTransmitterEmpty = 0x20;

// Sends one byte now, waiting for the UART if it is busy.
void uart_put(char value) {
    out8(kDebugConPort, static_cast<uint8_t>(value));

    if (!g_serial_ready) {
        return;
    }

    while ((in8(kCom1Port + kUartLineStatus) & kUartTransmitterEmpty) == 0) {
    }

    out8(kCom1Port, static_cast<uint8_t>(value));
}

// Serial output is queued, and the queue is fed to the UART with the kernel
// lock released: every port access leaves the VM, and QEMU sometimes keeps
// one waiting for tens of milliseconds, which under the lock stops every core
// (docs/kernel/SYSTEM_LOG.md#the-serial-port). An idle application processor
// sends a batch from its idle loop; the BSP's tick only sends when nobody has
// for a while, or when there is no other core. The queue itself is touched
// only under the console lock.
enum class SerialMode : uint8_t {
    // Until the first tick: nothing would drain the queue.
    synchronous_boot,
    queued,
    // A panic, a fatal exception or power-off: whatever is printed next must
    // be out before the machine stops.
    synchronous_final,
};

constexpr size_t kSerialQueueSize = 4096; // a power of two
char g_serial_queue[kSerialQueueSize] = {};
size_t g_serial_queue_head = 0; // bytes queued, ever
size_t g_serial_queue_tail = 0; // bytes taken out to be sent, ever
SerialMode g_serial_mode = SerialMode::synchronous_boot;
size_t g_uart_fifo_depth = 1;
// A batch is what an empty FIFO takes, at most 8 bytes: about 100 us a byte
// of port exits under KVM when nothing stalls, and 8 bytes every millisecond
// is 8 KB/s, twice what 38400 baud carries.
constexpr size_t kSerialBytesPerBatch = 8;
// The BSP's tick sends a batch itself once the queue has waited this long
// with no batch sent: every application processor is busy.
constexpr uint64_t kSerialFallbackTicks = 20;
// The core sending a batch without the kernel lock, or kNoCore. Set under the
// console lock and cleared by that core when its last byte is out, so a
// writer that must send at once (a full queue, a flush) can wait for it while
// holding the console lock: bytes leave in the order they were queued. The
// sender holds no lock while it sends.
uint32_t g_serial_sender = kNoCore;
uint64_t g_serial_last_batch_tick = 0;

struct SerialBatch {
    char bytes[kSerialBytesPerBatch];
    size_t length;
};

void wait_for_serial_sender() {
    const uint32_t self = arch::cpu_index();
    for (;;) {
        const uint32_t sender = __atomic_load_n(&g_serial_sender, __ATOMIC_ACQUIRE);
        if (sender == kNoCore || sender == self) {
            return;
        }
        arch::lock_spin_hint();
    }
}

void send_oldest_queued() {
    wait_for_serial_sender();
    uart_put(g_serial_queue[g_serial_queue_tail % kSerialQueueSize]);
    ++g_serial_queue_tail;
}

void send_serial_batch(void* context) {
    const SerialBatch& batch = *static_cast<const SerialBatch*>(context);
    if (g_serial_ready) {
        // A FIFO's worth after the transmitter is empty goes in without
        // waiting again. At 38400 baud the wait is at most what the last
        // batch takes to leave, about 2 ms.
        while ((in8(kCom1Port + kUartLineStatus) & kUartTransmitterEmpty) == 0) {
            arch::lock_spin_hint();
        }
    }
    for (size_t index = 0; index < batch.length; ++index) {
        out8(kDebugConPort, static_cast<uint8_t>(batch.bytes[index]));
        if (g_serial_ready) {
            out8(kCom1Port, static_cast<uint8_t>(batch.bytes[index]));
        }
    }
    __atomic_store_n(&g_serial_sender, kNoCore, __ATOMIC_RELEASE);
}

// Takes a batch out of the queue under the console lock and sends it with the
// kernel lock released and the console lock too. Called with the kernel lock
// held and the console lock not held: releasing the kernel lock inside the
// console's would take it back out of rank order. False when there was
// nothing to send or another core is sending.
bool send_serial_batch_unlocked() {
    SerialBatch batch = {};
    {
        sync::ScopedOutputLock lock(g_console_lock);
        if (g_serial_mode != SerialMode::queued || g_serial_queue_head == g_serial_queue_tail ||
            __atomic_load_n(&g_serial_sender, __ATOMIC_ACQUIRE) != kNoCore) {
            return false;
        }
        const size_t budget = g_uart_fifo_depth < kSerialBytesPerBatch ? g_uart_fifo_depth : kSerialBytesPerBatch;
        while (batch.length < budget && g_serial_queue_tail != g_serial_queue_head) {
            batch.bytes[batch.length++] = g_serial_queue[g_serial_queue_tail % kSerialQueueSize];
            ++g_serial_queue_tail;
        }
        g_serial_last_batch_tick = timer::ticks();
        __atomic_store_n(&g_serial_sender, arch::cpu_index(), __ATOMIC_RELEASE);
    }
    smp::run_quietly_without_kernel_lock(&send_serial_batch, &batch);
    return true;
}

void serial_write_char(char value) {
    if (g_serial_mode != SerialMode::queued) {
        wait_for_serial_sender();
        uart_put(value);
        return;
    }
    // Full: the oldest byte goes out now, as every byte did before the queue.
    // Nothing is dropped.
    if (g_serial_queue_head - g_serial_queue_tail == kSerialQueueSize) {
        send_oldest_queued();
    }
    if (g_serial_queue_head == g_serial_queue_tail) {
        // The fallback's clock counts from when the queue stopped being empty.
        g_serial_last_batch_tick = timer::ticks();
    }
    g_serial_queue[g_serial_queue_head % kSerialQueueSize] = value;
    ++g_serial_queue_head;
}

bool drawable() {
    return g_framebuffer.available;
}

uint32_t scanout(uint32_t colour) {
    return framebuffer::to_scanout(g_format, colour);
}

uint32_t* pixel_row(uint64_t y) {
    return reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(g_framebuffer.address) + (y * g_framebuffer.pitch));
}

void fill_rect(uint64_t x, uint64_t y, uint64_t width, uint64_t height, uint32_t colour) {
    if (!drawable() || x >= g_framebuffer.width || y >= g_framebuffer.height) {
        return;
    }
    const uint64_t end_x = (x + width) < g_framebuffer.width ? (x + width) : g_framebuffer.width;
    const uint64_t end_y = (y + height) < g_framebuffer.height ? (y + height) : g_framebuffer.height;
    const uint32_t value = scanout(colour);
    for (uint64_t row = y; row < end_y; ++row) {
        uint32_t* pixels = pixel_row(row);
        for (uint64_t column = x; column < end_x; ++column) {
            pixels[column] = value;
        }
    }
}

void forget_screen() {
    g_screen_known = false;
    memset(g_drawn_known, 0, sizeof(g_drawn_known));
}

void forget_cell(size_t row, size_t column) {
    if (row < kMaxRows && column < kMaxColumns) {
        g_drawn_known[row][column] = false;
    }
}

void draw_background() {
    if (!g_console_visible || !g_framebuffer.available) {
        return;
    }

    fill_rect(0, 0, g_framebuffer.width, g_framebuffer.height, kBackground);
}

const uint8_t* glyph_for(char character) {
    // Console text is Latin-1 bytes, which map 1:1 onto codepoints 0x20-0xFF.
    // Control bytes and anything unmapped fall back to .notdef inside the table.
    return sx_console_glyph(static_cast<unsigned char>(character));
}

// Paints the cell at x,y so it shows `character`. With `previous` known, only
// the pixels where the two glyphs differ are written; otherwise the whole cell,
// background included, in one pass.
void paint_cell(uint64_t x, uint64_t y, char character, const char* previous) {
    static_assert(kScale == 1, "paint_cell writes one pixel per glyph bit");
    const uint8_t* glyph = glyph_for(character);
    const uint8_t* old_glyph = previous != nullptr ? glyph_for(*previous) : nullptr;

    if (!drawable() || x + kCellWidth > g_framebuffer.width || y + kCellHeight > g_framebuffer.height) {
        return;
    }
    const uint32_t text = scanout(kText);
    const uint32_t background = scanout(kBackground);
    for (uint64_t row = 0; row < kGlyphHeight; ++row) {
        uint32_t* pixels = pixel_row(y + row) + x;
        const uint32_t bits = glyph[row];
        const uint32_t changed = old_glyph != nullptr ? (bits ^ old_glyph[row]) : 0xffffffffu;

        if (changed == 0) {
            continue;
        }
        for (uint64_t column = 0; column < kGlyphWidth; ++column) {
            const uint32_t mask = 1u << (kGlyphWidth - 1 - column);
            if ((changed & mask) != 0) {
                pixels[column] = (bits & mask) != 0 ? text : background;
            }
        }
    }
}

void erase_cursor() {
    if (!g_cursor_drawn || !g_console_visible || !g_framebuffer.available) {
        return;
    }

    const uint64_t x = kPaddingX + (g_cursor_column * kCellWidth);
    const uint64_t y = kPaddingY + (g_cursor_row * kCellHeight) + (kCellHeight - 3);
    fill_rect(x, y, kCellWidth - 2, 2, kBackground);
    flush_region(static_cast<uint32_t>(x), static_cast<uint32_t>(y), kCellWidth - 2, 2);
    // The underline also wiped the bottom of whatever glyph was there.
    forget_cell(g_cursor_row, g_cursor_column);
    g_cursor_drawn = false;
}

void render_cell(size_t row, size_t column) {
    if (!g_console_visible || !g_framebuffer.available || row >= g_rows || column >= g_columns) {
        return;
    }

    const uint64_t x = kPaddingX + (column * kCellWidth);
    const uint64_t y = kPaddingY + (row * kCellHeight);
    const char character = g_cells[row][column];

    if (g_drawn_known[row][column] && g_drawn[row][column] == character) {
        return;
    }
    paint_cell(x, y, character, g_drawn_known[row][column] ? &g_drawn[row][column] : nullptr);
    g_drawn[row][column] = character;
    g_drawn_known[row][column] = true;
    flush_region(static_cast<uint32_t>(x), static_cast<uint32_t>(y), kCellWidth, kCellHeight);
}

void draw_cursor() {
    if (!g_console_visible || !g_framebuffer.available || g_cursor_row >= g_rows || g_cursor_column >= g_columns) {
        return;
    }

    const uint64_t x = kPaddingX + (g_cursor_column * kCellWidth);
    const uint64_t y = kPaddingY + (g_cursor_row * kCellHeight) + (kCellHeight - 3);
    fill_rect(x, y, kCellWidth - 2, 2, kCursor);
    flush_region(static_cast<uint32_t>(x), static_cast<uint32_t>(y), kCellWidth - 2, 2);
    // Painted over the glyph: the next render of this cell starts from scratch.
    forget_cell(g_cursor_row, g_cursor_column);
    g_cursor_drawn = true;
}

void redraw_all() {
    if (!g_console_visible || !g_framebuffer.available) {
        return;
    }

    g_batch_redraw = true;
    // The background only when the screen is not known to be ours; after that
    // a redraw (a scroll, mostly) touches only the cells that changed.
    if (!g_screen_known) {
        draw_background();
        memset(g_drawn_known, 0, sizeof(g_drawn_known));
        g_screen_known = true;
    }
    for (size_t row = 0; row < g_rows; ++row) {
        for (size_t column = 0; column < g_columns; ++column) {
            render_cell(row, column);
        }
    }
    draw_cursor();
    g_batch_redraw = false;
    flush_full();
}

void scroll_up() {
    if (g_rows == 0) {
        return;
    }

    erase_cursor();
    for (size_t row = 1; row < g_rows; ++row) {
        memcpy(g_cells[row - 1], g_cells[row], g_columns);
    }
    memset(g_cells[g_rows - 1], ' ', g_columns);
    g_cursor_row = g_rows - 1;
    redraw_all();
}

void newline() {
    erase_cursor();
    g_cursor_column = 0;
    ++g_cursor_row;
    if (g_cursor_row >= g_rows) {
        scroll_up();
    }
    draw_cursor();
}

void write_unsigned(uint64_t value, uint32_t base) {
    char buffer[32] = {};
    size_t index = 0;

    if (value == 0) {
        console::write_char('0');
        return;
    }

    while (value != 0 && index < sizeof(buffer)) {
        const uint64_t digit = value % base;
        buffer[index++] = static_cast<char>(digit < 10 ? ('0' + digit) : ('a' + (digit - 10)));
        value /= base;
    }

    while (index > 0) {
        console::write_char(buffer[--index]);
    }
}

void write_signed(int64_t value) {
    if (value < 0) {
        console::write_char('-');
        write_unsigned(static_cast<uint64_t>(-value), 10);
        return;
    }
    write_unsigned(static_cast<uint64_t>(value), 10);
}

} // namespace

namespace console {

void early_init() {
    sync::ScopedOutputLock lock(g_console_lock);
    out8(kCom1Port + 1, 0x00);
    out8(kCom1Port + 3, 0x80);
    out8(kCom1Port + 0, 0x03);
    out8(kCom1Port + 1, 0x00);
    out8(kCom1Port + 3, 0x03);
    out8(kCom1Port + 2, 0xc7);
    out8(kCom1Port + 4, 0x0b);
    // IIR bits 6-7 set: the FIFO the line above enabled exists (16550A), and
    // an empty transmitter takes 16 bytes. An 8250 or 16450 takes one.
    g_uart_fifo_depth = (in8(kCom1Port + 2) & 0xc0) == 0xc0 ? 16 : 1;
    g_serial_ready = true;
}

void serial_tick() {
    dispatch_pending_flush();
    {
        sync::ScopedOutputLock lock(g_console_lock);
        if (g_serial_mode == SerialMode::synchronous_final) {
            return;
        }
        g_serial_mode = SerialMode::queued;
        if (smp::online_count() > 1 && timer::ticks() - g_serial_last_batch_tick < kSerialFallbackTicks) {
            return;
        }
    }
    (void)send_serial_batch_unlocked();
}

bool serial_idle_step() {
    if (smp::online_count() <= 1 || arch::cpu_index() == 0) {
        return false;
    }
    return send_serial_batch_unlocked();
}

void serial_flush_synchronous() {
    sync::ScopedOutputLock lock(g_console_lock);
    g_serial_mode = SerialMode::synchronous_final;
    while (g_serial_queue_tail != g_serial_queue_head) {
        send_oldest_queued();
    }
    wait_for_serial_sender();
}

void init(const boot::BootInfo& boot_info) {
    ScopedConsoleLock lock;
    g_framebuffer = boot_info.framebuffer;
    g_boot_framebuffer = boot_info.framebuffer;
    g_format = framebuffer::format_of(g_framebuffer);
    forget_screen();
    memset(g_cells, ' ', sizeof(g_cells));
    g_cursor_row = 0;
    g_cursor_column = 0;
    g_cursor_drawn = false;
    g_console_visible = true;

    if (g_framebuffer.available && g_framebuffer.width > (kPaddingX * 2) && g_framebuffer.height > (kPaddingY * 2)) {
        g_columns = (g_framebuffer.width - (kPaddingX * 2)) / kCellWidth;
        g_rows = (g_framebuffer.height - (kPaddingY * 2)) / kCellHeight;
        if (g_columns > kMaxColumns) {
            g_columns = kMaxColumns;
        }
        if (g_rows > kMaxRows) {
            g_rows = kMaxRows;
        }
        redraw_all();
    }
}

const boot::FramebufferInfo& framebuffer_info() {
    return g_framebuffer;
}

bool framebuffer_ready() {
    return g_framebuffer.available;
}

void set_framebuffer_console_enabled(bool enabled) {
    ScopedConsoleLock lock;
    g_console_visible = enabled;
    // Hidden or shown, what is on screen is not the console's any more.
    forget_screen();
    if (enabled) {
        g_cursor_drawn = false;
        redraw_all();
    } else {
        g_cursor_drawn = false;
    }
}

void redraw() {
    ScopedConsoleLock lock;
    forget_screen();
    redraw_all();
}

void set_external_framebuffer(void* address, const savanxp_fb_info& info, framebuffer::Format format) {
    ScopedConsoleLock lock;
    if (address == nullptr || info.width == 0 || info.height == 0 || info.pitch == 0 || info.bpp != 32) {
        return;
    }

    forget_screen();
    g_framebuffer.address = address;
    g_framebuffer.width = info.width;
    g_framebuffer.height = info.height;
    g_framebuffer.pitch = info.pitch;
    g_framebuffer.bpp = static_cast<uint8_t>(info.bpp);
    g_framebuffer.available = true;
    // The backend says how it stores a pixel; the boot descriptor's masks
    // would be wrong for a mode it set itself.
    g_format = format == framebuffer::Format::unknown ? framebuffer::Format::xrgb8888 : format;
    framebuffer::describe(g_framebuffer, g_format);

    if (g_framebuffer.width > (kPaddingX * 2) && g_framebuffer.height > (kPaddingY * 2)) {
        g_columns = (g_framebuffer.width - (kPaddingX * 2)) / kCellWidth;
        g_rows = (g_framebuffer.height - (kPaddingY * 2)) / kCellHeight;
        if (g_columns > kMaxColumns) {
            g_columns = kMaxColumns;
        }
        if (g_rows > kMaxRows) {
            g_rows = kMaxRows;
        }
    } else {
        g_columns = 0;
        g_rows = 0;
    }
    if (g_rows != 0 && g_cursor_row >= g_rows) {
        g_cursor_row = g_rows - 1;
    }
    if (g_columns != 0 && g_cursor_column >= g_columns) {
        g_cursor_column = g_columns - 1;
    }
    g_cursor_drawn = false;
    redraw_all();
}

void detach_framebuffer() {
    sync::ScopedOutputLock lock(g_console_lock);
    forget_screen();
    g_framebuffer.available = false;
    g_cursor_drawn = false;
}

bool present_pixels(const void* pixels, size_t byte_count) {
    ScopedConsoleLock lock;
    if (!framebuffer_ready() || pixels == nullptr) {
        return false;
    }

    const uint64_t framebuffer_bytes = g_framebuffer.pitch * g_framebuffer.height;
    if (byte_count != framebuffer_bytes) {
        return false;
    }

    framebuffer::copy_rect(g_format, static_cast<uint8_t*>(g_framebuffer.address),
        static_cast<uint32_t>(g_framebuffer.pitch), static_cast<const uint8_t*>(pixels),
        static_cast<uint32_t>(g_framebuffer.pitch), static_cast<uint32_t>(g_framebuffer.width),
        static_cast<uint32_t>(g_framebuffer.height));
    forget_screen();
    flush_full();
    return true;
}

bool present_region(const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    ScopedConsoleLock lock;
    if (!framebuffer_ready() || pixels == nullptr || source_pitch == 0 || width == 0 || height == 0) {
        return false;
    }
    if (x >= g_framebuffer.width || y >= g_framebuffer.height) {
        return false;
    }
    if (width > (g_framebuffer.width - x) || height > (g_framebuffer.height - y)) {
        return false;
    }

    const uint32_t row_bytes = width * sizeof(uint32_t);
    if (source_pitch < row_bytes) {
        return false;
    }

    const size_t source_offset = static_cast<size_t>(y) * source_pitch + (static_cast<size_t>(x) * sizeof(uint32_t));
    const size_t destination_offset = static_cast<size_t>(y) * g_framebuffer.pitch + (static_cast<size_t>(x) * sizeof(uint32_t));
    framebuffer::copy_rect(g_format, static_cast<uint8_t*>(g_framebuffer.address) + destination_offset,
        static_cast<uint32_t>(g_framebuffer.pitch), static_cast<const uint8_t*>(pixels) + source_offset,
        source_pitch, width, height);
    forget_screen();
    flush_region(x, y, width, height);
    return true;
}

void clear() {
    ScopedConsoleLock lock;
    memset(g_cells, ' ', sizeof(g_cells));
    g_cursor_row = 0;
    g_cursor_column = 0;
    g_cursor_drawn = false;
    redraw_all();
}

void serial_write(const char* text, size_t length) {
    sync::ScopedOutputLock lock(g_console_lock);
    if (text == nullptr) {
        return;
    }
    klog::write(text, length);
    for (size_t index = 0; index < length; ++index) {
        /* El '\n' se expande a CRLF igual que en write_char: del otro lado hay
         * una terminal, no un archivo de texto. */
        if (text[index] == '\n') {
            serial_write_char('\r');
        }
        serial_write_char(text[index]);
    }
}

void begin_deferred_output() {
    sync::ScopedOutputLock lock(g_console_lock);
    g_deferred_length = 0;
    g_deferred_lost = false;
    __atomic_store_n(&g_deferring_core, arch::cpu_index(), __ATOMIC_RELEASE);
}

void end_deferred_output() {
    ScopedConsoleLock lock;
    __atomic_store_n(&g_deferring_core, kNoCore, __ATOMIC_RELEASE);
    for (size_t index = 0; index < g_deferred_length; ++index) {
        write_char(g_deferred[index]);
    }
    if (g_deferred_lost) {
        write_line("console: output written without the kernel lock was cut short");
    }
    g_deferred_length = 0;
}

void write_char(char character) {
    ScopedConsoleLock lock;
    if (character == '\r') {
        return;
    }
    if (__atomic_load_n(&g_deferring_core, __ATOMIC_ACQUIRE) == arch::cpu_index()) {
        if (g_deferred_length < sizeof(g_deferred)) {
            g_deferred[g_deferred_length++] = character;
        } else {
            g_deferred_lost = true;
        }
        return;
    }
    klog::write_char(character);

    if (character == '\n') {
        serial_write_char('\r');
        serial_write_char('\n');
        newline();
        // Buena parte del arranque corre con las interrupciones
        // deshabilitadas: ahi no hay tick que anime el splash, y el unico
        // pulso regular que le queda al kernel es su propio log. No hace
        // nada una vez que el splash suelta la pantalla.
        boot_screen::animate();
        return;
    }

    if (character == '\b') {
        serial_write_char('\b');
        serial_write_char(' ');
        serial_write_char('\b');

        if (g_cursor_column == 0) {
            return;
        }

        erase_cursor();
        --g_cursor_column;
        g_cells[g_cursor_row][g_cursor_column] = ' ';
        render_cell(g_cursor_row, g_cursor_column);
        draw_cursor();
        return;
    }

    serial_write_char(character);

    if (!g_framebuffer.available || g_rows == 0 || g_columns == 0) {
        return;
    }

    erase_cursor();
    if (g_cursor_column >= g_columns) {
        newline();
        erase_cursor();
    }

    g_cells[g_cursor_row][g_cursor_column] = character;
    render_cell(g_cursor_row, g_cursor_column);
    ++g_cursor_column;
    if (g_cursor_column >= g_columns) {
        newline();
        return;
    }
    draw_cursor();
}

void write(const char* text) {
    ScopedConsoleLock lock;
    if (text == nullptr) {
        return;
    }

    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        write_char(*cursor);
    }
}

void write_line(const char* text) {
    ScopedConsoleLock lock;
    write(text);
    write_char('\n');
}

void vprintf(const char* format, va_list args) {
    ScopedConsoleLock lock;
    for (const char* cursor = format; *cursor != '\0'; ++cursor) {
        if (*cursor != '%') {
            write_char(*cursor);
            continue;
        }

        ++cursor;
        switch (*cursor) {
            case '%':
                write_char('%');
                break;
            case 'c':
                write_char(static_cast<char>(va_arg(args, int)));
                break;
            case 's': {
                const char* string = va_arg(args, const char*);
                write(string != nullptr ? string : "(null)");
                break;
            }
            case 'd':
            case 'i':
                write_signed(va_arg(args, int));
                break;
            case 'u':
                write_unsigned(va_arg(args, unsigned int), 10);
                break;
            case 'x':
                write_unsigned(va_arg(args, unsigned int), 16);
                break;
            case 'l':
                ++cursor;
                if (*cursor == 'l') {
                    ++cursor;
                    if (*cursor == 'u') {
                        write_unsigned(va_arg(args, uint64_t), 10);
                    } else if (*cursor == 'x') {
                        write_unsigned(va_arg(args, uint64_t), 16);
                    } else if (*cursor == 'd' || *cursor == 'i') {
                        write_signed(va_arg(args, int64_t));
                    }
                } else if (*cursor == 'u') {
                    write_unsigned(va_arg(args, unsigned long), 10);
                } else if (*cursor == 'x') {
                    write_unsigned(va_arg(args, unsigned long), 16);
                } else if (*cursor == 'd' || *cursor == 'i') {
                    write_signed(va_arg(args, long));
                }
                break;
            case 'p':
                write("0x");
                write_unsigned(reinterpret_cast<uint64_t>(va_arg(args, void*)), 16);
                break;
            default:
                write("%?");
                break;
        }
    }
}

void printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

} // namespace console
