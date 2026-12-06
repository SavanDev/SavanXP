# Linux profile: xterm on musl

> **Status (2026-12-06): Alpine reference opens an interactive shell.
> The unchanged binary now gets through the controlling-TTY probe and
> allocates a PTY on SavanXP. It creates its startup cursors, uploads its
> icon and installs its opaque-stipple GC. It stops at the first
> `CreateWindow` event subscription.**
> This is L7 of the [Savan Subsystem for Linux roadmap](../roadmaps/open/LINUX_SUBSYSTEM_ROADMAP.md).

The target is the original Alpine x86-64 xterm, not a port. It should open a
window on the SavanXP desktop and run an interactive Alpine shell in it.

## Reference package and loader

Use the same [Alpine 3.24.4 x86-64 minirootfs](LINUX_XEYES_PROFILE.md) as Xeyes.
The reference is `xterm-410-r0.apk` from v3.24/community. The Alpine
package manager verified the downloaded packages against the signed v3.24
indexes. Pin these hashes when adding xterm to the profile tooling:

| File | SHA-256 |
| --- | --- |
| `xterm-410-r0.apk` | `eff11da325ffb1dcfa4c9902ef27d34cc27b76457e1fc8dad90f10944ecb33b8` |
| `/usr/bin/xterm` | `81d78620396a68ba1300fad389f3a78fd2c2b2dc3e8e4143ed8fe4ba40d1f76e` |

`readelf -l -d /usr/bin/xterm` identifies the interpreter as
`/lib/ld-musl-x86_64.so.1` and lists 12 direct dependencies. Running
`/lib/ld-musl-x86_64.so.1 --list /usr/bin/xterm` inside the reference
root resolves the interpreter and 25 separate libraries:

- Direct: `libXft.so.2`, `libfontconfig.so.1`, `libfreetype.so.6`,
  `libXext.so.6`, `libXaw.so.7`, `libXmu.so.6`, `libXpm.so.4`,
  `libXt.so.6`, `libX11.so.6`, `libICE.so.6` and `libncursesw.so.6`
  in `/usr/lib`; `libc.musl-x86_64.so.1` resolves to the interpreter itself.
- Transitive, all in `/usr/lib`: `libXrender.so.1`, `libexpat.so.1`,
  `libz.so.1`, `libbz2.so.1`, `libpng16.so.16`, `libbrotlidec.so.1`,
  `libSM.so.6`, `libxcb.so.1`, `libbrotlicommon.so.1`, `libuuid.so.1`,
  `libXau.so.6`, `libXdmcp.so.6`, `libbsd.so.0` and `libmd.so.0`.

The probe image also staged the package's XTerm app defaults, Xlib locale
data, xterm terminfo entries and Alpine's BusyBox shell. This is an inventory
of ELF dependencies, not a complete manifest of files accessed at runtime.
Linking Xft and Xrender does not prove either is used on the default path.

## First SavanXP probe

Built master at `f205497f` with Clang 22. Used a disposable SxFS disk
image and an instrumented copy of the existing Linux smoke runner, with the
Alpine binary left unchanged. Booted under UEFI QEMU/TCG and captured stderr,
stdout and exit status over serial. The display case started compositord and
windowd and waited for the desktop service before launching.

| Probe through the SUN `linux` launcher | Observed |
| --- | --- |
| `linux /usr/bin/xterm -version` | `XTerm(410)`, status 0; matches Alpine |
| `linux /usr/bin/xterm` (no `DISPLAY`) | Reaches Xt and reports no display, status 1 |
| `linux -e DISPLAY=:0 -e SHELL=/bin/sh /usr/bin/xterm` | Reaches `x11d` and receives `BadRequest` for major opcode 45, `OpenFont`; error serial 8, status 1 |

The first fatal request seen on this path is a core X11 font open.
[`x11rec.py`](../../subsystems/linux/profile/x11rec.py) labels opcode 45
`OpenFont`, and `x11d` does not implement it. The probe also logged
non-fatal identity and locale warnings; it was run as root. It did not
open a usable window, allocate a PTY or run the shell. No claim about the
order of later failures follows from this result.

## Alpine reference trace

The host denied ptrace and local Unix sockets, so the measurement ran in a
separate Alpine 3.24.4 VM with its own devpts mount and no network. Run Xvfb
on display 0, the existing extension-masking X11 recorder on display 1,
and `DISPLAY=:1 SHELL=/bin/sh strace -f -qq -s 160 -o xterm.strace /usr/bin/xterm`.
Drive the mapped window using the upstream display: type a command, resize
from 484x316 to a requested 540x370 and type `exit`. The command printed
and saved the marker `XTERM_L7_REFERENCE_OK`; xterm exited with status 0.

| Area | Measured on that path |
| --- | --- |
| X11 | `OpenFont` for `nil2`, then `QueryFont` (3300-byte reply); `cursor` and `CreateGlyphCursor`; `fixed` and bold pattern `-Misc-Fixed-bold-R-*-*-13-120-75-75-C-60-ISO8859-1`; `ImageText8` during output and redraw |
| PTY | Open `/dev/ptmx`, unlock with `TIOCSPTLCK`, get the slave number with `TIOCGPTN`, then open `/dev/pts/0` |
| Shell and signals | `fork` then `execve("/bin/sh", ...)`; resize uses `TIOCSWINSZ` and delivers `SIGWINCH` to the shell; exit delivers `SIGCHLD` and is collected with `wait4` |

The trace used the default path with X extensions masked; no Xft/RENDER
implementation is needed to reach those observed requests. The full
data-file manifest is still to be pinned.

An interactive SavanXP smoke must check visible command output, shell
response to a resize, clean close when the shell exits, and resource
recovery across relaunch. The version probe alone is not that smoke.


## PTY allocation gate

Follow the measured Unix98 sequence rather than faking a console or adding
a special case to xterm. The kernel will own a bounded pool. Opening
`/dev/ptmx` publishes one locked `/dev/pts/N` node for the opener only;
opening the slave is possible after unlocking it through the master. The
last master close removes the name; the index is not reused while an old
slave is still open. SUN and POSIX use the same device objects; SSL maps
only the PTY paths and translates the measured Linux ioctl numbers to
the common operations. See the [Linux devpts documentation](https://docs.kernel.org/filesystems/devpts.html).

First prove allocation, opening the slave, and size sharing, plus duplicate
master lifetime, failed open cleanup and index reclamation. Byte transport,
line discipline, controlling sessions and delivery of resize signals are
separate gates; metadata support must not be mistaken for any of those.

The common allocation gate passes in QEMU: the SUN checks cover duplicate
master lifetime, independent pairs and index recycling after the old slave
closes. The same libc-free Linux fixture ran on Linux and on SSL: it opens
two distinct pairs, checks the slave lock and a bad ioctl pointer, unlocks a
slave, compares window sizes across the pair and verifies name retirement.

The unchanged xterm still exits *before* its first `/dev/ptmx` open.
In Alpine, `open("/dev/tty")` normally returns `ENXIO`, which xterm
accepts. But xterm calls `alarm(0)` and restores the `SIGALRM` handler
before checking that failure. In SSL the relevant `setitimer` and
`rt_sigaction` calls are not implemented and leave `ENOSYS` instead.
Forcing `setitimer` alone to return `ENOSYS` under strace in the Alpine
reference reproduced the identical error 14. The next prerequisite is
real interval timers and signal handling, not returning fake success for
`/dev/tty`. The following gate implements the initial alarm path. PTY
byte transport and X11 cursor/text still need their own implementation.

Verification for this slice: the system build and shared-library check
passed. The PTY probes, general smoke, native test and Linux hello scenario
passed in QEMU/TCG over serial. The Linux restart fixture retained its
data across two boots; the X11 protocol host test passed. The full host
suite was not green in this environment.

## SIGALRM gate

Provide real-time interval timers and one-argument SIGALRM handlers in SSL
before retrying the original binary. The scheduler supplies neutral timer
and user-resume hooks; the Linux subsystem owns the interval, signal mask,
disposition, and x86-64 stack frame. The first gate must arm, read and cancel
the timer, show real asynchronous delivery, restore registers on handler
return, and defer a masked signal. This is not general signal or process
creation support. On the guest, compare the terminal-probe trace before and
after; if xterm gets farther, record the next rejected operation.

The one-argument alarm profile now implements `ITIMER_REAL` (including
periodic expiry), `alarm`, the Linux signal mask, and SIGALRM delivery and
return. It wakes `poll` and `nanosleep`; other blocked operations, more
signals, alternate stacks and editable ucontexts are not implemented.
Return restores the interrupted kernel-saved context and FPU state.
The same libc-free test passes on Linux and on SSL, including masked
pending delivery, cancellation, periodic delivery while running in user
mode and return of the interrupted SSE register contents.

The first retry reached `/dev/ptmx` but failed at `TIOCGPTN`. The guest
trace showed musl passing `0xffffffff80045430`; Linux declares the command
as unsigned 32-bit, so the dispatcher now accepts that encoding as well
as `0x80045430`. The PTY fixture asserts both. With that correction the
unaltered binary reached X11 request 10, `OpenFont("cursor")`, and received
`BadName`. The icon font is not a substitute for cursor glyphs. A subsequent
slice should model the measured cursor requests before attempting normal
and bold text drawing. No usable xterm window appeared in this test.

Verification for the alarm slice: build/shared-library check, native/system
smokes, Linux hello (including the new alarm fixture), Linux restart, and
the host X11 protocol test passed on this run. The guest tests were run
under QEMU/TCG over serial.
