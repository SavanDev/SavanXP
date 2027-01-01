# The Start menu

The Start menu is a popup of the `desktop` process
([DESKTOP_ARCHITECTURE.md](./DESKTOP_ARCHITECTURE.md)), anchored at the bottom
left above the taskbar. It opens with the Start button or Ctrl+Esc and is
mouse only.

```
+--+------------------+
|  | [] Solitaire     |
|  |------------------|
|  | [] Programs    > |--+------------------+--+------------------+
|  | [] Settings    > |  | [] Accessories > |  | [] Calculator    |
|  |------------------|  | [] Games       > |  | [] Notepad       |
|  | [] Shut Down...  |  | ...              |  | ...              |
|  | [] Restart...    |  +------------------+  +------------------+
+--+------------------+
```

## What it shows

- **Shortcuts**, at the top above an etched separator, when there are any
  (see [Shortcuts](#shortcuts)).
- **Programs ▸**: a level-1 cascade listing every group of progman's catalog
  except Settings as a folder row with a right arrow. Resting on or clicking a
  group opens a level-2 cascade beside it with that group's items.
- **Settings ▸** lists **Screen Capture** alongside the applets in the
  `Settings` group directly in level 1. Selecting Screen Capture closes both
  menus and starts a [rectangular capture](SCREEN_CAPTURE.md).
- **Shut Down...** and **Restart...**: these open the Shut Down dialog
  (`desktop_shutdown.c`) with that option chosen.

Progman's catalog supplies the applets to both Start and Program Manager.
A program asks for a place with `category=` in its
`.sxres` ([SXE_FORMAT.md](../userland/SXE_FORMAT.md)). The control-panel
applets (Display Properties, Mouse Properties, Sound, Add/Remove Programs,
System Properties) declare `category=Settings`, the way Windows 95 kept its
Control Panel out of Programs. Any other category is a Programs group. Moving
a program between the two cascades is a change to its manifest, not to the
menu. Screen Capture is a built-in desktop command in Settings.

## Shortcuts

The menu's own shortcuts are what the user pinned to it: `.sxlnk` files
([DESKTOP_ICONS.md](./DESKTOP_ICONS.md)) in `Start Menu` in the profile
(`/users/user/Start Menu`). `start_shortcuts.c` reads the folder each time the
menu opens and lists, sorted by name, every shortcut whose target exists, up
to eight (`START_PINS_MAX`). This is the area above Programs where Windows'
classic Start menu keeps what is pinned to it, and it is how a program that
progman's catalog cannot discover reaches the menu: a Windows program, which
has no `.sxres`.

The folder is the user's alone; `start_pins.c` owns it. The system only
seeds it, the way Windows copies the Default User profile: the first time
the folder is needed and missing, it is created with a copy of each `.sxlnk`
in `/system/start`, the defaults the build installs. That happens once, so a
default the user unpins stays unpinned across boots and rebuilds.

- **Pinning.** Files' item menu has **Pin to Start Menu**, next to Send To
  Desktop and enabled for a program (`/bin`, an `.sxe`), a Windows program
  (`.exe`) or a shortcut. It writes a shortcut named as Send To Desktop names
  one. A `.exe` is named, as Windows XP names a pinned program, by the
  `FileDescription` of its version resource (`sxgfx/pe_version.h`): "Juego
  Solitario" for the Spanish `sol.exe`. Without one it is its file name
  without `.exe` (`sol`). It starts in its own folder, as Windows fills a
  new shortcut's *Start in*. A shortcut is copied under its
  own name. A target already pinned with the same argument is refused ("It
  is already on the Start menu"), and so is a ninth pin.
- **Unpinning.** A right click on a shortcut row opens the row's context
  menu where the pointer is, over the menu, which stays open behind it with
  the row lit, as Windows XP's does: **Open** and **Unpin from Start Menu**,
  which deletes the `.sxlnk`. Open closes the menu as a click on the row
  does; Unpin leaves it open, measured again without the row. Esc or a press
  elsewhere on the menu closes only the context menu; a press outside both
  closes both. The context menu borrows the cascade's window (see the table
  below), so the right click closes an open cascade, and the menu opens no
  cascade while the context menu is up.

A row is the file's name without `.sxlnk` and a 16x16 icon: the shortcut's
`icon=` or its target's, from a program's `.sxicon` or, for a `.exe`, the
first icon group of its PE resources (`sxgfx/pe_icon.h`). A click closes the
menu and opens the shortcut as the desktop does (`shortcut_open_path`), so a
`.exe` goes to `winhost` through its association. Resting on a row closes an
open cascade.

The Xeyes installer adds a pin targeting its original Linux ELF, opened
through `linux.sxe`; see [LINUX.md](../userland/LINUX.md#l6-the-original-xeyes-on-the-desktop).

The build's defaults are `Solitaire.sxlnk` and `WordPad.sxlnk`, whose
targets are the user's own `sol.exe` and `wordpad.exe`
([WIN32.md](../userland/WIN32.md#solitaire),
[WordPad](../userland/WIN32.md#wordpad)): each shows only once its file is
in place. A default added after a profile was seeded does not reach it; the
user pins the program from Files.

## A program's context menu

A right click on a program in a cascade, Programs or Settings, opens its
context menu where the pointer is, over the cascade, which stays open with the
row lit, as Windows XP's All Programs does:

- **Open** starts the program, as a click on the row does.
- **Pin to Start Menu** pins it as Files' item of that name does (see
  [Shortcuts](#shortcuts)), and is greyed for what cannot be pinned. A
  program already pinned, or a full menu, is said in a message.
- **Send To Desktop** makes a shortcut to it in the Desktop folder, named as
  Files' Send To Desktop names one (`shortcut_send_to_desktop`); the desktop
  shows it at its next look at the folder.

Each choice closes the whole menu stack. While the context menu is open
neither cascade follows the pointer and the Start menu opens no other cascade;
a press on any of them only closes the context menu, and Esc closes it as well.

The context menu opens in its own dedicated window (`DESKTOP_WINDOW_CONTEXT_OVER`,
id 5), stacked above both cascade levels without borrowing End Program's window.

## Two levels of cascade

Programs opens a folder list at level 1 (`Programs ▸ Accessories ▸ Calculator`),
which requires one more popup window on top of the Start menu and the level-1
cascade. `SAVANXP_WM_MAX_OWNED_WINDOWS` is raised to 8
([SYSTEM_LIMITS_ROADMAP.md](../roadmaps/open/SYSTEM_LIMITS_ROADMAP.md)), giving
the desktop its own window id for each layer (higher ids stack above lower ones):

| Id | Window |
|---|---|
| 1 | Taskbar |
| 2 | Start menu, standalone context menu, or a shell dialog |
| 3 | Tray popups, the level-1 cascade (`Programs`/`Settings`), or a pinned shortcut's context menu |
| 4 | The level-2 cascade (a `Programs` group such as `Accessories`) |
| 5 | A program's context menu over an open cascade |
| 6 | End Program (not responding) |

The level-1 cascade still borrows id 3 because a tray popup is never needed
while the Start menu is open; if one is opened anyway, it closes both cascade
levels and the context menu over them.

## How the cascade behaves

These rules follow Windows 95 and Windows XP:

- Resting the pointer on an entry (`Programs`, `Settings`, or a group row in
  level 1) for 400 ms (`STARTMENU_CASCADE_DELAY_MS` / `SUBMENU_CASCADE_DELAY_MS`,
  Windows' default menu show delay) opens its cascade. A click opens it at
  once.
- Resting on another entry switches the cascade after the same delay, and
  resting on the footer closes level 1 (and level 2 with it). The delay lets a
  pointer cross a row on its way into an open cascade without swapping it.
- While the pointer is in a cascade, its parent row stays lit in every open
  level behind it. Moving onto a child cancels any pending switch on its
  parent, and returning to a parent clears stale hover and arrow-scroll state
  on its children.
- Leaving for the background or the taskbar keeps the open cascades up.
- Each cascade opens at its parent's right edge, overlapping it by 3 px, with
  its first row level with the entry. If a level-2 cascade would run past the
  right edge of the display, it flips to open at its parent's left edge
  (overlapping by 3 px). Each cascade is sized to its content, as wide as the
  longest name. When it does not fit vertically, it moves up only until it
  does, ending on the taskbar.
- A cascade taller than the work area fills it and scrolls, by the wheel or by
  resting on its arrow strips.
- Launching a program closes the menu and all open cascades. So do a press
  outside them, the Start button, and Ctrl+Esc.

A press on the cascade is a press on the desktop's own process, so `windowd`
dismisses neither popup for it (`dismiss_popups_for_press` skips the
presser's pid).

## The banner

The banner is NT 4's: black fading to blue, with the system name and the
edition rotated along it. The edition is a switch,
`desktop_startmenu_set_show_edition()`, which is on by default. Even when it
is on, the edition is drawn only while the banner is long enough for both
parts. The menu with two entries is not, so it shows the name alone, as
Windows 95 shows "Windows95". The edition comes back on its own if the menu
grows. A future visual setting can turn the switch off.

## Verification

`tools/shoot.sh --scenario startmenu` checks the following:

- Clicking Programs opens its level-1 group cascade (`Accessories`, `System`,
  and so on, with no Settings items).
- Resting on Accessories opens its level-2 cascade with Calculator; resting on
  System swaps level 2; clicking Accessories reopens it immediately and
  Calculator launches from it.
- Resting on Settings opens its cascade, which lists Display Properties and
  no Programs groups.
- Resting on Programs replaces the Settings cascade.
- The arrow strips are checked when the level-1 cascade overflows.
- Both footer rows open the Shut Down dialog.

`tools/shoot.sh --scenario programsmenu` right-clicks Calculator in
`Programs ▸ Accessories`, checks the context menu's three items and that both
`Accessories` (level 1) and `Calculator` (level 2) stay lit behind it, sends
it to the desktop and looks for its icon there, then pins it and looks for it
above Programs.

The shortcuts' section has no shot of its own: the build's only default
needs the user's `sol.exe`. `pe-icon-test` checks the icon and version
readers on `resource.exe`, and on the user's `sol.exe` with
`SAVANXP_WIN32_FIXTURES`, and the
section was checked by hand with Solitaire installed: the default seeded into
a profile without the folder, listed with its icon and started from it;
unpinned from its context menu, and not seeded again; `sol.exe` pinned from
Files as "Juego Solitario" and started from it, a second pin refused, and Pin to Start
Menu disabled on `cards.dll`.
