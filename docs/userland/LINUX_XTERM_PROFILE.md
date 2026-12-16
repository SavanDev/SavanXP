# Linux profile: xterm on musl

> **Status (2026-12-06):** Alpine xterm 410 opens a BusyBox shell on the
> SavanXP desktop in QEMU. The interactive check runs a command from the
> keyboard and closes the terminal with Ctrl+D at the prompt.
> This is L7 of the [SSLX roadmap](../roadmaps/done/LINUX_SUBSYSTEM_ROADMAP.md).

The target is the original Alpine x86-64 xterm, not a port. It should open a
window on the SavanXP desktop and run an interactive Alpine shell in it.

## Reference package and loader

Use the same [Alpine 3.24.4 x86-64 minirootfs](LINUX_XEYES_PROFILE.md) as Xeyes.
The reference is `xterm-410-r0.apk` from v3.24/community. The Alpine
package manager verified the downloaded packages against the signed v3.24
indexes. The smoke profile pins those packages and their staged runtime files:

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

## Font work: initial slice

The three font roles in the reference are separate: an icon-label font,
a cursor font and terminal text. None should silently resolve to another.

The initial implementation adds bounded font IDs and `OpenFont`,
`QueryFont` and `CloseFont` for `nil2`. The metrics come from
[X.Org font-misc-misc 1.1.3](https://www.x.org/releases/individual/font/font-misc-misc-1.1.3.tar.xz),
whose COPYING dedicates the font material to the public domain. This
slice uses the installed PCF's metrics and properties, not X.Org server
code or a substitute face. The Alpine `nil2.pcf.gz` reference has SHA-256
`fbb117cc84c0fda12fda80f6233776eff8f655a90edadbe979fb798786dc1e44`. The host protocol test checks matching,
unknown names, malformed requests, ID ownership and reclamation, and
the returned character bounds.

Retesting the unchanged binary on SavanXP reached requests 8 and 9
without an X error. It then stopped with `Error 14, errno 38` and
`Reason: spawn: open() failed on /dev/tty`. The corresponding Linux
reference takes the Unix98 PTY path and can continue. The allocation work
below distinguishes the normal no-controlling-TTY result from the fatal
failure that xterm reports under the same label.

## PTY allocation gate

Follow the measured Unix98 sequence rather than faking a console or adding
a special case to xterm. The kernel will own a bounded pool. Opening
`/dev/ptmx` publishes one locked `/dev/pts/N` node for the opener only;
opening the slave is possible after unlocking it through the master. The
last master close removes the name; the index is not reused while an old
slave is still open. SUN and POSIX use the same device objects; SSLX maps
only the PTY paths and translates the measured Linux ioctl numbers to
the common operations. See the [Linux devpts documentation](https://docs.kernel.org/filesystems/devpts.html).

First prove allocation, opening the slave, and size sharing, plus duplicate
master lifetime, failed open cleanup and index reclamation. Byte transport,
line discipline, controlling sessions and delivery of resize signals are
separate gates; metadata support must not be mistaken for any of those.

The common allocation gate passes in QEMU: the SUN checks cover duplicate
master lifetime, independent pairs and index recycling after the old slave
closes. The same libc-free Linux fixture ran on Linux and on SSLX: it opens
two distinct pairs, checks the slave lock and a bad ioctl pointer, unlocks a
slave, compares window sizes across the pair and verifies name retirement.

The unchanged xterm still exits *before* its first `/dev/ptmx` open.
In Alpine, `open("/dev/tty")` normally returns `ENXIO`, which xterm
accepts. But xterm calls `alarm(0)` and restores the `SIGALRM` handler
before checking that failure. In SSLX the relevant `setitimer` and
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

Provide real-time interval timers and one-argument SIGALRM handlers in SSLX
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
The same libc-free test passes on Linux and on SSLX, including masked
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

## Cursor-font gate

The post-PTY guest trace reaches six successive glyph cursors from the
`cursor` font: 116/117, 108/109, 114/115, 106/107, 110/111 and 112/113.
Each odd glyph is the mask for the preceding scrollbar shape. The
Alpine reference subsequently asks for 152/153 (the text pointer).
Use the X.Org glyph and mask data, with origins aligned at the hotspot.
Keep cursor resources alive if a window retains one after `FreeCursor`.
The native window manager has themed cursor roles, not an app-supplied
bitmap interface; the adapter maps the X11 shape to the nearest role.

The implementation derived the 154 glyphs from the pinned upstream BDF
(see `vendor/x11-cursor/` for the source and notice). The portable engine
keeps the foreground/background, source pixels, mask and hotspot, and
retains cursor resources until all attached windows release them. It
resolves inheritance into mapped children. The desktop uses themed roles
for display; arbitrary X recoloring is retained in the engine but does
not recolor the native theme.

The same unchanged xterm passed its six startup cursor requests. Its
next request was the 2x2 monochrome `XYBitmap` icon upload. This is now
supported on depth-one pixmaps with GC foreground/background selection.
The failure at that stage was request 21, `CreateGC` with value-mask
`0x908`: a background color, `FillOpaqueStippled` and a stipple pixmap.
No usable xterm window appeared. Treat the stipple as a live GC resource;
ignoring the mask just to get closer to the next request would give
incorrect pixels.

Verification: build/shared-library and license-notice checks passed.
The portable X11 test passed with ASan/UBSan (leak checking unavailable
on this host). Linux hello and restart smokes passed over serial. Xeyes
matched the reference pixels and passed pointer movement, resize, close,
relaunch and restart in QEMU using QMP over stdio.

## Stipple gate

Install the measured fill style and one-bit pixmap in the GC. Let the
pattern repeat from the drawable-local tile/stipple origin; one bits use
the foreground and zero bits use the background in opaque mode. Keep the
pixmap alive after its XID is freed until the last GC releases it. Verify
the pixels and resource lifetime independently, then retry unchanged xterm.

The engine applies opaque and transparent stipples to rectangles and
full ellipses. The host test checks colors, negative origins, clipping,
transparent zero bits, invalid updates without partial mutation,
and pixmap lifetime across `FreePixmap` and reuse of the same XID.

xterm passed request 21 with the new implementation. It briefly exhausted
the previous 32-entry atom budget during Xt startup (request 33,
`InternAtom`). A bounded 128-entry table covers both the font-property and
Xt name sets. The protocol test checks lookup and clean failure at its
limit.

The unchanged binary then sent request 45: `CreateWindow` with
attributes `0x281a`, a 1x1 starting geometry and event mask `0x620032`.
The engine rejects the mask with `BadValue`; the missing event bits are
`KeyRelease`, `EnterWindow`, `LeaveWindow`, and `FocusChange`.
Install real X11 input/focus dispatch rather than accepting those bits
and never delivering their events. No xterm window was mapped on this run.

Verification: the build, the license and X11 host tests, and the X11
ASan/UBSan run (without leak checking) passed. Linux hello and restart
passed in QEMU. The original Xeyes passed its four runs across two boots,
including the pixel, pointer, resize and close comparisons.

## Input events gate

Xt's first window (request 45, mask `0x620032`) can now select key releases,
pointer crossings and focus changes. The SUN bridge reads the desktop's
per-surface hit and focus state and translates key records only from that
window's native input ring. The core sends key presses/releases, crossing
events between mapped descendants with local and root coordinates, and
focus transitions for the native top-level window. Its matching core key and
modifier mapping covers basic ASCII and named navigation keys, not full
keyboard layouts, Unicode composition, XKB, grabs or arbitrary X focus
assignment. Crossing and focus use windowd snapshots, not every intermediate
event between two samples. The host protocol test verifies the wire fields,
child crossing and key propagation. An independent X11 stream probe in QEMU
received both focus and pointer transitions, plus a press and release from
the USB keyboard. The original Xeyes passed the four-window reboot smoke.

With the unchanged Alpine binary in SavanXP, request 45 succeeded and xterm
reached `OpenFont("fixed")` (request 58). The current icon/cursor font slice
does not include that terminal face, and startup ends with "unable to locate
a suitable font." The `chown` errors printed afterward are on cleanup; PTY
transport and shell/session support remain separate gates. No xterm window
is drawn yet.


## Terminal font gate

The alias `fixed` opens the regular X.Org 6×13 Latin-1 PCF; Xt's bold
wildcard matches the corresponding bold face. Both fonts were taken
unchanged from Alpine's `font-misc-misc-1.1.3-r1`, with upstream public
domain COPYING. A table generator records the original glyphs, ink metrics
and font properties. No PCF parser runs in x11d.

`GetAtomName` resolves the canonical font names, and a GC selects the
immutable face independently of the lifetime of the originating font ID.
Window `ImageText8` and `ImageText16` paint opaque six-pixel cells at the
given baseline, using the defined replacement glyph outside this character
set. The two-byte wire operation does not imply Unicode font support.
Host tests check font queries, GC lifetime, clipping and fallback; a
separate Linux X11 probe in QEMU matched the regular and bold PCFs pixel
for pixel on the native desktop.

In QEMU the unchanged xterm passed requests 58–64 (both face loads, queries,
names and the font-bearing graphics context), then made its text cursor.
It first received `BadImplementation` at request 69:
`GetProperty(WM_NORMAL_HINTS, WM_SIZE_HINTS)` on the shell window. The port
currently recognizes that hint on write but does not retain it for reading.
The terminal-widget window path also needs pointer button/motion selection
and window attribute/geometry queries; the original xterm still does not
draw a window. Shell and PTY byte I/O are separate gates.


## Window property gate

The worker stores properties on the windows that own them. It keeps the
atom, type, format and exact value through reads and changes, with up to
64 values of 4 KiB each. A window destroy releases the values. The
synthetic root currently has no properties and is read-only. Only
`WM_NAME` and `WM_PROTOCOLS` change how the native window presents or
closes; timing and interpretation of size hints remain with the X client.

Host protocol tests check the 72-byte `WM_NORMAL_HINTS` round trip, type
mismatches, partial reads and offsets, delete-on-final-read, list, append
and prepend, notifications, property isolation and allocation limits. A
separate Linux X11 probe in QEMU also read the 72-byte hint back exactly.

The original Alpine xterm in QEMU passed request 69 (`GetProperty`
for `WM_NORMAL_HINTS`), the following property writes, and the root
property probes. The trace's first new refusal is request 74: the real
484×316 terminal child asked for mask `0x42a50f`. Its `ButtonPress`,
`ButtonRelease`, `Button1Motion`, `Button3Motion` and `ButtonMotion`
bits still lack event delivery. The following `GetWindowAttributes`
and `GetGeometry` requests are also unimplemented; the client reports
the former at sequence 77. No mapped xterm window yet.


## Widget realization gate

The terminal widget can query its attributes and geometry, select button
and drag-motion events, and install bounded asynchronous local button grabs.
The adapter consumes native pointer records as well as hit-test snapshots.
The service also supports the fixed TrueColor colormap, packed depth-24 and
depth-one images, changing window backgrounds, and solid core polylines.
A passive grab does not capture another native process's pointer or provide
X11 synchronous device freezing, confinement or custom cursor overrides.

With its original startup arguments the Alpine binary advanced through
terminal realization and icon setup. It then failed while preparing its
shell: SSLX does not yet provide Linux pipe/fork/exec and terminal session
support for that launch path.


## First on-screen window

The unmodified `XTerm(410)` ran in QEMU on the SavanXP desktop with
its upstream `-S<pty-number>/0` attached mode. A SUN test peer opened
the Unix98 master/slave pair, passed the master as Linux fd 0, waited for
xterm's window-ID response from the slave, and sent text through the
slave. The window painted that text using the core X.Org terminal font. A USB
keyboard event also reached the test peer through xterm and the PTY.
This is a real xterm window and a real kernel PTY, not a shell yet.

The SUN terminal peer in `/system/linuxtest.sxe --xterm-attached`
can reproduce the attached mode on a running SavanXP desktop with the
pinned xterm root installed. It echoes input until the window closes.
This profile uses bounded raw duplex buffers with blocking and
nonblocking I/O and hangups, Linux `select` on the existing descriptor
poll path, and credential queries plus safe non-elevating ID reset.
At that checkpoint there was no canonical editing, termios or controlling
session, and normal startup could not yet create a shell.

## First interactive shell

The original Alpine `XTerm(410)` launched the pinned BusyBox `/bin/sh`
in QEMU without `-S` or a pre-opened terminal. Typing `echo shell works`
returned `shell works` and a fresh prompt. `/bin/busybox uname` also
ran as an external command and returned `Linux`. The binaries were not
modified; they were staged in the guest tree for this test. The shell
is Alpine BusyBox `1.37.0-r31` (x86-64, SHA-256
`01a989eb4d1d04b0d146c790ac536abd88f374ec74a2e110c58910b840d42045`),
installed as a regular file at both `/bin/sh` and `/bin/busybox` (the guest
filesystem had no symlinks then). Neither executable is built into
or bundled by this change.

With those binaries and the xterm runtime closure installed, launch from
the native desktop with:

```sh
linux -e DISPLAY=:0 -e TERM=xterm -e SHELL=/bin/sh -e PATH=/bin:/usr/bin /usr/bin/xterm -ut
```


The Linux ABI can create pipes, duplicate descriptors, fork, exec a new
Linux image with its argv and environment, and wait for child exit. Exec
keeps the PID and closes `FD_CLOEXEC` descriptors only after loading the
new image. A session leader can acquire a PTY slave and reopen it through
`/dev/tty`. The PTY implements basic canonical input and echo, CR/NL
conversion, and raw input for line editors. In canonical mode Ctrl+D ends the
current read record, including an empty record if entered at the start of a
line. Noncanonical blocking reads honor VMIN and VTIME: a zero minimum
permits a read timeout without input, while a positive minimum starts an
inter-byte timeout once bytes arrive.

## Job control, resize and hangup

The same xterm and BusyBox shell support foreground jobs, Ctrl+Z, `bg`,
`fg`, Ctrl+C and normal shell exit. The PTY sends INTR, QUIT and SUSP
to the foreground group when ISIG is enabled; background reads stop
their group and do not take input from the prompt. SSLX `wait4` can report
stopped, continued and signaled children. Stop and continue reports do
not reap a child.

Changing the PTY dimensions publishes the new size before delivering
SIGWINCH to the foreground group; setting the same size again is a
no-op. The process fixture asserts both cases and exposes an observer
mode for a visible xterm test. In QEMU, maximizing the real xterm window
changed the observer's TIOCGWINSZ result from 24x80 to 59x211; it read
the new dimensions after receiving SIGWINCH.
[Linux window-size ABI](https://man7.org/linux/man-pages/man2/TIOCGWINSZ.2const.html)

Closing the last master descriptor detaches the terminal and signals
the session leader and foreground group with SIGHUP and SIGCONT.
Closing a controlling PTY discards unread slave input. A raw PTY
without a controlling session still lets the slave drain its queued
input before EOF, including through the native device API.
The scope is the attached session, not every process, and the normal
signal dispositions still apply. The process fixture checks that a
default SIGHUP ends a job even if it is waiting on a pipe. An ignored
or blocked SIGHUP is not a forced kill. Clicking xterm's native close
button in QEMU exited xterm with status 0, and the shell and its active
observer process both ended.

This is not the full termios ABI, and orphaned background group rules are
still open. The signal side is complete for these programs: siginfo, nested
handlers, editable frames, `sigaltstack`, `SA_RESTART` and `wait4` group
selectors are described in [LINUX.md](LINUX.md#signals).


## Running the interactive smoke

Use a development image, not an ISO for redistribution. These commands
build the system, prepare the separate Alpine root, and install only the
verified xterm test files into the existing development SxFS image:

```sh
./build.sh build
subsystems/linux/profile/profile.sh setup-xterm
python3 tools/linux_xterm_profile.py --root build/linux-xterm-profile/root
./build.sh smoke linux-xterm
```

The setup checks the minirootfs and APK hashes before copying only the needed
files, without running any package scripts. The stage checks every source
against `profile/xterm-runtime.json`, copies
the exact ELF files and writes regular files for soname paths and `/bin/sh`.
It also links the BusyBox applets by name
([LINUX.md](LINUX.md#how-it-is-tested)), so the shell runs `ls` as `ls`.
It also stages the minirootfs `/etc/passwd` and `/etc/group`, so xterm's
child takes Alpine's real path: running as root with a passwd entry, it
calls `initgroups` before the shell, and fails the launch if that fails.
The smoke works on a disposable copy, without modifying the source disk.
It skips if xterm is absent and fails for a partial or altered runtime.
Guest files are not included in the source tree or the regular build.

QEMU types a command into the original xterm on each launch. The SUN test
reads the file written by BusyBox and checks that `uname` returned
`Linux`. Ctrl+D closes the first shell. In the second shell the Linux
observer reads its PTY size, receives SIGWINCH after xterm is maximized
and checks that TIOCGWINSZ changed. Alt+F4 closes the native window while
the observer is still in the foreground. After each run the test requires the process
count, X11 listener, sections and desktop handles to return to baseline.
Screenshots record what ran; they do not stand in for the command assertion.
