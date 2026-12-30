#pragma once

#include "boot/boot_info.hpp"
#include "abi/savanxp_abi.h"

namespace device {
struct Device;
}

namespace ui {

void initialize(const boot::FramebufferInfo& framebuffer);
bool ready();
bool graphics_active();
bool acquire_graphics_session(uint32_t pid);
void release_graphics_session(uint32_t pid);
bool owns_graphics_session(uint32_t pid);
// Releases /dev/input0 and /dev/mouse0 reader claims when `pid` exits.
void release_input_claims_for(uint32_t pid);
// True when `dev` is one of the input/mouse/keyboard/pointer device nodes and
// the requested read or ioctl can run without the big kernel lock (slice 5.7b).
bool is_unlocked_input_device(const device::Device* dev, bool is_read);
void handle_key_event(uint32_t key, bool pressed, uint32_t character, uint32_t modifiers);
// absolute_x/absolute_y with has_absolute == true carry the true pointer
// position in savanxp_mouse_event so a dropped event never loses position;
// relative devices pass has_absolute == false.
void handle_mouse_event(int32_t delta_x, int32_t delta_y, int32_t wheel, uint32_t buttons, int32_t absolute_x, int32_t absolute_y, bool has_absolute);
// Re-reads display geometry and propagates it to cached consumers (absolute
// pointer coordinate mapping). Called by /dev/gpu0 after a mode change.
void sync_framebuffer_geometry();
bool framebuffer_available();
const savanxp_fb_info& framebuffer_info();
bool mouse_available();

} // namespace ui
