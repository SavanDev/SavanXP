// Host tests for the common asynchronous I/O request contracts
// (include/kernel/io_request.hpp, D4 of docs/roadmaps/open/DRIVERS_ROADMAP.md).

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "kernel/io_request.hpp"

namespace {

int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "io-request-test: FAIL %s\n", what);
        std::exit(1);
    }
}

struct FakeDevice {
    lifecycle::References refs;
    bool started = true;
};

bool take_ref(void* ctx, lifecycle::Holder holder) {
    auto* dev = static_cast<FakeDevice*>(ctx);
    if (!dev->started) {
        return false;
    }
    return dev->refs.take(holder);
}

bool drop_ref(void* ctx, lifecycle::Holder holder) {
    auto* dev = static_cast<FakeDevice*>(ctx);
    return dev->refs.drop(holder);
}

struct CallbackRecord {
    int calls = 0;
    io::Status last_status = io::Status::invalid;
    size_t last_bytes = 0;
    bool callback_held_during_cb = false;
    FakeDevice* dev = nullptr;
    io::Queue* queue = nullptr;
    bool reentrant_cancel = false;
};

void record_complete(io::Request& req, io::Status status, size_t bytes) {
    auto* rec = static_cast<CallbackRecord*>(req.caller_context);
    ++rec->calls;
    rec->last_status = status;
    rec->last_bytes = bytes;
    if (rec->dev != nullptr) {
        // References must still be held while the callback executes.
        rec->callback_held_during_cb =
            rec->dev->refs.count(lifecycle::Holder::request) > 0 &&
            rec->dev->refs.count(lifecycle::Holder::callback) > 0;
    }
    if (rec->reentrant_cancel && rec->queue != nullptr) {
        // Re-entrant cancel/complete during callback must be refused.
        check(!rec->queue->cancel(req), "re-entrant cancel inside callback refused");
        check(!rec->queue->complete(req, io::Status::io_error, 0), "re-entrant complete inside callback refused");
    }
}

void test_normal_completion_and_references() {
    FakeDevice dev;
    io::Queue q;
    q.initialize({&take_ref, &drop_ref, &dev});

    CallbackRecord rec;
    rec.dev = &dev;
    rec.queue = &q;
    rec.reentrant_cancel = true;

    io::Request req = {};
    req.caller_context = &rec;
    req.on_complete = &record_complete;

    check(q.submit(req, 1000), "submit succeeds on started device");
    check(q.in_flight() == 1, "queue has 1 in-flight request");
    check(dev.refs.count(lifecycle::Holder::request) == 1, "Holder::request taken on submit");
    check(dev.refs.count(lifecycle::Holder::callback) == 1, "Holder::callback taken when callback present");
    check(!q.submit(req, 1000), "double submit of active request refused");

    check(q.complete(req, io::Status::ok, 512), "normal completion succeeds");
    check(rec.calls == 1, "callback fired exactly once");
    check(rec.callback_held_during_cb, "device references held during callback");
    check(rec.last_status == io::Status::ok && rec.last_bytes == 512, "status and byte count delivered");
    check(req.done() && !req.active(), "request is completed");
    check(q.empty() && !dev.refs.held(), "references dropped after completion");

    // Late hardware completion must not double-complete or touch references.
    check(!q.complete(req, io::Status::ok, 512), "late completion refused");
    check(!q.cancel(req), "cancel after completion refused");
    check(rec.calls == 1, "callback still fired only once");
    check(q.late_completion_count() == 4, "all 4 late/re-entrant completions counted");

    check(req.reset(), "completed request can be reset for reuse");
}

void test_timeout_and_late_completion() {
    FakeDevice dev;
    io::Queue q;
    q.initialize({&take_ref, &drop_ref, &dev});

    CallbackRecord rec1, rec2;
    io::Request r1 = {}, r2 = {};
    r1.caller_context = &rec1;
    r1.on_complete = &record_complete;
    r2.caller_context = &rec2;
    r2.on_complete = &record_complete;

    check(q.submit(r1, 500), "submit r1 with deadline 500");
    check(q.submit(r2, 1000), "submit r2 with deadline 1000");

    check(q.expire_timeouts(499) == 0, "no timeout before deadline");
    check(q.expire_timeouts(500) == 1, "r1 expires at deadline 500");
    check(rec1.calls == 1 && rec1.last_status == io::Status::timed_out, "r1 timed out once");
    check(q.in_flight() == 1 && dev.refs.count(lifecycle::Holder::request) == 1, "r2 still held");

    // Late hardware completion for r1 must be ignored.
    check(!q.complete(r1, io::Status::ok, 64), "late completion after timeout refused");
    check(rec1.calls == 1, "r1 callback not called twice");

    // Normal completion for r2.
    check(q.complete(r2, io::Status::ok, 128), "r2 completes normally");
    check(rec2.calls == 1 && rec2.last_status == io::Status::ok, "r2 completed ok");
    check(q.empty() && !dev.refs.held(), "all references released");
}

void test_cancel_and_drain_and_removal() {
    FakeDevice dev;
    io::Queue q;
    q.initialize({&take_ref, &drop_ref, &dev});

    CallbackRecord rec1, rec2;
    io::Request r1 = {}, r2 = {}, r3 = {};
    r1.caller_context = &rec1;
    r1.on_complete = &record_complete;
    r2.caller_context = &rec2;
    r2.on_complete = &record_complete;
    // r3 has no callback: must only take Holder::request, not Holder::callback.
    check(q.submit(r1, 0), "submit r1");
    check(q.submit(r2, 0), "submit r2");
    check(q.submit(r3, 0), "submit r3 without callback");
    check(dev.refs.count(lifecycle::Holder::request) == 3, "3 request references");
    check(dev.refs.count(lifecycle::Holder::callback) == 2, "2 callback references");

    // Begin draining: new submissions refused, existing ones still active.
    q.begin_draining();
    io::Request r4 = {};
    check(!q.submit(r4, 0), "submit refused while draining");

    check(q.cancel(r1), "cancel r1 succeeds");
    check(rec1.calls == 1 && rec1.last_status == io::Status::cancelled, "r1 cancelled once");
    check(!q.cancel(r1), "second cancel refused");

    // Surprise removal fails all remaining requests.
    const size_t failed = q.fail_all(io::Status::device_removed);
    check(failed == 2, "fail_all failed remaining 2 requests");
    check(rec2.calls == 1 && rec2.last_status == io::Status::device_removed, "r2 got device_removed");
    check(r3.done() && r3.status == io::Status::device_removed, "r3 got device_removed");
    check(q.empty() && !dev.refs.held(), "zero leaked references after removal");

    // Device stopped: submit refused even after end_draining.
    q.end_draining();
    dev.started = false;
    check(r4.reset() && !q.submit(r4, 0), "submit refused when device is not started");
    check(!dev.refs.held(), "refused submit leaks no reference");
}

void test_timeout_budget() {
    FakeDevice dev;
    io::Queue q;
    q.initialize({&take_ref, &drop_ref, &dev});

    io::Request reqs[5] = {};
    for (auto& r : reqs) {
        check(q.submit(r, 100), "submit request");
    }
    check(q.expire_timeouts(200, 2) == 2, "bounded timeout expiration respects budget=2");
    check(q.in_flight() == 3, "3 remain in flight");
    check(q.expire_timeouts(200, 10) == 3, "second pass expires remaining 3");
    check(q.empty() && !dev.refs.held(), "all drained");
}

} // namespace

int main() {
    test_normal_completion_and_references();
    test_timeout_and_late_completion();
    test_cancel_and_drain_and_removal();
    test_timeout_budget();
    std::printf("io-request-test: %d checks passed\n", g_checks);
    return 0;
}
