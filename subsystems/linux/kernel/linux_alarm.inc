/* First S3 slice: Linux's wall timer and one-argument SIGALRM. No action
 * returns success for an unsupported delivery mode. All state is protected
 * by the scheduler lock, and a frame is only installed on the CPU on which
 * the thread will execute it. */

int64_t linux_sigaction(process::Process& proc, const process::SavedContext& c) {
    if (c.r10 != sizeof(uint64_t) || c.rdi == 0 || c.rdi > 64) return -abi::kEINVAL;
    if (c.rdi != kSigAlrm) return -abi::kENOSYS;
    auto* state = state_of(proc);
    if (!state) return -abi::kENOMEM;
    SignalAction next = {};
    if (c.rsi != 0) {
        if (!sx::copy_from_user(&next, c.rsi, sizeof(next))) return -abi::kEFAULT;
        if ((next.flags & ~(kSaRestorer | kSaRestart)) != 0) return -abi::kENOSYS;
        if (next.handler > 1 && ((next.flags & kSaRestorer) == 0 || next.restorer == 0)) return -abi::kEINVAL;
        next.mask &= ~kForcedUnblocked;
    }
    if (c.rdx && !sx::copy_to_user(c.rdx, &state->alarm_action, sizeof(SignalAction))) return -abi::kEFAULT;
    if (c.rsi != 0) {
        state->alarm_action = next;
        if (next.handler == 1) state->alarm_pending = false; // SIG_IGN discards a pending alarm.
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
    if (state.alarm_action.handler != 1) state.alarm_pending = true;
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

void linux_alarm_copied(process::Process& child) {
    // fork inherits dispositions but gets neither an interval timer nor a
    // pending alarm. This also covers same-subsystem spawn.
    if (auto* state = state_of(child)) {
        state->alarm_deadline_ms = 0;
        state->alarm_period_ms = 0;
        state->alarm_pending = false;
    }
}

ThreadState* peek_linux_thread(process::Thread& thread) {
    return thread.subsystem_state_bytes == sizeof(ThreadState) ?
        reinterpret_cast<ThreadState*>(thread.subsystem_state) : nullptr;
}

void tick_alarm(process::Thread& thread, uint64_t now) {
    auto* state = state_of(*thread.process);
    if (!state) return;
    expire_alarm(*state, now);
    if (!state->alarm_pending || thread.state != process::State::blocked_wait) return;
    auto* in = peek_linux_thread(thread);
    if (in && (in->signal_mask & kAlrmBit) != 0) return;
    if (in && in->poll_active) {
        in->poll_active = false;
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
struct AlarmMachineContext {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, flags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2, fpstate, reserved[8];
};
struct AlarmFrame {
    uint64_t restorer, flags, link, stack_pointer;
    uint32_t stack_flags, pad;
    uint64_t stack_size;
    AlarmMachineContext machine;
    uint64_t mask;
    uint8_t info[128];
};
static_assert(sizeof(AlarmMachineContext) == 256 && offsetof(AlarmFrame, machine) == 48 &&
              offsetof(AlarmFrame, mask) == 304 && sizeof(AlarmFrame) == 440);

void resume_for_alarm(process::Thread& thread, process::SavedContext& c) {
    auto* state = state_of(*thread.process);
    if (!state || c.cs != arch::kUserCodeSelector) return;
    auto* in = peek_linux_thread(thread);
    // A one-argument handler may leave via siglongjmp instead of the
    // restorer. The abandoned frame is above the handler's stack use, but
    // below the resumed pre-signal stack pointer.
    if (in && in->alarm_frame && c.rsp > in->alarm_frame + sizeof(uint64_t)) in->alarm_frame = 0;
    if (!state->alarm_pending || (in && ((in->signal_mask & kAlrmBit) || in->alarm_frame))) return;
    state->alarm_pending = false;
    const SignalAction action = state->alarm_action;
    if (action.handler == 1) return;
    if (action.handler == 0) {
        process::terminate_current(128 + kSigAlrm);
        return;
    }
    if (!in) in = thread_state_of(thread);
    if (!in || c.rsp < vm::kUserFloor + 128 + sizeof(AlarmFrame) + 24 ||
        !vm::is_user_range_accessible(thread.process->address_space, action.handler, 1, false) ||
        !vm::is_user_range_accessible(thread.process->address_space, action.restorer, 1, false)) {
        process::terminate_current(128 + 11);
        return;
    }
    // Preserve the 128-byte SysV red zone, and enter the handler with
    // RSP==8 (mod 16), as after an ordinary call.
    const uint64_t at = ((c.rsp - 128 - sizeof(AlarmFrame)) & ~15ull) - 8;
    AlarmFrame frame = {};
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
    in->alarm_frame = at;
    in->alarm_saved_context = c;
    in->alarm_saved_mask = in->signal_mask;
    // A timer ISR's kernel stack need not enter C with SysV alignment.
    // FXSAVE/FXRSTOR require an actually aligned address, not a declaration.
    uint8_t storage[arch::kFpuStateSize + 15];
    auto* floating = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(storage) + 15) & ~uintptr_t{15});
    arch::fpu_save(floating);
    memcpy(in->alarm_saved_fp, floating, arch::kFpuStateSize);
    in->signal_mask |= kAlrmBit | action.mask;
    c.rdi = kSigAlrm;
    c.rsi = at + offsetof(AlarmFrame, info);
    c.rdx = at + sizeof(uint64_t);
    c.rax = 0;
    c.rsp = at;
    c.rip = action.handler;
    c.rflags &= ~((1ull << 8) | (1ull << 10) | (1ull << 16)); // TF, DF, RF
}

process::SavedContext* linux_sigreturn(process::Thread& thread, process::SavedContext* c) {
    auto* in = peek_linux_thread(thread);
    if (!in || in->alarm_frame == 0 || c->rsp != in->alarm_frame + sizeof(uint64_t)) {
        process::terminate_current(128 + 11);
        return c;
    }
    *c = in->alarm_saved_context;
    in->signal_mask = in->alarm_saved_mask;
    in->alarm_frame = 0;
    uint8_t storage[arch::kFpuStateSize + 15];
    auto* floating = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(storage) + 15) & ~uintptr_t{15});
    memcpy(floating, in->alarm_saved_fp, arch::kFpuStateSize);
    arch::fpu_restore(floating);
    return c;
}
