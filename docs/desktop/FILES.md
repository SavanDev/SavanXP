# Files: the file browser

`/bin/filesapp` ("Files") is the in-tree file browser, shaped after the
Windows 98/2000 Explorer without its web-view side panel. Source in
`subsystems/posix/userland/filesapp.c`, built as PIE against `libgfx2d`,
`libsxgui` and `libsxgfx`, with `file_assoc.c` (which program opens a file),
`system/gfx/mime_icon.c` and `mime_icon_large.c` (which icon a file gets,
shared with the SUN file dialog, with `mime_icon_posix.c` as their POSIX
file reader) and
`shortcut.c` (what "open" means, shared with the desktop) and `file_copy.c`
(the copy engine Paste runs, shared with `cp`). The toolbar
glyphs are drawn by `system/gfx/toolbar_glyphs/gen_icons.py`, shared with the file dialog.

This document pins how its window, views and commands work and why, and
what is planned next.
Linux ELF files inside `/system/linux/` open through the SUN Linux launcher;
see [LINUX.md](../userland/LINUX.md#l6-the-original-xeyes-on-the-desktop).
Opening files and the context menu are covered in
[`DESKTOP_ICONS.md`](DESKTOP_ICONS.md#phase-4-context-menus-in-applications)
and [`../userland/SXE_FORMAT.md`](../userland/SXE_FORMAT.md) (phase 5).

## The window

Under the menu bar (File, Edit, View, Go, Help) come three bands, each ruled
off by an etched line as in the Explorer:

1. **Toolbar** — Back, Forward | Up | Cut, Copy, Paste | Delete, Properties |
   Views. The window opens wide enough for all of it.
2. **Address bar** — the folder's path, editable.
3. **The folder** — as Large Icons or Details, down to the two-pane status
   bar (object count and total size).

### Commands

Each command is in a menu and most are on the toolbar too. Both are enabled
from one function (`filesapp_update_commands`), run whenever the folder, the
history or the selection changes, so a grey button and a grey menu item never
disagree.

| Command | Toolbar | Menu | Keys | Enabled when |
|---|---|---|---|---|
| Open / Edit | — | Item context menu | Enter opens | Open follows the selected item; Edit needs an associated editor |
| Back | Back | Go | Alt+Left | there is a folder to go back to |
| Forward | Forward | Go | Alt+Right | after Back |
| Up One Level | Up | Go, folder's context menu | Backspace | not in My Computer (from the root it goes there) |
| Cut | Cut | Edit, item's context menu | Ctrl+X | an item is selected (not "..") |
| Copy | Copy | Edit, item's context menu | Ctrl+C | an item is selected (not "..") |
| Paste | Paste | Edit, folder's context menu | Ctrl+V | the clipboard holds one file or folder |
| Delete | Delete | File, item's context menu | Delete | an item is selected (not "..") |
| Rename... | — | File, item's context menu | — | an item is selected (not "..") |
| New Folder... | — | File, folder's context menu | — | always |
| Properties | Properties | File, both context menus | Alt+Enter | always, except in My Computer with nothing selected |
| Views | Views (drops down) | View | — | always |
| Refresh | — | View, folder's context menu | F5 | always |

**History.** Going to a folder (opening one, Up, the address bar) pushes the
folder left on Back and clears Forward, as a browser does; Back and Forward
move one folder between the two. Refresh, Rename, New Folder and Delete
reload in place and record nothing. Each side keeps `FILESAPP_HISTORY_DEPTH`
(16) folders and drops the oldest. A folder that no longer exists is dropped when Back or
Forward reaches it.

**Address bar.** A text field holding its own copy of the path
(`g_address`); every folder change writes the current path back. Enter goes
to what it holds, absolute or relative to the folder shown, ignoring trailing
slashes, and returns the focus to the folder; a path that does not open says
so in the status bar and leaves the text for correcting. Esc puts the path
back instead of closing the window. While it has the focus, Backspace and
Delete edit its text instead of going up or deleting a file.

**Properties.** Of the selected item, or of the folder itself when nothing
is selected, as Explorer's File > Properties does: name, type, location and
size, and for a folder what it contains. A folder's size and contents count
only what is directly in it, not its subfolders: a recursive walk could take
long on a big tree, and the window would hang meanwhile. A file has instead
an **Executable** box (Attributes): ticked when any execute bit is set; OK
sets execute wherever the file may be read (for the owner alone when nobody
may), or clears every execute bit, with `chmod`. It is greyed unless the
caller owns the file or acts as the system, and on a volume that records no
permissions (FAT), where there is nothing to set.

## My Computer

Files opened with no folder (the Start menu's Files) shows **My Computer**:
the user's folder and one icon per mounted volume, grouped as Windows XP's
My Computer shows them, without the web-view panel. A folder given on the
command line still opens that folder.

- **Groups.** Large Icons puts the user's folder under *Files Stored on This
  Computer* and the volumes under *Hard Disk Drives*, each group under a
  header ([below](#groups)); a group with nothing in it is not shown.
  Details list the same entries with no headers, the user's folder first.
  Removable storage gets its group when the kernel can tell a removable
  volume (removable media roadmap, O1).
- **The user's folder.** "<name>'s Documents", named after the profile
  folder (`/users/user` gives "user's Documents"), as XP lists "Documents of
  <user>". It opens the profile; its Properties are the folder's. It is
  missing when there is no profile folder, as for the system.
- **Where the list comes from.** POSIX `storage_snapshot`
  ([DISK_MANAGEMENT.md](../userland/DISK_MANAGEMENT.md#why-calls-not-devdiskn)),
  read on every load and Refresh: each device with a mount point. The EFI
  System Partition mounted at `/boot` is left out, as Windows hides it; it is
  the firmware's. Volumes are sorted by mount point, so the root comes first.
- **Names.** A volume is named by its label, else "Local Disk", with the
  mount point in brackets where Windows puts the drive letter:
  `Local Disk (/)`, `Data (/mnt/data)`. Details show its capacity in the Size
  column and "Local Disk" as its type; the status bar says how many volumes
  and "My Computer".
- **A place, not a folder.** Its "path" is the text `My Computer`, kept in
  `g_current_path`, the history and the address bar like any folder. A real
  path starts with `/`, so none can be mistaken for it; typing "My Computer"
  in the address bar (any case) goes there. Up from `/` goes to My Computer,
  as Up from `C:\` does; in My Computer, Up is disabled.
- **What a volume takes.** Open (Enter, double click) goes to its mount
  point. Its context menu (and the user's folder's) has only Open and
  Properties; a volume's give its name, type, mount point, capacity and free
  space. Cut, Copy, Paste, Delete,
  Rename and New Folder are disabled there: a volume is not a file, and
  nothing is pasted into My Computer. The folder menu keeps only Refresh.
- **Icons.** `drive-harddisk` from `/icons`, house art next to
  `drive-optical` and `drive-removable-media`, which wait for discs and
  sticks to be mounted ([`assets/README.md`](../../assets/README.md#file-type-icons)).
  A missing icon file falls back to the folder's.

### Toolbar widgets

The toolbar is ordinary SXGUI widgets with flags, so `struct sxgui_widget`
keeps its layout:

- `sxgui_toolbar_button` — a `SXGUI_BUTTON` with `SXGUI_FLAG_TOOLBAR`: flat,
  a one-pixel raised edge under the pointer and a sunken one while pressed,
  its 20x20 glyph (`SXGUI_TOOLBAR_ICON_SIZE`, read from `item_icons[0]`) over
  its caption. Disabled, the glyph is drawn as its embossed silhouette, as
  Windows draws a toolbar's disabled image from its mask, so each glyph must
  read by its shape alone. `SXGUI_FLAG_DROPDOWN` adds the small arrow of a
  button that opens a menu (Views opens it with `sxgui_context_menu_open`).
- A toolbar button never takes the focus, and pressing one leaves the focus
  where it was: Delete acts on the selection of the list that keeps the
  focus.
- `sxgui_separator` — a label with `SXGUI_FLAG_SEPARATOR`: an etched line,
  vertical between button groups and horizontal between bands.

All buttons share the widest one's width (`sxgui_toolbar_button_width`), as
in the Explorer. Buttons that do not fit a narrow window are hidden, not
squeezed.

The glyphs are embedded rather than shipped as `.sxicon` files, like the
media player's: ten 20x20 images are about 16 KiB, shared only with the
file dialog.

## Cut, Copy and Paste

The formats and the rules below are `system/shell/file_paste.c`, shared with
the desktop, which cuts, copies and pastes its icons the same way
([DESKTOP_ICONS.md](DESKTOP_ICONS.md#cut-copy-and-paste)), so either one
pastes what the other copied.

**What goes on the clipboard** ([`CLIPBOARD.md`](CLIPBOARD.md)). Copy and
Cut write three formats at once through the toolkit
(`sxgui_clipboard_set_formats`): `text/uri-list` with the entry's
`file://` URI (percent-encoded, CRLF-ended, RFC 2483), its path as plain
text so a text editor pastes the path, and
`application/x-savanxp-drop-effect` holding `copy` or `move`, which is
Windows' `Preferred DropEffect`. Paste reads the URI list; a list naming
more than one item is refused for now (Files selects one item at a time),
and a URI with another host, another scheme or a `%00` is not taken.

**Paste** goes into the folder shown:

- A **copy** takes a free name: the item's own, else "Copy of ...", then
  "Copy (2) of ..." and on, as the Explorer names a copy in the same folder.
  The Explorer asks before replacing in another folder; Files never
  replaces.
- A **move** (what was cut) keeps the name, and a name already taken in the
  folder is refused. Pasting into the folder it came from does nothing. On
  one volume `sxn_rename_noreplace` checks for a free name in the same operation
  as the rename. Across volumes (`EXDEV`) it is a copy, and the
  originals are removed only once all of it has been copied, so nothing is
  ever in neither place. A finished move empties the clipboard, as Windows
  does: what was cut is no longer where the clipboard says.
- A folder copied or moved into itself is refused before anything is
  touched.

**The cut entry is drawn faded**: its icon at half opacity in both views.
It stays faded while the clipboard's `sequence` is the one Cut left; a slow
tick (`FILESAPP_IDLE_TICK_MS`, 500 ms) reads the sequence, so the fade goes
away when anything else is copied, by any program, and Paste is enabled or
disabled the same way. The fade is two pre-faded bitmaps handed to the
widget through `item_icons`, not a toolkit feature: a per-item flag would
have changed `struct sxgui_widget`.

### Dragging

A press on an entry and a move of more than four pixels with the button
held (`FILESAPP_DRAG_DISTANCE`) drags the entry to another program
([`DRAG_AND_DROP.md`](DRAG_AND_DROP.md)): its URI as `text/uri-list` and its
path as plain text, the formats Copy writes, allowing copy and move. Notepad
opens a file dropped on it, and a Win32 window that takes files gets
`WM_DROPFILES`. The status bar says when the drop was taken.

Files is a target too. A file dropped on a folder's row goes into that
folder (`..` is the parent); dropped anywhere else on the list, into the
folder shown. It moves when the source allows a move (the desktop's icons
and Files itself do), and is copied otherwise. While the drag is over the
list the status bar says what a release would do ("Move to 'Desktop'");
there is no highlight on the row. A drop runs the paste path, the copy
engine with its progress dialog, as Paste does. Nothing is taken in My
Computer, while a dialog is up or a copy runs, nor an entry over itself or
over the folder it is already in.

### The copy engine and the progress dialog

`file_copy.c` (in `system/shell/`, shared with the desktop:
[The shell's data and its I/O](DESKTOP_ARCHITECTURE.md#the-shells-data-and-its-io))
copies a piece at a time: `file_copy_step` does one directory
entry or one 16 KiB buffer and returns. A copy walks the source twice, once
to count its items and bytes so the bar has a total, once to copy. The
same engine runs `cp`, which calls it to the end with `FILE_COPY_MERGE`
(fill an existing folder, overwrite files) and `FILE_COPY_KEEP_GOING` (report
a failed entry and go on). Endpoint and ancestor checks use vnode identity.
A directory read error stops Files. During a recursive copy, `cp` can still
copy siblings of an unreadable subdirectory and reports failure on exit.
A file is created with its source's permission bits, except from a volume
that records none (`savanxp_volume_flags` without
`SAVANXP_VOLUME_RECORDS_OWNERS`: FAT, whose files all report 0644): there an
ELF image's copy also gets execute where it may be read, so a program copied
off a stick runs, and anything else keeps 0644.
A cross-volume move records each pair of
copied entries and their revisions. It flushes the destinations, then removes
the recorded sources child first. The kernel checks both revisions at removal.
A changed or replaced entry stops the move, and a newly arrived child keeps
its parent nonempty. Files already moved remain at the destination.

Paste runs the operation inside the click for up to
`FILESAPP_DIALOG_DELAY_MS` (500 ms), so a small one never flashes a dialog.
If it is not done by then, the **progress dialog** opens, Windows 2000's
shape without its animation: the title "Copying..." or "Moving...", the
file being copied, "From '<folder>' to '<folder>'", the bar, and
"N Seconds Remaining" once a second of work gives something to estimate from,
next to Cancel. From then on the frame's tick drives it, 40 ms of copying per
16 ms tick (`FILESAPP_WORK_SLICE_MS`), so the dialog repaints and Cancel
answers while it runs.

**The dialog is modal**: the toolkit has no other kind, so the Files window
waits for the paste, where the Explorer copies on a thread of its own and
stays usable. **Cancel**, Esc or the dialog's X stop the copy, remove the
partial file that Files created if it still has the last revision Files wrote,
and keep what was already copied; the status bar says how many of how many items were. **A failure**
does the same and opens a message with what failed and why; for a move whose
copy completed but whose originals could not all be removed, it says so.
Closing the window in the middle of a paste cancels it the same way.

The animation (pages flying between two folders) waits for an image widget
in the toolkit and art of our own; Windows' is a Microsoft resource.

## Views

The folder is shown in one of two views, picked from the View menu (the
checked item is the current one):

- **Large Icons** — the default, as Windows 98's Explorer opens a folder. A
  grid of 32x32 icons with the name under each, in up to two lines. It has
  no ".." entry, as Explorer's icon view has none: Up One Level and
  Backspace go up.
- **Details** — the Name / Size / Type list with 16x16 icons and column
  headers, with ".." first outside the root.

In both, a folder opens with **nothing selected**, a click on the
background clears the selection, and the first arrow key selects the first
item (End the last). Enter, Delete and the keyboard's context-menu key do
nothing for an item when none is selected; the latter opens the folder's
menu instead.

The choice is saved in the user's profile as `filesapp.cfg` (one line,
`view=icons` or `view=details`; anything else is Large Icons) and applies
to every Files window opened afterwards. A disk that refuses the write only
loses the preference.

### One widget, two kinds

Both views are the same `sxgui_widget`: Files changes its `kind` between
`SXGUI_LISTBOX` and `SXGUI_ICONVIEW` and points `item_icons` at the array of
the matching size. The icon view reads the listbox's own fields:

| Field | Listbox | Icon view |
|---|---|---|
| `items` | the rows, cells split by `SXGUI_COLUMN_SEPARATOR` | only the first cell (the name) |
| `item_icons` | 16x16, `SXGUI_LISTBOX_ICON_SIZE` | 32x32, `SXGUI_ICONVIEW_ICON_SIZE` |
| `value` | selected row | selected item |
| `scroll` | first visible row | first visible row **of the grid** |

The selection may be empty (`value` -1) because Files sets
`SXGUI_FLAG_EMPTY_SELECTION` on the widget. The flag is opt-in so that the
other listboxes (Task Manager's, for one) keep a selection always.

The widget's items are built from `g_entries` for the view shown
(`filesapp_bind_list`): Large Icons leaves out "..", and in My Computer it
adds the group headers. `g_item_entry` says which entry each item is (-1 for
a header), and `filesapp_entry_of` / `filesapp_item_of` convert. Everything
keyed on an entry (Open, the context menu, Rename, Delete) goes through that
conversion, so it does not depend on the view. The item icons are copied
from the entry's of the view's size, again whenever they change (the cut
fade). On a switch the
selected entry stays selected if the new view shows it (a selected ".."
ends with nothing selected in Large Icons), and `scroll` is reset to 0
because its unit changes.

Two reasons for a new widget kind rather than a grid drawn inside Files, as
Program Manager and Paint draw theirs:

- `struct sxgui_widget` is shared by every program through `libsxgui`, and
  its layout must not change. A new `kind` appended to `enum sxgui_kind`
  reusing existing fields adds nothing to the struct.
- Hit testing, keyboard, wheel, the embedded scrollbar and focus come from
  the toolkit, exactly as for the listbox, instead of being rewritten in the
  app.

### The icon view's grid

The cell is the desktop's (`SXGUI_ICONVIEW_CELL_WIDTH` = 76 px, the same as
`VIEW_CELL_WIDTH` in `desktop_view.c`), and the name wraps the same way: at
most two lines of 72 px, cut at a space when one fits, a word too long cut
by characters, `...` when the rest does not fit. A folder therefore looks
alike in Files and on the desktop. The cell height follows the font (two
label lines).

- Items flow left to right, then down; the number of columns follows the
  window's width.
- The scrollbar appears when the rows do not fit **without** it. The bar
  narrows the grid, which can only add rows, so the decision cannot flip
  back once the bar is there.
- A selected item has its icon tinted half and half with the selection
  colour (as the desktop and Windows draw it) and its name on the selection
  colour, with the focus rectangle around the name while the view has focus.
- Only the icon and the name are hit targets; the rest of the cell is
  background. A click there clears the selection (with
  `SXGUI_FLAG_EMPTY_SELECTION`; without it the selection stays), and a right
  click there opens the folder's menu.
- Keys: arrows move in two dimensions (Down from a row with nothing under
  it stays put; Up from the first row does not wrap), Page Up/Down move a
  screenful of rows, Home/End go to the ends, Enter opens. The wheel moves
  one grid row per tick, not the listbox's three rows.

`sxgui_listbox_row_at` answers the item under a point for both kinds, and
`sxgui_iconview_item_rect` gives an item's cell, which Files uses to open
the keyboard's context menu (Shift+F10, Menu key) under the selected icon.

### Groups

An item whose text starts with `SXGUI_GROUP_HEADER` (byte `0x1E`, the
record separator; `SXGUI_GROUP_HEADER_TEXT "Title"` in C) is a group's
header in the icon view, as in Windows XP's grouped views:

- It takes a row of its own, lower than a row of icons: its title (drawn
  bold, by drawing it twice a pixel apart) over a rule in the selection
  colour across two thirds of the row. The items after it start a new row.
- It is never selected or hit, and the keys go over it: Left and Right step
  through the items, Up and Down go to the item row above or below, to the
  same column or that row's last item when it is shorter, Page Up/Down do
  that a screenful of times, Home/End go to the first and last items.
- `scroll` counts the rows of both kinds. The scroll that shows the
  selected row whole is searched for, since rows differ in height, and
  reaching a group's first row from below brings its header into view.
- The listbox does not draw headers; a program gives them to the icon view
  only, as Files does.

The marker is in the item's text rather than in a flag because
`struct sxgui_widget` must not change, and no file name starts with that
byte in practice. An icon view without headers keeps the arithmetic grid
above, untouched; the grouped one walks the items in order, which costs
O(n) per question and is meant for short lists like My Computer.
`tests/host/sxgui_iconview_test.c` (`sxgui-iconview-test`) checks the rows,
hits, keys and scrolling with headers, and the plain grid without them.

## Icons by size and their RAM

`mime_icon` resolves a file to an icon name through `/system/mimeicon.ini` and
loads the pixels from `/icons/<name>.sxicon`, which carries both 16x16 and
32x32. Each size has its own cache of `MIME_ICON_CACHE_ENTRIES` slots with no
eviction (the catalogue fits by design):

| Cache | Per icon | Total BSS | Where |
|---|---|---|---|
| 16x16 (`mime_icon_small`) | 1 KiB | 12 KiB | `system/gfx/mime_icon.c` |
| 32x32 (`mime_icon_large`) | 4 KiB | 48 KiB | `system/gfx/mime_icon_large.c` |

The large cache is in a file of its own on purpose. The desktop links
`mime_icon.c` for the icon *names* but draws its own 32x32 copies, and BSS
is resident RAM per process. `--gc-sections` cannot drop the large cache
from it: a PIE program links with `--export-dynamic`, so every global
function is exported and kept, along with everything it references. Only
programs that draw large icons list `mime_icon_large.c` in their sources.

## Verification

- `./build.sh smoke filesapp-smoke` runs `filesapp --selftest`: the
  association and icon policies, and probes that resolve both icon sizes
  (`FILESAPP SMOKE mimeicon ... resolved=N large=N`).
- `./tools/shoot.sh --scenario files` opens Files (Large Icons), moves the
  selection, switches to Details and asserts the column headers, then opens
  `/bin` as Large Icons and presses End, which must scroll the grid.
- `./tools/shoot.sh --scenario filestoolbar` checks that Back starts
  disabled, types `/bin` in the address bar, then follows Back, Forward and
  Up by their toolbar buttons, opens a file's Properties (the Attributes
  row), then the folder's, and picks Details from the Views button.
- `./tools/shoot.sh --scenario filesmenu` right-clicks an icon's name for its
  context menu, then switches to Details to measure the folder menu against
  the Type column.
- `filesapp --selftest` also runs the copy engine on a scratch tree in
  `/tmp`: counting and copying a tree byte for byte, the free names, a
  folder into itself, an existing target, a cancel that leaves no half file,
  a move that is a rename, and a move across volumes (into the in-memory
  tree) that copies and then removes; copies from `/boot`'s FAT, where the
  kernel's comes out 0755 and `limine.conf`'s 0644; the Executable box's bits,
  set on an own file and greyed on FAT; and the URIs: encoding, decoding,
  `localhost`, refused schemes and hosts, and lists.
- `./tools/shoot.sh --scenario filesclipboard` copies `/bin` with Ctrl+C,
  pastes it into the profile, asserts the progress dialog, cancels it with
  Esc, then cuts an entry and pastes it into its own folder.

- `filesapp --selftest` also checks My Computer: volume names, capacities
  past 32 bits, the live list (the root first, with its space; `/boot`
  absent), printing each volume (`FILESAPP SMOKE computer volume ...`), and
  the groups (each entry under its header, items mapped back to entries, no
  headers in Details).
- `./tools/shoot.sh --scenario filescomputer` opens Files with no folder,
  asserts My Computer, both group headers and `Local Disk (/)` with Up
  disabled, reaches the disk past a header with Down and opens the root,
  comes back with Up, opens the profile from the user's folder, opens the
  volume's Properties (Capacity, Free space) and checks Details: no headers,
  and the Type column. The other Files
  scenarios start in the profile by name (`filesapp /users/user`).

The visual scenarios assume a 1280x800 session: their pointer mapping and
text search are sized for it. A disk image whose profile saved another
resolution (`display.cfg`) has to be run without that file.

## Roadmap

Toward the Windows 98/2000 Explorer, in this order. The web-view side panel
is out of scope for now.

1. **Large Icons view** — done.
2. **Toolbar, address bar, history and Properties** — done. Not yet: the
   drop-down lists of recent folders on Back and Forward, and the address
   bar's drop-down of parent folders.

3. **A clipboard with formats** — done. The device side
   ([`CLIPBOARD.md`](CLIPBOARD.md)): `/dev/clipboard` holds a set of named
   formats replaced whole, and copying files offers `text/uri-list` next to
   the paths as plain text, so Notepad pastes them. Chosen over a tagged text
   payload (a marker line, then one path per line), which any other program
   would paste as text with the tag, and which a text starting with the tag
   would fake. The toolkit reaches the formats from either subsystem
   (`sxgui_clipboard_set_formats` and the rest,
   [`PLATFORM_GRAPHICS.md`](PLATFORM_GRAPHICS.md#the-clipboards-formats)).
4. **Cut / Copy / Paste** — done ([above](#cut-copy-and-paste)), one item
   at a time. Not yet: selecting and pasting several items, the progress
   dialog's animation, and a copy that leaves the window usable.

### Pending

- **Removable drives in My Computer.** The *Devices with Removable
  Storage* group, and groups in Details. Discs and sticks, with the
  `drive-optical` and `drive-removable-media` icons already drawn, appear
  once the
  [removable media roadmap](../roadmaps/open/REMOVABLE_MEDIA_ROADMAP.md) mounts
  them.

5. **Recycle Bin.** Delete moves to a per-user bin instead of removing:
   the item goes into a folder in the profile together with a record of its
   original path and the time, so it can be put back. The bin needs a view
   (Restore, Empty Recycle Bin, Delete for good) and an icon on the desktop
   that shows whether it is empty. Moving to it across volumes is the copy
   of step 4. With it, deleting a folder that is not empty stops being
   refused ([`DESKTOP_ICONS.md`](DESKTOP_ICONS.md) refuses it today because
   nothing could bring it back), on the desktop and in Files alike.

**Undo** comes after both: it needs an operation log (what was moved,
renamed or deleted, from where), and undoing a delete needs the Recycle Bin
to take the item back from.
