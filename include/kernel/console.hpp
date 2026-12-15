#pragma once

#include <stdarg.h>
#include <stddef.h>

#include "boot/boot_info.hpp"
#include "abi/savanxp_abi.h"
#include "kernel/framebuffer_layout.hpp"

namespace console {

void early_init();
void init(const boot::BootInfo& boot_info);
const boot::FramebufferInfo& framebuffer_info();
bool framebuffer_ready();
void set_framebuffer_console_enabled(bool enabled);
// A backend's own scanout. `format` is how it stores a pixel (FB5): a DISPI
// mode and virtio-gpu are XRGB; fb_gpu on the firmware's mode passes the boot
// descriptor's.
void set_external_framebuffer(void* address, const savanxp_fb_info& info,
    framebuffer::Format format = framebuffer::Format::xrgb8888);
// Stops drawing into the framebuffer for good: its geometry can no longer be
// trusted. Serial output goes on. For the emergency path (FB4).
void detach_framebuffer();
void redraw();
bool present_pixels(const void* pixels, size_t byte_count);
bool present_region(const void* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
void clear();
void write_char(char character);
// Between these two, under the kernel lock at both ends, what THIS core
// writes is kept (up to 1 KiB) instead of reaching the console, the system log
// and the serial port; the end writes it out, so it lands among the lines of
// the call it belongs to. For a core that runs without the kernel lock
// meanwhile (smp::run_without_kernel_lock).
void begin_deferred_output();
void end_deferred_output();
/* Solo al puerto serie, sin pasar por la consola de texto del framebuffer.
 * Es lo que hace falta para emitir diagnostico mientras hay algo compuesto en
 * pantalla; ver kernel/serial_dev.cpp. */
void serial_write(const char* text, size_t length);
// Called by the BSP's tick, under the kernel lock. The first call starts
// queuing serial output instead of waiting for the port at every character;
// later ones send a batch, with the lock released, only when no idle core has
// for 20 ticks or there is no other core.
void serial_tick();
// One batch of serial output from an application processor's idle loop, sent
// with the kernel lock released; true if it sent one. Called under the lock.
bool serial_idle_step();
// Sends everything queued now, and every later character as it is written.
// For the paths that end the machine: panic, a fatal exception, power-off.
void serial_flush_synchronous();
void write(const char* text);
void write_line(const char* text);
void vprintf(const char* format, va_list args);
void printf(const char* format, ...);

} // namespace console
