/* Bounded Linux signal and interval timer profile. Pending state is under
 * the scheduler lock; frames are installed on the CPU running the handler. */

bool default_ignored(unsigned sig) { return sig == kSigChld || sig == kSigCont || sig == kSigWinch; }

bool supported_signal(unsigned sig) {
    switch (sig) {
        case kSigHup: case kSigInt: case kSigQuit: case kSigKill: case kSigPipe:
        case kSigAlrm: case kSigTerm: case kSigChld: case kSigCont: case kSigStop:
        case kSigTstp: case kSigTtin: case kSigTtou: case kSigWinch: return true;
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
        // SA_ONSTACK without an alternate stack (sigaltstack is not offered)
        // runs the handler on the normal stack, as Linux does.
        if ((next.flags & ~(kSaRestorer | kSaRestart | kSaOnStack | (c.rdi == kSigChld ? kSaNoCldStop : 0))) != 0) return -abi::kENOSYS;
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

void expire_alarm(ProcessState& state, uint64_t now) {
    if (state.alarm_deadline_ms == 0 || now < state.alarm_deadline_ms) return;
    if (state.actions[kSigAlrm].handler != 1) state.signals_pending |= signal_bit(kSigAlrm);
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

void queue_signal(process::Process& proc, unsigned sig) {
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
    state->signals_pending |= signal_bit(sig);
}

void linux_child_event(process::Process& parent, bool exited) {
    const auto* state = state_of(parent);
    if (state && (exited || !(state->actions[kSigChld].flags & kSaNoCldStop)))
        queue_signal(parent, kSigChld);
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
        if (req.sig) queue_signal(target, req.sig);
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
    if (!pending || thread.state != process::State::blocked_wait || thread.process->stop_signal ||
        (in && in->signal_frame && !(pending & signal_bit(kSigKill)))) return;

    if (thread.wait_reason == process::WaitReason::linux_child) {
        if (pending & ~signal_bit(kSigChld)) process::detail::complete_blocked_wait(thread, -abi::kEINTR);
    } else if (in && (in->tcp_connect_wait || in->inet_io_wait)) {
        in->tcp_connect_wait = false;
        in->inet_io_wait = 0;
        process::detail::complete_blocked_wait(thread, -abi::kEINTR);
    } else if (in && in->poll_active) {
        in->poll_active = in->select_active = false;
        process::detail::complete_blocked_wait(thread, -abi::kEINTR);
    } else if (thread.wait_reason == process::WaitReason::pty_read || thread.wait_reason == process::WaitReason::pty_write) {
        thread.blocked_read_buffer = thread.blocked_read_capacity = 0;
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

// The documented Linux x86-64 frame prefix. This initial one-argument
// profile preserves its continuation in kernel memory; it does not accept
// SA_SIGINFO, an alternate stack or modifications to ucontext on return.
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

void resume_for_signal(process::Thread& thread, process::SavedContext& c) {
    auto* state = state_of(*thread.process);
    if (!state || c.cs != arch::kUserCodeSelector) return;
    auto* in = peek_linux_thread(thread);
    // A one-argument handler may leave via siglongjmp instead of the
    // restorer. The abandoned frame is above the handler's stack use, but
    // below the resumed pre-signal stack pointer.
    if (in && in->signal_frame && c.rsp > in->signal_frame + sizeof(uint64_t)) in->signal_frame = 0;
    const auto available = state->signals_pending & ~(in ? in->signal_mask : 0);
    if (!available || (in && in->signal_frame && !(available & signal_bit(kSigKill)))) return;
    const unsigned sig = available & signal_bit(kSigKill) ? kSigKill : static_cast<unsigned>(__builtin_ctzll(available)) + 1;
    state->signals_pending &= ~signal_bit(sig);
    const SignalAction action = state->actions[sig];
    if (action.handler == 1) return;
    if (action.handler == 0) {
        if (signal_bit(sig) & kStopBits) process::set_process_stopped(*thread.process, sig);
        else if (!default_ignored(sig)) process::terminate_current_by_signal(sig);
        return;
    }
    if (!in) in = thread_state_of(thread);
    if (!in || c.rsp < vm::kUserFloor + 128 + sizeof(SignalFrame) + 24 ||
        !vm::is_user_range_accessible(thread.process->address_space, action.handler, 1, false) ||
        !vm::is_user_range_accessible(thread.process->address_space, action.restorer, 1, false)) {
        process::terminate_current(128 + 11);
        return;
    }
    // Preserve the 128-byte SysV red zone, and enter the handler with
    // RSP==8 (mod 16), as after an ordinary call.
    const uint64_t at = ((c.rsp - 128 - sizeof(SignalFrame)) & ~15ull) - 8;
    SignalFrame frame = {};
    frame.restorer = action.restorer;
    frame.stack_flags = 2; // SS_DISABLE
    frame.machine.r8 = c.r8; frame.machine.r9 = c.r9; frame.machine.r10 = c.r10; frame.machine.r11 = c.r11;
    frame.machine.r12 = c.r12; frame.machine.r13 = c.r13; frame.machine.r14 = c.r14; frame.machine.r15 = c.r15;
    frame.machine.rdi = c.rdi; frame.machine.rsi = c.rsi; frame.machine.rbp = c.rbp; frame.machine.rbx = c.rbx;
    frame.machine.rdx = c.rdx; frame.machine.rax = c.rax; frame.machine.rcx = c.rcx; frame.machine.rsp = c.rsp;
    frame.machine.rip = c.rip; frame.machine.flags = c.rflags; frame.machine.cs = c.cs; frame.machine.ss = c.ss;
    frame.machine.oldmask = in->signal_mask;
    frame.mask = in->signal_mask;
    if (!process::write_to_process_memory(*thread.process, at, &frame, sizeof(frame))) {
        process::terminate_current(128 + 11);
        return;
    }
    in->signal_frame = at;
    in->signal_saved_context = c;
    in->signal_saved_mask = in->signal_mask;
    // A timer ISR's kernel stack need not enter C with SysV alignment.
    // FXSAVE/FXRSTOR require an actually aligned address, not a declaration.
    uint8_t storage[arch::kFpuStateSize + 15];
    auto* floating = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(storage) + 15) & ~uintptr_t{15});
    arch::fpu_save(floating);
    memcpy(in->signal_saved_fp, floating, arch::kFpuStateSize);
    in->signal_mask |= signal_bit(sig) | action.mask;
    c.rdi = sig;
    c.rsi = at + offsetof(SignalFrame, info);
    c.rdx = at + sizeof(uint64_t);
    c.rax = 0;
    c.rsp = at;
    c.rip = action.handler;
    c.rflags &= ~((1ull << 8) | (1ull << 10) | (1ull << 16)); // TF, DF, RF
}

process::SavedContext* linux_sigreturn(process::Thread& thread, process::SavedContext* c) {
    auto* in = peek_linux_thread(thread);
    if (!in || in->signal_frame == 0 || c->rsp != in->signal_frame + sizeof(uint64_t)) {
        process::terminate_current(128 + 11);
        return c;
    }
    *c = in->signal_saved_context;
    in->signal_mask = in->signal_saved_mask;
    in->signal_frame = 0;
    uint8_t storage[arch::kFpuStateSize + 15];
    auto* floating = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(storage) + 15) & ~uintptr_t{15});
    memcpy(floating, in->signal_saved_fp, arch::kFpuStateSize);
    arch::fpu_restore(floating);
    return c;
}
