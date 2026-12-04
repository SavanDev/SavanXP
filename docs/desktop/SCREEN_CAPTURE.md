# Screen Capture

Press **Print Screen** to capture the whole graphical display. Press
**Win+Shift+S** or choose **Start → Settings → Screen Capture** to drag a
rectangle over a frozen image of the desktop. Release the left button to
accept the region or press **Esc** to cancel. A drag with no area leaves the
selector open for another attempt.

**Save Capture As** proposes a timestamped name in the user's profile.
Choose a destination and save a 24-bit BMP. Cancel closes the capture tool.
A failed save keeps the capture available for another attempt. The saved
image excludes the pointer and selection outline. In composited fullscreen
it uses the resolution active when the capture began.

## Desktop integration

`windowd` owns the capture hotkeys and selection input. Start closes both
menus before the trusted desktop requests a region. `windowd` commits that
scene before asking `compositord` to freeze it. An elevation prompt takes
priority and dismisses any selector in progress. Leaving the session or
changing the display mode also cancels selection.

`compositord` paints the current scene into an on-demand private buffer
with its existing layer painter. It draws the selection over the scanout
and exports clean pixels only on the window manager connection. `windowd`
passes the exported section to a SUN save utility running as the desktop
user. The utility uses the common Save As dialog and writes a temporary
file beside the destination before replacing it with a completed BMP.

`./build.sh smoke screen-capture-smoke` drives the two shortcuts and the
Start entry in a real desktop session. It reads BMP dimensions and pixels
from the saved files. The same scenario runs with `--virtio`.
