#pragma once
#include "kernel/audio.hpp"
namespace lifecycle {
struct Subject;
}
namespace azalia {
// Analog playback/capture OpenBSD azalia port; see docs/kernel/AZALIA.md.
const audio::Driver& driver();
// Called on the BSP timer under the kernel lock, as a safety net: it reads the
// controller only for a stream no write or capture read has polled for 32 ms,
// reclaiming cyclic DMA bytes and silencing completed samples so an idle
// producer cannot replay them.
void poll();
// Its start and stop, one controller at a time, for `lifecycle-selftest=azalia`
// (docs/kernel/DRIVER_LIFECYCLE.md).
const lifecycle::Subject& lifecycle_subject();
}
