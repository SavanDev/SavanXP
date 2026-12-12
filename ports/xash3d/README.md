# Xash3D FWGS

The [port](../../docs/roadmaps/open/XASH3D_ROADMAP.md#step-2--the-engine-with-ref_soft-and-a-savanxp-backend)
builds the Xash3D dedicated server, HLSDK Portable's Half-Life game DLL,
and Xash3D's filesystem and software renderer modules for amd64 SavanXP POSIX.
`UPSTREAM` pins the source archives by revision and SHA-256. The archives and
built files are kept under `build/ports/xash3d/`.

```sh
./build.sh build
./ports/xash3d/build.sh
./build.sh smoke xash3d-module
./build.sh smoke xash3d-filesystem
```

The standalone build installs the probe as `/bin/xash3d-probe` and the module
as `/games/xash3d/valve/dlls/hl_savanxp_amd64.so`. Use `--no-install` to
produce the files without updating the SxFS image. The probe loads the module
with `dlopen`, checks C++ destructor registration from the module's
constructors, resolves `worldspawn` with `dladdr` and calls the real
`GameDLLInit` with the engine callbacks it needs for initialization. The
smoke scenario checks that the probe exits successfully.

The build also installs `/games/xash3d/filesystem_stdio.so` and
`/bin/xash3d-fsprobe`. The filesystem smoke uses synthetic data and verifies
the filesystem interface, game metadata, case-insensitive lookup of a loose
file and the contents of a PAK entry. For a staged `valve/` tree, the probe
takes the absolute path of its parent and one or more game-relative paths and
prints the size and FNV-1a hash of each file it reads.

```sh
/bin/xash3d-fsprobe /games/xash3d maps/c0a0.bsp
```

The modules use a small C++ ABI runtime that uses the program's allocator and
runs module destructors on normal process exit.

## Software renderer

`/bin/xash3d-refprobe` loads `/games/xash3d/ref_soft.so` and draws three
color swatches in a POSIX window. The desktop smoke verifies the swatches in
QEMU's framebuffer, then checks captured pointer input with the probe's
`--capture` mode. It uses no Half-Life files.

```sh
./build.sh smoke xash3d-renderer
```

Run `start /bin/xash3d-refprobe` from the SavanXP Command Prompt to display
the same test frame.

## Graphical client

To install the client and game assets on the persistent disk, point the port
installer at your unpacked Half-Life `valve` directory.

```sh
./build.sh build
./ports/xash3d/build.sh --valve /path/to/valve
./build.sh run
```

Start Xash3D from Start > All Programs > Games, or run this from the
SavanXP Command Prompt.

```sh
start /bin/xash3d-client
```

`--valve` installs data under `/games/xash3d/valve`. The client build adds
`/games/xash3d/valve/extras.pk3`, packed from Xash3D's pinned `xash-extras`
by `extras.py`: the engine's menu images (the main menu's minimize and close
buttons among them), fonts and data, without the touch controls and logos,
which SavanXP may not or need not ship
([provenance](../../docs/third-party/THIRD_PARTY_PROVENANCE.md#xash3d-extras)). Sounds are installed
loose under `valve/sound` on an SxFS v3 image, which allocates inodes as it
needs them, and a `savanxp-sounds.pak` from an earlier install is removed.
On a v2 image, whose 4096-entry inode table cannot also hold Half-Life's
3000 or so sounds, they are still packed into that PAK. The installer creates
`/users/user/games/xash3d/valve`. When that profile directory exists and no
`-basedir` is given, the client uses it as the writable game tree, mounts
`/games/xash3d` read-only and loads `/games/xash3d/ref_soft.so`. Settings and
saves persist across builds and installs.

Use `--client` when you only need the client binaries. Without the profile
directory, the client uses `/games/xash3d` as a writable game tree. For
another tree, use `-basedir`. A renderer next to that tree's `valve`
directory takes precedence over the installed one, and `-ref` accepts an
absolute path.

The client uses software rendering by default and captures relative mouse input during
gameplay. It plays the engine's mix through `audiod`, or straight to
`/dev/audio0` when no daemon holds the device, and declares itself to the
daemon as `xash3d-client`. An output thread sends the mix in 10 ms slices, because
audiod's pipe holds about 40 ms and one engine frame can last longer. MP3 and
Ogg music, voice chat, HTTP downloads and legacy GoldSrc authentication are
pending.

The client smoke runs the same installer on an isolated SxFS copy. It starts
the client without directory arguments, loads `c0a0`, checks the save and
restore in the writable profile, and verifies that the installer preserved
the profile's settings file. It also checks that `extras.pk3` holds the
main menu's buttons, that the client is listed under Games in All Programs
and the dedicated server is not, and records QEMU's HDA output to
`client.wav` to check that the game is audible. It powers the guest off
with the power button before it reads the disk, so the save is on it. Serial output,
screenshots and the recording are kept in `build/smoke-logs/`.

```sh
SAVANXP_XASH3D_VALVE=/path/to/valve ./build.sh smoke xash3d-client
```

## OpenGL renderer

The client also installs `/games/xash3d/ref_gl.so`, Xash3D's OpenGL
renderer. Select it with `-ref gl`, or with `r_refdll gl` in the console
followed by a restart:

```sh
start /bin/xash3d-client -ref gl
```

The renderer resolves every GL call through the engine's `GL_GetProcAddress`.
The client answers that from `libsxgl.so.0.4`, which it maps with `dlopen`
only when a renderer asks for a GL context, so `ref_soft` never loads it. The
SxGL context draws into the window surface, and each `GL_SwapBuffers`
presents the rectangle SxGL reports as written. The context uses the GPU
under virgl. `-sxglsoft` creates a software context instead, so a frame can
be compared with `ref_soft` without depending on the host's driver. SxGL
reports its GL errors to the console as `SxGL: ...` lines.

`ref_soft` stays the default. Upstream tries `gl` first when it is compiled
into the renderer list, so the engine is built without it until `ref_gl`
matches `ref_soft` frame for frame ([roadmap, step 3](../../docs/roadmaps/open/XASH3D_ROADMAP.md#step-3--ref_gl-on-sxgl)).
```sh
SAVANXP_XASH3D_VALVE=/path/to/valve ./build.sh smoke xash3d-client-gl
```

The smoke runs the client smoke's checks under `-ref gl -sxglsoft`. It also
checks that the renderer loaded, OpenGL 1.1 was enabled, and the first SxGL
frame reached the window.

`xash3d-refcompare` checks that `ref_gl` draws the same scene as
`ref_soft`. In one boot it starts `c1a0` with each renderer, takes the
engine's `screenshot` of the starting view after the same pause, and
compares the two frames. The renderers light the world differently by
design: `ref_gl` scales lightmaps by `2^(1/lightgamma)` and, with
`gl_overbright` (on by default), blends them at twice the texture's
colour, so its frame measures 1.64 times as bright. The comparison is
therefore the correlation of each colour channel at a quarter of the
resolution, which a gain leaves alone. Each channel must reach 0.90, and the
same frame shifted 16 pixels or with red and blue swapped must not. The
frames and their difference are kept in `build/smoke-logs/`.

```sh
SAVANXP_XASH3D_VALVE=/path/to/valve ./build.sh smoke xash3d-refcompare
```

## Dedicated server

With a writable game tree under `/games/xash3d/valve`, run the following in
SavanXP. Use `-basedir` to select another directory containing `valve` and its
SavanXP game DLL under `valve/dlls/`.

```sh
/bin/xash3d-dedicated +sv_lan 1 +map c0a0
```

The server listens on IPv4 UDP port 27015 by default. Use `-port` for another
fixed port and `-ip` for a specific numeric IPv4 bind address. The POSIX
stack currently limits UDP payloads to 1 KiB. Host names resolve to IPv4
through the runtime's `getaddrinfo`. IPv6, HTTP downloads and XRCON are pending. The smoke covers map activation and server discovery.
Joining with a client and running a session are future checks.

The host smoke takes your own unpacked Half-Life `valve/` directory. It copies
the files used by the map and `sound/` to a disposable copy of the image:
the sounds loose on v3, packed into one PAK on v2, as the installer does. The host sends a UDP server-info query
and verifies the map and dedicated-server mode.

```sh
SAVANXP_XASH3D_VALVE=/path/to/valve ./build.sh smoke xash3d-dedicated
```
