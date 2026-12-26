# Display Properties

> **Status: built (2026-11-04).** Phase 1, the Desktop tab: any wallpaper,
> its position and the colour behind it. Phase 2, the Settings tab: the
> resolution changes while the session runs, with the period's "keep these
> settings?" countdown ([Changing the resolution](#changing-the-resolution)).
> Colour quality stays at 32 bits, the only depth the system draws.
> **A SUN program since 2026-11-19** ([SUN.md](../userland/SUN.md)), with
> the same look and behaviour it had on POSIX. **The Appearance tab since
> 2026-11-26** ([Appearance](#appearance)): the interface's fonts, changed
> while programs run, and [Effects](#effects), which moved there from
> Settings.

Display Properties (`/system/display.sxe`, `system/display/display.c`) is
the period's Display control panel with three of its tabs, Desktop,
Appearance and Settings.
It opens from the desktop's context menu (**Properties**), from Program
Manager's **Options** menu, or by name.

## Who does what

Two SUN processes share `system/gfx/wallpaper.c`
(`sxgfx/wallpaper.h`): the format of the configuration, the image decoding
with its limits, and the painting. It makes no system call; each process reads
and writes its own files and keeps the pixels in memory of its own.

| Process | Subsystem | Uses | Job |
|---|---|---|---|
| `desktop` | SUN | `desktop_background_init`, `_reload`, `_draw` (`system/desktop/desktop_background.c`) | Keeps one configuration and one decoded image, and draws the background |
| `display` | SUN | `desktop_wallpaper_parse_config`, `_format_config`, `_image_plan`, `_image_decode`, `_paint` | Edits the configuration and paints previews from images of its own |

They never talk to each other. The configuration file is the contract: the
dialog writes it on Apply or OK, and the desktop re-reads it every 500 ms
(`DESKTOP_WALLPAPER_CHECK_MS`) and repaints when it changed. A new protocol
message would buy a faster repaint and cost a channel between two processes
that otherwise need none.

`desktop_wallpaper_paint` is the one drawing routine for both. It takes the
target rectangle and the screen's size: at the screen's size it is the
desktop, smaller it is the monitor in the dialog. The preview scales every
length by target/screen, so a centred image or a tile keeps its proportion to
the screen.

## The configuration

`desktop.cfg` in the user's profile, one `key=value` per line. The desktop
finds it through `savanxp_settings_path` and Display Properties through its
SUN counterpart, `sxn_settings_path`, which follow the same rules:

```
wallpaper=/system/wallpapers/Clouds.bmp
position=stretch
color=008080
```

| Key | Values | Meaning |
|---|---|---|
| `wallpaper` | an absolute path, or empty | The image; empty is "(None)", the colour alone |
| `position` | `center`, `tile`, `stretch` | How the image covers the screen |
| `color` | six hex digits, `RRGGBB` | The colour under the image, or the whole background without one |

Rules:

- **Unknown keys and malformed values are ignored**, so a file written by a
  newer system still loads what an older one understands.
- **Paths are absolute.** The desktop's working directory is not the
  dialog's, so a relative path would name two different files.
- **No file means the defaults:** `/system/wallpapers/Clouds.bmp`, stretched,
  over teal (`008080`).
- **The old format migrates on read.** Before phase 1 the file held one digit,
  a mode. Each mode became a wallpaper: `0` is no image, `1` is
  `Gradient.bmp` stretched, `2` is `Grid.bmp` tiled, `3` is the default
  image. The file is rewritten in the new format the first time the dialog
  applies a change.
- **A shipped wallpaper's old path is read as its new one.** They were in
  `/wallpapers` until they moved under `/system`, so `wallpaper=/wallpapers/X`
  means `/system/wallpapers/X`; the next save writes the new path.
- **An image that cannot be decoded leaves the colour.** BMPs and PNGs retain
  the formats listed in [IMAGE_FORMATS.md](../media/IMAGE_FORMATS.md), including
  indexed/masked/RLE BMP and every legal PNG sample depth, transparency and Adam7.
  Sequential and progressive 8-bit greyscale, RGB and YCbCr JPEG is supported
  too; arithmetic, lossless, hierarchical, 12-bit and CMYK/YCCK JPEG is refused.
- **The format is told by content, not extension.** Both the preview and the
  desktop call `sx_image_info` and `sx_image_decode_into` with identical options:
  at most 2048 decoded pixels per side and 4,194,304 pixels in total, auto scale.
  JPEG chooses the first fitting denominator in 1/2/4/8; larger BMP/PNG sources
  are refused. For example, a 4097x17 JPEG becomes 1025x5 at scale 4. Center and
  Tile use those decoded dimensions, while Stretch fills the screen.
- **Transparent PNG and BMP pixels come out white**, not the background colour:
  the common API composites onto white, as Paint's per-format decoders do.
  Showing the colour through would need the image kept with its alpha and
  blended at paint time.
- The file is read into a section dropped once decoded, and the pixels stay
  in a section of their own, off the heap (at most 16 MiB). The file cap remains
  16 MiB plus 64 KiB. JPEG's temporary reduced component planes need at most
  three output areas in bytes (12 MiB at this budget), released on every exit;
  a progressive JPEG adds its coefficient store, sized by the source (up to
  96 MiB) rather than by this budget.
  Failed reads, planning, section allocation or decoding leave an empty image.
  See [IMAGE_FORMATS.md](../media/IMAGE_FORMATS.md) for scale/error semantics.

## The shipped wallpapers

`/system/wallpapers` on the system disk, staged from
`diskfs/system/wallpapers/` (the disk's layout: [DISK_LAYOUT.md](../fs/DISK_LAYOUT.md)).
The dialog lists `.bmp`, `.png`, `.jpg`, `.jpeg` and `.gif` files case-insensitively by name,
after "(None)"; the whole suffix is omitted from each display name. The images are
procedural and generated by `tools/gen_wallpapers.py` with fixed seeds; the
build does not run it, the BMPs are committed. Adding a wallpaper is a new
function in that script and a run of it.

Large ones are 640x400 (16:10) and meant to be stretched. Small ones are
patterns: when the user picks an image no larger than 256 pixels on either
side, the dialog switches the position to Tile; picking a large one while
Tile is set switches it to Stretch. A centred image stays centred.

**Browse...** opens the common Open dialog ([FILE_DIALOG.md](FILE_DIALOG.md))
in the current wallpaper's folder, or in the shipped wallpapers' when the
background is a colour, listing BMP, PNG, JPEG and GIF files. `wallpaper-smoke`
and `wallpaperjpeg` type a full path into its File name field. The image is
checked before it joins the list, so the list never shows something the
desktop cannot draw; a file that is not one is refused with a notice.

`./build.sh smoke wallpaper-smoke` and
`./tools/shoot.sh --scenario wallpaperjpeg --out-dir build/shots-wallpaper`
exercise mixed-case `.jpg`/`.jpeg` entries, exact JPEG tiles, the reduced
preview, and Center's 1025x5 boundaries for a 4097x17 source. Browse rejects a
JPEG with valid headers but missing EOI and accepts JPEG bytes under `.png`.
The final stretched JPEG, selected entry and preview survive a real reboot.
`wallpaperpng` remains the PNG tile regression. The launchers generate their
own constant-block RGB fixtures with `tools/wallpaper_fixture.py` and install
them only on the disposable disk; nothing is added to the shipped wallpapers
or the developer's preferences.

## The dialog

- **Desktop tab**: the monitor preview, the wallpaper list, Browse...,
  Position and Color. The colour list is the sixteen classic colours plus
  teal and the period's desktop blue; its last row, **Other...**, asks for
  any `RRGGBB`. The closed list shows the colour itself, painted over the
  name.
- **Appearance tab**: a preview of an inactive window, an active one with
  its menu and text, and a message box, drawn in the pending fonts; the
  item, its font and its size; and **Effects...**
  ([Appearance](#appearance)).
- **Settings tab**: the preview with the taskbar, the adapter, the resolution
  slider (`sxgui_trackbar`, a toolkit widget) and the colour quality, which is
  always 32 bits. On an adapter that cannot change mode the slider is
  disabled and a line says so.
- **OK** applies and closes, **Cancel** (or Esc) closes without writing,
  **Apply** writes and stays; it is enabled only while something differs
  from what the desktop shows. A new resolution is a trial, not a write:
  see below. Enter is OK, as on any property sheet, except
  while a prompt or an open drop-down list takes the keys.

## Changing the resolution

### Who does what

| Piece | Job |
|---|---|
| Kernel | `GPU_IOC_GET_CONNECTOR_PROPERTIES` says whether the adapter can change mode (`SAVANXP_GPU_CONNECTOR_FLAG_MUTABLE_MODE_SETTING`) and its limits: `max_width`, `max_height`, `max_bytes`. The `dispi` registers report their maximum (GETCAPS) and the mapped VRAM bounds the frame; virtio-gpu backs the scanout with an imported section, so its limit (2560x1600) only keeps the list finite. A plain firmware framebuffer cannot change mode. |
| `compositord` | Sizes the display section, at start, for the largest mode the session may use, and reports it in the INIT reply (`max_width`, `max_height`, protocol v7). |
| `windowd` | Serves `SAVANXP_WM_WINDOW_ACTION_SET_DISPLAY_MODE` from any main window: sets the mode through `compositord`, makes it the native mode, and lays everything out again. |
| `desktop` | Its background and taskbar follow their new size (`sxnwm_check_resize`); at start it sets the mode the user kept with `sxnwm_set_display_mode`. |
| `display` | Lists the modes, asks for one with `sxnwm_set_display_mode`, and saves it only once the user keeps it. |

### The session's largest mode

Sections are backed by physical pages when they are created, so a surface
cannot grow later without being replaced. Everything that has to cover the
whole screen is therefore allocated, when the session starts, for the
largest mode the session may switch to: the boot mode, or the adapter's
maximum capped at `SAVANXP_DISPLAY_SESSION_MAX_WIDTH` x `_HEIGHT` (1920x1200),
whichever is larger. That covers `compositord`'s display section, `windowd`'s
own surface, the desktop's background and its panels (a panel's width is the
screen's). At 1920x1200 it is about 9 MiB for each of them.

**Application windows are not.** Each gets a surface the size of the screen
when it opens, as before, because a dozen windows at the largest mode would
cost a hundred megabytes. A window opened under a smaller mode keeps its
surface after the screen grows: maximized, it stops at its old size until it
is opened again. Replacing a window's surface while it lives (a new section
sent to the client, as an owned window's is) would lift this; it needs both
client runtimes and every program that keeps its own back buffer to follow,
so it waits for a consumer that cannot live with the limit.

### The layout after a change

`set_display_mode` in `windowd` refuses a mode below 640x480 or past the
session's largest (`-EINVAL`), takes a fullscreen program out of fullscreen,
and asks `compositord` for the mode. When the adapter refuses it, or programs
another size, the previous mode is set again and the answer is `-EIO`.
Otherwise the new mode becomes the native one and `relayout_for_display`:

- resizes the background to the screen and each panel to its width,
  anchored again to its edge;
- asks every popup to close (the desktop's and the applications'), since
  each was placed against the old screen;
- refits maximized windows to the new work area and pulls every other window,
  and its restore position, back onto the screen;
- damages the whole screen.

Clients learn their new size from the surface header, as from any resize.

### Keeping it

A mode the monitor cannot show must not stick. Apply (or OK) sets the mode
and asks "Keep these settings?" with a 15-second countdown; Yes saves it,
No, Esc or the end of the countdown sets the previous mode again. Only a kept
mode is written: `display.cfg` in the user's profile, one line,
`mode=<width>x<height>`. Display Properties writes it (`sxn_settings_path`);
the desktop reads it
(`desktop_read_display_mode`) when it starts and asks for the mode if the
session booted in another. A POSIX program has the same read and save in
`subsystems/posix/userland/display_settings.c`, and the background's in
`desktop_wallpaper.c`: the desktop used them while it was POSIX, and they
stay for any POSIX program that needs them.

It is the user's setting and not the machine's because the desktop, which
applies it, runs as the user, and a system file would need elevation for
every change. `windowd` and `compositord` read no files, so neither could
apply a machine-wide one at boot without a reader of their own.

### Verified by

`tools/shoot.sh --scenario resolution` (with and without `--virtio`):
1024x768 by keyboard and Yes, the taskbar at the new width, then 800x600
left unanswered until it reverts, then a real restart (`set-action
reboot=reset`, since the harness runs QEMU with `-no-reboot`) after which the
desktop sets 1024x768 again.

## Appearance

The interface's two faces, each with a size: **Menus and window text** (the
body face: menus, dialogs, labels and the text programs draw in it) and
**Title bars** (the caption face). **Item** picks which one the lists show;
**Font** offers every TrueType file in `/system/fonts` by the name the file
gives itself, and **Size** the pixels per em the item allows. The preview
redraws in the pending faces at once; nothing else changes until Apply.

Apply (or OK) writes `appearance.cfg` in the person's profile
(`sxn_settings_path`) and asks `windowd` to tell every window
(`sxnwm_settings_changed` with `SAVANXP_WM_SETTINGS_FONTS`): the title bars,
the desktop, every running toolkit program and this sheet itself redraw in
the new faces, and a program started later reads them when it starts. The
file's format, the size limits, the 1-bit rule and what does not follow a
change are in [UI_FONTS.md](UI_FONTS.md#choosing-the-faces). When the file
cannot be written nothing is announced and Apply stays available; when
`windowd` does not answer, the sheet takes the faces itself and says the
other windows show them once they start again.

The preview opens the pending faces with `sxfont_ui_faces_open`, installs
them while it paints and puts the process's own back afterwards, so the
rest of the sheet keeps the faces on screen. The list of faces is read the
first time the tab is shown: opening every file to read its name costs a
moment the other tabs need not wait for.

`./build.sh smoke appearance-smoke` changes the body face with Notepad open
and back again, by keyboard ([UI_FONTS.md](UI_FONTS.md#choosing-the-faces)).

## Effects

The **Effects...** button on Appearance, where the period's sheet has it,
opens a modal dialog with **Show shadows under windows**, **Show shadow under
mouse pointer** (both on by default) and **Smooth edges of screen fonts**
(off by default). The dialog's OK stages the choices in the property sheet;
Cancel or Escape leaves its pending choices alone. The sheet's Apply or OK
sends the two shadows to `compositord` without restarting the session, and
saves smoothing with the fonts in `appearance.cfg`, announced like any font
change ([Appearance](#appearance); what it draws:
[UI_FONTS.md](UI_FONTS.md#choosing-the-faces)). Cancel discards pending
edits. Effects are independent of the resolution trial and do not revert
with it.

`effects-settings` is a bounded native object-port service, declared in
`include/sxn/sxneffects.h`. QUERY returns the effective flags and save status;
SET applies both flags and writes `effects.cfg` in the current desktop profile's
Settings folder. As with cursor preferences, the session currently belongs to
uid 1000 (`/users/user`); root and that user can access the service. Other
identities cannot inspect or modify the preferences. Clients verify the server
identity and time out after two seconds.

The file contains `window_shadows=0|1` and `cursor_shadow=0|1`, one per line.
Missing files, unknown keys and malformed values retain defaults for the
corresponding options. A failed save leaves the effects active for this session;
the sheet reports the failure and keeps Apply available to retry. A failed
request keeps the pending choices. No wallpaper or resolution file is rewritten
by an effects-only change.

The initial effects cover framed ordinary windows and dialogs, excluding
maximized and fullscreen windows, background and panels. Frameless popup/menu
shadows, transitions and font smoothing are not included.

`./build.sh smoke effects-smoke` exercises both checkboxes, both levels of
Cancel, all four combinations and persistence across a real restart on a
disposable image. The host `compositor-effects-test` checks exact composed
pixels, damage bounds and the hardware cursor packing limits.
