#pragma once

#include <stdint.h>

namespace device {
struct Device;
}

namespace audio_device {

// Registers /dev/audio0 with a backend-agnostic dispatcher: validates user
// buffers, tracks playback/capture owner PIDs and splits writes into periods,
// delegating to the active audio backend (namespace audio). Called at boot
// only when at least one backend was bound.
bool initialize();

// True when `dev` is the registered /dev/audio0 device node.
bool is_audio_device(const device::Device* dev);

// Serializes /dev/audio0 operations, audio backend calls and azalia::poll()
// under Rank::audio (SMP_ROADMAP.md, slice 5.7b).
class ScopedAudioLock {
public:
    ScopedAudioLock();
    ~ScopedAudioLock();
    ScopedAudioLock(const ScopedAudioLock&) = delete;
    ScopedAudioLock& operator=(const ScopedAudioLock&) = delete;

private:
    uint64_t start_;
};

// Non-blocking acquisition for the BSP tick's azalia::poll(): skips polling
// when another core is already inside the audio subsystem.
class ScopedTryAudioLock {
public:
    ScopedTryAudioLock();
    ~ScopedTryAudioLock();
    ScopedTryAudioLock(const ScopedTryAudioLock&) = delete;
    ScopedTryAudioLock& operator=(const ScopedTryAudioLock&) = delete;
    bool acquired() const { return acquired_; }

private:
    uint64_t start_;
    bool acquired_;
};

void report_audio_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);

// Releases playback and capture ownership if `pid` was the owner, and stops
// the corresponding stream. On a clean exit the owner closes its own handle in
// its own context, whereas on a kill the close runs in the killer's context;
// this reclaims the device by PID so killed clients never leave /dev/audio0
// permanently busy.
void release_session_for(uint32_t pid);

} // namespace audio_device
