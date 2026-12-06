#include "kernel/pty.hpp"

#include "abi/savanxp_abi.h"
#include "kernel/device.hpp"
#include "kernel/object.hpp"
#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/vfs.hpp"

namespace {

constexpr unsigned kPairs = 16;
constexpr unsigned kBuffer = 8192;
constexpr uint64_t kMaster = 1u << 8;
static_assert(kPairs <= 100 && sizeof(savanxp_pty_size) == 8 && sizeof(savanxp_pty_mode) == 36);
constexpr uint32_t kIcrnl = 0x100, kIgncr = 0x80, kInlcr = 0x40;
constexpr uint32_t kOpost = 1, kOnlcr = 4;
constexpr uint32_t kIsig = 1, kIcanon = 2, kEcho = 8, kEchoe = 16, kEchonl = 64;
constexpr uint32_t kNoflsh = 0x80, kTostop = 0x100, kEchoctl = 0x200;
constexpr unsigned kIntr = 0, kQuit = 1, kSusp = 10;
constexpr unsigned kSignalInterrupt = 2, kSignalQuit = 3, kSignalSuspend = 20, kSignalWinch = 28;
constexpr unsigned kErase = 2, kKill = 3, kEof = 4, kTime = 5, kMin = 6, kEol = 11;

// Under the kernel lock, like the device and VFS operations that call us.
struct Queue { unsigned head, size; uint8_t bytes[kBuffer]; };
// End marks a final data byte. An empty EOF occupies a slot without data.
enum class InputMark : uint8_t { none, end, eof };
struct Pair {
    vfs::Vnode* published;
    uint32_t slave_opens;
    bool master_open;
    bool locked;
    savanxp_pty_size size;
    bool slave_seen;
    uint32_t session, foreground_group;
    savanxp_pty_mode mode;
    unsigned committed;
    InputMark input_marks[kBuffer];
    uint64_t last_input_ms;
    Queue to_master, to_slave;
};
Pair g_pairs[kPairs] = {};
pty::TerminalSignal g_terminal_signal = nullptr;
pty::TerminalAccess g_terminal_access = nullptr;
pty::TerminalHangup g_terminal_hangup = nullptr;
device::Device g_slaves[kPairs] = {};

void slave_path(unsigned i, char* path) {
    strcpy(path, "/dev/pts/");
    unsigned at = 9;
    if (i >= 10) path[at++] = '0' + i / 10;
    path[at++] = '0' + i % 10;
    path[at] = 0;
}

int open_master(device::Device&, const cred::Credentials& who, uint64_t& state) {
    for (unsigned i = 0; i < kPairs; ++i) {
        Pair& pair = g_pairs[i];
        if (pair.master_open || pair.slave_opens != 0) continue;
        char path[sizeof("/dev/pts/99")];
        slave_path(i, path);
        if (vfs::open(cred::system(), path, 0, 0) != nullptr) continue;
        auto* const node = vfs::install_external_file(path, vfs::Backend::device, &g_slaves[i], 0, true);
        if (node == nullptr) return SX_ENOMEM;
        // There is no tty group policy yet. Do not grant group or other access.
        vfs::set_ownership(*node, who.euid, who.gid, vfs::kModeFile | 0600);
        pair.published = node;
        pair.master_open = true;
        pair.locked = true;
        pair.size = {};
        pair.slave_seen = false;
        pair.session = pair.foreground_group = 0;
        pair.mode = {}; pair.mode.chars[kMin] = 1;
        pair.committed = 0;
        pair.last_input_ms = 0;
        pair.to_master.head = pair.to_master.size = pair.to_slave.head = pair.to_slave.size = 0;
        state = kMaster | i;
        return 0;
    }
    return SX_ENOSPC;
}

int open_slave(device::Device& driver, const cred::Credentials&, uint64_t& state) {
    const auto index = static_cast<unsigned>(&driver - g_slaves);
    Pair& pair = g_pairs[index];
    if (!pair.master_open || pair.locked) return SX_EIO;
    ++pair.slave_opens;
    pair.slave_seen = true;
    state = index;
    return 0;
}

void commit_input(Pair& pair) {
    const Queue& q = pair.to_slave;
    if (q.size > pair.committed)
        pair.input_marks[(q.head + q.size - 1) % kBuffer] = InputMark::end;
    pair.committed = q.size;
}

void close_endpoint(uint64_t state) {
    Pair& pair = g_pairs[state & ~kMaster];
    if ((state & kMaster) != 0) {
        pair.master_open = false;
        if (pair.published != nullptr) {
            vfs::unpublish_device(*pair.published);
            pair.published = nullptr;
        }
        // Only the Linux subsystem claims controlling PTYs. Raw endpoints
        // must still let the slave drain its queued input before EOF.
        if (pair.session) {
            if (g_terminal_hangup) g_terminal_hangup(pair.session, pair.foreground_group);
            pair.to_slave.head = pair.to_slave.size = pair.committed = 0;
        } else if (pair.mode.local & kIcanon) {
            commit_input(pair);
        }
        pair.session = pair.foreground_group = 0;
    } else {
        if (--pair.slave_opens == 0) {
            pair.to_slave.size = pair.to_slave.head = pair.committed = 0;
        }
    }
}

int endpoint_control(uint64_t& state, uint64_t request, uint64_t argument, uint32_t) {
    const bool master = (state & kMaster) != 0;
    const auto index = static_cast<uint32_t>(state & ~kMaster);
    Pair& pair = g_pairs[index];
    switch (request) {
        case PTY_IOC_GET_NUMBER:
            if (!master) return -SX_ENOTTY;
            return sx::copy_to_user(argument, &index, sizeof(index)) ? 0 : -SX_EINVAL;
        case PTY_IOC_SET_LOCK: {
            if (!master) return -SX_ENOTTY;
            int32_t requested = 0;
            if (!sx::copy_from_user(&requested, argument, sizeof(requested))) return -SX_EINVAL;
            pair.locked = requested != 0;
            return 0;
        }
        case PTY_IOC_GET_SIZE:
            return sx::copy_to_user(argument, &pair.size, sizeof(pair.size)) ? 0 : -SX_EINVAL;
        case PTY_IOC_SET_SIZE: {
            savanxp_pty_size size = {};
            if (!sx::copy_from_user(&size, argument, sizeof(size))) return -SX_EINVAL;
            if (memcmp(&pair.size, &size, sizeof(size)) == 0) return 0;
            pair.size = size;
            if (pair.master_open && pair.session && pair.foreground_group && g_terminal_signal)
                g_terminal_signal(pair.session, pair.foreground_group, kSignalWinch);
            return 0;
        }
        case PTY_IOC_GET_MODE:
            return sx::copy_to_user(argument, &pair.mode, sizeof(pair.mode)) ? 0 : -SX_EINVAL;
        case PTY_IOC_SET_MODE:
        case PTY_IOC_SET_MODE_DRAIN:
        case PTY_IOC_SET_MODE_FLUSH: {
            savanxp_pty_mode mode{};
            if (!sx::copy_from_user(&mode, argument, sizeof(mode))) return -SX_EINVAL;
            if (mode.line != 0) return -SX_EINVAL;
            // Bytes queued for the master are already processed at write.
            if (request == PTY_IOC_SET_MODE_FLUSH) {
                pair.to_slave.head = pair.to_slave.size = pair.committed = 0;
            } else if ((mode.local ^ pair.mode.local) & kIcanon) {
                Queue& q = pair.to_slave;
                unsigned kept = 0;
                for (unsigned i = 0; i < q.size; ++i) {
                    const unsigned from = (q.head + i) % kBuffer;
                    if (pair.input_marks[from] == InputMark::eof) continue;
                    const unsigned to = (q.head + kept++) % kBuffer;
                    q.bytes[to] = q.bytes[from];
                    pair.input_marks[to] = InputMark::none;
                }
                q.size = kept;
                pair.committed = 0;
                if (mode.local & kIcanon) commit_input(pair);
            }
            pair.mode = mode;
            return 0;
        }
        default:
            return -SX_ENOTTY;
    }
}

device::Device g_master = {
    .name = "ptmx",
    .read = nullptr,
    .write = nullptr,
    .ioctl = nullptr,
    .close = nullptr,
    .can_read = nullptr,
    .ioctl_state = endpoint_control,
    .open_state = open_master,
    .close_state = close_endpoint,
};

} // namespace

namespace pty {

void initialize() {
    for (auto& slave : g_slaves) {
        slave = g_master;
        slave.name = "pts";
        slave.open_state = open_slave;
    }
    if (vfs::ensure_directory("/dev/pts") != nullptr)
        (void)device::register_node("/dev/ptmx", &g_master, true);
}

void register_terminal_events(TerminalSignal signal, TerminalAccess access, TerminalHangup hangup) {
    g_terminal_signal = signal;
    g_terminal_access = access;
    g_terminal_hangup = hangup;
}

bool is_device(const device::Device* driver) {
    if (driver == &g_master) return true;
    for (const auto& slave : g_slaves)
        if (driver == &slave) return true;
    return false;
}

bool claim_terminal(uint64_t state, uint32_t session, uint32_t group) {
    Pair& pair = g_pairs[state & ~kMaster];
    if (state & kMaster || !session || !pair.master_open || (pair.session && pair.session != session)) return false;
    for (const auto& p : g_pairs) if (&p != &pair && p.master_open && p.session == session) return false;
    if (!pair.session) {
        pair.session = session; pair.foreground_group = group;
        pair.mode = {0x500, kOpost | kOnlcr, 0xbf, 0x8a3b, 0, {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26}};
        commit_input(pair);
    }
    return true;
}
bool controlling_path(uint32_t session, char path[12]) {
    if (session) for (unsigned i = 0; i < kPairs; ++i)
        if (g_pairs[i].master_open && g_pairs[i].session == session) { slave_path(i, path); return true; }
    return false;
}
uint32_t session_of(uint64_t state) {
    const Pair& p = g_pairs[state & ~kMaster];
    return p.master_open ? p.session : 0;
}
int foreground(uint64_t state, uint32_t session) {
    if (!session_of(state) || (!(state & kMaster) && session_of(state) != session)) return -SX_ENOTTY;
    return g_pairs[state & ~kMaster].foreground_group;
}
int set_foreground(uint64_t state, uint32_t session, uint32_t group) {
    if (!session_of(state) || session_of(state) != session) return -SX_ENOTTY;
    g_pairs[state & ~kMaster].foreground_group = group;
    return 0;
}

bool readable(uint64_t state) {
    const Pair& pair = g_pairs[state & ~kMaster];
    if (state & kMaster) return pair.to_master.size || (!pair.slave_opens && pair.slave_seen);
    if (!pair.master_open) return true;
    if (pair.mode.local & kIcanon) return pair.committed != 0;
    const unsigned minimum = pair.mode.chars[kTime] ? 1 : pair.mode.chars[kMin];
    return pair.to_slave.size >= (minimum ? minimum : 1);
}
bool writable(uint64_t state) {
    const Pair& pair = g_pairs[state & ~kMaster];
    return state & kMaster ? pair.slave_opens && pair.to_slave.size < kBuffer :
        pair.master_open && pair.to_master.size < kBuffer;
}
bool hungup(uint64_t state) {
    const Pair& pair = g_pairs[state & ~kMaster];
    return state & kMaster ? !pair.slave_opens && pair.slave_seen : !pair.master_open;
}

static void push(Queue& q, uint8_t byte) {
    q.bytes[(q.head + q.size) % kBuffer] = byte;
    ++q.size;
}
static void push_input(Pair& pair, uint8_t byte, InputMark mark) {
    Queue& q = pair.to_slave;
    pair.input_marks[(q.head + q.size) % kBuffer] = mark;
    push(q, byte);
}
static bool newline_output(const Pair& pair, uint8_t ch) {
    return ch == '\n' && (pair.mode.output & (kOpost | kOnlcr)) == (kOpost | kOnlcr);
}
static void output_byte(Pair& pair, uint8_t ch) {
    if (newline_output(pair, ch)) push(pair.to_master, '\r');
    push(pair.to_master, ch);
}
static bool input_byte(Pair& pair, uint8_t ch) {
    if (ch == '\r') {
        if (pair.mode.input & kIgncr) return true;
        if (pair.mode.input & kIcrnl) ch = '\n';
    } else if (ch == '\n' && (pair.mode.input & kInlcr)) ch = '\r';
    if (ch && (pair.mode.local & kIsig) && pair.session && pair.foreground_group && g_terminal_signal) {
        const unsigned sig = ch == pair.mode.chars[kIntr] ? kSignalInterrupt :
            ch == pair.mode.chars[kQuit] ? kSignalQuit : ch == pair.mode.chars[kSusp] ? kSignalSuspend : 0;
        if (sig) {
            if (!(pair.mode.local & kNoflsh)) {
                pair.to_master.head = pair.to_master.size = 0;
                pair.to_slave.head = pair.to_slave.size = pair.committed = 0;
            }
            if ((pair.mode.local & kEcho) && pair.to_master.size + 2 <= kBuffer) {
                if ((pair.mode.local & kEchoctl) && ch < 32) { output_byte(pair, '^'); ch += '@'; }
                output_byte(pair, ch);
            }
            g_terminal_signal(pair.session, pair.foreground_group, sig);
            return true;
        }
    }
    const bool canonical = pair.mode.local & kIcanon;
    if (canonical && ch && ch == pair.mode.chars[kEof]) {
        Queue& q = pair.to_slave;
        if (q.size > pair.committed) {
            commit_input(pair);
        } else {
            if (q.size == kBuffer) return false;
            push_input(pair, 0, InputMark::eof);
            pair.committed = q.size;
        }
        return true;
    }
    if (canonical && ch && (ch == pair.mode.chars[kErase] || ch == pair.mode.chars[kKill])) {
        const bool erase = ch == pair.mode.chars[kErase];
        const unsigned pending = pair.to_slave.size - pair.committed;
        if (erase && !pending) return true;
        if ((pair.mode.local & (kEcho | kEchoe)) == (kEcho | kEchoe) && erase) {
            if (pair.to_master.size + 3 > kBuffer) return false;
            output_byte(pair, '\b'); output_byte(pair, ' '); output_byte(pair, '\b');
        }
        pair.to_slave.size -= erase ? 1 : pending;
        return true;
    }
    const bool end = canonical && (ch == '\n' || (ch && ch == pair.mode.chars[kEol]));
    if (pair.to_slave.size >= kBuffer) return false;
    // Keep the final slot for a delimiter even on an overlong edited line.
    if (canonical && !end && pair.to_slave.size + 1 == kBuffer && !pair.committed) return true;
    const bool echo = (pair.mode.local & kEcho) || (ch == '\n' && (pair.mode.local & kEchonl));
    if (echo && pair.to_master.size + (newline_output(pair, ch) ? 2 : 1) > kBuffer) return false;
    push_input(pair, ch, end ? InputMark::end : InputMark::none);
    if (end) pair.committed = pair.to_slave.size;
    if (echo) output_byte(pair, ch);
    return true;
}

static int transfer_bytes(process::Process& proc, const object::IoObject& file,
                          uint64_t buffer, size_t count, bool write, bool timed_out = false) {
    if (!count) return 0;
    const bool master = (file.device_state & kMaster) != 0;
    Pair& pair = g_pairs[file.device_state & ~kMaster];
    if (!master && pair.master_open && pair.session && g_terminal_access &&
        (!write || (pair.mode.local & kTostop))) {
        const int access = g_terminal_access(proc, pair.session, pair.foreground_group, write);
        if (access) return access;
    }
    Queue& q = write ? (master ? pair.to_slave : pair.to_master) : (master ? pair.to_master : pair.to_slave);
    if (write && (master ? !pair.slave_opens : !pair.master_open)) return -SX_EIO;
    if (write && (master ? pair.mode.input || pair.mode.local : pair.mode.output & kOpost)) {
        unsigned done = 0;
        const unsigned cap = count < kBuffer ? count : kBuffer;
        for (; done < cap; ++done) {
            uint8_t byte = 0;
            if (!process::read_from_process_memory(proc, &byte, buffer + done, 1))
                return done ? static_cast<int>(done) : -SX_EINVAL;
            if (master) {
                const unsigned queued = q.size;
                if (!input_byte(pair, byte)) break;
                if (q.size > queued) pair.last_input_ms = process::current_uptime_ms();
            } else {
                if (q.size + (newline_output(pair, byte) ? 2 : 1) > kBuffer) break;
                output_byte(pair, byte);
            }
        }
        return done ? static_cast<int>(done) : -SX_EAGAIN;
    }
    unsigned available = write ? kBuffer - q.size : q.size;
    if (!write && !master) {
        if (pair.mode.local & kIcanon) {
            available = pair.committed;
            if (available && pair.input_marks[q.head] == InputMark::eof) {
                q.head = (q.head + 1) % kBuffer;
                --q.size;
                --pair.committed;
                return 0;
            }
            for (unsigned i = 0; i < available; ++i) {
                if (pair.input_marks[(q.head + i) % kBuffer] == InputMark::end) {
                    available = i + 1;
                    break;
                }
            }
        } else if (pair.master_open) {
            const size_t needed = pair.mode.chars[kMin] < count ? pair.mode.chars[kMin] : count;
            const bool timed = pair.mode.chars[kTime] != 0;
            if (!available && (timed_out || (!needed && !timed))) return 0;
            if (!(file.open_flags & process::open_nonblock) && !timed_out &&
                (q.size < needed || (!needed && timed && !available))) return -SX_EAGAIN;
        }
    }
    if (!available) {
        if (!write && hungup(file.device_state)) return master ? -SX_EIO : 0;
        return -SX_EAGAIN;
    }
    unsigned copied = 0;
    if (available > count) available = count;
    const unsigned first = write ? (q.head + q.size) % kBuffer : q.head;
    while (copied < available) {
        const unsigned index = (first + copied) % kBuffer;
        unsigned chunk = kBuffer - index;
        if (chunk > available - copied) chunk = available - copied;
        bool ok = write ? process::read_from_process_memory(proc, q.bytes + index, buffer + copied, chunk) :
            process::write_to_process_memory(proc, buffer + copied, q.bytes + index, chunk);
        if (!ok) break;
        copied += chunk;
    }
    if (write) {
        if (master && copied) {
            for (unsigned i = 0; i < copied; ++i) pair.input_marks[(first + i) % kBuffer] = InputMark::none;
            pair.last_input_ms = process::current_uptime_ms();
        }
        q.size += copied;
    } else {
        q.size -= copied; q.head = (q.head + copied) % kBuffer;
        if (!master) pair.committed -= copied < pair.committed ? copied : pair.committed;
    }
    return copied ? static_cast<int>(copied) : -SX_EINVAL;
}

int transfer(process::Thread& self, uint64_t fd, object::IoObject& file,
             uint64_t buffer, size_t count, bool write, bool may_block) {
    const int result = transfer_bytes(*self.process, file, buffer, count, write);
    if (result != -SX_EAGAIN || !may_block || (file.open_flags & process::open_nonblock)) return result;
    process::clear_wait_state(self);
    self.wait_reason = write ? process::WaitReason::pty_write : process::WaitReason::pty_read;
    self.wait_ticket = fd;
    // Pin the exact open description while parked; a concurrent close/reopen
    // of the descriptor must not redirect an in-flight read into another PTY.
    self.wait_handle_count = 1;
    self.wait_reserved = 1;
    self.waited_objects[0] = &file.header;
    object::retain(&file.header);
    self.blocked_read_buffer = buffer;
    self.blocked_read_capacity = count;
    const Pair& pair = g_pairs[file.device_state & ~kMaster];
    if (!write && !(file.device_state & kMaster) && !(pair.mode.local & kIcanon) &&
        (!pair.mode.chars[kMin] || pair.to_slave.size) && pair.mode.chars[kTime])
        self.wake_deadline_ms = process::current_uptime_ms() + 100u * pair.mode.chars[kTime];
    self.state = process::State::blocked_wait;
    return process::kBlockedResult;
}

void recheck(process::Thread& thread) {
    // A stopped job must not consume bytes while the shell retakes the terminal.
    if (thread.process->stop_signal) return;
    const auto fd = thread.wait_ticket;
    const bool write = thread.wait_reason == process::WaitReason::pty_write;
    const auto access = write ? object::access_write : object::access_read;
    auto* file = process::detail::fd_to_io_object(*thread.process, fd, access);
    int result = -SX_EBADF;
    if (file && &file->header == thread.waited_objects[0] &&
        file->kind == process::HandleKind::device && is_device(file->device)) {
        const Pair& pair = g_pairs[file->device_state & ~kMaster];
        const auto now = process::current_uptime_ms();
        auto& deadline = thread.wake_deadline_ms;
        if (!write && !(file->device_state & kMaster) && !(pair.mode.local & kIcanon) &&
            pair.mode.chars[kTime]) {
            const unsigned interval = 100u * pair.mode.chars[kTime];
            if (pair.mode.chars[kMin]) {
                // Inter-byte timing starts with input and restarts on arrival.
                const auto arrival_deadline = pair.last_input_ms + interval;
                if (!pair.to_slave.size) deadline = 0;
                else if (arrival_deadline > deadline) deadline = arrival_deadline;
            } else if (!deadline) deadline = now + interval;
        } else deadline = 0;
        result = transfer_bytes(*thread.process, *file, thread.blocked_read_buffer,
                                thread.blocked_read_capacity, write, deadline && now >= deadline);
    }
    if (result == -SX_EAGAIN) return;
    thread.blocked_read_buffer = thread.blocked_read_capacity = 0;
    process::detail::complete_blocked_wait(thread, result);
}

bool is_slave_name(const char* name) {
    if (strncmp(name, "pts/", 4) != 0) return false;
    name += 4;
    if (name[0] < '0' || name[0] > '9') return false;
    unsigned index = static_cast<unsigned>(name[0] - '0');
    if (name[1] != '\0') {
        if (index == 0 || name[1] < '0' || name[1] > '9' || name[2] != '\0') return false;
        index = 10 * index + static_cast<unsigned>(name[1] - '0');
    }
    return index < kPairs;
}

} // namespace pty
