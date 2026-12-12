# Desktop architecture: compositord, windowd, desktop

> **Status: design accepted (2026-10-19). Phases 1 and 2 are built** (the
> `desktop` process, window roles, hotkeys, the Task List removed); phase 3 is
> nearly done (`compositord`, `windowd` and the session manager `sessiond` are native,
> clients connect to `windowd`'s port and whoever launches a program spawns
> it); phase 4 is built: `compositord` is a session service that composes the
> scene `windowd` commits and receives the clients' frames directly
> ([Composition in compositord](#composition-in-compositord)). It is the target
> for the graphics stack and the order for getting there.
> Where it disagrees with the "Target layering" of
> [WM_SUBSYSTEM.md](./WM_SUBSYSTEM.md), this document wins; WM_SUBSYSTEM.md
> stays as the record of how `windowd` was extracted from `desktop.c`.

## Why

The WM extraction left the right processes but not the right boundaries.
Several releases later, an audit of `compositord` and `windowd` found (the
shell knowledge listed here is what phase 1 removed):

- **`compositord` composes nothing.** It owns the GPU, programs the video mode,
  imports the display section, forwards dirty rects to the present syscall,
  reports the present timeline and drives the hardware cursor. The
  composition (layers, occlusion, exact damage regions) lives in
  `windowd_render.c`. `windowd` also allocates the display memory, picks the
  initial mode, spawns `compositord` and respawns it when it dies.
- **`windowd` does five jobs:** window manager, compositor, input server,
  process launcher and session starter, and supervisor of `compositord`.
- **`windowd` knows the shell by name.** It hard-codes seven binary paths. It
  has a dedicated client slot for the taskbar, the background, the Start menu
  and each of three popups (keyboard layout, volume, clock). It also hard-codes
  their pixel sizes (duplicated in the popup sources), where each is anchored
  against the taskbar, that the three popups exclude each other, the toggle
  behaviour and click-outside-to-close. Each of those appears as a near-identical
  branch in pointer routing, reaping, the main loop and the layer builder.
- **Shell vocabulary sits in the kernel ABI.**
  `SAVANXP_DESKTOP_LAUNCH_FLAG_TASKBAR_POPUP`, `_START_MENU`, `_VOLUME_POPUP`
  and `_CLOCK_POPUP` are in `include/abi/savanxp_abi.h`, which the kernel never
  reads. They travel through the generic launch queue every client has, so
  any app can open or close the Start menu, even though a role-gated shell
  channel (`wm_shell_protocol.h`) exists.
- **Other shell knowledge in the WM:** the taskbar height
  (`WINDOWD_TASKBAR_HEIGHT`, tied by a static assert to the wallpaper module),
  the wallpaper itself (the fallback background re-reads `/desktop.cfg`
  on every paint), a per-path table of known apps with their accents, a client
  slot for the terminal (`shell_client`) that the normal session never fills,
  and dead code from the old taskbar clock.

The goal of this document is that each process has one job, that the WM does
not know who the shell is, and that the platform services stop depending on
the POSIX subsystem.

## The model: NT, with a compositor added

The reference is NT 3.x for the layering and NT 4.0 for the shell, since the
taskbar is back. NT 3.x had no compositor; that one layer is a later idea
(DWM), and the reference does not decide it.

| NT | SavanXP | Job |
|---|---|---|
| GDI display driver (and DWM, much later) | **`compositord`** | Video mode, display memory, composition, cursor, present |
| USER inside CSRSS | **`windowd`** | Windows, z-order, focus, input routing, frames, Alt+Tab, global hotkeys |
| Explorer (NT 4) | **`desktop`** | Background and icons, taskbar, Start menu, taskbar popups |
| `progman.exe` | **`progman`** | Launcher; an ordinary application |
| `taskmgr.exe` | **`taskmgr`** | Process list, End Task |
| SMSS → Winlogon → Userinit | **`sessiond`** (the session manager) | Starts the session in order, grants the shell role, restarts the desktop if it dies |
| `\Windows\ApiPort` (CSRSS LPC port) | **kernel port object** | How a client finds a service |

## Responsibilities

### compositord: composition only

Owns:

- The GPU, the video mode and the display memory (it allocates it since
  phase 4).
- The scene: an ordered list of layers, each a rectangle of a surface shown at
  a rectangle of the screen, opaque or not, scaled when the sizes differ (for
  composited fullscreen). Per-layer opacity is not there yet.
- Composition: occlusion, damage tracking, the present timeline.
- The cursor, completely: hardware plane, software fallback, the cursor images.
  `windowd` only says which shape and where.
- Client frame traffic: clients submit frames to `compositord` and are
  retired by it. `windowd` is no longer woken by every frame of every app.

Never: input, window policy, focus, launching processes, reading files.

### windowd: windows only

Owns:

- Windows: creation, owned windows (dialogs), z-order, focus and activation,
  minimize/maximize/resize/drag, hit testing.
- The frames: `windowd` draws the non-client area (caption, borders, buttons)
  into its own surface per window, as USER painted `WM_NCPAINT`. Frames keep
  using SXCHROME; `windowd` still does not link SXGUI-C.
- Input: it reads the keyboard and pointer, coalesces and routes them. Routing
  needs geometry and focus, which is why input stays here and not in
  `compositord` (in NT, USER's raw input thread). It claims both devices, so
  no other process can read them.
- The elevation prompt: the top layer of the scene, with all the input while
  it is up, asked for by the broker over the `windowd.consent` port
  ([USERS_AND_PERMISSIONS.md](../kernel/USERS_AND_PERMISSIONS.md#elevation)).
  windowd only shows it and answers; the broker starts the program.
- The generic primitives listed under [Window roles](#window-roles),
  [Global hotkeys](#global-hotkeys) and
  [Window enumeration](#window-enumeration).
- Alt+Tab, Alt+F4 and F11 (composited fullscreen, which asks `compositord`
  for the mode change).
- Telling `compositord` what the scene is whenever geometry, stacking or
  visibility changes.

Never: a binary path, the size or position of a shell element, the taskbar
height, the wallpaper, a table of known applications, launching processes,
ending processes ([Closing a window](#closing-a-window)), reading files.

### desktop: the desktop only

One process, several surfaces:

- **Background** (role `background`): wallpaper and desktop icons.
- **Taskbar** (role `panel`, bottom edge, reserving its strip).
- **Start menu, volume, clock and keyboard-layout popups** (role `popup`), all
  surfaces of the same process. The ownership mechanism of
  [OWNED_WINDOWS.md](./OWNED_WINDOWS.md) already lets one process hold several
  surfaces over a single event channel.

A popup is not told when the pointer leaves it: `windowd` only routes a last
event to the previous window when the pointer lands on no window at all, and
the background is always there. Because the background and the taskbar are
this same process, a pointer event on either is the leave signal, passed on
through `desktop_popup_ops.pointer_left`. Moving straight onto an application
window is still not reported, so anything a popup keeps doing on hover (the
Start menu cascade's arrow strips scrolling) must stop on its own at a natural end.

It replaces six processes (`shellui`, `taskbar`, `startmenu`, `volumepopup`,
`clockpopup`, `kbdlayoutpopup`). The popups open without spawning a process.
The launch flags leave the ABI, and the descriptor budget recovers what those
processes cost.

The wallpaper belongs here, not in a `wallpaperd` of its own. A process that
paints a bitmap which changes once a month would cost a channel and isolate
nothing worth isolating.

If `desktop` dies, `windowd` shows a solid colour background and
[`sessiond`](#the-session-manager-sessiond) restarts the desktop (NT's
`AutoRestartShell`), giving up after three exits within ten seconds of
starting, so a crash at startup cannot become a spin loop.

Which windows the desktop has, and what each is:

| Id | Window | Role |
|---|---|---|
| 0 | Background (wallpaper) | `background`, granted at launch |
| 1 | Taskbar | `panel`, bottom edge, 28 px |
| 2 | Start menu, the background's context menu ([DESKTOP_ICONS.md](./DESKTOP_ICONS.md)), or a dialog of the shell (the icon confirmation, Shut Down, a paste's progress) | `popup`; the menus dismissable, the dialogs centred and not; never two open, so one id |
| 3 | Network, volume, clock or keyboard-layout popup, or the Start menu's cascade ([START_MENU.md](./START_MENU.md)) | `popup`, dismissable; the tray popups share one id, and the cascade borrows it while the Start menu is open |
| 4 | End Program ([Closing a window](#closing-a-window)), or a program's context menu over the cascade | `popup`; the dialog centred and not dismissable; the menu borrows the id while no program is hung, and gives it up to the dialog |

The modules are `system/desktop/desktop_*.c`, one per window kind, behind a
single loop in `desktop.c`. The desktop is a SUN program,
`/system/desktop.sxe`: it connects with `sxnwm_connect_shell`, opens its role
windows with `sxnwm_window_open_ex`, reads the background's input from its
ring and the other windows' from the connection's event pipe
(`sxnwm_poll_owned_input`), and asks the system for the rest itself
(`desktop_sys.c`, `desktop_background.c`, `shell_io_sun.c`). The modules
paint into a `struct desktop_surface`, a window's size and pixels.

The network icon polls `NET_IOC_GET_INFO` on `net0` with read access. Its
popup shows the current IPv4 address and gateway when the interface is ready.
The status describes the local interface. The desktop leaves connection setup
to the network stack and programs using it.

### progman

An ordinary window that lists the installed programs, opened from the Start
menu (System > Program Manager); the session does not start it. It launches
programs itself: `gfx_desktop_launch*` is a `spawn` in the caller, and the
program connects to `windowd` on its own.

### The shell's data and its I/O

The desktop, Program Manager and Files read the same data: the Program
Manager registry (`progman_registry`), shortcuts (`shortcut`), the Start
menu's pins and shortcuts (`start_pins`, `start_shortcuts`) and the file
associations (`file_assoc`). One copy of that logic serves all three. It lives
in `system/shell/`, with its headers in `include/shell/`.

These modules make no system call. Whatever they read, write, list, create,
delete or start goes through `include/shell/shell_io.h`, and each subsystem
links its own implementation: `subsystems/posix/userland/shell_io_posix.c` for
the POSIX programs (Program Manager, Files), `system/desktop/shell_io_sun.c`
for the desktop. The
I/O is split out instead of copying the modules per subsystem because a copy
drifts: the two would answer "what does opening this file do" differently.

What the interface promises holds on both sides:

- Paths are absolute, and errors are `-errno`.
- `shell_io_read_file` reads up to a capacity from the start of the file. A
  caller that wants room for a NUL asks for one byte less.
- `shell_io_query` gives the type, size and mtime. Program Manager's disk
  signature hashes the size and mtime, so both sides have to report the same
  values for the same file.
- `shell_io_list` passes `.` and `..` through when the system lists them. The
  caller filters them out.
- `shell_io_launch` starts a program in a shortcut's working directory when
  the shortcut has one. POSIX swaps the caller's directory around the spawn.
  SUN starts the child with `sxn_spawn_ex_in`
  ([slice 32](../kernel/KERNEL_NATIVE_API.md#slice-32-spawning-in-a-directory)),
  which only a POSIX child keeps. A SUN caller has no directory of its own to
  pass on, so without a working directory, or when it cannot be entered, the
  program starts in the person's profile, where the POSIX desktop stood
  (it changed into the profile at start), and at the root if even that
  fails.
- Both reap the programs they started on the next launch, so none stays a
  zombie under the shell.

**The copy engine** (`system/shell/file_copy.c`, `include/shell/file_copy.h`)
that Files and `cp` copy and move with is one of these modules too, so the
desktop can paste with the same rules: the free name, a move that removes its
originals only once all of it is copied, the refusals. Its I/O is an interface
of its own, `include/shell/file_copy_io.h`, because it works on open handles
(a directory listed level by level, a file copied a buffer at a time, a
revision checked on each write) where `shell_io` reads and writes whole
files. `subsystems/posix/userland/file_copy_io_posix.c` and
`system/desktop/file_copy_io_sun.c` implement it, the second on
[slice 34](../kernel/KERNEL_NATIVE_API.md#slice-34-copying-files-from-sun).
What a paste decides before the engine runs -- the formats on the
clipboard, the name a copy gets, a move into its own folder -- is
`system/shell/file_paste.c` (`include/shell/file_paste.h`), plain logic over
the engine, which `file-paste-test` runs on the host.
Two differences stay: SUN takes absolute paths only, and has no umask, so a
SUN copy gets exactly its source's bits where POSIX masks them with `022`.
`file-copy-error-test` runs the engine over the POSIX side on the host.

The fallback icon the modules hand out (`include/shell/desktop_icons.h`) is
plain data in `system/shell/` too, shared with windowd.

### The Task List is removed

NT 3.x's Task List (`taskman.exe`) was the switcher of a desktop without a
taskbar. With the taskbar back, everything it did has another owner:

| Task List did | Now |
|---|---|
| Switch to a window | Taskbar button, or Alt+Tab |
| Restore a minimized window | Taskbar button |
| End Task | `taskmgr` (Ctrl+Shift+Esc) |
| Ctrl+Esc | Opens the Start menu (NT 4 / Win95 behaviour) |
| Alt+Tab switcher UI | A small switcher drawn by `windowd`: icon and title of the candidate, as NT's Alt+Tab box |

The Task List was also the fallback for switching windows when the taskbar
failed to start. Afterwards Alt+Tab covers that, and `sessiond` restarts the
desktop.

## The session manager: sessiond

> **Status: built** (`system/sessiond/sessiond.c`, native).
> `session-smoke` kills the desktop and then `windowd` and checks the desktop
> and then the whole session come back, the desktop each time with the shell
> role.

NT splits starting a session in two: SMSS starts the subsystem servers (CSRSS,
where USER lived in 3.x) and Winlogon, and Winlogon runs Userinit, which starts
the shell and restarts it when it dies. SavanXP has no logon, so one process
does both jobs: **`sessiond`**. The name follows `windowd`, `compositord` and
`audiod`; it is a supervisor, not a server, and serves no requests.

### What it does

1. `init` starts it, where it used to start `windowd`, and restarts it if it
   dies. `init` keeps what is not part of the graphical session: `audiod`, and
   the fallback to `/bin/sh` when the session will not come up.
2. It starts `compositord` (since phase 4), then `windowd`, then `desktop`,
   each once the one before has opened its port. The first two run as the
   system and the desktop as the user
   ([USERS_AND_PERMISSIONS.md](../kernel/USERS_AND_PERMISSIONS.md)), so every
   program launched from it is the user's too. Program Manager is not part
   of the session: it is an ordinary application, started from the Start
   menu. `sessiond` is their parent, so a
   blocking `waitpid(-1)` tells it when any of them ends; it needs no
   multi-object wait and no polling.
3. It restarts `desktop` when it dies, with the policy `windowd` has today:
   given up after three exits within ten seconds of starting.
4. When `windowd` or `compositord` dies, the session is over: it ends the
   rest and starts the session again, with the same quick-exit limit; past it,
   `sessiond` exits with an error and `init` falls back to the text shell, as
   it does for `windowd` today.
5. It ends the session for a shutdown, when `init` asks on its port (which
   serves only its parent): it tells `windowd` the session is ending, and
   ends the rest once every application window has closed, or reports that
   one turned its close down ([POWER.md](../kernel/POWER.md#ending-the-session)).

`compositord` was `windowd`'s child until phase 3, joined by a private port
`windowd` created and named on its command line. Since phase 4 step 1 it is
the session's: it opens the port `compositord`, `windowd` connects to it, and
neither restarts the other ([Lifetime](#lifetime-a-session-service)).
Clients never connect to it: their frames reach it through the submit event
`windowd` hands them.

### Who is the shell: decided by parentage

The shell role (window roles, hotkeys, the window list) must not go to
whoever asks for it on the public port. It goes to the process **the session
manager started** that asks for it:

- The hello gets a flag, `SAVANXP_WM_HELLO_SHELL`. The desktop's runtime sets
  it; no other program does.
- `windowd` grants the role when the flag is set and the kernel says the
  client's parent is `windowd`'s own parent (`sessiond`) or `windowd` itself
  (its selftests start a desktop). The client pid comes from the port, which
  the client cannot forge, and the parent from the process table. One shell
  at a time: while a live process holds the role, a second request is refused.
- A program the desktop launches has the desktop as its parent, and an orphan
  is reparented to `init`, so neither can pass.

That needs no control channel between `sessiond` and `windowd`, no fixed
descriptors and no ordering: the desktop can connect before or after anything
`sessiond` would have said. It also removes the pid matching and the slot
reservation for the desktop from `windowd`. In NT the trust comes from who
created you as well, not from what the client claims.

A control channel became necessary for one thing `sessiond` has to tell
`windowd`: "the session is ending, close every window". It is a connection
to the same port with its own hello flag, `SAVANXP_WM_HELLO_END_SESSION`,
granted only to `windowd`'s own parent. It carries no window, and its one
answer comes when the session is over or cancelled
([POWER.md](../kernel/POWER.md#ending-the-session)).

### Clients when the WM goes away

When `windowd` dies, every client's event pipe hangs up. The runtime treats
that as a close request (`gfx_should_close` returns 1), so an application ends
the way it ends when its window is closed, instead of drawing into a surface
nobody composes. `sessiond` ends what is left of the session after a grace
period, which needs the process termination call phase 3 already lists.

### Native

`sessiond` is native from the start: it opens no file and only starts and
watches processes. `SXN_SYS_SPAWN` starts binaries of any subsystem (the
loader goes by the binary's stamp) and clones the caller's handle table, which
for `sessiond` is stdio and nothing else. `SXN_SYS_WAITPID` already takes -1.
The one call it lacks is process termination, for ending the session; the
first version can restart the desktop and the session without it, since both
only follow a death.

### Order of work

1. Process termination in the native API (and `kill` for POSIX is already
   there for `windowd`'s close button). **Done:** `SXN_SYS_TERMINATE`.
2. The shell flag in the hello and the parentage rule in `windowd`; `desktop`
   asks for the role. The runtime treats a hung-up event pipe as a close
   request. **Done:** `SAVANXP_WM_HELLO_SHELL`, `gfx_open_shell`; waits for
   the WM look for the hang-up every 250 ms. `windowd --selftest` has the
   desktop launch Task Manager and checks the rule refuses its parentage.
3. `sessiond`, native, built in-tree with `NATIVE`; `init` starts it instead of
   `windowd`. `windowd` stops spawning `desktop` and `progman`, drops the
   desktop restart and its reservation; the selftests keep spawning their own
   apps and desktop. **Done**, except the desktop reservation: `windowd`
   still holds the desktop slot for the desktop its selftest spawns, so that
   one's death before connecting is noticed. `sessiond` waits for `windowd`'s
   port (probing it with a connection that never says hello) before starting
   the shell, and exits with status 3 when the session will not come up,
   which `init` reads as "fall back to the text shell".
4. Smokes: `windowd-smoke` (the selftest's desktop still gets the role), a new
   `session-smoke` that kills the desktop and checks it comes back and that the
   session comes back when `windowd` is killed, `taskbar-smoke`, and
   `shoot.sh --scenario startmenu`. **Done.**

Building it found a kernel bug: a new process copied its parent's subsystem
state and only then took the subsystem of its image, so a POSIX program
started by a native one (`windowd` by `sessiond`) ran with no POSIX state and
its `poll` failed. Spawning now resizes the state for the child's subsystem.

## Closing a window

`windowd` asks; it never ends a process. That is what NT's USER did --
`WM_CLOSE`, and the program decides -- and what lets `windowd` run native,
where `SXN_SYS_TERMINATE` reaches only a caller's own children.

- **The X and Alt+F4 ask** the main window to close: the shutdown flag in its
  header and its wake event, as for a dialog. The window stays until the
  process ends, and goes when `windowd` sees it gone. A fullscreen window
  gives the video mode back first.
- **The runtime's default answer is to end the process**
  (`DefWindowProc`'s `WM_CLOSE`): a close request on the main window, or the
  WM going away (its event pipe hangs up), ends the process at its next poll
  or present. A program that answers itself -- asks to save, stops its audio
  -- calls `gfx_handle_close(1)` and watches `gfx_should_close`. The desktop,
  the media player and ccleste do. In the toolkit frames that is the
  `on_close` hook (`sxgui_app`, `sxngui_app`); Notepad uses it to ask "save
  changes?". While a program answers its close, the request does not cut its
  waits short, so it can open the question in a window of its own.
- **A program may turn the close down**: its user answered Cancel.
  `gfx_decline_close` (`sxgui_app_decline_close`) or `sxnwm_decline_close`
  adds one to `close_declined` in the surface header, and `windowd` withdraws
  the request: the flag clears, the not-responding wait stops, and the next
  X asks again. While the session is ending, that cancels the shutdown.
- **Each close request has a number.** `windowd` adds one to `close.request`
  in the surface header every time it asks a window to close, before the flag
  goes from clear to set. A program reads it with `sxnwm_close_request` or
  `gfx_close_request`, and the `on_close` frames answer each number once. A
  request that follows a declined one at once is answered too, even when the
  program never saw the flag clear between them: `windowd` can drop the
  request and set it again within one pass of the program's loop.
- **Taking a client down is dropping its connection.** A client that sends a
  malformed batch, or the session ending, has its event pipe closed: the
  hang-up ends a well-behaved process the same way. Only a process `windowd`
  started itself and that never connected (its selftest's) is killed.
- **Not responding.** A window asked to close that still runs after 5 s
  (`WINDOWD_HUNG_CLOSE_MS`) is marked: its caption says "(Not Responding)" and
  its window-list entry carries `SAVANXP_WM_WINDOW_FLAG_NOT_RESPONDING`. The
  desktop answers with an End Program dialog (window id 4, centred, not
  dismissed by a press elsewhere): End Now ends the process -- the entry's id
  is its pid -- and Wait leaves it alone until it is asked to close again,
  which starts the wait over. Task Manager's End Process remains the other
  way.

What is detected is a program that does not close when asked, not one that
stopped processing input while nobody asked it anything (Windows' ghost
windows); the event pipe gives `windowd` no clean signal for the second.

Ending the process is the desktop's act, through `sxn_terminate` with the
status POSIX's `kill` reports for SIGKILL. The desktop did not start every
program it may have to end, and `sxn_terminate` ends a process by owner as
`kill` does ([slice 27](../kernel/KERNEL_NATIVE_API.md#slice-27-what-a-task-list-reads-and-ending-by-owner)):
the person's programs are the person's to end.

## Window roles

A role is a property of a window, requested when the window is created. It is
not a client slot in `windowd`, and it is not a launch flag.

| Role | Stacking | Behaviour |
|---|---|---|
| `background` | Below every window | Full screen, never activated |
| `panel` | Above normal windows, below a fullscreen app | Anchored to a screen edge; declares a reserved strip (the maximize area excludes it) |
| `popup` | Above panels (an application's: above its owner) | At the screen position the client gives (an application's: relative to its window), clamped to the display; frameless; never focused; optional *dismiss on outside click* |
| `normal` | The ordinary z-order | Frame, cascade placement, owned dialogs |

Rules:

- Only a client holding the shell privilege may create `panel` windows, or
  popups at screen positions. The privilege is granted when the connection is
  made, to a client that asks for it and was started by the session manager
  (see [Who is the shell](#who-is-the-shell-decided-by-parentage)), never on
  the client's word alone. Any application may open a `popup` owned by its
  window, a context menu ([DESKTOP_ICONS.md](./DESKTOP_ICONS.md#phase-4-context-menus-in-applications)).
- `windowd` keeps no per-role special cases in routing, reaping or stacking.
  One loop over windows, ordered by role and then by z-order.
- Sizes and positions come from the client: the numbers that used to live in
  both `windowd.c` and the popup sources live only in `desktop`. Which popups
  exclude each other is the desktop's business too; `windowd` has no notion of
  a group.
- A press whose topmost window belongs to **another process** (or that lands on
  nothing) asks every dismissable popup to close, through the same shutdown flag
  a dialog's close button uses, **and keeps going** to whatever it landed on.
  A press on another window of the popup's own process does not dismiss it:
  the toggle button on the taskbar, but also the background, are the desktop's
  to interpret (it closes its popups on a press on the background).
- Geometry is decided on the **native mode**, never on the mode the scanout
  runs at (`layout_display()` in `windowd.c`). Composited fullscreen drops the
  scanout to a low mode, but every window keeps native coordinates and
  `exit_overlay_fullscreen` restores them untouched, so a window opened, moved
  or resized meanwhile is measured against the native mode too. Drawing, damage
  and the cursor use the live mode. Measured against the low mode, a desktop
  started during a fullscreen game kept a 640-pixel taskbar, and the Start menu
  could not open at all.
- The fields are appended to `savanxp_wm_window_request` (`role`,
  `role_flags`, `x`, `y`); clients built before them still map their surface,
  since the header only grew at its end. The runtime call is
  `gfx_window_open_role`.

## Global hotkeys

A client may register a key combination (`RegisterHotKey`). `windowd` delivers
it to that client even when another window has focus.

- The request is `SAVANXP_WM_SHELL_REGISTER_HOTKEY` on the shell request pipe
  (shell protocol v4): a key and an exact Shift/Ctrl/Alt mask. The KEY_DOWN and
  its KEY_UP go to the desktop's main window, and the focused application sees
  neither.
- `desktop` registers Ctrl+Esc (Start menu), Ctrl+Shift+Esc (launch
  `taskmgr`) and Ctrl+Alt+T (launch the Command Prompt,
  [CONSOLE.md](CONSOLE.md)). `windowd` does not know what any of them means.
- A key typed with AltGr is never a hotkey: AltGr is Ctrl+Alt on many layouts,
  and AltGr plus a letter is a character being typed.
- Combinations `windowd` keeps for itself cannot be registered: Alt+Tab,
  Alt+F4, F11, Print Screen and Win+Shift+S. The two capture shortcuts go
  directly to [Screen Capture](SCREEN_CAPTURE.md).

## Shell dialogs and the keyboard

A popup never takes the focus from its owner, so the keys of a desktop dialog
reach the desktop's main window, which routes them to the open dialog. That
only works while the desktop has the focus. A dialog opened from the context
menu has it already (the right press on the background gave it), but one
opened from the Start menu does not: the application window stays active.

- `SAVANXP_WM_SHELL_TAKE_FOCUS` on the shell request pipe gives the keyboard
  to the desktop's main window, exactly as a click on the background does: no
  application window is active afterwards. `window_id` is unused.
- The Shut Down dialog sends it when it opens and remembers the window that
  was active (`desktop_taskbar_active_window()`). Closing it with No or Esc
  sends `SAVANXP_WM_SHELL_ACTIVATE` for that window, so the keyboard goes back
  where it was, as it does in Windows.
- It is a new request, not a new layout: the window list is unchanged and the
  protocol version stays. An older `windowd` drops an action it does not know.
- Delivering a hotkey leaves composited fullscreen first: the shell's windows
  are not drawn over a fullscreen app (and are laid out for the native mode),
  so Ctrl+Esc would otherwise open a menu nobody can see.
- Registering is a shell privilege at first. Whether ordinary applications
  may register hotkeys is an open question, not a default.

## Window enumeration

The window list section of `wm_shell_protocol.h` (seqlock, one shared section,
read-only for the client) stays: it is the right design. Two changes:

- Window ids stay pids for now: an entry is a task, a task is an
  application's main window, and owned windows and the desktop's windows are
  never tasks. They become real window ids the day one process can own more
  than one task.
- The request set grows from activate/minimize to what the taskbar needs
  (below). Cascade and tile go here if a client ever needs them.

### The taskbar button's menu

A right click on a task button opens, above the bar where the pointer is, the
menu Windows XP shows there: the window's system menu. The button stays
pressed while it is open. Each item is a request on the shell's pipe, and the
list says which ones apply:

| Item | Request | Enabled when |
|---|---|---|
| Restore | `SAVANXP_WM_SHELL_RESTORE` | minimized or maximized |
| Minimize | `SAVANXP_WM_SHELL_MINIMIZE` | not minimized |
| Maximize | `SAVANXP_WM_SHELL_MAXIMIZE` | not fixed-size, and minimized or not maximized |
| Close | `SAVANXP_WM_SHELL_CLOSE` | always |

- Restore brings a minimized window back as it was, maximized or not, and a
  maximized one on screen back to its earlier size. Maximize brings the window
  to the front maximized. Close asks, as the X does ([Closing a
  window](#closing-a-window)).
- The entry carries `SAVANXP_WM_WINDOW_FLAG_MAXIMIZED`, kept while the window
  is minimized, and `SAVANXP_WM_WINDOW_FLAG_FIXED_SIZE`, for a window whose
  maximize button is greyed.
- Move and Size are left out: `windowd` has no keyboard move or size mode for
  them to start. They come with one.
- It is the desktop's context menu, in the Start menu's window, so opening it
  closes an open Start menu, as on Windows.

## Presentation comes from the client

Today `windowd` opens the `.sxe` of every binary it launches to read the title,
icon, accent and `window_flags`, and falls back to a per-path table. In NT the
title and the style are arguments of `CreateWindow`: the application says
them.

The client runtimes (`gfx_impl.inc`, `sxnwm.h`) read the process's own `.sxe`
and publish title, icon, accent and style in the surface header before the
first frame. `windowd` reads no files. The per-path table is deleted; a binary
without resources gets its basename and the generic icon.

`window_flags=fixed_size` keeps its rule ("holds no matter who launched the
program") because it is read from the program's own image, by the program's
own runtime.

**Titles.** `savanxp_wm_presentation.title` holds 31 characters and cannot
grow: the presentation sits in the middle of `savanxp_wm_client_requests`, and
programs built before a change still write the fields after it. The whole
title (127 characters, `SAVANXP_WM_LONG_TITLE_CAPACITY`) goes in
`long_title`, a tail at the end of `savanxp_gpu_client_surface_header`. Both
runtimes write the two under the presentation's seqlock and set
`SAVANXP_WM_PRESENTATION_HAS_LONG_TITLE`; `windowd` uses the tail only with
that flag, so a program built before the tail (which never writes it) keeps
its short title. The tail is safe to add because `windowd` sizes the header
and puts the command batches after it, and a client accepts any
`command_offset` at least as large as the header it was built with. An owned
window's title travels in its window request, 63 characters. A caption
narrower than its title ends in "...", cut at a character boundary.

## Native from the start

The kernel has a native NT-style API (see
[KERNEL_NATIVE_API.md](../kernel/KERNEL_NATIVE_API.md)), and POSIX is one
subsystem on top. The platform services move onto it:

- **`compositord`, `windowd` and `sessiond` become native
  processes** (`EI_OSABI=0x53`). In NT, CSRSS and SMSS are native
  applications.
- **`desktop`, `progman` and applications are clients**, and may be POSIX or
  native; the desktop is native, Program Manager still POSIX. In NT, Explorer is a Win32 application, not a native one. Being a
  client of the window system is independent of the subsystem a program
  runs in.

### Rules that make that possible

- **Every protocol is defined in terms of kernel objects:** sections, events,
  ports and handles passed over them. Never POSIX constructs: no rendezvous by
  `fork` inheritance, no `poll`-only readiness, no byte-stream framing.
  The structs stay in the neutral `include/abi/` headers, as the v4 WM
  protocol already does.
- **The native object API is the floor every subsystem stands on.** Today a
  POSIX process that issues an `SXN_SYS_*` number gets `ENOSYS`. A POSIX
  client must be able to open a port, wait on events and map sections through
  the native object calls, as a Win32 process calls `ntdll`. That is a
  dispatcher change (POSIX falls through to the native object calls for
  numbers at `SXN_SYS_BASE` and above), and it does not weaken the isolation:
  the kernel stays indifferent to POSIX.
- **No shell vocabulary in `include/abi/`.** Window roles are generic; the
  words "taskbar", "start menu", "volume" or "clock" never appear in an ABI
  header.
- **Platform services do not live in the POSIX tree.** They live in
  `system/<service>/`, with the protocols only services speak in
  `system/include/` (`compositor_protocol.h`), and are built by
  `savanxp_system_service` (`cmake/SystemServices.cmake`). Done.

### What the native API lacks today

The SXN surface has 16 calls (info, log, exit, spawn, waitpid, events,
sections, views, a single-object wait and a raw framebuffer path). The
services need:

| Need | Used by | Today |
|---|---|---|
| Connectable named port (accept, connect, message, handle transfer) | everyone | done (slice 15); the WM protocol v5 connects through it |
| Wait on several objects at once | `windowd`, `compositord` | done (slice 17), streams included |
| Open a device and send it control requests (`gpu0`, `input0`, `mouse0`) | `compositord`, `windowd` | done (slice 14) |
| Close and duplicate a handle | everyone | done (slice 14) |
| Monotonic clock | `compositord`, `windowd` (frame stats) | done (slice 14) |
| Process termination and query | `sessiond` (ending the session), `windowd` (whether a client lives, its parent, its name) | done: ending a child (slice 16), querying any process (slice 18) |
| POSIX access to the native object calls | POSIX clients | done (slice 15) |
| A native C runtime: `crt0` that ends in `sxn_exit`, a heap over sections, string functions | everyone | done: the runtime's heap pages and `exit` are replaced by native ones ([NATIVE_HEAP.md](../userland/NATIVE_HEAP.md)) |
| Files | `desktop`, `progman` | done (`sxn_open_file`, `sxn_open_directory` and the rest); the desktop uses them, Program Manager is still POSIX |

The graphics libraries are cheap to bring along. SXGFX (`gfx2d.c`) needs only
`malloc`, `free` and `realloc`, which native programs have. SXCHROME needs nothing. The fonts are compiled
in. SXGUI-C opens one file and reads the uptime. Files were the one need
that kept `desktop` and `progman` on POSIX; the desktop has moved. For the services
that is the point of the design: once launching and `.sxe` reading leave
`windowd`, neither service opens a file.

## Composition in compositord

The design for phase 4. Today `windowd` composes everything into the display
section and `compositord` forwards each present to the GPU over a synchronous
RPC (`blk_us`, `ipc_us` in [GRAPHICS_PERF.md](./GRAPHICS_PERF.md)). After it,
`compositord` composes and presents without asking anyone, and `windowd`
tells it what the scene is.

### Lifetime: a session service

`sessiond` starts `compositord`, waits for its port `compositord` the way it
waits for `windowd`'s, and only then starts `windowd`. `compositord` allocates
the display memory (sized for the largest mode the session may switch to,
[DISPLAY_PROPERTIES.md](./DISPLAY_PROPERTIES.md#the-sessions-largest-mode))
and picks the mode.

- **One window manager, granted by parentage and identity.** A connection
  becomes the WM when its INIT arrives, and only from a process that acts as
  the system (`SXN_SYS_PORT_ACCEPT_EX`) and whose parent is `compositord`'s
  parent (the session's `windowd`) or that is `compositord`'s parent itself (a
  `windowd` that started its own, below). Parentage alone is not enough: the
  desktop is `windowd`'s sibling too, and it is the user's. A connection that
  hangs up before INIT -- `sessiond`'s readiness probe -- is dropped; once a WM
  holds the session, any other connection is refused.
- **No reconnection.** The scene is `windowd`'s state and the client surfaces
  are mapped in both processes; rebuilding it in a new `compositord` would need
  `windowd` to keep every section handle, against its descriptor budget. So
  `compositord` exits when its WM hangs up, `windowd` exits when `compositord`
  goes away, and `sessiond` restarts the whole session, as it already does when
  `windowd` dies. `windowd`'s respawn-and-repaint path is deleted.
- **Test modes start their own.** `windowd --selftest`, `--cursor-repro` and
  `--hw-native-test` run without a session: they spawn `/system/compositord.sxe` with a
  private port name (`SAVANXP_COMPOSITOR_PORT_PREFIX` plus the pid) as
  `argv[1]`, which `compositord` creates instead of `compositord`. In
  production `windowd` never starts one: no port is a failure.

### The scene

What `compositord` composes, back to front, is a list of **layers**. A layer
shows a rectangle of a **surface** at a rectangle of the screen:

- `surface`: a client surface `windowd` attached, or surface 1, `windowd`'s
  own (below).
- `src` and `dst` rectangles. Different sizes mean a scaled layer (composited
  fullscreen when the mode cannot change).
- `opaque`: an occluder for the layers behind it, as in `windowd_render.c`.

A window is still not drawn before its first frame (its geometry may change
through the size hint until then). `windowd` decides it, as today, from the
first submit it sees in its own mapping of the header, and `compositord`
consumes every published batch at the start of a commit, so a window enters
the scene with its first frame already there. A rule in `compositord` instead
(a layer gated on a surface's first frame) would let `windowd`'s surface show
the frame of a window `compositord` still hides, wherever it overlaps a lower
window.

**Client surfaces** are created by `windowd`, as today, which then *attaches*
them: it queues the section and the client's wake event on its pipe to
`compositord` with the geometry it decided (section size, pixel offset, pitch,
capacity). `compositord` maps the section and keeps the wake event; it never
takes geometry from the header, which the client can write. Detaching unmaps
and closes them.

**`windowd`'s surface** is one section the size of the largest mode. `windowd`
paints into it everything it draws: the frames (caption, borders, buttons,
painted in stacking order, so where two frames overlap the upper one wins,
which is the only one any layer shows there; only windows in the scene are
painted), the Alt+Tab switcher and the fallback background. A window is two layers: its frame (the frame rectangle
of this surface; the interior is covered by the client layer above it) and its
client area. The surface is **staged**: at each commit `compositord` copies
the damaged part into a private copy, and composes from that copy. `windowd`
may draw again as soon as the commit returns, and a composition triggered by a
client frame never reads a frame half repainted.

**A commit** is how `windowd` changes anything: it writes the layer list, the
cursor (position, shape, visible) and the damage it caused (geometry changes,
its own repaints) into a scene section shared with `compositord`, and sends
COMMIT. `compositord` copies it, stages the damaged part of `windowd`'s
surface, composes and presents, then replies. It is synchronous on purpose: it
is what makes the staging safe, and it is what the selftests rely on to sample
the composed result. It is not on the frame path of any application.

**The cursor** is `compositord`'s entirely: the hardware plane when the GPU has
one, a software layer above everything otherwise, and the catalog decoded
from `/system/cursors/<pack>/*.cur`. `windowd` only says where and which shape.

The **display section** is shared read-only with `windowd`, for the selftests
that sample composed pixels. The mode is still `windowd`'s to ask for (F11);
the reply carries the geometry that resulted.

### Frames

A client publishes a frame exactly as in WM protocol v5 (batches in its
section, then the submit event). The submit event in the welcome is
`compositord`'s, which validates the batch (the checks `windowd` does today),
damages it through the layers that show that surface, composes, and signals
`composed_sequence` and `retired_sequence` on the client's wake event. A surface
with no layer (minimized, or not in the scene yet) is still consumed and marked
composed, so its client never stalls.

`windowd` stops being woken by frames. Requests in the header (cursor shape,
size hint, owned windows, presentation) need their own wake-up, so a client
that says so in its hello (`SAVANXP_WM_HELLO_REQUEST_EVENT`) gets one more
handle after the others: `windowd`'s request event, which its runtime sets
after a request instead of the submit event. That is a fifth handle on the
event pipe, whose handle queue held four (`kPipeHandleQueueCapacity`); it holds
eight since. The wire stays v5: a client built before has its requests seen on
`windowd`'s next tick (16 ms). `windowd` reads
only the requests from the header, and the first submit: it is what puts a
window in the scene and ends its "starting" cursor, and `windowd` notices it on
its tick.

### Costs

- **Descriptors.** `compositord`: one wake event per attached surface, besides
  the port, its WM's two pipes, the GPU, the present event and the frame
  event. `windowd`: one request event for the whole session; the display
  section stays mapped and closed. Measured in step 4 with the session full:
  26 in `compositord`, 43 in `windowd`, against a 64-handle table.
- **Memory.** `windowd`'s surface and `compositord`'s staged copy are one
  largest-mode buffer each; `windowd` no longer composes into the display, so
  it holds no other.
- **Statistics.** `compositord` reports `compositord-stats` on `/dev/serial`,
  with the compose and present fields of today's `windowd-stats`; the
  `sync_us`/`ipc_us` round trip it replaces has no equivalent.

## Phases

Each phase leaves a working desktop. The smoke and visual scenarios
(`windowd-smoke`, `taskbar-smoke`, `progman-smoke`, `sxgui-smoke`,
`tools/shoot.sh`) are the bar for each step.

### Phase 1: extract `desktop`, generic primitives in `windowd` (done)

No kernel change; every process still runs on POSIX. The new protocol pieces
are built only on kernel objects, so they survive phase 3 unchanged.
`windowd --selftest` asserts the roles end to end against the real desktop
(panel geometry and strip, Start opening a popup, a press elsewhere closing
it, an application refused a role); `taskbar-smoke` asserts the result
pixel by pixel.

1. Window roles, global hotkeys and the reserved strip in the WM protocol;
   `windowd` implements them generically.
2. `desktop` as one process, merging `shellui`, `taskbar`, `startmenu` and the
   three popups as surfaces with roles.
3. Removed from `windowd`: the per-popup slots and branches, the seven
   hard-coded paths except the session's own children, `WINDOWD_TASKBAR_HEIGHT`,
   the wallpaper (the fallback becomes a solid colour), the `shell_client`
   slot, the dead clock code. Removed from `include/abi/`: the four shell
   launch flags.

### Phase 2: remove the Task List (done)

`windowd --selftest` covers the switcher (cycling, confirm on Alt release,
Esc cancelling, a minimized window restored through it) and the hotkeys end to
end against the real desktop; `shoot.sh --scenario startmenu` drives Ctrl+Esc
and Ctrl+Shift+Esc with real keys.

1. The Alt+Tab switcher UI in `windowd` (icon and title box).
2. Ctrl+Esc and Ctrl+Shift+Esc registered by `desktop` (Start menu,
   `taskmgr`).
3. The Task List deleted: its state, layout constants, layer and selftests.

Depends on the hotkeys of phase 1.

### Phase 3: native foundation, launching leaves `windowd`

1. **Kernel:** the port object, multi-object wait, device open and control,
   handle close and duplicate, monotonic clock, process termination, and
   POSIX access to the native object calls. **Done so far:** handle close and
   duplicate, pipe and device read/write, device open and control, the clock
   (`docs/kernel/KERNEL_NATIVE_API.md`, slice 14). The port and POSIX access
   to the native object calls followed (slice 15), then a parent ending its
   child (slice 16) and waiting on several handles, streams included
   (slice 17), and querying a process (slice 18). **Done.**
2. **Runtime:** the native C runtime, the in-tree native CMake target, SXGFX
   and SXCHROME built for native. **The target is done**
   (`savanxp_system_service`, the services in `system/`). SXGFX and SXCHROME
   needed nothing: a static native program links them and uses their
   call-free parts. The native heap is done: the shared allocator with its
   page source on SXN ([NATIVE_HEAP.md](../userland/NATIVE_HEAP.md)).
3. **`compositord` native.** The pilot: about 600 lines, no files, only the
   GPU, its IPC and a clock. **Done:** it speaks only SXN (the GPU as a device
   with control codes, its pipes through native read/write, the native clock),
   built in-tree with `NATIVE`. It needed no native C runtime: a static
   program links the usual runtime, whose call-free parts work unchanged.
4. **Presentation from the client** (see above). **Done:** the window runtime
   reads the program's own `.sxe` through `argv[0]` (kept by `crt0`; a bare
   name, as the Command Prompt passes it, is looked for in `/bin` and
   `/rescue/bin` as `sh` does) and publishes `savanxp_wm_presentation`; windowd starts every window with its
   file name and adopts what it publishes. The per-path table is gone. Native
   clients have no file access to read their own `.sxe` and so show their
   file name.
5. **Launching moves to the caller.** `desktop` and `progman` spawn
   programs; the child connects to `windowd` through its port. A native
   session manager, `sessiond`, started by `init`, starts `windowd`, `desktop`
   and `progman` (and `compositord` from phase 4), and restarts `desktop`. `windowd` drops `fork`,
   `dup2`, `exec`, the descriptor sweep and reaping. **Done so far:** WM
   protocol v5 (`wm/wm_protocol.h`, [WM_SUBSYSTEM.md](./WM_SUBSYSTEM.md#descriptor-budget)):
   a client connects to the port `windowd`, says hello with the launch flags
   its own `.sxe` declares and whether it wants an input ring, and gets its
   handles with the welcome. `gfx_desktop_launch*` is a `spawn` in the caller,
   which reaps its children; `windowd` no longer forks, `dup2`s, sweeps
   descriptors, sniffs `EI_OSABI` or keeps a launch queue, and labels a window
   it did not start by its process name. Then the session manager,
   [`sessiond`](#the-session-manager-sessiond): `windowd` starts nothing of
   the session any more and restarts nothing; `compositord` is still its
   child until phase 4. **Step 5 is done.**
6. **`windowd` native.** **Done.** Its prerequisites came first: multi-object
   wait and process query in the kernel, closing a window that no longer ends
   a process ([Closing a window](#closing-a-window)), a spawn that hands over
   stdio only and non-blocking streams (slice 19), and `compositord` reached
   through a private port instead of `fork` and fixed descriptors. Its sources
   stay as written; `windowd_sys.h`, included first by every unit, renames the
   few POSIX calls they make to `wd_*` functions on SXN (`windowd_sys.c`):
   text goes to `/dev/serial`, `poll` is a wait-many plus a readiness look per
   handle, a device is opened by its bare name, `kill` ends a child. The services moved to
   `system/` afterwards, and native programs got a heap
   ([NATIVE_HEAP.md](../userland/NATIVE_HEAP.md)).

### Phase 4: composition moves into `compositord`

Designed in [Composition in compositord](#composition-in-compositord). Last
because it is the largest change and the one the work in
[GRAPHICS_PERF.md](./GRAPHICS_PERF.md) is most sensitive to: `blk_us`,
`ipc_us` and damage are measured before and after. Before, with
`tools/shoot.sh --scenario spin --accel kvm` (2026-10-20):

| backend | fps | `compose_us` | `blk_us` | `ipc_us` | `gpu_us` | `damage_px` |
|---|---|---|---|---|---|---|
| `virtio-gpu` (`--virtio`) | ~61 (paced) | 135 | 360 | 225 | 47 | 9984 |
| `fb_gpu` | ~3850 | 56 | 183 | 112 | 51 | 9984 |

1. **`compositord` is a session service. Done.** `sessiond` starts it first; it
   allocates the display memory and opens the port `compositord`; `windowd`
   connects to it. `windowd` no longer spawns, supervises or respawns it
   (except in its own test modes), and either of the two ending ends the
   session. `windowd` still composes, into the display section it now
   receives.
2. **The scene protocol. Done.** `compositord` maps the client surfaces and
   composes; `windowd` draws only its own surface (frames, the Alt+Tab
   switcher, the fallback background) and commits the scene. The cursor
   moves entirely into `compositord`, which also consumes the client batches;
   until step 3 the submit event still woke `windowd`, which committed so
   `compositord` would look at them.
3. **Frames go straight to `compositord`. Done.** The welcome's submit event becomes
   `compositord`'s; requests get their own event; `compositord` validates the
   batches, signals composed and retired, and reports the frame statistics.
4. **Measure and close. Done.** The same scenario after step 3, reported by
   `compositord-stats` (no round trip left to measure, so no `blk_us` or
   `ipc_us`; `present_us` is the GPU calls of a frame):

   | backend | fps | `compose_us` | `present_us` | `gpu_us` | `damage_px` |
   |---|---|---|---|---|---|
   | `virtio-gpu` (`--virtio`) | ~5300 | 16 | 18 | 18 | 9984 |
   | `fb_gpu` | ~5850 | 13 | 53 | 51 | 9984 |
   | TCG, `fb_gpu` | ~830 | 171 | 490 | 475 | 9984 |

   virtio-gpu stopped being paced at 61 fps: `windowd` used to wait out its
   16 ms poll when the last present had not retired, and `compositord` wakes on
   the GPU's present event instead. With every slot full `windowd` holds 43
   descriptors and `compositord` 26 (one wake event per attached surface), both
   asserted by `windowd --selftest`
   ([WM_SUBSYSTEM.md](./WM_SUBSYSTEM.md#descriptor-budget)).

### Later, not required

`desktop` and `progman` on the native API, once it has files and SXGUI-C
builds for it. Not a goal of this plan: a client in any subsystem is a valid
client.

## Open questions

- **Session teardown can be slow enough to time out `windowd-smoke`.** After
  the capacity test the selftest kills twelve applications and the desktop and
  shuts `compositord` down. Sampling the guest's RIP over QMP while it stalled
  found two costs. The first was the kernel's text console, which takes the
  screen back when `compositord` releases the GPU and used to repaint the whole
  framebuffer on every scroll (fixed: it now repaints only the glyph pixels that
  changed, and tick loss in that window fell from ~87% to ~10%). The rest is
  not the guest's work: timing each part of the tick handler showed every part
  -- even `object::poll_timers`, a 128-entry loop with no I/O, 4 us at rest --
  stretching 15-70x in the slow windows, which only happens when the vCPU is not
  being run. It is host-side (KVM contention; a VirtualBox VM running on the
  same host was one instance), so `compositord`'s exit can still take minutes
  on a loaded host. It also showed far more often with the pattern wallpaper
  (`/desktop.cfg` = `2`) than with the default one, measured but not
  explained. `windowd_compositor_close` kills a daemon that does not confirm its shutdown, which covers the timeout
  case. Reproduce: `./build.sh smoke windowd-smoke` a few times; a hang after
  `DESKTOP SMOKE capacity` is the symptom.

- **POSIX access to native calls:** fall through in the POSIX dispatcher, or
  explicit POSIX wrappers in the translation layer. Falling through matches NT
  and adds no surface to maintain; it needs a decision on which native calls
  are exposed (objects yes; `SXN_SYS_EXIT` would bypass POSIX process
  teardown).
- **Descriptor budget after ports:** re-measured with frame traffic in
  `compositord` -- 43 in `windowd`, 26 in `compositord` with the session full
  (phase 4 step 4). Decided.
- **Hotkeys for ordinary applications:** allowed or shell-only.
- **Where the session manager ends and `init` begins:** decided --
  `sessiond` owns the graphical session, `init` keeps `audiod` and the text
  fallback (see [The session manager](#the-session-manager-sessiond)).

### Cursor catalog

Both cursor paths share the catalog loaded by compositord from native `.cur`
files under `/system/cursors/<pack>/`. SavanXP Classic is the default; Mouse
Properties previews packs and asks the compositor to change them live through
the native cursor settings port. SUN supplies regular file reads and durable
small-file saves for the selected pack ID. Software rendering
preserves classic AND/XOR operations, while compatible images use the GPU's
cursor plane. See [CURSORS.md](CURSORS.md) for selection and fallback rules.

## Window shadows

Compositor protocol v8 adds `SAVANXP_COMPOSITOR_LAYER_SHADOW`: the existing frame
layer requests a shadow around its destination rectangle. No extra surface or
layer is allocated. `windowd` marks eligible frames; `compositord` owns the effect
preference and rendering. The flag does not change hit testing or client bounds.

A shadow is black, with maximum alpha 36, radius 12 and offset (1, 2). A cached
corner falloff is used only in damaged visible spans outside the frame. Shadows
are never opaque occluders. Opaque upper layers still hide both frames and their
shadows. Geometry comparisons damage old and new visual bounds; repainting
content under a shadow rebuilds the background before blending, preventing
accumulated darkening. Toggling effects invalidates the screen once.

The settings protocol and persistence are documented in
[Display Properties](DISPLAY_PROPERTIES.md#effects). Window and pointer settings
do not change client pixel formats or the GPU protocol.

## Fullscreen at desktop resolution

Main windows can request `SAVANXP_WM_WINDOW_ACTION_SET_FULLSCREEN` with `width`
set to 1 (enter) or 0 (leave), through `gfx_set_fullscreen` (POSIX) or
`sxnwm_set_fullscreen` (SUN). Ordinary windows keep the desktop display mode:
their surface resizes to the display, chrome and panels are hidden, and leaving
restores their surface size, position and maximized state. Requests fail if
another fullscreen window is active or surface capacity cannot cover the display.
The WM publishes `SAVANXP_GPU_CLIENT_SURFACE_FLAG_FULLSCREEN` in the surface
header, so applications follow exits caused by shell shortcuts too. Resize
notifications retain their usual semantics. F11 is delivered to ordinary apps;
low-resolution games retain the WM's F11 shortcut and display-mode policy.
