/*
 * SSLX, the Savan Subsystem for Linux: the kernel half's entry points.
 *
 * A Linux program enters through the `syscall` instruction, which raises #UD
 * because EFER.SCE is clear; the kernel completes the instruction and calls
 * dispatch_linux_syscall, registered as this subsystem's trap dispatcher
 * (docs/roadmaps/done/LINUX_SUBSYSTEM_ROADMAP.md, E1). The software interrupt
 * `int 0x80` is the 32-bit Linux ABI, which SSLX does not offer: it gets
 * -ENOSYS and nothing else.
 *
 * Implemented: write, exit and exit_group (L1); memory through the anonymous
 * regions of S2a (mmap, munmap, mremap, brk), the thread pointer
 * (arch_prctl), set_tid_address, the descriptor table and the file calls on
 * it (open, read, write, writev, lseek, fstat, stat, close, unlink, ioctl),
 * and the clocks (clock_gettime, nanosleep) (L2); directory enumeration,
 * working directories, creation masks, descriptor flags and sendfile (L3).
 * Every other number returns -ENOSYS and is logged once per process, so a
 * fixture's first run lists what it needs; a variant of a call the layer
 * does not offer fails with its Linux error and is logged once the same way.
 * A call never returns success without doing its work.
 */

#include <stddef.h>
#include <stdint.h>

#include "abi/savanxp_native_abi.h"
#include "arch/cpu.hpp"
#include "kernel/elf.hpp"
#include "kernel/heap.hpp"
#include "kernel/net.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/pty.hpp"
#include "kernel/device.hpp"
#include "kernel/console.hpp"
#include "kernel/process.hpp"
#include "kernel/random.hpp"
#include "kernel/random_crypto.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/region_list.hpp"
#include "kernel/rtc.hpp"
#include "kernel/smp.hpp"
#include "kernel/string.hpp"
#include "kernel/subsystem.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
#include "kernel/vfs.hpp"
#include "kernel/vmm.hpp"
#include "linux_abi.hpp"
#include "shared/version.h"

namespace sslx {
namespace {

constexpr uint64_t kPage = 4096;

// A Linux process's descriptors. Linux's own default limit is 1024; the
// kernel's handle table is the smaller bound anyway.
constexpr uint32_t kMaxDescriptors = 256;
constexpr uint32_t kDescriptorCloseOnExec = 1u << 0;
constexpr uint32_t kDescriptorSocket = 1u << 1;
constexpr uint32_t kDescriptorNonblock = 1u << 2;
constexpr uint32_t kDescriptorInet = 1u << 3;
constexpr uint32_t kDescriptorUdp = 1u << 4;
constexpr uint32_t kNoSocketHandle = 0xffffffffu;
// Descriptor::shutdown bits: the directions shutdown() has closed.
constexpr uint8_t kShutdownRead = 1u << 0;
constexpr uint8_t kShutdownWrite = 1u << 1;

// One descriptor: the kernel handle it names, plus one (0 is a free slot,
// so zeroed state is an empty table), and its Linux flags.
struct Descriptor {
    uint32_t handle_plus_one;
    uint32_t flags;
    uint32_t read_handle_plus_one;
    uint8_t display;
    uint8_t shutdown;
};

// Linux x86-64 syscall layout, not the libc sigaction structure.
struct SignalAction {
    uint64_t handler, flags, restorer, mask;
};
struct Timeval { int64_t sec, usec; };
struct Itimerval { Timeval interval, value; };
static_assert(sizeof(SignalAction) == 32 && sizeof(Itimerval) == 32);

constexpr uint64_t kSigAlrm = 14;
constexpr unsigned kSigHup = 1, kSigInt = 2, kSigQuit = 3, kSigKill = 9, kSigPipe = 13;
constexpr unsigned kSigUsr1 = 10, kSigUsr2 = 12;
constexpr unsigned kSigTerm = 15, kSigChld = 17, kSigCont = 18, kSigStop = 19;
constexpr unsigned kSigTstp = 20, kSigTtin = 21, kSigTtou = 22, kSigWinch = 28;
constexpr uint64_t signal_bit(unsigned sig) { return 1ull << (sig - 1); }
constexpr uint64_t kStopBits = signal_bit(kSigStop) | signal_bit(kSigTstp) |
                               signal_bit(kSigTtin) | signal_bit(kSigTtou);
constexpr uint64_t kSaNoCldStop = 1;
constexpr uint64_t kSaSiginfo = 4;
constexpr uint64_t kSaNoDefer = 0x40000000u;
constexpr uint64_t kSaResetHand = 0x80000000u;
constexpr uint64_t kForcedUnblocked = (1ull << (9 - 1)) | (1ull << (19 - 1));
constexpr uint64_t kSaRestorer = 0x04000000u;
constexpr uint64_t kSaRestart = 0x10000000u;
constexpr uint64_t kSaOnStack = 0x08000000u;
constexpr unsigned kSigMax = 64;
// sigaltstack: the modes, the flag and MINSIGSTKSZ.
constexpr uint32_t kSsOnStack = 1, kSsDisable = 2, kSsAutoDisarm = 1u << 31;
constexpr uint64_t kMinSignalStack = 2048;
// si_code values: sent by a process, by the kernel, and the SIGCHLD reasons.
constexpr int32_t kSiUser = 0, kSiKernel = 0x80;
constexpr int32_t kCldExited = 1, kCldKilled = 2, kCldStopped = 5, kCldContinued = 6;

// What siginfo says about a pending signal. A standard signal does not
// queue: the first sender's information stands until it is delivered.
struct SignalInfo {
    int32_t code;
    uint32_t pid, uid;
    int32_t status;
};

// The per-process state the kernel reserves for SSLX and never reads.
struct ProcessState {
    // One bit per system call number already reported as unimplemented.
    uint64_t reported[abi::kSyscallLimit / 64];
    // A number at or past the limit was reported.
    bool reported_out_of_range;
    // One bit per number whose unsupported variant was already reported.
    uint64_t variant_reported[abi::kSyscallLimit / 64];
    // The program break: where it began, the end of the image, and where it
    // is now. Both 0 until the first brk.
    uint64_t break_start;
    uint64_t break_current;
    // The descriptor table, its own and not the kernel's handle table:
    // numbering and close-on-exec follow Linux's rules. The standard three
    // are the handles the spawn gave, entered on first use.
    bool paths_ready;
    uint16_t mask;
    char cwd[vfs::kMaxPathLength];
    bool descriptors_ready;
    uint32_t session, pgroup;
    Descriptor descriptors[kMaxDescriptors];
    // Every Linux signal can be asked about and set to SIG_DFL or SIG_IGN;
    // handlers are only taken for the signals SSLX delivers.
    SignalAction actions[kSigMax + 1];
    uint64_t signals_pending;
    SignalInfo pending_info[kSigMax + 1];
    uint64_t alarm_deadline_ms;
    uint64_t alarm_period_ms;
    // Supplementary groups as setgroups left them; fork and exec keep them.
    // SavanXP's credentials have no such groups, so the list grants nothing.
    uint32_t group_count;
    uint32_t groups[abi::kMaxGroups];
};

// The per-thread state, made on first use.
struct ThreadState {
    // set_tid_address's pointer. Kept; clearing it when the thread ends
    // matters once a Linux process can have more than one (clone, L7).
    uint64_t clear_child_tid;
    uint64_t transfer_output;
    size_t transfer_count;
    bool transfer_wait;
    bool receive_wait;
    uint64_t receive_handle;
    uint64_t receive_syscall;
    // An IPv4 operation parked without busy-waiting under the kernel lock.
    bool tcp_connect_wait;
    short inet_io_wait;
    uint64_t inet_handle, inet_syscall;
    bool poll_active;
    uint64_t poll_address;
    bool select_active;
    uint32_t select_bytes;
    uint64_t select_sets[3];
    uint64_t select_timeout, select_deadline;
    uint32_t poll_count;
    abi::Pollfd poll_entries[kMaxDescriptors];
    uint64_t signal_mask;
    uint64_t sleep_remainder;
    // sigaltstack as the thread set it; a size of 0 means none. The rest of
    // a running handler's state lives in its frame on the user stack.
    uint64_t altstack_sp, altstack_size;
    uint32_t altstack_flags;
    // A restartable call a signal interrupted: SA_RESTART runs it again.
    bool restart_armed;
    uint64_t restart_syscall;
};

ProcessState* state_of(process::Process& proc) {
    return proc.subsystem_id == subsystem::Id::linux &&
        proc.subsystem_state_owner == subsystem::Id::linux && proc.subsystem_state_bytes == sizeof(ProcessState)
        ? reinterpret_cast<ProcessState*>(proc.subsystem_state)
        : nullptr;
}

ProcessState* session_of(process::Process& proc) {
    auto* state = state_of(proc);
    if (state && !state->session) state->session = state->pgroup = proc.pid;
    return state;
}

ThreadState* thread_state_of(process::Thread& thread) {
    uint8_t* const bytes = process::thread_subsystem_state(thread);
    return bytes != nullptr && thread.subsystem_state_bytes == sizeof(ThreadState)
        ? reinterpret_cast<ThreadState*>(bytes)
        : nullptr;
}

// True the first time `number` is seen in `bits`, which it then marks.
bool first_time(uint64_t* bits, uint64_t number) {
    uint64_t& word = bits[number / 64];
    const uint64_t bit = 1ull << (number % 64);
    if ((word & bit) != 0) {
        return false;
    }
    word |= bit;
    return true;
}

bool session_has_group(uint32_t session, uint32_t group) {
    struct Search { uint32_t session, group; bool found; };
    Search search{session, group, false};
    process::visit_processes([](process::Process& proc, void* arg) {
        auto& target = *static_cast<Search*>(arg);
        const auto* state = state_of(proc);
        if (state && proc.life == process::Lifecycle::alive &&
            state->session == target.session && state->pgroup == target.group) target.found = true;
    }, &search);
    return search.found;
}
int linux_background_terminal(process::Process&, uint32_t, uint32_t, bool);

void report_unimplemented(process::Process& proc, uint64_t number) {
    ProcessState* const state = state_of(proc);
    if (state != nullptr) {
        if (number < abi::kSyscallLimit) {
            if (!first_time(state->reported, number)) {
                return;
            }
        } else {
            if (state->reported_out_of_range) {
                return;
            }
            state->reported_out_of_range = true;
        }
    }
    console::printf("linux: pid=%u unimplemented syscall %llu\n", proc.pid,
                    static_cast<unsigned long long>(number));
}

// A call SSLX has, asked for something it does not offer: `what` names it.
// Logged once per call number per process; the caller returns the error.
void report_unsupported(process::Process& proc, uint64_t number, const char* what) {
    ProcessState* const state = state_of(proc);
    if (state != nullptr && number < abi::kSyscallLimit && !first_time(state->variant_reported, number)) {
        return;
    }
    console::printf("linux: pid=%u syscall %llu: unsupported %s\n", proc.pid,
                    static_cast<unsigned long long>(number), what);
}

void set_result(process::SavedContext* context, int64_t value) {
    context->rax = static_cast<uint64_t>(value);
}

// `length` rounded up to whole pages; false when that wraps.
bool round_to_pages(uint64_t length, uint64_t& rounded) {
    rounded = (length + kPage - 1) & ~(kPage - 1);
    return rounded >= length;
}

// The table, with the standard descriptors entered: 0, 1 and 2 name the
// process's handles of the same numbers when the spawn gave them.
ProcessState* descriptors_of(process::Process& proc) {
    ProcessState* const state = state_of(proc);
    if (state != nullptr && !state->descriptors_ready) {
        for (uint32_t standard = 0; standard <= 2; ++standard) {
            if (process::handle_is_open(proc, standard)) {
                state->descriptors[standard].handle_plus_one = standard + 1;
            }
        }
        state->descriptors_ready = true;
    }
    return state;
}

// The kernel handle a descriptor names. False for a descriptor that is not
// open.
bool handle_of(process::Process& proc, uint64_t descriptor, uint64_t& handle) {
    ProcessState* const state = descriptors_of(proc);
    if (state == nullptr || descriptor >= kMaxDescriptors ||
        state->descriptors[descriptor].handle_plus_one == 0 ||
        state->descriptors[descriptor].handle_plus_one == kNoSocketHandle) {
        return false;
    }
    handle = state->descriptors[descriptor].handle_plus_one - 1;
    return true;
}

Descriptor* descriptor_of(process::Process& proc, uint64_t number) {
    auto* state = descriptors_of(proc);
    if (!state || number >= kMaxDescriptors || !state->descriptors[number].handle_plus_one) {
        return nullptr;
    }
    return &state->descriptors[number];
}

bool read_handle_of(process::Process& proc, uint64_t number, uint64_t& handle) {
    auto* d = descriptor_of(proc, number);
    if (!d) {
        return false;
    }
    if (!(d->flags & kDescriptorSocket)) {
        return handle_of(proc, number, handle);
    }
    if (!d->read_handle_plus_one || d->read_handle_plus_one == kNoSocketHandle) {
        return false;
    }
    handle = d->read_handle_plus_one - 1;
    return true;
}

// The lowest free descriptor, now naming `handle`, as Linux numbers them; -1
// when the table is full.
int64_t allocate_descriptor(ProcessState& state, uint64_t handle, uint32_t flags) {
    for (uint32_t descriptor = 0; descriptor < kMaxDescriptors; ++descriptor) {
        if (state.descriptors[descriptor].handle_plus_one == 0) {
            state.descriptors[descriptor].handle_plus_one = static_cast<uint32_t>(handle + 1);
            state.descriptors[descriptor].flags = flags;
            return descriptor;
        }
    }
    return -1;
}

// Path state belongs to SSLX, not to the neutral process.
ProcessState* paths_of(process::Process& proc) {
    ProcessState* state = state_of(proc);
    if (state != nullptr && !state->paths_ready) {
        strcpy(state->cwd, "/");
        state->mask = 0022;
        state->paths_ready = true;
    }
    return state;
}

int64_t guest_path_from_user(process::Process& proc, uint64_t user_path, vfs::PathBuffer& host) {
    vfs::PathBuffer guest;
    vfs::PathBuffer joined;
    ProcessState* state = paths_of(proc);
    if (guest == nullptr || host == nullptr || joined == nullptr || state == nullptr) {
        return -abi::kENOMEM;
    }
    const sx_status copied = sx::copy_user_path_from(proc, user_path, guest, guest.capacity());
    if (copied == SX_ENAMETOOLONG) {
        return -abi::kENAMETOOLONG;
    }
    if (copied != sx::kStatusOk) {
        return -abi::kEFAULT;
    }
    const char* text = guest;
    if (text[0] == '\0') {
        return -abi::kENOENT;
    }
    if (text[0] != '/') {
        const size_t base = strlen(state->cwd);
        if (base + 1 + strlen(text) + 1 > joined.capacity()) {
            return -abi::kENAMETOOLONG;
        }
        strcpy(joined, state->cwd);
        char* out = joined;
        out[base] = '/';
        strcpy(out + base + 1, text);
        text = joined;
    }
    return process::linux_guest_path(text, host, host.capacity()) ? 0 : -abi::kENAMETOOLONG;
}

// guest_path_from_user for a path already in the kernel: a script's
// interpreter. Relative to the working directory, as Linux opens it.
int64_t guest_path_from_kernel(process::Process& proc, const char* text, vfs::PathBuffer& host) {
    vfs::PathBuffer joined;
    ProcessState* state = paths_of(proc);
    if (host == nullptr || joined == nullptr || state == nullptr) return -abi::kENOMEM;
    if (text[0] == '\0') return -abi::kENOENT;
    if (text[0] != '/') {
        const size_t base = strlen(state->cwd);
        if (base + 1 + strlen(text) + 1 > joined.capacity()) return -abi::kENAMETOOLONG;
        strcpy(joined, state->cwd);
        char* out = joined;
        out[base] = '/';
        strcpy(out + base + 1, text);
        text = joined;
    }
    return process::linux_guest_path(text, host, host.capacity()) ? 0 : -abi::kENAMETOOLONG;
}

bool park_inet_io(process::Thread& self, uint64_t fd, uint64_t handle, short events) {
    const auto* d = descriptor_of(*self.process, fd);
    auto* state = thread_state_of(self);
    const auto* file = process::io_object_of(*self.process, handle);
    if (!state || !d || !(d->flags & kDescriptorInet) || !file ||
        (file->open_flags & process::open_nonblock)) return false;
    process::clear_wait_state(self);
    state->inet_io_wait = events;
    state->inet_handle = handle;
    state->inet_syscall = self.context->rax;
    self.state = process::State::blocked_wait;
    return true;
}

// A TCP descriptor that never connected. Linux reads it as ENOTCONN and
// writes to it as EPIPE; the kernel core would say EBADF, or never wake a
// blocking receive.
bool inet_stream_unconnected(process::Process& proc, const Descriptor& d) {
    if ((d.flags & (kDescriptorInet | kDescriptorUdp)) != kDescriptorInet) return false;
    const auto* file = process::io_object_of(proc, d.handle_plus_one - 1);
    return file && net::socket_status(file->socket) == -abi::kEINVAL;
}

// write(fd, buffer, count).
process::SavedContext* linux_write(process::Thread& self, process::SavedContext* context) {
    if (auto* d = descriptor_of(*self.process, context->rdi); d && (d->flags & kDescriptorSocket)) {
        if (d->shutdown & kShutdownWrite) {
            set_result(context, -abi::kEPIPE);
            return context;
        }
        if (!d->read_handle_plus_one) {
            set_result(context, -abi::kENOTCONN);
            return context;
        }
        if (inet_stream_unconnected(*self.process, *d)) {
            set_result(context, -abi::kEPIPE);
            return context;
        }
    }
    const uint64_t buffer = context->rsi;
    size_t count = static_cast<size_t>(context->rdx);
    uint64_t descriptor = 0;
    if (!handle_of(*self.process, context->rdi, descriptor)) {
        set_result(context, -abi::kEBADF);
        return context;
    }
    if (count > abi::kMaxRwCount) {
        count = abi::kMaxRwCount;
    }
    if (count != 0 && !sx::validate_user_range(buffer, count, false)) {
        set_result(context, -abi::kEFAULT);
        return context;
    }
    const int result = process::native_write_handle(self, descriptor, buffer, count);
    if (result == process::kBlockedResult ||
        (result == -abi::kEAGAIN && park_inet_io(self, context->rdi, descriptor, abi::kPollOut))) {
        return process::choose_next_context(context);
    }
    // A kernel error is a Linux error of the same number (linux_abi.hpp).
    set_result(context, result);
    return context;
}

// writev(fd, iov, iovcnt). Only the first segment with bytes may block: the
// thread's waker completes the call with that segment's count, which is then
// the whole count. A later segment that would block ends the call short, and
// the caller writes the rest, as musl's stdio does.
process::SavedContext* linux_writev(process::Thread& self, process::SavedContext* context) {
    if (auto* d = descriptor_of(*self.process, context->rdi); d && (d->flags & kDescriptorSocket)) {
        if (d->shutdown & kShutdownWrite) {
            set_result(context, -abi::kEPIPE);
            return context;
        }
        if (!d->read_handle_plus_one) {
            set_result(context, -abi::kENOTCONN);
            return context;
        }
        if (inet_stream_unconnected(*self.process, *d)) {
            set_result(context, -abi::kEPIPE);
            return context;
        }
    }
    const uint64_t vector = context->rsi;
    const uint64_t count = context->rdx;
    uint64_t descriptor = 0;
    if (!handle_of(*self.process, context->rdi, descriptor)) {
        set_result(context, -abi::kEBADF);
        return context;
    }
    if (count > abi::kIovMax) {
        set_result(context, -abi::kEINVAL);
        return context;
    }
    // The vector is read in batches, twice: first every length, so a bad
    // vector fails before a byte moves, as on Linux.
    constexpr uint64_t kBatch = 32;
    abi::Iovec batch[kBatch];
    for (uint64_t first = 0; first < count; first += kBatch) {
        const uint64_t n = count - first < kBatch ? count - first : kBatch;
        if (!sx::copy_from_user(batch, vector + first * sizeof(abi::Iovec), n * sizeof(abi::Iovec))) {
            set_result(context, -abi::kEFAULT);
            return context;
        }
        for (uint64_t index = 0; index < n; ++index) {
            if (static_cast<int64_t>(batch[index].length) < 0) {
                set_result(context, -abi::kEINVAL);
                return context;
            }
        }
    }
    uint64_t total = 0;
    for (uint64_t first = 0; first < count; first += kBatch) {
        const uint64_t n = count - first < kBatch ? count - first : kBatch;
        if (!sx::copy_from_user(batch, vector + first * sizeof(abi::Iovec), n * sizeof(abi::Iovec))) {
            set_result(context, total != 0 ? static_cast<int64_t>(total) : -abi::kEFAULT);
            return context;
        }
        for (uint64_t index = 0; index < n; ++index) {
            uint64_t length = batch[index].length;
            if (length == 0) {
                continue;
            }
            if (length > abi::kMaxRwCount - total) {
                length = abi::kMaxRwCount - total;
            }
            if (!sx::validate_user_range(batch[index].base, length, false)) {
                set_result(context, total != 0 ? static_cast<int64_t>(total) : -abi::kEFAULT);
                return context;
            }
            const int result = process::native_write_handle(self, descriptor, batch[index].base, length, total == 0);
            if (result == process::kBlockedResult ||
                (result == -abi::kEAGAIN && !total &&
                 park_inet_io(self, context->rdi, descriptor, abi::kPollOut))) {
                return process::choose_next_context(context);
            }
            if (result < 0) {
                set_result(context, total != 0 ? static_cast<int64_t>(total) : result);
                return context;
            }
            total += static_cast<uint64_t>(result);
            if (static_cast<uint64_t>(result) < length || total == abi::kMaxRwCount) {
                set_result(context, static_cast<int64_t>(total));
                return context;
            }
        }
    }
    set_result(context, static_cast<int64_t>(total));
    return context;
}

void set_nonblocking(process::Process& proc, Descriptor& d, bool nonblocking);

// FIONBIO applies to any descriptor. Otherwise only PTY controls are
// forwarded to the device model: an inherited native device or a regular
// file must not become controllable through Linux ioctl.
int64_t linux_ioctl(process::Process& proc, const process::SavedContext* context) {
    uint64_t handle = 0;
    auto* descriptor = descriptor_of(proc, context->rdi);
    if (!descriptor) return -abi::kEBADF;
    if (static_cast<uint32_t>(context->rsi) == abi::kFionbio) {
        int32_t value;
        if (!sx::copy_from_user(&value, context->rdx, sizeof(value))) return -abi::kEFAULT;
        set_nonblocking(proc, *descriptor, value != 0);
        return 0;
    }
    if (!handle_of(proc, context->rdi, handle)) return -abi::kENOTTY;
    auto* file = process::io_object_of(proc, handle);
    if (file == nullptr || file->kind != process::HandleKind::device || !pty::is_device(file->device)) {
        return -abi::kENOTTY;
    }
    const auto request = static_cast<uint32_t>(context->rsi);
    if (request == abi::kTtySetControlling || request == abi::kTtyGetForeground || request == abi::kTtySetForeground) {
        auto* state = session_of(proc);
        if (!state) return -abi::kENOMEM;
        if (request == abi::kTtySetControlling) {
            if (context->rdx != 0 || state->session != proc.pid ||
                !pty::claim_terminal(file->device_state, state->session, state->pgroup)) return -abi::kEPERM;
            return 0;
        }
        if (request == abi::kTtyGetForeground) {
            const int group = pty::foreground(file->device_state, state->session);
            if (group < 0) return group;
            return sx::copy_to_user(context->rdx, &group, sizeof(group)) ? 0 : -abi::kEFAULT;
        }
        int group = 0;
        if (!sx::copy_from_user(&group, context->rdx, sizeof(group))) return -abi::kEFAULT;
        if (group < 1) return -abi::kEINVAL;
        if (!session_has_group(state->session, group)) return -abi::kEPERM;
        const int foreground = pty::foreground(file->device_state, state->session);
        if (foreground > 0) {
            const int access = linux_background_terminal(proc, state->session, foreground, true);
            if (access) return access == -abi::kEAGAIN ? -abi::kEINTR : access;
        }
        return pty::set_foreground(file->device_state, state->session, group);
    }
    uint64_t command;
    // Linux declares the ioctl command as unsigned int. musl's variadic
    // wrapper can sign-extend a command such as TIOCGPTN on x86-64.
    switch (static_cast<uint32_t>(context->rsi)) {
        case abi::kPtyGetNumber: command = PTY_IOC_GET_NUMBER; break;
        case abi::kPtySetLock: command = PTY_IOC_SET_LOCK; break;
        case abi::kTtyGetSize: command = PTY_IOC_GET_SIZE; break;
        case abi::kTtySetSize: command = PTY_IOC_SET_SIZE; break;
        case abi::kTtyGetMode: command = PTY_IOC_GET_MODE; break;
        case abi::kTtySetMode: command = PTY_IOC_SET_MODE; break;
        case abi::kTtySetModeDrain: command = PTY_IOC_SET_MODE_DRAIN; break;
        case abi::kTtySetModeFlush: command = PTY_IOC_SET_MODE_FLUSH; break;
        default: return -abi::kENOTTY;
    }
    const bool output = command == PTY_IOC_GET_NUMBER || command == PTY_IOC_GET_SIZE || command == PTY_IOC_GET_MODE;
    const size_t count = command == PTY_IOC_GET_SIZE || command == PTY_IOC_SET_SIZE ?
        sizeof(savanxp_pty_size) : command >= PTY_IOC_GET_MODE ? sizeof(savanxp_pty_mode) : sizeof(uint32_t);
    if (!sx::validate_user_range(context->rdx, count, output)) return -abi::kEFAULT;
    process::HandleEntry entry = {};
    if (!process::detail::lookup_handle_entry(proc, handle, entry)) return -abi::kEBADF;
    const int result = device::ioctl(file->device, file->device_state, command, context->rdx,
                                     entry.granted_access);
    return result == -SX_EINVAL ? -abi::kEFAULT : result;
}

// read(fd, buffer, count).
process::SavedContext* linux_read(process::Thread& self, process::SavedContext* context) {
    if (auto* d = descriptor_of(*self.process, context->rdi); d && (d->flags & kDescriptorSocket)) {
        if (d->shutdown & kShutdownRead) {
            set_result(context, 0);
            return context;
        }
        if (!d->read_handle_plus_one || inet_stream_unconnected(*self.process, *d)) {
            set_result(context, -abi::kENOTCONN);
            return context;
        }
    }
    const uint64_t buffer = context->rsi;
    size_t count = static_cast<size_t>(context->rdx);
    uint64_t handle = 0;
    if (!read_handle_of(*self.process, context->rdi, handle)) {
        set_result(context, -abi::kEBADF);
        return context;
    }
    if (count > abi::kMaxRwCount) {
        count = abi::kMaxRwCount;
    }
    if (count != 0 && !sx::validate_user_range(buffer, count, true)) {
        set_result(context, -abi::kEFAULT);
        return context;
    }
    const int result = process::native_read_handle(self, handle, buffer, count);
    if (result == process::kBlockedResult ||
        (result == -abi::kEAGAIN && park_inet_io(self, context->rdi, handle, abi::kPollIn))) {
        return process::choose_next_context(context);
    }
    set_result(context, result);
    return context;
}

process::SavedContext* linux_readv(process::Thread& self, process::SavedContext* c) {
    const uint64_t iov_count = c->rdx;
    if (auto* d = descriptor_of(*self.process, c->rdi); d && inet_stream_unconnected(*self.process, *d)) {
        set_result(c, -abi::kENOTCONN); return c;
    }
    uint64_t descriptor = 0;
    if (!read_handle_of(*self.process, c->rdi, descriptor)) {
        set_result(c, -abi::kEBADF); return c;
    }
    if (iov_count > abi::kIovMax) { set_result(c, -abi::kEINVAL); return c; }
    if (!iov_count) { set_result(c, 0); return c; }
    auto* iov = static_cast<abi::Iovec*>(heap::allocate(iov_count * sizeof(abi::Iovec)));
    if (!iov) { set_result(c, -abi::kENOMEM); return c; }
    if (!sx::copy_from_user(iov, c->rsi, iov_count * sizeof(*iov))) {
        heap::free(iov); set_result(c, -abi::kEFAULT); return c;
    }
    uint64_t budget = abi::kMaxRwCount;
    for (unsigned i = 0; i < iov_count; ++i) {
        if (iov[i].length > static_cast<uint64_t>(INT64_MAX)) {
            heap::free(iov); set_result(c, -abi::kEINVAL); return c;
        }
        if (iov[i].length > budget) iov[i].length = budget;
        if (iov[i].length && !sx::validate_user_range(iov[i].base, iov[i].length, true)) {
            heap::free(iov); set_result(c, -abi::kEFAULT); return c;
        }
        budget -= iov[i].length;
    }
    int64_t total = 0;
    for (unsigned i = 0; i < iov_count; ++i) {
        if (!iov[i].length) continue;
        if (total > 0 && !process::detail::poll_open_file(process::io_object_of(*self.process, descriptor), abi::kPollIn))
            break;
        const int result = process::native_read_handle(self, descriptor, iov[i].base, iov[i].length);
        if (result == -abi::kEAGAIN && !total && park_inet_io(self, c->rdi, descriptor, abi::kPollIn)) {
            heap::free(iov); return process::choose_next_context(c);
        }
        if (result == process::kBlockedResult) {
            // If a first segment parks, return that segment's byte count.
            heap::free(iov); return process::choose_next_context(c);
        }
        if (result < 0) { if (!total) total = result; break; }
        total += result;
        if (static_cast<uint64_t>(result) < iov[i].length) break;
    }
    heap::free(iov);
    set_result(c, total);
    return c;
}

int64_t vfs_failure(int error);

// Lift only these exact, normalized names out of the guest tree: the PTYs and
// /dev/null. In particular /dev/gpu0, other native devices, and arbitrary /dev
// paths stay under /system/linux rather than reaching the system device
// namespace.
const char* host_device_path(const char* path) {
    constexpr char prefix[] = "/system/linux/dev/";
    if (strncmp(path, prefix, sizeof(prefix) - 1) != 0) return nullptr;
    const char* name = path + sizeof(prefix) - 1;
    if (strcmp(name, "ptmx") == 0 || strcmp(name, "pts") == 0 || strcmp(name, "null") == 0 ||
        pty::is_slave_name(name)) {
        return path + sizeof("/system/linux") - 1;
    }
    return nullptr;
}

// open(path, flags, mode): a regular file under the guest root. The access
// mode, O_DIRECTORY, O_CREAT, O_EXCL, O_TRUNC, O_APPEND (every write at the
// end) and O_CLOEXEC (kept for exec, L7) are honoured; O_LARGEFILE is always
// true; a session leader can acquire a PTY unless it asks for O_NOCTTY. Any
// other flag is refused rather than half done.
int64_t linux_open(process::Process& proc, const process::SavedContext* context) {
    ProcessState* const state = descriptors_of(proc);
    if (state == nullptr) {
        return -abi::kENOMEM;
    }
    const uint64_t flags = context->rsi;
    const uint64_t honoured = abi::kOpenAccessMode | abi::kOpenCreate | abi::kOpenExclusive | abi::kOpenTruncate |
                              abi::kOpenAppend | abi::kOpenLargeFile | abi::kOpenNoCtty | abi::kOpenCloseOnExec |
                              abi::kOpenDirectory | abi::kOpenNonblock;
    if ((flags & ~honoured) != 0) {
        report_unsupported(proc, abi::kSysOpen, "open flag");
        return -abi::kEINVAL;
    }
    uint32_t open_flags = 0;
    switch (flags & abi::kOpenAccessMode) {
        case abi::kOpenReadOnly:
            open_flags = SAVANXP_OPEN_READ;
            break;
        case abi::kOpenWriteOnly:
            open_flags = SAVANXP_OPEN_WRITE;
            break;
        case abi::kOpenReadWrite:
            open_flags = SAVANXP_OPEN_READ | SAVANXP_OPEN_WRITE;
            break;
        default:
            return -abi::kEINVAL;
    }
    if ((flags & abi::kOpenCreate) != 0) {
        open_flags |= SAVANXP_OPEN_CREATE;
    }
    // Only with O_CREAT, as on Linux: alone it changes nothing for a file.
    if ((flags & (abi::kOpenCreate | abi::kOpenExclusive)) == (abi::kOpenCreate | abi::kOpenExclusive)) {
        open_flags |= SAVANXP_OPEN_EXCLUSIVE;
    }
    if ((flags & abi::kOpenTruncate) != 0) {
        open_flags |= SAVANXP_OPEN_TRUNCATE;
    }
    if ((flags & abi::kOpenAppend) != 0) {
        open_flags |= SAVANXP_OPEN_APPEND;
    }

    if (flags & abi::kOpenNonblock) open_flags |= SAVANXP_OPEN_NONBLOCK;
    vfs::PathBuffer host;
    const int64_t resolved = guest_path_from_user(proc, context->rdi, host);
    if (resolved != 0) {
        return resolved;
    }
    char controlling[12];
    const bool is_tty = strcmp(host, "/system/linux/dev/tty") == 0;
    auto* session = session_of(proc);
    if (is_tty && (!session || !pty::controlling_path(session->session, controlling))) return -abi::kENXIO;
    const char* const pty_path = is_tty ? controlling : host_device_path(host);
    const char* const path = pty_path != nullptr ? pty_path : static_cast<const char*>(host);
    // A shell's `2>/dev/null` opens with O_CREAT and O_TRUNC, which Linux
    // ignores on a device that exists; a PTY still refuses them.
    if (pty_path != nullptr && strcmp(pty_path, "/dev/null") == 0) {
        if ((open_flags & SAVANXP_OPEN_EXCLUSIVE) != 0) return -abi::kEEXIST;
        open_flags &= ~(SAVANXP_OPEN_CREATE | SAVANXP_OPEN_TRUNCATE);
    } else if (pty_path != nullptr && (flags & (abi::kOpenCreate | abi::kOpenTruncate)) != 0) {
        return -abi::kEINVAL;
    }
    if ((flags & abi::kOpenDirectory) != 0) {
        vfs::Vnode* node = nullptr;
        const int found = vfs::open(proc.credentials, path, 0, 0, node);
        if (found != 0) {
            return vfs_failure(found);
        }
        if (node->type != vfs::NodeType::directory) {
            return -abi::kENOTDIR;
        }
    }
    object::IoObject* file = nullptr;
    const sx_status opened = sx::open_file(
        proc.credentials, path, open_flags,
        static_cast<uint16_t>(context->rdx & vfs::kModePermissions & ~paths_of(proc)->mask),
        sx::open_accept_directory | (pty_path != nullptr ? sx::open_accept_device : 0u), file);
    if (opened != sx::kStatusOk) {
        return -static_cast<int64_t>(opened);
    }
    // A full handle table is the only way to fail here, which Linux calls
    // EMFILE.
    const int handle = process::install_io_object(proc, file);
    if (handle < 0) {
        return -abi::kEMFILE;
    }
    const int64_t descriptor = allocate_descriptor(
        *state, static_cast<uint64_t>(handle),
        (flags & abi::kOpenCloseOnExec) != 0 ? kDescriptorCloseOnExec : 0u);
    if (descriptor < 0) {
        (void)sx::close_handle(proc, static_cast<uint64_t>(handle));
        return -abi::kEMFILE;
    }
    if (session && session->session == proc.pid && !(flags & abi::kOpenNoCtty) &&
        !is_tty && file->kind == process::HandleKind::device && pty::is_device(file->device))
        (void)pty::claim_terminal(file->device_state, session->session, session->pgroup);
    return descriptor;
}

// close(fd).
int64_t linux_close(process::Process& proc, const process::SavedContext* context) {
    auto* d = descriptor_of(proc, context->rdi);
    if (!d) {
        return -abi::kEBADF;
    }
    const Descriptor old = *d;
    *d = {};
    if (old.handle_plus_one != kNoSocketHandle) {
        (void)sx::close_handle(proc, old.handle_plus_one - 1);
    }
    if ((old.flags & kDescriptorSocket) && old.read_handle_plus_one &&
        old.read_handle_plus_one != kNoSocketHandle && old.read_handle_plus_one != old.handle_plus_one) {
        (void)sx::close_handle(proc, old.read_handle_plus_one - 1);
    }
    return 0;
}

// lseek(fd, offset, whence). A pipe, a socket or a device has no offset.
// setgroups(size, list): Linux lets only a privileged caller replace its
// supplementary groups, and checks that before the size. initgroups calls it
// from a root process with an /etc/passwd entry, as xterm's child does.
int64_t linux_setgroups(process::Process& proc, const process::SavedContext* context) {
    if (proc.credentials.euid != 0) return -abi::kEPERM;
    const uint64_t count = context->rdi & 0xffffffffu;
    if (count > 65536) return -abi::kEINVAL;
    if (count > abi::kMaxGroups) {
        report_unsupported(proc, abi::kSysSetgroups, "more supplementary groups than musl's NGROUPS_MAX");
        return -abi::kEINVAL;
    }
    auto* state = state_of(proc);
    if (!state) return -abi::kENOMEM;
    uint32_t groups[abi::kMaxGroups];
    if (count && (!sx::validate_user_range(context->rsi, count * sizeof(uint32_t), false) ||
                  !sx::copy_from_user(groups, context->rsi, count * sizeof(uint32_t)))) {
        return -abi::kEFAULT;
    }
    memcpy(state->groups, groups, count * sizeof(uint32_t));
    state->group_count = static_cast<uint32_t>(count);
    return 0;
}

// getgroups(size, list): size 0 asks for the count; a smaller list is EINVAL.
int64_t linux_getgroups(process::Process& proc, const process::SavedContext* context) {
    const auto size = static_cast<int32_t>(context->rdi);
    if (size < 0) return -abi::kEINVAL;
    const auto* state = state_of(proc);
    const uint32_t count = state ? state->group_count : 0;
    if (size == 0) return count;
    if (static_cast<uint32_t>(size) < count) return -abi::kEINVAL;
    if (count && (!sx::validate_user_range(context->rsi, count * sizeof(uint32_t), true) ||
                  !sx::copy_to_user(context->rsi, state->groups, count * sizeof(uint32_t)))) {
        return -abi::kEFAULT;
    }
    return count;
}

// ftruncate(fd, length): the native set-file-size. Linux says EINVAL, not
// EBADF, for a descriptor that is open but not a regular file open for
// writing, and for a negative length.
int64_t linux_ftruncate(process::Process& proc, const process::SavedContext* context) {
    auto* d = descriptor_of(proc, context->rdi);
    if (!d) return -abi::kEBADF;
    const auto* file = (d->flags & kDescriptorSocket) ? nullptr
                                                      : process::io_object_of(proc, d->handle_plus_one - 1);
    if (static_cast<int64_t>(context->rsi) < 0 || !file || file->kind != process::HandleKind::vnode ||
        !file->node || file->node->type != vfs::NodeType::file || !(file->open_flags & process::open_write)) {
        return -abi::kEINVAL;
    }
    return process::set_file_size_handle(proc, d->handle_plus_one - 1, context->rsi);
}

// pread64/pwrite64(fd, buffer, count, offset): at offset, the descriptor's
// own offset untouched; on an O_APPEND descriptor pwrite64 writes at the end
// whatever the offset, as Linux does (its man page lists it as a bug).
// -ESPIPE on a socket, pipe or device, -EINVAL for a negative offset,
// -EFAULT for a buffer the process cannot reach.
int64_t linux_transfer_at(process::Process& proc, const process::SavedContext* context, bool write) {
    if (auto* d = descriptor_of(proc, context->rdi); d && (d->flags & kDescriptorSocket)) {
        return -abi::kESPIPE;
    }
    uint64_t handle = 0;
    if (!handle_of(proc, context->rdi, handle)) {
        return -abi::kEBADF;
    }
    const int64_t offset = static_cast<int64_t>(context->r10);
    if (offset < 0) {
        return -abi::kEINVAL;
    }
    size_t count = static_cast<size_t>(context->rdx);
    if (count > abi::kMaxRwCount) {
        count = abi::kMaxRwCount;
    }
    if (count != 0 && !sx::validate_user_range(context->rsi, count, !write)) {
        return -abi::kEFAULT;
    }
    return process::native_transfer_at_handle(proc, handle, context->rsi, count, static_cast<uint64_t>(offset), write,
                                              sx::AppendHandle::write_at_end);
}

// pwritev2(fd, iov, iovcnt, pos_l, pos_h, flags): pwrite64 over a vector,
// pos_l being the whole offset on x86-64. RWF_NOAPPEND writes at the offset
// even on an O_APPEND descriptor; without it such a descriptor writes at the
// end, as pwrite64 does. musl's pwrite is its consumer. Other flags, and an
// offset of -1 (the descriptor's own), are refused rather than half done.
int64_t linux_pwritev2(process::Process& proc, const process::SavedContext* context) {
    if (auto* d = descriptor_of(proc, context->rdi); d && (d->flags & kDescriptorSocket)) {
        return -abi::kESPIPE;
    }
    const uint64_t flags = context->r9;
    if ((flags & ~abi::kRwfNoAppend) != 0) {
        report_unsupported(proc, abi::kSysPwritev2, "flag");
        return -abi::kEOPNOTSUPP;
    }
    const int64_t offset = static_cast<int64_t>(context->r10);
    if (offset == -1) {
        report_unsupported(proc, abi::kSysPwritev2, "offset -1");
        return -abi::kEINVAL;
    }
    if (offset < 0) {
        return -abi::kEINVAL;
    }
    uint64_t handle = 0;
    if (!handle_of(proc, context->rdi, handle)) {
        return -abi::kEBADF;
    }
    const uint64_t count = context->rdx;
    if (count > abi::kIovMax) {
        return -abi::kEINVAL;
    }
    // Every length is checked before a byte moves, as for writev.
    abi::Iovec iov[32];
    uint64_t total = 0;
    for (uint64_t first = 0; first < count; first += 32) {
        const uint64_t n = count - first < 32 ? count - first : 32;
        if (!sx::copy_from_user(iov, context->rsi + first * sizeof(abi::Iovec), n * sizeof(abi::Iovec))) {
            return -abi::kEFAULT;
        }
        for (uint64_t index = 0; index < n; ++index) {
            if (static_cast<int64_t>(iov[index].length) < 0 || iov[index].length > abi::kMaxRwCount - total) {
                return -abi::kEINVAL;
            }
            total += iov[index].length;
        }
    }
    const sx::AppendHandle append =
        (flags & abi::kRwfNoAppend) != 0 ? sx::AppendHandle::write_at_position : sx::AppendHandle::write_at_end;
    uint64_t done = 0;
    for (uint64_t first = 0; first < count; first += 32) {
        const uint64_t n = count - first < 32 ? count - first : 32;
        if (!sx::copy_from_user(iov, context->rsi + first * sizeof(abi::Iovec), n * sizeof(abi::Iovec))) {
            return done != 0 ? static_cast<int64_t>(done) : -abi::kEFAULT;
        }
        for (uint64_t index = 0; index < n; ++index) {
            const size_t length = static_cast<size_t>(iov[index].length);
            if (length == 0) {
                continue;
            }
            if (!sx::validate_user_range(iov[index].base, length, false)) {
                return done != 0 ? static_cast<int64_t>(done) : -abi::kEFAULT;
            }
            const int result = process::native_transfer_at_handle(
                proc, handle, iov[index].base, length, static_cast<uint64_t>(offset) + done, true, append);
            if (result < 0) {
                return done != 0 ? static_cast<int64_t>(done) : result;
            }
            done += static_cast<uint64_t>(result);
            if (static_cast<size_t>(result) < length) {
                return static_cast<int64_t>(done);
            }
        }
    }
    return static_cast<int64_t>(done);
}

int64_t linux_lseek(process::Process& proc, const process::SavedContext* context) {
    if (auto* d = descriptor_of(proc, context->rdi); d && (d->flags & kDescriptorSocket)) {
        return -abi::kESPIPE;
    }
    uint64_t handle = 0;
    if (!handle_of(proc, context->rdi, handle)) {
        return -abi::kEBADF;
    }
    object::IoObject* const file = process::io_object_of(proc, handle);
    if (file == nullptr) {
        return -abi::kEBADF;
    }
    if (file->kind != process::HandleKind::vnode) {
        return -abi::kESPIPE;
    }
    sx::SeekOrigin origin = sx::SeekOrigin::start;
    switch (context->rdx) {
        case abi::kSeekSet:
            break;
        case abi::kSeekCur:
            origin = sx::SeekOrigin::current;
            break;
        case abi::kSeekEnd:
            origin = sx::SeekOrigin::end;
            break;
        default:
            return -abi::kEINVAL;
    }
    uint64_t position = 0;
    const sx_status status = sx::seek_file(*file, static_cast<int64_t>(context->rsi), origin, position);
    if (status != sx::kStatusOk) {
        return -static_cast<int64_t>(status);
    }
    return static_cast<int64_t>(position);
}

// What a VFS path operation returned, as a negative Linux error; never a
// success, even when it said nothing.
int64_t vfs_failure(int error) {
    return error > 0 ? -static_cast<int64_t>(error) : -abi::kENOENT;
}

// struct stat of a node. Times are the modification time, the only one
// recorded.
void stat_of_node(const vfs::Vnode& node, abi::Stat& out) {
    memset(&out, 0, sizeof(out));
    const vfs::Ownership owner = vfs::ownership_of(node);
    uint32_t permissions = owner.mode & vfs::kModePermissions;
    if (node.backend == vfs::Backend::volume && !node.writable) {
        permissions &= ~0222u;
    }
    if (node.backend == vfs::Backend::device) {
        out.mode = abi::kModeCharacter | permissions;
    } else if (node.type == vfs::NodeType::directory) {
        out.mode = abi::kModeDirectory | permissions;
        out.nlink = 2;
    } else if (node.type == vfs::NodeType::symlink) {
        out.mode = abi::kModeLink | 0777u;
        out.size = static_cast<int64_t>(node.size);
    } else {
        out.mode = abi::kModeRegular | permissions;
        out.size = static_cast<int64_t>(node.size);
        out.blocks = static_cast<int64_t>((node.size + 511) / 512);
    }
    if (out.nlink == 0) {
        out.nlink = 1;
    }
    out.dev = 1;
    out.ino = vfs::file_number(node);
    out.uid = owner.uid;
    out.gid = owner.gid;
    out.blksize = static_cast<int64_t>(kPage);
    out.atime_sec = static_cast<int64_t>(node.mtime);
    out.mtime_sec = static_cast<int64_t>(node.mtime);
    out.ctime_sec = static_cast<int64_t>(node.mtime);
}

int64_t copy_stat_out(uint64_t user_out, const abi::Stat& value) {
    if (!sx::validate_user_range(user_out, sizeof(value), true) || !sx::copy_to_user(user_out, &value, sizeof(value))) {
        return -abi::kEFAULT;
    }
    return 0;
}

// fstat(fd, statbuf).
int64_t linux_fstat(process::Process& proc, const process::SavedContext* context) {
    if (auto* d = descriptor_of(proc, context->rdi); d && (d->flags & kDescriptorSocket)) {
        abi::Stat value = {};
        value.nlink = 1;
        value.dev = 1;
        value.blksize = kPage;
        value.mode = abi::kModeSocket | 0777u;
        return copy_stat_out(context->rsi, value);
    }
    uint64_t handle = 0;
    if (!handle_of(proc, context->rdi, handle)) {
        return -abi::kEBADF;
    }
    object::IoObject* const file = process::io_object_of(proc, handle);
    if (file == nullptr) {
        return -abi::kEBADF;
    }
    abi::Stat value;
    if (file->node != nullptr && (file->kind == process::HandleKind::vnode ||
        (file->kind == process::HandleKind::device && pty::is_device(file->device)))) {
        stat_of_node(*file->node, value);
    } else {
        // A pipe, a socket or a device the process was handed: its type and
        // nothing more is known.
        memset(&value, 0, sizeof(value));
        value.nlink = 1;
        value.dev = 1;
        value.blksize = static_cast<int64_t>(kPage);
        value.mode = file->kind == process::HandleKind::pipe     ? abi::kModeFifo | 0600u
                     : file->kind == process::HandleKind::socket ? abi::kModeSocket | 0777u
                                                                 : abi::kModeCharacter | 0666u;
    }
    return copy_stat_out(context->rsi, value);
}

// stat(path, statbuf) and lstat: the file system has no links.
int64_t linux_stat(process::Process& proc, const process::SavedContext* context) {
    vfs::PathBuffer host;
    const int64_t resolved = guest_path_from_user(proc, context->rdi, host);
    if (resolved != 0) {
        return resolved;
    }
    // A query open: reaching the node is the whole check, as for stat.
    const char* const pty_path = host_device_path(host);
    vfs::Vnode* node = nullptr;
    const int found =
        vfs::open(proc.credentials, pty_path != nullptr ? pty_path : static_cast<const char*>(host), 0, 0, node);
    if (found != 0) {
        return vfs_failure(found);
    }
    abi::Stat value;
    stat_of_node(*node, value);
    return copy_stat_out(context->rsi, value);
}

// unlink(path). A directory is EISDIR, as on Linux; rmdir is its call.
int64_t linux_unlink(process::Process& proc, const process::SavedContext* context) {
    vfs::PathBuffer host;
    const int64_t resolved = guest_path_from_user(proc, context->rdi, host);
    if (resolved != 0) {
        return resolved;
    }
    // The name itself: a symbolic link is removed, not what it points to.
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup_nofollow(host, node);
    if (found != 0) {
        return vfs_failure(found);
    }
    if (node->type == vfs::NodeType::directory) {
        return -abi::kEISDIR;
    }
    const int removed = vfs::unlink(proc.credentials, host);
    return removed == 0 ? 0 : vfs_failure(removed);
}

// getdents64 lists through the VFS cursor without publishing what it lists
// (VFS-C slice 7); an entry that does not fit is given back to the cursor.
int64_t linux_getdents(process::Process& proc, const process::SavedContext* c) {
    uint64_t handle;
    if (!handle_of(proc, c->rdi, handle)) {
        return -abi::kEBADF;
    }
    auto* file = process::io_object_of(proc, handle);
    if (file == nullptr || file->node == nullptr || file->node->type != vfs::NodeType::directory) {
        return -abi::kENOTDIR;
    }
    const size_t capacity = c->rdx < abi::kMaxRwCount ? c->rdx : abi::kMaxRwCount;
    if (!sx::validate_user_range(c->rsi, capacity, true)) {
        return -abi::kEFAULT;
    }
    size_t total = 0;
    for (;;) {
        vfs::DirEntry entry = {};
        const int listed = vfs::read_entry(file->cursor, entry);
        if (listed != 0 || entry.name == nullptr) {
            return total ? static_cast<int64_t>(total) : (listed != 0 ? vfs_failure(listed) : 0);
        }
        const size_t length = strlen(entry.name);
        const size_t record = (abi::kDirentNameOffset + length + 1 + 7) & ~size_t(7);
        if (record > capacity - total) {
            vfs::unread_entry(file->cursor);
            return total ? static_cast<int64_t>(total) : -abi::kEINVAL;
        }
        char bytes[512]{};
        if (record > sizeof(bytes)) {
            vfs::unread_entry(file->cursor);
            return -abi::kENAMETOOLONG;
        }
        uint64_t ino = entry.number;
        int64_t offset = static_cast<int64_t>(file->offset + record);
        uint16_t size = static_cast<uint16_t>(record);
        memcpy(bytes, &ino, 8);
        memcpy(bytes + 8, &offset, 8);
        memcpy(bytes + 16, &size, 2);
        bytes[18] = entry.type == vfs::NodeType::directory ? abi::kDirentTypeDirectory
                    : entry.type == vfs::NodeType::symlink ? abi::kDirentTypeLink
                                                           : abi::kDirentTypeRegular;
        memcpy(bytes + abi::kDirentNameOffset, entry.name, length + 1);
        if (!sx::copy_to_user(c->rsi + total, bytes, record)) {
            vfs::unread_entry(file->cursor);
            return total ? static_cast<int64_t>(total) : -abi::kEFAULT;
        }
        file->offset += record;
        total += record;
    }
}

int64_t linux_chdir(process::Process& proc, const process::SavedContext* c) {
    vfs::PathBuffer host;
    int64_t result = guest_path_from_user(proc, c->rdi, host);
    if (result) {
        return result;
    }
    vfs::Vnode* node = nullptr;
    const int found = vfs::open(proc.credentials, host, 0, 0, node);
    if (found != 0) {
        return vfs_failure(found);
    }
    if (node->type != vfs::NodeType::directory) {
        return -abi::kENOTDIR;
    }
    if (!vfs::permits(proc.credentials, *node, vfs::kAccessExecute)) {
        return -abi::kEACCES;
    }
    const char* guest = static_cast<const char*>(host) + strlen("/system/linux");
    strcpy(paths_of(proc)->cwd, *guest ? guest : "/");
    return 0;
}

int64_t linux_getcwd(process::Process& proc, const process::SavedContext* c) {
    const char* cwd = paths_of(proc)->cwd;
    size_t length = strlen(cwd) + 1;
    if (c->rsi < length) {
        return -abi::kERANGE;
    }
    return sx::copy_to_user(c->rdi, cwd, length) ? static_cast<int64_t>(length) : -abi::kEFAULT;
}

// rename(old, new): within one volume, replacing what is at the new name
// (vfs::rename). A symbolic link moves itself, not what it leads to.
int64_t linux_rename(process::Process& proc, const process::SavedContext* c) {
    vfs::PathBuffer old_host;
    vfs::PathBuffer new_host;
    int64_t result = guest_path_from_user(proc, c->rdi, old_host);
    if (result == 0) {
        result = guest_path_from_user(proc, c->rsi, new_host);
    }
    if (result != 0) {
        return result;
    }
    const int renamed = vfs::rename(proc.credentials, old_host, new_host, true);
    return renamed == 0 ? 0 : vfs_failure(renamed);
}

int64_t linux_mkdir(process::Process& proc, const process::SavedContext* c) {
    vfs::PathBuffer host;
    int64_t result = guest_path_from_user(proc, c->rdi, host);
    if (result) {
        return result;
    }
    vfs::Vnode* existing = nullptr;
    const int found = vfs::open(proc.credentials, host, 0, 0, existing);
    if (found == 0) {
        return -abi::kEEXIST;
    }
    if (found != SX_ENOENT) {
        return vfs_failure(found);
    }
    vfs::Vnode* created = nullptr;
    const int made = vfs::mkdir(proc.credentials, host, c->rsi & 0777 & ~paths_of(proc)->mask, created);
    return made == 0 ? 0 : vfs_failure(made);
}

int64_t linux_dup(process::Process& proc, unsigned oldfd, int newfd, unsigned flags, unsigned minimum = 0);

// O_NONBLOCK, through fcntl(F_SETFL) or ioctl(FIONBIO): kept on the
// descriptor and on each kernel handle it names.
void set_nonblocking(process::Process& proc, Descriptor& d, bool nonblocking) {
    d.flags = (d.flags & ~kDescriptorNonblock) | (nonblocking ? kDescriptorNonblock : 0);
    const uint32_t handles[] = {d.handle_plus_one, d.read_handle_plus_one};
    for (uint32_t handle : handles) {
        if (!handle || handle == kNoSocketHandle) {
            continue;
        }
        auto* file = process::io_object_of(proc, handle - 1);
        if (file) {
            file->open_flags = (file->open_flags & ~process::open_nonblock) |
                               (nonblocking ? process::open_nonblock : 0);
        }
    }
}

int64_t linux_fcntl(process::Process& proc, const process::SavedContext* c) {
    auto* d = descriptor_of(proc, c->rdi);
    if (!d) {
        return -abi::kEBADF;
    }
    if (c->rsi == 0 || c->rsi == 1030) { // F_DUPFD / F_DUPFD_CLOEXEC
        if (c->rdx >= kMaxDescriptors) return -abi::kEINVAL;
        return linux_dup(proc, c->rdi, -1, c->rsi == 1030 ? kDescriptorCloseOnExec : 0, c->rdx);
    }
    if (c->rsi == abi::kFcntlGetFd) {
        return d->flags & kDescriptorCloseOnExec ? abi::kFdCloseOnExec : 0;
    }
    if (c->rsi == abi::kFcntlSetFd) {
        d->flags = (d->flags & ~kDescriptorCloseOnExec) |
                   (c->rdx & abi::kFdCloseOnExec ? kDescriptorCloseOnExec : 0);
        return 0;
    }
    if (c->rsi == abi::kFcntlGetFl) {
        if (d->flags & kDescriptorInet) {
            const auto* file = process::io_object_of(proc, d->handle_plus_one - 1);
            if (!file) return -abi::kEBADF;
            return abi::kOpenReadWrite | (file->open_flags & process::open_nonblock ? abi::kOpenNonblock : 0);
        }
        if (d->flags & kDescriptorSocket) {
            return abi::kOpenReadWrite | (d->flags & kDescriptorNonblock ? abi::kOpenNonblock : 0);
        }
        auto* file = process::io_object_of(proc, d->handle_plus_one - 1);
        if (!file) {
            return -abi::kEBADF;
        }
        return (file->open_flags & process::open_write
                    ? (file->open_flags & process::open_read ? abi::kOpenReadWrite
                                                             : abi::kOpenWriteOnly)
                    : abi::kOpenReadOnly) |
               (file->open_flags & process::open_nonblock ? abi::kOpenNonblock : 0) |
               (file->open_flags & process::open_append ? abi::kOpenAppend : 0) |
               abi::kOpenLargeFile;
    }
    if (c->rsi == abi::kFcntlSetFl) {
        if (c->rdx & ~(abi::kOpenAccessMode | abi::kOpenNonblock | abi::kOpenAppend | abi::kOpenLargeFile)) {
            return -abi::kEINVAL;
        }
        set_nonblocking(proc, *d, c->rdx & abi::kOpenNonblock);
        // O_APPEND changes on a regular file only; elsewhere Linux ignores it.
        if (!(d->flags & kDescriptorSocket)) {
            auto* file = process::io_object_of(proc, d->handle_plus_one - 1);
            if (file && file->kind == process::HandleKind::vnode && file->node &&
                file->node->type == vfs::NodeType::file) {
                file->open_flags = (file->open_flags & ~static_cast<uint32_t>(process::open_append)) |
                                   (c->rdx & abi::kOpenAppend ? static_cast<uint32_t>(process::open_append) : 0u);
            }
        }
        return 0;
    }
    report_unsupported(proc, abi::kSysFcntl, "fcntl command");
    return -abi::kEINVAL;
}

// Transfer one page per call (short transfers are permitted). A full blocking
// pipe parks before any byte moves; the wait hook retries the instruction.
void recheck_transfer(process::Thread& thread, uint64_t, bool) {
    auto* state = thread_state_of(thread);
    if (!state || !state->transfer_wait) {
        return;
    }
    auto* out = process::io_object_of(*thread.process, state->transfer_output);
    if (out && out->pipe && out->pipe->reader_refs &&
        process::detail::kPipeCapacity - out->pipe->size < state->transfer_count) {
        return;
    }
    state->transfer_wait = false;
    thread.context->rip -= 2;
    process::detail::complete_blocked_wait(thread, abi::kSysSendfile);
}
process::SavedContext* linux_sendfile(process::Thread& self, process::SavedContext* c) {
    auto* transfer = thread_state_of(self);
    if (transfer == nullptr) {
        set_result(c, -abi::kENOMEM);
        return c;
    }
    auto& proc = *self.process;
    uint64_t input, output;
    if (!handle_of(proc, c->rsi, input) || !handle_of(proc, c->rdi, output)) {
        set_result(c, -abi::kEBADF);
        return c;
    }
    auto* file = process::io_object_of(proc, input);
    if (!file || !(file->open_flags & SAVANXP_OPEN_READ)) {
        set_result(c, -abi::kEBADF);
        return c;
    }
    if (!file->node || file->node->type != vfs::NodeType::file) {
        set_result(c, -abi::kEINVAL);
        return c;
    }
    // The measured profile uses the open file offset. Explicit offsets arrive
    // with a consumer, rather than being silently ignored.
    if (c->rdx) {
        report_unsupported(proc, abi::kSysSendfile, "explicit offset");
        set_result(c, -abi::kEINVAL);
        return c;
    }
    if (!c->r10) {
        set_result(c, 0);
        return c;
    }
    char bytes[kPage];
    const vfs::Transfer got = vfs::read(*file->node, file->offset, bytes, c->r10 < kPage ? c->r10 : kPage);
    const size_t count = got.length;
    if (!count) {
        set_result(c, got.error ? vfs_failure(got.error) : 0);
        return c;
    }
    uint64_t page = 0;
    if (vm::map_region(proc.address_space, page, kPage, region::kRead | region::kWrite,
                       vm::RegionPlacement::anywhere) != vm::RegionStatus::ok) {
        set_result(c, -abi::kENOMEM);
        return c;
    }
    if (!sx::copy_to_user(page, bytes, count)) {
        (void)vm::unmap_regions(proc.address_space, page, kPage);
        set_result(c, -abi::kEFAULT);
        return c;
    }
    const int result = process::native_write_handle(self, output, page, count, false);
    (void)vm::unmap_regions(proc.address_space, page, kPage);
    auto* out = process::io_object_of(proc, output);
    if (result == -SX_EAGAIN && out && out->kind == process::HandleKind::pipe &&
        !(out->open_flags & process::open_nonblock)) {
        transfer->transfer_output = output;
        transfer->transfer_count = count;
        transfer->transfer_wait = true;
        self.wake_deadline_ms = 0;
        self.wait_reason = process::WaitReason::none;
        self.state = process::State::blocked_wait;
        return process::choose_next_context(c);
    }
    if (result > 0) {
        file->offset += result;
    }
    set_result(c, result);
    return c;
}

// clock_gettime(clock, timespec): what musl calls with no vDSO, for
// clock_gettime itself and for time(). CLOCK_REALTIME is the RTC's date
// carried by the monotonic clock; CLOCK_MONOTONIC is the kernel's.
int64_t linux_clock_gettime(process::Process& proc, const process::SavedContext* context) {
    uint64_t nanoseconds = 0;
    switch (context->rdi) {
        case abi::kClockRealtime:
            nanoseconds = rtc::epoch_ns();
            break;
        case abi::kClockMonotonic:
            nanoseconds = timer::monotonic_ns();
            break;
        default:
            if (context->rdi < abi::kClockLimit) {
                report_unsupported(proc, abi::kSysClockGettime, "clock");
            }
            return -abi::kEINVAL;
    }
    const abi::Timespec value{static_cast<int64_t>(nanoseconds / 1000000000ULL),
                              static_cast<int64_t>(nanoseconds % 1000000000ULL)};
    if (!sx::validate_user_range(context->rsi, sizeof(value), true) ||
        !sx::copy_to_user(context->rsi, &value, sizeof(value))) {
        return -abi::kEFAULT;
    }
    return 0;
}

// clock_getres(clock, resolution): both clocks count in nanoseconds, as Linux's
// high-resolution clocks report. A null pointer only checks the clock.
int64_t linux_clock_getres(process::Process& proc, const process::SavedContext* context) {
    if (context->rdi != abi::kClockRealtime && context->rdi != abi::kClockMonotonic) {
        if (context->rdi < abi::kClockLimit) {
            report_unsupported(proc, abi::kSysClockGetres, "clock");
        }
        return -abi::kEINVAL;
    }
    const abi::Timespec resolution{0, 1};
    if (context->rsi && (!sx::validate_user_range(context->rsi, sizeof(resolution), true) ||
                         !sx::copy_to_user(context->rsi, &resolution, sizeof(resolution)))) {
        return -abi::kEFAULT;
    }
    return 0;
}

// nanosleep(request, remaining). The kernel keeps its deadlines in
// milliseconds: the wait is rounded up, plus one, so it is never shorter than
// asked, as Linux promises. Nothing interrupts it (no signals yet), so
// `remaining` is never written.
process::SavedContext* linux_nanosleep(process::Thread& self, process::SavedContext* context) {
    abi::Timespec request{};
    if (!sx::copy_from_user(&request, context->rdi, sizeof(request))) {
        set_result(context, -abi::kEFAULT);
        return context;
    }
    if (request.seconds < 0 || request.nanoseconds < 0 || request.nanoseconds > 999999999) {
        set_result(context, -abi::kEINVAL);
        return context;
    }
    if (request.seconds == 0 && request.nanoseconds == 0) {
        set_result(context, 0);
        return context;
    }
    // A century is as good as forever, and keeps the arithmetic in range.
    constexpr int64_t kLongestSeconds = 100LL * 365 * 24 * 3600;
    const uint64_t seconds = static_cast<uint64_t>(request.seconds < kLongestSeconds ? request.seconds : kLongestSeconds);
    const uint64_t milliseconds =
        seconds * 1000u + (static_cast<uint64_t>(request.nanoseconds) + 999999u) / 1000000u + 1u;
    auto* state = thread_state_of(self);
    if (state == nullptr) {
        set_result(context, -abi::kENOMEM);
        return context;
    }
    const int result = process::sleep_via_timer(self, milliseconds);
    if (result == process::kBlockedResult) {
        state->sleep_remainder = context->rsi;
        return process::choose_next_context(context);
    }
    set_result(context, result);
    return context;
}

int64_t region_error(process::Process& proc, uint64_t number, vm::RegionStatus status) {
    switch (status) {
        case vm::RegionStatus::ok:
            return 0;
        case vm::RegionStatus::no_memory:
            return -abi::kENOMEM;
        case vm::RegionStatus::occupied:
            return -abi::kEEXIST;
        case vm::RegionStatus::io_error:
            return -abi::kEIO;
        case vm::RegionStatus::not_mapped:
            return -abi::kEFAULT;
        case vm::RegionStatus::foreign:
            report_unsupported(proc, number, "change to memory that is not an anonymous region");
            return -abi::kEINVAL;
        case vm::RegionStatus::invalid:
        default:
            return -abi::kEINVAL;
    }
}

// mmap(address, length, prot, flags, fd, offset): private anonymous memory.
int64_t linux_mmap(process::Process& proc, const process::SavedContext* context) {
    const uint64_t address = context->rdi;
    const uint64_t length = context->rsi;
    const uint64_t prot = context->rdx;
    const uint64_t flags = context->r10;
    const uint64_t offset = context->r9;
    uint64_t size = 0;
    if (length == 0 || (offset & (kPage - 1)) != 0) {
        return -abi::kEINVAL;
    }
    if (!round_to_pages(length, size)) {
        return -abi::kENOMEM;
    }
    if ((prot & ~(abi::kProtRead | abi::kProtWrite | abi::kProtExec | abi::kProtSem)) != 0) {
        return -abi::kEINVAL;
    }
    const uint64_t type = flags & abi::kMapType;
    if (type == abi::kMapShared || type == abi::kMapSharedValidate) {
        report_unsupported(proc, abi::kSysMmap, "shared mapping");
        return -abi::kEINVAL;
    }
    if (type != abi::kMapPrivate) {
        return -abi::kEINVAL;
    }
    // Flags Linux itself ignores or that change nothing here (no memory is
    // reserved ahead) pass; any other is refused rather than half done.
    const uint64_t known = abi::kMapType | abi::kMapFixed | abi::kMapAnonymous | abi::kMapFixedNoReplace |
                           abi::kMapDenyWrite | abi::kMapExecutable | abi::kMapNoReserve | abi::kMapStack;
    if ((flags & ~known) != 0) {
        report_unsupported(proc, abi::kSysMmap, "mmap flag");
        return -abi::kEINVAL;
    }
    if ((prot & abi::kProtWrite) != 0 && (prot & abi::kProtExec) != 0) {
        // W^X holds for foreign programs too (the roadmap's rule).
        report_unsupported(proc, abi::kSysMmap, "writable and executable memory");
        return -abi::kEACCES;
    }

    vm::RegionPlacement placement = vm::RegionPlacement::anywhere;
    uint64_t where = address;
    if ((flags & abi::kMapFixed) != 0) {
        placement = vm::RegionPlacement::replace;
    } else if ((flags & abi::kMapFixedNoReplace) != 0) {
        placement = vm::RegionPlacement::exact;
    }
    if (placement != vm::RegionPlacement::anywhere) {
        if ((where & (kPage - 1)) != 0) {
            return -abi::kEINVAL;
        }
        // mmap_min_addr: Linux's own floor, the same 64 KiB.
        if (where < vm::kUserFloor) {
            return -abi::kEPERM;
        }
    } else if (!round_to_pages(where, where)) {
        where = 0;
    }
    const uint8_t access = prot & (abi::kProtRead | abi::kProtWrite | abi::kProtExec);
    vm::RegionStatus status;
    if (flags & abi::kMapAnonymous) {
        status = vm::map_region(proc.address_space, where, size, access, placement);
    } else {
        uint64_t handle;
        if (!handle_of(proc, context->r8, handle)) {
            return -abi::kEBADF;
        }
        auto* file = process::io_object_of(proc, handle);
        if (!file || !(file->open_flags & process::open_read)) {
            return -abi::kEACCES;
        }
        if (!file->node || file->node->type != vfs::NodeType::file) {
            return -abi::kENODEV;
        }
        auto read = [](void* node, uint64_t position, void* buffer, size_t count) {
            return vfs::read(*static_cast<vfs::Vnode*>(node), position, buffer, count).length == count;
        };
        status = vm::map_private_file(proc.address_space, where, size, access, placement, read,
                                      file->node, file->node->size, offset);
    }
    if (status != vm::RegionStatus::ok) {
        return region_error(proc, abi::kSysMmap, status);
    }
    return static_cast<int64_t>(where);
}

int64_t linux_mprotect(process::Process& proc, const process::SavedContext* c) {
    if ((c->rdi & (kPage - 1)) ||
        (c->rdx & ~(abi::kProtRead | abi::kProtWrite | abi::kProtExec | abi::kProtSem))) {
        return -abi::kEINVAL;
    }
    if ((c->rdx & abi::kProtWrite) && (c->rdx & abi::kProtExec)) {
        return -abi::kEACCES;
    }
    uint64_t size;
    if (!round_to_pages(c->rsi, size)) {
        return -abi::kENOMEM;
    }
    if (!size) {
        return 0;
    }
    auto result = vm::protect_regions(proc.address_space, c->rdi, size,
                                      c->rdx & (abi::kProtRead | abi::kProtWrite | abi::kProtExec));
    if (result == vm::RegionStatus::not_mapped || result == vm::RegionStatus::foreign) {
        return -abi::kENOMEM;
    }
    return region_error(proc, abi::kSysMprotect, result);
}

int64_t linux_readlink(process::Process& proc, const process::SavedContext* c) {
    if (!c->rdx) {
        return -abi::kEINVAL;
    }
    vfs::PathBuffer host;
    int64_t result = guest_path_from_user(proc, c->rdi, host);
    if (result) {
        return result;
    }
    vfs::PathBuffer target;
    if (target == nullptr) {
        return -abi::kENOMEM;
    }
    size_t length = 0;
    const int read = vfs::readlink(proc.credentials, host, target, target.capacity(), length);
    if (read != 0) {
        return vfs_failure(read);
    }
    // An absolute target the guest made was stored under its root
    // (linux_symlink): it reads back as the guest wrote it.
    static const char kGuestRoot[] = "/system/linux";
    const char* shown = target;
    if (length >= sizeof(kGuestRoot) - 1 && memcmp(shown, kGuestRoot, sizeof(kGuestRoot) - 1) == 0 &&
        (length == sizeof(kGuestRoot) - 1 || shown[sizeof(kGuestRoot) - 1] == '/')) {
        shown += sizeof(kGuestRoot) - 1;
        length -= sizeof(kGuestRoot) - 1;
        if (length == 0) {
            shown = "/";
            length = 1;
        }
    }
    const size_t copied = length < c->rdx ? length : static_cast<size_t>(c->rdx);
    return sx::copy_to_user(c->rsi, shown, copied) ? static_cast<int64_t>(copied) : -abi::kEFAULT;
}

// symlink(target, path). The VFS resolves links from the system's root, so a
// guest's absolute target is stored under the guest root and readlink hands
// it back without it.
int64_t linux_symlink(process::Process& proc, const process::SavedContext* c) {
    vfs::PathBuffer target;
    vfs::PathBuffer stored;
    vfs::PathBuffer host;
    if (target == nullptr || stored == nullptr) {
        return -abi::kENOMEM;
    }
    const sx_status copied = sx::copy_user_path_from(proc, c->rdi, target, target.capacity());
    if (copied != sx::kStatusOk) {
        return copied == SX_ENAMETOOLONG ? -abi::kENAMETOOLONG : -abi::kEFAULT;
    }
    const int64_t resolved = guest_path_from_user(proc, c->rsi, host);
    if (resolved != 0) {
        return resolved;
    }
    const char* kept = target;
    if (target[0] == '/') {
        if (!process::linux_guest_path(target, stored, stored.capacity())) {
            return -abi::kENAMETOOLONG;
        }
        kept = stored;
    }
    vfs::Vnode* created = nullptr;
    const int made = vfs::symlink(proc.credentials, kept, host, created);
    return made == 0 ? 0 : vfs_failure(made);
}

// lstat(path): a symbolic link described as itself.
int64_t linux_lstat(process::Process& proc, const process::SavedContext* context) {
    vfs::PathBuffer host;
    const int64_t resolved = guest_path_from_user(proc, context->rdi, host);
    if (resolved != 0) {
        return resolved;
    }
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup_nofollow(proc.credentials, host, node);
    if (found != 0) {
        return vfs_failure(found);
    }
    abi::Stat value;
    stat_of_node(*node, value);
    return copy_stat_out(context->rsi, value);
}

// getrandom(buffer, count, flags) over the kernel generator
// (docs/kernel/RANDOM.md). GRND_NONBLOCK (1) and GRND_RANDOM (2) change
// nothing: the pool never blocks once seeded. Before that it returns EAGAIN,
// which Linux gives a non-blocking caller; only GRND_INSECURE (4), which asks
// for exactly that, falls back to the CPU's unvetted source. At most 256
// bytes per call: a short read, as Linux allows.
int64_t linux_getrandom(process::Process& proc, const process::SavedContext* c) {
    constexpr uint64_t kGrndInsecure = 4;
    if ((c->rdx & ~7ull) != 0 || (c->rdx & 6ull) == 6ull) {
        report_unsupported(proc, abi::kSysGetrandom, "getrandom flags");
        return -abi::kEINVAL;
    }
    const size_t count = c->rsi < 256 ? c->rsi : 256;
    if (!count) {
        return 0;
    }
    uint8_t bytes[256];
    if (random::seeded()) {
        (void)random::fill(bytes, count);
    } else if ((c->rdx & kGrndInsecure) != 0) {
        for (size_t index = 0; index < count; index += 8) {
            const uint64_t word = arch::random_u64();
            memcpy(bytes + index, &word, count - index < 8 ? count - index : 8);
        }
    } else {
        return -abi::kEAGAIN;
    }
    const bool copied = sx::copy_to_user(c->rdi, bytes, count);
    random_crypto::wipe(bytes, sizeof(bytes));
    return copied ? static_cast<int64_t>(count) : -abi::kEFAULT;
}

// munmap(address, length).
int64_t linux_munmap(process::Process& proc, const process::SavedContext* context) {
    const uint64_t address = context->rdi;
    uint64_t size = 0;
    if ((address & (kPage - 1)) != 0 || context->rsi == 0 || !round_to_pages(context->rsi, size)) {
        return -abi::kEINVAL;
    }
    return region_error(proc, abi::kSysMunmap, vm::unmap_regions(proc.address_space, address, size));
}

// mremap(old_address, old_length, new_length, flags, new_address).
int64_t linux_mremap(process::Process& proc, const process::SavedContext* context) {
    const uint64_t address = context->rdi;
    const uint64_t flags = context->r10;
    if ((flags & ~(abi::kMremapMayMove | abi::kMremapFixed | abi::kMremapDontUnmap)) != 0) {
        return -abi::kEINVAL;
    }
    if ((flags & (abi::kMremapFixed | abi::kMremapDontUnmap)) != 0) {
        report_unsupported(proc, abi::kSysMremap, "MREMAP_FIXED or MREMAP_DONTUNMAP");
        return -abi::kEINVAL;
    }
    uint64_t old_size = 0;
    uint64_t new_size = 0;
    if ((address & (kPage - 1)) != 0 || !round_to_pages(context->rsi, old_size) ||
        !round_to_pages(context->rdx, new_size) || old_size == 0 || new_size == 0) {
        return -abi::kEINVAL;
    }
    uint64_t moved_to = 0;
    const vm::RegionStatus status = vm::remap_region(proc.address_space, address, old_size, new_size,
                                                     (flags & abi::kMremapMayMove) != 0, moved_to);
    if (status != vm::RegionStatus::ok) {
        return region_error(proc, abi::kSysMremap, status);
    }
    return static_cast<int64_t>(moved_to);
}

// brk(address): the break moves to `address` when it can, and the call
// answers where the break is, as Linux's does; a failure is the old value.
// The break starts at the end of the image, and its pages are an anonymous
// region like any other, made and taken as it moves.
int64_t linux_brk(process::Process& proc, const process::SavedContext* context) {
    ProcessState* const state = state_of(proc);
    if (state == nullptr) {
        return 0;
    }
    if (state->break_start == 0) {
        state->break_start = proc.address_space.image_end;
        state->break_current = state->break_start;
    }
    const uint64_t requested = context->rdi;
    const uint64_t current = state->break_current;
    uint64_t old_top = 0;
    uint64_t new_top = 0;
    if (requested < state->break_start || !round_to_pages(current, old_top) ||
        !round_to_pages(requested, new_top)) {
        return static_cast<int64_t>(current);
    }
    if (new_top < old_top) {
        if (vm::unmap_regions(proc.address_space, new_top, old_top - new_top) != vm::RegionStatus::ok) {
            return static_cast<int64_t>(current);
        }
    } else if (new_top > old_top) {
        uint64_t at = old_top;
        if (vm::map_region(proc.address_space, at, new_top - old_top, region::kRead | region::kWrite,
                           vm::RegionPlacement::exact) != vm::RegionStatus::ok) {
            return static_cast<int64_t>(current);
        }
    }
    state->break_current = requested;
    return static_cast<int64_t>(requested);
}

// arch_prctl(code, address): the thread pointer musl's start-up sets.
int64_t linux_arch_prctl(process::Thread& self, const process::SavedContext* context) {
    if (context->rdi != abi::kArchSetFs) {
        report_unsupported(*self.process, abi::kSysArchPrctl, "arch_prctl code");
        return -abi::kEINVAL;
    }
    // Linux's answer to a base outside the user half.
    return process::set_thread_base(self, SXN_THREAD_BASE_FS, context->rsi) == 0 ? 0 : -abi::kEPERM;
}

// set_tid_address(pointer). The answer is the thread's id. A Linux process
// has one thread until clone (L7), and on Linux that one's id is the
// process's.
int64_t linux_set_tid_address(process::Thread& self, const process::SavedContext* context) {
    ThreadState* const state = thread_state_of(self);
    if (state != nullptr) {
        state->clear_child_tid = context->rdi;
    }
    return static_cast<int64_t>(self.process->pid);
}

// Local streams use a named port's two pipes. An IPv4 socket directly
// owns one bidirectional handle in the network core.
int64_t linux_socket(process::Process& proc, const process::SavedContext* c) {
    const bool ipv4 = c->rdi == abi::kAfInet;
    if (c->rdi != abi::kAfUnix && !ipv4) {
        report_unsupported(proc, abi::kSysSocket, "socket family");
        return -abi::kEAFNOSUPPORT;
    }
    const uint64_t type = c->rsi & ~(abi::kSockCloseOnExec | abi::kSockNonblock);
    const bool udp = ipv4 && type == abi::kSockDgram;
    const uint64_t protocol = ipv4 ? (udp ? abi::kIpProtoUdp : abi::kIpProtoTcp) : 0;
    if ((!udp && type != abi::kSockStream) || (c->rdx && c->rdx != protocol)) {
        return -abi::kEPROTONOSUPPORT;
    }
    auto* state = descriptors_of(proc);
    if (!state) {
        return -abi::kENOMEM;
    }
    const uint32_t flags = kDescriptorSocket |
        (c->rsi & abi::kSockCloseOnExec ? kDescriptorCloseOnExec : 0) |
        (c->rsi & abi::kSockNonblock ? kDescriptorNonblock : 0);
    if (!ipv4) {
        const int64_t fd = allocate_descriptor(*state, kNoSocketHandle - 1, flags);
        return fd < 0 ? -abi::kEMFILE : fd;
    }

    net::Socket* socket = nullptr;
    const int result = net::create_socket(SAVANXP_AF_INET,
        udp ? SAVANXP_SOCK_DGRAM : SAVANXP_SOCK_STREAM, 0, socket, true);
    if (result < 0) return result;
    auto* file = process::detail::allocate_io_object();
    if (!file) {
        net::close_socket(socket);
        return -abi::kENOMEM;
    }
    file->kind = process::HandleKind::socket;
    file->open_flags = process::open_read | process::open_write |
        (c->rsi & abi::kSockNonblock ? process::open_nonblock : 0);
    file->socket = socket;
    file->header.destroy = process::detail::destroy_io_object;
    const int handle = process::install_io_object(proc, file);
    if (handle < 0) {
        net::close_socket(socket);
        return -abi::kEMFILE;
    }
    const int64_t fd = allocate_descriptor(*state, handle, flags | kDescriptorInet | (udp ? kDescriptorUdp : 0));
    if (fd < 0) {
        (void)sx::close_handle(proc, handle);
        return -abi::kEMFILE;
    }
    state->descriptors[fd].read_handle_plus_one = handle + 1;
    return fd;
}

Descriptor* socket_of(process::Process& proc, uint64_t fd, int64_t& error) {
    auto* d = descriptor_of(proc, fd);
    error = d ? -abi::kENOTSOCK : -abi::kEBADF;
    return d && (d->flags & kDescriptorSocket) ? d : nullptr;
}

// Only the measured X display paths are registered. Abstract names deliberately
// return ECONNREFUSED, so libxcb retries the pathname as in the Linux profile.
int64_t linux_connect(process::Process& proc, const process::SavedContext* c) {
    int64_t error;
    auto* d = socket_of(proc, c->rdi, error);
    if (!d) {
        return error;
    }
    if (d->handle_plus_one != kNoSocketHandle || d->shutdown) {
        return -abi::kEISCONN;
    }
    if (c->rdx <= abi::kSockaddrFamilySize || c->rdx > abi::kSockaddrUnSize) {
        return -abi::kEINVAL;
    }
    unsigned char address[abi::kSockaddrUnSize] = {};
    if (!sx::copy_from_user(address, c->rsi, c->rdx)) {
        return -abi::kEFAULT;
    }
    // sun_family is a little-endian 16-bit AF_UNIX.
    if (address[0] != abi::kAfUnix || address[1]) {
        return -abi::kEAFNOSUPPORT;
    }
    if (!address[abi::kSockaddrFamilySize]) {
        return -abi::kECONNREFUSED;
    }
    const char* path = reinterpret_cast<const char*>(address + abi::kSockaddrFamilySize);
    const char prefix[] = "/tmp/.X11-unix/X";
    // The display digit follows the prefix; a longer address must end right after it.
    constexpr uint64_t kDigit = sizeof(prefix) - 1;
    constexpr uint64_t kNamed = abi::kSockaddrFamilySize + kDigit + 1;
    if (c->rdx < kNamed || strncmp(path, prefix, kDigit) ||
        (path[kDigit] != '0' && path[kDigit] != '1') || (c->rdx > kNamed && path[kDigit + 1])) {
        return -abi::kENOENT;
    }
    const uint8_t display = path[kDigit] - '0';
    int32_t handles[2];
    // A desktop service may run as the caller's user, or as the system.
    auto* service = object::find_port(display ? "x11d.1" : "x11d.0");
    if (service && !cred::acts_as_system(service->creator) &&
        service->creator.euid != proc.credentials.euid) {
        return -abi::kEACCES;
    }
    const int result = process::connect_port(proc, display ? "x11d.1" : "x11d.0", handles);
    if (result) {
        return result == -SX_ENOENT ? -abi::kECONNREFUSED : result;
    }
    d->handle_plus_one = handles[0] + 1;
    d->read_handle_plus_one = handles[1] + 1;
    d->display = display;
    if (d->flags & kDescriptorNonblock) {
        process::io_object_of(proc, handles[0])->open_flags |= process::open_nonblock;
        process::io_object_of(proc, handles[1])->open_flags |= process::open_nonblock;
    }
    return 0;
}

// A Linux sockaddr_in has little-endian family and network-order port and address.
int read_ipv4_endpoint(uint64_t user, uint64_t length, savanxp_sockaddr_in& endpoint) {
    if (length < abi::kSockaddrInSize) return -abi::kEINVAL;
    uint8_t address[abi::kSockaddrInSize];
    if (!sx::copy_from_user(address, user, sizeof(address))) return -abi::kEFAULT;
    if (address[0] != abi::kAfInet || address[1]) return -abi::kEAFNOSUPPORT;
    endpoint.port = (static_cast<uint16_t>(address[2]) << 8) | address[3];
    endpoint.ipv4 = (static_cast<uint32_t>(address[4]) << 24) |
        (static_cast<uint32_t>(address[5]) << 16) | (static_cast<uint32_t>(address[6]) << 8) | address[7];
    return 0;
}

bool write_ipv4_endpoint(uint64_t user, uint32_t bytes, const savanxp_sockaddr_in& endpoint) {
    const uint8_t address[abi::kSockaddrInSize] = {
        abi::kAfInet, 0, static_cast<uint8_t>(endpoint.port >> 8), static_cast<uint8_t>(endpoint.port),
        static_cast<uint8_t>(endpoint.ipv4 >> 24), static_cast<uint8_t>(endpoint.ipv4 >> 16),
        static_cast<uint8_t>(endpoint.ipv4 >> 8), static_cast<uint8_t>(endpoint.ipv4),
    };
    return !bytes || sx::copy_to_user(user, address, bytes);
}

object::IoObject* udp_file(process::Process& proc, uint64_t fd, int64_t& error, uint64_t& handle) {
    auto* d = socket_of(proc, fd, error);
    if (!d) return nullptr;
    error = -abi::kEOPNOTSUPP;
    if (!(d->flags & kDescriptorUdp)) return nullptr;
    handle = d->handle_plus_one - 1;
    error = -abi::kEBADF;
    return process::io_object_of(proc, handle);
}

int64_t linux_bind(process::Process& proc, const process::SavedContext* c) {
    int64_t error;
    uint64_t handle;
    auto* file = udp_file(proc, c->rdi, error, handle);
    if (!file) {
        if (error == -abi::kEOPNOTSUPP) report_unsupported(proc, abi::kSysBind, "bind on a stream socket");
        return error;
    }
    savanxp_sockaddr_in endpoint = {};
    const int parsed = read_ipv4_endpoint(c->rsi, c->rdx, endpoint);
    if (parsed) return parsed;
    // Linux refuses a second bind of one socket with EINVAL; EADDRINUSE is
    // for a port another socket holds, or none left to choose.
    if (net::socket_bound(file->socket)) return -abi::kEINVAL;
    const int result = net::bind_ipv4(file->socket, endpoint);
    return result == -SX_EBUSY || result == -SX_ENOSPC ? -abi::kEADDRINUSE : result;
}

// send() and sendto() on a stream are a write; MSG_DONTWAIT makes that one
// call nonblocking. TCP ignores a destination, as Linux does; a connected
// local stream refuses one with EISCONN. Nothing raises SIGPIPE yet, so
// MSG_NOSIGNAL changes nothing.
process::SavedContext* linux_stream_send(process::Thread& self, process::SavedContext* c,
                                         const Descriptor& d) {
    if (c->r10 & ~(abi::kMsgNoSignal | abi::kMsgDontWait)) {
        report_unsupported(*self.process, abi::kSysSendto, "stream send flags");
        set_result(c, -abi::kEOPNOTSUPP);
        return c;
    }
    if (!(d.flags & kDescriptorInet) && c->r8 && d.read_handle_plus_one) {
        set_result(c, -abi::kEISCONN);
        return c;
    }
    if (!(c->r10 & abi::kMsgDontWait)) return linux_write(self, c);
    auto* file = d.handle_plus_one && d.handle_plus_one != kNoSocketHandle
                     ? process::io_object_of(*self.process, d.handle_plus_one - 1)
                     : nullptr;
    if (!file) return linux_write(self, c);
    const uint32_t old_flags = file->open_flags;
    file->open_flags |= process::open_nonblock;
    auto* next = linux_write(self, c);
    file->open_flags = old_flags;
    return next;
}

process::SavedContext* linux_sendto(process::Thread& self, process::SavedContext* c) {
    int64_t error;
    if (auto* d = socket_of(*self.process, c->rdi, error); d && !(d->flags & kDescriptorUdp))
        return linux_stream_send(self, c, *d);
    uint64_t handle;
    auto* file = udp_file(*self.process, c->rdi, error, handle);
    if (!file) {
        set_result(c, error);
        return c;
    }
    // UDP itself refuses MSG_OOB; any other flag is one SSLX lacks.
    if (c->r10 & ~(abi::kMsgNoSignal | abi::kMsgDontWait)) {
        if (c->r10 & ~(abi::kMsgNoSignal | abi::kMsgDontWait | abi::kMsgOob))
            report_unsupported(*self.process, abi::kSysSendto, "datagram send flags");
        set_result(c, -abi::kEOPNOTSUPP);
        return c;
    }
    if (c->rdx > net::kMaxUdpPayload) {
        set_result(c, -abi::kEMSGSIZE);
        return c;
    }
    if (!c->r8) {
        set_result(c, -abi::kEDESTADDRREQ);
        return c;
    }
    savanxp_sockaddr_in endpoint = {};
    const int parsed = read_ipv4_endpoint(c->r8, c->r9, endpoint);
    if (parsed || (c->rdx && !sx::validate_user_range(c->rsi, c->rdx, false))) {
        set_result(c, parsed ? parsed : -abi::kEFAULT);
        return c;
    }
    const int result = net::sendto_ipv4(file->socket, c->rsi, c->rdx, endpoint);
    if (result == -abi::kEAGAIN && !(c->r10 & abi::kMsgDontWait) &&
        park_inet_io(self, c->rdi, handle, abi::kPollOut)) return process::choose_next_context(c);
    set_result(c, result);
    return c;
}

process::SavedContext* linux_udp_receive(process::Thread& self, process::SavedContext* c,
                                        bool message, uint64_t handle) {
    auto* file = process::io_object_of(*self.process, handle);
    if (!file) {
        set_result(c, -abi::kEBADF);
        return c;
    }
    const uint64_t flags = message ? c->rdx : c->r10;
    if (flags & ~(abi::kMsgDontWait | abi::kMsgTrunc)) {
        set_result(c, -abi::kEOPNOTSUPP);
        return c;
    }
    abi::Message header = {};
    abi::Iovec buffer = {c->rsi, c->rdx};
    uint64_t peer_address = c->r8;
    uint32_t capacity = 0;
    if (message) {
        if (!sx::validate_user_range(c->rsi, sizeof(header), true) ||
            !sx::copy_from_user(&header, c->rsi, sizeof(header))) {
            set_result(c, -abi::kEFAULT);
            return c;
        }
        if (header.iov_count != 1) {
            set_result(c, -abi::kEOPNOTSUPP);
            return c;
        }
        if (!sx::copy_from_user(&buffer, header.iov, sizeof(buffer))) {
            set_result(c, -abi::kEFAULT);
            return c;
        }
        peer_address = header.name;
        capacity = header.name_length;
    } else if (peer_address && (!sx::validate_user_range(c->r9, sizeof(capacity), true) ||
                               !sx::copy_from_user(&capacity, c->r9, sizeof(capacity)))) {
        set_result(c, -abi::kEFAULT);
        return c;
    }
    const uint32_t copied = capacity < abi::kSockaddrInSize ? capacity : abi::kSockaddrInSize;
    if (buffer.length > abi::kMaxRwCount) buffer.length = abi::kMaxRwCount;
    if ((buffer.length && !sx::validate_user_range(buffer.base, buffer.length, true)) ||
        (peer_address && copied && !sx::validate_user_range(peer_address, copied, true))) {
        set_result(c, -abi::kEFAULT);
        return c;
    }
    savanxp_sockaddr_in peer = {};
    size_t packet_size = 0;
    const int result = net::recvfrom_ipv4(file->socket, buffer.base, buffer.length, &peer, 0, true,
                                          &packet_size);
    if (result == -abi::kEAGAIN && !(flags & abi::kMsgDontWait) &&
        park_inet_io(self, c->rdi, handle, abi::kPollIn)) return process::choose_next_context(c);
    if (result < 0) {
        set_result(c, result);
        return c;
    }
    if (peer_address && !write_ipv4_endpoint(peer_address, copied, peer)) {
        set_result(c, -abi::kEFAULT);
        return c;
    }
    const uint32_t peer_size = peer_address ? abi::kSockaddrInSize : 0;
    if (message) {
        header.name_length = peer_size;
        header.control_length = 0;
        header.flags = packet_size > static_cast<size_t>(result) ? abi::kMsgTrunc : 0;
        if (!sx::copy_to_user(c->rsi, &header, sizeof(header))) {
            set_result(c, -abi::kEFAULT);
            return c;
        }
    } else if (peer_address && !sx::copy_to_user(c->r9, &peer_size, sizeof(peer_size))) {
        set_result(c, -abi::kEFAULT);
        return c;
    }
    set_result(c, flags & abi::kMsgTrunc ? static_cast<int64_t>(packet_size) : result);
    return c;
}

process::SavedContext* linux_connect_dispatch(process::Thread& self, process::SavedContext* c) {
    auto& proc = *self.process;
    auto* d = descriptor_of(proc, c->rdi);
    if (!d || !(d->flags & kDescriptorInet)) {
        set_result(c, linux_connect(proc, c));
        return c;
    }
    if (d->flags & kDescriptorUdp) {
        set_result(c, -abi::kEOPNOTSUPP);
        return c;
    }
    const uint64_t handle = d->handle_plus_one - 1;
    auto* file = process::io_object_of(proc, handle);
    auto* state = thread_state_of(self);
    if (!file || !state) {
        set_result(c, file ? -abi::kENOMEM : -abi::kEBADF);
        return c;
    }
    savanxp_sockaddr_in address = {};
    const int parsed = read_ipv4_endpoint(c->rsi, c->rdx, address);
    if (parsed) {
        set_result(c, parsed);
        return c;
    }
    const int previous = net::socket_status(file->socket);
    if (previous == 0 || previous == -abi::kEAGAIN) {
        set_result(c, previous == 0 ? -abi::kEISCONN : -abi::kEALREADY);
        return c;
    }
    const int status = net::connect_ipv4(file->socket, address.ipv4, address.port, 0, true);
    if (status != -abi::kEAGAIN) {
        set_result(c, status);
        return c;
    }
    // A nonblocking caller learns the result from poll (POLLOUT, or POLLERR)
    // and getsockopt(SO_ERROR), as on Linux.
    if (file->open_flags & process::open_nonblock) {
        set_result(c, -abi::kEINPROGRESS);
        return c;
    }
    process::clear_wait_state(self);
    state->inet_handle = handle;
    state->tcp_connect_wait = true;
    self.state = process::State::blocked_wait;
    return process::choose_next_context(c);
}

// Copies as much of an address as the caller's length allows and stores the
// full length, as getsockname and getpeername do on Linux.
int64_t copy_socket_address(uint64_t user_address, uint64_t user_length, const void* address,
                            uint32_t length) {
    uint32_t capacity;
    if (!sx::validate_user_range(user_length, sizeof(capacity), true) ||
        !sx::copy_from_user(&capacity, user_length, sizeof(capacity))) {
        return -abi::kEFAULT;
    }
    if (static_cast<int32_t>(capacity) < 0) return -abi::kEINVAL;
    const uint32_t copied = capacity < length ? capacity : length;
    if ((copied && !sx::copy_to_user(user_address, address, copied)) ||
        !sx::copy_to_user(user_length, &length, sizeof(length))) {
        return -abi::kEFAULT;
    }
    return 0;
}

int64_t copy_ipv4_address(uint64_t user_address, uint64_t user_length, const savanxp_sockaddr_in& endpoint) {
    const uint8_t address[abi::kSockaddrInSize] = {
        abi::kAfInet, 0, static_cast<uint8_t>(endpoint.port >> 8), static_cast<uint8_t>(endpoint.port),
        static_cast<uint8_t>(endpoint.ipv4 >> 24), static_cast<uint8_t>(endpoint.ipv4 >> 16),
        static_cast<uint8_t>(endpoint.ipv4 >> 8), static_cast<uint8_t>(endpoint.ipv4),
    };
    return copy_socket_address(user_address, user_length, address, sizeof(address));
}

// getsockname: an IPv4 socket's bound address and port (the interface's
// address once a stream has reached for a peer); a local stream is never
// bound to a name, so it is the family alone.
int64_t linux_getsockname(process::Process& proc, const process::SavedContext* c) {
    int64_t error;
    auto* d = socket_of(proc, c->rdi, error);
    if (!d) return error;
    if (d->flags & kDescriptorInet) {
        auto* file = process::io_object_of(proc, d->handle_plus_one - 1);
        savanxp_sockaddr_in endpoint = {};
        if (!file || !net::socket_local_endpoint(file->socket, endpoint)) return -abi::kEBADF;
        return copy_ipv4_address(c->rsi, c->rdx, endpoint);
    }
    const uint8_t family[abi::kSockaddrFamilySize] = {abi::kAfUnix, 0};
    return copy_socket_address(c->rsi, c->rdx, family, sizeof(family));
}

int64_t linux_getpeername(process::Process& proc, const process::SavedContext* c) {
    int64_t error;
    auto* d = socket_of(proc, c->rdi, error);
    if (!d) {
        return error;
    }
    if (d->flags & kDescriptorInet) {
        auto* file = process::io_object_of(proc, d->handle_plus_one - 1);
        savanxp_sockaddr_in endpoint = {};
        if (!file) return -abi::kEBADF;
        if (!net::socket_remote_endpoint(file->socket, endpoint)) return -abi::kENOTCONN;
        return copy_ipv4_address(c->rsi, c->rdx, endpoint);
    }
    if (!d->read_handle_plus_one) {
        return -abi::kENOTCONN;
    }
    uint32_t capacity;
    if (!sx::copy_from_user(&capacity, c->rdx, sizeof(capacity)) ||
        !sx::validate_user_range(c->rdx, sizeof(capacity), true)) {
        return -abi::kEFAULT;
    }
    // The family, the 17-byte display path and its NUL.
    unsigned char address[20] = {abi::kAfUnix, 0};
    memcpy(address + 2, "/tmp/.X11-unix/X0", 17);
    address[18] += d->display;
    const uint32_t length = 20;
    const uint32_t copied = capacity < length ? capacity : length;
    if ((copied && !sx::copy_to_user(c->rsi, address, copied)) ||
        !sx::copy_to_user(c->rdx, &length, sizeof(length))) {
        return -abi::kEFAULT;
    }
    return 0;
}

int64_t linux_getsockopt(process::Process& proc, const process::SavedContext* c) {
    int64_t error;
    auto* d = socket_of(proc, c->rdi, error);
    if (!d) return error;
    if ((d->flags & kDescriptorInet) && (c->rsi != abi::kSolSocket ||
                                         (c->rdx != abi::kSoType && c->rdx != abi::kSoError))) {
        report_unsupported(proc, abi::kSysGetsockopt, "IPv4 socket option");
        return -abi::kENOPROTOOPT;
    }
    if (c->rsi != abi::kSolSocket ||
        (c->rdx != abi::kSoSndbuf && c->rdx != abi::kSoType && c->rdx != abi::kSoError)) {
        report_unsupported(proc, abi::kSysGetsockopt, "socket option");
        return -abi::kENOPROTOOPT;
    }
    uint32_t capacity;
    if (!sx::copy_from_user(&capacity, c->r8, sizeof(capacity)) ||
        !sx::validate_user_range(c->r8, sizeof(capacity), true)) {
        return -abi::kEFAULT;
    }
    const uint32_t length = capacity < 4 ? capacity : 4;
    int value = c->rdx == abi::kSoSndbuf
                    ? process::detail::kPipeCapacity
                    : (c->rdx == abi::kSoType ? static_cast<int>(d->flags & kDescriptorUdp ? abi::kSockDgram : abi::kSockStream) : 0);
    // SO_ERROR on IPv4: the error that ended a connection or its attempt,
    // 0 while it is pending, connected, or never tried. The kernel keeps
    // the error (Linux clears it here), so reading it twice gives it twice.
    if (c->rdx == abi::kSoError && (d->flags & kDescriptorInet)) {
        auto* file = process::io_object_of(proc, d->handle_plus_one - 1);
        if (!file) return -abi::kEBADF;
        const int status = net::socket_status(file->socket);
        value = status < 0 && status != -abi::kEAGAIN && status != -abi::kEINVAL ? -status : 0;
    }
    if ((length && !sx::copy_to_user(c->r10, &value, length)) ||
        !sx::copy_to_user(c->r8, &length, sizeof(length))) {
        return -abi::kEFAULT;
    }
    return 0;
}

// setsockopt: TCP_NODELAY on an IPv4 stream. The kernel's TCP sends each
// segment as soon as it is written (one in flight, no Nagle delay), so either
// value leaves nothing to change. Every other option is refused and logged.
int64_t linux_setsockopt(process::Process& proc, const process::SavedContext* c) {
    int64_t error;
    auto* d = socket_of(proc, c->rdi, error);
    if (!d) return error;
    const bool tcp = (d->flags & kDescriptorInet) && !(d->flags & kDescriptorUdp);
    if (!tcp || c->rsi != abi::kSolTcp || c->rdx != abi::kTcpNodelay) {
        report_unsupported(proc, abi::kSysSetsockopt, "socket option");
        return -abi::kENOPROTOOPT;
    }
    int32_t value;
    if (static_cast<int32_t>(c->r8) < static_cast<int32_t>(sizeof(value))) return -abi::kEINVAL;
    if (!sx::copy_from_user(&value, c->r10, sizeof(value))) return -abi::kEFAULT;
    return 0;
}

int64_t linux_shutdown(process::Process& proc, const process::SavedContext* c) {
    int64_t error;
    auto* d = socket_of(proc, c->rdi, error);
    if (!d) {
        return error;
    }
    if (c->rsi > abi::kShutReadWrite) {
        return -abi::kEINVAL;
    }
    if (d->flags & kDescriptorInet) {
        report_unsupported(proc, c->rax, "IPv4 shutdown");
        return -abi::kENOSYS;
    }
    if (!d->read_handle_plus_one) {
        return -abi::kENOTCONN;
    }
    // Publish the new state before releasing: pipe closure may recheck polls.
    const uint32_t old_read = d->read_handle_plus_one;
    const uint32_t old_write = d->handle_plus_one;
    if (c->rsi != abi::kShutWrite) {
        d->shutdown |= kShutdownRead;
        d->read_handle_plus_one = kNoSocketHandle;
    }
    if (c->rsi != abi::kShutRead) {
        d->shutdown |= kShutdownWrite;
        d->handle_plus_one = kNoSocketHandle;
    }
    if (c->rsi != abi::kShutWrite && old_read != kNoSocketHandle) {
        (void)sx::close_handle(proc, old_read - 1);
    }
    if (c->rsi != abi::kShutRead && old_write != kNoSocketHandle) {
        (void)sx::close_handle(proc, old_write - 1);
    }
    return 0;
}

int64_t linux_access(process::Process& proc, const process::SavedContext* c) {
    if (c->rsi & ~7ull) {
        return -abi::kEINVAL;
    }
    vfs::PathBuffer host;
    const int64_t result = guest_path_from_user(proc, c->rdi, host);
    if (result) {
        return result;
    }
    vfs::Vnode* node = nullptr;
    const int found = vfs::open(proc.credentials, host, 0, 0, node);
    if (found != 0) {
        return vfs_failure(found);
    }
    return vfs::may_access(proc.credentials, host, c->rsi) ? 0 : -abi::kEACCES;
}

// Resource limits: what SSLX really enforces, the same for every process.
// RLIMIT_NOFILE is the descriptor table, RLIMIT_STACK the main thread's stack
// reservation, RLIMIT_CORE zero (no core files); the rest are not limited.
// Python's subprocess closes descriptors up to RLIMIT_NOFILE, and musl's
// sysconf reads an uninitialized struct when getrlimit fails. The limits
// cannot change: setting the values in force is accepted, any other valid
// one is -EPERM.
constexpr unsigned kRlimitStack = 3, kRlimitCore = 4, kRlimitNofile = 7, kRlimitCount = 16;
constexpr uint64_t kRlimInfinity = ~0ull;

struct Rlimit {
    uint64_t current;
    uint64_t maximum;
};

Rlimit limit_of(unsigned resource) {
    if (resource == kRlimitNofile) return {kMaxDescriptors, kMaxDescriptors};
    if (resource == kRlimitStack) {
        const uint64_t bytes = vm::kUserStackPages * memory::kPageSize;
        return {bytes, bytes};
    }
    if (resource == kRlimitCore) return {0, 0};
    return {kRlimInfinity, kRlimInfinity};
}

// prlimit64(pid, resource, new, old), and getrlimit/setrlimit as its two
// halves for the calling process.
int64_t linux_prlimit(process::Process& proc, uint64_t pid, uint64_t resource, uint64_t wanted, uint64_t old) {
    if (pid != 0 && pid != proc.pid) return process::find(static_cast<uint32_t>(pid)) ? -abi::kEPERM : -abi::kESRCH;
    if (resource >= kRlimitCount) return -abi::kEINVAL;
    const Rlimit now = limit_of(static_cast<unsigned>(resource));
    if (wanted) {
        Rlimit asked;
        if (!sx::copy_from_user(&asked, wanted, sizeof(asked))) return -abi::kEFAULT;
        if (asked.current > asked.maximum) return -abi::kEINVAL;
        if (asked.current != now.current || asked.maximum != now.maximum) return -abi::kEPERM;
    }
    if (old && !sx::copy_to_user(old, &now, sizeof(now))) return -abi::kEFAULT;
    return 0;
}

// sysinfo: uptime, physical memory in pages of mem_unit bytes, and the
// processes alive. SavanXP has no load average, swap, shared or buffer
// accounting, so those are zero.
int64_t linux_sysinfo(const process::SavedContext* c) {
    abi::Sysinfo info = {};
    info.uptime = static_cast<int64_t>(process::current_uptime_ms() / 1000);
    info.totalram = memory::total_page_count();
    info.freeram = memory::free_page_count();
    info.mem_unit = memory::kPageSize;
    uint32_t alive = 0;
    process::visit_processes([](process::Process& proc, void* arg) {
        if (proc.life == process::Lifecycle::alive) ++*static_cast<uint32_t*>(arg);
    }, &alive);
    info.procs = static_cast<uint16_t>(alive);
    return sx::copy_to_user(c->rdi, &info, sizeof(info)) ? 0 : -abi::kEFAULT;
}

int64_t linux_uname(const process::SavedContext* c) {
    char names[6][65] = {};
    strcpy(names[0], "Linux");
    strcpy(names[1], "savanxp");
    strcpy(names[2], SAVANXP_VERSION_STRING "-sslx");
    strcpy(names[3], "Savan Subsystem for Linux");
    strcpy(names[4], "x86_64");
    strcpy(names[5], "(none)");
    return sx::copy_to_user(c->rdi, names, sizeof(names)) ? 0 : -abi::kEFAULT;
}

int evaluate_poll(process::Thread& self, ThreadState& state) {
    int ready = 0;
    for (uint32_t i = 0; i < state.poll_count; ++i) {
        auto& p = state.poll_entries[i];
        p.revents = 0;
        if (p.fd < 0) {
            continue;
        }
        auto* d = descriptor_of(*self.process, p.fd);
        if (!d) {
            p.revents = abi::kPollNval;
        } else if ((d->flags & kDescriptorSocket) && !(d->flags & kDescriptorInet)) {
            auto* input = d->read_handle_plus_one && d->read_handle_plus_one != kNoSocketHandle
                              ? process::io_object_of(*self.process, d->read_handle_plus_one - 1)
                              : nullptr;
            auto* output = d->handle_plus_one != kNoSocketHandle
                               ? process::io_object_of(*self.process, d->handle_plus_one - 1)
                               : nullptr;
            // POLLHUP on the input means the peer will never write again.
            // A missing output reader is POLLERR, not a read hangup.
            if (input) {
                p.revents |= process::detail::poll_open_file(input, p.events & abi::kPollIn);
            }
            if (output) {
                p.revents |= process::detail::poll_open_file(output, p.events & abi::kPollOut) &
                             abi::kPollOut;
                if (!output->pipe->reader_refs) {
                    p.revents |= abi::kPollErr;
                }
            }
            if (d->shutdown & kShutdownRead) {
                p.revents |= (p.events & abi::kPollIn);
            }
            if (d->shutdown & kShutdownWrite) {
                p.revents |= (p.events & abi::kPollOut);
            }
            if (d->shutdown == (kShutdownRead | kShutdownWrite)) {
                p.revents |= abi::kPollHup;
            }
            if (!d->read_handle_plus_one) {
                p.revents |= abi::kPollHup;
            }
        } else {
            p.revents = process::detail::poll_open_file(
                process::io_object_of(*self.process, d->handle_plus_one - 1), p.events);
        }
        if (p.revents) {
            ++ready;
        }
    }
    return ready;
}

bool commit_poll(process::Thread& self, ThreadState& state) {
    return !state.poll_count ||
           process::write_to_process_memory(*self.process, state.poll_address, state.poll_entries,
                                            state.poll_count * sizeof(abi::Pollfd));
}

process::SavedContext* linux_poll(process::Thread& self, process::SavedContext* c) {
    auto* state = thread_state_of(self);
    if (!state) {
        set_result(c, -abi::kENOMEM);
        return c;
    }
    if (c->rsi > kMaxDescriptors) {
        set_result(c, -abi::kEINVAL);
        return c;
    }
    state->select_active = false;
    state->poll_count = c->rsi;
    state->poll_address = c->rdi;
    const size_t bytes = state->poll_count * sizeof(abi::Pollfd);
    if (bytes && (!sx::validate_user_range(c->rdi, bytes, true) ||
                  !sx::copy_from_user(state->poll_entries, c->rdi, bytes))) {
        set_result(c, -abi::kEFAULT);
        return c;
    }
    const int ready = evaluate_poll(self, *state);
    const int32_t timeout = c->rdx;
    if (ready || !timeout) {
        set_result(c, commit_poll(self, *state) ? ready : -abi::kEFAULT);
        return c;
    }
    process::clear_wait_state(self);
    state->poll_active = true;
    self.wake_deadline_ms = timeout > 0 ? process::current_uptime_ms() + timeout : 0;
    self.state = process::State::blocked_wait;
    return process::choose_next_context(c);
}

int finish_select(process::Thread& self, ThreadState& state, uint64_t now) {
    uint64_t result[3][kMaxDescriptors / 64] = {};
    int ready = 0;
    for (unsigned i = 0; i < state.poll_count; ++i) {
        const auto& p = state.poll_entries[i];
        if (p.revents & abi::kPollNval) return -abi::kEBADF;
        const uint64_t bit = UINT64_C(1) << (p.fd % 64);
        if ((p.events & abi::kPollIn) && (p.revents & (abi::kPollIn | abi::kPollErr | abi::kPollHup))) {
            result[0][p.fd / 64] |= bit; ++ready;
        }
        if ((p.events & abi::kPollOut) && (p.revents & (abi::kPollOut | abi::kPollErr))) {
            result[1][p.fd / 64] |= bit; ++ready;
        }
        // The existing SSLX transport has no out-of-band data (POLLPRI).
    }
    for (unsigned i = 0; i < 3; ++i)
        if (state.select_sets[i] && state.select_bytes &&
            !process::write_to_process_memory(*self.process, state.select_sets[i], result[i], state.select_bytes))
            return -abi::kEFAULT;
    if (state.select_timeout) {
        const uint64_t ms = state.select_deadline > now ? state.select_deadline - now : 0;
        const abi::Timeval value{static_cast<int64_t>(ms / 1000), static_cast<int64_t>((ms % 1000) * 1000)};
        if (!process::write_to_process_memory(*self.process, state.select_timeout, &value, sizeof(value)))
            return -abi::kEFAULT;
    }
    return ready;
}

bool select_ready(const ThreadState& state) {
    for (unsigned i = 0; i < state.poll_count; ++i) {
        const auto& p = state.poll_entries[i];
        if ((p.revents & abi::kPollNval) ||
            ((p.events & abi::kPollIn) && (p.revents & (abi::kPollIn | abi::kPollErr | abi::kPollHup))) ||
            ((p.events & abi::kPollOut) && (p.revents & (abi::kPollOut | abi::kPollErr)))) return true;
    }
    return false;
}

process::SavedContext* linux_select(process::Thread& self, process::SavedContext* c) {
    auto* state = thread_state_of(self);
    if (!state) { set_result(c, -abi::kENOMEM); return c; }
    if (c->rdi > kMaxDescriptors) { set_result(c, -abi::kEINVAL); return c; }
    const unsigned nfds = c->rdi;
    const unsigned bytes = ((nfds + 63) / 64) * sizeof(uint64_t);
    const uint64_t addresses[3] = {c->rsi, c->rdx, c->r10};
    uint64_t sets[3][kMaxDescriptors / 64] = {};
    for (unsigned i = 0; i < 3; ++i) {
        if (addresses[i] && bytes && (!sx::validate_user_range(addresses[i], bytes, true) ||
                !sx::copy_from_user(sets[i], addresses[i], bytes))) {
            set_result(c, -abi::kEFAULT); return c;
        }
        state->select_sets[i] = addresses[i];
    }
    const uint64_t now = process::current_uptime_ms();
    uint64_t deadline = 0;
    if (c->r8) {
        abi::Timeval t{};
        if (!sx::validate_user_range(c->r8, sizeof(t), true) || !sx::copy_from_user(&t, c->r8, sizeof(t))) {
            set_result(c, -abi::kEFAULT); return c;
        }
        if (t.seconds < 0 || t.microseconds < 0 || t.microseconds >= 1000000) {
            set_result(c, -abi::kEINVAL); return c;
        }
        deadline = static_cast<uint64_t>(t.seconds) > (UINT64_MAX - now - 1000) / 1000
            ? UINT64_MAX : now + static_cast<uint64_t>(t.seconds) * 1000 + (t.microseconds + 999) / 1000;
    }
    state->select_bytes = bytes;
    state->select_timeout = c->r8;
    state->select_deadline = deadline;
    state->poll_count = 0;
    for (unsigned fd = 0; fd < nfds; ++fd) {
        const uint64_t mask = UINT64_C(1) << (fd % 64);
        const unsigned word = fd / 64;
        const bool read = sets[0][word] & mask, write = sets[1][word] & mask, except = sets[2][word] & mask;
        if (!read && !write && !except) continue;
        state->poll_entries[state->poll_count++] = {
            static_cast<int32_t>(fd), static_cast<int16_t>((read ? abi::kPollIn : 0) | (write ? abi::kPollOut : 0)), 0};
    }
    (void)evaluate_poll(self, *state);
    if (select_ready(*state) || (c->r8 && deadline <= now)) {
        set_result(c, finish_select(self, *state, now)); return c;
    }
    process::clear_wait_state(self);
    state->poll_active = state->select_active = true;
    self.wake_deadline_ms = deadline;
    self.state = process::State::blocked_wait;
    return process::choose_next_context(c);
}

// Receive into a validated vector without passing Linux metadata to the kernel.
// A blocking receive parks before reading, then retries its instruction; a
// partial vector is returned immediately, without waiting for another segment.
process::SavedContext* linux_receive(process::Thread& self, process::SavedContext* c,
                                     bool message) {
    auto& proc = *self.process;
    int64_t error;
    auto* d = socket_of(proc, c->rdi, error);
    if (!d) {
        set_result(c, error);
        return c;
    }
    if (d->flags & kDescriptorUdp)
        return linux_udp_receive(self, c, message, d->handle_plus_one - 1);
    // A TCP descriptor's one handle is also its read handle: the stream
    // receive below serves it like a local stream.
    if (inet_stream_unconnected(proc, *d)) {
        set_result(c, -abi::kENOTCONN);
        return c;
    }
    const uint64_t flags = message ? c->rdx : c->r10;
    if (flags & ~abi::kMsgDontWait) {
        report_unsupported(proc, c->rax, "receive flags");
        set_result(c, -abi::kEINVAL);
        return c;
    }
    if (!d->read_handle_plus_one) {
        set_result(c, -abi::kENOTCONN);
        return c;
    }
    if (d->shutdown & kShutdownRead) {
        set_result(c, 0);
        return c;
    }
    abi::Message header = {};
    abi::Iovec single = {c->rsi, c->rdx};
    uint64_t count = 1;
    if (message) {
        if (!sx::copy_from_user(&header, c->rsi, sizeof(header)) ||
            !sx::validate_user_range(c->rsi, sizeof(header), true)) {
            set_result(c, -abi::kEFAULT);
            return c;
        }
        count = header.iov_count;
        if (count > abi::kIovMax) {
            set_result(c, -abi::kEINVAL);
            return c;
        }
    } else if (c->r8) {
        uint32_t length;
        if (!sx::copy_from_user(&length, c->r9, 4) || !sx::validate_user_range(c->r9, 4, true) ||
            (length && !sx::validate_user_range(c->r8, length, true))) {
            set_result(c, -abi::kEFAULT);
            return c;
        }
    }
    uint64_t length = 0;
    for (uint64_t i = 0; i < count; ++i) {
        abi::Iovec v = single;
        if (message && !sx::copy_from_user(&v, header.iov + i * sizeof(v), sizeof(v))) {
            set_result(c, -abi::kEFAULT);
            return c;
        }
        if (v.length > 0x7fffffffffffffffull - length) {
            set_result(c, -abi::kEINVAL);
            return c;
        }
        length += v.length;
        if (v.length && !sx::validate_user_range(v.base, v.length, true)) {
            set_result(c, -abi::kEFAULT);
            return c;
        }
    }
    if (!length) {
        set_result(c, 0);
        return c;
    }
    const uint64_t handle = d->read_handle_plus_one - 1;
    auto* input = process::io_object_of(proc, handle);
    if (!input) {
        set_result(c, -abi::kEBADF);
        return c;
    }
    if (!process::detail::poll_open_file(input, abi::kPollIn) && !(flags & abi::kMsgDontWait) &&
        !(d->flags & kDescriptorNonblock)) {
        auto* state = thread_state_of(self);
        if (!state) {
            set_result(c, -abi::kENOMEM);
            return c;
        }
        process::clear_wait_state(self);
        state->receive_handle = handle;
        state->receive_syscall = c->rax;
        state->receive_wait = true;
        self.state = process::State::blocked_wait;
        return process::choose_next_context(c);
    }
    // The neutral read uses user buffers, and its nonblocking bit also
    // prevents parking after a short vector segment.
    const uint32_t old_flags = input->open_flags;
    input->open_flags |= process::open_nonblock;
    int64_t total = 0;
    for (uint64_t i = 0; i < count && total < static_cast<int64_t>(abi::kMaxRwCount); ++i) {
        abi::Iovec v = single;
        if (message && !sx::copy_from_user(&v, header.iov + i * sizeof(v), sizeof(v))) {
            if (!total) {
                total = -abi::kEFAULT;
            }
            break;
        }
        if (!v.length) {
            continue;
        }
        const uint64_t n =
            v.length < abi::kMaxRwCount - total ? v.length : abi::kMaxRwCount - total;
        const int result = process::native_read_handle(self, handle, v.base, n);
        if (result < 0) {
            if (!total) {
                total = result;
            }
            break;
        }
        total += result;
        if (static_cast<uint64_t>(result) < n) {
            break;
        }
    }
    input->open_flags = old_flags;
    if (total >= 0) {
        if (message) {
            header.name_length = 0;
            header.control_length = 0;
            header.flags = 0;
            if (!sx::copy_to_user(c->rsi, &header, sizeof(header))) {
                total = -abi::kEFAULT;
            }
        } else if (c->r8) {
            const uint32_t zero = 0;
            if (!sx::copy_to_user(c->r9, &zero, 4)) {
                total = -abi::kEFAULT;
            }
        }
    }
    set_result(c, total);
    return c;
}

void recheck_transport(process::Thread& thread, uint64_t now, bool deadlines) {
    auto* state = thread_state_of(thread);
    if (!state) {
        return;
    }
    if (state->tcp_connect_wait) {
        const auto* file = process::io_object_of(*thread.process, state->inet_handle);
        const int result = file ? net::socket_status(file->socket) : -abi::kEBADF;
        if (result == -abi::kEAGAIN) return;
        state->tcp_connect_wait = false;
        process::detail::complete_blocked_wait(thread, result);
    } else if (state->inet_io_wait) {
        const auto* file = process::io_object_of(*thread.process, state->inet_handle);
        if (file && !process::detail::poll_open_file(file, state->inet_io_wait)) return;
        state->inet_io_wait = 0;
        thread.context->rip -= 2;
        process::detail::complete_blocked_wait(thread, state->inet_syscall);
    } else if (state->poll_active) {
        const int ready = evaluate_poll(thread, *state);
        if (!(state->select_active ? select_ready(*state) : ready != 0) &&
            !(deadlines && thread.wake_deadline_ms && thread.wake_deadline_ms <= now)) {
            return;
        }
        state->poll_active = false;
        const int result = state->select_active ? finish_select(thread, *state, process::current_uptime_ms()) :
            commit_poll(thread, *state) ? ready : -abi::kEFAULT;
        state->select_active = false;
        process::detail::complete_blocked_wait(thread, result);
    } else if (state->receive_wait) {
        auto* input = process::io_object_of(*thread.process, state->receive_handle);
        if (input && !process::detail::poll_open_file(input, abi::kPollIn)) {
            return;
        }
        state->receive_wait = false;
        thread.context->rip -= 2;
        process::detail::complete_blocked_wait(thread, state->receive_syscall);
    } else {
        recheck_transfer(thread, now, deadlines);
    }
}

#include "linux_signals.inc"

int64_t linux_pipe(process::Process& proc, uint64_t out, uint64_t flags) {
    if (flags & ~(abi::kOpenCloseOnExec | abi::kOpenNonblock)) return -abi::kEINVAL;
    if (!sx::validate_user_range(out, 2 * sizeof(int32_t), true)) return -abi::kEFAULT;
    auto* state = descriptors_of(proc);
    if (!state) return -abi::kENOMEM;
    int fds[2] = {-1, -1};
    for (unsigned i = 0, found = 0; i < kMaxDescriptors && found < 2; ++i)
        if (!state->descriptors[i].handle_plus_one) fds[found++] = i;
    if (fds[1] < 0) return -abi::kEMFILE;
    object::IoObject *reader = nullptr, *writer = nullptr;
    if (!process::detail::create_pipe_pair(reader, writer)) return -abi::kENOMEM;
    if (flags & abi::kOpenNonblock) {
        reader->open_flags |= process::open_nonblock;
        writer->open_flags |= process::open_nonblock;
    }
    // The handle table takes its own references, so the creation ones go
    // whatever happens, as the native pipe does; one left behind would keep
    // its end open forever, and a reader would never see the end of a pipe.
    const int rd = process::detail::allocate_fd(proc, &reader->header,
        process::detail::object_access_for_open_flags(reader->open_flags), object::handle_none);
    const int wr = rd < 0 ? rd : process::detail::allocate_fd(proc, &writer->header,
        process::detail::object_access_for_open_flags(writer->open_flags), object::handle_none);
    object::Header* owned_reader = &reader->header;
    object::Header* owned_writer = &writer->header;
    object::release(owned_reader);
    object::release(owned_writer);
    if (wr < 0) {
        if (rd >= 0) (void)sx::close_handle(proc, rd);
        return wr;
    }
    if (!sx::copy_to_user(out, fds, sizeof(fds))) {
        (void)sx::close_handle(proc, rd); (void)sx::close_handle(proc, wr); return -abi::kEFAULT;
    }
    const uint32_t oflags = (flags & abi::kOpenCloseOnExec ? kDescriptorCloseOnExec : 0) |
        (flags & abi::kOpenNonblock ? kDescriptorNonblock : 0);
    state->descriptors[fds[0]] = {static_cast<uint32_t>(rd + 1), oflags, 0, 0, 0};
    state->descriptors[fds[1]] = {static_cast<uint32_t>(wr + 1), oflags, 0, 0, 0};
    return 0;
}

void close_descriptor(process::Process& proc, Descriptor& descriptor) {
    const Descriptor previous = descriptor;
    descriptor = {};
    if (previous.read_handle_plus_one && previous.read_handle_plus_one != kNoSocketHandle &&
        previous.read_handle_plus_one != previous.handle_plus_one)
        (void)sx::close_handle(proc, previous.read_handle_plus_one - 1);
    if (previous.handle_plus_one && previous.handle_plus_one != kNoSocketHandle)
        (void)sx::close_handle(proc, previous.handle_plus_one - 1);
}

int64_t linux_dup(process::Process& proc, unsigned oldfd, int newfd, unsigned flags, unsigned minimum) {
    auto* state = descriptors_of(proc);
    if (!state || oldfd >= kMaxDescriptors || !state->descriptors[oldfd].handle_plus_one) return -abi::kEBADF;
    if (newfd >= static_cast<int>(kMaxDescriptors)) return -abi::kEBADF;
    if (newfd == static_cast<int>(oldfd)) return newfd;
    if (newfd < 0) {
        for (unsigned i = minimum; i < kMaxDescriptors; ++i)
            if (!state->descriptors[i].handle_plus_one) { newfd = i; break; }
        if (newfd < 0) return -abi::kEMFILE;
    }
    const Descriptor source = state->descriptors[oldfd];
    Descriptor copy = source;
    copy.flags = (source.flags & ~kDescriptorCloseOnExec) | flags;
    for (unsigned end = 0; end < 2; ++end) {
        const bool input = end != 0;
        const uint32_t handle = input ? source.read_handle_plus_one : source.handle_plus_one;
        if (!handle || handle == kNoSocketHandle) continue;
        if (input && handle == source.handle_plus_one) { copy.read_handle_plus_one = copy.handle_plus_one; continue; }
        const int dup = process::duplicate_fd(proc, handle - 1);
        if (dup < 0) {
            if (input && copy.handle_plus_one != kNoSocketHandle) (void)sx::close_handle(proc, copy.handle_plus_one - 1);
            return dup;
        }
        (input ? copy.read_handle_plus_one : copy.handle_plus_one) = dup + 1;
    }
    close_descriptor(proc, state->descriptors[newfd]);
    state->descriptors[newfd] = copy;
    return newfd;
}

int copy_linux_vector(const process::Process& proc, uint64_t pointer, process::SpawnArguments& arguments) {
    unsigned count = 0;
    if (pointer > UINT64_MAX - process::kMaxSpawnArguments * sizeof(uint64_t)) return -abi::kEFAULT;
    if (pointer) for (; count <= process::kMaxSpawnArguments; ++count) {
        uint64_t item = 0;
        if (!process::read_from_process_memory(proc, &item, pointer + count * sizeof(item), sizeof(item))) return -abi::kEFAULT;
        if (!item) break;
    }
    if (count > process::kMaxSpawnArguments) return -abi::kE2BIG;
    return process::copy_spawn_strings(proc, pointer, count, arguments) ? 0 : -abi::kE2BIG;
}

// A "#!" script, as Linux's binfmt_script reads it: the first line, within
// 256 bytes, names the interpreter and at most one argument (the rest of the
// line, trimmed). 1 when `host` is a script, with the two copied out; 0 when
// it is not one; a negative errno for a script that cannot run.
constexpr size_t kScriptLine = 256;

int64_t read_script_line(const process::Process& proc, const char* host, char* interpreter, char* argument) {
    vfs::Vnode* node = const_cast<vfs::Vnode*>(vfs::resolve(host));
    if (!node || node->type != vfs::NodeType::file || node->size < 2) return 0;
    char line[kScriptLine + 1] = {};
    const size_t size = node->size < kScriptLine ? node->size : kScriptLine;
    if (vfs::read(*node, 0, line, size).length != size) return -abi::kEIO;
    if (line[0] != '#' || line[1] != '!') return 0;
    // The script itself must be executable, as any image.
    if (const int denied = vfs::check_execute(proc.credentials, host)) return -denied;
    size_t end = 2;
    while (end < size && line[end] != '\n') ++end;
    // A line the buffer cuts before the interpreter's name ends: Linux
    // refuses it rather than run a truncated path.
    size_t at = 2;
    while (at < end && (line[at] == ' ' || line[at] == '\t')) ++at;
    const size_t name = at;
    while (at < end && line[at] != ' ' && line[at] != '\t') ++at;
    if (at == name || (at == size && end == size && size == kScriptLine)) return -abi::kENOEXEC;
    memcpy(interpreter, line + name, at - name);
    interpreter[at - name] = '\0';
    while (at < end && (line[at] == ' ' || line[at] == '\t')) ++at;
    size_t last = end;
    // Spaces and tabs only: a "\r" stays part of the argument, as on Linux.
    while (last > at && (line[last - 1] == ' ' || line[last - 1] == '\t')) --last;
    memcpy(argument, line + at, last - at);
    argument[last - at] = '\0';
    return 1;
}

// argv for the interpreter: its name, the line's argument if any, the path
// execve was given, then the script's argv past its argv[0].
bool script_arguments(const char* interpreter, const char* argument, const char* path,
                      const process::SpawnArguments& script, process::SpawnArguments& out) {
    size_t used = 0;
    out.argc = 0;
    auto push = [&](const char* text) {
        const size_t length = strlen(text) + 1;
        if (out.argc >= process::kMaxSpawnArguments || used + length > sizeof(out.storage)) return false;
        memcpy(out.storage + used, text, length);
        out.argv[out.argc++] = out.storage + used;
        used += length;
        return true;
    };
    if (!push(interpreter) || (argument[0] && !push(argument)) || !push(path)) return false;
    for (int i = 1; i < script.argc; ++i) if (!push(script.argv[i])) return false;
    out.argv[out.argc] = nullptr;
    return true;
}

process::SavedContext* linux_execve(process::Thread& self, process::SavedContext* context) {
    auto& proc = *self.process;
    vfs::PathBuffer host;
    const int64_t access = guest_path_from_user(proc, context->rdi, host);
    if (access) { set_result(context, access); return context; }
    vfs::PathBuffer guest;
    if (guest == nullptr) { set_result(context, -abi::kENOMEM); return context; }
    if (!process::copy_user_string(proc, context->rdi, guest, guest.capacity())) {
        set_result(context, -abi::kEFAULT); return context;
    }
    // The vectors and a script line's two fields, on the heap: the exec below
    // takes most of the kernel stack.
    auto* vectors = static_cast<process::SpawnArguments*>(
        heap::allocate(3 * sizeof(process::SpawnArguments) + 2 * (kScriptLine + 1)));
    if (!vectors) { set_result(context, -abi::kENOMEM); return context; }
    char* const interpreter = reinterpret_cast<char*>(vectors + 3);
    char* const argument = interpreter + kScriptLine + 1;
    int result = copy_linux_vector(proc, context->rsi, vectors[0]);
    if (!result) result = copy_linux_vector(proc, context->rdx, vectors[1]);
    if (result) { heap::free(vectors); set_result(context, result); return context; }
    // Scripts: the interpreter runs instead, and may itself be a script, up
    // to Linux's depth; past it the call is -ELOOP.
    process::SpawnArguments* argv = &vectors[0];
    for (unsigned depth = 0;; ++depth) {
        const int64_t script = read_script_line(proc, host, interpreter, argument);
        if (script < 0) { heap::free(vectors); set_result(context, script); return context; }
        if (!script) break;
        if (depth == 5) { heap::free(vectors); set_result(context, -abi::kELOOP); return context; }
        process::SpawnArguments& next = argv == &vectors[2] ? vectors[0] : vectors[2];
        const char* shown = depth ? argv->argv[0] : static_cast<const char*>(guest);
        if (!script_arguments(interpreter, argument, shown, *argv, next)) {
            heap::free(vectors); set_result(context, -abi::kE2BIG); return context;
        }
        argv = &next;
        const int64_t mapped = guest_path_from_kernel(proc, interpreter, host);
        if (mapped) { heap::free(vectors); set_result(context, mapped); return context; }
    }
    process::LinuxLaunch launch{};
    launch.envp = vectors[1].argv;
    launch.envc = vectors[1].argc;
    launch.execfn = guest;
    const uint64_t signal_mask = thread_state_of(self) ? thread_state_of(self)->signal_mask : 0;
    process::ImageFailure failure{};
    const bool ready = process::prepare_exec_image(self, host, argv->argc, argv->argv, failure, &launch);
    heap::free(vectors);
    if (!ready) { set_result(context, -process::image_failure_errno(failure)); return context; }
    if (auto* state = state_of(proc)) {
        state->break_start = state->break_current = 0;
        for (auto& action : state->actions) if (action.handler > 1) action = {};
        for (auto& fd : state->descriptors)
            if (fd.handle_plus_one && (fd.flags & kDescriptorCloseOnExec)) close_descriptor(proc, fd);
    }
    if (auto* thread = thread_state_of(self)) thread->signal_mask = signal_mask;
    process::switch_to_thread(&self);
    return self.context;
}

// The group a wait4 selector compares. A process that never asked about its
// session is a group of its own; fork asks first, so a child inherits.
uint32_t linux_process_group(const process::Process& proc) {
    const auto* state = state_of(const_cast<process::Process&>(proc));
    if (!state) return 0;
    return state->session ? state->pgroup : proc.pid;
}

int64_t linux_session(process::Process& proc, const process::SavedContext& c) {
    auto* self = session_of(proc);
    if (!self) return -abi::kENOMEM;
    if (c.rax == abi::kSysGetpgrp) return self->pgroup;
    if (c.rax == abi::kSysSetsid) {
        if (self->pgroup == proc.pid) return -abi::kEPERM;
        self->session = self->pgroup = proc.pid;
        return proc.pid;
    }
    const auto pid = static_cast<int32_t>(c.rdi);
    if (pid < 0) return -abi::kEINVAL;
    auto* target = pid ? process::find(pid) : &proc;
    auto* state = target ? session_of(*target) : nullptr;
    if (!state) return -3; // ESRCH
    if (c.rax == abi::kSysGetpgid) return state->pgroup;
    if (c.rax == abi::kSysGetsid) return state->session;
    const auto pgid = static_cast<int32_t>(c.rsi);
    if (pgid < 0) return -abi::kEINVAL;
    if (target != &proc && target->parent_pid != proc.pid) return -3;
    if (state->session != self->session || state->session == target->pid) return -abi::kEPERM;
    const uint32_t group = pgid ? static_cast<uint32_t>(pgid) : target->pid;
    if (group != target->pid && !session_has_group(self->session, group)) return -abi::kEPERM;
    state->pgroup = group;
    return 0;
}

process::SavedContext* dispatch_linux_syscall(process::SavedContext* context) {
    process::Thread* const self = smp::this_cpu().current;
    if (self == nullptr) {
        return context;
    }
    self->context = context;
    self->state = process::State::running;
    process::Process& proc = *self->process;

    switch (context->rax) {
        case abi::kSysPipe:
        case abi::kSysPipe2:
            set_result(context, linux_pipe(proc, context->rdi, context->rax == abi::kSysPipe ? 0 : context->rsi));
            return context;
        case abi::kSysDup:
        case abi::kSysDup2:
            if (context->rax == abi::kSysDup2 && context->rsi >= kMaxDescriptors) set_result(context, -abi::kEBADF);
            else set_result(context, linux_dup(proc, static_cast<uint32_t>(context->rdi),
                context->rax == abi::kSysDup ? -1 : static_cast<int>(context->rsi), 0));
            return context;
        case abi::kSysFork:
        case abi::kSysVfork: {
            if (!session_of(proc)) { set_result(context, -abi::kENOMEM); return context; }
            process::Thread* child_thread = nullptr;
            // vfork lends the space and parks the caller until the child's
            // execve or exit; with other threads on the space it is a fork.
            int lent = -abi::kEAGAIN;
            if (context->rax == abi::kSysVfork) {
                lent = process::vfork_process(*self, *context, &child_thread);
                if (lent == -abi::kENOMEM) { set_result(context, lent); return context; }
            }
            process::Process* child = nullptr;
            if (lent == -abi::kEAGAIN) {
                child = process::fork_process(*self, *context, &child_thread);
                if (!child) { set_result(context, -abi::kENOMEM); return context; }
            }
            if (child_thread) {
                auto* parent_state = thread_state_of(*self);
                if (auto* state = thread_state_of(*child_thread); state && parent_state) {
                    state->signal_mask = parent_state->signal_mask;
                    state->altstack_sp = parent_state->altstack_sp;
                    state->altstack_size = parent_state->altstack_size;
                    state->altstack_flags = parent_state->altstack_flags;
                }
            }
            if (lent == process::kBlockedResult) return process::choose_next_context(context);
            set_result(context, child->pid);
            return context;
        }
        case abi::kSysKill:
            set_result(context, linux_kill(proc, static_cast<int32_t>(context->rdi), static_cast<int32_t>(context->rsi)));
            return context;
        case abi::kSysWait4: {
            const int32_t pid = context->rdi;
            if ((context->rdx & ~11ull) || context->r10) {
                set_result(context, -abi::kEINVAL); return context;
            }
            if (pid == INT32_MIN) { set_result(context, -3); return context; } // ESRCH, as Linux
            // 0 selects the caller's process group, below -1 the group -pid.
            uint32_t group = 0;
            if (pid == 0 || pid < -1) {
                auto* state = session_of(proc);
                if (!state) { set_result(context, -abi::kENOMEM); return context; }
                group = pid ? static_cast<uint32_t>(-pid) : state->pgroup;
            }
            if (context->rsi && !sx::validate_user_range(context->rsi, sizeof(int), true)) {
                set_result(context, -abi::kEFAULT); return context;
            }
            const int result = process::waitpid_child(*self, group ? -1 : pid, context->rsi, context->rdx & 1, true,
                                                      context->rdx & 10, group);
            if (result == process::kBlockedResult) return process::choose_next_context(context);
            set_result(context, result); return context;
        }
        case abi::kSysExecve:
            return linux_execve(*self, context);
        case abi::kSysSetpgid:
        case abi::kSysGetpgrp:
        case abi::kSysSetsid:
        case abi::kSysGetpgid:
        case abi::kSysGetsid:
            set_result(context, linux_session(proc, *context));
            return context;
        case abi::kSysGetppid:
            set_result(context, proc.parent_pid);
            return context;
        case abi::kSysRtSigaction:
            // The thread state must exist before a handler can interrupt a
            // call, so tick_signals can arm its restart.
            if (!thread_state_of(*self)) { set_result(context, -abi::kENOMEM); return context; }
            set_result(context, linux_sigaction(proc, *context));
            return context;
        case abi::kSysSigaltstack:
            set_result(context, linux_sigaltstack(*self, *context));
            return context;
        case abi::kSysRtSigprocmask:
            set_result(context, linux_sigprocmask(*self, *context));
            return context;
        case abi::kSysRtSigreturn:
            return linux_sigreturn(*self, context);
        case abi::kSysGetitimer:
        case abi::kSysSetitimer:
        case abi::kSysAlarm:
            set_result(context, linux_itimer(proc, *context));
            return context;
        case abi::kSysSocket:
            set_result(context, linux_socket(proc, context));
            return context;
        case abi::kSysBind:
            set_result(context, linux_bind(proc, context));
            return context;
        case abi::kSysSendto:
            return linux_sendto(*self, context);
        case abi::kSysConnect:
            return linux_connect_dispatch(*self, context);
        case abi::kSysGetpeername:
            set_result(context, linux_getpeername(proc, context));
            return context;
        case abi::kSysGetsockname:
            set_result(context, linux_getsockname(proc, context));
            return context;
        case abi::kSysSetsockopt:
            set_result(context, linux_setsockopt(proc, context));
            return context;
        case abi::kSysGettid:
            // One thread per Linux process until clone: its id is the pid.
            set_result(context, proc.pid);
            return context;
        case abi::kSysSysinfo:
            set_result(context, linux_sysinfo(context));
            return context;
        case abi::kSysGetrlimit:
            set_result(context, linux_prlimit(proc, 0, context->rdi, 0, context->rsi));
            return context;
        case abi::kSysSetrlimit:
            set_result(context, context->rsi ? linux_prlimit(proc, 0, context->rdi, context->rsi, 0) : -abi::kEFAULT);
            return context;
        case abi::kSysPrlimit64:
            set_result(context, linux_prlimit(proc, context->rdi, context->rsi, context->rdx, context->r10));
            return context;
        case abi::kSysGetsockopt:
            set_result(context, linux_getsockopt(proc, context));
            return context;
        case abi::kSysShutdown:
            set_result(context, linux_shutdown(proc, context));
            return context;
        case abi::kSysAccess:
            set_result(context, linux_access(proc, context));
            return context;
        case abi::kSysUname:
            set_result(context, linux_uname(context));
            return context;
        case abi::kSysPoll:
            return linux_poll(*self, context);
        case abi::kSysSelect:
            return linux_select(*self, context);
        case abi::kSysRecvfrom:
            return linux_receive(*self, context, false);
        case abi::kSysRecvmsg:
            return linux_receive(*self, context, true);
        case abi::kSysRead:
            return linux_read(*self, context);
        case abi::kSysWrite:
            return linux_write(*self, context);
        case abi::kSysOpen:
            set_result(context, linux_open(proc, context));
            return context;
        case abi::kSysClose:
            set_result(context, linux_close(proc, context));
            return context;
        case abi::kSysSendfile:
            return linux_sendfile(*self, context);
        case abi::kSysGetdents64:
            set_result(context, linux_getdents(proc, context));
            return context;
        case abi::kSysChdir:
            set_result(context, linux_chdir(proc, context));
            return context;
        case abi::kSysGetcwd:
            set_result(context, linux_getcwd(proc, context));
            return context;
        case abi::kSysMkdir:
            set_result(context, linux_mkdir(proc, context));
            return context;
        case abi::kSysFcntl:
            set_result(context, linux_fcntl(proc, context));
            return context;
        case abi::kSysGetpid:
            set_result(context, proc.pid);
            return context;
        case abi::kSysGetuid:
            set_result(context, proc.credentials.uid);
            return context;
        case abi::kSysGeteuid:
            set_result(context, proc.credentials.euid);
            return context;
        case abi::kSysGetgid:
        case abi::kSysGetegid:
            set_result(context, proc.credentials.gid);
            return context;
        case abi::kSysSetuid: {
            const auto uid = static_cast<uint32_t>(context->rdi);
            // No way to gain permissions. Keep the shared kernel's real
            // identity intact; an elevated caller may drop to its real UID.
            if (uid != proc.credentials.uid) { set_result(context, -abi::kEPERM); return context; }
            proc.credentials.euid = uid;
            set_result(context, 0);
            return context;
        }
        case abi::kSysSetgroups:
            set_result(context, linux_setgroups(proc, context));
            return context;
        case abi::kSysGetgroups:
            set_result(context, linux_getgroups(proc, context));
            return context;
        case abi::kSysSetgid:
            // The shared token has just one group; reaffirm it, but do not
            // change group membership through SSLX.
            set_result(context, static_cast<uint32_t>(context->rdi) == proc.credentials.gid ? 0 : -abi::kEPERM);
            return context;
        case abi::kSysUmask: {
            auto* state = paths_of(proc);
            set_result(context, state->mask);
            state->mask = context->rdi & 0777;
            return context;
        }
        case abi::kSysStat:
            set_result(context, linux_stat(proc, context));
            return context;
        case abi::kSysLstat:
            set_result(context, linux_lstat(proc, context));
            return context;
        case abi::kSysSymlink:
            set_result(context, linux_symlink(proc, context));
            return context;
        case abi::kSysFstat:
            set_result(context, linux_fstat(proc, context));
            return context;
        case abi::kSysLseek:
            set_result(context, linux_lseek(proc, context));
            return context;
        case abi::kSysPread64:
        case abi::kSysPwrite64:
            set_result(context, linux_transfer_at(proc, context, context->rax == abi::kSysPwrite64));
            return context;
        case abi::kSysPwritev2:
            set_result(context, linux_pwritev2(proc, context));
            return context;
        case abi::kSysUnlink:
            set_result(context, linux_unlink(proc, context));
            return context;
        case abi::kSysRename:
            set_result(context, linux_rename(proc, context));
            return context;
        case abi::kSysClockGettime:
            set_result(context, linux_clock_gettime(proc, context));
            return context;
        case abi::kSysClockGetres:
            set_result(context, linux_clock_getres(proc, context));
            return context;
        case abi::kSysFtruncate:
            set_result(context, linux_ftruncate(proc, context));
            return context;
        case abi::kSysNanosleep:
            return linux_nanosleep(*self, context);
        case abi::kSysReadv:
            return linux_readv(*self, context);
        case abi::kSysWritev:
            return linux_writev(*self, context);
        case abi::kSysIoctl:
            set_result(context, linux_ioctl(proc, context));
            return context;
        case abi::kSysMprotect:
            set_result(context, linux_mprotect(proc, context));
            return context;
        case abi::kSysReadlink:
            set_result(context, linux_readlink(proc, context));
            return context;
        case abi::kSysGetrandom:
            set_result(context, linux_getrandom(proc, context));
            return context;
        case abi::kSysMmap:
            set_result(context, linux_mmap(proc, context));
            return context;
        case abi::kSysMunmap:
            set_result(context, linux_munmap(proc, context));
            return context;
        case abi::kSysMremap:
            set_result(context, linux_mremap(proc, context));
            return context;
        case abi::kSysBrk:
            set_result(context, linux_brk(proc, context));
            return context;
        case abi::kSysArchPrctl:
            set_result(context, linux_arch_prctl(*self, context));
            return context;
        case abi::kSysSetTidAddress:
            set_result(context, linux_set_tid_address(*self, context));
            return context;
        case abi::kSysExit:
            // The calling thread; the last one takes the process with it.
            process::exit_current_thread(static_cast<int>(context->rdi & 0xff));
        case abi::kSysExitGroup:
            sx::exit_current(static_cast<int>(context->rdi & 0xff));
            return nullptr;
        default:
            report_unimplemented(proc, context->rax);
            set_result(context, -abi::kENOSYS);
            return context;
    }
}

process::SavedContext* dispatch_linux_int80(process::SavedContext* context) {
    context->rax = static_cast<uint64_t>(-abi::kENOSYS);
    return context;
}

} // namespace
} // namespace sslx

namespace process {

bool linux_guest_path(const char* guest, char* host, size_t capacity) {
    static const char kGuestRoot[] = "/system/linux";
    if (guest == nullptr || guest[0] != '/' || capacity <= sizeof(kGuestRoot)) {
        return false;
    }
    size_t written = sizeof(kGuestRoot) - 1;
    memcpy(host, kGuestRoot, written);
    host[written] = '\0';
    // Each component goes after the root, `.` is dropped and `..` takes off
    // the last one but never the root itself. No alias, no link: the file
    // system has none.
    const char* cursor = guest;
    while (*cursor != '\0') {
        while (*cursor == '/') {
            ++cursor;
        }
        const char* start = cursor;
        while (*cursor != '\0' && *cursor != '/') {
            ++cursor;
        }
        const size_t length = static_cast<size_t>(cursor - start);
        if (length == 0 || (length == 1 && start[0] == '.')) {
            continue;
        }
        if (length == 2 && start[0] == '.' && start[1] == '.') {
            while (written > sizeof(kGuestRoot) - 1 && host[written - 1] != '/') {
                --written;
            }
            if (written > sizeof(kGuestRoot) - 1) {
                --written;
            }
            host[written] = '\0';
            continue;
        }
        if (written + 1 + length + 1 > capacity) {
            return false;
        }
        host[written++] = '/';
        memcpy(host + written, start, length);
        written += length;
        host[written] = '\0';
    }
    return true;
}

bool linux_interpreter_source(void* credentials, const char* guest, elf::InterpreterSource& source,
                              elf::LoadFailure& failure) {
    vfs::PathBuffer host;
    if (host == nullptr) {
        failure = elf::LoadFailure::out_of_memory;
        return false;
    }
    if (!linux_guest_path(guest, host, host.capacity())) {
        failure = elf::LoadFailure::bad_header;
        return false;
    }
    const auto& who = *static_cast<const cred::Credentials*>(credentials);
    const int runnable = vfs::check_execute(who, host);
    if (runnable != 0) {
        failure = runnable == SX_EACCES ? elf::LoadFailure::interpreter_denied : elf::LoadFailure::missing_interpreter;
        return false;
    }
    auto* node = vfs::open(who, host, SAVANXP_OPEN_READ, 0);
    if (!node || node->type != vfs::NodeType::file) {
        failure = node ? elf::LoadFailure::bad_header : elf::LoadFailure::interpreter_denied;
        return false;
    }
    source.context = node;
    source.size = node->size;
    source.read = [](void* context, uint64_t offset, void* buffer, size_t count) {
        auto& file = *static_cast<vfs::Vnode*>(context);
        return offset <= file.size && count <= file.size - offset &&
               vfs::read(file, offset, buffer, count).length == count;
    };
    return true;
}

static bool linux_call_avoids_storage(process::Process&, const process::SavedContext& context) {
    switch (context.rax) {
        case sslx::abi::kSysFork:
        case sslx::abi::kSysVfork:
            return true;
        default:
            return false;
    }
}

void initialize_linux_subsystem() {
    subsystem::register_wait_recheck(subsystem::Id::linux, &sslx::recheck_transport);
    subsystem::register_user_events(subsystem::Id::linux, &sslx::tick_signals, &sslx::resume_for_signal);
    subsystem::register_child_events(subsystem::Id::linux, &sslx::linux_child_event);
    subsystem::register_process_groups(subsystem::Id::linux, &sslx::linux_process_group);
    pty::register_terminal_events(&sslx::linux_terminal_signal, &sslx::linux_background_terminal, &sslx::linux_terminal_hangup);
    subsystem::register_process_state_hooks(subsystem::Id::linux, &sslx::linux_signals_copied, nullptr);
    subsystem::register_process_state_size(subsystem::Id::linux, sizeof(sslx::ProcessState));
    subsystem::register_thread_state_size(subsystem::Id::linux, sizeof(sslx::ThreadState));
    subsystem::register_storage_free(subsystem::Id::linux, &linux_call_avoids_storage);
    subsystem::register_dispatcher(subsystem::Id::linux, &sslx::dispatch_linux_int80);
    subsystem::register_trap_dispatcher(subsystem::Id::linux, &sslx::dispatch_linux_syscall);
}

} // namespace process
