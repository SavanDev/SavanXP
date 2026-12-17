# SSLX: the Savan Subsystem for Linux, as built

What exists of the Linux subsystem and how it works. The design and the
paths rejected are in the
[first roadmap](../roadmaps/done/LINUX_SUBSYSTEM_ROADMAP.md), closed; how
SSLX grows from here, profile by profile, is in [Profiles](#profiles). The
measured scope of the first profile is in
[LINUX_XEYES_PROFILE.md](LINUX_XEYES_PROFILE.md).

**Built so far: E1, the `syscall` trap; L1 with S1, a static, libc-free
Linux executable runs unchanged, started by the `linux` launcher; L2
with S2a: a static musl program runs unchanged, with its thread-local data,
its heap, files under the guest root and the clocks; L3 adds the bounded
static BusyBox tools below; L4 runs the pinned dynamic musl `jq` with its
original libraries; L5 displays the unchanged pinned Xlib client through the
SUN `x11d` service, with P1 desktop pointer queries; L6 adds the original
Alpine Xeyes, child-window rendering and desktop launch integration; L7
adds xterm with a BusyBox shell and the network clients in
[Profiles](#profiles).** Every call not below
answers `-ENOSYS`.

## The `syscall` instruction raises #UD

`configure_efer` in `arch/x86_64/cpu_init.cpp` runs on the boot processor and
on every application processor. It sets EFER.NXE, which W^X needs, and clears
EFER.SCE. With SCE clear, the `syscall` instruction raises an invalid-opcode
exception (#UD) instead of jumping to `LSTAR`. Limine already leaves SCE
clear, but the kernel states the bit itself. With SCE set and nothing in
`LSTAR`, ring 3 could send the processor to address 0 in ring 0.

Vector 6 has its own stub, `x86_64_invalid_opcode_entry` in
`arch/x86_64/context.S`:

- **From ring 0** (CS's low bits clear), it jumps with the stack untouched to
  the ordinary exception handler, `isr_6`, through
  `savanxp_invalid_opcode_kernel`. It does not take the kernel lock: a kernel
  `ud2` can happen with the lock held.
- **From ring 3**, it is a `CONTEXT_ENTRY`, like the `int 0x80` and timer
  entries. All registers are saved as a `process::SavedContext`, the kernel
  lock is taken (counted against `Door::exception`), and the handler returns
  the context to resume, which may belong to another thread.

The other exception vectors keep their compiler-generated
`__attribute__((interrupt))` stubs. Those save only what the handler clobbers
and cannot hand back a different context, which is why #UD needed its own.

## Trap dispatchers

`process::handle_invalid_opcode` serves every #UD from ring 3:

1. It looks up the trap dispatcher of the process's subsystem
   (`subsystem::trap_dispatcher_for`).
2. If there is one, the code is 64-bit (CS is `kUserCodeSelector`) and the
   two bytes at RIP, read through `read_from_process_memory`, are `0f 05`, it
   does what the instruction does: RIP moves past it, RCX gets the new RIP,
   R11 the flags. It then calls the dispatcher. The return path is the same
   as for `int 0x80` (`finish_user_call`): termination requested meanwhile, a
   sibling's exec, and the handover to a thread the call woke.
3. Anything else is a real invalid opcode. The kernel prints
   `user: exception #6 pid=N name=... rip=0x...`, then
   `user: exception #6 killed pid=N`, and the process ends with status
   128 + 6.

A subsystem registers one with `subsystem::register_trap_dispatcher`. Only
Linux does. A native or POSIX process that executes `syscall` therefore ends
as it always did, and Linux numbers can never reach their tables: the
dispatcher is chosen by the process, not by the number.

## Starting a Linux program

### The launcher

```text
linux [-e NAME=VALUE]... GUEST_PATH [ARGUMENT]...
```

`/system/linux.sxe` (`subsystems/linux/launcher/linux.c`), a SUN program, is
the only way in. `GUEST_PATH` names a file in the guest tree: `/fixtures/hello`
is `/system/linux/fixtures/hello`. The program gets `GUEST_PATH` as `argv[0]`,
the arguments after it, and exactly the environment the `-e` options give,
in order. Nothing is inherited. It shares the launcher's standard handles.
The launcher waits for it and exits with its status. When the program cannot
start, the launcher names the reason on standard error and exits with 127.

### The spawn request

The launcher calls `SXN_SYS_SPAWN_EX` with `SXN_SPAWN_FLAG_SUBSYSTEM` and,
in RDX, a `struct sxn_spawn_subsystem`: `SXN_SUBSYSTEM_LINUX`, `envc` and
`envp` (`sxn_spawn_ex_subsystem` in `sxn.h`). With that flag:

- The request's `path` is a guest path. `process::linux_guest_path` puts it
  under `/system/linux`. `.` is dropped, and `..` never climbs above the
  guest root. A relative path is refused with `-ENOENT`.
- The environment is copied like `argv`: at most 128 strings in 8 KiB, never
  truncated. An unreadable block or environment, or another subsystem, is
  `-EINVAL`.
- The image must be a Linux x86-64 executable: `EI_OSABI` System V (0) or GNU
  (3). Anything else, including a SavanXP image, is `-ENOEXEC`. A `PT_INTERP`
  path is opened in the guest tree with the process's credentials. A missing
  interpreter is `-ENOENT`, a denied one `-EACCES`; malformed, duplicate or
  nested interpreter headers are `-ENOEXEC`. The selector is the only thing that makes a process Linux. Nothing is
  guessed from the file.
- `execve` also runs a `#!` script, as Linux's `binfmt_script` does: the
  first line, within 256 bytes, names the interpreter (a guest path) and at
  most one argument, the rest of the line with spaces and tabs trimmed; a
  `\r` stays in it. The interpreter gets its own name, that argument, the
  path `execve` was given, then the script's `argv` past `argv[0]`. The
  script needs its execute bit; an interpreter may be a script in turn, five
  deep, past which the call is `-ELOOP`. An empty `#!` line, or one the
  256 bytes cut inside the interpreter's name, is `-ENOEXEC`. yt-dlp is such
  a script.

Without the flag, nothing changes: `EI_OSABI` chooses between native and
POSIX, as before. A refused spawn leaves no process, handle or mapping
behind.

### The start-up state

`elf::load_user_image` takes an `elf::LinuxStartup` and then builds Linux's
stack instead of SavanXP's (`build_linux_stack` in `kernel/elf.cpp`). From
the top down: 16 random bytes, the `AT_EXECFN` string, the environment
strings and the argument strings. Above a 16-byte aligned RSP sit `argc`,
`argv[]` and a null, `envp[]` and a null, and the auxiliary vector:

| Entry | Value |
| --- | --- |
| `AT_PHDR`, `AT_PHENT`, `AT_PHNUM` | The program header table in memory (from `PT_PHDR`, or the `PT_LOAD` that holds it), 56, its count |
| `AT_PAGESZ` | 4096 |
| `AT_BASE` | The interpreter load bias, or 0 for a static executable |
| `AT_ENTRY` | The image's entry point |
| `AT_UID`, `AT_EUID`, `AT_GID`, `AT_EGID` | The process's credentials. The effective group is the group: the kernel keeps no separate one |
| `AT_SECURE` | 0 |
| `AT_RANDOM` | The 16 bytes, from `arch::random_u64` |
| `AT_EXECFN` | The guest path the program was started by |

`AT_SYSINFO_EHDR` is absent: there is no vDSO, so a C library makes real
system calls for the clocks. Every general register but RSP is zero at the
entry point.

A Linux `ET_EXEC` may be linked anywhere above the user floor, `0x10000`
([USER_ADDRESS_SPACE.md](../kernel/USER_ADDRESS_SPACE.md)); lld puts a static
one at `0x200000`. A PIE (`ET_DYN`) goes at `0x400000`, as any other. The Linux interpreter must
be `ET_DYN`; it is mapped separately at bias `0x40000000`, with its own ELF
validation and W^X checks. Overlap with the main image is refused. The kernel
enters the interpreter while `AT_ENTRY` and `AT_PHDR` still name the main
executable. All those pages are regions, so the interpreter can protect RELRO.
The subsystem supplies an interpreter provider to the ELF loader; the loader
itself never resolves guest paths. SavanXP's user-mode loader is not involved.

### What is inherited

A Linux process's children are Linux processes: `fork` copies the
subsystem with the rest of the process, and `vfork` too, while it lends the
address space instead of copying it. An exec into
another image keeps the Linux ABI only when that call exists.

## The kernel half

`subsystems/linux/kernel/`, compiled into the kernel. `initialize_linux_subsystem`
registers, for `subsystem::Id::linux`:

| Registration | What it does today |
| --- | --- |
| Trap dispatcher, `dispatch_linux_syscall` | The calls below. Every other number returns `-ENOSYS` (Linux's 38) and is logged once per process: `linux: pid=N unimplemented syscall M` |
| Ordinary dispatcher, `dispatch_linux_int80` | `int 0x80` is the 32-bit Linux ABI, which SSLX does not offer: always `-ENOSYS` |
| Per-process state | Two bitmaps of the numbers already reported, as unimplemented and as asked for something unsupported (512 bits each); the program break; the descriptor table; the working directory and creation mask |
| Per-thread state | `set_tid_address`'s pointer, copied poll entries and pending `sendfile` or vector-receive waits |
| Wait-recheck hook | Evaluates poll readiness and deadlines, and retries parked `sendfile` or vector receives when their pipes become ready or close |

A call SSLX has, asked for a variant it does not offer (a shared mapping, an explicit `sendfile` offset, an `arch_prctl` code other than
`ARCH_SET_FS`), fails with its Linux error and is logged once per call per process:
`linux: pid=N syscall M: unsupported WHAT`.

Linux numbers and error values are written in `linux_abi.hpp` from the Linux
ABI, under `sslx::abi`. Nothing there comes from the POSIX SDK.

### Descriptors and paths

A Linux descriptor is an entry of the subsystem's own table (256 of them),
naming one kernel handle for a file or an IPv4 socket, two for a connected
local socket, and
carrying its Linux flags; the kernel's handle table is not renumbered. So numbering follows Linux's rule, the lowest free
descriptor, and `O_CLOEXEC` is kept for the exec of L7. Descriptors 0, 1 and
2 are entered on first use from the handles of the same numbers the spawn
gave.

Every path resolves under `/system/linux` through `process::linux_guest_path`,
`..` never above it. The working directory starts at `/`; `chdir` changes it
in SSLX state and relative paths resolve from it. The creation mask starts at
0022. Files are the VFS's (`sx::open_file`,
`vfs::open`, `vfs::unlink`) with the process's credentials, so SavanXP's
permission checks apply underneath. The test image has `/system/linux/work`,
`/work` to a guest, for the files fixture.

A few exact names under the guest's `/dev` are lifted out of the guest tree
to the system's (`host_device_path`): `/dev/ptmx`, `/dev/pts` and its
terminals for the [xterm profile](LINUX_XTERM_PROFILE.md), and `/dev/null`,
the native device that takes every write and reads as the end of the file.
`O_CREAT` and `O_TRUNC` on `/dev/null` change nothing, as on Linux (a
shell's `2>/dev/null` asks for both); `O_CREAT | O_EXCL` is `-EEXIST`. Every
other `/dev` name stays under `/system/linux`.

### The calls

| Call | What it does |
| --- | --- |
| `read` (0) | On an open descriptor, through the native read (`process::native_read_handle`): a pipe with nothing in it parks the thread. An unwritable buffer is `-EFAULT`; a descriptor open for writing only is `-EBADF` |
| `write` (1) | On an open descriptor, `-EBADF` otherwise. An unreadable buffer is `-EFAULT`; zero bytes is 0 whatever the buffer. The write is the native one (`process::native_write_handle`), so a full pipe parks the thread and the reader's progress finishes the call |
| `open` (2) | A regular file or read-only directory, with the access mode, `O_CREAT` (with the process umask applied), `O_EXCL` (with `O_CREAT`: `-EEXIST` when the name exists, a directory or a dangling link included), `O_TRUNC` and `O_APPEND` (every `write` and `writev` goes to the end at that moment, whole; the offset starts at 0, so a read begins at the start); `O_CLOEXEC` is kept, `O_LARGEFILE` is always true and `O_NOCTTY` has no terminal to refuse. Any other flag is refused, directories open read-only, and `O_DIRECTORY` requires one. The lowest free descriptor; `-EMFILE` when the table or the kernel's is full |
| `close` (3) | Frees the descriptor and closes its handle, or both handles for an X11 local stream |
| `stat` (4), `fstat` (5) | Linux's `struct stat`: the type, the permission bits and owner SavanXP records, the size, 512-byte blocks, the modification time for all three times, and a node number (`vfs::node_number`) for `st_ino`. A pipe, socket or device handed to the process gives its type alone |
| `ftruncate` (77) | Resizes a regular file open for writing through the native set-file-size, zero-filling growth. A negative length, a read-only descriptor, a socket, pipe or directory are `-EINVAL`, as on Linux; a closed descriptor is `-EBADF` |
| `lseek` (8) | `SEEK_SET`, `SEEK_CUR` and `SEEK_END` on a file; `-ESPIPE` on a pipe, socket or device; before 0 is `-EINVAL` |
| `pread64` (17), `pwrite64` (18) | At the offset given, through the native `SXN_SYS_READ_FILE_AT`/`WRITE_FILE_AT`, leaving the descriptor's offset; on an `O_APPEND` descriptor `pwrite64` writes at the end, as Linux does. `-ESPIPE` on a pipe, socket or device, a negative offset `-EINVAL`, an unreachable buffer `-EFAULT`, a descriptor without the access `-EBADF` |
| `pwritev2` (328) | `pwrite64` over a vector, with `RWF_NOAPPEND` writing at the offset even on an `O_APPEND` descriptor: musl's `pwrite` asks for it to follow POSIX. Any other flag is `-EOPNOTSUPP` and an offset of -1 `-EINVAL`, both reported |
| `lstat` (6) | As `stat`, without following a symbolic link in the last component: a link is `S_IFLNK`, its size the target's length |
| `getdents64` (217) | A directory cursor encoded as aligned Linux records, with node numbers, types (`DT_LNK` for a symbolic link) and names. A record that does not fit remains for the next call; a buffer too small for one record is `-EINVAL` |
| `getcwd` (79), `chdir` (80) | The guest working directory, confined to the guest root; changing it requires a searchable directory. `getcwd` returns the byte count including NUL; too small is `-ERANGE` |
| `mkdir` (83), `umask` (95) | Directory creation through the VFS, with the per-process creation mask; `umask` returns the old mask |
| `getuid` (102) | The real uid in the process credentials |
| `setgroups` (116), `getgroups` (115) | Supplementary groups, kept per process in SSLX and inherited by `fork` and `exec`. Only euid 0 may set them (`-EPERM` otherwise, before the size check, as on Linux), up to musl's `NGROUPS_MAX` of 32; `getgroups` gives the count for size 0 and `-EINVAL` for a short list. SavanXP's credentials have no supplementary groups, so the list grants no access: a gap the platform cannot close without changing `cred::Credentials`. `initgroups` needs them, which xterm's child calls as root once `/etc/passwd` names the user |
| `fcntl` (72) | Descriptor-local `F_GETFD`/`F_SETFD` for `FD_CLOEXEC`, plus `F_GETFL`/`F_SETFL` for nonblocking streams (L5 below) and for `O_APPEND` on a regular file. Other commands fail with `-EINVAL` |
| `sendfile` (40) | A regular readable file to a writable handle, one page per call (a permitted short transfer). A full blocking pipe parks before transferring and retries when room is available; the file offset advances only by bytes written. The measured profile uses a null offset; explicit offsets are refused with `-EINVAL` and logged |
| `unlink` (87) | Removes a file, or a symbolic link itself and not what it leads to; a directory is `-EISDIR`, as on Linux |
| `rename` (82) | Within one volume (`-EXDEV` across), replacing what is at the new name as `vfs::rename` does; a symbolic link moves itself |
| `symlink` (88) | A symbolic link owned by the caller ([FILESYSTEMS.md](../kernel/FILESYSTEMS.md#symbolic-links)). The VFS follows links from the system's root, so an absolute target is stored under the guest root (`/system/linux/...`) and `readlink` gives it back as the guest wrote it. `-EEXIST`, `-EPERM` on a volume with no links |
| `writev` (20) | On an open descriptor. The vector is read twice: every length first (`-EINVAL` past `SSIZE_MAX`, more than 1024 entries), then each segment is written. Only the first segment with bytes may block, since the waker completes the call with that segment's count; a later one that would block ends the call short, and the caller writes the rest, as musl's stdio does. A count is capped at `MAX_RW_COUNT`, as is `write`'s |
| `ioctl` (16) | `FIONBIO` sets or clears `O_NONBLOCK` on any open descriptor. On a pseudo-terminal, the PTY and terminal requests of the [xterm profile](LINUX_XTERM_PROFILE.md). Otherwise `-ENOTTY` on an open descriptor, Linux's answer for a file or a pipe to `TCGETS` and `TIOCGWINSZ`, the two musl asks. `-EBADF` otherwise |
| `mmap` (9) | Private anonymous memory and eager private file snapshots, through regions ([MEMORY_REGIONS.md](../kernel/MEMORY_REGIONS.md)). `MAP_FIXED` replaces the regions in the range; `MAP_FIXED_NOREPLACE` is `-EEXIST` over anything. A hint is taken when free. `MAP_DENYWRITE`, `MAP_EXECUTABLE`, `MAP_NORESERVE` and `MAP_STACK` change nothing here, as on Linux; another flag is refused. A shared mapping is `-EINVAL`, writable and executable memory `-EACCES` (W^X, a recorded difference from Linux), and a fixed mapping over memory that is not a region `-EINVAL` |
| `mprotect` (10) | Changes access on whole pages, splitting and merging regions; `-ENOMEM` for a hole, `-EINVAL` for unaligned addresses or unknown protection bits, `-EACCES` for W+X. Resident data survives `PROT_NONE` and restoration. The neutral protection mechanism currently refuses while another CPU holds the space; see [MEMORY_REGIONS.md](../kernel/MEMORY_REGIONS.md) |
| `getrandom` (318) | Up to 256 bytes per call (a permitted short result) from the kernel generator ([RANDOM.md](../kernel/RANDOM.md)). `GRND_NONBLOCK` and `GRND_RANDOM` change nothing once it is seeded; before that the call is `-EAGAIN`, unless `GRND_INSECURE` asks for the CPU's unvetted source. An invalid destination is `-EFAULT`; other flags are refused and logged |
| `gettid` (186) | The process id: a Linux process has one thread until `clone` |
| `getrlimit` (97), `setrlimit` (160), `prlimit64` (302) | The calling process's fixed limits: `RLIMIT_NOFILE` is the descriptor table (256, both values), `RLIMIT_STACK` the 1 MiB user stack, `RLIMIT_CORE` 0 (no core files), the rest `RLIM_INFINITY`. Setting the values already in force succeeds; any other is `-EPERM`, and a soft value above the hard one `-EINVAL`. Another process is `-EPERM` if it exists and `-ESRCH` otherwise; an unknown resource is `-EINVAL`. Python's `subprocess` child reads `RLIMIT_NOFILE` to know which descriptors to close |
| `sysinfo` (99) | Uptime in seconds, total and free physical memory in pages (`mem_unit` is 4096) and the processes alive. Load averages, swap, shared and buffer memory are zero: SavanXP does not account them |
| `readlink` (89) | The target, cut to the buffer, with the guest root taken off an absolute one `symlink` stored; `-EINVAL` for a path that is not a link |
| `munmap` (11) | Takes the range out of the regions and frees its pages. A range with no region is 0; one with memory that is not a region is `-EINVAL` |
| `mremap` (25) | Inside one region: shrinks in place, grows in place when the pages after it are free, otherwise moves with `MREMAP_MAYMOVE` (`-ENOMEM` without). Outside one region `-EFAULT`. `MREMAP_FIXED` and `MREMAP_DONTUNMAP` are refused |
| `brk` (12) | The break starts at the end of the image (`VmSpace::image_end`); growing maps a region exactly after it, shrinking unmaps. It answers where the break is, the old place when it could not move, as Linux's does |
| `arch_prctl` (158) | `ARCH_SET_FS` sets the thread's FS base, musl's thread pointer; an address outside the user half is `-EPERM`. Other codes are refused |
| `set_tid_address` (218) | Keeps the pointer and answers the thread id, which is the process id: a Linux process has one thread until `clone` (L7) |
| `clock_gettime` (228) | What musl calls with no vDSO, for `clock_gettime` and `time()`. `CLOCK_REALTIME` is the RTC's date carried by the monotonic clock in nanoseconds (`rtc::epoch_ns`); `CLOCK_MONOTONIC` is `timer::monotonic_ns`. The other clocks Linux has are refused |
| `clock_getres` (229) | 1 ns for `CLOCK_REALTIME` and `CLOCK_MONOTONIC`, the unit both count in; a null pointer only checks the clock. Other clocks are `-EINVAL`, logged for the ones Linux has |
| `nanosleep` (35) | A wait on the thread's timer (`process::sleep_via_timer`). The kernel keeps deadlines in milliseconds, so the wait is rounded up, plus one: never shorter than asked. Nothing interrupts it, so the remaining time is never written |
| `exit` (60) | Ends the calling thread with `status & 0xff`. The last thread ends the process, which with one thread is always |
| `exit_group` (231) | Ends the process with `status & 0xff` |
| `vfork` (58) | The child runs on the parent's address space, lent to it without a copy, and the parent resumes with the child's pid once the child calls `execve` or ends ([Lending the space](../kernel/USER_ADDRESS_SPACE.md#lending-the-space-vfork)). Python's `subprocess` starts every child this way. With other threads on the space it is a `fork` |

**The error numbers.** The kernel's own errors (`sx_status`) use Linux's
numbers, so a kernel result reaches the program unchanged. That matters when
the layer never sees the result: a write that blocked is finished by whoever
wakes the thread, and that code writes the kernel's value. A `static_assert`
in `linux_abi.hpp` fixes every shared number, so renumbering one breaks the
build instead of a Linux program.

## Signals

SSLX builds Linux's x86-64 `rt_sigframe` on the user stack and keeps nothing
of a running handler in the kernel: the frame holds the restorer, the
`ucontext` (flags `UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS`, the alternate
stack, the machine context, the mask) and the siginfo, with the FXSAVE image
64-aligned above it and pointed to by `fpstate`. `rt_sigreturn` reads all of
it back, so a handler may edit what it returns to, and handlers nest: another
unblocked signal is delivered on top of a running one. Linux's own fixture
reference is the same file run natively (`signals` above).

- **When.** On every return to user mode (`prepare_user_return` in
  `kernel/process.cpp` calls the subsystem's `resume_for_signal`): the end of
  a system call, a timer tick, and a switch to a thread that was asleep,
  including the one a thread's exit or an idle core's reschedule makes. So a
  parent woken in `wait4` by its child's exit runs its SIGCHLD handler before
  `wait4` returns, as on Linux.
- **Delivery.** Below the 128-byte red zone, or at the top of the
  `sigaltstack` area for `SA_ONSTACK` when the thread is not already on it.
  The handler runs under `mask | sa_mask | sig` (no `sig` with `SA_NODEFER`),
  with the clean FPU state, and `SA_RESETHAND` restores `SIG_DFL` first. A
  frame that would not fit, or would overflow the alternate stack, ends the
  process with `SIGSEGV`.
- **siginfo** (`SA_SIGINFO`). `SI_USER` with the sender's pid and uid for
  `kill`; `SI_KERNEL` for terminal signals and the interval timer; for
  `SIGCHLD`, `CLD_EXITED`, `CLD_KILLED`, `CLD_STOPPED` or `CLD_CONTINUED`
  with the child's pid, uid and status. A standard signal does not queue, so
  the first sender's siginfo stands. `si_utime` and `si_stime` are 0:
  SavanXP does not account them per child.
- **Return.** The registers come back from the frame; `cs` and `ss` are
  forced to the user selectors and only the arithmetic, `DF`, `AC` and `RF`
  flags are taken (not `TF`: SSLX delivers no `SIGTRAP`). The frame is
  hostile input: a non-canonical `rip` or `rsp`, an unreadable frame or FPU
  image, or reserved MXCSR bits end the process with `SIGSEGV`, as Linux's
  `rt_sigreturn` does, instead of faulting in the kernel on `IRETQ` or
  `FXRSTOR`. A null `fpstate` restores the clean FPU state. The alternate
  stack recorded in the frame is put back, and a refusal ignored, as on
  Linux.
- **`sigaltstack`** (131). Per thread, inherited by `fork` and cleared by
  `exec`. `SS_DISABLE`, `SS_ONSTACK` (taken as 0) and `SS_AUTODISARM`;
  under `MINSIGSTKSZ` (2048) is `-ENOMEM`, another mode `-EINVAL`, a change
  while running on the stack `-EPERM`, and a stack with `SS_AUTODISARM` is
  never counted as in use.
- **`SA_RESTART`.** A call a signal interrupts while parked is run again
  after the handler when the handler has `SA_RESTART`: `wait4`, terminal
  reads and writes, and socket transfers. `poll`, `select` and `nanosleep`
  return `-EINTR` whatever the flag, as on Linux; `connect` does too, a
  difference from Linux, which restarts it. A pipe read or write is not
  interrupted at all: the signal waits until the transfer finishes.
- **`wait4` selectors.** `-1` and a pid as before; `0` waits for children in
  the caller's process group and `-pgid` for that group, with `-ECHILD` when
  the group has none. The kernel's child wait asks the subsystem for a
  child's group (`subsystem::process_group`).

Handlers are taken for `SIGHUP`, `SIGINT`, `SIGQUIT`, `SIGUSR1`, `SIGUSR2`,
`SIGPIPE`, `SIGALRM`, `SIGTERM`, `SIGCHLD`, `SIGCONT`, the terminal stop
signals and `SIGWINCH`. Faults (`SIGSEGV`, `SIGBUS`, `SIGILL`, `SIGFPE`,
`SIGTRAP`) are not delivered to handlers: the process ends. `SA_NOCLDWAIT`
and real-time signals are refused.

## How it is tested

**The trap for other subsystems.** `nativetest` spawns eight children at once
that execute `syscall` with RAX set to 1, Linux's `write`. Each must end with
status 128 + 6, and none may write. It runs on 1, 2 and 4 virtual CPUs
(`./build.sh smoke native-test --smp N`).

**L1 and L2, `linux-hello`.** `linuxtest` (`subsystems/linux/tests/linuxtest.c`), a
SUN parent, runs each fixture through the launcher with standard output on
a pipe. It compares the bytes and the exit status with what Linux gave for
the same files, recorded by `subsystems/linux/profile/profile.sh`:

| Fixture | What it shows |
| --- | --- |
| `hello` | `hello`, status 7 |
| `startup` | argv, the environment from `-e`, all registers zero at entry, RSP aligned, the thirteen auxiliary entries right, two million `write` calls with every preserved register intact (including XMM0, XMM7 and XMM15), RCX and R11 as `syscall` leaves them, status 3 from `exit_group` |
| `errors` | `-EFAULT`, a zero-byte write from a bad address, `-EBADF`, `-ENOSYS` for a number Linux lacks, and `-ENOSYS` from `int 0x80` |
| `regions` | Anonymous memory at its edges, libc-free: a hole punched in touched pages, `MAP_FIXED` over touched pages reading zero again, one `munmap` across pieces and a hole, the kernel reading an untouched page and refusing a `PROT_NONE` one, `mremap` in place, blocked and moving, shrinking, `brk` up, down and up again, and the argument errors. It prints values, not verdicts: Linux's output is the reference |
| `args` | Static musl: argv and the environment through musl's start-up, `getenv` |
| `tls` | Thread-local data of the main thread: initialized, zeroed and 64-byte aligned, written, and `%fs:0` pointing at itself |
| `heap` | `malloc` from one byte to 6 MiB, three rounds, and `realloc` to 4 MiB: `brk`, a guard page `MAP_FIXED` over the break, `mmap`, `munmap` and `mremap` moving. Then `linuxtest` checks that free memory came back within 1 MiB: an unmapped page lost would not come back even when the program exits |
| `clock` | Both clocks, `time()`, and a 20 ms `nanosleep` that the monotonic clock sees last at least that long |
| `inet` | Libc-free and with no network: IPv4 socket types and `SO_TYPE`, the `bind` refusals, `sendto` flags and destinations, a TCP socket that never connected (its `getsockname`, `getpeername`, `SO_ERROR`, `TCP_NODELAY` and `FIONBIO`), `clock_getres`, the process calls of Python's start-up (`gettid`, `sysinfo`, `getrandom` with `GRND_NONBLOCK`, `rt_sigaction` with `SA_ONSTACK` and on signals SSLX does not deliver), and `ftruncate` shrinking and growing a file in `/work` ([IPv4 socket calls](#ipv4-socket-calls)) |
| `script` | Libc-free: `#!` scripts next to it name the fixture as their interpreter, which prints the `argv` it got: an argument, none, a script naming a script, a missing interpreter (`-ENOENT`), an empty line (`-ENOEXEC`) and a script naming itself (`-ELOOP`) |
| `limits` | Libc-free: `RLIMIT_NOFILE` finite, at least 3 and soft not above hard, the same pair through `prlimit64`, an unknown resource `-EINVAL`, setting the values in force accepted and a soft value above the hard one `-EINVAL`. It prints verdicts that hold on both systems, since the values differ |
| `vfork` | Libc-free: a child that ends, one that calls `execve` and one whose `execve` fails, each writing memory the parent then reads, which a copy would not show; `wait4` gives each status. The parent resumes when the child ends or execs |
| `signals` | Libc-free: three-argument handlers and their siginfo (from `kill`, an interval timer, `SIGCHLD`), the handler's mask, `SA_NODEFER`, `SA_RESETHAND`, nested handlers, a `ucontext` the handler edits (a register, the mask, `xmm15` and MXCSR in the FPU image), `sigaltstack` with `SA_ONSTACK` and `SS_AUTODISARM`, `SA_RESTART` on `wait4` but not `nanosleep`, `wait4` by process group, and hostile frames ending in `SIGSEGV` ([Signals](#signals)) |
| `files write`, `check`, `remove` | In `/work`: create a file, `write`, `writev`, close, then `fstat`, `lseek` from the start, the end and the current offset, a read in the middle and a short one at the end, end of file, `-EBADF` writing a read-only descriptor and reading a closed one, `stat`, `-ENOENT`, `-ENOTTY` from `tcgetattr` and `isatty`; read back; `unlink` and `stat` after it |
| `files links` | In `/work`: relative and absolute symbolic links through `symlink`, `lstat`, `stat`, `readlink` (whole and cut), an open through a link, `-EEXIST`, `-EINVAL`, `rename` and `unlink` of a link leaving its target, `-ENOENT` through a dangling link and `-ELOOP` through a loop |
| `files positioned` | In `/work`: `pwrite` and `pread` at offsets while the descriptor's offset stays where `lseek` put it, a short `pread` at the end and 0 past it, a `pwrite` past the end whose gap reads as zeros, `pwrite` on an `O_APPEND` descriptor at its offset (musl's, through `pwritev2`) and the bare `pwrite64` at the end, `-EINVAL` for a negative offset, `-EBADF` writing a read-only descriptor, `-ESPIPE` on both ends of a pipe |
| `files exclusive` | In `/work`: `O_CREAT \| O_EXCL` makes a new name, then `-EEXIST` on that file (with `O_TRUNC` too, leaving its bytes), on a directory and on a dangling link (whose target is not made); `O_CREAT` alone and `O_EXCL` alone open the file |
| `files append` | In `/work`: two `O_APPEND` openings of one file taking turns, each write at the end; the offset 0 at open, a write after `lseek` to 0 still at the end and the offset after it, `writev`, `F_GETFL` reporting `O_APPEND` and `F_SETFL` clearing and setting it, `O_RDWR \| O_APPEND` reading from the start |

Then it asks the kernel to start what it must refuse, and checks that the
process count did not change: a bad header, an image cut after its ELF
header, another machine, a missing file, a path climbing out of the guest
tree, a relative path, a missing handle, an unreadable subsystem block or
environment, and an unknown subsystem.

**L2, `linux-restart`.** A file a Linux program wrote is read back after a
restart of the machine. `linuxtest --restart` runs `files write` on the
first boot, then creates a marker file and flushes it, which syncs the whole
volume, and logs `LINUX RESTART READY`. The host's callback
(`tools/linux_restart_smoke.py`) resets the machine over QMP. On the second
boot the file is there, so `linuxtest` runs `files check` and `files remove`.

The fixtures are built by `subsystems/linux/Linux.cmake` with the same
commands `profile.sh` uses, and `linux-fixture-hash-test` checks that they
hold the code and data the references came from (the toolchain version in
`.comment` is left out of the hash). The static musl ones link against the
pinned `musl-dev` of the profile's Alpine root, which `profile.sh setup`
fetches by hash; `SAVANXP_LINUX_MUSL_ROOT` points at it
(`build/linux-profile/root` by default). Without it they are not built, and
`linuxtest` reports each as skipped. The damaged images are made from `hello`
by `subsystems/linux/profile/damage.py`. Test images get all of them, with
the references, under `/system/linux/fixtures`.

**In `smp-stats`.** A trapped call is tagged `linux#N` and counted at the
`syscall` door, not at the fault door it came in by
([SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md#reading-smp-stats)). That is
what the trap-cost measurement of L3 reads. Under TCG, `startup`'s loop
already shows about 465,000 `write` calls per 2-second window holding the
lock 1.1 s of it; TCG is not the measurement, KVM is.

**Executable in the image.** A Linux executable has no suffix to tell it
by. `tools/sxfs_sync.py` gives mode 0755 to every file under `system/linux/`
that is executable on the build host, which is how the build leaves the
fixtures. The references next to them stay 0644.

**BusyBox applets by name.** BusyBox picks the applet from `argv[0]`, so
`tools/linux_applets.py` gives the guest one relative symbolic link per applet
(`/bin/ls`, `/usr/bin/wc`), from the list of the pinned Alpine minirootfs
(`subsystems/linux/profile/busybox-applets.txt`). The build links them to
`/bin/busybox.static` in an image with the test apps, and the xterm stage to
`/bin/busybox`; whichever ran last decides the target. A link never replaces a
real file (`/usr/bin/wget` stays GNU Wget's once it is installed), and SxFS v2
images get none. A link says the applet exists, not that SSLX has every call it
makes.

**L3, `linux-tools`.** The unmodified Alpine BusyBox static executable from
L0 is checked by SHA-256 before staging, and `linuxtest --tools` compares
`echo`, `cat`, `ls -1`, `pwd`, `wc` and `mkdir -p` against Linux's bytes and
exit codes. Standard error is captured too, including `cat` on a missing
path. `echo`, `cat` and `wc` run again by name through their links, and
`ls -1` from `sh -c` with `PATH=/bin:/usr/bin`, against the same references.
From the same shell, `cat | cat` must end once the writer is gone, and
`bb-null` writes to, reads from and redirects `2>` into `/dev/null`.
The prepared tree and listing flags
avoid unstable inode, timestamp, owner and ordering fields; no output is
normalized. `pwd` has its own Linux reference taken at `/`, SSLX's initial
working directory, rather than L0's `/work`.

The static musl `tools` fixture checks relative paths, root confinement,
`getcwd` with an undersized buffer, descriptor flags, a non-directory,
`getdents64` with a short buffer followed by retry and EOF, the creation mask
and directory search denied by permissions. The denial runs through a launcher
spawned as uid 1000; the system identity is tested separately, with Linux's
`CAP_DAC_OVERRIDE` as its reference. A 20,000-byte `sendfile` transfer exceeds
the pipe capacity and compares the payload and final byte count. References
are produced by `profile.sh trace`. Missing BusyBox makes `linux-tools` fail explicitly.

**KVM measurement (2026-11-15).** `./build.sh smoke linux-hello --accel kvm`
on the Ryzen 5 1600, with two virtual CPUs and QEMU's host CPU model, passed
the two-million-call register check. In a 2,000 ms statistics window,
`smp-stats` reported `linux#1=203/18/803083`: 803,083 zero-byte writes,
203 ms holding the kernel lock (about 0.253 microseconds per call), maximum
18 microseconds. The observed window rate was about 402,000 calls/second.
The held time excludes entry, lock waiting and return; neither figure is a
round-trip latency guarantee. The fast entry remains deferred until a named
workload needs it. The `linux-tools` gate also passes with `--accel kvm`.

**L4, dynamic programs.** `linux-dynamic` runs the pinned, unchanged Alpine
`jq` against `libjq.so.1`, `libonig.so.5` and musl, checks its JSON/regex result
against Linux, and runs the dynamic `dynamic`/`libl4tls.so` fixture. It covers
initialized, zeroed and aligned TLS in a shared library, private writes,
fixed file replacement, partial-page zero fill, inaccessible pages beyond
EOF, protection changes retaining data, executable file pages, close/unlink
lifetime, `getrandom`, `readlink`, and 320 simultaneous private file maps with
separate anonymous guards. After exit, free memory must return within 1 MiB.
The fixture is built and hashed with the same commands as `profile.sh`.

Platform-policy checks separately assert that `mprotect` refuses W+X and that
CPU writes to read-only pages and execution of NX pages kill the process.
Until L7 provides signals, a protection page fault exits with 128 + 14 rather
than Linux's SIGSEGV status. Damaged dynamic fixtures test duplicate, nested
and unterminated `PT_INTERP`, including the absence of leaked processes.

`linux-dynamic-missing-lib` removes `libonig` from a disposable image and
compares musl's entire output and status with Linux's pinned failure reference.
`linux-dynamic-missing-interp` removes the interpreter and asserts spawn's
`ENOENT`, no leaked process, the launcher's 127 exit status, and the same
`No such file or directory` error description as Linux. Only that case removes
the diagnostic wrapper prefix: the Linux reference uses BusyBox `chroot`,
whereas SSLX uses the SUN launcher. No musl diagnostic is normalized.

All guest runtime files are test-app staging inputs, validated by SHA-256.
They are not SavanXP shared libraries. Explicit file-map offsets are page
aligned and do not change the descriptor offset; shared maps and growing a
file snapshot with `mremap` remain unsupported. See
[MEMORY_REGIONS.md](../kernel/MEMORY_REGIONS.md) for the eager snapshot's
coherence and EOF contract.

## L5: local streams and the X11 service

**L5 and P1 closed on 2026-11-15.**
The unchanged `xclient` fixture has SHA-256
`37fa1659c4ae26d05874e1ee5fa0b5805cece69bac98de49f944ed9592c9d5b8`.
It uses the pinned Alpine musl and six original libraries: X11, xcb, Xau,
Xdmcp, bsd and md. Only test images stage this closure. The normal build
preserves externally installed Linux programs and resources.

### Stream ABI

A socket is an SSLX descriptor with a write handle and a read handle from
`process::connect_port`, the neutral mechanism also used by SUN. Ordinary
file descriptors still name one handle. The descriptor reserves its number
before connection and closes both handles on close or process exit. SSLX does
not call the native or POSIX dispatchers.

| Call | L5 forms |
| --- | --- |
| `socket` (41) | `AF_UNIX`, `SOCK_STREAM`, protocol 0, optional `SOCK_CLOEXEC` and `SOCK_NONBLOCK`; `AF_INET` is in [L7](#ipv4-socket-calls); other families/protocols are refused |
| `connect` (42) | `/tmp/.X11-unix/X0` and `X1` map to native ports `x11d.0` and `x11d.1`; abstract addresses return `ECONNREFUSED`, so libxcb retries the pathname |
| `getpeername` (52) | The connected Unix address, with Linux's truncated-output and actual-length convention |
| `getsockopt` (55) | `SOL_SOCKET`: `SO_SNDBUF` reports the actual 8192-byte output pipe, `SO_TYPE` is stream (datagram for UDP), `SO_ERROR` is 0 for this synchronous connection; other options are refused |
| `fcntl` (72) | Adds `F_GETFL` and `F_SETFL` for `O_NONBLOCK`, keeping descriptor-local `FD_CLOEXEC` separate; both socket pipes follow nonblocking mode |
| `poll` (7) | Up to 256 copied `pollfd` entries, read/write readiness, hangup, errors, invalid and negative descriptors, and finite/infinite waits; parked calls are rechecked by SSLX's wait hook |
| `recvmsg` (47), `recvfrom` (45) | Stream bytes with flags 0 or `MSG_DONTWAIT`, short reads, EOF and `EAGAIN`; vectors are validated before consuming input. No ancillary messages are supplied. A blocking vector read retries after the input pipe wakes |
| `shutdown` (48) | Read, write or both halves; closing the write pipe supplies EOF to the server |
| `access` (21) | Guest-root paths with the VFS's search and requested permission checks |
| `uname` (63) | Linux `utsname` layout: `Linux`, host `savanxp`, the SavanXP version with `-sslx`, and machine `x86_64` |

`read`, `write` and `writev` use the corresponding socket pipe. The send
buffer is bounded, so libxcb may try `setsockopt` (54) to enlarge it; that
call remains explicitly unimplemented (`ENOSYS`, logged once), and this
profile continues with the actual buffer. Listening, descriptor passing,
other address families and abstract-name listeners are outside L5.

### Service lifetime and trust

For `DISPLAY=:0`, `:0.0`, `:1` or `:1.0`, the SUN launcher starts
`/system/x11d.sxe` on demand. There is no X service on the boot path. A
readiness pipe and an acknowledged SUN lease keep the listener alive between
startup and the Linux client's connection. Racing launchers share the named
listener. Each lease or X connection has a SUN worker; an X worker acquires
its own `windowd` connection after receiving its first setup bytes. A probe
that supplies no setup creates no surface. The service reaps its workers
and releases its port 500 ms after the last worker exits; its initial idle
grace is five seconds. A launcher never terminates another client's service.

The ports are ordinary user ports because a SUN launcher must also work as
an ordinary user. SSLX accepts a listener owned by the same effective uid or
by the system; another user's listener is `EACCES`. X authorization data is
not supported. This is a local desktop profile, not a network X server.

### Protocol and drawing

`subsystems/linux/x11/x11.c` is portable C, shared by the SUN adapter and the
host TCP adapter. It accepts little-endian X11 protocol 11 clients, bounded
64 KiB requests and fragmented streams. Invalid lengths, resource IDs,
capacity and unsupported requests produce core X errors; an unresynchronizable
or truncated stream fails the connection. There are 16 window slots, 32 GCs
and 128 dynamic atoms per connection. Every extension is reported absent.

L5 implements `CreateWindow`, `ChangeWindowAttributes`, `MapWindow`,
`DestroyWindow`, `InternAtom`, the root's absent `RESOURCE_MANAGER` query,
`WM_NAME` and `WM_PROTOCOLS`, `CreateGC`, `FreeGC`, filled rectangles and full
ellipses, `QueryPointer`, `GetInputFocus` and `NoOperation`. The platform
painter fills X11 ellipse spans using X11's edge convention; its ordinary
ellipse primitive has a different convention and is unchanged. Resize sends
`ConfigureNotify` followed by `Expose`; the fixture repaints at its new size.
The caption's close request sends `WM_DELETE_WINDOW`; without that protocol
the connection ends. Disconnect frees the connection's windows and bitmaps.

The xterm input slice adds core key presses/releases, enter/leave and
focus transitions from the native desktop, and a basic key/modifier map.
It is limited to mapped windows hosted by that worker, not a general
X11 input server. The terminal-font slice adds regular and bold X.Org 6×13
core fonts, their metrics and names, GC font selection, and window
`ImageText8`/`ImageText16` for that single-byte character set. See the
[xterm profile](LINUX_XTERM_PROFILE.md#terminal-font-gate).

X11 windows retain up to 64 properties per worker, with a 4 KiB limit per
value. Clients can replace, append, prepend, read, list and delete them;
the native title and close handling still follow `WM_NAME` and
`WM_PROTOCOLS`. The synthetic root has no published properties and cannot
be written. This is isolated storage, not a shared, multi-client X server.

xterm supports both upstream `-S` attached mode with a raw PTY and normal
startup with a BusyBox shell on a controlling PTY. The terminal path handles
basic canonical editing and EOF records, noncanonical VMIN/VTIME, foreground
job control, resize notifications and hangup. SSLX `select` shares its
readiness evaluator and wait path with `poll`. See the
[xterm profile](LINUX_XTERM_PROFILE.md#first-interactive-shell).

The desktop adapter supports one mapped top-level window per X client,
with up to eight workers including launch leases. A second top-level is
refused with `BadAlloc`. Mapped descendants are composed and clipped within
the top-level client area. This keeps windowd's one-main-window-per-process
policy; each X connection is one SUN worker.

### Verification gates

`linux-x11-protocol-test` feeds the real engine with split headers and bodies,
truncated setup and requests, bad lengths and masks, duplicate IDs, exhausted
resources, sequence wrap, resize and disconnect. `linux-x11-xlib-test` runs
the unchanged pinned ELF through its original interpreter on Linux against
the engine's TCP adapter. It compares the window pixels with L0's Linux
capture, follows the recorded pointer path, resizes and closes cleanly.
Without the pinned Alpine root it is reported as skipped.

`linux-transport-reference-test` runs the static musl `transport` fixture on
Linux against a real Unix listener. Before starting the desktop, `linux-xclient`
runs the same fixture over a SUN port: descriptor flags, socket status and
peer address, invalid buffers without consumed input, vector receives,
nonblocking reads, poll timeout and invalid entries, half-close and EOF.

`linux-xclient` runs the Xlib ELF through the SUN launcher inside QEMU. Its host
callback compares every content pixel with the Linux capture, verifies root
and local pointer coordinates along seven positions, drags the frame to
260x180, verifies the repaint and clicks the caption's close button. The
resized reference relocates the same Linux-rasterized shapes as the fixture
does. The SUN parent checks exit status, the expected output, disappearance
of the listener, the original process, section and desktop-handle counts, and reclaimed
memory. Captures and logs stay under `build/smoke-logs/`. `tools/shoot.sh`
also exercises the client in the normal desktop session.

Verification on 2026-11-15: the normal build completed with
`check_shared_libs: OK`; 50 host tests passed, with only the three external
Win32-fixture tests skipped. `linux-xclient` passed with TCG and KVM on two
CPUs, and with KVM on four CPUs, including exact section-count recovery.
ASan/UBSan found no error in the protocol suite. The ordinary desktop's
`shoot.sh --scenario linux-xclient` showed matching content and caption close,
and `verify_doom_persistence.sh` printed `Doom persistence: PASS` using its
deterministic persistence fixture. The missing-Alpine-root configure also
passed. The implementation and follow-up fixes were committed before these
final checks; full command results are recorded in the verification commit.


## L6: the original Xeyes on the desktop

**L6 closed on 2026-11-15.**

The pinned Alpine `xeyes` 1.3.1-r0 is unchanged (SHA-256
`c2c0ba389108f921f760e9ff668e0374eff247c31aef8207ce411acc66d5830a`).
It uses musl, its 18 shared libraries and three Xlib locale files, pinned by
installed path and SHA-256 in `subsystems/linux/profile/xeyes-runtime.json`.
No Linux syscall was added for L6; the L5 transport and memory ABI suffice.

### Installation and launch

After making the pinned Alpine root (`profile.sh setup`) and a normal build:

```sh
python3 subsystems/linux/install_xeyes.py
```

`--root`, `--image`, `--cli` and `--user` select a different profile root,
existing image, host SxFS tool or destination user. Every source hash must
match before the installer writes anything. It uses the persistent-image
synchronizer without reset and installs only profile-owned paths. A normal
build, including `--no-test-apps`, retains the installed runtime and resources.
The full third-party notices are installed alongside it under `/system/licenses`.

The Start shortcut points to `/system/linux/usr/bin/xeyes` itself; Files
opens that same ELF on a double click. The shell deliberately selects SSLX
for ELF64 x86-64 executables within the reserved `/system/linux/` tree and
rejects dot components. An ELF elsewhere keeps its normal association: an
ELF header cannot distinguish Linux from POSIX. SUN's `linux.sxe` receives
the physical path as one argument, strips the guest prefix and supplies
`DISPLAY=:0` and `HOME=/root` unless explicitly supplied. Its ordinary
`linux -e DISPLAY=:0 /usr/bin/xeyes` command keeps the original CLI contract.
No Xeyes wrapper or recompiled native/POSIX imitation is installed.

### X11 additions and limits

L6 adds `MapSubwindows`, `ConfigureWindow` (position and size), `ClearArea`,
`CreatePixmap`, `FreePixmap`, `PutImage` (depth-1 `XYPixmap`, 32-bit scanline
pad), and `QueryColors` (default TrueColor colormap). Pixmaps share the X
resource namespace and are bounded to eight 512x512 depth-1 images per
connection; their pixels are retained and freed on disconnect. Icon pixmaps
in `WM_HINTS` are accepted as hints and are not presented as desktop icons.

### The Linux program icon

A Linux ELF carries no `.sxicon`, so every place that shows a program's icon
would fall back to the generic executable. They show the penguin instead
(`assets/desktop/icons/{16x16,32x32}/app-linux.png`, house art), whatever the
program is:

- **Desktop, Files and the Start menu** use `shortcut_is_linux_program` (the
  same rule that selects `linux.sxe`) and the catalog name `SHORTCUT_LINUX_ICON`,
  `application-x-linux`, which `tools/gen_mime_icons.py` emits into `/icons`
  from the house PNGs. An icon the program brings itself wins over it.
- **Windows** of any X client carry it in their published presentation
  (`x11d.sxres`, compiled into `x11d` as `sun_resources`), so the title bar
  and the taskbar button show it too. `WM_HINTS` icon pixmaps still are not
  presented, so a client cannot choose its own.

Pending: the SUN file dialog (`sxnfiledlg`) resolves icons by name only and
still shows a Linux ELF with the generic executable icon.
The server advertises the depth-1 and depth-24 pixmap formats. The original
client may probe unsupported pixmap depths and handle the resulting errors.

Xeyes has a top-level shell and one drawable child. The child can map before
its parent; it is exposed only once the whole ancestor chain is mapped.
Composition clips every descendant to every ancestor. Pointer coordinates
are relative to the queried child while root coordinates stay global.
Xt handles the shell's `ConfigureNotify` by resizing the child. A pixel
background is repainted on resize; `None` preserves overlapping pixels,
matching the Linux reference (including any old pixels Xeyes does not redraw).
Full circles accept any starting angle and either full-turn direction.

The server accepts the measured `WM_ICON_NAME`, `WM_COMMAND`,
`WM_CLIENT_MACHINE`, `WM_NORMAL_HINTS`, `WM_HINTS`, `WM_CLASS`,
`WM_LOCALE_NAME` and `WM_CLIENT_LEADER` properties as hints; `WM_NAME` and
`WM_PROTOCOLS` also drive the desktop. Arbitrary property storage/readback,
partial arcs, additional drawing operations and X extensions remain outside
this measured profile. The rectangular core-protocol fallback is intentional.
On `WM_DELETE_WINDOW`, Xeyes exits without sending `DestroyWindow`; connection
teardown releases the whole tree, pixmaps, ports and SUN surfaces.

### L6 verification

`linux-x11-xeyes-test` runs the exact ELF and original libraries over TCP
into the same engine used by SUN. It checks all pixels at the seven recorded
pointer positions, the 210x130 resized reference and a clean protocol close.
The resize reference follows those same seven moves before resizing:
`profile.sh trace` regenerates it through the pinned Xvfb with extensions
absent. L0 captures include a one-pixel outer X border; comparisons crop the
150x100 client area at 1,1. The new resize golden already crops that border.

`linux-xeyes` verifies every installed runtime hash, runs two launch/close
cycles, resets the guest and repeats both cycles. Each run checks the known
pointer path (including outside the window), caption movement, resize and
caption close. Guest captures compare every pixel, composing the real classic cursor and
its shadow over the Linux golden with the compositor's portable routines;
the host test separately checks all pupil pixels without an overlay. Interactive
resize can deliver intermediate sizes, so pixels outside the two freshly
painted eye outlines have no portable value with background `None`. By the
explicit L6 acceptance decision, the guest resize check compares every
repainted pixel, including the entire black outlines, both white eyes and
both pupils, against a separate Linux reference. That reference sets a
magenta diagnostic background on the real Xvfb child and generates Expose;
only pixels the original client leaves magenta are excluded. The seven
pre-resize captures remain complete pixel comparisons. This follows the
[X11 background-None contract](https://xorg.freedesktop.org/releases/current/doc/xproto/x11protocol.html#requests:CreateWindow),
not an image tolerance or a change to the client/server drawing behavior. After each close the
SUN parent checks process/section/desktop-handle counts, listener removal,
exit status and recovered memory. Runtime hashes are checked again after the
restart. An absent installed Xeyes makes the scenario skip with exit 77; a
partial or changed installed runtime fails. Logs and captures stay under
`build/smoke-logs`.

`tools/shoot.sh --scenario linux-xeyes` uses an absolute USB tablet for exact
pointer coordinates and opens the original ELF through the
Start pin and by double click in Files, moves its caption, occludes it with
Calculator, restores the image, closes it and checks the normal taskbar.


L6 verification on 2026-11-15: the implementation checkpoint was committed
before the final suite. The final integration includes codex's concurrent
Web Viewer and storage work. The normal build prints `check_shared_libs: OK`;
51 host tests pass out of 54, with only the three unavailable external
Win32-fixture tests skipped. `linux-xeyes` passes on KVM with two and four
CPUs and on TCG, with four clean cycles per run and unchanged installed
hashes/modes after restart. The final desktop visual check passes Start,
exact caption placement, Calculator occlusion, original-ELF double click
and close. Captures were also inspected manually. The SUN/POSIX, Linux
hello/restart/tools/dynamic/Xlib, windowd, taskbar, SxGUI and loader regression
gates pass. The protocol engine passes ASan/UBSan/LeakSanitizer outside the
sandbox; missing-runtime skip (77), missing-Alpine configure/helper build and
the isolated deterministic Doom persistence check also pass. Exact commands,
exit codes, corrections and retained log locations are in the verification
commit. General Linux profiles remain L7 work, outside this closed Xeyes goal.

## L7: IPv4 HTTP from xterm

The first networking consumer is the unmodified Alpine 3.24.4 x86-64
BusyBox `wget` from the [pinned xterm runtime](LINUX_XTERM_PROFILE.md#running-the-interactive-smoke).
Before the IPv4 slice, this command exited with status 1 because SSLX
rejected `socket(AF_INET, SOCK_STREAM, 0)`. The same applet now opens an
outbound TCP connection to a numeric IPv4 address. The Linux descriptor
owns a single bidirectional kernel I/O handle; it does not go through the
SUN or POSIX syscall ABI. A blocking connect, read or write parks the
Linux thread while the existing network heartbeat makes progress. An Alpine reference trace of
the same applet and command measured `socket`, `connect`, `writev` for the
request, `read`/`readv` for the response, `fcntl` toggling nonblocking reads,
and `close`. DNS was not used in either run.

After staging the xterm profile, run:

```sh
./build.sh smoke linux-wget
```

QEMU maps the host's loopback HTTP fixture to guest address `10.0.2.2`.
The scenario types the actual `wget -O` command in two successive xterm
windows. A SUN test parent verifies both exit statuses and all 3072
bytes, then checks process, desktop handle and section counts after each
terminal closes. It also verifies no TCP socket remains attached to a
process after each download (normal protocol closing and TIME_WAIT are
allowed). No services or downloads from the public Internet are involved. A missing xterm runtime skips the scenario; a partial or
altered installation fails its runtime check.

This is the blocking IPv4 TCP client slice, not Linux networking parity:
IPv6, TLS, listening sockets and general socket options are not covered
(nonblocking connect came with [Python](#https-with-python)). BusyBox's final `ftruncate` is served (see the call table
above); resuming partial downloads is not part of this gate.

### IPv4 socket calls

An `AF_INET` descriptor owns one kernel socket handle, also its read handle,
created asynchronous so no call spins under the kernel lock. A blocking call
that gets `EAGAIN` parks and retries its instruction when `poll_open_file`
reports the handle ready; a signal ends the wait with `EINTR` (no
`SA_RESTART` yet).

| Call | IPv4 forms |
| --- | --- |
| `socket` (41) | `SOCK_STREAM` (TCP) or `SOCK_DGRAM` (UDP), protocol 0 or the matching one, optional `SOCK_CLOEXEC` and `SOCK_NONBLOCK` |
| `connect` (42) | TCP to a numeric address; `EISCONN`/`EALREADY` for a connected or pending socket. A nonblocking socket gets `-EINPROGRESS` and learns the result from `poll` (`POLLOUT`, or `POLLERR`) and `SO_ERROR`; a blocking one parks. UDP connect is `-EOPNOTSUPP` |
| `bind` (49) | UDP to the interface address or `INADDR_ANY`, port 0 for an ephemeral one. A short address is `-EINVAL`, another family `-EAFNOSUPPORT`, a second bind `-EINVAL`, a held port `-EADDRINUSE`. TCP bind is `-EOPNOTSUPP`, logged |
| `sendto` (44) | UDP: up to 1024 bytes (`-EMSGSIZE` past it), empty datagrams included, to an explicit destination (`-EDESTADDRREQ` without one); flags `MSG_NOSIGNAL` and `MSG_DONTWAIT`, `MSG_OOB` is `-EOPNOTSUPP` as on Linux. A stream: `send()`, a write with the same flags; TCP ignores a destination |
| `recvfrom` (45), `recvmsg` (47) | UDP: one datagram with the sender's address, one-buffer `recvmsg`, `MSG_TRUNC` both as a flag and in `msg_flags`. TCP: the stream receive of L5, with `MSG_DONTWAIT` |
| `read`, `write`, `readv`, `writev` | TCP bytes. A socket that never connected reads `-ENOTCONN` and writes `-EPIPE` |
| `getsockopt` (55) | `SO_TYPE`, and `SO_ERROR`: the error that ended a connection or its attempt, 0 while pending, connected or never tried. The kernel keeps that error, so unlike Linux reading it does not clear it. Other options are `-ENOPROTOOPT`, logged |
| `setsockopt` (54) | `TCP_NODELAY` on a TCP socket, either value: the kernel's TCP already sends each segment as soon as it is written (one in flight, no Nagle delay). A value shorter than an `int` is `-EINVAL`; every other option is `-ENOPROTOOPT`, logged |
| `getsockname` (51) | The bound address and port: `0.0.0.0:0` before a bind or connect, the interface's address once a stream reaches for a peer. A local stream answers its family alone, as an unbound Linux one does |
| `getpeername` (52) | The peer of a connected TCP socket, `-ENOTCONN` otherwise |
| `ioctl` (16) `FIONBIO` | Sets or clears `O_NONBLOCK` on any descriptor, as `fcntl(F_SETFL)` does |
| `shutdown` (48) | `-ENOSYS`, logged |

The `inet` fixture of `linux-hello` checks these answers against Linux
without a network: socket types, the bind refusals, send flags and
destinations, an unconnected TCP socket, `clock_getres` and `ftruncate`.

### DNS from the same BusyBox applet

Alpine's musl resolver still runs in the guest process. Configure its
`/etc/resolv.conf` (the file under `/system/linux/etc` on SavanXP) with the
IPv4 address of a DNS server reachable by the guest. Nothing is routed through
SUN's DNS client. The measured path uses an unconnected IPv4 datagram
socket, an ephemeral bind, `sendto(MSG_NOSIGNAL)`, `poll`, and single-buffer
`recvmsg` with the sender's Linux address and port. SSLX translates to the
neutral UDP core. A response larger than the available payload buffer is
marked truncated. IPv6 sockets and DNS over TCP are outside this gate; an
AAAA query can still be sent and answered over IPv4 UDP.

```sh
./build.sh smoke linux-wget-dns
```

The scenario configures a small fixed DNS fixture at the QEMU guest's own
IPv4 address through SavanXP's local UDP path. It uses only `.test` names and
never consults the host or public DNS. The same terminal checks that
`missing.sslx.test` returns NXDOMAIN without creating a file, then that
`wget.sslx.test` resolves and downloads the exact binary body from the host
HTTP fixture, preserving the hostname in the HTTP Host header. A native test
parent verifies the UDP source ports can be rebound after exit; the existing
checks cover the HTTP socket and terminal cleanup. The resolver config and
output exist only on the disposable smoke disk. DNS over an external NIC
was not part of this deterministic test.

### HTTPS with GNU Wget and OpenSSL

The HTTPS consumer is Alpine x86-64 GNU Wget `1.25.0-r3`, built with OpenSSL
in the [Alpine package recipe](https://github.com/alpinelinux/aports/blob/3.24-stable/main/wget/APKBUILD).
This is a separate executable, not BusyBox's HTTPS code. The manifest pins
the unchanged Wget ELF, libssl, libcrypto and their library closure. The
pinned xterm profile supplies musl and zlib. OpenSSL does the TLS negotiation
and trust decisions in the Linux process; it uses SSLX's filesystem, seeded
`getrandom`, DNS datagrams, TCP sockets and `select`. It does not call SUN
HTTP or TLS services.

On a build host with Python/Pillow and OpenSSL 3.4 or newer for the **host**
certificate fixture:

```sh
./build.sh build
subsystems/linux/profile/profile.sh setup-wget-https
python3 tools/linux_xterm_profile.py --https --root build/linux-wget-https-profile/root
./build.sh smoke linux-wget-https
```

The scenario launches a fresh pinned xterm for each case. This keeps the TLS
gate separate from an xterm scroll limitation: a long session can ask x11d
for the still-unimplemented CopyArea request. The existing loopback TLS fixture presents a leaf under an unknown CA, a
trusted chain for the wrong name, and a trusted chain for the requested name.
The first two commands must return Wget's certificate error (status 5) and
leave no body. The valid command must return zero and save the exact
64-byte response from `/blob.sha256`. The guest also verifies that the UDP
resolver port can be rebound and no TCP socket remains attached after
each command. Alpine Linux provides the reference results for all three
cases (0, 5 and 5 in valid / unknown CA / wrong hostname order).

Only the fixture's public root is copied to the disposable smoke disk.
`--ca-certificate` selects this trust anchor; certificate and hostname
checks remain enabled. No private keys go into the guest, no system trust
store is changed, and the case does not contact the public Internet. The
optional binaries are not included in a normal system build or ISO.

The minimal guest reports that it cannot open an HSTS store. The explicit HTTPS URLs and
certificate checks still work as above; persisted HSTS policy and automatic
HTTP upgrade are not tested here.

### HTTPS with Python

The next consumer is the unchanged Alpine x86-64 Python `3.14.11-r0` (pinned
first at `3.14.10-r2`, re-locked when the mirror dropped it): its
`urllib.request` over the `ssl` module, which is OpenSSL 3.5 in the Linux
process. `subsystems/linux/profile/python.lock` pins the packages and
`python-runtime.json` the files: the interpreter (also copied to
`/usr/bin/python3`, since SxFS had no links when it was pinned), `libpython3.14.so.1.0`, the
libraries its extension modules load, and the whole standard library with
Alpine's compiled bytecode (`python3-pycache-pyc0`). The 1287 library files
are pinned together as one tree: a digest over their sorted paths, hashes and
modes, checked when the runtime is prepared and again on the image.

An Alpine reference trace of the smoke's command (strace, against the same
TLS fixture) shows one thread and no process creation. On top of the Wget
path it measured `ioctl(FIONBIO)`, a nonblocking `connect` that returns
`EINPROGRESS`, `poll` for `POLLOUT`, `getsockopt(SO_ERROR)`,
`setsockopt(TCP_NODELAY)`, `getsockname`, `getpeername`, `gettid`, `sysinfo`,
`getrandom(GRND_NONBLOCK)` and `rt_sigaction` asking about every signal and
setting `SA_ONSTACK` handlers. SSLX now answers each (see the tables above).
`rt_sigaction` reports any signal from 1 to 64 and accepts `SIG_DFL` or
`SIG_IGN` for it, since nothing raises the ones SSLX does not deliver; a
handler is still refused for those. `SA_ONSTACK` runs a handler on the normal
stack, which is what Linux does when no alternate stack was set (see
[Signals](#signals) for `sigaltstack`).

```sh
./build.sh build
subsystems/linux/profile/profile.sh setup-python
python3 tools/linux_xterm_profile.py --python --root build/linux-python-profile/root
./build.sh smoke linux-python-https
```

The scenario types, in a fresh xterm for each case, a `python3 -c` command
that builds `ssl.create_default_context(cafile=...)` with the fixture's root
and saves `urlopen(url, timeout=60).read()`. An unknown CA and a trusted
chain for the wrong name must end with status 1, OpenSSL's
`CERTIFICATE_VERIFY_FAILED` in the traceback and no body; the valid name
must return 0 and the exact 64-byte `/blob.sha256`. Alpine gives the same
three results. As for Wget, the guest checks the resolver port and that no
TCP socket stays attached after each command, and only the fixture's public
root reaches the disposable disk. The timeout makes Python use the
nonblocking connect; certificate and hostname checks stay on.

## Profiles

SSLX grows one consumer at a time. Its
[first roadmap](../roadmaps/done/LINUX_SUBSYSTEM_ROADMAP.md) chose the
design and carried it to Xeyes (L0-L6), then to xterm and the network
clients below (L7), and was closed on 2026-12-13. There is no standing
"later profiles" phase: each further consumer is a named profile, added the
way L0 did it for Xeyes:

1. **It names its consumer:** one unmodified program from the pinned Alpine
   release, with its runtime closure pinned by hash.
2. **Its inventory comes before any code:** its system calls, ioctls and X
   requests and extensions, recorded with the L0 tooling
   (`subsystems/linux/profile/`: `profile.sh` under `strace -f`, `x11rec.py`
   against Xvfb), in a `LINUX_<NAME>_PROFILE.md` beside this document.
3. **A plan follows from the inventory**: what it needs, in what order, and
   the "Done when" of its smoke scenario, written before any kernel change.
   A profile that needs phases gets a roadmap of its own in
   `roadmaps/open/`, which closes when they land.

The rules of the first roadmap hold for every profile. A call exists because
a pinned consumer issues it, and no call returns success without doing its
work. The Linux layer calls the neutral kernel; it does not forward to the
POSIX dispatcher. Linux numbers and layouts live in the subsystem's own
headers. Guest files are never committed, and a profile closes on its "Done
when", with hashes and retained outputs.

| Profile | State |
| --- | --- |
| Xeyes | Done (L6, 2026-11-15): [inventory](LINUX_XEYES_PROFILE.md), [as built](#l6-the-original-xeyes-on-the-desktop) |
| xterm with a BusyBox shell | Done (2026-12-06): [profile](LINUX_XTERM_PROFILE.md). Full termios and job-control semantics stay open |
| BusyBox `wget`, then its DNS | Done: [IPv4 HTTP](#l7-ipv4-http-from-xterm), [DNS](#dns-from-the-same-busybox-applet) |
| GNU Wget with OpenSSL | Done: [HTTPS](#https-with-gnu-wget-and-openssl) |
| Python 3.14 with `urllib` and `ssl` | Done: [HTTPS with Python](#https-with-python) |
| yt-dlp | Done (2026-12-16): [profile](LINUX_YTDLP_PROFILE.md), `linux-ytdlp`. No `ffmpeg`: a format that needs audio and video merged is out of reach |

### Waiting for a consumer

None of this is built until a profile needs it:

- Threads: `clone`, `futex`, thread exit and robust lists, with a
  multithreaded consumer on several vCPUs.
- glibc, static and dynamic. Its start-up asks for more than musl's.
- X extensions: SHAPE, RENDER (with Xft), XInput 2, `BIG-REQUESTS`.
- The fast `syscall` entry, when a measurement shows the trap is the cost.
- Copy-on-write `fork`, shared file mappings, `/proc` beyond one entry,
  `epoll`, and networking beyond the client profiles above: IPv6 and
  listening sockets.

### The long-term target

**A modern browser** (decided 2026-11-21): an unmodified Firefox or Chromium
for Linux running under SSLX. The modern web is a compatibility goal shared
with [SSW](WIN32.md#the-long-term-target), with the native Web Viewer left
to grow at its own pace
([WEBVIEWER_ROADMAP.md](../roadmaps/open/WEBVIEWER_ROADMAP.md#direction)).
It needs most of the list above (threads, `futex`, `epoll`, shared memory,
sockets, signals, glibc, a toolkit such as GTK over X with its extensions)
and process isolation not promised yet, so it is approached by consumers of
growing size, each with its own inventory first. Whichever subsystem gets
there first serves the goal. Working network clients in SSLX do not change
the Web Viewer's script policy.

Not promised without a separate decision: a distribution, a package manager,
systemd, namespaces and containers, 32-bit programs, Wayland, direct
rendering, kernel modules. Running Wine's Linux build is a separate question
and no part of SSW.
