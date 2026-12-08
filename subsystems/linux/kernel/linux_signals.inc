/* Bounded Linux signal and interval timer profile. Pending state is under
 * the scheduler lock; frames are installed on the CPU running the handler. */

bool default_ignored(unsigned sig) { return sig == kSigChld || sig == kSigCont || sig == kSigWinch; }

bool supported_signal(unsigned sig) {
    switch (sig) {
        case kSigHup: case kSigInt: case kSigQuit: case kSigKill: case kSigPipe:
        case kSigAlrm: case kSigTerm: case kSigChld: case kSigCont: case kSigStop:
        case kSigTstp: case kSigTtin: case kSigTtou: case kSigWinch:
        case kSigUsr1: case kSigUsr2: return true;
        default: return false;
    }
}

int64_t linux_sigaction(process::Process& proc, const process::SavedContext& c) {
    if (c.r10 != sizeof(uint64_t) || c.rdi == 0 || c.rdi > kSigMax) return -abi::kEINVAL;
    if (c.rsi && (c.rdi == kSigKill || c.rdi == kSigStop)) return -abi::kEINVAL;
    auto* state = state_of(proc);
    if (!state) return -abi::kENOMEM;
    SignalAction next = {};
    if (c.rsi != 0) {
        if (!sx::copy_from_user(&next, c.rsi, sizeof(next))) return -abi::kEFAULT;
        // A handler is only taken for a signal SSLX can deliver; SIG_DFL and
        // SIG_IGN are accepted for any, since nothing raises the others.
        if (next.handler > 1 && !supported_signal(c.rdi)) return -abi::kENOSYS;
        // SA_NOCLDWAIT is the one flag left out: it changes how children
        // are reaped, not how a handler runs.
        constexpr uint64_t kTaken = kSaRestorer | kSaRestart | kSaOnStack | kSaSiginfo | kSaNoDefer | kSaResetHand;
        if ((next.flags & ~(kTaken | (c.rdi == kSigChld ? kSaNoCldStop : 0))) != 0) return -abi::kENOSYS;
        if (next.handler > 1 && ((next.flags & kSaRestorer) == 0 || next.restorer == 0)) return -abi::kEINVAL;
        next.mask &= ~kForcedUnblocked;
    }
    if (c.rdx && !sx::copy_to_user(c.rdx, &state->actions[c.rdi], sizeof(SignalAction))) return -abi::kEFAULT;
    if (c.rsi != 0) {
        state->actions[c.rdi] = next;
        if (next.handler == 1 || (!next.handler && default_ignored(c.rdi)))
            state->signals_pending &= ~signal_bit(c.rdi);
    }
    return 0;
}

int64_t linux_sigprocmask(process::Thread& thread, const process::SavedContext& c) {
    if (c.r10 != sizeof(uint64_t)) return -abi::kEINVAL;
    auto* state = thread_state_of(thread);
    if (!state) return -abi::kENOMEM;
    uint64_t mask = 0;
    if (c.rsi && c.rdi > 2) return -abi::kEINVAL;
    if (c.rsi && !sx::copy_from_user(&mask, c.rsi, sizeof(mask))) return -abi::kEFAULT;
    if (c.rdx && !sx::copy_to_user(c.rdx, &state->signal_mask, sizeof(mask))) return -abi::kEFAULT;
    if (c.rsi) {
        mask &= ~kForcedUnblocked;
        if (c.rdi == 0) state->signal_mask |= mask;         // SIG_BLOCK
        else if (c.rdi == 1) state->signal_mask &= ~mask;   // SIG_UNBLOCK
        else state->signal_mask = mask;                   // SIG_SETMASK
    }
    return 0;
}

bool alarm_ms(const Timeval& t, uint64_t& result) {
    if (t.sec < 0 || t.usec < 0 || t.usec >= 1000000 ||
        static_cast<uint64_t>(t.sec) > (UINT64_MAX / 2 - 1000) / 1000) return false;
    result = static_cast<uint64_t>(t.sec) * 1000 + (static_cast<uint64_t>(t.usec) + 999) / 1000;
    return true;
}
Timeval alarm_timeval(uint64_t ms) {
    return {static_cast<int64_t>(ms / 1000), static_cast<int64_t>((ms % 1000) * 1000)};
}

constexpr SignalInfo kKernelInfo = {kSiKernel, 0, 0, 0};

// Marks `sig` pending; a signal already pending keeps its first siginfo.
void mark_pending(ProcessState& state, unsigned sig, const SignalInfo& info) {
    if (!(state.signals_pending & signal_bit(sig))) state.pending_info[sig] = info;
    state.signals_pending |= signal_bit(sig);
}

void expire_alarm(ProcessState& state, uint64_t now) {
    if (state.alarm_deadline_ms == 0 || now < state.alarm_deadline_ms) return;
    if (state.actions[kSigAlrm].handler != 1) mark_pending(state, kSigAlrm, kKernelInfo);
    if (state.alarm_period_ms != 0) {
        const uint64_t next = state.alarm_period_ms - (now - state.alarm_deadline_ms) % state.alarm_period_ms;
        state.alarm_deadline_ms = now < UINT64_MAX - next ? now + next : 0;
    } else {
        state.alarm_deadline_ms = 0;
    }
}

int64_t linux_itimer(process::Process& proc, const process::SavedContext& c) {
    const bool alarm = c.rax == abi::kSysAlarm;
    if (!alarm && c.rdi != 0) return c.rdi < 3 ? -abi::kENOSYS : -abi::kEINVAL;
    auto* state = state_of(proc);
    if (!state) return -abi::kENOMEM;
    const uint64_t now = process::current_uptime_ms();
    expire_alarm(*state, now);
    const uint64_t remaining = state->alarm_deadline_ms > now ? state->alarm_deadline_ms - now : 0;
    uint64_t value = 0, period = 0;
    if (alarm) {
        value = static_cast<uint64_t>(static_cast<uint32_t>(c.rdi)) * 1000;
    } else if (c.rax == abi::kSysSetitimer && c.rsi) {
        Itimerval next = {};
        if (!sx::copy_from_user(&next, c.rsi, sizeof(next))) return -abi::kEFAULT;
        if (!alarm_ms(next.value, value) || !alarm_ms(next.interval, period)) return -abi::kEINVAL;
    }
    if (value && now > UINT64_MAX - value) return -abi::kEINVAL;
    const Itimerval old = {alarm_timeval(state->alarm_period_ms), alarm_timeval(remaining)};
    if (c.rax == abi::kSysGetitimer) {
        return sx::copy_to_user(c.rsi, &old, sizeof(old)) ? 0 : -abi::kEFAULT;
    }
    if (!alarm && c.rdx && !sx::copy_to_user(c.rdx, &old, sizeof(old))) return -abi::kEFAULT;
    state->alarm_deadline_ms = value ? now + value : 0;
    state->alarm_period_ms = value ? period : 0;
    return alarm ? static_cast<int64_t>(remaining / 1000 + (remaining % 1000 != 0)) : 0;
}

void linux_signals_copied(process::Process& child) {
    // fork inherits dispositions but gets neither an interval timer nor a
    // pending signals. This also covers same-subsystem spawn.
    if (auto* state = state_of(child)) {
        state->alarm_deadline_ms = 0;
        state->alarm_period_ms = 0;
        state->signals_pending = 0;
    }
}

ThreadState* peek_linux_thread(process::Thread& thread) {
    return thread.subsystem_state_bytes == sizeof(ThreadState) ?
        reinterpret_cast<ThreadState*>(thread.subsystem_state) : nullptr;
}

void queue_signal(process::Process& proc, unsigned sig, const SignalInfo& info = kKernelInfo) {
    auto* state = state_of(proc);
    if (!state || proc.life != process::Lifecycle::alive || proc.exit_requested) return;
    if (sig == kSigCont) {
        state->signals_pending &= ~kStopBits;
        process::set_process_stopped(proc, 0);
    } else if (signal_bit(sig) & kStopBits) {
        state->signals_pending &= ~signal_bit(kSigCont);
    }
    const auto handler = state->actions[sig].handler;
    if (handler == 1 || (!handler && default_ignored(sig))) return;
    if (!handler && (signal_bit(sig) & kStopBits)) {
        auto* thread = process::primary_thread(proc);
        const auto* in = thread ? peek_linux_thread(*thread) : nullptr;
        if (!in || !(in->signal_mask & signal_bit(sig))) {
            process::set_process_stopped(proc, sig);
            return;
        }
    }
    if (sig == kSigKill && proc.stop_signal && process::current() != &proc) {
        proc.exit_signal = sig;
        process::detail::terminate_process(proc, 128 + sig);
        return;
    }
    mark_pending(*state, sig, info);
}

void linux_child_event(process::Process& parent, process::Process& child, bool exited) {
    const auto* state = state_of(parent);
    if (!state || (!exited && (state->actions[kSigChld].flags & kSaNoCldStop))) return;
    const uint32_t uid = child.credentials.uid;
    SignalInfo info = {kCldExited, child.pid, uid, child.exit_code & 255};
    if (exited && child.exit_signal) info = {kCldKilled, child.pid, uid, child.exit_signal};
    else if (!exited && child.stop_signal) info = {kCldStopped, child.pid, uid, child.stop_signal};
    else if (!exited) info = {kCldContinued, child.pid, uid, static_cast<int32_t>(kSigCont)};
    queue_signal(parent, kSigChld, info);
}

void linux_terminal_signal(uint32_t session, uint32_t group, unsigned sig) {
    struct Request { uint32_t session, group; unsigned sig; } request{session, group, sig};
    process::visit_processes([](process::Process& target, void* arg) {
        const auto& req = *static_cast<Request*>(arg);
        const auto* state = state_of(target);
        if (state && target.life == process::Lifecycle::alive &&
            state->session == req.session && state->pgroup == req.group) queue_signal(target, req.sig);
    }, &request);
}

int linux_background_terminal(process::Process& proc, uint32_t session, uint32_t foreground, bool write) {
    const auto* state = state_of(proc);
    if (!state || state->session != session || state->pgroup == foreground) return 0;
    const unsigned sig = write ? kSigTtou : kSigTtin;
    auto* thread = process::primary_thread(proc);
    const auto* in = thread ? peek_linux_thread(*thread) : nullptr;
    const auto handler = state->actions[sig].handler;
    if (handler == 1 || (in && (in->signal_mask & signal_bit(sig)))) return write ? 0 : -abi::kEIO;
    if (!proc.stop_signal) {
        if (handler) queue_signal(proc, sig);
        else linux_terminal_signal(session, state->pgroup, sig);
    }
    return handler ? -abi::kEINTR : -abi::kEAGAIN;
}

void linux_terminal_hangup(uint32_t session, uint32_t foreground) {
    // The leader loses its controlling terminal. Notify the foreground group
    // even if the terminal emulator asked the leader to exit before closing.
    struct Request { uint32_t session, foreground; } request{session, foreground};
    process::visit_processes([](process::Process& target, void* arg) {
        const auto& req = *static_cast<Request*>(arg);
        const auto* state = state_of(target);
        if (state && target.life == process::Lifecycle::alive && state->session == req.session &&
            (target.pid == req.session || state->pgroup == req.foreground)) {
            queue_signal(target, kSigHup);
            queue_signal(target, kSigCont);
        }
    }, &request);
}

int linux_kill(process::Process& self, int32_t pid, int32_t sig) {
    if (sig < 0 || sig > 64) return -abi::kEINVAL;
    if ((sig && !supported_signal(sig)) || pid == -1 || pid == INT32_MIN) return -abi::kENOSYS;
    const auto* state = session_of(self);
    if (!state) return -abi::kENOMEM;
    struct Request {
        process::Process& self;
        uint32_t value, session;
        unsigned sig;
        bool group, found, allowed;
    } req{self, pid > 0 ? static_cast<uint32_t>(pid) : pid == 0 ? state->pgroup : static_cast<uint32_t>(-pid),
          state->session, static_cast<unsigned>(sig), pid <= 0, false, false};
    process::visit_processes([](process::Process& target, void* arg) {
        auto& req = *static_cast<Request*>(arg);
        const auto* other = state_of(target);
        if (!other || target.life != process::Lifecycle::alive) return;
        if (req.group ? (other->pgroup != req.value) : (target.pid != req.value)) return;
        req.found = true;
        const auto& sender = req.self.credentials;
        const auto& receiver = target.credentials;
        if (sender.euid && sender.uid != receiver.uid && sender.euid != receiver.uid &&
            !(req.sig == kSigCont && req.session == other->session)) return;
        req.allowed = true;
        if (req.sig) queue_signal(target, req.sig, {kSiUser, req.self.pid, sender.uid, 0});
    }, &req);
    return req.allowed ? 0 : req.found ? -abi::kEPERM : -3; // ESRCH
}

void tick_signals(process::Thread& thread, uint64_t now) {
    auto* state = state_of(*thread.process);
    if (!state) return;
    expire_alarm(*state, now);
    auto* in = peek_linux_thread(thread);
    const auto pending = state->signals_pending & ~(in ? in->signal_mask : 0);
    // Do not tear a target down from a device close callback: it may itself
    // hold device references. At the scheduler tick a blocked target can
    // safely be reaped even if it was waiting on a pipe instead of the PTY.
    if ((pending & signal_bit(kSigHup)) && !state->actions[kSigHup].handler &&
        !thread.process->exit_requested && process::current() != thread.process &&
        (thread.state == process::State::blocked_read || thread.state == process::State::blocked_write ||
         thread.state == process::State::blocked_wait)) {
        auto& target = *thread.process;
        target.exit_signal = kSigHup;
        process::detail::terminate_process(target, 128 + kSigHup);
        return;
    }
    if (!pending || thread.state != process::State::blocked_wait || thread.process->stop_signal) return;

    // The calls Linux restarts after an SA_RESTART handler: wait4, terminal
    // and socket transfers. poll, select, nanosleep and connect are not; a
    // parked call has not touched rax, so it still holds the number.
    auto arm = [in](uint64_t number) { if (in) { in->restart_armed = true; in->restart_syscall = number; } };
    if (thread.wait_reason == process::WaitReason::linux_child) {
        if (pending & ~signal_bit(kSigChld)) {
            arm(thread.context->rax);
            process::detail::complete_blocked_wait(thread, -abi::kEINTR);
        }
    } else if (in && (in->tcp_connect_wait || in->inet_io_wait)) {
        if (in->inet_io_wait) arm(in->inet_syscall);
        in->tcp_connect_wait = false;
        in->inet_io_wait = 0;
        process::detail::complete_blocked_wait(thread, -abi::kEINTR);
    } else if (in && in->poll_active) {
        in->poll_active = in->select_active = false;
        process::detail::complete_blocked_wait(thread, -abi::kEINTR);
    } else if (thread.wait_reason == process::WaitReason::pty_read || thread.wait_reason == process::WaitReason::pty_write) {
        thread.blocked_read_buffer = thread.blocked_read_capacity = 0;
        arm(thread.context->rax);
        process::detail::complete_blocked_wait(thread, -abi::kEINTR);
    } else if (thread.wait_reason == process::WaitReason::object && thread.sleep_timer &&
               thread.wait_handle_count == 1 && thread.waited_objects[0] == &thread.sleep_timer->header) {
        const auto due = thread.sleep_timer->due_ms;
        const uint64_t left = due > now ? due - now : 0;
        const abi::Timespec remainder = {static_cast<int64_t>(left / 1000), static_cast<int64_t>((left % 1000) * 1000000)};
        const bool copied = !in || !in->sleep_remainder ||
            process::write_to_process_memory(*thread.process, in->sleep_remainder, &remainder, sizeof(remainder));
        object::cancel_timer(thread.sleep_timer);
        process::detail::complete_blocked_wait(thread, copied ? -abi::kEINTR : -abi::kEFAULT);
    }
}

// Linux's x86-64 rt_sigframe: the restorer the handler returns to, then the
// ucontext (flags, link, the alternate stack, the machine context and the
// signal mask) and the siginfo. The FXSAVE image sits above it, 64-aligned,
// and the machine context points at it. Everything a handler returns to is
// in this frame, which it may edit; rt_sigreturn reads it back.
struct SignalMachineContext {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, flags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2, fpstate, reserved[8];
};
struct SignalFrame {
    uint64_t restorer, flags, link, stack_pointer;
    uint32_t stack_flags, pad;
    uint64_t stack_size;
    SignalMachineContext machine;
    uint64_t mask;
    uint8_t info[128];
};
static_assert(sizeof(SignalMachineContext) == 256 && offsetof(SignalFrame, machine) == 48 &&
              offsetof(SignalFrame, mask) == 304 && sizeof(SignalFrame) == 440);
struct AltStack {
    uint64_t sp;
    uint32_t flags, pad;
    uint64_t size;
};
static_assert(sizeof(AltStack) == 24);

// UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS. No UC_FP_XSTATE: the image is
// plain FXSAVE.
constexpr uint64_t kUcFlags = 6;
// The rflags bits a frame may change: CF PF AF ZF SF DF OF AC RF. Linux also
// lets TF through; SSLX does not deliver SIGTRAP, so single-stepping stays off.
constexpr uint64_t kFrameFlags = 0x1 | 0x4 | 0x10 | 0x40 | 0x80 | 0x400 | 0x800 | 0x40000 | 0x10000;
// The FXSAVE bytes software may use; cleared so nothing reads as an XSAVE
// marker.
constexpr size_t kFpuSoftwareBytes = 464;
constexpr uint64_t kUserAddressEnd = 0x0000800000000000ull;

bool on_signal_stack(const ThreadState& in, uint64_t sp) {
    // As Linux: with SS_AUTODISARM the stack is never counted as in use.
    if (in.altstack_flags & kSsAutoDisarm) return false;
    return sp > in.altstack_sp && sp - in.altstack_sp <= in.altstack_size;
}
uint32_t altstack_state(const ThreadState& in, uint64_t sp) {
    if (!in.altstack_size) return kSsDisable;
    return on_signal_stack(in, sp) ? kSsOnStack : 0;
}

// sigaltstack's rules, from the call and from rt_sigreturn (which ignores
// the result). `sp` is the stack the caller runs on.
int64_t set_altstack(ThreadState& in, const AltStack& next, uint64_t sp) {
    if (on_signal_stack(in, sp)) return -abi::kEPERM;
    const uint32_t mode = next.flags & ~kSsAutoDisarm;
    if (mode != 0 && mode != kSsOnStack && mode != kSsDisable) return -abi::kEINVAL;
    if (mode == kSsDisable) {
        in.altstack_sp = in.altstack_size = 0;
    } else {
        if (next.size < kMinSignalStack) return -abi::kENOMEM;
        in.altstack_sp = next.sp;
        in.altstack_size = next.size;
    }
    in.altstack_flags = next.flags;
    return 0;
}

int64_t linux_sigaltstack(process::Thread& thread, const process::SavedContext& c) {
    auto* in = thread_state_of(thread);
    if (!in) return -abi::kENOMEM;
    const AltStack old = {in->altstack_sp, altstack_state(*in, c.rsp) | (in->altstack_flags & kSsAutoDisarm),
                          0, in->altstack_size};
    if (c.rdi) {
        AltStack next = {};
        if (!sx::validate_user_range(c.rdi, sizeof(next), false) || !sx::copy_from_user(&next, c.rdi, sizeof(next)))
            return -abi::kEFAULT;
        if (const int64_t result = set_altstack(*in, next, c.rsp)) return result;
    }
    if (c.rsi && (!sx::validate_user_range(c.rsi, sizeof(old), true) || !sx::copy_to_user(c.rsi, &old, sizeof(old))))
        return -abi::kEFAULT;
    return 0;
}

// The FPU image a signal handler starts with: the boot-time clean state.
// A timer ISR's kernel stack need not enter C with SysV alignment, and
// FXSAVE/FXRSTOR require an actually aligned address.
#define SSLX_ALIGNED_FPU(name) \
    uint8_t name##_storage[arch::kFpuStateSize + 15]; \
    auto* name = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(name##_storage) + 15) & ~uintptr_t{15})

void resume_for_signal(process::Thread& thread, process::SavedContext& c) {
    auto* state = state_of(*thread.process);
    if (!state || c.cs != arch::kUserCodeSelector) return;
    auto* in = peek_linux_thread(thread);
    // Only the return from the interrupted call may restart it.
    const bool restart = in && in->restart_armed;
    if (in) in->restart_armed = false;
    const auto available = state->signals_pending & ~(in ? in->signal_mask : 0);
    if (!available) return;
    const unsigned sig = available & signal_bit(kSigKill) ? kSigKill : static_cast<unsigned>(__builtin_ctzll(available)) + 1;
    state->signals_pending &= ~signal_bit(sig);
    const SignalInfo info = state->pending_info[sig];
    const SignalAction action = state->actions[sig];
    if (action.handler == 1) return;
    if (action.handler == 0) {
        if (signal_bit(sig) & kStopBits) process::set_process_stopped(*thread.process, sig);
        else if (!default_ignored(sig)) process::terminate_current_by_signal(sig);
        return;
    }
    if (!in) in = thread_state_of(thread);
    if (!in || !vm::is_user_range_accessible(thread.process->address_space, action.handler, 1, false) ||
        !vm::is_user_range_accessible(thread.process->address_space, action.restorer, 1, false)) {
        process::terminate_current_by_signal(11); // SIGSEGV, as Linux reports it
        return;
    }
    if (restart && static_cast<int64_t>(c.rax) == -abi::kEINTR && (action.flags & kSaRestart)) {
        c.rax = in->restart_syscall;
        c.rip -= 2; // back onto the two-byte syscall instruction
    }

    // Below the 128-byte SysV red zone, or at the top of the alternate stack.
    uint64_t sp = c.rsp - 128;
    const bool nested = on_signal_stack(*in, sp);
    bool entering = false;
    if ((action.flags & kSaOnStack) && altstack_state(*in, sp) == 0) {
        sp = in->altstack_sp + in->altstack_size;
        entering = true;
    }
    // The handler starts with RSP==8 (mod 16), as after an ordinary call.
    const uint64_t fpu_at = (sp - arch::kFpuStateSize) & ~63ull;
    const uint64_t at = ((fpu_at - sizeof(SignalFrame)) & ~15ull) - 8;
    const bool fits = sp > vm::kUserFloor + arch::kFpuStateSize + sizeof(SignalFrame) + 128 && sp < kUserAddressEnd &&
        (!(entering || nested) || (at > in->altstack_sp && at - in->altstack_sp <= in->altstack_size));
    SSLX_ALIGNED_FPU(floating);
    arch::fpu_save(floating);
    memset(floating + kFpuSoftwareBytes, 0, arch::kFpuStateSize - kFpuSoftwareBytes);
    SignalFrame frame = {};
    frame.restorer = action.restorer;
    frame.flags = kUcFlags;
    frame.stack_pointer = in->altstack_sp;
    frame.stack_flags = in->altstack_size ? in->altstack_flags : kSsDisable;
    frame.stack_size = in->altstack_size;
    frame.machine.r8 = c.r8; frame.machine.r9 = c.r9; frame.machine.r10 = c.r10; frame.machine.r11 = c.r11;
    frame.machine.r12 = c.r12; frame.machine.r13 = c.r13; frame.machine.r14 = c.r14; frame.machine.r15 = c.r15;
    frame.machine.rdi = c.rdi; frame.machine.rsi = c.rsi; frame.machine.rbp = c.rbp; frame.machine.rbx = c.rbx;
    frame.machine.rdx = c.rdx; frame.machine.rax = c.rax; frame.machine.rcx = c.rcx; frame.machine.rsp = c.rsp;
    frame.machine.rip = c.rip; frame.machine.flags = c.rflags;
    frame.machine.cs = static_cast<uint16_t>(c.cs); frame.machine.ss = static_cast<uint16_t>(c.ss);
    frame.machine.oldmask = in->signal_mask;
    frame.machine.fpstate = fpu_at;
    frame.mask = in->signal_mask;
    if (action.flags & kSaSiginfo) {
        // The x86-64 siginfo: signo, errno, code, then the kill and SIGCHLD
        // fields (pid, uid, status); utime and stime stay 0.
        const int32_t head[3] = {static_cast<int32_t>(sig), 0, info.code};
        memcpy(frame.info, head, sizeof(head));
        memcpy(frame.info + 16, &info.pid, sizeof(info.pid));
        memcpy(frame.info + 20, &info.uid, sizeof(info.uid));
        if (sig == kSigChld) memcpy(frame.info + 24, &info.status, sizeof(info.status));
    }
    if (!fits || !process::write_to_process_memory(*thread.process, fpu_at, floating, arch::kFpuStateSize) ||
        !process::write_to_process_memory(*thread.process, at, &frame, sizeof(frame))) {
        process::terminate_current_by_signal(11); // SIGSEGV, as Linux reports it
        return;
    }
    if (in->altstack_flags & kSsAutoDisarm) {
        in->altstack_sp = in->altstack_size = 0;
        in->altstack_flags = kSsDisable;
    }
    in->signal_mask |= (action.mask | ((action.flags & kSaNoDefer) ? 0 : signal_bit(sig))) & ~kForcedUnblocked;
    if (action.flags & kSaResetHand) state->actions[sig].handler = 0;
    arch::fpu_init_area(floating);
    arch::fpu_restore(floating);
    c.rdi = sig;
    c.rsi = at + offsetof(SignalFrame, info);
    c.rdx = at + sizeof(uint64_t);
    c.rax = 0;
    c.rsp = at;
    c.rip = action.handler;
    c.rflags &= ~((1ull << 8) | (1ull << 10) | (1ull << 16)); // TF, DF, RF
}

process::SavedContext* linux_sigreturn(process::Thread& thread, process::SavedContext* c) {
    auto* in = thread_state_of(thread);
    // The handler's ret popped the restorer address.
    const uint64_t at = c->rsp - sizeof(uint64_t);
    SignalFrame frame;
    if (!in || !sx::validate_user_range(at, sizeof(frame), false) || !sx::copy_from_user(&frame, at, sizeof(frame))) {
        process::terminate_current_by_signal(11); // SIGSEGV, as Linux reports it
        return c;
    }
    const auto& m = frame.machine;
    SSLX_ALIGNED_FPU(floating);
    arch::fpu_init_area(floating);
    uint32_t mxcsr_mask = 0;
    memcpy(&mxcsr_mask, floating + 28, sizeof(mxcsr_mask));
    if (!mxcsr_mask) mxcsr_mask = 0xffbf;
    if (m.fpstate) {
        // A null image means the clean state, as on Linux. FXRSTOR would
        // fault in the kernel on a reserved MXCSR bit; Linux refuses such a
        // frame with SIGSEGV, and so does SSLX.
        uint32_t mxcsr = 0;
        if (!sx::validate_user_range(m.fpstate, arch::kFpuStateSize, false) ||
            !sx::copy_from_user(floating, m.fpstate, arch::kFpuStateSize) ||
            (memcpy(&mxcsr, floating + 24, sizeof(mxcsr)), (mxcsr & ~mxcsr_mask) != 0)) {
            process::terminate_current_by_signal(11); // SIGSEGV, as Linux reports it
            return c;
        }
    }
    // IRETQ to a non-canonical address faults in the kernel, not the program.
    if (m.rip >= kUserAddressEnd || m.rsp >= kUserAddressEnd) {
        process::terminate_current_by_signal(11); // SIGSEGV, as Linux reports it
        return c;
    }
    c->r8 = m.r8; c->r9 = m.r9; c->r10 = m.r10; c->r11 = m.r11;
    c->r12 = m.r12; c->r13 = m.r13; c->r14 = m.r14; c->r15 = m.r15;
    c->rdi = m.rdi; c->rsi = m.rsi; c->rbp = m.rbp; c->rbx = m.rbx;
    c->rdx = m.rdx; c->rax = m.rax; c->rcx = m.rcx; c->rsp = m.rsp; c->rip = m.rip;
    c->rflags = (c->rflags & ~kFrameFlags) | (m.flags & kFrameFlags);
    c->cs = arch::kUserCodeSelector;
    c->ss = arch::kUserDataSelector;
    arch::fpu_restore(floating);
    in->signal_mask = frame.mask & ~kForcedUnblocked;
    // Linux puts back the alternate stack the frame recorded and ignores a
    // refusal, judging "in use" by the stack being returned to.
    (void)set_altstack(*in, {frame.stack_pointer, frame.stack_flags, 0, frame.stack_size}, c->rsp);
    return c;
}
#undef SSLX_ALIGNED_FPU
