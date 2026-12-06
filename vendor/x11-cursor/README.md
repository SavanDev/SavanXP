# X.Org cursor font

`cursor.bdf` and `COPYING` are unchanged files from X.Org's
[`font-cursor-misc-1.0.4`](https://www.x.org/releases/individual/font/font-cursor-misc-1.0.4.tar.xz).
The BDF SHA-256 is `308e987d461e1458860e179467924566d7a0e1c4c7046d8abe0cb86271e6ca53`.
The separate [COPYING](COPYING) notice describes the glyphs as unencumbered.
Regenerate the portable X11 table from the repository root with:

```sh
python3 subsystems/linux/profile/cursor_font.py vendor/x11-cursor/cursor.bdf > subsystems/linux/x11/cursor_font.inc
```
