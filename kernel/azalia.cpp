/*-
 * Copyright (c) 2005 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by TAMURA Kent
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

// SavanXP bus/DMA/audio adapter for the selective OpenBSD port.
#include "kernel/azalia.hpp"
#include "kernel/audio_device.hpp"
#include "azalia/azalia_port.hpp"
#include "azalia/capture.hpp"
#include "azalia/playback.hpp"
#include "azalia/recovery.hpp"
#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/pnp.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/pci.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "kernel/vmm.hpp"

namespace {
using namespace azalia_port;
constexpr uint32_t kPeriod = 4096, kSlots = 32, kBytes = kPeriod * kSlots;
// Deferred storage still has individual nonpreemptible device commands.
// Keep 128 ms ahead of the link and bound catch-up bursts to 256 ms.
constexpr uint32_t kLead = 6 * kPeriod, kMaxQueued = 12 * kPeriod;
constexpr uint16_t kFormat = HDA_SD_FMT_BITS_16_16 | 1;
constexpr uint64_t kBytesPerSecond = 48000 * 4;
// The BSP's tick is only a safety net: a writer polls the stream on every
// write and a capture reader on every read, so the tick reads the controller
// only for a stream nobody has polled for this long. Well inside the 682 ms
// after which an unobserved lap stops the stream.
constexpr uint64_t kTickPollNs = 32000000;
constexpr size_t kMaxControllers = 4, kMaxCodecs = 8, kCodecsPerController = 4;
// One controller, from its start to its stop (docs/kernel/DRIVER_LIFECYCLE.md).
struct Controller {
    pci::DeviceInfo pci = {};
    volatile uint8_t* mmio = nullptr;
    azalia_t az;
    memory::PageAllocation rings = {};
    uint16_t capability = 0, bdf = 0, codec_mask = 0;
    unsigned outputs = 0, inputs = 0, tags = 1, codecs = 0;
    bool needs_recovery = false, recovering = false;
    uint64_t retry_ns = 0;
    // The slot is taken: started, or failed with what it took kept.
    bool in_use = false, started = false;
    // Set while a failed start unwinds: the function is then given back as a
    // failed start (or as unsupported, with no analog codec), not as a stop.
    bool start_failing = false, unsupported = false;
    lifecycle::Acquired acquired;
};
bool ensure_controller(Controller&);
uint32_t mmio_read(void* p, uint16_t offset, unsigned width) {
    const auto* c = static_cast<Controller*>(p);
    if (width == 1) return *reinterpret_cast<volatile uint8_t*>(c->mmio+offset);
    if (width == 2) return *reinterpret_cast<volatile uint16_t*>(c->mmio+offset);
    return *reinterpret_cast<volatile uint32_t*>(c->mmio+offset);
}
void mmio_write(void* p, uint16_t offset, uint32_t value, unsigned width) {
    auto* c = static_cast<Controller*>(p);
    if (width == 1) *reinterpret_cast<volatile uint8_t*>(c->mmio+offset) = value;
    else if (width == 2) *reinterpret_cast<volatile uint16_t*>(c->mmio+offset) = value;
    else *reinterpret_cast<volatile uint32_t*>(c->mmio+offset) = value;
}
void delay_us(void*, unsigned us) {
    const uint64_t start = timer::monotonic_ns(), duration = static_cast<uint64_t>(us) * 1000;
    while (timer::monotonic_ns() - start < duration) asm volatile("pause");
}

bool stop_commands(Controller& c) {
    mmio_write(&c,HDA_CORBCTL,0,1); mmio_write(&c,HDA_RIRBCTL,0,1);
    for (unsigned i = 0; i < 5000; ++i) {
        if (!(mmio_read(&c,HDA_CORBCTL,1)&HDA_CORBCTL_CORBRUN) &&
            !(mmio_read(&c,HDA_RIRBCTL,1)&HDA_RIRBCTL_RIRBDMAEN)) return true;
        delay_us(&c,10);
    }
    console::write_line("azalia: command DMA stop timed out; buffers retained");
    return false;
}
struct Device {
    // Published by a started controller; free slots are reused by the next.
    bool in_use = false;
    Controller* ctrl = nullptr;
    codec_t codec;
    Path playback_path, input_route;
    stream_t stream = {}, record_stream = {};
    CaptureCursor record_cursor;
    memory::PageAllocation pcm = {}, record_pcm = {};
    bool online = false, prepared = false, playback_supported = false;
    bool playback_dma_stopped = true;
    int desired_output = 0, desired_input = 0;
    bool capture_supported = false, capture_prepared = false, capture_fault = false, capture_dma_stopped = true;
    uint64_t played = 0, written = 0, last_poll_ns = 0;
    uint32_t last_position = 0, dropped = 0, underruns = 0;
    uint8_t scratch[kPeriod];
    uint64_t device_id = 0, next_presence_ns = 0;
    char device_name[48] = {};
    audio::Backend adapter = {};

    bool stop_dma() {
        if (!ctrl->mmio) return false;
        mmio_write(ctrl, stream.regbase + HDA_SD_CTL,
                   mmio_read(ctrl, stream.regbase + HDA_SD_CTL, 2) & ~HDA_SD_CTL_RUN, 2);
        playback_dma_stopped = !azalia_stream_reset(&stream);
        prepared = false;
        if (!playback_dma_stopped) ctrl->needs_recovery = true;
        return playback_dma_stopped;
    }
    bool ready() { return ensure_controller(*ctrl) && online && playback_supported && playback_path.count; }
    bool get_info(savanxp_audio_info& info) {
        if (!ensure_controller(*ctrl) || !online) return false;
        info = {48000, 2, 16, 4, kPeriod, kLead, SAVANXP_AUDIO_BACKEND_HDA, 0};
        return true;
    }
    bool configure() {
        if (!ready()) return false;
        if (prepared) return true;
        if (!playback_dma_stopped && !stop_dma()) return false;
        memset(pcm.virtual_address, 0, (1 + kSlots) * memory::kPageSize);
        played = 0; written = kLead; last_position = 0;
        dropped = 0; underruns = 0;
        playback_dma_stopped = false;
        if (azalia_stream_start(&stream)) {
            stop_dma(); return false;
        }
        if (mmio_read(ctrl,stream.regbase+HDA_SD_FIFOS,2)+1+kPeriod > kLead) {
            stop_dma();
            console::write_line("azalia: output FIFO exceeds supported playback lead");
            return false;
        }
        last_poll_ns = timer::monotonic_ns();
        prepared = true;
        return true;
    }
    int submit(uint64_t user_buffer, uint32_t byte_count) {
        if (!online || !prepared) return -SX_ENODEV;
        if (!byte_count || byte_count > kPeriod || byte_count % 4) return -SX_EINVAL;
        if (!process::copy_from_user(scratch, user_buffer, byte_count)) return -SX_EINVAL;
        audio::apply_playback_gain(scratch, byte_count);
        poll();
        if (!prepared) return -SX_EIO;
        // Preserve queued PCM while it is beyond the hardware FIFO and one
        // period of software guard. Recover only a genuinely unsafe cursor.
        // Never wait in a syscall: the ABI's existing audio backends discard when full.
        const uint32_t fifo_bytes = mmio_read(ctrl,stream.regbase+HDA_SD_FIFOS,2)+1;
        const uint64_t safe = playback_write_position(played,written,fifo_bytes,kPeriod);
        if (safe != written) {
            if (!underruns)
                console::printf("azalia: late writer at=%llu queued=%lld fifo=%u bytes\n",
                    static_cast<unsigned long long>(played),static_cast<long long>(written)-static_cast<long long>(played),fifo_bytes);
            written = safe;
            ++underruns;
        }
        if (written + byte_count > played + kMaxQueued) { ++dropped; return 0; }
        const uint32_t offset = written % kBytes;
        const uint32_t first = byte_count < kBytes - offset ? byte_count : kBytes - offset;
        auto* pcm = static_cast<uint8_t*>(stream.buffer.addr);
        memcpy(pcm + offset, scratch, first);
        if (first < byte_count) memcpy(pcm, scratch + first, byte_count - first);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        written += byte_count;
        return 0;
    }
    bool stop() {
        if (!prepared && playback_dma_stopped) return true;
        const bool stopped = stop_dma();
        console::printf("azalia: stop played=%llu written=%llu drops=%u underruns=%u\n",
            static_cast<unsigned long long>(played), static_cast<unsigned long long>(written),
            dropped, underruns);
        if (!stopped) return false;
        // A stopped DMA direction can release ownership even if a broken
        // command transport needs recovery before the next configure.
        if (!ctrl->az.transport_failed)
            (void)azalia_comresp(&codec, stream.converter, CORB_SET_CONVERTER_STREAM_CHANNEL, 0, nullptr);
        return true;
    }
    bool stop_record_dma(bool fault) {
        if (!ctrl->mmio || !capture_supported) return true;
        const int reg = record_stream.regbase;
        mmio_write(ctrl,reg+HDA_SD_CTL,mmio_read(ctrl,reg+HDA_SD_CTL,2)&~HDA_SD_CTL_RUN,2);
        capture_dma_stopped = !azalia_stream_reset(&record_stream) &&
            !(mmio_read(ctrl,reg+HDA_SD_CTL,2)&HDA_SD_CTL_RUN);
        capture_prepared = false;
        capture_fault = fault || !capture_dma_stopped;
        if (!capture_dma_stopped) ctrl->needs_recovery = true;
        return capture_dma_stopped;
    }
    bool capture_ready() { return ensure_controller(*ctrl) && online && capture_supported && input_route.count; }
    bool capture_stop() {
        if (!capture_supported) return true;
        if (!stop_record_dma(false)) return false;
        if (!ctrl->az.transport_failed) {
            (void)azalia_comresp(&codec,record_stream.converter,CORB_SET_CONVERTER_STREAM_CHANNEL,0,nullptr);
            if (input_route.count)
                (void)azalia_comresp(&codec,input_route.nodes[input_route.count-1],CORB_SET_PIN_WIDGET_CONTROL,0,nullptr);
        }
        return true;
    }
    bool capture_configure() {
        if (!capture_ready()) return false;
        if (capture_prepared) return true;
        if (!capture_dma_stopped && !stop_record_dma(false)) return false;
        if (!record_pcm.virtual_address && !memory::allocate_contiguous_pages(1+kSlots,record_pcm)) return false;
        if (!(ctrl->capability & HDA_GCAP_64OK) &&
            record_pcm.physical_address+(1+kSlots)*memory::kPageSize > 0x100000000ull) return false;
        record_stream.bdlist = {record_pcm.virtual_address,record_pcm.physical_address};
        record_stream.buffer = {static_cast<uint8_t*>(record_pcm.virtual_address)+memory::kPageSize,
            record_pcm.physical_address+memory::kPageSize};
        record_stream.converter = input_route.nodes[0];
        memset(record_pcm.virtual_address,0,(1+kSlots)*memory::kPageSize);
        capture_dma_stopped = false;
        if (configure_input_path(&codec,input_route) || azalia_stream_start(&record_stream)) {
            capture_stop(); return false;
        }
        record_cursor = {};
        record_cursor.last_poll_ns = timer::monotonic_ns();
        capture_prepared = true; capture_dma_stopped = false; capture_fault = false;
        return true;
    }
    int capture_available() {
        if (capture_fault) return -SX_EIO;
        if (!capture_prepared) return 0;
        const int error = capture_poll(&record_stream,record_cursor,timer::monotonic_ns());
        if (error) { (void)stop_record_dma(true); return -SX_EIO; }
        return static_cast<int>(azalia_port::capture_available(&record_stream,record_cursor));
    }
    int capture_read(void* buffer, uint32_t bytes) {
        if (!buffer || !bytes || bytes > kPeriod || bytes%4) return -SX_EINVAL;
        const uint64_t deadline = timer::monotonic_ns()+250000000;
        // Preserve legacy blocking device reads. The native nonblocking ioctl
        // checks capture_available first, so the mixer never enters this wait.
        for (;;) {
            const int available = capture_available();
            if (available < 0) return available;
            if (static_cast<uint32_t>(available) >= bytes) break;
            if (!capture_prepared || timer::monotonic_ns() >= deadline) return -SX_EIO;
            poll(); delay_us(nullptr,100);
        }
        const int error = capture_copy(&record_stream,record_cursor,timer::monotonic_ns(),buffer,bytes);
        return error ? -error : 0;
    }
    int select_input(uint64_t id) {
        if (!capture_supported) return -SX_ENODEV;
        Path candidate;
        if (!input_path(&codec,id&0xff,candidate)) return -SX_ENOENT;
        const Path previous = input_route;
        const bool running = capture_prepared;
        capture_stop();
        if (!capture_dma_stopped) return -SX_EIO;
        const int changed = switch_input(&codec,input_route,candidate);
        if (input_route.count) record_stream.converter = input_route.nodes[0];
        if (!changed && (!running || capture_configure())) { desired_input = id&0xff; return 0; }
        capture_stop();
        if (!changed && previous.count) {
            (void)switch_input(&codec,input_route,previous);
            if (input_route.count) record_stream.converter = input_route.nodes[0];
        }
        if (running && input_route.count && !capture_configure()) input_route = {};
        return -SX_EIO;
    }

    bool endpoint(uint32_t index, savanxp_audio_endpoint& info) {
        (void)ensure_controller(*ctrl);
        const bool available = online && !ctrl->needs_recovery && !ctrl->az.transport_failed;
        const uint64_t now = timer::monotonic_ns();
        if (available && now >= next_presence_ns) {
            next_presence_ns = now + 250000000;
            for (int nid = codec.wstart; nid < codec.wend; ++nid) {
                Path route;
                if ((playback_supported && output_path(&codec,nid,route)) ||
                    (capture_supported && input_path(&codec,nid,route)))
                    codec.w[nid].d.pin.presence = pin_presence(&codec,nid);
            }
        }
        for (int nid = codec.wstart; nid < codec.wend; ++nid) {
            Path path;
            const bool output = playback_supported && output_path(&codec,nid,path);
            if (!output && (!capture_supported || !input_path(&codec,nid,path))) continue;
            if (index--) continue;
            const auto& pin = codec.w[nid];
            info = {};
            info.id = device_id | static_cast<unsigned>(nid);
            info.device_id = device_id;
            info.backend = SAVANXP_AUDIO_BACKEND_HDA;
            info.flags = (output ? SAVANXP_AUDIO_PLAYBACK : SAVANXP_AUDIO_CAPTURE);
            if (available) info.flags |= SAVANXP_AUDIO_AVAILABLE;
            if (available && ((output && playback_path.count && playback_path.nodes[0] == nid) ||
                (!output && input_route.count && input_route.nodes[input_route.count-1] == nid)))
                info.flags |= SAVANXP_AUDIO_SELECTED;
            if (CORB_CD_PORT(pin.d.pin.config) == CORB_CD_JACK) info.flags |= SAVANXP_AUDIO_JACK;
            if (pin.d.pin.device == CORB_CD_HEADPHONE) info.flags |= SAVANXP_AUDIO_HEADPHONES;
            if (pin_detectable(pin)) info.flags |= SAVANXP_AUDIO_PRESENCE_CAPABLE;
            if (pin.d.pin.presence == PinPresence::Present || pin.d.pin.presence == PinPresence::Absent)
                info.flags |= SAVANXP_AUDIO_PRESENCE_VALID;
            if (pin.d.pin.presence == PinPresence::Present) info.flags |= SAVANXP_AUDIO_CONNECTED;
            const unsigned location = CORB_CD_LOC_GEO(pin.d.pin.config);
            const char* position = location == CORB_CD_FRONT ? "Front " : location == CORB_CD_REAR ? "Rear " : "";
            const char* name = pin.d.pin.device == CORB_CD_HEADPHONE ? "headphones" :
                pin.d.pin.device == CORB_CD_SPEAKER ? "speakers" : pin.d.pin.device == CORB_CD_MICIN ? "microphone" :
                pin.d.pin.device == CORB_CD_LINEIN ? "line-in" : output ? "line-out" : "auxiliary input";
            strcpy(info.name, position);
            strcpy(info.name + strlen(info.name), name);
            strcpy(info.device_name, device_name);
            return true;
        }
        return false;
    }
    int select_endpoint(uint64_t id, uint32_t direction) {
        if (!ensure_controller(*ctrl) || !online) return -SX_ENODEV;
        if ((id & ~uint64_t{0xff}) != device_id) return -SX_ENOENT;
        if (direction == SAVANXP_AUDIO_CAPTURE) return select_input(id);
        if (direction != SAVANXP_AUDIO_PLAYBACK) return -SX_EINVAL;
        if (!playback_supported) return -SX_ENODEV;
        Path candidate;
        if (!output_path(&codec, id & 0xff, candidate)) return -SX_ENOENT;
        const Path previous = playback_path;
        const bool running = prepared;
        if (!stop()) return -SX_EIO;
        const int changed = switch_output(&codec, playback_path, candidate);
        if (playback_path.count) stream.converter = playback_path.nodes[playback_path.count - 1];
        if (!changed && (!running || configure())) { desired_output = id&0xff; return 0; }
        // Route setup or restarting DMA failed. Restore the old route and resume
        // it if possible; never report the requested connector as effective.
        stop();
        if (!changed && previous.count) {
            (void)switch_output(&codec, playback_path, previous);
            if (playback_path.count) stream.converter = playback_path.nodes[playback_path.count - 1];
        }
        if (running && playback_path.count && !configure()) playback_path = {};
        return -SX_EIO;
    }
    void poll() {
        if (capture_prepared) (void)capture_available();
        if (!prepared) return;
        const uint64_t now = timer::monotonic_ns();
        if (now - last_poll_ns >= static_cast<uint64_t>(kBytes) * 1000000000 / kBytesPerSecond) {
            // LPIB alone cannot count complete unobserved laps. Fail instead of
            // silently treating a stale cursor as a valid playback position.
            stop_dma();
            console::write_line("azalia: DMA polling deadline missed; stream stopped");
            return;
        }
        last_poll_ns = now;
        const uint32_t position = mmio_read(ctrl, stream.regbase + HDA_SD_LPIB, 4);
        if (position >= kBytes) { stop_dma(); return; }
        const uint32_t delta = (position + kBytes - last_position) % kBytes;
        // Clear only complete periods behind the hardware. Neither the current
        // DMA period nor future queued samples are modified by this poll.
        const uint64_t old_period = played / kPeriod;
        played += delta;
        auto* pcm = static_cast<uint8_t*>(stream.buffer.addr);
        for (uint64_t period = old_period; period < played / kPeriod; ++period)
            memset(pcm + (period % kSlots) * kPeriod, 0, kPeriod);
        last_position = position;
        const uint8_t status = mmio_read(ctrl, stream.regbase + HDA_SD_STS, 1);
        if (status & (HDA_SD_STS_DESE | HDA_SD_STS_FIFOE)) {
            stop_dma();
            console::printf("azalia: stream DMA error status=0x%x\n", status);
        }
    }

    // The tick's safety net. Comparing two clocks in memory costs nothing;
    // only a stream left unpolled for kTickPollNs reaches the registers.
    void tick(uint64_t now) {
        const bool playback_stale = prepared && now - last_poll_ns >= kTickPollNs;
        const bool capture_stale = capture_prepared && now - record_cursor.last_poll_ns >= kTickPollNs;
        if (playback_stale || capture_stale) poll();
    }

    void setup_adapter() {
        adapter = {
            .ready = [](void* p) { return static_cast<Device*>(p)->ready(); },
            .get_info = [](void* p, savanxp_audio_info& i) { return static_cast<Device*>(p)->get_info(i); },
            .configure = [](void* p) { return static_cast<Device*>(p)->configure(); },
            .submit_period = [](void* p, uint64_t u, uint32_t n) { return static_cast<Device*>(p)->submit(u,n); },
            .stop = [](void* p) { static_cast<Device*>(p)->stop(); },
            .capture_ready = [](void* p) { return static_cast<Device*>(p)->capture_ready(); },
            .capture_configure = [](void* p) { return static_cast<Device*>(p)->capture_configure(); },
            .capture_read_period = [](void* p, void* b, uint32_t n) { return static_cast<Device*>(p)->capture_read(b,n); },
            .capture_stop = [](void* p) { static_cast<Device*>(p)->capture_stop(); },
            .endpoint = [](void* p, uint32_t n, savanxp_audio_endpoint& i) { return static_cast<Device*>(p)->endpoint(n,i); },
            .select_endpoint = [](void* p, uint64_t id, uint32_t dir) { return static_cast<Device*>(p)->select_endpoint(id,dir); },
            .capture_available = [](void* p) { return static_cast<Device*>(p)->capture_available(); },
            .context = this,
            .stop_checked = [](void* p) { return static_cast<Device*>(p)->stop(); },
            .capture_stop_checked = [](void* p) { return static_cast<Device*>(p)->capture_stop(); },
            .pci_id = [](void* p) {
                const auto* dev = static_cast<Device*>(p);
                return (dev->ctrl && dev->ctrl->started)
                    ? inventory::pci_id(dev->ctrl->pci.bus, dev->ctrl->pci.slot, dev->ctrl->pci.function)
                    : 0u;
            },
        };
    }
};
Controller g_controllers[kMaxControllers];
Device g_devices[kMaxCodecs];
bool g_probed = false;

bool ensure_controller(Controller& c) {
    if (!c.needs_recovery && !c.az.transport_failed) return true;
    const uint64_t now = timer::monotonic_ns();
    if (c.recovering || now < c.retry_ns) return false;
    c.recovering = true; c.retry_ns = now+1000000000ull;
    RecoveryTarget targets[kCodecsPerController] = {};
    Device* devices[kCodecsPerController] = {};
    unsigned count = 0;
    for (Device& d : g_devices) {
        if (!d.in_use || d.ctrl != &c) continue;
        d.online = d.prepared = d.capture_prepared = false;
        d.capture_fault = true;
        devices[count] = &d;
        targets[count++] = {&d.codec,&d.playback_path,&d.input_route,d.desired_output,d.desired_input,
            d.playback_supported,d.capture_supported};
    }
    const bool restored = recover_controller(&c.az,targets,count);
    c.needs_recovery = !restored;
    for (unsigned i = 0; i < count; ++i) {
        Device& d = *devices[i];
        if (restored) {
            d.playback_dma_stopped = d.capture_dma_stopped = true;
            d.online = targets[i].available;
            if (d.playback_path.count) d.stream.converter = d.playback_path.nodes[d.playback_path.count-1];
            if (d.input_route.count) d.record_stream.converter = d.input_route.nodes[0];
        }
        d.next_presence_ns = 0;
    }
    c.recovering = false;
    console::printf("azalia: controller %x recovery %s; capture must reopen\n",c.bdf,restored ? "completed" : "failed");
    return restored;
}

/* ---- start and stop (docs/kernel/DRIVER_LIFECYCLE.md) ---------------------
 *
 * Each controller is an instance: start() takes it in stages, each pushing
 * onto the controller's own record how to give back what it took; a failed
 * stage quiesces the controller and unwinds exactly that, and stop() unwinds
 * the rest once quiesce() has proved every DMA engine halted. Its codecs are
 * published to audio:: in device slots that a stop frees. audio:: cannot
 * take a backend back yet, so only the self-test, which runs before audio::
 * probes, ever stops a controller. */

constexpr char kDriverName[] = "azalia";
// claim, registers, controller, rings, codecs.
constexpr unsigned kStartStages = 5;
constexpr uint8_t kPciCommandOffset = 4;
constexpr uint16_t kPciCommandMemory = 1u << 1, kPciCommandBusMaster = 1u << 2;
constexpr uint16_t kStreamControlActive = HDA_SD_CTL_RUN|HDA_SD_CTL_IOCE|HDA_SD_CTL_FEIE|HDA_SD_CTL_DEIE;


bool any_device() {
    for (const Device& d : g_devices) if (d.in_use) return true;
    return false;
}

Controller* controller_of(const pci::DeviceInfo& dev) {
    for (Controller& c : g_controllers)
        if (c.in_use && c.pci.bus == dev.bus && c.pci.slot == dev.slot && c.pci.function == dev.function) return &c;
    return nullptr;
}

uint16_t pci_command(const pci::DeviceInfo& dev) {
    return pci::read_config_u16(dev.bus,dev.slot,dev.function,kPciCommandOffset);
}
void set_pci_command(const pci::DeviceInfo& dev, uint16_t set, uint16_t clear) {
    pci::write_config_u16(dev.bus,dev.slot,dev.function,kPciCommandOffset,
        static_cast<uint16_t>((pci_command(dev)|set)&~clear));
}

// A device slot made blank for the codec at `address`. Field by field: a
// codec-sized stack temporary exceeds the physical machine's kernel stack.
void reset_device(Device& d, Controller& c, unsigned address) {
    for (auto& w : d.codec.w) w = {};
    d.codec.audiofunc = -1; d.codec.wstart = d.codec.wend = 0;
    d.codec.vid = d.codec.qrks = 0; d.codec.az = &c.az; d.codec.address = static_cast<int>(address);
    d.ctrl = nullptr; d.playback_path = {}; d.input_route = {};
    d.stream = {}; d.record_stream = {}; d.record_cursor = {};
    d.pcm = {}; d.record_pcm = {};
    d.online = d.prepared = d.playback_supported = false; d.playback_dma_stopped = true;
    d.desired_output = d.desired_input = 0;
    d.capture_supported = d.capture_prepared = d.capture_fault = false; d.capture_dma_stopped = true;
    d.played = d.written = d.last_poll_ns = 0;
    d.last_position = d.dropped = d.underruns = 0;
    d.device_id = d.next_presence_ns = 0; d.device_name[0] = 0; d.adapter = {};
}

void release_function(void* p) {
    Controller& c = *static_cast<Controller*>(p);
    if (c.unsupported) inventory::pci_unsupported(c.pci);
    else if (c.start_failing) (void)inventory::pci_release_failed(c.pci,kDriverName);
    else (void)inventory::pci_release(c.pci,kDriverName);
    // The register window stays mapped for the next start
    // (vm::map_device_registers).
    c.mmio = nullptr;
}

// The command rings are already stopped (quiesce): their pages go.
void release_rings(void* p) {
    Controller& c = *static_cast<Controller*>(p);
    if (c.rings.physical_address) (void)memory::free_allocation(c.rings);
    c.rings = {}; c.az.corb_dma = {}; c.az.rirb_dma = {};
}

// Every stream is already stopped (quiesce): the codecs' PCM and descriptor
// pages go, capture's included, and their device slots are freed.
void release_codecs(void* p) {
    Controller& c = *static_cast<Controller*>(p);
    for (Device& d : g_devices) {
        if (!d.in_use || d.ctrl != &c) continue;
        if (d.pcm.physical_address) (void)memory::free_allocation(d.pcm);
        if (d.record_pcm.physical_address) (void)memory::free_allocation(d.record_pcm);
        d.pcm = {}; d.record_pcm = {}; d.adapter = {};
        d.online = d.prepared = d.capture_prepared = false;
        d.in_use = false; d.ctrl = nullptr;
    }
    c.codecs = c.outputs = c.inputs = 0; c.tags = 1;
}

bool stage_failed(unsigned stage, const char* name) {
    if (!lifecycle::injected(kDriverName,stage)) return false;
    console::printf("azalia: start stage %u (%s) failed by injection\n",stage,name);
    return true;
}

// Every stream descriptor halted with its interrupts off, the command rings
// stopped, the controller's interrupts and position buffer off, bus mastering
// off, and all of it read back: true only when the controller can neither
// interrupt nor reach memory.
bool quiesce(Controller& c) {
    bool quiet = true;
    if (c.mmio) {
        for (Device& d : g_devices) {
            if (!d.in_use || d.ctrl != &c) continue;
            // Streams first through their own stop, which also takes the
            // converter off the stream, then every descriptor below.
            if (d.prepared || !d.playback_dma_stopped) (void)d.stop();
            if (d.capture_prepared || !d.capture_dma_stopped) (void)d.capture_stop();
            d.online = false;
        }
        const unsigned streams = HDA_GCAP_ISS(c.capability)+HDA_GCAP_OSS(c.capability)+HDA_GCAP_BSS(c.capability);
        for (unsigned n = 0; n < streams; ++n) {
            const uint16_t reg = static_cast<uint16_t>(HDA_SD_BASE+n*HDA_SD_SIZE+HDA_SD_CTL);
            mmio_write(&c,reg,mmio_read(&c,reg,2)&~kStreamControlActive,2);
            bool halted = false;
            for (unsigned i = 0; i < 5000 && !halted; ++i) {
                halted = !(mmio_read(&c,reg,2)&kStreamControlActive);
                if (!halted) delay_us(&c,10);
            }
            quiet = quiet && halted;
        }
        quiet = stop_commands(c) && quiet;
        mmio_write(&c,HDA_INTCTL,0,4);
        mmio_write(&c,HDA_DPLBASE,0,4);
        quiet = quiet && mmio_read(&c,HDA_INTCTL,4) == 0 && !(mmio_read(&c,HDA_DPLBASE,4)&HDA_DPLBASE_ENABLE);
    }
    set_pci_command(c.pci,0,kPciCommandBusMaster);
    if (!quiet) return false;
    for (Device& d : g_devices)
        if (d.in_use && d.ctrl == &c) { d.playback_dma_stopped = d.capture_dma_stopped = true; d.prepared = d.capture_prepared = false; }
    return !(pci_command(c.pci)&kPciCommandBusMaster) && !lifecycle::quiesce_injected(kDriverName);
}

// Every codec on the controller with an analog path, each in a free device
// slot with its PCM pages, up to four per controller and eight in all.
void publish_codecs(Controller& c) {
    const pci::DeviceInfo& dev = c.pci;
    for (unsigned address = 0; address < HDA_MAX_CODECS && c.codecs < kCodecsPerController; ++address) {
        if (!(c.codec_mask&(1u<<address))) continue;
        Device* slot = nullptr;
        for (Device& candidate : g_devices) if (!candidate.in_use) { slot = &candidate; break; }
        if (!slot) break;
        Device& d = *slot;
        reset_device(d,c,address);
        const int error = probe_codec(&d.codec);
        if (error) { console::printf("azalia: codec %u probe failed (%d)\n",address,error); continue; }
        Path output, input;
        const bool playback = c.outputs < HDA_GCAP_OSS(c.capability) && find_output(&d.codec,output);
        const bool capture = c.inputs < HDA_GCAP_ISS(c.capability) && find_input(&d.codec,input);
        if (!playback && !capture) continue;
        d.ctrl = &c;
        if (playback && switch_output(&d.codec,d.playback_path,output)) continue;
        if (playback) {
            if (!memory::allocate_contiguous_pages(1+kSlots,d.pcm)) continue;
            if (!(c.capability&HDA_GCAP_64OK) && d.pcm.physical_address+(1+kSlots)*memory::kPageSize > 0x100000000ull) {
                (void)memory::free_allocation(d.pcm); d.pcm = {}; continue;
            }
            d.stream = {&c.az,&d.codec,HDA_SD_BASE+static_cast<int>(HDA_GCAP_ISS(c.capability)+c.outputs)*HDA_SD_SIZE,
                static_cast<int>(c.tags++),d.playback_path.nodes[d.playback_path.count-1],
                {d.pcm.virtual_address,d.pcm.physical_address},
                {static_cast<uint8_t*>(d.pcm.virtual_address)+memory::kPageSize,d.pcm.physical_address+memory::kPageSize},
                kBytes,kPeriod,kFormat};
            ++c.outputs;
        }
        d.playback_supported = playback; d.capture_supported = capture;
        d.desired_output = playback ? output.nodes[0] : 0;
        d.desired_input = capture ? input.nodes[input.count-1] : 0;
        if (capture) {
            d.input_route = input;
            d.record_stream = {&c.az,&d.codec,HDA_SD_BASE+static_cast<int>(c.inputs)*HDA_SD_SIZE,
                static_cast<int>(c.tags++),input.nodes[0],{},{},kBytes,kPeriod,kFormat};
            ++c.inputs;
            console::printf("azalia: capture pin=0x%x adc=0x%x descriptor=%u tag=%u\n",
                input.nodes[input.count-1],input.nodes[0],c.inputs-1,d.record_stream.number);
        }
        d.device_id = (uint64_t{SAVANXP_AUDIO_BACKEND_HDA}<<56)|(static_cast<uint64_t>(c.bdf)<<16)|(static_cast<uint64_t>(address)<<8);
        strcpy(d.device_name,d.codec.vid == 0x10ec0892 ? "Realtek ALC892 (HD Audio)" : "HD Audio analog codec");
        char suffix[] = " [00:00.0/0]";
        constexpr char digits[] = "0123456789abcdef";
        suffix[2] = digits[dev.bus>>4]; suffix[3] = digits[dev.bus&15];
        suffix[5] = digits[dev.slot>>4]; suffix[6] = digits[dev.slot&15];
        suffix[8] = digits[dev.function]; suffix[10] = digits[address];
        strcpy(d.device_name+strlen(d.device_name),suffix);
        d.online = true; d.setup_adapter();
        if (!c.codecs) inventory::pci_name(dev,d.codec.vid == 0x10ec0892 ? "Realtek ALC892 (HD Audio)" : "HD Audio analog codec");
        d.in_use = true; ++c.codecs;
        console::printf("azalia: ready %x:%x.%u codec=0x%x address=%u pin=0x%x dac=0x%x rings=%u/%u\n",
            dev.bus,dev.slot,dev.function,d.codec.vid,address,playback ? d.playback_path.nodes[0] : 0,
            playback ? d.stream.converter : 0,c.az.corb_entries,c.az.rirb_entries);
    }
}

// The controller's registers, its reset, its command rings and its codecs,
// in that order. False with everything given back; the controller is left
// alone if another driver holds it. One with no analog codec is given back
// as unsupported.
bool start(const pci::DeviceInfo& dev) {
    Controller* slot = nullptr;
    for (Controller& candidate : g_controllers) if (!candidate.in_use) { slot = &candidate; break; }
    if (!slot || controller_of(dev)) { console::write_line("azalia: no controller slot left"); return false; }
    Controller& c = *slot;
    c.pci = dev; c.mmio = nullptr; c.az = {}; c.rings = {};
    c.capability = c.codec_mask = 0; c.bdf = static_cast<uint16_t>((dev.bus<<8)|(dev.slot<<3)|dev.function);
    c.outputs = c.inputs = c.codecs = 0; c.tags = 1;
    c.needs_recovery = c.recovering = false; c.retry_ns = 0;
    c.started = c.start_failing = c.unsupported = false;

    unsigned stage = 1;
    if (stage_failed(stage,"claim") || !inventory::pci_claim(dev,kDriverName)) return false;
    c.in_use = true;
    bool ok = c.acquired.push("claim",&release_function,&c);
    if (ok) {
        // BAR0, claimed and mapped for the rest of the boot; memory decoding on.
        ++stage;
        ok = !stage_failed(stage,"registers");
        pci::BarInfo bar = {};
        if (ok && (!pci::bar_info(dev,0,bar) || !bar.present || bar.io_space || !bar.base)) {
            console::write_line("azalia: controller without a memory BAR"); ok = false;
        }
        ok = ok && inventory::pci_claim_bar(dev,bar);
        void* mapped = nullptr;
        if (ok && !vm::map_device_registers(bar.base,bar.size ? static_cast<size_t>(bar.size) : 0x4000,
                vm::kPageWriteThrough|vm::kPageCacheDisable,&mapped)) {
            console::write_line("azalia: cannot map the controller's registers"); ok = false;
        }
        if (ok) {
            c.mmio = static_cast<volatile uint8_t*>(mapped);
            set_pci_command(dev,kPciCommandMemory,0);
            // OpenBSD azalia_configure_pci: AMD Family 17h DMA snooping.
            if (dev.vendor_id == 0x1022 && dev.device_id == 0x1457) {
                const uint8_t value = pci::read_config_u8(dev.bus,dev.slot,dev.function,0x42);
                pci::write_config_u8(dev.bus,dev.slot,dev.function,0x42,(value&0xf8)|0x02);
            }
            c.az.io = {&c,mmio_read,mmio_write,delay_us};
        }
    }
    if (ok) {
        // Bus mastering on and the controller out of reset, with the codecs
        // that answered. Nothing to give back: quiesce() turns it off.
        ++stage;
        ok = !stage_failed(stage,"controller");
        if (ok) {
            set_pci_command(dev,kPciCommandBusMaster,0);
            if (azalia_reset(&c.az)) { console::write_line("azalia: controller reset failed"); ok = false; }
        }
        if (ok) {
            c.capability = mmio_read(&c,HDA_GCAP,2);
            if (!HDA_GCAP_OSS(c.capability) && !HDA_GCAP_ISS(c.capability)) {
                console::write_line("azalia: controller has no input or output stream"); ok = false;
            }
        }
        if (ok) {
            c.codec_mask = mmio_read(&c,HDA_STATESTS,2);
            mmio_write(&c,HDA_STATESTS,c.codec_mask,2);
        }
    }
    if (ok) {
        // The CORB and RIRB pages, recorded first so a failed allocation is
        // undone too, and the rings running on them.
        ++stage;
        ok = !stage_failed(stage,"rings") && c.acquired.push("rings",&release_rings,&c);
        if (ok && !memory::allocate_contiguous_pages(2,c.rings)) {
            console::write_line("azalia: no memory for the command rings"); ok = false;
        }
        if (ok && !(c.capability&HDA_GCAP_64OK) && c.rings.physical_address+2*memory::kPageSize > 0x100000000ull) {
            console::write_line("azalia: controller cannot reach the command rings above 4 GiB"); ok = false;
        }
        if (ok) {
            memset(c.rings.virtual_address,0,2*memory::kPageSize);
            c.az.corb_dma = {c.rings.virtual_address,c.rings.physical_address};
            c.az.rirb_dma = {static_cast<uint8_t*>(c.rings.virtual_address)+memory::kPageSize,c.rings.physical_address+memory::kPageSize};
            if (azalia_init_rings(&c.az)) { console::write_line("azalia: command rings did not start"); ok = false; }
        }
    }
    if (ok) {
        ++stage;
        ok = !stage_failed(stage,"codecs") && c.acquired.push("codecs",&release_codecs,&c);
        if (ok) publish_codecs(c);
        if (ok && !c.codecs) {
            console::printf("azalia: %x:%x.%u no supported analog path, skipped\n",dev.bus,dev.slot,dev.function);
            c.unsupported = true; ok = false;
        }
    }
    if (!ok) {
        if (!c.unsupported)
            console::printf("azalia: could not start at %x:%x.%u (stage %u); everything it took is given back\n",
                dev.bus,dev.slot,dev.function,stage);
        // Quiet first: a page the controller may still read or write is never freed.
        if (!quiesce(c)) {
            console::write_line("azalia: the controller did not quiesce; it keeps what it took");
            c.unsupported = false;
            inventory::pci_failed(dev);
            return false;
        }
        c.start_failing = true;
        c.acquired.unwind();
        c.start_failing = c.unsupported = false;
        c.in_use = false;
        return false;
    }
    c.started = true;
    inventory::pci_started(dev);
    return true;
}

// Quiet, then everything start() took given back. A controller that will not
// quiesce keeps all of it and is listed as failed.
bool stop(const pci::DeviceInfo& dev) {
    Controller* c = nullptr;
    {
        audio_device::ScopedAudioLock guard;
        c = controller_of(dev);
        if (!c || !c->started) return true;
        if (!quiesce(*c)) {
            console::write_line("azalia: the controller did not quiesce; it keeps its buffers");
            inventory::pci_failed(dev);
            return false;
        }
        for (Device& d : g_devices) {
            if (!d.in_use || d.ctrl != c) continue;
            d.online = false;
            d.prepared = d.capture_prepared = false;
        }
    }
    c->acquired.unwind();
    {
        audio_device::ScopedAudioLock guard;
        c->started = false;
        c->in_use = false;
    }
    return true;
}

// A controller listed FAILED with everything kept
// (docs/kernel/DRIVER_LIFECYCLE.md#recover): its own reset (GCTL.CRST
// cleared and read back, which halts every stream and the command rings and
// puts the registers back to their power-on values; start() takes it out of
// reset), then quiesce read back. No verb is sent to the codecs first: a
// controller that did not quiesce may not carry them. Quiet, everything is
// given back and the controller started anew; still not quiet, it keeps it
// all.
bool recover(const pci::DeviceInfo& dev) {
    Controller* c = nullptr;
    {
        audio_device::ScopedAudioLock guard;
        c = controller_of(dev);
        if (!c || !c->started) return false;
        for (Device& d : g_devices) {
            if (!d.in_use || d.ctrl != c) continue;
            d.online = false;
            d.prepared = d.capture_prepared = false;
            d.playback_dma_stopped = d.capture_dma_stopped = true;
        }
        mmio_write(c,HDA_GCTL,mmio_read(c,HDA_GCTL,4)&~HDA_GCTL_CRST,4);
        for (unsigned i = 0; i < 5000 && (mmio_read(c,HDA_GCTL,4)&HDA_GCTL_CRST); ++i) delay_us(c,10);
        if (!quiesce(*c)) {
            console::write_line("azalia: the controller is still not quiet after its reset; it keeps its buffers");
            inventory::pci_failed(dev);
            return false;
        }
    }
    c->acquired.unwind();
    {
        audio_device::ScopedAudioLock guard;
        c->started = false;
        c->in_use = false;
    }
    return start(dev);
}

bool idle(const pci::DeviceInfo& dev) {
    if (controller_of(dev)) return false;
    for (const Device& d : g_devices)
        if (d.in_use && (!d.ctrl || !d.ctrl->in_use)) return false;
    return true;
}

bool remove(const pci::DeviceInfo& dev) {
    Controller* c = nullptr;
    {
        audio_device::ScopedAudioLock guard;
        c = controller_of(dev);
        if (!c || !c->started) return true;
        for (Device& d : g_devices) {
            if (!d.in_use || d.ctrl != c) continue;
            d.online = false;
            d.prepared = d.capture_prepared = false;
            d.playback_dma_stopped = d.capture_dma_stopped = true;
        }
    }
    c->acquired.unwind();
    {
        audio_device::ScopedAudioLock guard;
        c->started = false;
        c->in_use = false;
    }
    return true;
}

// The nth HD Audio function matched by central PnP and held by no other driver.
bool find_controller(size_t nth, pci::DeviceInfo& found) {
    size_t from = 0;
    size_t index = 0;
    pci::DeviceInfo dev = {};
    while (pnp::find_pci_device(kDriverName, from, dev, index)) {
        from = index + 1;
        if (nth-- == 0) { found = dev; return true; }
    }
    return false;
}

// Every codec's streams running as audio:: would set them up: playback
// playing silence and capture recording.
bool bring_up(const pci::DeviceInfo& dev) {
    Controller* c = controller_of(dev);
    if (!c || !c->codecs) return false;
    for (Device& d : g_devices) {
        if (!d.in_use || d.ctrl != c) continue;
        if (d.playback_supported && !d.configure()) return false;
        if (d.capture_supported && !d.capture_configure()) return false;
    }
    return true;
}

const lifecycle::Subject kSubject = {
    kDriverName,
    kStartStages,
    &find_controller,
    &start,
    &bring_up,
    &stop,
    &idle,
    nullptr,
    &recover,
    &remove,
};

// Every HD Audio function matched by central PnP and held by no other driver.
bool probe() {
    if (g_probed) return any_device();
    g_probed = true;
    if (!pci::ready() || !timer::monotonic_ns()) return false;
    size_t from = 0;
    size_t index = 0;
    pci::DeviceInfo dev = {};
    while (pnp::find_pci_device(kDriverName, from, dev, index)) {
        from = index + 1;
        // audio:: keeps every codec published, so it holds the controller.
        if (start(dev))
            (void)inventory::pci_reference(dev,lifecycle::Holder::session);
    }
    return any_device();
}
const audio::Backend& backend() {
    for (const Device& d : g_devices) if (d.in_use) return d.adapter;
    return g_devices[0].adapter;
}
const audio::Backend* backend_at(uint32_t index) {
    for (const Device& d : g_devices) if (d.in_use && index-- == 0) return &d.adapter;
    return nullptr;
}
const audio::Driver g_driver = {"azalia",60,probe,backend,backend_at};
} // namespace
namespace azalia {
const audio::Driver& driver() { return g_driver; }
void poll() {
    audio_device::ScopedTryAudioLock guard;
    if (!guard.acquired()) {
        return;
    }
    const uint64_t now = timer::monotonic_ns();
    for (Device& d : g_devices) if (d.in_use) d.tick(now);
}
const lifecycle::Subject& lifecycle_subject() { return kSubject; }
} // namespace azalia
