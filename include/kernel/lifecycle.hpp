#pragma once

// What every driver's start and stop share (docs/kernel/DRIVER_LIFECYCLE.md):
// a record of what a start acquired, given back in reverse when the start
// fails or the device stops, failure injection at each stage of a start, and
// the count of who is using a started device.
// No hardware access and no kernel state beyond the injection, so the host
// tests compile it as the kernel does.

#include <stddef.h>
#include <stdint.h>

namespace lifecycle {

// Gives back one thing a stage took: frees a buffer, takes a handler off,
// releases the function.
using Release = void (*)(void* context);

// At most this many acquisitions per start.
constexpr size_t kMaxSteps = 16;

// What one start acquired, in the order it did. Each stage that took
// something pushes how to give it back; unwind() gives everything back, last
// taken first, so a failed start releases exactly what it got and a stop
// releases the rest in the same order.
class Acquired {
public:
    // False, and nothing recorded, when the record is full: the caller gives
    // back what it just took itself and fails the start.
    bool push(const char* stage, Release release, void* context);
    // Every release, last pushed first; the record is empty after.
    void unwind();
    size_t count() const { return count_; }
    // The stage that pushed entry `index`, for a log line; nullptr past the end.
    const char* stage(size_t index) const;

private:
    struct Step {
        const char* stage;
        Release release;
        void* context;
    };
    Step steps_[kMaxSteps] = {};
    size_t count_ = 0;
};

// Who can hold a started device, and so keep it from stopping: an open
// handle, a class core's session (a disk registered with block::, a stream,
// a controller in usb::'s table), a request queued on it, a callback it may
// still run. docs/kernel/DRIVER_LIFECYCLE.md#references.
enum class Holder : uint8_t {
    handle,
    session,
    request,
    callback,
};
constexpr size_t kHolderKinds = 4;
// "handle", "session", "request", "callback".
const char* holder_name(Holder holder);

// How many of each hold one device. A device with any is in use: a stop is
// refused until each holder has let go.
class References {
public:
    // False, and nothing counted, past UINT32_MAX holders of one kind.
    bool take(Holder holder);
    // False, and nothing changes, when that kind has no holder to let go:
    // a release with no matching take is the caller's bug, not a count.
    bool drop(Holder holder);
    uint32_t count(Holder holder) const;
    uint64_t total() const;
    bool held() const { return total() != 0; }

private:
    uint32_t counts_[kHolderKinds] = {};
};

// The next start of `driver` fails at stage `stage`, counting from 1; 0
// clears it. One injection at a time, for the self-tests.
void inject_failure(const char* driver, unsigned stage);
// Called by a start at the top of stage `stage` (counting from 1): true when
// that stage must fail now. A hit clears the injection, so it fails once.
bool injected(const char* driver, unsigned stage);

// The next quiesce of `driver` reports that the device did not go quiet,
// once; nullptr clears it. For the self-tests of recover: a device stuck
// like that is listed FAILED and keeps everything it took.
void inject_quiesce_failure(const char* driver);
// Asked by a quiesce once it has read the device back: true when it must
// report failure now. A hit clears the injection.
bool quiesce_injected(const char* driver);

} // namespace lifecycle
