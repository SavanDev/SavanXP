#pragma once

// Common asynchronous I/O request ownership, submission, completion, timeout
// and cancellation contracts (D4 of docs/roadmaps/open/DRIVERS_ROADMAP.md).
//
// Guarantees:
// - Every submitted request completes strictly once, even under races between
//   normal completion, timeout, cancellation and device removal.
// - Each in-flight request holds lifecycle::Holder::request on its device (and
//   lifecycle::Holder::callback when it has a completion callback) until
//   completion finishes, so a stop sees every active request and callback.
// - Pure C++ with no hardware or kernel-global state, so host tests compile
//   and exercise the exact same state machine as the kernel.

#include <stddef.h>
#include <stdint.h>

#include "kernel/lifecycle.hpp"

namespace io {

enum class Status : uint8_t {
    ok = 0,
    io_error,
    timed_out,
    cancelled,
    device_removed,
    invalid,
    busy,
};

enum class State : uint8_t {
    // Not owned by a queue; safe to reuse or destroy.
    idle = 0,
    // Owned by a queue and awaiting completion, timeout, cancel or removal.
    submitted,
    // Terminal transition claimed by one path; completion callback is running.
    completing,
    // Terminal state; callback has run once and device references are dropped.
    completed,
};

// Optional hooks binding an io::Queue to a device's lifecycle::References
// (inventory::pci_reference / pci_unreference in the kernel, or a direct
// lifecycle::References object in host tests).
struct DeviceHooks {
    bool (*take)(void* context, lifecycle::Holder holder) = nullptr;
    bool (*drop)(void* context, lifecycle::Holder holder) = nullptr;
    void* context = nullptr;
};

struct Request {
    using CompleteFn = void (*)(Request& request, Status status, size_t bytes_transferred);

    // Caller-supplied fields (set before Queue::submit):
    void* payload = nullptr;        // Class-specific payload (block, nic, audio, usb, ...).
    void* caller_context = nullptr; // Submitter context passed back in `on_complete`.
    CompleteFn on_complete = nullptr;

    // Queue-managed fields (read-only to callers while active()):
    uint64_t id = 0;
    uint64_t deadline_ns = 0;
    State state = State::idle;
    Status status = Status::ok;
    size_t bytes_transferred = 0;
    bool callback_held = false;

    bool done() const { return state == State::completed; }
    bool active() const { return state == State::submitted || state == State::completing; }

    // Resets a non-active request back to idle for reuse. False while active().
    bool reset();
};

// Fixed-capacity queue of in-flight requests for one device instance.
class Queue {
public:
    static constexpr size_t kMaxInFlight = 64;

    void initialize(const DeviceHooks& hooks = {});

    // Submits `request` with an optional monotonic deadline (`0` = no timeout).
    // Refuses while draining, when the queue is full, when `request` is
    // already active, or when the device refuses the Holder::request/callback
    // reference (for example because the device is not STARTED).
    bool submit(Request& request, uint64_t deadline_ns = 0);

    // Completes `request` with `status` and `bytes_transferred`.
    // Returns true only for the single path that wins the transition from
    // `submitted`; any racing late completion, timeout or cancel returns false
    // without touching the callback or dropping references a second time.
    bool complete(Request& request, Status status, size_t bytes_transferred = 0);

    // Attempts to cancel an in-flight request. Returns true if cancelled here,
    // false if it already completed, timed out or was not in this queue.
    bool cancel(Request& request);

    // Expires up to `budget` in-flight requests whose deadline_ns != 0 and
    // `now_ns >= deadline_ns`, completing each with Status::timed_out.
    // Returns how many requests were timed out.
    size_t expire_timeouts(uint64_t now_ns, size_t budget = kMaxInFlight);

    // Orderly stop/removal gate: prevents new submissions while allowing
    // already submitted requests to finish draining.
    void begin_draining();
    void end_draining();
    bool draining() const { return draining_; }

    // Surprise removal or fatal fault: fails every remaining in-flight request
    // strictly once with `status` (default Status::device_removed).
    size_t fail_all(Status status = Status::device_removed);

    size_t in_flight() const { return count_; }
    bool empty() const { return count_ == 0; }
    uint64_t completed_count() const { return completed_count_; }
    uint64_t late_completion_count() const { return late_completion_count_; }

private:
    bool find_slot(const Request* request, size_t& index) const;
    void drop_device_references(const Request& request) const;

    DeviceHooks hooks_ = {};
    Request* slots_[kMaxInFlight] = {};
    size_t count_ = 0;
    uint64_t next_id_ = 1;
    uint64_t completed_count_ = 0;
    uint64_t late_completion_count_ = 0;
    bool draining_ = false;
};

const char* status_name(Status status);

} // namespace io
