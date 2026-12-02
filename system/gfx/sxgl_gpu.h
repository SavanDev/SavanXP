#pragma once

/* SxGL's GPU backend (docs/roadmaps/open/VIRGL_ROADMAP.md). Internal to SxGL.
 *
 * SxGL still transforms, lights and fogs every vertex on the CPU; this backend
 * receives clip-space vertices and lets the host GPU clip, cull, rasterize,
 * test alpha, stencil and depth, blend and apply fog. What it draws lives in a host
 * render target until sxgl_gpu_read copies it into the caller's colour buffer.
 *
 * The backend talks to /dev/gpu0 through sxgl_gpu_device.c. The host test
 * links a stand-in for that file that has no device, so the encoder still
 * compiles there and sxgl_gpu_create always answers "no GPU".
 */

#include <stdint.h>

#include "sxgfx/gfx2d.h"
#include "sxgfx/sxgl.h"

/* A texture's levels, 0 (1024x1024) to 10 (1x1). */
#define SXGL_GPU_MAX_LEVELS 11

/* Colour mask bits in RGBA order, matching Gallium's colormask. SxGL
 * tracks A for state queries; the render targets expose RGB channels. */
#define SXGL_COLOR_MASK_R 0x1u
#define SXGL_COLOR_MASK_G 0x2u
#define SXGL_COLOR_MASK_B 0x4u
#define SXGL_COLOR_MASK_A 0x8u
#define SXGL_COLOR_MASK_RGB (SXGL_COLOR_MASK_R | SXGL_COLOR_MASK_G | SXGL_COLOR_MASK_B)

#define SXGL_STENCIL_BITS 8
#define SXGL_STENCIL_MASK UINT8_MAX

struct sxgl_stencil_state {
    int enabled;
    GLenum function;
    GLenum fail;
    GLenum depth_fail;
    GLenum depth_pass;
    GLint reference;
    GLuint value_mask;
    GLuint write_mask;
};

/* What a texture environment spares, by the texture's base format. */
#define SXGL_ENV_WHOLE 0
#define SXGL_ENV_KEEP_RGB 1
#define SXGL_ENV_KEEP_ALPHA 2
#define SXGL_ENV_BLEND_ALPHA 3 /* GL_BLEND mixes alpha too, instead of multiplying it */

struct sxgl_gpu;
/* A texture's copy on the host, owned by the backend; SxGL keeps a pointer to
 * it in each texture object and the backend clears that pointer when it lets
 * the copy go. */
struct sxgl_gpu_texture;

/* A vertex as SxGL hands it over: clip-space position, colour 0..1, texture
 * coordinates, the fog factor (1 = no fog) and, for antialiasing, the
 * coverage 0..1 that multiplies alpha. */
struct sxgl_gpu_vertex {
    float clip[4];
    float colour[4];
    float tex[2];
    float q; /* divides tex, when the state is projective */
    float fog;
    float lod;
    float coverage; /* read only when the state's coverage is on */
};

/* Everything a draw depends on, in GL's terms. The backend turns a change
 * into Gallium state objects; an unchanged state costs a comparison. */
struct sxgl_gpu_state {
    int viewport[4]; /* x, y (GL: from the bottom), width, height */
    float depth_range[2];
    int scissor_test;
    int scissor[4]; /* GL: x, y from the bottom, width, height */
    int depth_test;
    GLenum depth_func;
    int depth_mask;
    struct sxgl_stencil_state stencil;
    int cull_face;
    GLenum cull_mode;
    GLenum front_face;
    int polygon_offset_fill;
    float polygon_offset_factor;
    float polygon_offset_units;
    int alpha_test;
    GLenum alpha_func;
    float alpha_reference;
    int blend;
    GLenum blend_source;
    GLenum blend_destination;
    GLenum logic_op; /* 0, or the opcode while GL_COLOR_LOGIC_OP is on: it replaces blending */
    uint32_t colour_mask; /* RGB write enables */
    int fog;
    float fog_colour[4];
    /* Texturing: `texture` is NULL when it is off. It points at the texture
     * object's slot for its host copy; the texels are uploaded again whenever
     * `texture_generation` moves. */
    struct sxgl_gpu_texture** texture;
    /* Level i is level 0 halved i times in each dimension, never below 1;
     * `texture_levels` is 1 unless the minification filter mipmaps. */
    const uint32_t* texels[SXGL_GPU_MAX_LEVELS]; /* 0xAARRGGBB, row 0 is t = 0 */
    int texel_pitch[SXGL_GPU_MAX_LEVELS]; /* texels from one row to the next */
    int texture_levels;
    int texture_width; /* of level 0 */
    int texture_height;
    uint32_t texture_generation;
    int explicit_lod;
    int projective; /* some vertex has q other than 1; never with explicit_lod */
    GLenum texture_env;
    int texture_env_rule; /* SXGL_ENV_* */
    float texture_env_colour[4]; /* with GL_BLEND, zero otherwise */
    GLenum min_filter;
    GLenum mag_filter;
    GLenum wrap_s;
    GLenum wrap_t;
    int texture_border; /* the texels hold one: 1, or 0 */
    /* The polygon stipple, for polygons only: row y, bit x, in GL window
     * coordinates modulo 32. */
    int stipple;
    uint32_t stipple_pattern[32];
    int coverage; /* antialiasing: each vertex's coverage multiplies alpha */
    float border_colour[4]; /* with GL_CLAMP, as the base format keeps it; zero otherwise */
};

/* NULL when there is no 3D device (or it refused): SxGL then rasterizes in
 * software, which is always correct. */
struct sxgl_gpu* sxgl_gpu_create(int width, int height);
void sxgl_gpu_destroy(struct sxgl_gpu* gpu);
int sxgl_gpu_resize(struct sxgl_gpu* gpu, int width, int height);

/* Clears the region (top-down pixels, x0..x1 by y0..y1) of the colour,
 * depth and stencil buffers. A masked or scissored clear uses a quad. */
int sxgl_gpu_clear(struct sxgl_gpu* gpu, uint32_t colour_mask, int clear_depth, uint8_t stencil_mask,
    const float colour[4], float depth, uint8_t stencil, int x0, int y0, int x1, int y1);
int sxgl_gpu_triangle(struct sxgl_gpu* gpu, const struct sxgl_gpu_state* state, const struct sxgl_gpu_vertex* a,
    const struct sxgl_gpu_vertex* b, const struct sxgl_gpu_vertex* c);
/* Lets a texture's host copy go (glDeleteTextures). */
void sxgl_gpu_texture_free(struct sxgl_gpu* gpu, struct sxgl_gpu_texture** texture);
/* Sends what is queued. */
int sxgl_gpu_flush(struct sxgl_gpu* gpu);
/* Flushes, waits, and copies the region of the render target into `colour`,
 * forcing the top byte of each pixel to `alpha_bits`. */
int sxgl_gpu_read(struct sxgl_gpu* gpu, const struct sx_bitmap* colour, uint32_t alpha_bits, int x0, int y0, int x1,
    int y1);

/* Flushes and reads a nonempty, clipped region into the mapped attachment.
 * The result starts at the full attachment origin and uses its width as pitch. */
const uint32_t* sxgl_gpu_read_pixels(struct sxgl_gpu* gpu, GLenum format, int x0, int top, int x1, int bottom);
uint32_t sxgl_gpu_depth_stencil(const struct sxgl_gpu* gpu, uint32_t pixel, GLenum format);

/* The device layer, sxgl_gpu_device.c. Each answers a negative value on
 * failure. A section is created and mapped in one step. */
long sxgl_gpu_device_open(void);
void sxgl_gpu_device_close(long device);
long sxgl_gpu_device_control(long device, unsigned long code, void* argument);
long sxgl_gpu_device_section(uint64_t bytes, void** view);
void sxgl_gpu_device_section_free(long section, void* view);
