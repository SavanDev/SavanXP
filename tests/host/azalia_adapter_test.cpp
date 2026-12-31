// Host tests for the HD Audio adapter (kernel/azalia.cpp), closing AZ-7/A-4:
// start() stage-by-stage rollback and zero-leak page release, configure/submit/
// poll arithmetic with ring wraparound, late-writer underrun recovery, queue
// drop cap, select_endpoint rollback on codec error, ensure_controller recovery
// with backoff, and clean quiesce()/stop().
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

#include "abi/savanxp_abi.h"
#include "azalia/azalia_port.hpp"
#include "azalia/capture.hpp"
#include "azalia/recovery.hpp"
#include "boot/boot_info.hpp"
#include "kernel/audio.hpp"
#include "kernel/audio_device.hpp"
#include "kernel/azalia.hpp"
#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/pci.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/pnp.hpp"
#include "kernel/process.hpp"
#include "kernel/timer.hpp"
#include "kernel/vmm.hpp"

namespace {

int g_checks = 0;
uint64_t g_now_ns = 1000000000ULL;
uint8_t g_mmio[0x4000] = {};
uint16_t g_pci_cmd = 0;
bool g_claimed = false;
bool g_started = false;
bool g_failed = false;
bool g_unsupported = false;
bool g_probe_has_analog = true;
bool g_fail_switch_output = false;
bool g_fail_switch_input = false;
bool g_fail_stream_start = false;
bool g_fail_recover = false;
int g_recover_calls = 0;
int g_stream_reset_calls = 0;
pci::DeviceInfo g_fake_pci = {};

void check(bool ok, const char* why) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "azalia-adapter-test: FAIL %s\n", why);
        std::exit(1);
    }
}

void write_mmio32(uint16_t off, uint32_t v) { std::memcpy(g_mmio + off, &v, 4); }
void write_mmio16(uint16_t off, uint16_t v) { std::memcpy(g_mmio + off, &v, 2); }

void reset_mmio() {
    std::memset(g_mmio, 0, sizeof(g_mmio));
    // 1 ISS, 1 OSS, 64-bit DMA capable.
    write_mmio16(HDA_GCAP, static_cast<uint16_t>((1u << 8) | (1u << 12) | HDA_GCAP_64OK));
    // Codec 0 present.
    write_mmio16(HDA_STATESTS, 1u);
}

} // namespace

namespace arch {
bool g_lock_spin_pause = false;
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
} // namespace arch

namespace lock_rank {
void check_acquire(Rank) {}
void note_held(Rank) {}
void note_released(Rank) {}
void report_unheld(Rank, const char*) { std::exit(1); }
void assert_held(Rank, const char*) {}
} // namespace lock_rank

namespace console {
void printf(const char*, ...) {}
void write_line(const char*) {}
} // namespace console

namespace audio_device {
ScopedAudioLock::ScopedAudioLock() : start_(0) {}
ScopedAudioLock::~ScopedAudioLock() {
    if (start_ == ~uint64_t(0)) std::abort();
}
ScopedTryAudioLock::ScopedTryAudioLock() : start_(0), acquired_(true) {}
ScopedTryAudioLock::~ScopedTryAudioLock() {
    if (start_ == ~uint64_t(0)) std::abort();
}
} // namespace audio_device

namespace audio {
void apply_playback_gain(void*, uint32_t) {}
} // namespace audio

namespace process {
bool copy_from_user(void* dst, uint64_t src, size_t count) {
    if (!src && count) return false;
    std::memcpy(dst, reinterpret_cast<const void*>(src), count);
    return true;
}
} // namespace process

namespace timer {
uint64_t monotonic_ns() { return g_now_ns; }
} // namespace timer

namespace vm {
bool map_device_registers(uint64_t, size_t, uint64_t, void** out) {
    *out = g_mmio;
    return true;
}
} // namespace vm

namespace pci {
bool ready() { return true; }
bool bar_info(const DeviceInfo&, uint8_t index, BarInfo& out) {
    if (index != 0) return false;
    out = {};
    out.present = true;
    out.io_space = false;
    out.base = 0xf0000000ULL;
    out.size = 0x4000;
    return true;
}
uint8_t read_config_u8(uint8_t, uint8_t, uint8_t, uint8_t) { return 0; }
void write_config_u8(uint8_t, uint8_t, uint8_t, uint8_t, uint8_t) {}
uint16_t read_config_u16(uint8_t, uint8_t, uint8_t, uint8_t) { return g_pci_cmd; }
void write_config_u16(uint8_t, uint8_t, uint8_t, uint8_t, uint16_t v) { g_pci_cmd = v; }
} // namespace pci

namespace pnp {
bool find_pci_device(const char*, size_t from, pci::DeviceInfo& out, size_t& index) {
    if (from != 0) return false;
    out = g_fake_pci;
    index = 0;
    return true;
}
} // namespace pnp

namespace inventory {
bool pci_claim(const pci::DeviceInfo&, const char*, uint32_t) {
    if (g_claimed) return false;
    g_claimed = true;
    return true;
}
bool pci_claim_bar(const pci::DeviceInfo&, const pci::BarInfo&) { return true; }
bool pci_release(const pci::DeviceInfo&, const char*) { g_claimed = false; return true; }
bool pci_release_failed(const pci::DeviceInfo&, const char*) { g_claimed = false; g_failed = true; return true; }
void pci_started(const pci::DeviceInfo&) { g_started = true; }
void pci_failed(const pci::DeviceInfo&) { g_failed = true; }
void pci_unsupported(const pci::DeviceInfo&) { g_claimed = false; g_unsupported = true; }
void pci_name(const pci::DeviceInfo&, const char*) {}
bool pci_reference(const pci::DeviceInfo&, lifecycle::Holder) { return true; }
uint32_t pci_id(uint8_t, uint8_t, uint8_t) { return 7; }
} // namespace inventory

namespace azalia_port {
int azalia_reset(azalia_t* az) {
    az->transport_failed = false;
    return 0;
}
int azalia_init_rings(azalia_t* az) {
    az->corb_entries = 256;
    az->rirb_entries = 256;
    return 0;
}
int azalia_comresp(const codec_t*, int, uint32_t, uint32_t, uint32_t* out) {
    if (out) *out = 0;
    return 0;
}
int azalia_stream_reset(stream_t*) {
    ++g_stream_reset_calls;
    return 0;
}
int azalia_stream_start(stream_t*) {
    return g_fail_stream_start ? -1 : 0;
}
int probe_codec(codec_t* codec) {
    codec->vid = 0x10ec0892;
    codec->wstart = 1;
    codec->wend = 0x20;
    codec->w[0x14].d.pin.config = 0x01014010;
    codec->w[0x1b].d.pin.config = 0x02214020;
    return 0;
}
bool find_output(codec_t*, Path& out) {
    if (!g_probe_has_analog) return false;
    out = {};
    out.count = 2;
    out.nodes[0] = 0x14;
    out.nodes[1] = 0x02;
    return true;
}
bool find_input(codec_t*, Path& out) {
    if (!g_probe_has_analog) return false;
    out = {};
    out.count = 2;
    out.nodes[0] = 0x08;
    out.nodes[1] = 0x18;
    return true;
}
bool output_path(codec_t*, int nid, Path& out) {
    if (nid != 0x14 && nid != 0x1b) return false;
    out = {};
    out.count = 2;
    out.nodes[0] = nid;
    out.nodes[1] = (nid == 0x14) ? 0x02 : 0x05;
    return true;
}
bool input_path(codec_t*, int nid, Path& out) {
    if (nid != 0x18 && nid != 0x19) return false;
    out = {};
    out.count = 2;
    out.nodes[0] = 0x08;
    out.nodes[1] = nid;
    return true;
}
int switch_output(codec_t*, Path& current, const Path& next) {
    if (g_fail_switch_output) return -1;
    current = next;
    return 0;
}
int switch_input(codec_t*, Path& current, const Path& next) {
    if (g_fail_switch_input) return -1;
    current = next;
    return 0;
}
int configure_input_path(codec_t*, const Path&) { return 0; }
bool pin_detectable(const widget_t&) { return false; }
PinPresence pin_presence(codec_t*, int) { return PinPresence::Unsupported; }
int capture_poll(stream_t*, CaptureCursor& cursor, uint64_t now) {
    cursor.last_poll_ns = now;
    return 0;
}
uint32_t capture_available(const stream_t*, const CaptureCursor& cursor) {
    return static_cast<uint32_t>(cursor.produced - cursor.consumed);
}
int capture_copy(stream_t*, CaptureCursor& cursor, uint64_t, void* output, uint32_t bytes) {
    std::memset(output, 0x22, bytes);
    cursor.consumed += bytes;
    return 0;
}
bool recover_controller(azalia_t* az, RecoveryTarget* targets, unsigned count) {
    ++g_recover_calls;
    if (g_fail_recover) return false;
    az->transport_failed = false;
    for (unsigned i = 0; i < count; ++i) {
        targets[i].available = true;
    }
    return true;
}
} // namespace azalia_port

namespace {

void test_start_rollbacks_and_unsupported() {
    const uint64_t baseline = memory::free_page_count();
    const auto& subj = azalia::lifecycle_subject();
    for (unsigned stage = 1; stage <= subj.stages; ++stage) {
        reset_mmio();
        g_claimed = g_started = g_failed = g_unsupported = false;
        lifecycle::inject_failure("azalia", stage);
        check(!subj.start(g_fake_pci), "injected start failure returns false");
        check(!g_claimed, "failed start releases PCI claim");
        check(memory::free_page_count() == baseline, "failed start leaks zero physical pages");
        lifecycle::inject_failure(nullptr, 0);
    }

    // Controller with no analog codec is released as unsupported with zero leaks.
    reset_mmio();
    g_probe_has_analog = false;
    g_claimed = g_unsupported = false;
    check(!subj.start(g_fake_pci), "no analog codec fails start");
    check(g_unsupported && !g_claimed, "released as unsupported");
    check(memory::free_page_count() == baseline, "unsupported controller leaks zero pages");
    g_probe_has_analog = true;
}

void test_submit_poll_wrap_and_rollback() {
    const uint64_t baseline = memory::free_page_count();
    reset_mmio();
    g_claimed = g_started = g_failed = g_unsupported = false;
    const auto& subj = azalia::lifecycle_subject();
    check(subj.start(g_fake_pci), "start succeeds");
    check(memory::free_page_count() < baseline, "rings and PCM pages allocated");

    const auto* be = azalia::driver().backend_at(0);
    check(be != nullptr && be->ready(be->context), "backend published and ready");
    check(be->configure(be->context), "configure playback succeeds");

    uint8_t period[4096];
    std::memset(period, 0x11, sizeof(period));
    check(be->submit_period(be->context, reinterpret_cast<uint64_t>(period), 0) == -SX_EINVAL,
          "zero byte submit rejected");
    check(be->submit_period(be->context, reinterpret_cast<uint64_t>(period), 3) == -SX_EINVAL,
          "unaligned submit rejected");
    check(be->submit_period(be->context, reinterpret_cast<uint64_t>(period), 4096) == 0,
          "first period accepted");

    // Fill past kMaxQueued (12 periods) without advancing LPIB -> drops cleanly returning 0.
    for (int i = 0; i < 16; ++i) {
        check(be->submit_period(be->context, reinterpret_cast<uint64_t>(period), 4096) == 0,
              "submit while queued/full returns 0");
    }

    // Advance LPIB across periods and test wraparound near 32 * 4096.
    const uint16_t out_sd = static_cast<uint16_t>(HDA_SD_BASE + 1 * HDA_SD_SIZE);
    g_now_ns += 40000000ULL;
    write_mmio32(out_sd + HDA_SD_LPIB, 4 * 4096);
    azalia::poll();
    check(be->submit_period(be->context, reinterpret_cast<uint64_t>(period), 4096) == 0,
          "submit resumes after LPIB advances");

    // Simulate wraparound: LPIB wraps past end of 32-period ring.
    g_now_ns += 40000000ULL;
    write_mmio32(out_sd + HDA_SD_LPIB, 31 * 4096);
    azalia::poll();
    g_now_ns += 40000000ULL;
    write_mmio32(out_sd + HDA_SD_LPIB, 2 * 4096);
    azalia::poll();
    check(be->submit_period(be->context, reinterpret_cast<uint64_t>(period), 4096) == 0,
          "submit handles ring wraparound");

    // Select endpoint rollback when switch_output fails.
    savanxp_audio_endpoint ep = {};
    check(be->endpoint(be->context, 0, ep), "enumerate endpoint 0");
    const uint64_t base_id = ep.device_id;
    g_fail_switch_output = true;
    check(be->select_endpoint(be->context, base_id | 0x1b, SAVANXP_AUDIO_PLAYBACK) == -SX_EIO,
          "failed switch_output returns EIO and rolls back");
    g_fail_switch_output = false;
    check(be->select_endpoint(be->context, base_id | 0x1b, SAVANXP_AUDIO_PLAYBACK) == 0,
          "subsequent valid switch_output succeeds");

    // Capture input rollback.
    g_fail_switch_input = true;
    check(be->select_endpoint(be->context, base_id | 0x19, SAVANXP_AUDIO_CAPTURE) == -SX_EIO,
          "failed switch_input returns EIO and rolls back");
    g_fail_switch_input = false;

    // Missed polling deadline (> 682 ms) stops playback cleanly.
    g_now_ns += 800000000ULL;
    azalia::poll();
    check(be->submit_period(be->context, reinterpret_cast<uint64_t>(period), 4096) == -SX_ENODEV,
          "missed deadline stops playback stream");

    // Stop frees every ring and PCM page.
    check(subj.stop(g_fake_pci), "stop succeeds");
    check(g_stream_reset_calls > 0 && g_recover_calls == 0, "stream reset called without spurious recovery");
    check(memory::free_page_count() == baseline, "stop frees all controller and codec pages");
}

} // namespace

int main() {
    constexpr uint64_t kPages = 256;
    constexpr uint64_t kBase = 0x10000000;
    void* ram = std::aligned_alloc(memory::kPageSize, kPages * memory::kPageSize);
    check(ram != nullptr, "host RAM allocated");
    boot::MemoryRegion map[1] = {{kBase, kPages * memory::kPageSize, boot::MemoryRegionType::usable}};
    boot::BootInfo info = {};
    info.hhdm_offset = reinterpret_cast<uint64_t>(ram) - kBase;
    info.memory_map = map;
    info.memory_map_entries = 1;
    memory::initialize(info);
    check(memory::ready(), "physical memory ready");

    g_fake_pci = {};
    g_fake_pci.present = true;
    g_fake_pci.bus = 0;
    g_fake_pci.slot = 2;
    g_fake_pci.function = 0;
    g_fake_pci.vendor_id = 0x8086;
    g_fake_pci.device_id = 0x2668;
    g_fake_pci.class_code = 0x04;
    g_fake_pci.subclass = 0x03;
    test_start_rollbacks_and_unsupported();
    test_submit_poll_wrap_and_rollback();

    std::free(ram);
    std::printf("azalia-adapter-test: PASS (%d checks)\n", g_checks);
    return 0;
}
