// The shared start and stop self-test. See docs/kernel/DRIVER_LIFECYCLE.md.

#include "kernel/lifecycle_selftest.hpp"

#include "abi/savanxp_abi.h"
#include "abi/savanxp_native_abi.h"
#include "arch/cpu.hpp"
#include "kernel/ac97.hpp"
#include "kernel/ahci.hpp"
#include "kernel/ata.hpp"
#include "kernel/azalia.hpp"
#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/nvme.hpp"
#include "kernel/pci.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/rtl8139.hpp"
#include "kernel/smp.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
#include "kernel/usb.hpp"
#include "kernel/virtio_blk.hpp"
#include "kernel/virtio_gpu.hpp"
#include "kernel/virtio_input.hpp"
#include "kernel/virtio_net.hpp"
#include "kernel/virtio_rng.hpp"
#include "kernel/virtio_sound.hpp"

namespace {

// Every driver written to the contracts, by the name the boot option uses.
struct Entry {
    const char* name;
    const lifecycle::Subject& (*subject)();
};

const Entry kSubjects[] = {
    {"rtl8139", &rtl8139::lifecycle_subject},
    {"ac97", &ac97::lifecycle_subject},
    {"virtio-rng", &virtio_rng::lifecycle_subject},
    {"virtio-net", &virtio_net::lifecycle_subject},
    {"virtio-blk", &virtio_blk::lifecycle_subject},
    {"virtio-sound", &virtio_sound::lifecycle_subject},
    {"virtio-input", &virtio_input::lifecycle_subject},
    {"virtio-gpu", &virtio_gpu::lifecycle_subject},
    {"ahci", &ahci::lifecycle_subject},
    {"ata", &ata::lifecycle_subject},
    {"azalia", &azalia::lifecycle_subject},
    {"nvme", &nvme::lifecycle_subject},
    {"uhci", &usb::uhci::lifecycle_subject},
    {"ohci", &usb::ohci::lifecycle_subject},
    {"ehci", &usb::ehci::lifecycle_subject},
    {"xhci", &usb::xhci::lifecycle_subject},
};

constexpr unsigned kCycles = 4;
// The cycle brought up through bring_up(), when the driver has one.
constexpr unsigned kBroughtUpCycle = 2;

bool fail(const lifecycle::Subject& subject, const char* step) {
    console::printf("lifecycle: selftest failed: %s: %s\n", subject.driver, step);
    return false;
}

// Nothing of the device left behind: the pages, the claims, the state.
bool nothing_left(const lifecycle::Subject& subject, const pci::DeviceInfo& device, uint64_t free_pages,
    const char* listed_driver, uint32_t state, uint32_t reason) {
    if (memory::free_page_count() != free_pages) {
        console::printf("lifecycle: %s: %llu free pages, %llu before\n", subject.driver,
            memory::free_page_count(), free_pages);
        return false;
    }
    if (inventory::pci_claim_count(device) != 0) {
        console::printf("lifecycle: %s: %u ranges still claimed\n", subject.driver,
            static_cast<unsigned>(inventory::pci_claim_count(device)));
        return false;
    }
    const char* holder = nullptr;
    uint32_t current_state = 0;
    uint32_t current_reason = 0;
    if (!inventory::pci_holder(device, holder, current_state, current_reason) ||
        strcmp(holder, listed_driver) != 0 || current_state != state || current_reason != reason) {
        console::printf("lifecycle: %s: the device reads as '%s' %u/%u\n", subject.driver,
            holder != nullptr ? holder : "?", static_cast<unsigned>(current_state),
            static_cast<unsigned>(current_reason));
        return false;
    }
    if (!subject.idle(device)) {
        console::printf("lifecycle: %s: the driver still holds state of its own\n", subject.driver);
        return false;
    }
    return true;
}

// A device stuck in a failed stop, brought back by recover. A class core
// holds it while it works; then the driver's own stop finds it will not
// quiesce (injected): it keeps everything, FAILED, the claims and the pages
// still taken, and its holder still holds it. recover is refused on a device
// that is not failed and while the holder holds it; let go, a recover whose
// reset does not quiet the device (injected) keeps everything, and the next
// brings it back started and coming up as far as its class core would take
// it; a stop then leaves nothing behind.
bool run_recover(const lifecycle::Subject& subject, const pci::DeviceInfo& device, uint64_t free_pages) {
    if (lifecycle::request_recover(subject, device) != lifecycle::RecoverResult::not_failed) {
        return fail(subject, "a device that is not failed was recovered");
    }
    if (!subject.start(device)) {
        return fail(subject, "the device did not start");
    }
    if (lifecycle::request_recover(subject, device) != lifecycle::RecoverResult::not_failed) {
        return fail(subject, "a working device was recovered");
    }
    if (!inventory::pci_reference(device, lifecycle::Holder::session)) {
        return fail(subject, "a started device could not be held");
    }
    const size_t claims = inventory::pci_claim_count(device);
    const uint64_t pages = memory::free_page_count();
    lifecycle::inject_quiesce_failure(subject.driver);
    const bool stopped = subject.stop(device);
    lifecycle::inject_quiesce_failure(nullptr);
    if (stopped) {
        return fail(subject, "a stop that did not quiesce went through");
    }
    const char* holder = nullptr;
    uint32_t state = 0;
    uint32_t reason = 0;
    if (!inventory::pci_holder(device, holder, state, reason) || state != SXN_DEVICE_FAILED ||
        inventory::pci_claim_count(device) != claims || memory::free_page_count() != pages ||
        subject.idle(device)) {
        return fail(subject, "a device that did not quiesce gave something back");
    }
    if (lifecycle::request_recover(subject, device) != lifecycle::RecoverResult::busy) {
        return fail(subject, "a held device was recovered");
    }
    if (!inventory::pci_unreference(device, lifecycle::Holder::session)) {
        return fail(subject, "the holder could not let go of a failed device");
    }
    // A device still not quiet after the driver's reset keeps everything.
    lifecycle::inject_quiesce_failure(subject.driver);
    const lifecycle::RecoverResult stuck = lifecycle::request_recover(subject, device);
    lifecycle::inject_quiesce_failure(nullptr);
    if (stuck != lifecycle::RecoverResult::failed ||
        !inventory::pci_holder(device, holder, state, reason) || state != SXN_DEVICE_FAILED ||
        inventory::pci_claim_count(device) != claims || memory::free_page_count() != pages) {
        return fail(subject, "a device still not quiet after its reset gave something back");
    }
    if (lifecycle::request_recover(subject, device) != lifecycle::RecoverResult::recovered) {
        return fail(subject, "the failed device was not recovered");
    }
    if (!inventory::pci_holder(device, holder, state, reason) || state != SXN_DEVICE_STARTED ||
        inventory::pci_claim_count(device) == 0) {
        return fail(subject, "a recovered device is not started");
    }
    // Started is not enough: it must work as it did before it failed.
    if (subject.bring_up != nullptr && !subject.bring_up(device)) {
        return fail(subject, "a recovered device did not come up");
    }
    if (lifecycle::request_stop(subject, device) != lifecycle::StopResult::stopped) {
        return fail(subject, "the recovered device did not stop");
    }
    if (!nothing_left(subject, device, free_pages, "", SXN_DEVICE_UNBOUND, SXN_DEVICE_REASON_NOT_CLAIMED)) {
        return fail(subject, "a recovered device left something behind");
    }
    return true;
}

bool run_device(const lifecycle::Subject& subject, const pci::DeviceInfo& device) {
    // A first start and stop before counting: a driver may map register
    // windows it keeps for the rest of the boot (vm::map_device_registers),
    // and the page tables under them stay. Every later start reuses them, so
    // from here on the free page count must come back exactly.
    if (!subject.start(device)) {
        return fail(subject, "the device did not start");
    }
    if (!subject.stop(device)) {
        return fail(subject, "the device did not stop");
    }
    const uint64_t free_pages = memory::free_page_count();

    // A failure injected at each stage gives back exactly what the stages
    // before took. Stage 1 fails before the claim: the device is as it was.
    for (unsigned stage = 1; stage <= subject.stages; ++stage) {
        lifecycle::inject_failure(subject.driver, stage);
        const bool started = subject.start(device);
        lifecycle::inject_failure(nullptr, 0);
        if (started) {
            return fail(subject, "a start went through an injected failure");
        }
        const bool claimed = stage > 1;
        if (!nothing_left(subject, device, free_pages, claimed ? subject.driver : "", SXN_DEVICE_UNBOUND,
                claimed ? SXN_DEVICE_REASON_START_FAILED : SXN_DEVICE_REASON_NOT_CLAIMED)) {
            console::printf("lifecycle: %s: after a failure injected at stage %u\n", subject.driver, stage);
            return fail(subject, "a failed start left something behind");
        }
    }

    for (unsigned cycle = 0; cycle < kCycles; ++cycle) {
        if (!subject.start(device)) {
            return fail(subject, "the device did not start");
        }
        if (inventory::pci_claim_count(device) == 0) {
            return fail(subject, "a started device claims nothing");
        }
        const uint8_t vector = subject.vector != nullptr ? subject.vector(device) : 0;
        const uint8_t handlers = vector != 0 ? arch::interrupt_handler_count(vector) : 0;
        if (cycle == kBroughtUpCycle && subject.bring_up != nullptr && !subject.bring_up(device)) {
            return fail(subject, "the device did not come up");
        }
        if (cycle == kBroughtUpCycle) {
            // Held, as a class core would hold it: a stop asked for is
            // refused before the driver sees it, and nothing of the device
            // changes. Let go, the same request stops it.
            const size_t claims = inventory::pci_claim_count(device);
            const uint64_t pages = memory::free_page_count();
            if (!inventory::pci_reference(device, lifecycle::Holder::session)) {
                return fail(subject, "a started device could not be held");
            }
            if (lifecycle::request_stop(subject, device) != lifecycle::StopResult::busy) {
                return fail(subject, "a held device was stopped");
            }
            const char* holder = nullptr;
            uint32_t state = 0;
            uint32_t reason = 0;
            if (inventory::pci_claim_count(device) != claims || memory::free_page_count() != pages ||
                !inventory::pci_holder(device, holder, state, reason) || state != SXN_DEVICE_STARTED ||
                subject.idle(device)) {
                return fail(subject, "a refused stop touched the device");
            }
            if (!inventory::pci_unreference(device, lifecycle::Holder::session) ||
                inventory::pci_references(device).held()) {
                return fail(subject, "the holder could not let go");
            }
            if (lifecycle::request_stop(subject, device) != lifecycle::StopResult::stopped) {
                return fail(subject, "the device did not stop once let go");
            }
        } else if (!subject.stop(device)) {
            return fail(subject, "the device did not stop");
        }
        if (vector != 0 && arch::interrupt_handler_count(vector) != static_cast<uint8_t>(handlers - 1)) {
            return fail(subject, "the handler is still on its line");
        }
        if (!nothing_left(subject, device, free_pages, "", SXN_DEVICE_UNBOUND, SXN_DEVICE_REASON_NOT_CLAIMED)) {
            console::printf("lifecycle: %s: after stop %u\n", subject.driver, cycle + 1);
            return fail(subject, "a stop left something behind");
        }
    }
    if (subject.recover != nullptr && !run_recover(subject, device, free_pages)) {
        return false;
    }
    // D5: exercise surprise removal (Subject::remove) without hardware flush,
    // verifying zero leaked pages/claims and idle driver state.
    if (subject.remove != nullptr) {
        if (!subject.start(device)) {
            return fail(subject, "D5 start before remove failed");
        }
        if (!subject.remove(device)) {
            return fail(subject, "D5 surprise remove returned false");
        }
        if (!nothing_left(subject, device, free_pages, "", SXN_DEVICE_UNBOUND, SXN_DEVICE_REASON_NOT_CLAIMED)) {
            return fail(subject, "D5 surprise remove left something behind");
        }
        // Re-start and clean stop so hardware is left quiet for the class core.
        if (!subject.start(device) || !subject.stop(device) ||
            !nothing_left(subject, device, free_pages, "", SXN_DEVICE_UNBOUND, SXN_DEVICE_REASON_NOT_CLAIMED)) {
            return fail(subject, "D5 restart/stop after remove failed");
        }
    }
    // D6: exercise control_device DISABLE -> DISABLE (idempotent) -> ENABLE -> RESTART
    // on non-boot-path PCI devices and verify zero leaked resources afterward.
    const uint32_t cls = inventory::classify_pci(device.class_code, device.subclass, device.prog_if);
    const uint32_t dev_id = inventory::pci_id(device.bus, device.slot, device.function);
    if (dev_id != 0 && cls != SXN_DEVICE_CLASS_STORAGE && cls != SXN_DEVICE_CLASS_DISPLAY &&
        cls != SXN_DEVICE_CLASS_INPUT) {
        if (!subject.start(device)) {
            return fail(subject, "D6 start before disable failed");
        }
        if (lifecycle::control_device(dev_id, SXN_DEVICE_CTL_DISABLE) != 0) {
            return fail(subject, "D6 DISABLE failed");
        }
        if (lifecycle::control_device(dev_id, SXN_DEVICE_CTL_DISABLE) != 0) {
            return fail(subject, "D6 idempotent DISABLE failed");
        }
        if (inventory::pci_available(device, subject.driver)) {
            return fail(subject, "D6 disabled device remained claimable");
        }
        if (lifecycle::control_device(dev_id, SXN_DEVICE_CTL_ENABLE) != 0) {
            return fail(subject, "D6 ENABLE failed");
        }
        if (lifecycle::control_device(dev_id, SXN_DEVICE_CTL_RESTART) != 0) {
            return fail(subject, "D6 RESTART failed");
        }
        if (!subject.stop(device) ||
            !nothing_left(subject, device, free_pages, "", SXN_DEVICE_UNBOUND, SXN_DEVICE_REASON_NOT_CLAIMED)) {
            return fail(subject, "D6 stop after restart left something behind");
        }
    }
    console::printf("lifecycle: %s %x:%x.%u: %u injected failures and %u start/stop cycles%s, nothing left\n",
        subject.driver, static_cast<unsigned>(device.bus), static_cast<unsigned>(device.slot),
        static_cast<unsigned>(device.function), subject.stages, kCycles,
        subject.recover != nullptr ? ", recovered from a failed stop" : "");
    return true;
}

// Every device the driver could take, one at a time; each ends free again,
// so the next one is found the same way.
bool run(const lifecycle::Subject& subject) {
    size_t tested = 0;
    pci::DeviceInfo device = {};
    while (subject.find(tested, device)) {
        if (!run_device(subject, device)) {
            return false;
        }
        ++tested;
    }
    return tested != 0 || fail(subject, "no device to test with");
}

// The names the boot option gave, kept for run_held_selftest().
char g_names[128] = {};
size_t g_names_length = 0;

const lifecycle::Subject* subject_named(const char* name, size_t length) {
    for (const Entry& entry : kSubjects) {
        if (strlen(entry.name) == length && memcmp(entry.name, name, length) == 0) {
            return &entry.subject();
        }
    }
    return nullptr;
}

} // namespace

namespace lifecycle {

StopResult request_stop(const Subject& subject, const pci::DeviceInfo& device) {
    const References references = inventory::pci_references(device);
    if (references.held()) {
        console::printf("lifecycle: %s %x:%x.%u is in use (%u handles, %u sessions, %u requests, %u callbacks); "
                        "stop refused\n",
            subject.driver, static_cast<unsigned>(device.bus), static_cast<unsigned>(device.slot),
            static_cast<unsigned>(device.function), static_cast<unsigned>(references.count(Holder::handle)),
            static_cast<unsigned>(references.count(Holder::session)),
            static_cast<unsigned>(references.count(Holder::request)),
            static_cast<unsigned>(references.count(Holder::callback)));
        return StopResult::busy;
    }
    return subject.stop(device) ? StopResult::stopped : StopResult::failed;
}

StopResult request_stop_wait(const Subject& subject, const pci::DeviceInfo& device, uint64_t timeout_ns,
    void (*poll)(void*), void* poll_context) {
    const uint64_t deadline_ns = timeout_ns != 0 ? timer::monotonic_ns() + timeout_ns : 0;
    for (;;) {
        const References references = inventory::pci_references(device);
        if (!references.held()) {
            return subject.stop(device) ? StopResult::stopped : StopResult::failed;
        }
        // Only queued requests and callbacks can drain on their own; open
        // handles and class sessions must be released by their owners first.
        if (references.count(Holder::handle) != 0 || references.count(Holder::session) != 0) {
            return request_stop(subject, device);
        }
        if (poll != nullptr) {
            poll(poll_context);
        }
        if (!inventory::pci_references(device).held()) {
            return subject.stop(device) ? StopResult::stopped : StopResult::failed;
        }
        if (deadline_ns == 0 || timer::monotonic_ns() >= deadline_ns) {
            return request_stop(subject, device);
        }
        if (smp::kernel_locked_here()) {
            smp::wait_for_interrupt();
        } else {
            arch::cpu_relax();
        }
    }
}

RecoverResult request_recover(const Subject& subject, const pci::DeviceInfo& device) {
    const char* holder = nullptr;
    uint32_t state = 0;
    uint32_t reason = 0;
    const char* why = nullptr;
    RecoverResult result = RecoverResult::recovered;
    if (subject.recover == nullptr) {
        why = "the driver has no recover";
        result = RecoverResult::unsupported;
    } else if (!inventory::pci_holder(device, holder, state, reason) || strcmp(holder, subject.driver) != 0 ||
        state != SXN_DEVICE_FAILED) {
        why = "it is not a failed device of this driver";
        result = RecoverResult::not_failed;
    } else if (inventory::pci_references(device).held()) {
        why = "it is in use";
        result = RecoverResult::busy;
    }
    if (why != nullptr) {
        console::printf("lifecycle: %s %x:%x.%u: recover refused, %s\n", subject.driver,
            static_cast<unsigned>(device.bus), static_cast<unsigned>(device.slot),
            static_cast<unsigned>(device.function), why);
        return result;
    }
    const bool recovered = subject.recover(device);
    console::printf("lifecycle: %s %x:%x.%u: %s\n", subject.driver, static_cast<unsigned>(device.bus),
        static_cast<unsigned>(device.slot), static_cast<unsigned>(device.function),
        recovered ? "recovered" : "recover failed");
    return recovered ? RecoverResult::recovered : RecoverResult::failed;
}

void run_held_selftest() {
    if (g_names_length == 0) {
        return;
    }
    size_t begin = 0;
    while (begin <= g_names_length) {
        size_t end = begin;
        while (end < g_names_length && g_names[end] != ',') {
            ++end;
        }
        const Subject* subject = subject_named(g_names + begin, end - begin);
        if (subject == nullptr) {
            return;
        }
        size_t checked = 0;
        for (size_t index = 0; index < pci::device_count(); ++index) {
            pci::DeviceInfo device = {};
            const char* holder = nullptr;
            uint32_t state = 0;
            uint32_t reason = 0;
            if (!pci::device_info(index, device) || !inventory::pci_holder(device, holder, state, reason) ||
                strcmp(holder, subject->driver) != 0 || state != SXN_DEVICE_STARTED) {
                continue;
            }
            if (!inventory::pci_references(device).held()) {
                (void)fail(*subject, "a started device has no holder");
                return;
            }
            const size_t claims = inventory::pci_claim_count(device);
            if (request_stop(*subject, device) != StopResult::busy) {
                (void)fail(*subject, "a device its class core holds was stopped");
                return;
            }
            if (!inventory::pci_holder(device, holder, state, reason) || state != SXN_DEVICE_STARTED ||
                inventory::pci_claim_count(device) != claims) {
                (void)fail(*subject, "a refused stop touched the device");
                return;
            }
            ++checked;
        }
        if (checked == 0) {
            (void)fail(*subject, "no started device to check");
            return;
        }
        begin = end + 1;
    }
    console::write_line("lifecycle: held selftest passed");
}

void run_boot_selftest(const char* names, size_t length) {
    g_names_length = length < sizeof(g_names) ? length : 0;
    if (g_names_length != 0) {
        memcpy(g_names, names, g_names_length);
    }
    bool passed = length != 0;
    if (!passed) {
        console::write_line("lifecycle: selftest failed: lifecycle-selftest names no driver");
        return;
    }
    size_t begin = 0;
    while (begin <= length && passed) {
        size_t end = begin;
        while (end < length && names[end] != ',') {
            ++end;
        }
        const Subject* subject = subject_named(names + begin, end - begin);
        if (subject == nullptr) {
            char name[32];
            const size_t name_length = end - begin < sizeof(name) - 1 ? end - begin : sizeof(name) - 1;
            memcpy(name, names + begin, name_length);
            name[name_length] = 0;
            console::printf("lifecycle: selftest failed: no driver called '%s' is written to the contracts\n",
                name);
            return;
        }
        passed = run(*subject);
        begin = end + 1;
    }
    if (passed) {
        console::write_line("lifecycle: selftest passed");
    }
}

bool request_remove(const Subject& subject, const pci::DeviceInfo& device) {
    bool ok = true;
    if (subject.remove != nullptr) {
        ok = subject.remove(device);
    }
    inventory::pci_removed(device);
    return ok;
}

const Subject* find_subject(const char* driver) {
    if (driver == nullptr || driver[0] == '\0') {
        return nullptr;
    }
    size_t len = 0;
    while (driver[len] != '\0') {
        ++len;
    }
    return subject_named(driver, len);
}

int control_device(uint32_t instance_id, uint32_t op) {
    if (op == SXN_DEVICE_CTL_RESCAN) {
        // Safe runtime rescan: service pending USB hotplug events without
        // rerunning boot-only pci::initialize() over live state.
        (void)usb::service();
        inventory::changed();
        return 0;
    }
    if (op < SXN_DEVICE_CTL_DISABLE || op > SXN_DEVICE_CTL_EJECT) {
        return sx::negative_error(SX_EINVAL);
    }
    if (op == SXN_DEVICE_CTL_EJECT) {
        // PCI functions in this tree are non-removable; eject is refused cleanly.
        return sx::negative_error(SX_EINVAL);
    }
    pci::DeviceInfo dev = {};
    if (!inventory::pci_device_by_id(instance_id, dev)) {
        return sx::negative_error(SX_ENOENT);
    }
    // Protect boot-path devices (storage controllers, display, input) from disable/restart.
    const uint32_t cls = inventory::classify_pci(dev.class_code, dev.subclass, dev.prog_if);
    if (cls == SXN_DEVICE_CLASS_STORAGE || cls == SXN_DEVICE_CLASS_DISPLAY || cls == SXN_DEVICE_CLASS_INPUT) {
        return sx::negative_error(SX_EBUSY);
    }

    const char* driver = nullptr;
    uint32_t state = 0;
    uint32_t reason = 0;
    if (!inventory::pci_holder(dev, driver, state, reason)) {
        return sx::negative_error(SX_ENOENT);
    }
    const Subject* subj = find_subject(driver);
    if (subj == nullptr) {
        return sx::negative_error(SX_ENOSYS);
    }

    if (op == SXN_DEVICE_CTL_DISABLE) {
        if (state == SXN_DEVICE_DISABLED) {
            return 0;
        }
        char saved_driver[SXN_DEVICE_DRIVER_CAPACITY] = {};
        size_t len = 0;
        while (len + 1 < sizeof(saved_driver) && driver[len] != '\0') {
            saved_driver[len] = driver[len];
            ++len;
        }
        const StopResult sr = request_stop(*subj, dev);
        if (sr == StopResult::busy) {
            return sx::negative_error(SX_EBUSY);
        }
        if (sr == StopResult::failed) {
            return sx::negative_error(SX_EIO);
        }
        inventory::pci_disabled(dev, saved_driver);
        return 0;
    }

    if (op == SXN_DEVICE_CTL_ENABLE) {
        if (state != SXN_DEVICE_DISABLED) {
            return sx::negative_error(SX_EINVAL);
        }
        char saved_driver[SXN_DEVICE_DRIVER_CAPACITY] = {};
        size_t len = 0;
        while (len + 1 < sizeof(saved_driver) && driver[len] != '\0') {
            saved_driver[len] = driver[len];
            ++len;
        }
        if (!inventory::pci_reenable(dev)) {
            return sx::negative_error(SX_EINVAL);
        }
        if (!subj->start(dev)) {
            inventory::pci_disabled(dev, saved_driver);
            return sx::negative_error(SX_EIO);
        }
        if (subj->bring_up != nullptr) {
            (void)subj->bring_up(dev);
        }
        return 0;
    }

    // SXN_DEVICE_CTL_RESTART
    if (state == SXN_DEVICE_FAILED) {
        const RecoverResult rr = request_recover(*subj, dev);
        if (rr == RecoverResult::busy) return sx::negative_error(SX_EBUSY);
        if (rr == RecoverResult::unsupported) return sx::negative_error(SX_ENOSYS);
        if (rr == RecoverResult::recovered) return 0;
        return sx::negative_error(SX_EIO);
    }
    const StopResult sr = request_stop(*subj, dev);
    if (sr == StopResult::busy) {
        return sx::negative_error(SX_EBUSY);
    }
    if (sr == StopResult::failed) {
        return sx::negative_error(SX_EIO);
    }
    if (!subj->start(dev)) {
        return sx::negative_error(SX_EIO);
    }
    if (subj->bring_up != nullptr) {
        (void)subj->bring_up(dev);
    }
    return 0;
}

} // namespace lifecycle
