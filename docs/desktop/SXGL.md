# SxGL — what it implements, call by call

SxGL is the platform's 3D rasterizer: an implementation of OpenGL
fixed-function, in software and on the GPU. Why it exists, why it sits beside
SxGFX and not on top of it, and how it was built are in
[SXGL_ROADMAP.md](../roadmaps/done/SXGL_ROADMAP.md). It was built as a subset
of OpenGL 1.1 shaped by its consumers, and is now OpenGL 1.1 complete, every
entry point and token, on both backends; the versions after it are
[SXGL_VERSIONS_ROADMAP.md](../roadmaps/open/SXGL_VERSIONS_ROADMAP.md). This
document is the reference: what is in, the pixel format, and where SxGL
differs from the specification where it is free to.

| | |
|---|---|
| Headers | `include/GL/gl.h` and `include/GL/glext.h` (OpenGL), `include/sxgfx/sxgl.h` (the context) |
| Source | `system/gfx/sxgl.c`, `sxgl_list.c`, `sxgl_procs.c` (runtime group `gl` in `units.txt`) |
| Library | `/lib/libsxgl.so.0.4` |
| Host tests | `tests/host/sxgl_test.cpp`, `./build.sh smoke sxgl-test`; `tests/host/sxgl_conformance_test.cpp` |
| Consumers | `/bin/gears` (POSIX), `/system/nightwood.sxe` (SUN), `/system/sxgldiag.sxe` (SUN, [SXGL_DIAG.md](SXGL_DIAG.md)) |

## Where it lives and who presents

SxGL is platform code, like SxGFX and SXCHROME
([PLATFORM_GRAPHICS.md](PLATFORM_GRAPHICS.md)). The rasterizer makes no system
call: it asks the runtime for `malloc`, `free`, `memset`, `memcpy` and libm, and
nothing else, so the same object links into POSIX programs, SUN programs and
the host test. The GPU backend (below) is the exception, and it is fenced into
one file, `system/gfx/sxgl_gpu_device.c`, which uses the native object calls
every subsystem may make; the host test links a stand-in with no device.

It is part of the static user runtime (group `gl`), the way libm is, and every
in-tree program can call it. The userland links with `--gc-sections`, so a
program that never calls `gl*` carries none of it. An external program built
with `tools/build-user.sh --sse` gets it too; without `--sse` it does not,
because the rasterizer is floating point.

It is also a library, `libsxgl.so.0.4`, for SUN and POSIX alike: an in-tree
program maps it with `DEPENDS libsxgl` (its runtime then leaves the `gl` units
out), an external one with `--pie --needs libsxgl.so.0.4` or with `dlopen`. It
asks the program for its C library and libm and nothing else; the GPU
backend's device calls are inline system calls.

A program written for OpenGL includes `<GL/gl.h>`, which declares exactly the
entry points implemented, and resolves them by name with
`sxgl_get_proc_address`, as `ref_gl` and most renderers do. One table,
`system/gfx/sxgl_procs.c`, answers that lookup and builds `GL_EXTENSIONS`, so
an extension cannot be advertised without its entry points. `GL_VERSION_1_1`
is defined: every 1.1 call is there. `sdk/glsmoke` (`./build.sh smoke
gl-smoke`) maps the library with `dlopen` and draws the same frame as SxGL
linked into the program; `sunlibtest` maps it from SUN.

**SxGL never presents.** `sxgl_swap_buffers` returns the rectangle written
since the previous swap and starts a new frame; the program presents that
rectangle through its own subsystem:

```c
/* POSIX */
sxgl_swap_buffers(gl, &damage);
gfx_present_region(&gfx, gfx.pixels, damage.x, damage.y, damage.width, damage.height);

/* SUN */
sxgl_swap_buffers(gl, &damage);
rect = (struct savanxp_gpu_dirty_rect){damage.x, damage.y, damage.width, damage.height};
sxnwm_submit_rects(&wm, &rect, 1);
```

That keeps the rule of the roadmap — no second present path — true by
construction: SxGL has no way to reach the compositor.

## The context (SxGL's WGL)

| Call | Does |
|---|---|
| `sxgl_context_create(bitmap)` | A context over the caller's `sx_bitmap` (`BGRX8888` or `BGRA8888`). The pixels stay the caller's; the context allocates its depth and stencil buffers at the same size. Viewport and scissor start as the whole bitmap. |
| `sxgl_context_resize(ctx, bitmap)` | After a window resize: new bitmap, depth and stencil buffers reallocated and cleared, viewport and scissor reset to the whole bitmap. Between frames only. Fails (and keeps the old size) when out of memory. |
| `sxgl_context_create_ex(bitmap, flags)` | The same, choosing the backend. `sxgl_context_create` (flags 0) takes the GPU when the machine has a 3D device; `SXGL_CONTEXT_SOFTWARE` never touches it. |
| `sxgl_context_backend(ctx)` | `SXGL_BACKEND_GPU` or `SXGL_BACKEND_SOFTWARE`: what the context draws with right now. |
| `sxgl_make_current`, `sxgl_get_current` | One current context per process; SxGL is single-threaded. |
| `sxgl_swap_buffers(ctx, &damage)` | See above. |
| `sxgl_set_debug_sink(ctx, fn, user)` | The debug layer: every error is reported at the call, by name and with the reason (`glTexImage2D: GL_INVALID_VALUE (size is not a power of two up to 1024)`). `glGetError` keeps GL's sticky semantics either way. Programs route it to the serial line (POSIX) or `sxn_log` (SUN). |
| `sxgl_get_stats`, `sxgl_reset_stats` | Triangles submitted and rasterized, fragments written: the numbers behind triangles per second. |
| `sxgl_get_proc_address(name)` | An OpenGL entry point by name, as `wglGetProcAddress` returns one: every function `<GL/gl.h>` declares and those of each advertised extension; NULL for anything SxGL does not implement. Needs no current context. |

### The GPU backend

On a machine with virgl (QEMU's `virtio-vga-gl`, `./build.sh run --gl`) every
context draws on the GPU unless made with `SXGL_CONTEXT_SOFTWARE`. It keeps
SxGL's transform, lighting and fog-factor code on the CPU and hands clip-space triangles to the host GPU, which
clips, culls, rasterizes, tests alpha, stencil and depth, blends and applies fog. The
image lives on the host until `sxgl_swap_buffers` (or `glFinish`) copies the
damaged rectangle into the caller's bitmap, so the program presents exactly as
before. **The image is in the bitmap only after `sxgl_swap_buffers` or
`glFinish`**, as GL promises and no more: a program that reads its colour
buffer mid-frame calls `glFinish` first (Nightwood's selftest does). The design
and the order of work are in
[VIRGL_ROADMAP.md](../roadmaps/open/VIRGL_ROADMAP.md).

- **The two backends agree to the edge pixel.** The shaders interpolate colour
  and fog linearly in screen space, as the software spans do. `sxgltest`
  (`./build.sh smoke sxgl-gpu-test --gl`) draws scenes with both (state,
  textures, lighting, mipmaps, points and lines, polygon offset, colour
  masking, stencil, bitmaps, pixel rectangles, and texture coordinates) with a
  tolerance of 6 per channel. The state, texture, lighting, mipmap and texture
  coordinate scenes allow 0.5% of pixels
  past that tolerance. The scenes for points and lines, polygon offset, colour
  masking, stencil, bitmaps, and pixel rectangles require every pixel within
  it. Where a texel edge falls exactly on a pixel centre the two may pick
  different texels.
- **Without a 3D device, or when the GPU refuses a call later, the context
  rasterizes in software.** A failure mid-frame loses what that frame drew on
  the GPU.
- **Textures are uploaded when they change.** Each texture object gets a host
  copy the first time a draw uses it, sent again after its texels
  change (after the draws queued before it, which still see the old
  texels). A mipmapped texture is one host resource holding its whole chain,
  each level sent by its own transfer, and sampled through a mipmapping
  sampler whose last level is the chain's.
- **`GL_CLAMP` and borders take the shader.** The hosts' own `GL_CLAMP` is
  `GL_CLAMP_TO_EDGE` in a core profile, so VirGL gets the sampler's
  `CLAMP_TO_BORDER` with the coordinate clamped in the shader, and the
  derivatives taken before the clamp. Its top is 1/128 of a texel short of 1:
  a GPU rounds the coordinate to a fraction of a texel, and at exactly 1 a
  nearest filter would take the border colour. No sampler reads border
  texels: a texture that has them goes up as an atlas, each level inside its
  ring, and its shader does the sampler's work as the software spans do
  (lambda, the levels, the wrap) before two fetches through a nearest and a
  linear sampler. That costs some fifty instructions per fragment, for the
  rare program that uses borders.
- **The level of detail is each backend's own.** The specification fixes
  lambda only within bounds. SxGL's software spans compute the exact rho per
  pixel; a GPU approximates it per 2x2 pixels its own way, so under
  perspective the two choose slightly different levels where lambda changes
  fast. On surfaces whose texture coordinates follow the screen's axes every
  approximation agrees, and that is what the GPU comparison checks. A GPU
  may also switch to minification at lambda 0 where SxGL switches at the
  specification's c of 0.5. For a filter that does not mipmap, the GPU picks
  minification or magnification per pixel and the software spans per
  triangle.
- **The counters change meaning.** `triangles_rasterized` counts triangles
  handed to the GPU (it culls and clips them), and `fragments_written` stays 0.
- **Triangle damage is coarse.** A triangle draw damages the viewport within
  the write region. Points and lines report the bounds of their covered pixels.

The answers to the roadmap's open questions:

- **Depth and stencil buffers are per context**, reset by `sxgl_context_resize`.
  VirGL uses a packed 24-bit depth and 8-bit stencil attachment. Context
  creation checks that the host can read it back before choosing VirGL.
- **A GL window may share its client area with SXGUI-C or SxGFX drawing.** The
  colour buffer is the whole window; a program confines GL to part of it with
  `glViewport` plus `glScissor` (the scissor is what keeps `glClear` off the
  rest), and `sxgl_swap_buffers` reports only what GL wrote. `gears` does
  exactly that.
- **Resize mid-frame is not a state SxGL can be in.** The program applies the
  resize event, calls `sxgl_context_resize` before it draws again, and draws the
  next frame at the new size. The rule for the program is the one DXGI's
  `ResizeBuffers` has: never resize with a frame half drawn.

## What is implemented

Everything below is in `<GL/gl.h>`; the gaps against a complete 1.1 are
inventoried in step 1 of
[SXGL_VERSIONS_ROADMAP.md](../roadmaps/open/SXGL_VERSIONS_ROADMAP.md#step-1--opengl-11-complete).

**Geometry.** `glBegin`/`glEnd` with `GL_POINTS`, `GL_LINES`, `GL_LINE_STRIP`,
`GL_LINE_LOOP`, `GL_TRIANGLES`, `GL_TRIANGLE_STRIP`,
`GL_TRIANGLE_FAN`, `GL_QUADS`, `GL_QUAD_STRIP`, `GL_POLYGON`; every `glVertex`,
`glColor`, `glNormal`, `glTexCoord`, `glIndex` and `glRect`. Client arrays:
`glEnableClientState`/`glDisableClientState`, the five pointer calls with every
size and type of OpenGL 1.1 (the data may be unaligned), `glGetPointerv`,
`glInterleavedArrays`, `glArrayElement`, `glDrawArrays`,
`glDrawElements` (byte, short and int indices).

**Points and lines.** `glPointSize` and `glLineWidth` select an aliased width.
Coverage uses the nearest integer clamped to 1–64 pixels. `GL_LINE_STIPPLE`
uses the pattern and repeat from `glLineStipple`, restarting for each
independent segment and continuing across strips and the closing edge of
loops. Points and segments are clipped before coverage is generated. VirGL
rasterizes pixel-aligned quads for that coverage and uses the same fragment
state as for triangles. Smooth points and lines are under "Antialiasing"
below.

**Transform.** `glMatrixMode` (`GL_MODELVIEW`, 32 deep; `GL_PROJECTION`, 4
deep), `glLoadIdentity`, `glLoadMatrixf`, `glMultMatrixf`, `glPushMatrix`,
`glPopMatrix`, `glTranslatef`, `glScalef`, `glRotatef`, `glFrustum`, `glOrtho`,
`glViewport`, `glDepthRange`. `GL_TEXTURE` (4 deep) is the texture matrix,
applied to all four coordinates after generation, with `GL_TEXTURE_MATRIX` and
the texture stack depth queries.

**Texture coordinate generation.** `glTexGen{i,f,d}{,v}` and
`glGetTexGen{i,f,d}v`, enabled per coordinate with `GL_TEXTURE_GEN_S/T/R/Q`:
object linear, eye linear and, for s and t, sphere map. An eye plane is
multiplied by the inverse of the modelview when it is set. With a singular
modelview, which the specification leaves undefined, the plane keeps its
previous value. Generation runs per vertex on the CPU for both backends, and
the raster position's coordinates go through it and the texture matrix too.

**Projective texturing.** The span routines' perspective divisor is q/w, not
1/w, so a q other than 1 costs the software nothing. VirGL divides in the
fragment shader (`TXP`) only for triangles with such a q. Where q is zero the
result is undefined, but the software spans stay within the texture.

**Clipping and rasterization.** Every triangle is clipped against the six
planes of the view volume in clip space, so geometry crossing the near plane
is cut, not dropped. Window coordinates are snapped to 1/16 pixel and
rasterized with the **top-left fill rule**: a mesh covers every pixel once,
never twice and never zero times, which the host test asserts by drawing
meshes additively. Depth, `1/w` and the texture coordinates over `w` are
interpolated in screen space. Colour, fog and texture coordinates are
perspective-correct, divided every 16 pixels and interpolated linearly in
between; VirGL's shaders divide per fragment. Colour has to be: interpolated
linearly in the window, it would depend on where the frustum cut the polygon,
and the GPU and the software clip differently. A triangle where the linear
colour and fog cannot be off by more than one level (every one in an
orthographic view) skips the division.

**Polygon offset.** `glPolygonOffset(factor, units)` adds a depth bias
when `GL_POLYGON_OFFSET_FILL` is enabled. In software it uses the larger
absolute window-depth gradient and a depth increment of 2⁻²³ per unit. VirGL uses the
host depth format's resolution. The biased depth is clamped and used for
both testing and writing. All three offset enables and both parameters can
be queried. `GL_POLYGON_OFFSET_POINT` and `GL_POLYGON_OFFSET_LINE` apply to
the boundary of a polygon drawn as points or lines, with the polygon's slope.
Standalone points and lines retain their original depths.

**Polygon modes and edge flags.** `glPolygonMode` for each face (`GL_POINT`,
`GL_LINE`, `GL_FILL`), `glEdgeFlag{,v}`, `glEdgeFlagPointer` and
`GL_EDGE_FLAG_ARRAY`.

- While both faces fill, polygons go to the rasterizer as the fan of
  triangles they always did. Otherwise each polygon is kept whole until its
  last vertex (a `GL_POLYGON` until `glEnd`), clipped whole, and then filled,
  or its boundary drawn as one line loop, or its boundary vertices as points,
  by the face it shows after culling.
- Each vertex carries the current edge flag for the edge it starts.
  Independent triangles, quads and polygons honour it; strips and fans draw
  every edge, the inner ones too, as GL says. An edge that clipping adds
  along a plane is not a boundary, so a cut polygon shows no seam.

**Polygon stipple.** `glPolygonStipple`, `glGetPolygonStipple` and
`GL_POLYGON_STIPPLE`: a 32x32 bitmap, unpacked and packed as `glBitmap`'s
image is, laid on window coordinates. It removes fragments of filled polygons
before any test, and never those of points, lines, outlines or pixel
rectangles. VirGL discards them in the shader from the fragment's position,
each row of the pattern as two 16-bit halves in constants.

**Antialiasing.** `GL_POINT_SMOOTH`, `GL_LINE_SMOOTH`, `GL_POLYGON_SMOOTH`,
their hints (kept, not acted on), `GL_POINT_SIZE_RANGE` and
`GL_LINE_WIDTH_RANGE` (1 to 64) and their granularities (1/8).

- A fragment's coverage is how many of 16 samples, a 4x4 grid in its pixel,
  the primitive's region holds. It multiplies the fragment's alpha after
  texturing, so the alpha test sees it; a pixel with none makes no fragment.
  Smoothing is meant to be drawn with blending, as GL intends.
- The regions: a smooth point is a disc of the point size, unrounded, about
  the vertex; a smooth line the rectangle of the line width along the
  segment, with no caps, its fragments taking the attributes where their
  centre projects on it, and the line stipple counting unit lengths along it;
  a smooth polygon the polygon itself.
- A smooth polygon is held and clipped whole, as one drawn as lines is. Each
  pixel it touches belongs to one triangle of its fan, the one whose wedge
  about the first vertex holds the pixel's centre, and takes that
  triangle's attributes, extrapolated where the centre lies outside. A pixel
  is drawn once, so the fan's inner edges show no seam; separate polygons
  sharing an edge both cover it, as in GL.
- The CPU works out the coverage for both backends, so they agree on every
  pixel. Software passes it to the generic span as a mask. VirGL draws a
  quad for each run of pixels with one coverage, which a fragment shader
  variant multiplies into alpha from the vertex; a polygon's quads lie in
  the projective plane of the triangle they belong to, so the GPU
  interpolates what the triangle would have.

**Lighting.** OpenGL 1.1's, complete: `GL_LIGHTING` with eight lights
(`GL_LIGHT0`..`GL_LIGHT7`), directional or positional, ambient, diffuse and
specular, constant/linear/quadratic attenuation, spot cutoff and exponent
(`glLight{f,i}{,v}`, `glGetLight{f,i}v`). The light model
(`glLightModel{f,i}{,v}`): the global ambient, the local viewer and two-sided
lighting. A front and a back material (`glMaterial{f,i}{,v}`,
`glGetMaterial{f,i}v`) with ambient, diffuse, specular, emission, shininess and
the colour indexes, which are kept and returned but drive nothing, there being
no colour index mode. `GL_COLOR_MATERIAL` makes the parameters
`glColorMaterial` names, on the faces it names, track the current colour: they
take it when it changes, and keep the last one when tracking stops; a
`glMaterial` of a tracked parameter meanwhile is ignored, as in Mesa. Integer
colours map linearly to [-1, 1] and back. Normals are used as transformed, and
rescaled to unit length only when `GL_NORMALIZE` is on, which it is not by
default.

Lighting runs per vertex on the CPU for both backends. With two-sided lighting
each vertex is lit for both faces, and the triangle takes the colours of the
face it shows, decided by the sign of the clip-space determinant before either
backend sees it. `glShadeModel(GL_FLAT)` uses the provoking vertex GL names
(the last of a triangle, the first of a polygon), of that face.

**Per fragment.** Texturing and fog (`GL_LINEAR`, `GL_EXP`, `GL_EXP2`;
`glFogf/i/fv`) determine the fragment colour. The scissor (`glScissor`,
`GL_SCISSOR_TEST`) bounds writes. The alpha (`glAlphaFunc`) and stencil
tests precede depth testing (`glDepthFunc`, `glDepthMask`) and blending
(`glBlendFunc`, all GL 1.1 factors). Culling uses `GL_CULL_FACE`,
`glCullFace` and `glFrontFace`.

**Raster position and bitmaps.** The 2-, 3- and 4-component `glRasterPos`
forms capture window position, clip W, colour (lit when lighting is enabled),
texture coordinates and eye-space depth. The `GL_CURRENT_RASTER_*` queries
report that state, including whether the position survived clipping.
`glBitmap` subtracts the bitmap origin from the raster position and rounds
down to place the lower-left bit. A valid position moves by the specified
increment even when the bitmap is empty or scissored. Software draws
horizontal runs of set bits through the span pipeline, and VirGL draws the
same runs as quads.
Both use the captured attributes and the fragment state at draw time.

**Pixel storage.** `glPixelStorei` and `glPixelStoref` set per-context pack
and unpack parameters, with four-byte row alignment by default. Pixel
rectangles and texture uploads honor row length, skips, alignment and byte
swapping. Index bitmaps use the selected bit order. Set `GL_UNPACK_ALIGNMENT`
to 1 for tightly packed rows whose size in bytes is not a multiple of four.

**Pixel rectangles and transfer.** `glDrawPixels`, `glReadPixels` and
`glCopyPixels` operate on colour, depth and stencil. Drawing and reading
accept the seven GL 1.1 scalar types and one-bit index data. Reading uses
bottom-up GL coordinates and sees already submitted or queued rendering,
including VirGL's packed depth and stencil. Alpha reads as one in an RGB
visual. Colour-index drawing converts indices through the index-to-RGBA
tables. Draws and copies place fragments relative to the raster position.
`glPixelZoom` scales and reflects coverage about that position. A stencil
rectangle applies scissor and the stencil write mask and bypasses the other
per-fragment tests. Copies snapshot their source before writing, including
when their source and destination overlap.

`glPixelTransferi` and `glPixelTransferf` set component scales and biases,
index shift and offset, and the map enables. The `glPixelMap*` and
`glGetPixelMap*` families set and query the ten lookup tables, each up to
256 entries. Texture uploads share the colour transfer and conversion rules.

**Stencil.** Each context has eight stencil bits per pixel. `GL_STENCIL_TEST`
enables the comparison from `glStencilFunc` with a reference clamped to
0–255 and an independent comparison mask. `glStencilOp` selects an action
for stencil failure, depth failure or depth success. Increment and decrement
saturate. `glStencilMask` limits writes from fragments and clears.
`glClearStencil` takes the low eight bits of its argument.
`glClear(GL_STENCIL_BUFFER_BIT)` obeys the write mask and scissor.
`glGetIntegerv`, `glGetFloatv` and `glGetBooleanv` expose the stencil state
and `GL_STENCIL_BITS`.

**Textures.** `glGenTextures`, `glDeleteTextures`, `glBindTexture`,
`glTexImage1D`, `glTexImage2D`, `glTexSubImage1D` and `glTexSubImage2D` accept
the colour formats and types of `glDrawPixels`, with power-of-two dimensions
up to 1024 plus a border of 0 or 1, and the null texture of size 0. `GL_BGRA` (`GL_EXT_bgra`, in `<GL/glext.h>`) matches the
byte order of an `sx_bitmap`. `glTexParameter` with `GL_NEAREST`/`GL_LINEAR`
filters and `GL_REPEAT`/`GL_CLAMP`/`GL_CLAMP_TO_EDGE`.

- Every internal format of OpenGL 1.1, sized or not, plus `GL_BGRA`. All are
  stored as 32 bits with the absent channels at 1, so the `GL_TEXTURE_*_SIZE`
  queries answer 8 for each channel the base format has; the requested
  resolution is a hint, as GL allows. Two sized formats of one base are still
  two formats for the completeness of a chain.
- Texture 0 is a texture like the others, without a name: it cannot be
  deleted, and unbinding by deletion goes back to it.
- `GL_TEXTURE_1D` is drawn with when `GL_TEXTURE_2D` is off, as a texture one
  texel high sampled at the centre of its row whatever t is. A texture object
  takes its dimensions from its first bind; binding it to the other target is
  `GL_INVALID_OPERATION`.
- Each level is stored inside a ring one texel wide: its border texels, or
  the `GL_TEXTURE_BORDER_COLOR` (converted as the base format keeps it) where
  it has none. `GL_CLAMP` clamps the coordinate to [0, 1], so a linear filter
  blends half of that ring in past an edge; `GL_CLAMP_TO_EDGE` never reaches
  it and `GL_REPEAT` wraps within the image. `glTexSubImage`, the copies and
  `glGetTexImage` address the border as part of the image.
- The copies, `glCopyTexImage1D`, `glCopyTexImage2D`, `glCopyTexSubImage1D`
  and `glCopyTexSubImage2D`, read the framebuffer through
  the pixel transfer, on both backends by reading it back and uploading. Texels
  from outside the framebuffer, undefined in GL, are 0 in a new image and keep
  their value in an existing one.
- `glGetTexImage`, `glGetTexLevelParameter`, and the two proxies, whose
  state is zero for a size that cannot be had, without an error.
- `glPrioritizeTextures`, `GL_TEXTURE_PRIORITY` and `glAreTexturesResident`:
  priorities are kept and change nothing, and every texture is resident.

**Mipmaps.** `glTexImage2D` and `glTexSubImage2D` take levels 0 to 10, and
the minification filter takes the four mipmapping ones
(`GL_NEAREST_MIPMAP_NEAREST`, `GL_LINEAR_MIPMAP_NEAREST`,
`GL_NEAREST_MIPMAP_LINEAR`, `GL_LINEAR_MIPMAP_LINEAR`). As in GL a new texture
starts with `GL_NEAREST_MIPMAP_LINEAR`, so one given level 0 alone must set
another minification filter or define the chain: until then it is
incomplete, and an incomplete texture textures as if texturing were off. A
chain is complete down to 1x1, each level half the one before in each
dimension (never below 1), all of one internal format. lambda is computed
per pixel from the exact rho, the switch to minification is at c = 0.5 when
the magnification filter is `GL_LINEAR` and the minification one
`GL_NEAREST_MIPMAP_*`, and 0 otherwise (OpenGL 1.1, section 3.8). Building
the levels is the program's: their automatic generation is OpenGL 1.4's.

**Texture environment.** `glTexEnv` with `GL_MODULATE`, `GL_REPLACE`,
`GL_DECAL` and `GL_BLEND` with `GL_TEXTURE_ENV_COLOR`, in every variant, each
over every base format as tables 3.11 and 3.12 say: `sxgl_env_rule` names what
an environment spares (an RGB texture leaves the fragment's alpha alone under
`GL_REPLACE`), and both backends follow it. One texture unit.

The colour index and the fog index are kept and returned: no drawing in RGBA
mode reads them.

**Colour write masks.** `glColorMask` controls which destination channels may
be written by drawing or by `glClear`. The mask applies after blending.
Clears apply the mask and the scissor, and depth writes use their own enable.
`GL_COLOR_WRITEMASK` returns four enables in RGBA order via `glGetBooleanv`,
`glGetIntegerv` or `glGetFloatv`. The alpha enable is tracked in GL state.
SxGL exposes an RGB visual with destination alpha equal to one and uses the
bitmap's top byte for presentation. Source alpha still participates in
fragment tests and blending.

**Logic operations.** `glLogicOp` with its 16 operations,
`GL_COLOR_LOGIC_OP` and `GL_LOGIC_OP_MODE`. While on, the operation replaces
blending: the fragment's colour is combined with the buffer's bit by bit,
then the colour mask applies. It applies to every fragment, pixel
rectangles and bitmaps too, and not to clears. Software runs it in the
generic span; VirGL sets Gallium's logic operation in the blend state, whose
function is GL's truth table with its bits reversed.

**Buffers.** The pixel format is double-buffered (`GL_DOUBLEBUFFER` is
true) with one colour image, which the program presents after
`sxgl_swap_buffers` (see "Where it differs"). `glDrawBuffer` and
`glReadBuffer` take `GL_FRONT`, `GL_BACK`, `GL_LEFT`, `GL_FRONT_LEFT` and
`GL_BACK_LEFT`, and `glDrawBuffer` also `GL_FRONT_AND_BACK` and `GL_NONE`,
which writes no colour, drawn or cleared. Right and auxiliary buffers do not
exist: naming one is `GL_INVALID_OPERATION`. There is no accumulation buffer
(zero accumulation bits): `glClearAccum` keeps its value for
`GL_ACCUM_CLEAR_VALUE`, `glClear` with `GL_ACCUM_BUFFER_BIT` does nothing,
and `glAccum` is `GL_INVALID_OPERATION`, as the specification says for a
format without one. Colour index mode is not provided: `glIndexMask`,
`glClearIndex` and `GL_INDEX_LOGIC_OP` keep their state for the queries and
the attribute groups, and touch no pixel. `GL_DITHER` starts enabled and
changes nothing: with eight bits a channel, SxGL does not dither.

**Evaluators.** `glMap1` and `glMap2` (`f`, `d`) for the nine targets of
each, `glGetMap` (`f`, `d`, `i`; `GL_COEFF`, `GL_ORDER`, `GL_DOMAIN`), the
eight `glEvalCoord`, `glMapGrid1` and `glMapGrid2`, `glEvalPoint1` and
`glEvalPoint2`, `glEvalMesh1` and `glEvalMesh2`, the `GL_MAP1_*` and
`GL_MAP2_*` enables and `GL_AUTO_NORMAL`; orders up to 30
(`GL_MAX_EVAL_ORDER`).

- They are a front end: `glEvalCoord` evaluates the enabled maps (Bezier,
  by de Casteljau) on the CPU and issues the vertex as `glVertex` would, so
  both backends draw what comes out as any other geometry. The evaluated
  colour, normal, texture coordinates and index stand in for the current ones
  for that vertex and leave them as they were (section 5.1). The vertex and
  texture maps of the highest dimension enabled win.
- `GL_AUTO_NORMAL` makes a 2D vertex map's normal the normalized cross
  product of its partial derivatives in u and v, those of the projected
  point for `GL_MAP2_VERTEX_4`.
- `glEvalMesh` issues the primitives of section 5.1: a quad strip a row for
  `GL_FILL`, line strips both ways for `GL_LINE`, points; the last grid
  point of a row is the domain's end exactly. A list keeps a map's control
  points packed, as floats.

**Selection and feedback.** `glRenderMode` (`GL_RENDER`, `GL_SELECT`,
`GL_FEEDBACK`), `glSelectBuffer`, the name stack (`glInitNames`,
`glLoadName`, `glPushName`, `glPopName`, 64 deep), `glFeedbackBuffer` with
its five types, and `glPassThrough`.

- Primitives go through transform, lighting, clipping and culling as when
  rendering, and stop where rasterization would begin. Nothing reaches the
  colour, depth or stencil buffers, on either backend: `glClear` too does
  nothing outside `GL_RENDER`.
- Selection: a point, line or polygon left after clipping and culling, or
  a valid raster position, is a hit; a record (the names, the least and
  greatest window depth, scaled to 2^32 - 1) is written when the name stack
  changes or the mode is left. Feedback: each point, line, polygon (whole,
  after clipping) and `glBitmap`, `glDrawPixels`, `glCopyPixels` writes its
  token and vertices; the first segment of a strip, of each independent line
  and of a polygon's outline is `GL_LINE_RESET_TOKEN`.
- `glRenderMode` returns the hit records or values written, or -1 when they
  did not fit.

**Display lists.** `glNewList` (`GL_COMPILE`, `GL_COMPILE_AND_EXECUTE`),
`glEndList`, `glCallList`, `glCallLists` (the ten name types), `glListBase`,
`glGenLists`, `glDeleteLists`, `glIsList`, and the `GL_LIST_BASE`,
`GL_LIST_INDEX`, `GL_LIST_MODE` and `GL_MAX_LIST_NESTING` (64) queries.

- A list is the commands themselves: an operation and its arguments, run by
  calling the entry point again with recording off. Both backends see what
  they would have seen without it; it saves the program's calls, not the
  transform.
- An entry point a list can hold opens with `SXGL_SAVE`, before its own
  checks, because its errors belong to the execution. One added without it
  fails the host test, which sorts every function of `<GL/gl.h>` into recorded
  and immediate as section 5.4 does.
- What the program passes by pointer is copied when recorded: images are
  unpacked with the pixel storage of that moment and kept tightly packed, and
  a client array draw keeps its vertices. An image or table whose command will
  fail is not read. Pixel transfer, unlike pixel storage, applies when it runs.
- A list being redefined keeps its old contents until `glEndList`, and for
  good if memory ran out meanwhile (`GL_OUT_OF_MEMORY` at `glEndList`).

**Clip planes.** `glClipPlane` and `glGetClipPlane`, six planes
(`GL_MAX_CLIP_PLANES`), over polygons, points, lines and the raster position.

- The equation is taken to eye coordinates when set, with the modelview of that
  moment; a singular one leaves the plane as it was.
- The cut happens on the CPU for both backends, before the frustum's, on eye
  coordinates each vertex keeps. VirGL receives what is left as a fan of
  triangles, and only the triangles a plane crosses cost more than one.
- A point is in or out by its centre, whatever its size.

**Attribute stacks.** `glPushAttrib`, `glPopAttrib`, `glPushClientAttrib`,
`glPopClientAttrib`, both stacks 16 deep, with every group of OpenGL 1.1.

- The groups are one list of fields, `sxgl_copy_attribs`, used to save and to
  restore. A new state variable joins its group there, and a capability
  `GL_ENABLE_BIT` as well; the host test moves all the state `glGet` returns
  and checks each group restores its own and nothing else.
- The groups of what SxGL does not have yet (accumulation, evaluators, polygon
  stipple) are accepted and empty.
- `GL_TEXTURE_BIT` restores the parameters of the texture that was bound. If
  that texture was deleted meanwhile, texture 0 is bound.
- While `GL_COLOR_MATERIAL` is on after the pop, the material takes the
  current colour, as it does whenever either changes.

**Queries.** `glGetError`, `glGetString` (`GL_VERSION` is `"1.1 SxGL"`), and `glGetBooleanv`, `glGetIntegerv`, `glGetFloatv` and
`glGetDoublev`, which convert what one function, `sxgl_query`, answers: every
capability and client array, the state of every attribute group, and the pixel
format.
`glGetTexParameter`, `glGetTexLevelParameter`, `glGetTexImage`,
`glGetTexEnv`, `glGetPointerv`, `glIsTexture`, `glAreTexturesResident`,
`glIsEnabled`. `glFlush` and `glFinish` return at once, because
every call has completed when it returns. `glHint` is kept for
queries and not acted on, as the specification allows.

## Where it differs from GL 1.1

Each of these was a decision, not an omission found later. Under the versions
roadmap the ones that break conformance go, each in the step that brings the
missing capability, as no mipmaps, normals always normalized and one material
for both faces already did in step 1. "What is absent is absent" stays for
good.

- **What is absent is absent.** A capability, parameter or mode OpenGL 1.1
  does not have raises `GL_INVALID_ENUM` (and says so in the debug sink). Nothing is
  accepted and silently ignored except what the specification allows to be:
  hints, dithering, and the colour index state of an RGBA format.
- **The front and the back buffer are one image.** SxGL draws into the
  caller's bitmap, which the program presents; it has no way to reach what is
  on screen. Drawing to `GL_FRONT` therefore draws where `GL_BACK` does and
  shows when the program next presents, and after a swap the back buffer
  holds the frame just presented rather than undefined contents.
- **Minification versus magnification without mipmaps is per triangle.** For
  a minification filter that does not mipmap, the specialized spans keep one
  filter for a whole triangle, chosen from the texel area it covers against
  its pixel area, rather than lambda per pixel. A mipmapping filter decides
  per pixel.
- **Fog uses the eye-space depth** as its distance, which the specification
  permits and which keeps fog still while the view turns.
- **No alpha in the colour buffer.** Destination alpha reads as 1, as on a GL
  visual with zero alpha bits.

## Inside: the pipeline object

The span loop never reads GL state. The first triangle drawn after any change
freezes the state that matters to the loop (depth and stencil tests, texture
and environment, alpha test, blend factors, fog colour) into a pipeline
object, and that object picks a span routine compiled for exactly those
features: D3D10's pipeline state object, behind GL's `glEnable`. The routines
are one inline function, `sxgl_span_core`, instantiated with constant feature
masks, so each `if (features & ...)` folds away at compile time.

The specializations are the combinations the consumers in the tree draw with:
flat and Gouraud over a depth buffer (`gears`), textured, fogged and lit with
alpha-tested cut-outs and additive glow (the forest game). Anything else runs
the generic instantiation, which reads the functions from the pipeline object
at run time: correct, and slower. Adding a specialization is one line in
`g_sxgl_specializations`; nothing else in the pipeline changes.

## Measured

`./build.sh smoke sxgl-test` prints, at 640×480, triangles and fragments per
second for a lit scene and a textured, fogged one. On the development host
(native, `-O2`) the first figures were:

| Scene | Triangles/s | Fragments/s |
|---|---|---|
| Lit, flat colour, depth | ~1.2 M | ~29 M |
| Textured, fogged, depth | ~0.86 M | ~20 M |

With the texture matrix, `glTexGen` and projective q (2026-12-01, clang `-O2`,
four runs alternated with the version before them):

| Scene | Before, triangles/s | After, triangles/s |
|---|---|---|
| Lit, flat colour, depth | 1.48–1.77 M | 1.43–1.70 M |
| Textured, fogged, depth | 1.09 M | 1.06–1.08 M |

With every vertex call and four-component texture coordinates (2026-12-01,
clang `-O2`, six runs alternated with the version before them, on a machine
that was not idle: the ranges overlap):

| Scene | Before, triangles/s | After, triangles/s |
|---|---|---|
| Lit, flat colour, depth | 1.26–1.63 M | 1.39–1.48 M |
| Textured, fogged, depth | 1.03–1.07 M | 1.04–1.07 M |

With user clip planes, none enabled (2026-12-01, same method, six runs): lit
1.35–1.47 M before and 1.40–1.66 M after; textured 1.03–1.08 M before and
1.03–1.06 M after, one run of 0.96 M apart. About 1 % on the textured scene, at
the noise of the machine.

With perspective-correct colour and fog (2026-12-01, same method, twelve runs,
medians): lit 1.44 M before and 1.38 M after; textured 1.05 M before and 1.02 M
after, 3 to 4 % less. The worst case, a window filled with smooth polygons in
perspective over a depth buffer, goes from 104 M fragments/s to 83 M, 20 % less.

Record the figure again whenever the rasterizer changes. Under QEMU with TCG
expect an order of magnitude less; that, not the host figure, is what sizes a
game's viewport.
