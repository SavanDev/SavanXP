// Kernel glue for io::Queue and the dma-io boot selftest (include/kernel/io_wait.hpp).

#include "kernel/io_wait.hpp"

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/dma.hpp"
#include "kernel/inventory.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/rtl8139.hpp"
#include "kernel/smp.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"

namespace io {

namespace {

bool pci_take(void* context, lifecycle::Holder holder) {
    const auto* device = static_cast<const pci::DeviceInfo*>(context);
    return device != nullptr && inventory::pci_reference(*device, holder);
}

bool pci_drop(void* context, lifecycle::Holder holder) {
    const auto* device = static_cast<const pci::DeviceInfo*>(context);
    return device != nullptr && inventory::pci_unreference(*device, holder);
}

bool selftest_fail(const char* what) {
    console::printf("dma-io: selftest failed: %s\n", what);
    return false;
}

struct DrainContext {
    Queue* queue = nullptr;
    Request* first = nullptr;
    Request* second = nullptr;
    unsigned step = 0;
    bool late_refused = false;
};

void drain_poll(void* context) {
    auto* drain = static_cast<DrainContext*>(context);
    ++drain->step;
    if (drain->step == 1) {
        (void)drain->queue->complete(*drain->first, Status::ok, 256);
        drain->late_refused = !drain->queue->complete(*drain->first, Status::ok, 256);
    } else if (drain->step == 2) {
        (void)drain->queue->complete(*drain->second, Status::ok, 128);
    }
}

void count_callback(Request& request, Status, size_t) {
    auto* count = static_cast<unsigned*>(request.caller_context);
    if (count != nullptr) {
        ++(*count);
    }
}

bool test_dma_context(const pci::DeviceInfo& device) {
    // Prime any one-time per-bus IOMMU structures (such as VT-d's lazily
    // allocated bus context table) before measuring per-cycle page leaks.
    {
        dma::Context prime;
        if (!prime.initialize(device)) {
            return selftest_fail("prime dma::Context::initialize failed");
        }
        prime.shutdown(true);
    }
    const uint64_t free_pages = memory::free_page_count();
    dma::Context ctx;
    if (!ctx.initialize(device)) {
        return selftest_fail("dma::Context::initialize failed");
    }

    const dma::Constraints c32 = dma::Constraints::dma32();
    dma::Buffer rx = {};
    if (!ctx.allocate(12000, c32, dma::kDeviceWrites, rx)) {
        ctx.shutdown(true);
        return selftest_fail("dma32 allocate failed");
    }
    if (!dma::range_satisfies(rx.device_address, rx.size, c32)) {
        ctx.free(rx);
        ctx.shutdown(true);
        return selftest_fail("dma32 allocation violated constraints");
    }
    ctx.sync(rx, dma::SyncDirection::to_device);
    ctx.sync(rx, dma::SyncDirection::from_device);

    // Access-mask validation: zero and unknown bits must be refused without leaking.
    {
        const size_t before_bad = ctx.active_allocations();
        const uint64_t pages_before_bad = memory::free_page_count();
        dma::Buffer bad = {};
        if (ctx.allocate(4096, c32, 0u, bad) ||
            ctx.allocate(4096, c32, 0x80u, bad) ||
            ctx.active_allocations() != before_bad ||
            memory::free_page_count() != pages_before_bad) {
            ctx.free(rx);
            ctx.shutdown(true);
            return selftest_fail("invalid DMA access flags were not rejected cleanly");
        }
    }

    // Alignment > 4 KiB and non-crossing boundary constraints (exercises both
    // IOVA placement with IOMMU and physical over-allocate + trim without IOMMU).
    {
        const uint64_t pages_before = memory::free_page_count();
        const dma::Constraints c_align64 = dma::Constraints::dma32(65536, 0);
        dma::Buffer b64 = {};
        if (!ctx.allocate(8192, c_align64, dma::kBidirectional, b64) ||
            !dma::range_satisfies(b64.device_address, b64.size, c_align64) ||
            (b64.device_address & 65535ull) != 0) {
            if (b64.valid()) {
                ctx.free(b64);
            }
            ctx.free(rx);
            ctx.shutdown(true);
            return selftest_fail("64 KiB aligned DMA allocation failed or violated alignment");
        }
        ctx.free(b64);
        if (memory::free_page_count() != pages_before) {
            ctx.free(rx);
            ctx.shutdown(true);
            return selftest_fail("64 KiB aligned DMA allocation leaked trimmed pages");
        }

        const dma::Constraints c_bound = dma::Constraints::dma32(16384, 65536);
        dma::Buffer bb = {};
        if (!ctx.allocate(12000, c_bound, dma::kDeviceReads, bb) ||
            !dma::range_satisfies(bb.device_address, bb.size, c_bound)) {
            if (bb.valid()) {
                ctx.free(bb);
            }
            ctx.free(rx);
            ctx.shutdown(true);
            return selftest_fail("16 KiB aligned / 64 KiB bounded DMA allocation failed");
        }
        ctx.free(bb);
        if (memory::free_page_count() != pages_before) {
            ctx.free(rx);
            ctx.shutdown(true);
            return selftest_fail("bounded DMA allocation leaked trimmed pages");
        }

        // Hold multiple tight-boundary buffers simultaneously to force candidate
        // advancement across misaligned and boundary-straddling ranges.
        const dma::Constraints c_tight = dma::Constraints::dma32(4096, 16384);
        dma::Buffer held[8] = {};
        for (size_t i = 0; i < 8; ++i) {
            if (!ctx.allocate(8192, c_tight, dma::kBidirectional, held[i]) ||
                !dma::range_satisfies(held[i].device_address, held[i].size, c_tight)) {
                for (size_t j = 0; j <= i; ++j) {
                    if (held[j].valid()) {
                        ctx.free(held[j]);
                    }
                }
                ctx.free(rx);
                ctx.shutdown(true);
                return selftest_fail("tight-boundary DMA allocation failed or crossed boundary");
            }
        }
        for (size_t i = 0; i < 8; ++i) {
            ctx.free(held[i]);
        }
        if (memory::free_page_count() != pages_before) {
            ctx.free(rx);
            ctx.shutdown(true);
            return selftest_fail("tight-boundary DMA allocations leaked pages");
        }

        // Size exceeding boundary must be refused cleanly.
        const dma::Constraints c_too_small = dma::Constraints::dma32(4096, 8192);
        dma::Buffer nope = {};
        if (ctx.allocate(12288, c_too_small, dma::kDeviceReads, nope) ||
            memory::free_page_count() != pages_before) {
            if (nope.valid()) {
                ctx.free(nope);
            }
            ctx.free(rx);
            ctx.shutdown(true);
            return selftest_fail("oversized boundary DMA allocation was not rejected cleanly");
        }
    }

    // Bounce-mapped stack buffer with multi-segment constraints.
    uint8_t payload[512];
    for (size_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = static_cast<uint8_t>(i & 0xffu);
    }
    dma::Constraints sg = dma::Constraints::dma32(1, 0, 4);
    sg.max_segment_bytes = 256;
    dma::Mapping mapping = {};
    if (!ctx.map_buffer(payload, sizeof(payload), sg, dma::kBidirectional, mapping)) {
        ctx.free(rx);
        ctx.shutdown(true);
        return selftest_fail("dma::map_buffer failed");
    }
    if (mapping.segment_count != 2 || mapping.segments[0].length != 256 || mapping.segments[1].length != 256) {
        ctx.unmap_buffer(mapping);
        ctx.free(rx);
        ctx.shutdown(true);
        return selftest_fail("dma::map_buffer produced unexpected segments");
    }
    // Mutate bounce buffer as if the device wrote to it, then unmap and check sync back.
    if (mapping.bounced && mapping.bounce.cpu_address != nullptr) {
        static_cast<uint8_t*>(mapping.bounce.cpu_address)[0] = 0xA5;
        static_cast<uint8_t*>(mapping.bounce.cpu_address)[511] = 0x5A;
    }
    ctx.unmap_buffer(mapping);
    if (payload[0] != 0xA5 || payload[511] != 0x5A) {
        ctx.free(rx);
        ctx.shutdown(true);
        return selftest_fail("dma::unmap_buffer did not sync device writes back");
    }

    // Mapping failure must leave no leaked allocation.
    const size_t before_fail = ctx.active_allocations();
    dma::Constraints impossible = dma::Constraints::dma32(1, 0, 1);
    impossible.max_segment_bytes = 64;
    dma::Mapping failed_map = {};
    if (ctx.map_buffer(payload, sizeof(payload), impossible, dma::kDeviceReads, failed_map) ||
        ctx.active_allocations() != before_fail) {
        ctx.free(rx);
        ctx.shutdown(true);
        return selftest_fail("failed map_buffer leaked or succeeded unexpectedly");
    }

    ctx.free(rx);
    ctx.shutdown(true);
    if (memory::free_page_count() != free_pages) {
        return selftest_fail("dma::Context leaked pages after shutdown(true)");
    }

    // Failed quiesce: shutdown(false) must retain allocations rather than freeing them.
    dma::Context stuck;
    dma::Buffer retained_buf = {};
    if (!stuck.initialize(device) || !stuck.allocate(4096, c32, dma::kDeviceWrites, retained_buf)) {
        stuck.shutdown(true);
        return selftest_fail("failed-quiesce setup failed");
    }
    const uint64_t pages_while_allocated = memory::free_page_count();
    stuck.shutdown(false);
    if (!stuck.retained() || stuck.active_allocations() != 1 || memory::free_page_count() != pages_while_allocated) {
        stuck.free(retained_buf);
        stuck.shutdown(true);
        return selftest_fail("shutdown(false) did not retain DMA memory");
    }
    // Simulated recovery: now quiescent, free and verify zero leaks.
    stuck.free(retained_buf);
    stuck.shutdown(true);
    if (memory::free_page_count() != free_pages) {
        return selftest_fail("recovered dma::Context leaked pages");
    }
    return true;
}

bool test_io_queue_and_draining_stop(const lifecycle::Subject& subject, const pci::DeviceInfo& device) {
    // Prime any kept register windows before counting pages.
    if (!subject.start(device) || !subject.stop(device)) {
        return selftest_fail("initial start/stop failed");
    }
    const uint64_t free_pages = memory::free_page_count();

    if (!subject.start(device)) {
        return selftest_fail("start for io::Queue test failed");
    }

    Queue queue;
    queue.initialize(pci_device_hooks(device));

    unsigned cb_calls = 0;
    Request r1 = {};
    r1.caller_context = &cb_calls;
    r1.on_complete = &count_callback;
    Request r2 = {};

    if (!queue.submit(r1, 0) || !queue.submit(r2, 0)) {
        (void)queue.fail_all();
        (void)subject.stop(device);
        return selftest_fail("io::Queue::submit failed on started device");
    }

    const lifecycle::References refs = inventory::pci_references(device);
    if (refs.count(lifecycle::Holder::request) != 2 || refs.count(lifecycle::Holder::callback) != 1) {
        (void)queue.fail_all();
        (void)subject.stop(device);
        return selftest_fail("inventory did not record request/callback holders");
    }

    if (lifecycle::request_stop(subject, device) != lifecycle::StopResult::busy) {
        (void)queue.fail_all();
        return selftest_fail("request_stop did not refuse while requests were in flight");
    }

    // Drain in-flight requests through request_stop_wait.
    queue.begin_draining();
    DrainContext drain = {&queue, &r1, &r2, 0, false};
    const lifecycle::StopResult stop_result =
        lifecycle::request_stop_wait(subject, device, 100000000ull, &drain_poll, &drain);
    if (stop_result != lifecycle::StopResult::stopped) {
        (void)queue.fail_all();
        (void)subject.stop(device);
        return selftest_fail("request_stop_wait did not stop after draining");
    }
    if (cb_calls != 1 || !drain.late_refused || !queue.empty() || inventory::pci_references(device).held() ||
        !subject.idle(device) || memory::free_page_count() != free_pages) {
        return selftest_fail("draining stop left callbacks, references or pages behind");
    }

    // Test wait_for_request timeout and removal fail_all.
    if (!subject.start(device)) {
        return selftest_fail("second start for timeout/removal test failed");
    }
    queue.initialize(pci_device_hooks(device));
    Request r3 = {};
    if (!queue.submit(r3, timer::monotonic_ns() + 2000000ull)) {
        (void)subject.stop(device);
        return selftest_fail("submit for timeout test failed");
    }
    const Status wait_status = wait_for_request(queue, r3, 20000000ull);
    if (wait_status != Status::timed_out || !r3.done() || inventory::pci_references(device).held()) {
        (void)queue.fail_all();
        (void)subject.stop(device);
        return selftest_fail("wait_for_request did not time out cleanly");
    }

    Request r4 = {};
    if (!queue.submit(r4, 0) || queue.fail_all(Status::device_removed) != 1 ||
        r4.status != Status::device_removed || inventory::pci_references(device).held()) {
        (void)subject.stop(device);
        return selftest_fail("fail_all did not clean up on removal");
    }

    if (!subject.stop(device) || memory::free_page_count() != free_pages) {
        return selftest_fail("final stop left pages behind");
    }
    return true;
}

} // namespace

DeviceHooks pci_device_hooks(const pci::DeviceInfo& device) {
    return {&pci_take, &pci_drop, const_cast<pci::DeviceInfo*>(&device)};
}

Status wait_for_request(Queue& queue, Request& request, uint64_t timeout_ns,
    void (*poll)(void*), void* poll_context) {
    const uint64_t start_ns = timer::monotonic_ns();
    const uint64_t deadline_ns = timeout_ns != 0 ? start_ns + timeout_ns : 0;

    while (!request.done()) {
        if (poll != nullptr) {
            poll(poll_context);
        }
        const uint64_t now_ns = timer::monotonic_ns();
        (void)queue.expire_timeouts(now_ns);
        if (request.done()) {
            break;
        }
        if (deadline_ns != 0 && now_ns >= deadline_ns) {
            (void)queue.complete(request, Status::timed_out, 0);
            break;
        }
        if (smp::kernel_locked_here()) {
            smp::wait_for_interrupt();
        } else {
            arch::cpu_relax();
        }
    }
    return request.status;
}

void run_boot_selftest() {
    const lifecycle::Subject& subject = rtl8139::lifecycle_subject();
    pci::DeviceInfo device = {};
    if (!subject.find(0, device)) {
        (void)selftest_fail("no rtl8139 device to test with");
        return;
    }
    if (!test_dma_context(device)) {
        return;
    }
    if (!test_io_queue_and_draining_stop(subject, device)) {
        return;
    }
    console::write_line("dma-io: selftest passed");
}

} // namespace io
