/* SxGL: the software rasterizer behind sxgfx/sxgl.h.
 *
 * The design is in docs/roadmaps/done/SXGL_ROADMAP.md and what it implements
 * in docs/desktop/SXGL.md. Four stages, in the order a vertex goes through them:
 *
 *   1. Vertex: modelview, lighting, fog factor, projection -- per vertex, in
 *      float, at the moment glVertex (or an array element) arrives.
 *   2. Assembly and clipping: triangles, points and line segments are clipped
 *      against the six frustum planes in clip space, then mapped to the window.
 *   3. Setup: snap to 1/16 pixel, cull by window-space area, build the plane
 *      equation of every attribute, and pick the span routine.
 *   4. Span: the inner loop, one horizontal run of pixels at a time.
 *
 * Stage 4 never reads GL state. The state that matters to it is frozen into a
 * pipeline object (D3D10's PSO) the first time a triangle is drawn after a
 * change, and that object chooses a span routine compiled for exactly that
 * combination of features. glEnable on the outside, constants in the loop.
 *
 * No system call anywhere: the only things it asks of the runtime are malloc,
 * free, memset, memcpy and libm, so the same file links into POSIX programs,
 * SUN programs and the host test.
 */

#include "sxgfx/sxgl.h"

#include "sxgl_gpu.h"
#include "sxgl_list.h"
#include "sxgl_procs.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SXGL_MODELVIEW_DEPTH 32
#define SXGL_PROJECTION_DEPTH 4
#define SXGL_TEXTURE_DEPTH 4
#define SXGL_ATTRIB_DEPTH 16
#define SXGL_CLIENT_ATTRIB_DEPTH 16
#define SXGL_MAX_LIGHTS 8
#define SXGL_MAX_PIXEL_MAP_TABLE 256
#define SXGL_MAX_TEXTURE_SIZE 1024
/* Levels 0 (1024) to 10 (1x1); the GPU backend takes as many. */
#define SXGL_MAX_TEXTURE_LEVELS SXGL_GPU_MAX_LEVELS
#define SXGL_MAX_CLIP_PLANES 6
/* Evaluators: nine maps of each dimension, of up to this order. */
#define SXGL_MAPS 9
#define SXGL_MAX_EVAL_ORDER 30
#define SXGL_MAX_NAME_STACK 64
/* The frustum's six planes, then the program's. */
#define SXGL_FRUSTUM_PLANES 6
#define SXGL_PLANES (SXGL_FRUSTUM_PLANES + SXGL_MAX_CLIP_PLANES)
/* Each plane adds at most one vertex to a convex polygon. */
#define SXGL_CLIP_MAX_VERTICES (3 + SXGL_PLANES)
/* Perspective-correct texturing divides once per this many pixels and
 * interpolates linearly in between (Quake's 16-pixel spans). */
#define SXGL_PERSPECTIVE_STEP 16
/* Window coordinates are snapped to 1/16 pixel before rasterization. */
#define SXGL_SUBPIXEL_BITS 4
#define SXGL_SUBPIXEL_ONE (1 << SXGL_SUBPIXEL_BITS)
/* Window coordinates beyond this are refused instead of overflowing the edge
 * functions; clipping keeps every legal vertex far inside it. */
#define SXGL_MAX_WINDOW_COORD 16384.0f
#define SXGL_MAX_POINT_LINE_WIDTH 64

/* ------------------------------------------------------------------------
 * State
 * ------------------------------------------------------------------------ */

struct sxgl_matrix {
    float m[16]; /* column-major, as GL: m[column * 4 + row] */
};

struct sxgl_light {
    int enabled;
    float ambient[4];
    float diffuse[4];
    float specular[4];
    float position[4]; /* eye space, transformed when it was set */
    float spot_direction[3]; /* eye space */
    float spot_exponent;
    float spot_cutoff;
    float spot_cos_cutoff;
    float attenuation[3];
};

/* One face's material. GL keeps a front and a back one; the back one lights
 * back faces when GL_LIGHT_MODEL_TWO_SIDE is on. */
struct sxgl_material {
    float ambient[4];
    float diffuse[4];
    float specular[4];
    float emission[4];
    float shininess;
    /* Colour index mode only, which SxGL does not offer: kept and returned,
     * never used. */
    float colour_indexes[3];
};

/* One mipmap level; texels NULL while the level is not defined. The image
 * sits inside a ring one texel wide, which holds its border texels, or the
 * border colour where it has none: what GL_CLAMP samples past an edge. */
struct sxgl_texture_level {
    uint32_t* texels; /* the allocation, ring included; 0xAARRGGBB */
    uint32_t* origin; /* texel (0, 0) of the image; row 0 is t = 0 */
    int pitch; /* texels from one row to the next */
    int width; /* without the border; a 1D image is one texel high */
    int height;
    int border;
    GLint internal_format; /* as given; 0 while the level has never been defined */
    GLenum base_format;
};

struct sxgl_texture {
    struct sxgl_texture_level levels[SXGL_MAX_TEXTURE_LEVELS];
    GLenum min_filter;
    GLenum mag_filter;
    GLenum wrap_s;
    GLenum wrap_t;
    float border_colour[4];
    int dimensions; /* 1 or 2 once bound, 0 before */
    /* Moves whenever the texels change, so the GPU backend uploads again. */
    uint32_t generation;
    float priority;
    int bound; /* ever: glGenTextures alone makes a name, not a texture */
    /* The GPU backend's copy, or NULL. */
    struct sxgl_gpu_texture* gpu;
};

/* One coordinate's glTexGen state. */
struct sxgl_tex_gen {
    int enabled;
    GLenum mode;
    float object_plane[4];
    float eye_plane[4]; /* eye space, transformed when it was set */
};

struct sxgl_array {
    int enabled;
    GLint size;
    GLenum type;
    GLsizei stride;
    const unsigned char* pointer;
};

/* A vertex after stage 1, in clip space. */
struct sxgl_vertex {
    float clip[4];
    float eye[4]; /* what the program's clip planes cut */
    float colour[4]; /* 0..1; the front face's when lit two-sided */
    float back_colour[4]; /* the back face's, when lit two-sided */
    float tex[4]; /* s, t, r, q */
    float fog; /* 1 = no fog, 0 = all fog colour */
    int edge; /* the edge from this vertex to the next is a boundary */
};

/* A vertex after projection and the viewport, ready for setup. */
struct sxgl_window_vertex {
    float x; /* colour buffer pixels, y down */
    float y;
    float z; /* window depth, 0..1 */
    float q; /* the texture q over w: 1 / w unless the texture is projective */
    float sq; /* s / w */
    float tq; /* t / w */
    float inverse_w;
    float colour[4]; /* 0..255 */
    float fog; /* 0..1 */
};

/* Features of the span routine: the key of the pipeline object. */
#define SXGL_F_DEPTH_TEST 0x0001u
#define SXGL_F_DEPTH_LEQUAL 0x0002u
#define SXGL_F_DEPTH_WRITE 0x0004u
#define SXGL_F_VARY 0x0008u /* colour varies across the triangle */
#define SXGL_F_TEX 0x0010u
#define SXGL_F_TEX_LINEAR 0x0020u
#define SXGL_F_TEX_REPLACE 0x0040u
/* The minification filter mipmaps; generic routine only, for now. */
#define SXGL_F_TEX_MIPMAP 0x4000u
#define SXGL_F_TEX_EXPLICIT_LOD 0x0800u
#define SXGL_F_DEPTH_OFFSET 0x1000u
#define SXGL_F_COLOUR_MASK 0x2000u
#define SXGL_F_ALPHA_TEST 0x0080u
#define SXGL_F_BLEND 0x0100u
#define SXGL_F_BLEND_ADD 0x0200u
#define SXGL_F_FOG 0x0400u
/* Depth, alpha, blend or environment functions that have no specialized
 * routine: the generic one reads them from the pipeline. */
#define SXGL_F_GENERIC 0x8000u
#define SXGL_F_STENCIL_TEST 0x10000u
/* Colour and fog divide by w. Per triangle, like VARY and TEX_LINEAR: each
 * specialized routine has a twin with it. */
#define SXGL_F_PERSPECTIVE 0x20000u
/* The polygon stipple: generic only, and never for points, lines or pixels. */
#define SXGL_F_STIPPLE 0x40000u
/* Antialiasing: each fragment's coverage, in sixteenths, multiplies its alpha.
 * Generic only. */
#define SXGL_F_COVERAGE 0x80000u
/* GL_COLOR_LOGIC_OP: the colour is combined with the buffer's bit by bit,
 * instead of blended. Generic only. */
#define SXGL_F_LOGIC_OP 0x100000u

struct sxgl_span {
    uint32_t* colour;
    float* depth;
    uint8_t* stencil;
    int count;
    float z;
    float dz;
    float depth_offset;
    int32_t r, g, b, a; /* 16.16, 0..255 */
    int32_t dr, dg, db, da;
    int32_t fog; /* 16.16, 0..1 */
    int32_t dfog;
    /* With SXGL_F_PERSPECTIVE, instead of the linear colour and fog above: 1/w
     * and red, green, blue, alpha and fog over w, in 16.16 units. */
    float w, dw;
    float over_w[5], dover_w[5];
    float q, dq;
    float sq, dsq;
    float tq, dtq;
    /* The same along y, for the level of detail of a mipmapped texture. */
    float dq_dy, dsq_dy, dtq_dy;
    float lod; /* fixed for a point or one band of a line */
    uint32_t stipple; /* with SXGL_F_STIPPLE: the row's pattern, bit 0 at window x 0 */
    int stipple_x; /* the window x of the span's first pixel */
    const uint8_t* coverage; /* with SXGL_F_COVERAGE: 0..16 per pixel; 0 makes no fragment */
};

struct sxgl_pipeline;
typedef uint64_t (*sxgl_span_fn)(const struct sxgl_pipeline* pipeline, const struct sxgl_span* span);

struct sxgl_pipeline {
    uint32_t features; /* without VARY, TEX_LINEAR and PERSPECTIVE, which are per triangle */
    struct sxgl_stencil_state stencil;
    GLenum depth_func;
    GLenum alpha_func;
    int alpha_reference; /* 0..255 */
    int alpha_threshold; /* alpha >= threshold passes, for GREATER/GEQUAL */
    GLenum blend_source;
    GLenum blend_destination;
    GLenum logic_op;
    GLenum texture_env;
    int texture_env_rule; /* SXGL_ENV_* */
    int texture_env_colour[4]; /* 0..255 */
    uint32_t stipple[32]; /* by window row */
    const struct sxgl_texture* texture;
    int texture_levels; /* that sampling uses: 1, or the whole chain when it mipmaps */
    /* How many times level i halves level 0's width and height: shifting
     * level-0 coordinates by these gives level i's. */
    int level_shift[SXGL_MAX_TEXTURE_LEVELS][2];
    int fog_red;
    int fog_green;
    int fog_blue;
    uint32_t alpha_bits; /* what the colour buffer's top byte gets */
    uint32_t rgb_write_mask; /* enabled bits in the packed colour pixel */
    /* [vary][linear][perspective], chosen at validation */
    sxgl_span_fn routine[2][2][2];
};

enum sxgl_pixel_store {
    SXGL_STORE_SWAP_BYTES, SXGL_STORE_LSB_FIRST, SXGL_STORE_ROW_LENGTH,
    SXGL_STORE_SKIP_ROWS, SXGL_STORE_SKIP_PIXELS, SXGL_STORE_ALIGNMENT, SXGL_STORE_COUNT
};

struct sxgl_raster_position {
    float position[4];
    float colour[4];
    float tex[4];
    float distance;
    float index;
    int valid;
};

struct sxgl_pixel_map {
    int size;
    double values[SXGL_MAX_PIXEL_MAP_TABLE];
};

struct sxgl_pixel_transfer {
    float scale[5]; /* red, green, blue, alpha, depth */
    float bias[5];
    float zoom[2];
    int map_colour;
    int map_stencil;
    GLint index_shift;
    GLint index_offset;
    struct sxgl_pixel_map maps[10]; /* GL_PIXEL_MAP_I_TO_I through GL_PIXEL_MAP_A_TO_A */
};

struct sxgl_attrib;

struct sxgl_client_attrib {
    GLbitfield mask;
    GLint pack[SXGL_STORE_COUNT];
    GLint unpack[SXGL_STORE_COUNT];
    struct sxgl_array arrays[6]; /* vertex, colour, normal, texture coordinates, index, edge flag */
};

struct sxgl_context {
    struct sx_bitmap colour;
    /* The virgl backend, or NULL when rasterizing in software. */
    struct sxgl_gpu* gpu;
    uint32_t alpha_bits;
    float* depth;
    uint8_t* stencil;
    int width;
    int height;
    int buffer_capacity;

    GLenum error;
    sxgl_debug_sink sink;
    void* sink_user;

    /* viewport and depth range */
    int viewport_x;
    int viewport_y;
    int viewport_width;
    int viewport_height;
    float depth_near;
    float depth_far;
    int scissor_x;
    int scissor_y;
    int scissor_width;
    int scissor_height;

    float clear_colour[4];
    float clear_depth;
    uint8_t clear_stencil;

    GLenum matrix_mode;
    struct sxgl_matrix modelview[SXGL_MODELVIEW_DEPTH];
    int modelview_top;
    struct sxgl_matrix projection[SXGL_PROJECTION_DEPTH];
    int projection_top;
    struct sxgl_matrix texture_matrix[SXGL_TEXTURE_DEPTH];
    int texture_top;
    int texture_matrix_identity;
    float clip_planes[SXGL_MAX_CLIP_PLANES][4]; /* eye space, transformed when set */
    int clip_plane_enabled[SXGL_MAX_CLIP_PLANES];
    float normal_matrix[9];
    int normal_matrix_dirty;

    /* capabilities */
    int depth_test;
    int cull_face;
    int lighting;
    int colour_material;
    int fog;
    int normalize;
    int alpha_test;
    int blend;
    int scissor_test;
    int texture_1d;
    int texture_2d;
    int line_stipple;
    int point_smooth;
    int line_smooth;
    int polygon_smooth;
    GLfloat point_size;
    GLfloat line_width;
    GLint line_stipple_repeat;
    GLushort line_stipple_pattern;

    GLenum depth_func;
    int depth_mask;
    struct sxgl_stencil_state stencil_state;
    uint32_t colour_mask;
    GLenum cull_mode;
    int polygon_offset_point;
    GLenum polygon_mode[2]; /* front, back */
    int polygon_stipple;
    uint32_t polygon_stipple_pattern[32]; /* row y, bit x, in window coordinates modulo 32 */
    int current_edge_flag;
    struct sxgl_array edge_flag_array;
    /* A polygon drawn as points or lines waits here until glEnd. */
    struct sxgl_vertex* polygon_vertices;
    int polygon_count;
    int polygon_capacity;
    int polygon_out_of_memory;
    /* Polygon offset for a polygon drawn as points or lines: what the
     * points and lines of its boundary add to their depth. */
    float edge_depth_offset;
    int polygon_offset_line;
    int polygon_offset_fill;
    GLfloat polygon_offset_factor;
    GLfloat polygon_offset_units;
    GLenum front_face;
    GLenum shade_model;
    GLenum alpha_func;
    float alpha_reference;
    GLenum blend_source;
    GLenum blend_destination;

    struct sxgl_light lights[SXGL_MAX_LIGHTS];
    float light_model_ambient[4];
    int light_model_local_viewer;
    int light_model_two_side;
    struct sxgl_material materials[2]; /* front, back */
    GLenum colour_material_face;
    GLenum colour_material_mode;

    GLenum fog_mode;
    float fog_density;
    float fog_start;
    float fog_end;
    float fog_colour[4];
    float fog_index; /* kept, like current_index */

    struct sxgl_texture** textures; /* index = name - 1 */
    GLuint texture_capacity;
    GLuint bound_texture;
    GLuint bound_texture_1d;
    struct sxgl_texture default_texture; /* texture 0 */
    struct sxgl_texture default_texture_1d;
    /* What proxy images would be: a level's size and format, with no texels.
     * [0] is GL_PROXY_TEXTURE_1D, [1] GL_PROXY_TEXTURE_2D. */
    struct sxgl_texture_level proxies[2][SXGL_MAX_TEXTURE_LEVELS];
    GLenum texture_env;
    float texture_env_colour[4];
    struct sxgl_tex_gen tex_gen[4]; /* s, t, r, q */

    /* current attributes */
    float current_colour[4];
    float current_normal[3];
    float current_tex[4];
    float current_index; /* colour index: kept, never drawn with */
    struct sxgl_raster_position raster;
    GLint pack[SXGL_STORE_COUNT];
    GLint unpack[SXGL_STORE_COUNT];
    struct sxgl_pixel_transfer transfer;

    /* glBegin/glEnd */
    int inside_begin;
    GLenum primitive;
    int primitive_count;
    unsigned line_stipple_phase;
    struct sxgl_vertex primitive_vertices[4];

    struct sxgl_array vertex_array;
    struct sxgl_array colour_array;
    struct sxgl_array normal_array;
    struct sxgl_array tex_array;
    struct sxgl_array index_array;

    struct sxgl_list_state lists;

    GLenum perspective_hint;
    GLenum fog_hint;
    GLenum smooth_hint[3]; /* points, lines, polygons */

    /* An entry is allocated the first time the stack reaches it. */
    struct sxgl_attrib* attribs[SXGL_ATTRIB_DEPTH];
    int attrib_top; /* entries in use */
    struct sxgl_client_attrib client_attribs[SXGL_CLIENT_ATTRIB_DEPTH];
    int client_attrib_top;

    struct sxgl_pipeline pipeline;
    int pipeline_dirty;

    /* bounding box of what was written since the last swap */
    int damage_x0;
    int damage_y0;
    int damage_x1;
    int damage_y1;

    struct sxgl_stats stats;
    /* Cold: the framebuffer's rarely changed state, evaluators, selection and
     * feedback, after the state every draw reads. The framebuffer: one colour
     * image, which the front and the back both name (sxgl_drawn_mask). */
    GLenum draw_buffer;
    GLenum read_buffer;
    int dither;
    int colour_logic_op;
    int index_logic_op; /* colour index mode only: kept, no effect */
    GLenum logic_op_mode;
    float accum_clear[4]; /* no accumulation buffer to clear */
    GLuint index_mask; /* colour index mode only */
    float clear_index;
    /* Evaluators: [0] the 1D maps, [1] the 2D ones (sxgl_map_slot). */
    struct sxgl_map {
        int order[2]; /* u, and v for a 2D map */
        float domain[4]; /* u1, u2, v1, v2 */
        float* points; /* u-major, packed; NULL until defined: k_sxgl_map_initial */
    } maps[2][SXGL_MAPS];
    int map_enabled[2][SXGL_MAPS];
    int auto_normal;
    /* Selection and feedback: what GL_SELECT and GL_FEEDBACK write. The
     * counts run past the sizes, which is how an overflow shows. */
    GLenum render_mode;
    GLuint* select_buffer;
    size_t select_size;
    size_t select_count;
    GLuint select_hits;
    int select_hit; /* a primitive hit since the name stack last changed */
    float select_min, select_max;
    GLuint name_stack[SXGL_MAX_NAME_STACK];
    int name_depth;
    GLfloat* feedback_buffer;
    size_t feedback_size;
    size_t feedback_count;
    GLenum feedback_type;
    int feedback_reset; /* the next segment starts a strip: GL_LINE_RESET_TOKEN */
    int grid_segments[3]; /* 1D n; 2D n and m */
    float grid1_domain[2];
    float grid2_domain[4];
};

static struct sxgl_context* g_sxgl_current;

/* ------------------------------------------------------------------------
 * Errors and the debug layer
 * ------------------------------------------------------------------------ */

static const char* sxgl_error_name(GLenum error)
{
    switch (error) {
    case GL_INVALID_ENUM:
        return "GL_INVALID_ENUM";
    case GL_INVALID_VALUE:
        return "GL_INVALID_VALUE";
    case GL_INVALID_OPERATION:
        return "GL_INVALID_OPERATION";
    case GL_STACK_OVERFLOW:
        return "GL_STACK_OVERFLOW";
    case GL_STACK_UNDERFLOW:
        return "GL_STACK_UNDERFLOW";
    case GL_OUT_OF_MEMORY:
        return "GL_OUT_OF_MEMORY";
    default:
        return "GL_NO_ERROR";
    }
}

static size_t sxgl_append(char* out, size_t used, size_t capacity, const char* text)
{
    while (text != 0 && *text != '\0' && used + 1 < capacity) {
        out[used++] = *text++;
    }
    out[used] = '\0';
    return used;
}

/* Raises `error` from `call`: sticky for glGetError (the first one wins, as in
 * GL), and reported to the debug sink with the reason, every time. */
static void sxgl_raise(struct sxgl_context* context, GLenum error, const char* call, const char* reason)
{
    char message[160];
    size_t used = 0;

    if (context->error == GL_NO_ERROR) {
        context->error = error;
    }
    if (context->sink == 0) {
        return;
    }
    message[0] = '\0';
    used = sxgl_append(message, used, sizeof(message), call);
    used = sxgl_append(message, used, sizeof(message), ": ");
    used = sxgl_append(message, used, sizeof(message), sxgl_error_name(error));
    if (reason != 0) {
        used = sxgl_append(message, used, sizeof(message), " (");
        used = sxgl_append(message, used, sizeof(message), reason);
        used = sxgl_append(message, used, sizeof(message), ")");
    }
    context->sink(message, context->sink_user);
}

/* The prologue of every entry point that may not run between glBegin and
 * glEnd. Returns the current context, or 0 when the call must be ignored. */
static struct sxgl_context* sxgl_enter(const char* call)
{
    struct sxgl_context* context = g_sxgl_current;

    if (context == 0) {
        return 0;
    }
    if (context->inside_begin) {
        sxgl_raise(context, GL_INVALID_OPERATION, call, "inside glBegin/glEnd");
        return 0;
    }
    return context;
}

/* Between glNewList and glEndList a command goes to the list instead of
 * running: this opens every entry point that a list can hold, before any
 * other check, because its errors belong to the execution. */
static inline int sxgl_recording(void)
{
    return g_sxgl_current != 0 && g_sxgl_current->lists.recording;
}

#define SXGL_SAVE(name, ...)                                                         \
    do {                                                                             \
        if (sxgl_recording()) {                                                      \
            sxgl_list_record(&g_sxgl_current->lists, SXGL_OP_##name, __VA_ARGS__);   \
            return;                                                                  \
        }                                                                            \
    } while (0)

/* ------------------------------------------------------------------------
 * Matrices
 * ------------------------------------------------------------------------ */

static void sxgl_matrix_identity(struct sxgl_matrix* out)
{
    memset(out, 0, sizeof(*out));
    out->m[0] = 1.0f;
    out->m[5] = 1.0f;
    out->m[10] = 1.0f;
    out->m[15] = 1.0f;
}

/* out = left * right; out may alias neither. */
static void sxgl_matrix_multiply(struct sxgl_matrix* out, const struct sxgl_matrix* left, const struct sxgl_matrix* right)
{
    int column;
    int row;

    for (column = 0; column < 4; ++column) {
        for (row = 0; row < 4; ++row) {
            out->m[column * 4 + row] =
                left->m[0 * 4 + row] * right->m[column * 4 + 0] +
                left->m[1 * 4 + row] * right->m[column * 4 + 1] +
                left->m[2 * 4 + row] * right->m[column * 4 + 2] +
                left->m[3 * 4 + row] * right->m[column * 4 + 3];
        }
    }
}

static void sxgl_transform(const struct sxgl_matrix* matrix, const float in[4], float out[4])
{
    const float* m = matrix->m;

    out[0] = m[0] * in[0] + m[4] * in[1] + m[8] * in[2] + m[12] * in[3];
    out[1] = m[1] * in[0] + m[5] * in[1] + m[9] * in[2] + m[13] * in[3];
    out[2] = m[2] * in[0] + m[6] * in[1] + m[10] * in[2] + m[14] * in[3];
    out[3] = m[3] * in[0] + m[7] * in[1] + m[11] * in[2] + m[15] * in[3];
}

static struct sxgl_matrix* sxgl_current_matrix(struct sxgl_context* context)
{
    if (context->matrix_mode == GL_PROJECTION) {
        return &context->projection[context->projection_top];
    }
    if (context->matrix_mode == GL_TEXTURE) {
        return &context->texture_matrix[context->texture_top];
    }
    return &context->modelview[context->modelview_top];
}

static void sxgl_matrix_changed(struct sxgl_context* context)
{
    if (context->matrix_mode == GL_MODELVIEW) {
        context->normal_matrix_dirty = 1;
    } else if (context->matrix_mode == GL_TEXTURE) {
        const float* m = context->texture_matrix[context->texture_top].m;
        int index;

        context->texture_matrix_identity = 1;
        for (index = 0; index < 16; ++index) {
            if (m[index] != (index % 5 == 0 ? 1.0f : 0.0f)) {
                context->texture_matrix_identity = 0;
            }
        }
    }
}

/* The current matrix times `factor`, the way every glRotate/glTranslate does. */
static void sxgl_multiply_current(struct sxgl_context* context, const struct sxgl_matrix* factor)
{
    struct sxgl_matrix* current = sxgl_current_matrix(context);
    struct sxgl_matrix product;

    sxgl_matrix_multiply(&product, current, factor);
    *current = product;
    sxgl_matrix_changed(context);
}

/* The inverse transpose of the modelview's upper 3x3, which carries normals
 * correctly under non-uniform scale. */
static void sxgl_update_normal_matrix(struct sxgl_context* context)
{
    const float* m = context->modelview[context->modelview_top].m;
    float a = m[0], b = m[4], c = m[8];
    float d = m[1], e = m[5], f = m[9];
    float g = m[2], h = m[6], i = m[10];
    float cofactor[9];
    float determinant;
    float inverse;
    int index;

    cofactor[0] = e * i - f * h;
    cofactor[1] = -(d * i - f * g);
    cofactor[2] = d * h - e * g;
    cofactor[3] = -(b * i - c * h);
    cofactor[4] = a * i - c * g;
    cofactor[5] = -(a * h - b * g);
    cofactor[6] = b * f - c * e;
    cofactor[7] = -(a * f - c * d);
    cofactor[8] = a * e - b * d;
    determinant = a * cofactor[0] + b * cofactor[1] + c * cofactor[2];
    inverse = fabsf(determinant) > 1e-12f ? 1.0f / determinant : 0.0f;
    /* The cofactor matrix over the determinant is the inverse transpose:
     * row r of cofactor[] is what multiplies the normal into component r. */
    for (index = 0; index < 9; ++index) {
        context->normal_matrix[index] = cofactor[index] * inverse;
    }
    context->normal_matrix_dirty = 0;
}

/* ------------------------------------------------------------------------
 * Context
 * ------------------------------------------------------------------------ */

static int sxgl_bitmap_usable(const struct sx_bitmap* colour)
{
    return colour != 0 && colour->pixels != 0 && colour->info.width > 0 && colour->info.height > 0 &&
        colour->info.width <= (uint32_t)SXGL_MAX_WINDOW_COORD &&
        colour->info.height <= (uint32_t)SXGL_MAX_WINDOW_COORD &&
        colour->info.pitch >= colour->info.width * 4u &&
        (colour->format == SX_PIXEL_FORMAT_BGRX8888 || colour->format == SX_PIXEL_FORMAT_BGRA8888);
}

static void sxgl_reset_rectangles(struct sxgl_context* context)
{
    context->viewport_x = 0;
    context->viewport_y = 0;
    context->viewport_width = context->width;
    context->viewport_height = context->height;
    context->scissor_x = 0;
    context->scissor_y = 0;
    context->scissor_width = context->width;
    context->scissor_height = context->height;
}

static int sxgl_attach(struct sxgl_context* context, const struct sx_bitmap* colour)
{
    int width = (int)colour->info.width;
    int height = (int)colour->info.height;
    int needed = width * height;
    int index;

    if (needed > context->buffer_capacity) {
        float* depth = (float*)malloc((size_t)needed * sizeof(float));
        uint8_t* stencil = (uint8_t*)malloc((size_t)needed);
        if (depth == 0 || stencil == 0) {
            free(depth);
            free(stencil);
            return -1;
        }
        free(context->depth);
        free(context->stencil);
        context->depth = depth;
        context->stencil = stencil;
        context->buffer_capacity = needed;
    }
    context->colour = *colour;
    context->alpha_bits = colour->format == SX_PIXEL_FORMAT_BGRA8888 ? 0xff000000u : 0u;
    context->width = width;
    context->height = height;
    for (index = 0; index < needed; ++index) {
        context->depth[index] = 1.0f;
    }
    memset(context->stencil, 0, (size_t)needed);
    sxgl_reset_rectangles(context);
    context->pipeline_dirty = 1;
    return 0;
}

static void sxgl_set4(float out[4], float a, float b, float c, float d)
{
    out[0] = a;
    out[1] = b;
    out[2] = c;
    out[3] = d;
}

static void sxgl_texture_free_levels(struct sxgl_texture* texture)
{
    int level;

    for (level = 0; level < SXGL_MAX_TEXTURE_LEVELS; ++level) {
        free(texture->levels[level].texels);
        texture->levels[level].texels = 0;
    }
}

/* A new texture object, in GL's initial state. Its minification filter is
 * GL_NEAREST_MIPMAP_LINEAR, so a texture with level 0 alone is incomplete
 * until the filter changes or the other levels arrive, as in GL. */
static void sxgl_texture_init(struct sxgl_texture* texture)
{
    memset(texture, 0, sizeof(*texture));
    texture->min_filter = GL_NEAREST_MIPMAP_LINEAR;
    texture->mag_filter = GL_LINEAR;
    texture->wrap_s = GL_REPEAT;
    texture->wrap_t = GL_REPEAT;
    texture->priority = 1.0f;
}

static int sxgl_is_mipmap_filter(GLenum filter)
{
    return filter == GL_NEAREST_MIPMAP_NEAREST || filter == GL_LINEAR_MIPMAP_NEAREST ||
        filter == GL_NEAREST_MIPMAP_LINEAR || filter == GL_LINEAR_MIPMAP_LINEAR;
}

static struct sxgl_texture* sxgl_texture_object(struct sxgl_context* context, GLuint name)
{
    if (name == 0 || name > context->texture_capacity) {
        return 0;
    }
    return context->textures[name - 1];
}

/* The texture bound to GL_TEXTURE_1D (dimensions 1) or GL_TEXTURE_2D (2):
 * NULL only when it was deleted under a saved attribute group. */
static struct sxgl_texture* sxgl_target_texture(struct sxgl_context* context, int dimensions)
{
    if (dimensions == 1) {
        return context->bound_texture_1d == 0 ? &context->default_texture_1d
                                              : sxgl_texture_object(context, context->bound_texture_1d);
    }
    return context->bound_texture == 0 ? &context->default_texture
                                       : sxgl_texture_object(context, context->bound_texture);
}

/* The texture drawing uses: GL_TEXTURE_2D wins over GL_TEXTURE_1D. */
static struct sxgl_texture* sxgl_active_texture(struct sxgl_context* context)
{
    return context->texture_2d ? sxgl_target_texture(context, 2)
        : context->texture_1d  ? sxgl_target_texture(context, 1)
                               : 0;
}

/* A 1D texture is sampled at t = 0.5, the centre of its one row, whatever
 * the program's t: q times that, as a coordinate over w is. */
static inline float sxgl_t_over_w(const struct sxgl_context* context, float t, float q)
{
    return !context->texture_2d && context->texture_1d ? 0.5f * q : t;
}

/* Internal formats 1..4 are the base formats by another name. */
static GLenum sxgl_internal_name(GLint format)
{
    static const GLenum names[5] = {0, GL_LUMINANCE, GL_LUMINANCE_ALPHA, GL_RGB, GL_RGBA};
    return format >= 1 && format <= 4 ? names[format] : (GLenum)format;
}

/* The base format of an internal format, or 0 when it is not one. Every
 * format is stored as eight bits per channel, whatever its resolution. */
static GLenum sxgl_base_format(GLint format)
{
    GLenum name = sxgl_internal_name(format);

    switch (name) {
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_LUMINANCE_ALPHA:
    case GL_INTENSITY:
    case GL_RGB:
    case GL_RGBA:
        return name;
    case GL_BGRA:
        return GL_RGBA;
    case GL_R3_G3_B2:
        return GL_RGB;
    default:
        break;
    }
    if (name >= GL_ALPHA4 && name <= GL_ALPHA16) {
        return GL_ALPHA;
    }
    if (name >= GL_LUMINANCE4 && name <= GL_LUMINANCE16) {
        return GL_LUMINANCE;
    }
    if (name >= GL_LUMINANCE4_ALPHA4 && name <= GL_LUMINANCE16_ALPHA16) {
        return GL_LUMINANCE_ALPHA;
    }
    if (name >= GL_INTENSITY4 && name <= GL_INTENSITY16) {
        return GL_INTENSITY;
    }
    if (name >= GL_RGB4 && name <= GL_RGB16) {
        return GL_RGB;
    }
    return name >= GL_RGBA2 && name <= GL_RGBA16 ? GL_RGBA : 0;
}

/* Where an environment leaves its formula over the four channels, by the
 * texture's base format (OpenGL 1.1, tables 3.11 and 3.12). Absent channels
 * read as 1, which settles GL_MODULATE by itself. */
static int sxgl_env_rule(GLenum env, GLenum base_format)
{
    if (env == GL_REPLACE || env == GL_BLEND) {
        if (base_format == GL_ALPHA) {
            return SXGL_ENV_KEEP_RGB;
        }
        if (base_format == GL_INTENSITY) {
            return env == GL_BLEND ? SXGL_ENV_BLEND_ALPHA : SXGL_ENV_WHOLE;
        }
        if (base_format == GL_RGB || base_format == GL_LUMINANCE) {
            return SXGL_ENV_KEEP_ALPHA;
        }
    }
    return SXGL_ENV_WHOLE;
}

/* How many levels sampling uses, from level 0: 1 with a filter that does not
 * mipmap, the whole chain down to 1x1 with one that does, and 0 when the
 * texture is incomplete for its filter, in which case GL textures as if
 * texturing were off. A chain is complete when every level has the size the
 * one before halves to (never below 1) and the same internal format. */
static int sxgl_texture_levels(const struct sxgl_texture* texture)
{
    const struct sxgl_texture_level* base;
    int width;
    int height;
    int level;

    if (texture == 0 || texture->levels[0].texels == 0) {
        return 0;
    }
    base = &texture->levels[0];
    if (!sxgl_is_mipmap_filter(texture->min_filter)) {
        return 1;
    }
    width = base->width;
    height = base->height;
    for (level = 1; width > 1 || height > 1; ++level) {
        const struct sxgl_texture_level* next = &texture->levels[level];
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
        if (next->texels == 0 || next->width != width || next->height != height ||
            next->border != base->border ||
            sxgl_internal_name(next->internal_format) != sxgl_internal_name(base->internal_format)) {
            return 0;
        }
    }
    return level;
}

struct sxgl_context* sxgl_context_create(const struct sx_bitmap* colour)
{
    return sxgl_context_create_ex(colour, 0u);
}

struct sxgl_context* sxgl_context_create_ex(const struct sx_bitmap* colour, unsigned flags)
{
    struct sxgl_context* context;
    int index;

    if (!sxgl_bitmap_usable(colour)) {
        return 0;
    }
    context = (struct sxgl_context*)malloc(sizeof(*context));
    if (context == 0) {
        return 0;
    }
    memset(context, 0, sizeof(*context));
    if (sxgl_attach(context, colour) != 0) {
        free(context);
        return 0;
    }

    context->depth_near = 0.0f;
    context->depth_far = 1.0f;
    context->clear_depth = 1.0f;
    context->matrix_mode = GL_MODELVIEW;
    sxgl_matrix_identity(&context->modelview[0]);
    sxgl_matrix_identity(&context->projection[0]);
    sxgl_matrix_identity(&context->texture_matrix[0]);
    context->texture_matrix_identity = 1;
    for (index = 0; index < 4; ++index) {
        context->tex_gen[index].mode = GL_EYE_LINEAR;
    }
    context->tex_gen[0].object_plane[0] = context->tex_gen[0].eye_plane[0] = 1.0f;
    context->tex_gen[1].object_plane[1] = context->tex_gen[1].eye_plane[1] = 1.0f;
    context->normal_matrix_dirty = 1;

    context->raster.position[3] = 1.0f;
    context->raster.tex[3] = 1.0f;
    sxgl_set4(context->raster.colour, 1.0f, 1.0f, 1.0f, 1.0f);
    context->raster.valid = 1;
    context->pack[SXGL_STORE_ALIGNMENT] = 4;
    context->unpack[SXGL_STORE_ALIGNMENT] = 4;
    for (index = 0; index < 5; ++index) {
        context->transfer.scale[index] = 1.0f;
    }
    context->transfer.zoom[0] = 1.0f;
    context->transfer.zoom[1] = 1.0f;
    for (index = 0; index < 10; ++index) {
        context->transfer.maps[index].size = 1;
    }

    context->depth_func = GL_LESS;
    context->depth_mask = 1;
    context->stencil_state.function = GL_ALWAYS;
    context->stencil_state.fail = GL_KEEP;
    context->stencil_state.depth_fail = GL_KEEP;
    context->stencil_state.depth_pass = GL_KEEP;
    context->stencil_state.value_mask = SXGL_STENCIL_MASK;
    context->stencil_state.write_mask = SXGL_STENCIL_MASK;
    context->colour_mask = SXGL_COLOR_MASK_RGB | SXGL_COLOR_MASK_A;
    context->draw_buffer = GL_BACK;
    context->read_buffer = GL_BACK;
    context->dither = 1;
    context->logic_op_mode = GL_COPY;
    context->index_mask = ~(GLuint)0;
    context->cull_mode = GL_BACK;
    context->front_face = GL_CCW;
    context->shade_model = GL_SMOOTH;
    context->point_size = 1.0f;
    context->line_width = 1.0f;
    context->line_stipple_repeat = 1;
    context->line_stipple_pattern = 0xffffu;
    context->alpha_func = GL_ALWAYS;
    context->blend_source = GL_ONE;
    context->blend_destination = GL_ZERO;

    for (index = 0; index < SXGL_MAX_LIGHTS; ++index) {
        struct sxgl_light* light = &context->lights[index];
        sxgl_set4(light->ambient, 0.0f, 0.0f, 0.0f, 1.0f);
        if (index == 0) {
            sxgl_set4(light->diffuse, 1.0f, 1.0f, 1.0f, 1.0f);
            sxgl_set4(light->specular, 1.0f, 1.0f, 1.0f, 1.0f);
        } else {
            sxgl_set4(light->diffuse, 0.0f, 0.0f, 0.0f, 1.0f);
            sxgl_set4(light->specular, 0.0f, 0.0f, 0.0f, 1.0f);
        }
        sxgl_set4(light->position, 0.0f, 0.0f, 1.0f, 0.0f);
        light->spot_direction[0] = 0.0f;
        light->spot_direction[1] = 0.0f;
        light->spot_direction[2] = -1.0f;
        light->spot_cutoff = 180.0f;
        light->spot_cos_cutoff = -1.0f;
        light->attenuation[0] = 1.0f;
    }
    sxgl_set4(context->light_model_ambient, 0.2f, 0.2f, 0.2f, 1.0f);
    for (index = 0; index < 2; ++index) {
        struct sxgl_material* material = &context->materials[index];
        sxgl_set4(material->ambient, 0.2f, 0.2f, 0.2f, 1.0f);
        sxgl_set4(material->diffuse, 0.8f, 0.8f, 0.8f, 1.0f);
        sxgl_set4(material->specular, 0.0f, 0.0f, 0.0f, 1.0f);
        sxgl_set4(material->emission, 0.0f, 0.0f, 0.0f, 1.0f);
        material->colour_indexes[1] = 1.0f;
        material->colour_indexes[2] = 1.0f;
    }
    context->colour_material_face = GL_FRONT_AND_BACK;
    context->colour_material_mode = GL_AMBIENT_AND_DIFFUSE;

    context->fog_mode = GL_EXP;
    context->fog_density = 1.0f;
    context->fog_start = 0.0f;
    context->fog_end = 1.0f;

    context->perspective_hint = GL_DONT_CARE;
    context->fog_hint = GL_DONT_CARE;
    context->smooth_hint[0] = context->smooth_hint[1] = context->smooth_hint[2] = GL_DONT_CARE;
    context->vertex_array.size = context->colour_array.size = context->tex_array.size = 4;
    context->vertex_array.type = context->colour_array.type = GL_FLOAT;
    context->normal_array.type = context->tex_array.type = GL_FLOAT;
    context->normal_array.size = 3;
    context->index_array.type = GL_FLOAT;
    context->index_array.size = 1;

    context->texture_env = GL_MODULATE;
    context->polygon_mode[0] = GL_FILL;
    context->polygon_mode[1] = GL_FILL;
    memset(context->polygon_stipple_pattern, 0xff, sizeof(context->polygon_stipple_pattern));
    context->current_edge_flag = 1;
    context->edge_flag_array.size = 1;
    context->edge_flag_array.type = GL_UNSIGNED_BYTE;
    sxgl_texture_init(&context->default_texture);
    context->default_texture.dimensions = 2;
    sxgl_texture_init(&context->default_texture_1d);
    context->default_texture_1d.dimensions = 1;
    sxgl_set4(context->current_colour, 1.0f, 1.0f, 1.0f, 1.0f);
    context->current_normal[2] = 1.0f;
    context->current_tex[3] = 1.0f;
    context->current_index = 1.0f;
    for (index = 0; index < SXGL_MAPS; ++index) {
        int dimension;
        for (dimension = 0; dimension < 2; ++dimension) {
            context->maps[dimension][index].order[0] = 1;
            context->maps[dimension][index].order[1] = 1;
            context->maps[dimension][index].domain[1] = 1.0f;
            context->maps[dimension][index].domain[3] = 1.0f;
        }
    }
    context->grid_segments[0] = context->grid_segments[1] = context->grid_segments[2] = 1;
    context->render_mode = GL_RENDER;
    context->feedback_type = GL_2D;
    context->select_min = 1.0f;
    context->grid1_domain[1] = 1.0f;
    context->grid2_domain[1] = 1.0f;
    context->grid2_domain[3] = 1.0f;
    context->raster.index = 1.0f;

    context->damage_x0 = context->width;
    context->damage_y0 = context->height;
    context->pipeline_dirty = 1;
    if ((flags & SXGL_CONTEXT_SOFTWARE) == 0) {
        context->gpu = sxgl_gpu_create(context->width, context->height);
    }
    return context;
}

int sxgl_context_backend(const struct sxgl_context* context)
{
    return context != 0 && context->gpu != 0 ? SXGL_BACKEND_GPU : SXGL_BACKEND_SOFTWARE;
}

/* The GPU refused a call (a lost device, a full table): drop it for good and
 * carry on in software. What it had drawn this frame is lost. */
static void sxgl_gpu_lost(struct sxgl_context* context)
{
    sxgl_gpu_destroy(context->gpu);
    context->gpu = 0;
    if (context->sink != 0) {
        context->sink("sxgl: the GPU backend failed; rasterizing in software", context->sink_user);
    }
}

int sxgl_context_resize(struct sxgl_context* context, const struct sx_bitmap* colour)
{
    if (context == 0 || !sxgl_bitmap_usable(colour) || context->inside_begin) {
        return -1;
    }
    if (sxgl_attach(context, colour) != 0) {
        return -1;
    }
    if (context->gpu != 0 && sxgl_gpu_resize(context->gpu, context->width, context->height) != 0) {
        sxgl_gpu_lost(context);
    }
    context->damage_x0 = 0;
    context->damage_y0 = 0;
    context->damage_x1 = 0;
    context->damage_y1 = 0;
    return 0;
}

static void sxgl_maps_free(struct sxgl_context* context);
static void sxgl_feedback_point(struct sxgl_context* context, const struct sxgl_vertex* vertex);
static void sxgl_feedback_line(struct sxgl_context* context, const struct sxgl_vertex* a, const struct sxgl_vertex* b);
static void sxgl_feedback_polygon(struct sxgl_context* context, const struct sxgl_vertex* vertices, int count);
static void sxgl_feedback_pixels(struct sxgl_context* context, GLenum token);
static void sxgl_select_hit(struct sxgl_context* context, float z);

void sxgl_context_destroy(struct sxgl_context* context)
{
    GLuint index;

    if (context == 0) {
        return;
    }
    if (g_sxgl_current == context) {
        g_sxgl_current = 0;
    }
    /* First: it clears the textures' pointers to their GPU copies. */
    sxgl_gpu_destroy(context->gpu);
    context->gpu = 0;
    sxgl_texture_free_levels(&context->default_texture);
    sxgl_texture_free_levels(&context->default_texture_1d);
    for (index = 0; index < context->texture_capacity; ++index) {
        if (context->textures[index] != 0) {
            sxgl_texture_free_levels(context->textures[index]);
            free(context->textures[index]);
        }
    }
    sxgl_list_destroy(&context->lists);
    for (index = 0; index < SXGL_ATTRIB_DEPTH; ++index) {
        free(context->attribs[index]);
    }
    free(context->textures);
    free(context->polygon_vertices);
    sxgl_maps_free(context);
    free(context->depth);
    free(context->stencil);
    free(context);
}

void sxgl_make_current(struct sxgl_context* context)
{
    g_sxgl_current = context;
}

struct sxgl_context* sxgl_get_current(void)
{
    return g_sxgl_current;
}

static void sxgl_damage(struct sxgl_context* context, int x0, int y0, int x1, int y1)
{
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    if (context->damage_x1 <= context->damage_x0 || context->damage_y1 <= context->damage_y0) {
        context->damage_x0 = x0;
        context->damage_y0 = y0;
        context->damage_x1 = x1;
        context->damage_y1 = y1;
        return;
    }
    if (x0 < context->damage_x0) {
        context->damage_x0 = x0;
    }
    if (y0 < context->damage_y0) {
        context->damage_y0 = y0;
    }
    if (x1 > context->damage_x1) {
        context->damage_x1 = x1;
    }
    if (y1 > context->damage_y1) {
        context->damage_y1 = y1;
    }
}

void sxgl_swap_buffers(struct sxgl_context* context, struct sx_rect* damage)
{
    if (damage != 0) {
        damage->x = 0;
        damage->y = 0;
        damage->width = 0;
        damage->height = 0;
    }
    if (context == 0) {
        return;
    }
    if (context->gpu != 0 &&
        sxgl_gpu_read(context->gpu, &context->colour, context->alpha_bits, context->damage_x0, context->damage_y0,
            context->damage_x1, context->damage_y1) != 0) {
        sxgl_gpu_lost(context);
    }
    if (damage != 0 && context->damage_x1 > context->damage_x0 && context->damage_y1 > context->damage_y0) {
        damage->x = context->damage_x0;
        damage->y = context->damage_y0;
        damage->width = context->damage_x1 - context->damage_x0;
        damage->height = context->damage_y1 - context->damage_y0;
    }
    context->damage_x0 = 0;
    context->damage_y0 = 0;
    context->damage_x1 = 0;
    context->damage_y1 = 0;
}

void sxgl_set_debug_sink(struct sxgl_context* context, sxgl_debug_sink sink, void* user)
{
    if (context == 0) {
        return;
    }
    context->sink = sink;
    context->sink_user = user;
}

void sxgl_get_stats(const struct sxgl_context* context, struct sxgl_stats* out)
{
    if (out == 0) {
        return;
    }
    if (context == 0) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = context->stats;
}

void sxgl_reset_stats(struct sxgl_context* context)
{
    if (context != 0) {
        memset(&context->stats, 0, sizeof(context->stats));
    }
}

/* ------------------------------------------------------------------------
 * Queries and capabilities
 * ------------------------------------------------------------------------ */

GLenum glGetError(void)
{
    struct sxgl_context* context = g_sxgl_current;
    GLenum error;

    if (context == 0) {
        return GL_NO_ERROR;
    }
    error = context->error;
    context->error = GL_NO_ERROR;
    return error;
}

const GLubyte* glGetString(GLenum name)
{
    struct sxgl_context* context = sxgl_enter("glGetString");

    if (context == 0) {
        return 0;
    }
    switch (name) {
    case GL_VENDOR:
        return (const GLubyte*)"SavanXP";
    case GL_RENDERER:
        return (const GLubyte*)(context->gpu != 0 ? "SxGL on virgl" : "SxGL software rasterizer");
    case GL_VERSION:
        /* All of OpenGL 1.1 (docs/roadmaps/open/SXGL_VERSIONS_ROADMAP.md,
         * step 1): every call, on both backends. */
        return (const GLubyte*)"1.1 SxGL";
    case GL_EXTENSIONS:
        return (const GLubyte*)sxgl_extension_string();
    default:
        sxgl_raise(context, GL_INVALID_ENUM, "glGetString", 0);
        return 0;
    }
}

static int sxgl_get_matrix(struct sxgl_context* context, GLenum name, GLfloat* out)
{
    const struct sxgl_matrix* matrix;

    if (name == GL_MODELVIEW_MATRIX) {
        matrix = &context->modelview[context->modelview_top];
    } else if (name == GL_PROJECTION_MATRIX) {
        matrix = &context->projection[context->projection_top];
    } else if (name == GL_TEXTURE_MATRIX) {
        matrix = &context->texture_matrix[context->texture_top];
    } else {
        return 0;
    }
    memcpy(out, matrix->m, sizeof(matrix->m));
    return 1;
}

static GLint sxgl_colour_to_int(float value);

/* Stencil masks keep the supplied unsigned value for queries. Only the
 * low stencil-buffer bits participate in drawing and clearing. */
static int sxgl_get_stencil_state(const struct sxgl_context* context, GLenum name, GLuint* out)
{
    const struct sxgl_stencil_state* stencil = &context->stencil_state;

    switch (name) {
    case GL_STENCIL_BITS: *out = SXGL_STENCIL_BITS; return 1;
    case GL_STENCIL_FUNC: *out = stencil->function; return 1;
    case GL_STENCIL_REF: *out = (GLuint)stencil->reference; return 1;
    case GL_STENCIL_VALUE_MASK: *out = stencil->value_mask; return 1;
    case GL_STENCIL_WRITEMASK: *out = stencil->write_mask; return 1;
    case GL_STENCIL_FAIL: *out = stencil->fail; return 1;
    case GL_STENCIL_PASS_DEPTH_FAIL: *out = stencil->depth_fail; return 1;
    case GL_STENCIL_PASS_DEPTH_PASS: *out = stencil->depth_pass; return 1;
    case GL_STENCIL_CLEAR_VALUE: *out = context->clear_stencil; return 1;
    default: return 0;
    }
}

static int sxgl_pixel_store_index(GLenum name)
{
    if (name >= GL_PACK_SWAP_BYTES && name <= GL_PACK_ALIGNMENT) {
        return (int)(name - GL_PACK_SWAP_BYTES);
    }
    if (name >= GL_UNPACK_SWAP_BYTES && name <= GL_UNPACK_ALIGNMENT) {
        return (int)(name - GL_UNPACK_SWAP_BYTES);
    }
    return -1;
}

static int sxgl_get_pixel_store(const struct sxgl_context* context, GLenum name, GLint* out)
{
    int index = sxgl_pixel_store_index(name);
    if (index < 0) {
        return 0;
    }
    *out = (name >= GL_PACK_SWAP_BYTES ? context->pack : context->unpack)[index];
    return 1;
}

static float* sxgl_pixel_transfer_real(struct sxgl_pixel_transfer* transfer, GLenum name)
{
    switch (name) {
    case GL_RED_SCALE: return &transfer->scale[0];
    case GL_GREEN_SCALE: return &transfer->scale[1];
    case GL_BLUE_SCALE: return &transfer->scale[2];
    case GL_ALPHA_SCALE: return &transfer->scale[3];
    case GL_DEPTH_SCALE: return &transfer->scale[4];
    case GL_RED_BIAS: return &transfer->bias[0];
    case GL_GREEN_BIAS: return &transfer->bias[1];
    case GL_BLUE_BIAS: return &transfer->bias[2];
    case GL_ALPHA_BIAS: return &transfer->bias[3];
    case GL_DEPTH_BIAS: return &transfer->bias[4];
    case GL_ZOOM_X: return &transfer->zoom[0];
    case GL_ZOOM_Y: return &transfer->zoom[1];
    default: return 0;
    }
}

static int sxgl_get_pixel_integer(const struct sxgl_context* context, GLenum name, GLint* out)
{
    if (name >= GL_PIXEL_MAP_I_TO_I_SIZE && name <= GL_PIXEL_MAP_A_TO_A_SIZE) {
        *out = context->transfer.maps[name - GL_PIXEL_MAP_I_TO_I_SIZE].size;
        return 1;
    }
    switch (name) {
    case GL_MAX_PIXEL_MAP_TABLE: *out = SXGL_MAX_PIXEL_MAP_TABLE; return 1;
    case GL_MAP_COLOR: *out = context->transfer.map_colour; return 1;
    case GL_MAP_STENCIL: *out = context->transfer.map_stencil; return 1;
    case GL_INDEX_SHIFT: *out = context->transfer.index_shift; return 1;
    case GL_INDEX_OFFSET: *out = context->transfer.index_offset; return 1;
    case GL_LIST_BASE: *out = (GLint)context->lists.base; return 1;
    case GL_LIST_INDEX: *out = (GLint)context->lists.index; return 1;
    case GL_LIST_MODE: *out = (GLint)context->lists.mode; return 1;
    case GL_MAX_LIST_NESTING: *out = SXGL_MAX_LIST_NESTING; return 1;
    case GL_MAX_ATTRIB_STACK_DEPTH: *out = SXGL_ATTRIB_DEPTH; return 1;
    case GL_ATTRIB_STACK_DEPTH: *out = context->attrib_top; return 1;
    case GL_MAX_CLIENT_ATTRIB_STACK_DEPTH: *out = SXGL_CLIENT_ATTRIB_DEPTH; return 1;
    case GL_CLIENT_ATTRIB_STACK_DEPTH: *out = context->client_attrib_top; return 1;
    case GL_MODELVIEW_STACK_DEPTH: *out = context->modelview_top + 1; return 1;
    case GL_PROJECTION_STACK_DEPTH: *out = context->projection_top + 1; return 1;
    case GL_TEXTURE_STACK_DEPTH: *out = context->texture_top + 1; return 1;
    case GL_MAX_MODELVIEW_STACK_DEPTH: *out = SXGL_MODELVIEW_DEPTH; return 1;
    case GL_MAX_PROJECTION_STACK_DEPTH: *out = SXGL_PROJECTION_DEPTH; return 1;
    case GL_MAX_TEXTURE_STACK_DEPTH: *out = SXGL_TEXTURE_DEPTH; return 1;
    case GL_MAX_CLIP_PLANES: *out = SXGL_MAX_CLIP_PLANES; return 1;
    case GL_MAX_LIGHTS: *out = SXGL_MAX_LIGHTS; return 1;
    case GL_MAX_TEXTURE_SIZE: *out = SXGL_MAX_TEXTURE_SIZE; return 1;
    case GL_MATRIX_MODE: *out = (GLint)context->matrix_mode; return 1;
    case GL_TEXTURE_BINDING_2D: *out = (GLint)context->bound_texture; return 1;
    case GL_TEXTURE_BINDING_1D: *out = (GLint)context->bound_texture_1d; return 1;
    case GL_CULL_FACE_MODE: *out = (GLint)context->cull_mode; return 1;
    case GL_FRONT_FACE: *out = (GLint)context->front_face; return 1;
    case GL_DEPTH_WRITEMASK: *out = context->depth_mask; return 1;
    case GL_DEPTH_FUNC: *out = (GLint)context->depth_func; return 1;
    case GL_ALPHA_TEST_FUNC: *out = (GLint)context->alpha_func; return 1;
    case GL_BLEND_SRC: *out = (GLint)context->blend_source; return 1;
    case GL_BLEND_DST: *out = (GLint)context->blend_destination; return 1;
    case GL_FOG_MODE: *out = (GLint)context->fog_mode; return 1;
    case GL_PERSPECTIVE_CORRECTION_HINT: *out = (GLint)context->perspective_hint; return 1;
    case GL_SUBPIXEL_BITS: *out = SXGL_SUBPIXEL_BITS; return 1;
    /* The RGB visual both backends share: no destination alpha (the GPU's
     * depth is 24 bits, and the software one a float). */
    case GL_RED_BITS:
    case GL_GREEN_BITS:
    case GL_BLUE_BITS: *out = 8; return 1;
    case GL_DEPTH_BITS: *out = 24; return 1;
    case GL_RGBA_MODE: *out = 1; return 1;
    case GL_ALPHA_BITS:
    case GL_INDEX_BITS:
    case GL_ACCUM_RED_BITS:
    case GL_ACCUM_GREEN_BITS:
    case GL_ACCUM_BLUE_BITS:
    case GL_ACCUM_ALPHA_BITS:
    case GL_AUX_BUFFERS:
    case GL_INDEX_MODE:
    case GL_STEREO: *out = 0; return 1;
    case GL_INDEX_ARRAY_TYPE: *out = (GLint)context->index_array.type; return 1;
    case GL_INDEX_ARRAY_STRIDE: *out = context->index_array.stride; return 1;
    case GL_EDGE_FLAG_ARRAY_STRIDE: *out = context->edge_flag_array.stride; return 1;
    case GL_FOG_HINT: *out = (GLint)context->fog_hint; return 1;
    case GL_DRAW_BUFFER: *out = (GLint)context->draw_buffer; return 1;
    case GL_READ_BUFFER: *out = (GLint)context->read_buffer; return 1;
    case GL_LOGIC_OP_MODE: *out = (GLint)context->logic_op_mode; return 1;
    case GL_INDEX_WRITEMASK: *out = (GLint)context->index_mask; return 1;
    case GL_DOUBLEBUFFER: *out = 1; return 1;
    case GL_MAX_EVAL_ORDER: *out = SXGL_MAX_EVAL_ORDER; return 1;
    case GL_RENDER_MODE: *out = (GLint)context->render_mode; return 1;
    case GL_NAME_STACK_DEPTH: *out = context->name_depth; return 1;
    case GL_MAX_NAME_STACK_DEPTH: *out = SXGL_MAX_NAME_STACK; return 1;
    case GL_SELECTION_BUFFER_SIZE: *out = (GLint)context->select_size; return 1;
    case GL_FEEDBACK_BUFFER_SIZE: *out = (GLint)context->feedback_size; return 1;
    case GL_FEEDBACK_BUFFER_TYPE: *out = (GLint)context->feedback_type; return 1;
    case GL_MAP1_GRID_SEGMENTS: *out = context->grid_segments[0]; return 1;
    case GL_POINT_SMOOTH_HINT:
    case GL_LINE_SMOOTH_HINT:
    case GL_POLYGON_SMOOTH_HINT: *out = (GLint)context->smooth_hint[name - GL_POINT_SMOOTH_HINT]; return 1;
    case GL_VERTEX_ARRAY_SIZE: *out = context->vertex_array.size; return 1;
    case GL_VERTEX_ARRAY_TYPE: *out = (GLint)context->vertex_array.type; return 1;
    case GL_VERTEX_ARRAY_STRIDE: *out = context->vertex_array.stride; return 1;
    case GL_NORMAL_ARRAY_TYPE: *out = (GLint)context->normal_array.type; return 1;
    case GL_NORMAL_ARRAY_STRIDE: *out = context->normal_array.stride; return 1;
    case GL_COLOR_ARRAY_SIZE: *out = context->colour_array.size; return 1;
    case GL_COLOR_ARRAY_TYPE: *out = (GLint)context->colour_array.type; return 1;
    case GL_COLOR_ARRAY_STRIDE: *out = context->colour_array.stride; return 1;
    case GL_TEXTURE_COORD_ARRAY_SIZE: *out = context->tex_array.size; return 1;
    case GL_TEXTURE_COORD_ARRAY_TYPE: *out = (GLint)context->tex_array.type; return 1;
    case GL_TEXTURE_COORD_ARRAY_STRIDE: *out = context->tex_array.stride; return 1;
    default: return sxgl_get_pixel_store(context, name, out);
    }
}

/* Scalar or vector state shared by the queries. `colour` values (colours,
 * normals, depths and the alpha reference) map linearly to integers. */
static int sxgl_get_state(struct sxgl_context* context, GLenum name, float out[4], int* colour)
{
    const float* pixel = sxgl_pixel_transfer_real(&context->transfer, name);

    *colour = 0;
    if (pixel != 0) {
        out[0] = *pixel;
        return 1;
    }
    switch (name) {
    case GL_CURRENT_COLOR:
        memcpy(out, context->current_colour, sizeof(context->current_colour));
        *colour = 1;
        return 4;
    case GL_CURRENT_NORMAL:
        memcpy(out, context->current_normal, sizeof(context->current_normal));
        *colour = 1;
        return 3;
    case GL_CURRENT_TEXTURE_COORDS:
        memcpy(out, context->current_tex, sizeof(context->current_tex));
        return 4;
    case GL_COLOR_CLEAR_VALUE:
        memcpy(out, context->clear_colour, sizeof(context->clear_colour));
        *colour = 1;
        return 4;
    case GL_DEPTH_CLEAR_VALUE:
        out[0] = context->clear_depth;
        *colour = 1;
        return 1;
    case GL_DEPTH_RANGE:
        out[0] = context->depth_near;
        out[1] = context->depth_far;
        *colour = 1;
        return 2;
    case GL_ACCUM_CLEAR_VALUE:
        memcpy(out, context->accum_clear, sizeof(context->accum_clear));
        *colour = 1;
        return 4;
    case GL_INDEX_CLEAR_VALUE:
        out[0] = context->clear_index;
        return 1;
    case GL_MAP2_GRID_SEGMENTS:
        out[0] = (float)context->grid_segments[1];
        out[1] = (float)context->grid_segments[2];
        return 2;
    case GL_MAP1_GRID_DOMAIN:
        memcpy(out, context->grid1_domain, sizeof(context->grid1_domain));
        return 2;
    case GL_MAP2_GRID_DOMAIN:
        memcpy(out, context->grid2_domain, sizeof(context->grid2_domain));
        return 4;
    case GL_ALPHA_TEST_REF:
        out[0] = context->alpha_reference;
        *colour = 1;
        return 1;
    case GL_FOG_COLOR:
        memcpy(out, context->fog_colour, sizeof(context->fog_colour));
        *colour = 1;
        return 4;
    case GL_FOG_DENSITY:
        out[0] = context->fog_density;
        return 1;
    case GL_FOG_START:
        out[0] = context->fog_start;
        return 1;
    case GL_FOG_END:
        out[0] = context->fog_end;
        return 1;
    case GL_CURRENT_RASTER_POSITION:
        memcpy(out, context->raster.position, sizeof(context->raster.position));
        return 4;
    case GL_CURRENT_RASTER_COLOR:
        memcpy(out, context->raster.colour, sizeof(context->raster.colour));
        *colour = 1;
        return 4;
    case GL_CURRENT_RASTER_TEXTURE_COORDS:
        memcpy(out, context->raster.tex, sizeof(context->raster.tex));
        return 4;
    case GL_CURRENT_RASTER_POSITION_VALID:
        out[0] = (float)context->raster.valid;
        return 1;
    case GL_CURRENT_RASTER_DISTANCE:
        out[0] = context->raster.distance;
        return 1;
    case GL_CURRENT_INDEX:
        out[0] = context->current_index;
        return 1;
    case GL_FOG_INDEX:
        out[0] = context->fog_index;
        return 1;
    case GL_MAX_VIEWPORT_DIMS:
        out[0] = out[1] = SXGL_MAX_WINDOW_COORD;
        return 2;
    case GL_CURRENT_RASTER_INDEX:
        out[0] = context->raster.index;
        return 1;
    case GL_COLOR_WRITEMASK: {
        int channel;
        for (channel = 0; channel < 4; ++channel) {
            out[channel] = (context->colour_mask & (1u << channel)) != 0;
        }
        return 4;
    }
    case GL_POLYGON_OFFSET_FACTOR:
        out[0] = context->polygon_offset_factor;
        return 1;
    case GL_POLYGON_OFFSET_UNITS:
        out[0] = context->polygon_offset_units;
        return 1;
    case GL_POINT_SIZE:
        out[0] = context->point_size;
        return 1;
    case GL_LINE_WIDTH:
        out[0] = context->line_width;
        return 1;
    /* Smooth sizes are not rounded; aliased ones are, within the same range. */
    case GL_POINT_SIZE_RANGE:
    case GL_LINE_WIDTH_RANGE:
        out[0] = 1.0f;
        out[1] = (float)SXGL_MAX_POINT_LINE_WIDTH;
        return 2;
    case GL_POINT_SIZE_GRANULARITY:
    case GL_LINE_WIDTH_GRANULARITY:
        out[0] = 0.125f;
        return 1;
    case GL_LINE_STIPPLE_PATTERN:
        out[0] = (float)context->line_stipple_pattern;
        return 1;
    case GL_LINE_STIPPLE_REPEAT:
        out[0] = (float)context->line_stipple_repeat;
        return 1;
    case GL_LIGHT_MODEL_AMBIENT:
        memcpy(out, context->light_model_ambient, sizeof(context->light_model_ambient));
        *colour = 1;
        return 4;
    case GL_LIGHT_MODEL_LOCAL_VIEWER:
        out[0] = (float)context->light_model_local_viewer;
        return 1;
    case GL_LIGHT_MODEL_TWO_SIDE:
        out[0] = (float)context->light_model_two_side;
        return 1;
    case GL_COLOR_MATERIAL_FACE:
        out[0] = (float)context->colour_material_face;
        return 1;
    case GL_COLOR_MATERIAL_PARAMETER:
        out[0] = (float)context->colour_material_mode;
        return 1;
    case GL_SHADE_MODEL:
        out[0] = (float)context->shade_model;
        return 1;
    default:
        return 0;
    }
}

static int* sxgl_capability(struct sxgl_context* context, GLenum capability);
static struct sxgl_array* sxgl_array_for(struct sxgl_context* context, GLenum array);

/* What glEnable, or glEnableClientState, switches: both are queried alike. */
static const int* sxgl_flag(struct sxgl_context* context, GLenum name)
{
    const int* flag = sxgl_capability(context, name);
    const struct sxgl_array* array = sxgl_array_for(context, name);

    return flag != 0 ? flag : array != 0 ? &array->enabled : 0;
}

/* Every glGet (section 6.1.2): the values of `name` and how many there are,
 * 0 for a name that is not one. The four entry points only convert. */
static int sxgl_query(struct sxgl_context* context, GLenum name, double out[16], int* colour, const char* call)
{
    const int* flag = sxgl_flag(context, name);
    float values[16];
    GLuint stencil;
    GLint integer;
    int count;
    int index;

    *colour = 0;
    if (flag != 0) {
        out[0] = *flag ? 1.0 : 0.0;
        return 1;
    }
    if (sxgl_get_stencil_state(context, name, &stencil)) {
        out[0] = (double)stencil;
        return 1;
    }
    if (name == GL_VIEWPORT) {
        out[0] = context->viewport_x;
        out[1] = context->viewport_y;
        out[2] = context->viewport_width;
        out[3] = context->viewport_height;
        return 4;
    }
    if (name == GL_POLYGON_MODE) {
        out[0] = context->polygon_mode[0];
        out[1] = context->polygon_mode[1];
        return 2;
    }
    if (name == GL_EDGE_FLAG) {
        out[0] = context->current_edge_flag;
        return 1;
    }
    if (name == GL_SCISSOR_BOX) {
        out[0] = context->scissor_x;
        out[1] = context->scissor_y;
        out[2] = context->scissor_width;
        out[3] = context->scissor_height;
        return 4;
    }
    if (sxgl_get_pixel_integer(context, name, &integer)) {
        out[0] = integer;
        return 1;
    }
    count = sxgl_get_matrix(context, name, values) ? 16 : sxgl_get_state(context, name, values, colour);
    if (count == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, call, 0);
    }
    for (index = 0; index < count; ++index) {
        out[index] = values[index];
    }
    return count;
}

void glGetBooleanv(GLenum name, GLboolean* out)
{
    struct sxgl_context* context = sxgl_enter("glGetBooleanv");
    double values[16];
    int colour;
    int count;
    int index;

    if (context == 0 || out == 0) {
        return;
    }
    count = sxgl_query(context, name, values, &colour, "glGetBooleanv");
    for (index = 0; index < count; ++index) {
        out[index] = values[index] != 0.0 ? GL_TRUE : GL_FALSE;
    }
}

void glGetIntegerv(GLenum name, GLint* out)
{
    struct sxgl_context* context = sxgl_enter("glGetIntegerv");
    double values[16];
    int colour;
    int count;
    int index;

    if (context == 0 || out == 0) {
        return;
    }
    count = sxgl_query(context, name, values, &colour, "glGetIntegerv");
    for (index = 0; index < count; ++index) {
        double rounded = round(values[index]);
        if (isnan(rounded)) {
            out[index] = 0;
        } else if (colour) {
            out[index] = sxgl_colour_to_int((float)values[index]);
        } else if (rounded >= (double)INT_MAX) {
            out[index] = INT_MAX;
        } else if (rounded <= (double)INT_MIN) {
            out[index] = INT_MIN;
        } else {
            out[index] = (GLint)rounded;
        }
    }
}

void glGetFloatv(GLenum name, GLfloat* out)
{
    struct sxgl_context* context = sxgl_enter("glGetFloatv");
    double values[16];
    int colour;
    int count;
    int index;

    if (context == 0 || out == 0) {
        return;
    }
    count = sxgl_query(context, name, values, &colour, "glGetFloatv");
    for (index = 0; index < count; ++index) {
        out[index] = (GLfloat)values[index];
    }
}

void glGetDoublev(GLenum name, GLdouble* out)
{
    struct sxgl_context* context = sxgl_enter("glGetDoublev");
    double values[16];
    int colour;
    int count;
    int index;

    if (context == 0 || out == 0) {
        return;
    }
    count = sxgl_query(context, name, values, &colour, "glGetDoublev");
    for (index = 0; index < count; ++index) {
        out[index] = values[index];
    }
}

void glFlush(void)
{
    /* In software every call completes before it returns. The GPU backend
     * queues triangles: send them. */
    struct sxgl_context* context = sxgl_enter("glFlush");

    if (context != 0 && context->gpu != 0 && sxgl_gpu_flush(context->gpu) != 0) {
        sxgl_gpu_lost(context);
    }
}

void glFinish(void)
{
    /* With the GPU backend, what was drawn reaches the colour buffer here or
     * at the swap. */
    struct sxgl_context* context = sxgl_enter("glFinish");

    if (context != 0 && context->gpu != 0 &&
        sxgl_gpu_read(context->gpu, &context->colour, context->alpha_bits, context->damage_x0, context->damage_y0,
            context->damage_x1, context->damage_y1) != 0) {
        sxgl_gpu_lost(context);
    }
}

void glHint(GLenum target, GLenum mode)
{
    SXGL_SAVE(glHint, "uu", (unsigned)target, (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glHint");

    if (context == 0) {
        return;
    }
    if ((target != GL_PERSPECTIVE_CORRECTION_HINT && target != GL_FOG_HINT &&
            (target < GL_POINT_SMOOTH_HINT || target > GL_POLYGON_SMOOTH_HINT)) ||
        (mode != GL_DONT_CARE && mode != GL_FASTEST && mode != GL_NICEST)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glHint", 0);
        return;
    }
    if (target == GL_FOG_HINT) {
        context->fog_hint = mode;
    } else if (target == GL_PERSPECTIVE_CORRECTION_HINT) {
        context->perspective_hint = mode;
    } else {
        context->smooth_hint[target - GL_POINT_SMOOTH_HINT] = mode;
    }
}

static int* sxgl_capability(struct sxgl_context* context, GLenum capability)
{
    switch (capability) {
    case GL_DEPTH_TEST:
        return &context->depth_test;
    case GL_STENCIL_TEST:
        return &context->stencil_state.enabled;
    case GL_CULL_FACE:
        return &context->cull_face;
    case GL_POLYGON_OFFSET_POINT:
        return &context->polygon_offset_point;
    case GL_POLYGON_OFFSET_LINE:
        return &context->polygon_offset_line;
    case GL_POLYGON_OFFSET_FILL:
        return &context->polygon_offset_fill;
    case GL_LIGHTING:
        return &context->lighting;
    case GL_COLOR_MATERIAL:
        return &context->colour_material;
    case GL_FOG:
        return &context->fog;
    case GL_NORMALIZE:
        return &context->normalize;
    case GL_ALPHA_TEST:
        return &context->alpha_test;
    case GL_BLEND:
        return &context->blend;
    case GL_SCISSOR_TEST:
        return &context->scissor_test;
    case GL_LINE_STIPPLE:
        return &context->line_stipple;
    case GL_POLYGON_STIPPLE:
        return &context->polygon_stipple;
    case GL_DITHER:
        return &context->dither;
    case GL_AUTO_NORMAL:
        return &context->auto_normal;
    case GL_COLOR_LOGIC_OP:
        return &context->colour_logic_op;
    case GL_INDEX_LOGIC_OP:
        return &context->index_logic_op;
    case GL_POINT_SMOOTH:
        return &context->point_smooth;
    case GL_LINE_SMOOTH:
        return &context->line_smooth;
    case GL_POLYGON_SMOOTH:
        return &context->polygon_smooth;
    case GL_TEXTURE_1D:
        return &context->texture_1d;
    case GL_TEXTURE_2D:
        return &context->texture_2d;
    case GL_TEXTURE_GEN_S:
    case GL_TEXTURE_GEN_T:
    case GL_TEXTURE_GEN_R:
    case GL_TEXTURE_GEN_Q:
        return &context->tex_gen[capability - GL_TEXTURE_GEN_S].enabled;
    default:
        if (capability >= GL_CLIP_PLANE0 && capability < GL_CLIP_PLANE0 + SXGL_MAX_CLIP_PLANES) {
            return &context->clip_plane_enabled[capability - GL_CLIP_PLANE0];
        }
        if (capability >= GL_LIGHT0 && capability < GL_LIGHT0 + SXGL_MAX_LIGHTS) {
            return &context->lights[capability - GL_LIGHT0].enabled;
        }
        if (capability >= GL_MAP1_COLOR_4 && capability <= GL_MAP1_VERTEX_4) {
            return &context->map_enabled[0][capability - GL_MAP1_COLOR_4];
        }
        if (capability >= GL_MAP2_COLOR_4 && capability <= GL_MAP2_VERTEX_4) {
            return &context->map_enabled[1][capability - GL_MAP2_COLOR_4];
        }
        return 0;
    }
}

static void sxgl_track_colour(struct sxgl_context* context);

static void sxgl_set_capability(GLenum capability, int value, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    int* flag;

    if (context == 0) {
        return;
    }
    flag = sxgl_capability(context, capability);
    if (flag == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "not a capability of OpenGL 1.1");
        return;
    }
    *flag = value;
    context->pipeline_dirty = 1;
    if (capability == GL_COLOR_MATERIAL) {
        sxgl_track_colour(context);
    }
}

void glEnable(GLenum capability)
{
    SXGL_SAVE(glEnable, "u", (unsigned)capability);
    sxgl_set_capability(capability, 1, "glEnable");
}

void glDisable(GLenum capability)
{
    SXGL_SAVE(glDisable, "u", (unsigned)capability);
    sxgl_set_capability(capability, 0, "glDisable");
}

GLboolean glIsEnabled(GLenum capability)
{
    struct sxgl_context* context = sxgl_enter("glIsEnabled");
    const int* flag;

    if (context == 0) {
        return GL_FALSE;
    }
    flag = sxgl_flag(context, capability);
    if (flag == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, "glIsEnabled", 0);
        return GL_FALSE;
    }
    return *flag ? GL_TRUE : GL_FALSE;
}

/* ------------------------------------------------------------------------
 * Viewport, scissor, clear
 * ------------------------------------------------------------------------ */

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
    SXGL_SAVE(glViewport, "uuuu", (unsigned)x, (unsigned)y, (unsigned)width, (unsigned)height);
    struct sxgl_context* context = sxgl_enter("glViewport");

    if (context == 0) {
        return;
    }
    if (width < 0 || height < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glViewport", "negative size");
        return;
    }
    context->viewport_x = x;
    context->viewport_y = y;
    context->viewport_width = width < (int)SXGL_MAX_WINDOW_COORD ? width : (int)SXGL_MAX_WINDOW_COORD;
    context->viewport_height = height < (int)SXGL_MAX_WINDOW_COORD ? height : (int)SXGL_MAX_WINDOW_COORD;
}

static float sxgl_clamp01(float value)
{
    if (value < 0.0f) {
        return 0.0f;
    }
    if (value > 1.0f) {
        return 1.0f;
    }
    return value;
}

void glDepthRange(GLclampd near_value, GLclampd far_value)
{
    SXGL_SAVE(glDepthRange, "dd", (double)near_value, (double)far_value);
    struct sxgl_context* context = sxgl_enter("glDepthRange");

    if (context == 0) {
        return;
    }
    context->depth_near = sxgl_clamp01((float)near_value);
    context->depth_far = sxgl_clamp01((float)far_value);
}

void glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{
    SXGL_SAVE(glScissor, "uuuu", (unsigned)x, (unsigned)y, (unsigned)width, (unsigned)height);
    struct sxgl_context* context = sxgl_enter("glScissor");

    if (context == 0) {
        return;
    }
    if (width < 0 || height < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glScissor", "negative size");
        return;
    }
    context->scissor_x = x;
    context->scissor_y = y;
    context->scissor_width = width;
    context->scissor_height = height;
}

void glClearColor(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha)
{
    SXGL_SAVE(glClearColor, "dddd", (double)red, (double)green, (double)blue, (double)alpha);
    struct sxgl_context* context = sxgl_enter("glClearColor");

    if (context == 0) {
        return;
    }
    sxgl_set4(context->clear_colour, sxgl_clamp01(red), sxgl_clamp01(green), sxgl_clamp01(blue), sxgl_clamp01(alpha));
}

void glClearDepth(GLclampd depth)
{
    SXGL_SAVE(glClearDepth, "d", (double)depth);
    struct sxgl_context* context = sxgl_enter("glClearDepth");

    if (context == 0) {
        return;
    }
    context->clear_depth = sxgl_clamp01((float)depth);
}

void glClearStencil(GLint value)
{
    SXGL_SAVE(glClearStencil, "u", (unsigned)value);
    struct sxgl_context* context = sxgl_enter("glClearStencil");

    if (context != 0) {
        context->clear_stencil = (uint8_t)value;
    }
}

/* The region of the framebuffer writes may touch, in buffer rows (y down):
 * the whole buffer, cut by the scissor when it is on. */
static void sxgl_write_region(const struct sxgl_context* context, int* x0, int* y0, int* x1, int* y1)
{
    *x0 = 0;
    *y0 = 0;
    *x1 = context->width;
    *y1 = context->height;
    if (context->scissor_test) {
        int left = context->scissor_x;
        int64_t right = (int64_t)context->scissor_x + context->scissor_width;
        int64_t top = (int64_t)context->height - ((int64_t)context->scissor_y + context->scissor_height);
        int64_t bottom = (int64_t)context->height - context->scissor_y;

        if (left > *x0) {
            *x0 = left < context->width ? left : context->width;
        }
        if (right < *x1) {
            *x1 = right > 0 ? (int)right : 0;
        }
        if (top > *y0) {
            *y0 = top < context->height ? (int)top : context->height;
        }
        if (bottom < *y1) {
            *y1 = bottom > 0 ? (int)bottom : 0;
        }
    }
}

static int sxgl_to_byte(float value)
{
    return (int)(sxgl_clamp01(value) * 255.0f + 0.5f);
}

static uint32_t sxgl_rgb_write_mask(uint32_t mask)
{
    return ((mask & SXGL_COLOR_MASK_R) ? 0x00ff0000u : 0u) |
        ((mask & SXGL_COLOR_MASK_G) ? 0x0000ff00u : 0u) |
        ((mask & SXGL_COLOR_MASK_B) ? 0x000000ffu : 0u);
}

static uint32_t sxgl_drawn_mask(const struct sxgl_context* context);

void glClear(GLbitfield mask)
{
    SXGL_SAVE(glClear, "u", (unsigned)mask);
    struct sxgl_context* context = sxgl_enter("glClear");
    uint32_t colour_mask;
    int clear_depth;
    uint8_t stencil_mask;
    int x0, y0, x1, y1;
    int x;
    int y;

    if (context == 0) {
        return;
    }
    /* Clearing the accumulation buffer, which does not exist, does nothing. */
    if ((mask & ~(GLbitfield)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT |
                     GL_ACCUM_BUFFER_BIT)) != 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glClear", "not a buffer bit");
        return;
    }
    /* Selection and feedback write no pixels, cleared ones neither. */
    if (context->render_mode != GL_RENDER) {
        return;
    }
    sxgl_write_region(context, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    colour_mask = (mask & GL_COLOR_BUFFER_BIT) ? sxgl_drawn_mask(context) & SXGL_COLOR_MASK_RGB : 0u;
    clear_depth = (mask & GL_DEPTH_BUFFER_BIT) != 0 && context->depth_mask;
    stencil_mask = (mask & GL_STENCIL_BUFFER_BIT) ? (uint8_t)context->stencil_state.write_mask : 0u;
    if (context->gpu != 0) {
        if (sxgl_gpu_clear(context->gpu, colour_mask, clear_depth, stencil_mask, context->clear_colour,
                context->clear_depth, context->clear_stencil, x0, y0, x1, y1) == 0) {
            if (colour_mask != 0u) {
                sxgl_damage(context, x0, y0, x1, y1);
            }
            return;
        }
        sxgl_gpu_lost(context);
    }
    if (colour_mask != 0u) {
        uint32_t rgb_mask = sxgl_rgb_write_mask(colour_mask);
        uint32_t pixel = ((uint32_t)sxgl_to_byte(context->clear_colour[0]) << 16) |
            ((uint32_t)sxgl_to_byte(context->clear_colour[1]) << 8) |
            (uint32_t)sxgl_to_byte(context->clear_colour[2]);
        uint32_t stride = context->colour.info.pitch / 4u;
        uint32_t preserved = 0x00ffffffu & ~rgb_mask;
        pixel = context->alpha_bits | (pixel & rgb_mask);
        for (y = y0; y < y1; ++y) {
            uint32_t* row = context->colour.pixels + (size_t)y * stride;
            if (preserved == 0u) {
                for (x = x0; x < x1; ++x) {
                    row[x] = pixel;
                }
            } else {
                for (x = x0; x < x1; ++x) {
                    row[x] = (row[x] & preserved) | pixel;
                }
            }
        }
        sxgl_damage(context, x0, y0, x1, y1);
    }
    if (clear_depth) {
        for (y = y0; y < y1; ++y) {
            float* row = context->depth + (size_t)y * (size_t)context->width;
            for (x = x0; x < x1; ++x) {
                row[x] = context->clear_depth;
            }
        }
    }
    if (stencil_mask != 0) {
        uint8_t value = context->clear_stencil & stencil_mask;
        for (y = y0; y < y1; ++y) {
            uint8_t* row = context->stencil + (size_t)y * (size_t)context->width;
            if (stencil_mask == SXGL_STENCIL_MASK) {
                memset(row + x0, value, (size_t)(x1 - x0));
            } else {
                for (x = x0; x < x1; ++x) {
                    row[x] = (row[x] & ~stencil_mask) | value;
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------
 * Matrix entry points
 * ------------------------------------------------------------------------ */

void glMatrixMode(GLenum mode)
{
    SXGL_SAVE(glMatrixMode, "u", (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glMatrixMode");

    if (context == 0) {
        return;
    }
    if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) {
        sxgl_raise(context, GL_INVALID_ENUM, "glMatrixMode", "GL_MODELVIEW, GL_PROJECTION or GL_TEXTURE");
        return;
    }
    context->matrix_mode = mode;
}

void glLoadIdentity(void)
{
    SXGL_SAVE(glLoadIdentity, "");
    struct sxgl_context* context = sxgl_enter("glLoadIdentity");

    if (context == 0) {
        return;
    }
    sxgl_matrix_identity(sxgl_current_matrix(context));
    sxgl_matrix_changed(context);
}

void glLoadMatrixf(const GLfloat* matrix)
{
    if (matrix != 0) {
        SXGL_SAVE(glLoadMatrixf, "b", (const void*)matrix, (size_t)(16 * sizeof(GLfloat)));
    }
    struct sxgl_context* context = sxgl_enter("glLoadMatrixf");

    if (context == 0 || matrix == 0) {
        return;
    }
    memcpy(sxgl_current_matrix(context)->m, matrix, sizeof(float) * 16);
    sxgl_matrix_changed(context);
}

void glMultMatrixf(const GLfloat* matrix)
{
    if (matrix != 0) {
        SXGL_SAVE(glMultMatrixf, "b", (const void*)matrix, (size_t)(16 * sizeof(GLfloat)));
    }
    struct sxgl_context* context = sxgl_enter("glMultMatrixf");
    struct sxgl_matrix factor;

    if (context == 0 || matrix == 0) {
        return;
    }
    memcpy(factor.m, matrix, sizeof(factor.m));
    sxgl_multiply_current(context, &factor);
}

void glLoadMatrixd(const GLdouble* matrix)
{
    GLfloat converted[16];
    int index;

    if (matrix == 0) {
        return;
    }
    for (index = 0; index < 16; ++index) {
        converted[index] = (GLfloat)matrix[index];
    }
    glLoadMatrixf(converted);
}

void glMultMatrixd(const GLdouble* matrix)
{
    GLfloat converted[16];
    int index;

    if (matrix == 0) {
        return;
    }
    for (index = 0; index < 16; ++index) {
        converted[index] = (GLfloat)matrix[index];
    }
    glMultMatrixf(converted);
}

void glTranslated(GLdouble x, GLdouble y, GLdouble z)
{
    glTranslatef((GLfloat)x, (GLfloat)y, (GLfloat)z);
}

void glScaled(GLdouble x, GLdouble y, GLdouble z)
{
    glScalef((GLfloat)x, (GLfloat)y, (GLfloat)z);
}

void glRotated(GLdouble angle_degrees, GLdouble x, GLdouble y, GLdouble z)
{
    glRotatef((GLfloat)angle_degrees, (GLfloat)x, (GLfloat)y, (GLfloat)z);
}

/* The current mode's stack: its base, its top and its depth. */
static struct sxgl_matrix* sxgl_matrix_stack(struct sxgl_context* context, int** top, int* depth, const char** name)
{
    switch (context->matrix_mode) {
    case GL_PROJECTION:
        *top = &context->projection_top;
        *depth = SXGL_PROJECTION_DEPTH;
        *name = "projection stack";
        return context->projection;
    case GL_TEXTURE:
        *top = &context->texture_top;
        *depth = SXGL_TEXTURE_DEPTH;
        *name = "texture stack";
        return context->texture_matrix;
    default:
        *top = &context->modelview_top;
        *depth = SXGL_MODELVIEW_DEPTH;
        *name = "modelview stack";
        return context->modelview;
    }
}

void glPushMatrix(void)
{
    SXGL_SAVE(glPushMatrix, "");
    struct sxgl_context* context = sxgl_enter("glPushMatrix");
    struct sxgl_matrix* stack;
    const char* name;
    int* top;
    int depth;

    if (context == 0) {
        return;
    }
    stack = sxgl_matrix_stack(context, &top, &depth, &name);
    if (*top + 1 >= depth) {
        sxgl_raise(context, GL_STACK_OVERFLOW, "glPushMatrix", name);
        return;
    }
    stack[*top + 1] = stack[*top];
    *top += 1;
}

void glPopMatrix(void)
{
    SXGL_SAVE(glPopMatrix, "");
    struct sxgl_context* context = sxgl_enter("glPopMatrix");
    const char* name;
    int* top;
    int depth;

    if (context == 0) {
        return;
    }
    (void)sxgl_matrix_stack(context, &top, &depth, &name);
    if (*top == 0) {
        sxgl_raise(context, GL_STACK_UNDERFLOW, "glPopMatrix", name);
        return;
    }
    *top -= 1;
    sxgl_matrix_changed(context);
}

void glTranslatef(GLfloat x, GLfloat y, GLfloat z)
{
    SXGL_SAVE(glTranslatef, "ddd", (double)x, (double)y, (double)z);
    struct sxgl_context* context = sxgl_enter("glTranslatef");
    struct sxgl_matrix factor;

    if (context == 0) {
        return;
    }
    sxgl_matrix_identity(&factor);
    factor.m[12] = x;
    factor.m[13] = y;
    factor.m[14] = z;
    sxgl_multiply_current(context, &factor);
}

void glScalef(GLfloat x, GLfloat y, GLfloat z)
{
    SXGL_SAVE(glScalef, "ddd", (double)x, (double)y, (double)z);
    struct sxgl_context* context = sxgl_enter("glScalef");
    struct sxgl_matrix factor;

    if (context == 0) {
        return;
    }
    sxgl_matrix_identity(&factor);
    factor.m[0] = x;
    factor.m[5] = y;
    factor.m[10] = z;
    sxgl_multiply_current(context, &factor);
}

void glRotatef(GLfloat angle_degrees, GLfloat x, GLfloat y, GLfloat z)
{
    SXGL_SAVE(glRotatef, "dddd", (double)angle_degrees, (double)x, (double)y, (double)z);
    struct sxgl_context* context = sxgl_enter("glRotatef");
    struct sxgl_matrix factor;
    float length = sqrtf(x * x + y * y + z * z);
    float radians = angle_degrees * (3.14159265358979323846f / 180.0f);
    float c = cosf(radians);
    float s = sinf(radians);
    float k = 1.0f - c;

    if (context == 0) {
        return;
    }
    if (length <= 0.0f) {
        return;
    }
    x /= length;
    y /= length;
    z /= length;
    sxgl_matrix_identity(&factor);
    factor.m[0] = x * x * k + c;
    factor.m[1] = y * x * k + z * s;
    factor.m[2] = x * z * k - y * s;
    factor.m[4] = x * y * k - z * s;
    factor.m[5] = y * y * k + c;
    factor.m[6] = y * z * k + x * s;
    factor.m[8] = x * z * k + y * s;
    factor.m[9] = y * z * k - x * s;
    factor.m[10] = z * z * k + c;
    sxgl_multiply_current(context, &factor);
}

void glFrustum(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble near_value, GLdouble far_value)
{
    SXGL_SAVE(glFrustum, "dddddd", (double)left, (double)right, (double)bottom, (double)top, (double)near_value,
        (double)far_value);
    struct sxgl_context* context = sxgl_enter("glFrustum");
    struct sxgl_matrix factor;

    if (context == 0) {
        return;
    }
    if (near_value <= 0.0 || far_value <= 0.0 || left == right || bottom == top || near_value == far_value) {
        sxgl_raise(context, GL_INVALID_VALUE, "glFrustum", 0);
        return;
    }
    memset(&factor, 0, sizeof(factor));
    factor.m[0] = (float)((2.0 * near_value) / (right - left));
    factor.m[5] = (float)((2.0 * near_value) / (top - bottom));
    factor.m[8] = (float)((right + left) / (right - left));
    factor.m[9] = (float)((top + bottom) / (top - bottom));
    factor.m[10] = (float)(-(far_value + near_value) / (far_value - near_value));
    factor.m[11] = -1.0f;
    factor.m[14] = (float)(-(2.0 * far_value * near_value) / (far_value - near_value));
    sxgl_multiply_current(context, &factor);
}

void glOrtho(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble near_value, GLdouble far_value)
{
    SXGL_SAVE(glOrtho, "dddddd", (double)left, (double)right, (double)bottom, (double)top, (double)near_value,
        (double)far_value);
    struct sxgl_context* context = sxgl_enter("glOrtho");
    struct sxgl_matrix factor;

    if (context == 0) {
        return;
    }
    if (left == right || bottom == top || near_value == far_value) {
        sxgl_raise(context, GL_INVALID_VALUE, "glOrtho", 0);
        return;
    }
    sxgl_matrix_identity(&factor);
    factor.m[0] = (float)(2.0 / (right - left));
    factor.m[5] = (float)(2.0 / (top - bottom));
    factor.m[10] = (float)(-2.0 / (far_value - near_value));
    factor.m[12] = (float)(-(right + left) / (right - left));
    factor.m[13] = (float)(-(top + bottom) / (top - bottom));
    factor.m[14] = (float)(-(far_value + near_value) / (far_value - near_value));
    sxgl_multiply_current(context, &factor);
}

/* ------------------------------------------------------------------------
 * Per-fragment state
 * ------------------------------------------------------------------------ */

static int sxgl_valid_compare(GLenum function)
{
    return function >= GL_NEVER && function <= GL_ALWAYS;
}

void glDepthFunc(GLenum function)
{
    SXGL_SAVE(glDepthFunc, "u", (unsigned)function);
    struct sxgl_context* context = sxgl_enter("glDepthFunc");

    if (context == 0) {
        return;
    }
    if (!sxgl_valid_compare(function)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glDepthFunc", 0);
        return;
    }
    context->depth_func = function;
    context->pipeline_dirty = 1;
}

void glDepthMask(GLboolean flag)
{
    SXGL_SAVE(glDepthMask, "u", (unsigned)flag);
    struct sxgl_context* context = sxgl_enter("glDepthMask");

    if (context == 0) {
        return;
    }
    context->depth_mask = flag ? 1 : 0;
    context->pipeline_dirty = 1;
}

void glStencilFunc(GLenum function, GLint reference, GLuint mask)
{
    SXGL_SAVE(glStencilFunc, "uuu", (unsigned)function, (unsigned)reference, (unsigned)mask);
    struct sxgl_context* context = sxgl_enter("glStencilFunc");

    if (context == 0) {
        return;
    }
    if (!sxgl_valid_compare(function)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glStencilFunc", 0);
        return;
    }
    context->stencil_state.function = function;
    if (reference < 0) {
        reference = 0;
    } else if (reference > SXGL_STENCIL_MASK) {
        reference = SXGL_STENCIL_MASK;
    }
    context->stencil_state.reference = reference;
    context->stencil_state.value_mask = mask;
    context->pipeline_dirty = 1;
}

static int sxgl_valid_stencil_op(GLenum operation)
{
    return (operation >= GL_KEEP && operation <= GL_DECR) || operation == GL_ZERO || operation == GL_INVERT;
}

void glStencilOp(GLenum fail, GLenum depth_fail, GLenum depth_pass)
{
    SXGL_SAVE(glStencilOp, "uuu", (unsigned)fail, (unsigned)depth_fail, (unsigned)depth_pass);
    struct sxgl_context* context = sxgl_enter("glStencilOp");

    if (context == 0) {
        return;
    }
    if (!sxgl_valid_stencil_op(fail) || !sxgl_valid_stencil_op(depth_fail) || !sxgl_valid_stencil_op(depth_pass)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glStencilOp", 0);
        return;
    }
    context->stencil_state.fail = fail;
    context->stencil_state.depth_fail = depth_fail;
    context->stencil_state.depth_pass = depth_pass;
    context->pipeline_dirty = 1;
}

void glStencilMask(GLuint mask)
{
    SXGL_SAVE(glStencilMask, "u", (unsigned)mask);
    struct sxgl_context* context = sxgl_enter("glStencilMask");

    if (context != 0) {
        context->stencil_state.write_mask = mask;
        context->pipeline_dirty = 1;
    }
}

void glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha)
{
    SXGL_SAVE(glColorMask, "uuuu", (unsigned)red, (unsigned)green, (unsigned)blue, (unsigned)alpha);
    struct sxgl_context* context = sxgl_enter("glColorMask");

    if (context != 0) {
        context->colour_mask = (red ? SXGL_COLOR_MASK_R : 0u) |
            (green ? SXGL_COLOR_MASK_G : 0u) | (blue ? SXGL_COLOR_MASK_B : 0u) |
            (alpha ? SXGL_COLOR_MASK_A : 0u);
        context->pipeline_dirty = 1;
    }
}

/* The colour channels a fragment writes: none when the draw buffer is none. */
static uint32_t sxgl_drawn_mask(const struct sxgl_context* context)
{
    return context->draw_buffer == GL_NONE ? 0u : context->colour_mask;
}

void glLogicOp(GLenum opcode)
{
    SXGL_SAVE(glLogicOp, "u", (unsigned)opcode);
    struct sxgl_context* context = sxgl_enter("glLogicOp");

    if (context == 0) {
        return;
    }
    if (opcode < GL_CLEAR || opcode > GL_SET) {
        sxgl_raise(context, GL_INVALID_ENUM, "glLogicOp", 0);
        return;
    }
    context->logic_op_mode = opcode;
    context->pipeline_dirty = 1;
}

/* What a buffer name in glDrawBuffer or glReadBuffer means here: 1 when it
 * names the colour image, 0 when it names only buffers that do not exist
 * (the right ones, the auxiliary ones), -1 when it is no buffer name. */
static int sxgl_buffer_name(GLenum mode)
{
    switch (mode) {
    case GL_FRONT:
    case GL_BACK:
    case GL_LEFT:
    case GL_FRONT_LEFT:
    case GL_BACK_LEFT:
    case GL_FRONT_AND_BACK:
        return 1;
    case GL_RIGHT:
    case GL_FRONT_RIGHT:
    case GL_BACK_RIGHT:
    case GL_AUX0:
    case GL_AUX1:
    case GL_AUX2:
    case GL_AUX3:
        return 0;
    default:
        return -1;
    }
}

void glDrawBuffer(GLenum mode)
{
    SXGL_SAVE(glDrawBuffer, "u", (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glDrawBuffer");
    int name = mode == GL_NONE ? 1 : sxgl_buffer_name(mode);

    if (context == 0) {
        return;
    }
    if (name < 0) {
        sxgl_raise(context, GL_INVALID_ENUM, "glDrawBuffer", 0);
        return;
    }
    if (name == 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glDrawBuffer", "no right or auxiliary buffers");
        return;
    }
    context->draw_buffer = mode;
    context->pipeline_dirty = 1;
}

void glReadBuffer(GLenum mode)
{
    SXGL_SAVE(glReadBuffer, "u", (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glReadBuffer");
    int name = mode == GL_FRONT_AND_BACK ? -1 : sxgl_buffer_name(mode);

    if (context == 0) {
        return;
    }
    if (name < 0) {
        sxgl_raise(context, GL_INVALID_ENUM, "glReadBuffer", 0);
        return;
    }
    if (name == 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glReadBuffer", "no right or auxiliary buffers");
        return;
    }
    context->read_buffer = mode;
}

void glAccum(GLenum op, GLfloat value)
{
    SXGL_SAVE(glAccum, "ud", (unsigned)op, (double)value);
    struct sxgl_context* context = sxgl_enter("glAccum");

    (void)value;
    if (context == 0) {
        return;
    }
    if (op != GL_ACCUM && op != GL_LOAD && op != GL_RETURN && op != GL_MULT && op != GL_ADD) {
        sxgl_raise(context, GL_INVALID_ENUM, "glAccum", 0);
        return;
    }
    sxgl_raise(context, GL_INVALID_OPERATION, "glAccum", "the pixel format has no accumulation buffer");
}

void glClearAccum(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
{
    SXGL_SAVE(glClearAccum, "dddd", (double)red, (double)green, (double)blue, (double)alpha);
    struct sxgl_context* context = sxgl_enter("glClearAccum");

    if (context == 0) {
        return;
    }
    /* Clamped to [-1, 1], as the accumulation buffer's values are. */
    sxgl_set4(context->accum_clear, red < -1.0f ? -1.0f : (red > 1.0f ? 1.0f : red),
        green < -1.0f ? -1.0f : (green > 1.0f ? 1.0f : green), blue < -1.0f ? -1.0f : (blue > 1.0f ? 1.0f : blue),
        alpha < -1.0f ? -1.0f : (alpha > 1.0f ? 1.0f : alpha));
}

void glIndexMask(GLuint mask)
{
    SXGL_SAVE(glIndexMask, "u", (unsigned)mask);
    struct sxgl_context* context = sxgl_enter("glIndexMask");

    if (context != 0) {
        context->index_mask = mask;
    }
}

void glClearIndex(GLfloat c)
{
    SXGL_SAVE(glClearIndex, "d", (double)c);
    struct sxgl_context* context = sxgl_enter("glClearIndex");

    if (context != 0) {
        context->clear_index = c;
    }
}

void glCullFace(GLenum mode)
{
    SXGL_SAVE(glCullFace, "u", (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glCullFace");

    if (context == 0) {
        return;
    }
    if (mode != GL_FRONT && mode != GL_BACK && mode != GL_FRONT_AND_BACK) {
        sxgl_raise(context, GL_INVALID_ENUM, "glCullFace", 0);
        return;
    }
    context->cull_mode = mode;
}

void glFrontFace(GLenum mode)
{
    SXGL_SAVE(glFrontFace, "u", (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glFrontFace");

    if (context == 0) {
        return;
    }
    if (mode != GL_CW && mode != GL_CCW) {
        sxgl_raise(context, GL_INVALID_ENUM, "glFrontFace", 0);
        return;
    }
    context->front_face = mode;
}

void glPolygonOffset(GLfloat factor, GLfloat units)
{
    SXGL_SAVE(glPolygonOffset, "dd", (double)factor, (double)units);
    struct sxgl_context* context = sxgl_enter("glPolygonOffset");

    if (context != 0) {
        context->polygon_offset_factor = factor;
        context->polygon_offset_units = units;
    }
}

void glShadeModel(GLenum mode)
{
    SXGL_SAVE(glShadeModel, "u", (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glShadeModel");

    if (context == 0) {
        return;
    }
    if (mode != GL_FLAT && mode != GL_SMOOTH) {
        sxgl_raise(context, GL_INVALID_ENUM, "glShadeModel", 0);
        return;
    }
    context->shade_model = mode;
}

void glAlphaFunc(GLenum function, GLclampf reference)
{
    SXGL_SAVE(glAlphaFunc, "ud", (unsigned)function, (double)reference);
    struct sxgl_context* context = sxgl_enter("glAlphaFunc");

    if (context == 0) {
        return;
    }
    if (!sxgl_valid_compare(function)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glAlphaFunc", 0);
        return;
    }
    context->alpha_func = function;
    context->alpha_reference = sxgl_clamp01(reference);
    context->pipeline_dirty = 1;
}

static int sxgl_valid_blend_factor(GLenum factor)
{
    return factor == GL_ZERO || factor == GL_ONE || (factor >= GL_SRC_COLOR && factor <= GL_ONE_MINUS_DST_COLOR);
}

void glBlendFunc(GLenum source_factor, GLenum destination_factor)
{
    SXGL_SAVE(glBlendFunc, "uu", (unsigned)source_factor, (unsigned)destination_factor);
    struct sxgl_context* context = sxgl_enter("glBlendFunc");

    if (context == 0) {
        return;
    }
    /* GL_SRC_ALPHA_SATURATE is a source factor only. */
    if ((!sxgl_valid_blend_factor(source_factor) && source_factor != GL_SRC_ALPHA_SATURATE) ||
        !sxgl_valid_blend_factor(destination_factor)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glBlendFunc", 0);
        return;
    }
    context->blend_source = source_factor;
    context->blend_destination = destination_factor;
    context->pipeline_dirty = 1;
}

/* ------------------------------------------------------------------------
 * Lighting and fog state
 * ------------------------------------------------------------------------ */

/* GL's linear mapping between an integer colour component and [-1, 1]
 * (OpenGL 1.1, table 2.6, and section 6.1.2 for the way back). */
static float sxgl_int_to_colour(GLint value)
{
    return (float)((2.0 * (double)value + 1.0) / 4294967295.0);
}

static GLint sxgl_colour_to_int(float value)
{
    double scaled = (4294967295.0 * (double)value - 1.0) / 2.0;
    if (scaled >= 2147483647.0) {
        return 2147483647;
    }
    if (scaled <= -2147483648.0) {
        return (GLint)-2147483647 - 1;
    }
    return (GLint)(scaled < 0.0 ? scaled - 0.5 : scaled + 0.5);
}

static GLint sxgl_round_int(float value)
{
    return (GLint)(value < 0.0f ? value - 0.5f : value + 0.5f);
}

static struct sxgl_light* sxgl_light_for(struct sxgl_context* context, GLenum light, const char* call)
{
    if (light < GL_LIGHT0 || light >= GL_LIGHT0 + SXGL_MAX_LIGHTS) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "no such light");
        return 0;
    }
    return &context->lights[light - GL_LIGHT0];
}

/* How many values a light parameter has, 0 for a name that is not one;
 * `colour` says whether integers map linearly or convert directly. */
static int sxgl_light_values(GLenum name, int* colour)
{
    *colour = 0;
    switch (name) {
    case GL_AMBIENT:
    case GL_DIFFUSE:
    case GL_SPECULAR:
        *colour = 1;
        return 4;
    case GL_POSITION:
        return 4;
    case GL_SPOT_DIRECTION:
        return 3;
    case GL_SPOT_EXPONENT:
    case GL_SPOT_CUTOFF:
    case GL_CONSTANT_ATTENUATION:
    case GL_LINEAR_ATTENUATION:
    case GL_QUADRATIC_ATTENUATION:
        return 1;
    default:
        return 0;
    }
}

static void sxgl_light_set(struct sxgl_context* context, GLenum light, GLenum name, const float* values, int count,
    const char* call)
{
    struct sxgl_light* target = sxgl_light_for(context, light, call);
    const float* m = context->modelview[context->modelview_top].m;
    int colour;
    int needed;
    float value;

    if (target == 0) {
        return;
    }
    needed = sxgl_light_values(name, &colour);
    if (needed == 0 || needed > count) {
        sxgl_raise(context, GL_INVALID_ENUM, call, needed == 0 ? "not a light parameter" : "a vector parameter");
        return;
    }
    value = values[0];
    switch (name) {
    case GL_AMBIENT:
        memcpy(target->ambient, values, sizeof(target->ambient));
        return;
    case GL_DIFFUSE:
        memcpy(target->diffuse, values, sizeof(target->diffuse));
        return;
    case GL_SPECULAR:
        memcpy(target->specular, values, sizeof(target->specular));
        return;
    case GL_POSITION:
        /* GL stores the position in eye space, transformed by the modelview
         * current at the time of the call. */
        sxgl_transform(&context->modelview[context->modelview_top], values, target->position);
        return;
    case GL_SPOT_DIRECTION:
        target->spot_direction[0] = m[0] * values[0] + m[4] * values[1] + m[8] * values[2];
        target->spot_direction[1] = m[1] * values[0] + m[5] * values[1] + m[9] * values[2];
        target->spot_direction[2] = m[2] * values[0] + m[6] * values[1] + m[10] * values[2];
        return;
    case GL_SPOT_EXPONENT:
        if (value < 0.0f || value > 128.0f) {
            sxgl_raise(context, GL_INVALID_VALUE, call, "spot exponent outside [0, 128]");
            return;
        }
        target->spot_exponent = value;
        return;
    case GL_SPOT_CUTOFF:
        if ((value < 0.0f || value > 90.0f) && value != 180.0f) {
            sxgl_raise(context, GL_INVALID_VALUE, call, "spot cutoff outside [0, 90] and not 180");
            return;
        }
        target->spot_cutoff = value;
        target->spot_cos_cutoff = value == 180.0f ? -1.0f : cosf(value * (3.14159265358979323846f / 180.0f));
        return;
    default:
        if (value < 0.0f) {
            sxgl_raise(context, GL_INVALID_VALUE, call, "negative attenuation");
            return;
        }
        target->attenuation[name - GL_CONSTANT_ATTENUATION] = value;
        return;
    }
}

static void sxgl_light_set_int(GLenum light, GLenum name, const GLint* values, int count, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    float converted[4];
    int colour;
    int needed;
    int index;

    if (context == 0 || values == 0) {
        return;
    }
    needed = sxgl_light_values(name, &colour);
    for (index = 0; index < needed && index < count; ++index) {
        converted[index] = colour ? sxgl_int_to_colour(values[index]) : (float)values[index];
    }
    sxgl_light_set(context, light, name, converted, count, call);
}

void glLightf(GLenum light, GLenum name, GLfloat value)
{
    SXGL_SAVE(glLightf, "uud", (unsigned)light, (unsigned)name, (double)value);
    struct sxgl_context* context = sxgl_enter("glLightf");

    if (context != 0) {
        sxgl_light_set(context, light, name, &value, 1, "glLightf");
    }
}

void glLighti(GLenum light, GLenum name, GLint value)
{
    SXGL_SAVE(glLighti, "uuu", (unsigned)light, (unsigned)name, (unsigned)value);
    sxgl_light_set_int(light, name, &value, 1, "glLighti");
}

void glLightfv(GLenum light, GLenum name, const GLfloat* values)
{
    int colour;

    if (values != 0) {
        SXGL_SAVE(glLightfv, "uub", (unsigned)light, (unsigned)name, (const void*)values,
            (size_t)sxgl_light_values(name, &colour) * sizeof(*values));
    }
    struct sxgl_context* context = sxgl_enter("glLightfv");

    if (context != 0 && values != 0) {
        sxgl_light_set(context, light, name, values, 4, "glLightfv");
    }
}

void glLightiv(GLenum light, GLenum name, const GLint* values)
{
    int colour;

    if (values != 0) {
        SXGL_SAVE(glLightiv, "uub", (unsigned)light, (unsigned)name, (const void*)values,
            (size_t)sxgl_light_values(name, &colour) * sizeof(*values));
    }
    sxgl_light_set_int(light, name, values, 4, "glLightiv");
}

/* A light parameter as GL returns it: the position and spot direction in eye
 * space, as stored. 0 values for a name that is not one. */
static int sxgl_light_get(struct sxgl_context* context, GLenum light, GLenum name, float out[4], int* colour,
    const char* call)
{
    const struct sxgl_light* source = sxgl_light_for(context, light, call);
    int count;

    if (source == 0) {
        return 0;
    }
    count = sxgl_light_values(name, colour);
    switch (name) {
    case GL_AMBIENT:
        memcpy(out, source->ambient, sizeof(source->ambient));
        break;
    case GL_DIFFUSE:
        memcpy(out, source->diffuse, sizeof(source->diffuse));
        break;
    case GL_SPECULAR:
        memcpy(out, source->specular, sizeof(source->specular));
        break;
    case GL_POSITION:
        memcpy(out, source->position, sizeof(source->position));
        break;
    case GL_SPOT_DIRECTION:
        memcpy(out, source->spot_direction, sizeof(source->spot_direction));
        break;
    case GL_SPOT_EXPONENT:
        out[0] = source->spot_exponent;
        break;
    case GL_SPOT_CUTOFF:
        out[0] = source->spot_cutoff;
        break;
    case GL_CONSTANT_ATTENUATION:
    case GL_LINEAR_ATTENUATION:
    case GL_QUADRATIC_ATTENUATION:
        out[0] = source->attenuation[name - GL_CONSTANT_ATTENUATION];
        break;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, call, "not a light parameter");
        return 0;
    }
    return count;
}

void glGetLightfv(GLenum light, GLenum name, GLfloat* values)
{
    struct sxgl_context* context = sxgl_enter("glGetLightfv");
    float found[4];
    int colour;
    int count;

    if (context == 0 || values == 0) {
        return;
    }
    count = sxgl_light_get(context, light, name, found, &colour, "glGetLightfv");
    memcpy(values, found, (size_t)count * sizeof(float));
}

void glGetLightiv(GLenum light, GLenum name, GLint* values)
{
    struct sxgl_context* context = sxgl_enter("glGetLightiv");
    float found[4];
    int colour;
    int count;
    int index;

    if (context == 0 || values == 0) {
        return;
    }
    count = sxgl_light_get(context, light, name, found, &colour, "glGetLightiv");
    for (index = 0; index < count; ++index) {
        values[index] = colour ? sxgl_colour_to_int(found[index]) : sxgl_round_int(found[index]);
    }
}

static void sxgl_light_model_set(GLenum name, const float* values, int count, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);

    if (context == 0 || values == 0) {
        return;
    }
    switch (name) {
    case GL_LIGHT_MODEL_AMBIENT:
        if (count < 4) {
            sxgl_raise(context, GL_INVALID_ENUM, call, "a vector parameter");
            return;
        }
        memcpy(context->light_model_ambient, values, sizeof(context->light_model_ambient));
        return;
    case GL_LIGHT_MODEL_LOCAL_VIEWER:
        context->light_model_local_viewer = values[0] != 0.0f;
        return;
    case GL_LIGHT_MODEL_TWO_SIDE:
        context->light_model_two_side = values[0] != 0.0f;
        return;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, call, "not a light model parameter");
        return;
    }
}

void glLightModelf(GLenum name, GLfloat value)
{
    SXGL_SAVE(glLightModelf, "ud", (unsigned)name, (double)value);
    sxgl_light_model_set(name, &value, 1, "glLightModelf");
}

void glLightModeli(GLenum name, GLint value)
{
    SXGL_SAVE(glLightModeli, "uu", (unsigned)name, (unsigned)value);
    float converted = (float)value;
    sxgl_light_model_set(name, &converted, 1, "glLightModeli");
}

void glLightModelfv(GLenum name, const GLfloat* values)
{
    if (values != 0) {
        SXGL_SAVE(glLightModelfv, "ub", (unsigned)name, (const void*)values,
            (name == GL_LIGHT_MODEL_AMBIENT ? 4u : 1u) * sizeof(*values));
    }
    sxgl_light_model_set(name, values, 4, "glLightModelfv");
}

void glLightModeliv(GLenum name, const GLint* values)
{
    if (values != 0) {
        SXGL_SAVE(glLightModeliv, "ub", (unsigned)name, (const void*)values,
            (name == GL_LIGHT_MODEL_AMBIENT ? 4u : 1u) * sizeof(*values));
    }
    float converted[4];
    int index;

    if (values == 0) {
        return;
    }
    if (name == GL_LIGHT_MODEL_AMBIENT) {
        for (index = 0; index < 4; ++index) {
            converted[index] = sxgl_int_to_colour(values[index]);
        }
    } else {
        converted[0] = (float)values[0];
    }
    sxgl_light_model_set(name, converted, 4, "glLightModeliv");
}

/* The faces a face enum names, as bits: 1 front, 2 back. 0 if it names none. */
static unsigned sxgl_faces(GLenum face)
{
    switch (face) {
    case GL_FRONT:
        return 1u;
    case GL_BACK:
        return 2u;
    case GL_FRONT_AND_BACK:
        return 3u;
    default:
        return 0u;
    }
}

/* The parameters GL_COLOR_MATERIAL makes track the current colour, as the
 * material names they cover. */
static int sxgl_tracks(const struct sxgl_context* context, unsigned face_bit, GLenum name)
{
    if (!context->colour_material || (sxgl_faces(context->colour_material_face) & face_bit) == 0) {
        return 0;
    }
    if (context->colour_material_mode == GL_AMBIENT_AND_DIFFUSE) {
        return name == GL_AMBIENT || name == GL_DIFFUSE;
    }
    return name == context->colour_material_mode;
}

static float* sxgl_material_field(struct sxgl_material* material, GLenum name)
{
    switch (name) {
    case GL_AMBIENT:
        return material->ambient;
    case GL_DIFFUSE:
        return material->diffuse;
    case GL_SPECULAR:
        return material->specular;
    case GL_EMISSION:
        return material->emission;
    case GL_SHININESS:
        return &material->shininess;
    case GL_COLOR_INDEXES:
        return material->colour_indexes;
    default:
        return 0;
    }
}

/* While GL_COLOR_MATERIAL is on, the parameters it names follow the current
 * colour: they take it whenever it changes and when tracking starts, and
 * keep the last one when it stops. */
static void sxgl_track_colour(struct sxgl_context* context)
{
    static const GLenum names[] = {GL_AMBIENT, GL_DIFFUSE, GL_SPECULAR, GL_EMISSION};
    unsigned face;
    size_t index;

    if (!context->colour_material) {
        return;
    }
    for (face = 0; face < 2; ++face) {
        for (index = 0; index < sizeof(names) / sizeof(names[0]); ++index) {
            if (sxgl_tracks(context, 1u << face, names[index])) {
                memcpy(sxgl_material_field(&context->materials[face], names[index]), context->current_colour,
                    4 * sizeof(float));
            }
        }
    }
}

/* How many values a material parameter takes in glMaterial; 0 if none. */
static int sxgl_material_values(GLenum name, int* colour)
{
    *colour = 0;
    switch (name) {
    case GL_AMBIENT:
    case GL_DIFFUSE:
    case GL_SPECULAR:
    case GL_EMISSION:
    case GL_AMBIENT_AND_DIFFUSE:
        *colour = 1;
        return 4;
    case GL_SHININESS:
        return 1;
    case GL_COLOR_INDEXES:
        return 3;
    default:
        return 0;
    }
}

static void sxgl_material_set(GLenum face, GLenum name, const float* values, int count, const char* call)
{
    struct sxgl_context* context = g_sxgl_current;
    unsigned faces = sxgl_faces(face);
    unsigned bit;
    int colour;
    int needed;

    /* Legal between glBegin and glEnd, like glColor. */
    if (context == 0 || values == 0) {
        return;
    }
    needed = sxgl_material_values(name, &colour);
    if (faces == 0 || needed == 0 || needed > count) {
        sxgl_raise(context, GL_INVALID_ENUM, call,
            faces == 0 ? "not a face" : needed == 0 ? "not a material parameter" : "a vector parameter");
        return;
    }
    if (name == GL_SHININESS && (values[0] < 0.0f || values[0] > 128.0f)) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "shininess outside [0, 128]");
        return;
    }
    for (bit = 0; bit < 2; ++bit) {
        struct sxgl_material* material = &context->materials[bit];
        if ((faces & (1u << bit)) == 0) {
            continue;
        }
        /* A parameter GL_COLOR_MATERIAL tracks belongs to the current colour
         * while it does: setting it would last only until the next glColor. */
        if (name == GL_AMBIENT_AND_DIFFUSE) {
            if (!sxgl_tracks(context, 1u << bit, GL_AMBIENT)) {
                memcpy(material->ambient, values, sizeof(material->ambient));
            }
            if (!sxgl_tracks(context, 1u << bit, GL_DIFFUSE)) {
                memcpy(material->diffuse, values, sizeof(material->diffuse));
            }
        } else if (!sxgl_tracks(context, 1u << bit, name)) {
            memcpy(sxgl_material_field(material, name), values, (size_t)needed * sizeof(float));
        }
    }
}

static void sxgl_material_set_int(GLenum face, GLenum name, const GLint* values, int count, const char* call)
{
    float converted[4];
    int colour;
    int needed;
    int index;

    if (values == 0) {
        return;
    }
    needed = sxgl_material_values(name, &colour);
    for (index = 0; index < needed && index < count; ++index) {
        converted[index] = colour ? sxgl_int_to_colour(values[index]) : (float)values[index];
    }
    sxgl_material_set(face, name, converted, count, call);
}

void glMaterialf(GLenum face, GLenum name, GLfloat value)
{
    SXGL_SAVE(glMaterialf, "uud", (unsigned)face, (unsigned)name, (double)value);
    sxgl_material_set(face, name, &value, 1, "glMaterialf");
}

void glMateriali(GLenum face, GLenum name, GLint value)
{
    SXGL_SAVE(glMateriali, "uuu", (unsigned)face, (unsigned)name, (unsigned)value);
    sxgl_material_set_int(face, name, &value, 1, "glMateriali");
}

void glMaterialfv(GLenum face, GLenum name, const GLfloat* values)
{
    int colour;

    if (values != 0) {
        SXGL_SAVE(glMaterialfv, "uub", (unsigned)face, (unsigned)name, (const void*)values,
            (size_t)sxgl_material_values(name, &colour) * sizeof(*values));
    }
    sxgl_material_set(face, name, values, 4, "glMaterialfv");
}

void glMaterialiv(GLenum face, GLenum name, const GLint* values)
{
    int colour;

    if (values != 0) {
        SXGL_SAVE(glMaterialiv, "uub", (unsigned)face, (unsigned)name, (const void*)values,
            (size_t)sxgl_material_values(name, &colour) * sizeof(*values));
    }
    sxgl_material_set_int(face, name, values, 4, "glMaterialiv");
}

/* glGetMaterial names one face, and GL_AMBIENT_AND_DIFFUSE is not a query. */
static int sxgl_material_get(GLenum face, GLenum name, float out[4], int* colour, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    const float* field;
    int count;

    if (context == 0) {
        return 0;
    }
    count = sxgl_material_values(name, colour);
    if ((face != GL_FRONT && face != GL_BACK) || count == 0 || name == GL_AMBIENT_AND_DIFFUSE) {
        sxgl_raise(context, GL_INVALID_ENUM, call, face != GL_FRONT && face != GL_BACK ? "not one face" : 0);
        return 0;
    }
    field = sxgl_material_field(&context->materials[face == GL_BACK], name);
    memcpy(out, field, (size_t)count * sizeof(float));
    return count;
}

void glGetMaterialfv(GLenum face, GLenum name, GLfloat* values)
{
    float found[4];
    int colour;
    int count;

    if (values == 0) {
        return;
    }
    count = sxgl_material_get(face, name, found, &colour, "glGetMaterialfv");
    memcpy(values, found, (size_t)count * sizeof(float));
}

void glGetMaterialiv(GLenum face, GLenum name, GLint* values)
{
    float found[4];
    int colour;
    int count;
    int index;

    if (values == 0) {
        return;
    }
    count = sxgl_material_get(face, name, found, &colour, "glGetMaterialiv");
    for (index = 0; index < count; ++index) {
        values[index] = colour ? sxgl_colour_to_int(found[index]) : sxgl_round_int(found[index]);
    }
}

void glColorMaterial(GLenum face, GLenum mode)
{
    SXGL_SAVE(glColorMaterial, "uu", (unsigned)face, (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glColorMaterial");

    if (context == 0) {
        return;
    }
    if (sxgl_faces(face) == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, "glColorMaterial", "not a face");
        return;
    }
    if (mode != GL_AMBIENT && mode != GL_DIFFUSE && mode != GL_SPECULAR && mode != GL_AMBIENT_AND_DIFFUSE &&
        mode != GL_EMISSION) {
        sxgl_raise(context, GL_INVALID_ENUM, "glColorMaterial", 0);
        return;
    }
    context->colour_material_face = face;
    context->colour_material_mode = mode;
    sxgl_track_colour(context);
}

/* A float parameter that names a token; -1, which none is, when it cannot. */
static GLint sxgl_enum_of(float value)
{
    return value >= 0.0f && value <= 65535.0f ? (GLint)value : -1;
}

static void sxgl_fog_scalar(struct sxgl_context* context, GLenum name, float value, const char* call)
{
    switch (name) {
    case GL_FOG_MODE: {
        GLenum mode = (GLenum)sxgl_enum_of(value);
        if (mode != GL_LINEAR && mode != GL_EXP && mode != GL_EXP2) {
            sxgl_raise(context, GL_INVALID_ENUM, call, "fog mode");
            return;
        }
        context->fog_mode = mode;
        return;
    }
    case GL_FOG_DENSITY:
        if (value < 0.0f) {
            sxgl_raise(context, GL_INVALID_VALUE, call, "negative density");
            return;
        }
        context->fog_density = value;
        return;
    case GL_FOG_START:
        context->fog_start = value;
        return;
    case GL_FOG_END:
        context->fog_end = value;
        return;
    case GL_FOG_INDEX:
        context->fog_index = value;
        return;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, call, "not a parameter of this call");
        return;
    }
}

void glFogf(GLenum name, GLfloat value)
{
    SXGL_SAVE(glFogf, "ud", (unsigned)name, (double)value);
    struct sxgl_context* context = sxgl_enter("glFogf");

    if (context != 0) {
        sxgl_fog_scalar(context, name, value, "glFogf");
    }
}

void glFogi(GLenum name, GLint value)
{
    SXGL_SAVE(glFogi, "uu", (unsigned)name, (unsigned)value);
    struct sxgl_context* context = sxgl_enter("glFogi");

    if (context != 0) {
        sxgl_fog_scalar(context, name, (float)value, "glFogi");
    }
}

void glFogfv(GLenum name, const GLfloat* values)
{
    if (values != 0) {
        SXGL_SAVE(glFogfv, "ub", (unsigned)name, (const void*)values,
            (name == GL_FOG_COLOR ? 4u : 1u) * sizeof(*values));
    }
    struct sxgl_context* context = sxgl_enter("glFogfv");

    if (context == 0 || values == 0) {
        return;
    }
    if (name == GL_FOG_COLOR) {
        sxgl_set4(context->fog_colour, sxgl_clamp01(values[0]), sxgl_clamp01(values[1]), sxgl_clamp01(values[2]),
            sxgl_clamp01(values[3]));
        context->pipeline_dirty = 1;
        return;
    }
    sxgl_fog_scalar(context, name, values[0], "glFogfv");
}

void glFogiv(GLenum name, const GLint* values)
{
    GLfloat converted[4];
    int index;

    if (values == 0) {
        return;
    }
    if (name != GL_FOG_COLOR) {
        glFogi(name, values[0]);
        return;
    }
    for (index = 0; index < 4; ++index) {
        converted[index] = sxgl_int_to_colour(values[index]);
    }
    glFogfv(name, converted);
}

/* ------------------------------------------------------------------------
 * Textures
 * ------------------------------------------------------------------------ */

static int sxgl_texture_slot_free(const struct sxgl_context* context, GLuint name)
{
    return name > context->texture_capacity || context->textures[name - 1] == 0;
}

/* Grows the name table so that `name` has a slot. */
static int sxgl_texture_reserve(struct sxgl_context* context, GLuint name)
{
    GLuint capacity;
    struct sxgl_texture** grown;

    if (name <= context->texture_capacity) {
        return 0;
    }
    capacity = context->texture_capacity == 0 ? 16u : context->texture_capacity;
    while (capacity < name) {
        capacity *= 2u;
    }
    grown = (struct sxgl_texture**)malloc(sizeof(*grown) * capacity);
    if (grown == 0) {
        return -1;
    }
    memset(grown, 0, sizeof(*grown) * capacity);
    if (context->textures != 0) {
        memcpy(grown, context->textures, sizeof(*grown) * context->texture_capacity);
        free(context->textures);
    }
    context->textures = grown;
    context->texture_capacity = capacity;
    return 0;
}

/* Names handed out by glGenTextures are marked used with an empty object, so
 * that a second glGenTextures does not return them again. */
void glGenTextures(GLsizei count, GLuint* names)
{
    struct sxgl_context* context = sxgl_enter("glGenTextures");
    GLuint candidate = 1;
    GLsizei index;

    if (context == 0 || names == 0) {
        return;
    }
    if (count < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glGenTextures", "negative count");
        return;
    }
    for (index = 0; index < count; ++index) {
        struct sxgl_texture* texture;

        while (!sxgl_texture_slot_free(context, candidate)) {
            candidate += 1;
        }
        if (sxgl_texture_reserve(context, candidate) != 0) {
            sxgl_raise(context, GL_OUT_OF_MEMORY, "glGenTextures", 0);
            return;
        }
        texture = (struct sxgl_texture*)malloc(sizeof(*texture));
        if (texture == 0) {
            sxgl_raise(context, GL_OUT_OF_MEMORY, "glGenTextures", 0);
            return;
        }
        sxgl_texture_init(texture);
        context->textures[candidate - 1] = texture;
        names[index] = candidate;
    }
}

void glDeleteTextures(GLsizei count, const GLuint* names)
{
    struct sxgl_context* context = sxgl_enter("glDeleteTextures");
    GLsizei index;

    if (context == 0 || names == 0) {
        return;
    }
    if (count < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glDeleteTextures", "negative count");
        return;
    }
    for (index = 0; index < count; ++index) {
        struct sxgl_texture* texture = sxgl_texture_object(context, names[index]);
        if (texture == 0) {
            continue;
        }
        sxgl_gpu_texture_free(context->gpu, &texture->gpu);
        sxgl_texture_free_levels(texture);
        free(texture);
        context->textures[names[index] - 1] = 0;
        if (context->bound_texture == names[index]) {
            context->bound_texture = 0;
        }
        if (context->bound_texture_1d == names[index]) {
            context->bound_texture_1d = 0;
        }
    }
    context->pipeline_dirty = 1;
}

void glBindTexture(GLenum target, GLuint name)
{
    SXGL_SAVE(glBindTexture, "uu", (unsigned)target, (unsigned)name);
    struct sxgl_context* context = sxgl_enter("glBindTexture");
    struct sxgl_texture* texture;
    int dimensions;

    if (context == 0) {
        return;
    }
    if (target != GL_TEXTURE_1D && target != GL_TEXTURE_2D) {
        sxgl_raise(context, GL_INVALID_ENUM, "glBindTexture", "GL_TEXTURE_1D or GL_TEXTURE_2D");
        return;
    }
    dimensions = target == GL_TEXTURE_1D ? 1 : 2;
    texture = sxgl_texture_object(context, name);
    if (name != 0 && texture == 0) {
        /* Binding an unused name creates the object, as in GL. */
        if (sxgl_texture_reserve(context, name) != 0) {
            sxgl_raise(context, GL_OUT_OF_MEMORY, "glBindTexture", 0);
            return;
        }
        texture = (struct sxgl_texture*)malloc(sizeof(*texture));
        if (texture == 0) {
            sxgl_raise(context, GL_OUT_OF_MEMORY, "glBindTexture", 0);
            return;
        }
        sxgl_texture_init(texture);
        context->textures[name - 1] = texture;
    }
    if (texture != 0) {
        /* The first bind gives a texture its dimensions for good. */
        if (texture->dimensions != 0 && texture->dimensions != dimensions) {
            sxgl_raise(context, GL_INVALID_OPERATION, "glBindTexture", "the texture has the other dimensions");
            return;
        }
        texture->dimensions = dimensions;
        texture->bound = 1;
    }
    if (dimensions == 1) {
        context->bound_texture_1d = name;
    } else {
        context->bound_texture = name;
    }
    context->pipeline_dirty = 1;
}

GLboolean glIsTexture(GLuint name)
{
    struct sxgl_context* context = sxgl_enter("glIsTexture");
    const struct sxgl_texture* texture;

    if (context == 0) {
        return GL_FALSE;
    }
    texture = sxgl_texture_object(context, name);
    return texture != 0 && texture->bound ? GL_TRUE : GL_FALSE;
}

static void sxgl_pixel_store(GLenum name, double value, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    int index = sxgl_pixel_store_index(name);
    GLint* storage;

    if (context == 0) {
        return;
    }
    if (index < 0) {
        sxgl_raise(context, GL_INVALID_ENUM, call, 0);
        return;
    }
    if (index == SXGL_STORE_SWAP_BYTES || index == SXGL_STORE_LSB_FIRST) {
        value = value != 0.0;
    } else {
        value = round(value);
        if (!(value >= 0.0 && value <= INT_MAX) ||
            (index == SXGL_STORE_ALIGNMENT && value != 1 && value != 2 && value != 4 && value != 8)) {
            sxgl_raise(context, GL_INVALID_VALUE, call, 0);
            return;
        }
    }
    storage = name >= GL_PACK_SWAP_BYTES ? context->pack : context->unpack;
    storage[index] = (GLint)value;
}

void glPixelStorei(GLenum name, GLint value)
{
    sxgl_pixel_store(name, value, "glPixelStorei");
}

void glPixelStoref(GLenum name, GLfloat value)
{
    sxgl_pixel_store(name, value, "glPixelStoref");
}

/* Layout in bytes, with the horizontal skip expressed in bits by the caller. */
static uint64_t sxgl_pixel_stride(const GLint store[SXGL_STORE_COUNT], int width, unsigned bits_per_pixel)
{
    uint64_t length = store[SXGL_STORE_ROW_LENGTH] != 0 ? store[SXGL_STORE_ROW_LENGTH] : width;
    unsigned alignment = (unsigned)store[SXGL_STORE_ALIGNMENT];
    uint64_t bytes = (length * bits_per_pixel + 7u) / 8u;

    return (bytes + alignment - 1u) & ~(uint64_t)(alignment - 1u);
}

static int sxgl_pixel_layout_fits(uint64_t stride, const GLint store[SXGL_STORE_COUNT], int width, int height,
    unsigned bits_per_pixel)
{
    uint64_t rows = (uint64_t)store[SXGL_STORE_SKIP_ROWS] + (unsigned)height - 1u;
    uint64_t row_bytes = (((uint64_t)store[SXGL_STORE_SKIP_PIXELS] + (unsigned)width) * bits_per_pixel + 7u) / 8u;

    return row_bytes <= PTRDIFF_MAX && (stride == 0 || rows <= ((uint64_t)PTRDIFF_MAX - row_bytes) / stride);
}

static double sxgl_pixel_clamp(double value)
{
    if (!(value > 0.0)) {
        return 0.0;
    }
    return value > 1.0 ? 1.0 : value;
}

static void sxgl_set_pixel_transfer(GLenum name, double value, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_pixel_transfer* transfer;
    float* real;

    if (context == 0) {
        return;
    }
    transfer = &context->transfer;
    switch (name) {
    case GL_MAP_COLOR: transfer->map_colour = value != 0.0; return;
    case GL_MAP_STENCIL: transfer->map_stencil = value != 0.0; return;
    case GL_INDEX_SHIFT:
    case GL_INDEX_OFFSET:
        value = round(value);
        if (!(value >= INT_MIN && value <= INT_MAX)) {
            sxgl_raise(context, GL_INVALID_VALUE, call, 0);
            return;
        }
        if (name == GL_INDEX_SHIFT) {
            transfer->index_shift = (GLint)value;
        } else {
            transfer->index_offset = (GLint)value;
        }
        return;
    default:
        break;
    }
    real = sxgl_pixel_transfer_real(transfer, name);
    if (real == 0 || name == GL_ZOOM_X || name == GL_ZOOM_Y) {
        sxgl_raise(context, GL_INVALID_ENUM, call, 0);
        return;
    }
    *real = (float)value;
}

void glPixelTransferf(GLenum name, GLfloat value)
{
    SXGL_SAVE(glPixelTransferf, "ud", (unsigned)name, (double)value);
    sxgl_set_pixel_transfer(name, value, "glPixelTransferf");
}

void glPixelTransferi(GLenum name, GLint value)
{
    SXGL_SAVE(glPixelTransferi, "uu", (unsigned)name, (unsigned)value);
    sxgl_set_pixel_transfer(name, value, "glPixelTransferi");
}

void glPixelZoom(GLfloat xfactor, GLfloat yfactor)
{
    SXGL_SAVE(glPixelZoom, "dd", (double)xfactor, (double)yfactor);
    struct sxgl_context* context = sxgl_enter("glPixelZoom");
    if (context != 0) {
        context->transfer.zoom[0] = xfactor;
        context->transfer.zoom[1] = yfactor;
    }
}

/* The entries of a table worth copying into a list: none when running it
 * will fail. */
static size_t sxgl_list_map_size(GLenum map, GLsizei size)
{
    return map >= GL_PIXEL_MAP_I_TO_I && map <= GL_PIXEL_MAP_A_TO_A && size > 0 && size <= SXGL_MAX_PIXEL_MAP_TABLE
        ? (size_t)size : 0u;
}

static struct sxgl_pixel_map* sxgl_pixel_map(struct sxgl_context* context, GLenum map, const char* call)
{
    if (map < GL_PIXEL_MAP_I_TO_I || map > GL_PIXEL_MAP_A_TO_A) {
        sxgl_raise(context, GL_INVALID_ENUM, call, 0);
        return 0;
    }
    return &context->transfer.maps[map - GL_PIXEL_MAP_I_TO_I];
}

static void sxgl_set_pixel_map(GLenum name, GLsizei size, GLenum type, const void* values, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_pixel_map* map;
    int index;

    if (context == 0) {
        return;
    }
    map = sxgl_pixel_map(context, name, call);
    if (map == 0) {
        return;
    }
    if (size < 1 || size > SXGL_MAX_PIXEL_MAP_TABLE || (name <= GL_PIXEL_MAP_I_TO_A && (size & (size - 1)) != 0)) {
        sxgl_raise(context, GL_INVALID_VALUE, call, 0);
        return;
    }
    if (values == 0) {
        return;
    }
    for (index = 0; index < size; ++index) {
        double value;
        double maximum = 1.0;
        switch (type) {
        case GL_UNSIGNED_INT:
            value = ((const GLuint*)values)[index];
            maximum = UINT_MAX;
            break;
        case GL_UNSIGNED_SHORT:
            value = ((const GLushort*)values)[index];
            maximum = USHRT_MAX;
            break;
        default:
            value = ((const GLfloat*)values)[index];
            break;
        }
        if (name >= GL_PIXEL_MAP_I_TO_R) {
            value = sxgl_pixel_clamp(value / maximum);
        } else if (name == GL_PIXEL_MAP_S_TO_S) {
            value = round(value);
        }
        map->values[index] = value;
    }
    map->size = size;
}

void glPixelMapfv(GLenum map, GLsizei size, const GLfloat* values)
{
    if (values != 0) {
        SXGL_SAVE(glPixelMapfv, "uub", (unsigned)map, (unsigned)size, (const void*)values, sxgl_list_map_size(map,
            size) * sizeof(*values));
    }
    sxgl_set_pixel_map(map, size, GL_FLOAT, values, "glPixelMapfv");
}

void glPixelMapuiv(GLenum map, GLsizei size, const GLuint* values)
{
    if (values != 0) {
        SXGL_SAVE(glPixelMapuiv, "uub", (unsigned)map, (unsigned)size, (const void*)values, sxgl_list_map_size(map,
            size) * sizeof(*values));
    }
    sxgl_set_pixel_map(map, size, GL_UNSIGNED_INT, values, "glPixelMapuiv");
}

void glPixelMapusv(GLenum map, GLsizei size, const GLushort* values)
{
    if (values != 0) {
        SXGL_SAVE(glPixelMapusv, "uub", (unsigned)map, (unsigned)size, (const void*)values, sxgl_list_map_size(map,
            size) * sizeof(*values));
    }
    sxgl_set_pixel_map(map, size, GL_UNSIGNED_SHORT, values, "glPixelMapusv");
}

static double sxgl_pixel_unsigned(double value, double maximum)
{
    return !(value > 0.0) ? 0.0 : value >= maximum ? maximum : round(value);
}

static void sxgl_get_pixel_map(GLenum name, GLenum type, void* values, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    const struct sxgl_pixel_map* map;
    int index;

    if (context == 0) {
        return;
    }
    map = sxgl_pixel_map(context, name, call);
    if (map == 0 || values == 0) {
        return;
    }
    for (index = 0; index < map->size; ++index) {
        double value = map->values[index];
        switch (type) {
        case GL_UNSIGNED_INT:
            if (name >= GL_PIXEL_MAP_I_TO_R) {
                value *= UINT_MAX;
            }
            ((GLuint*)values)[index] = (GLuint)sxgl_pixel_unsigned(value, UINT_MAX);
            break;
        case GL_UNSIGNED_SHORT:
            if (name >= GL_PIXEL_MAP_I_TO_R) {
                value *= USHRT_MAX;
            }
            ((GLushort*)values)[index] = (GLushort)sxgl_pixel_unsigned(value, USHRT_MAX);
            break;
        default:
            ((GLfloat*)values)[index] = (GLfloat)value;
            break;
        }
    }
}

void glGetPixelMapfv(GLenum map, GLfloat* values)
{
    sxgl_get_pixel_map(map, GL_FLOAT, values, "glGetPixelMapfv");
}

void glGetPixelMapuiv(GLenum map, GLuint* values)
{
    sxgl_get_pixel_map(map, GL_UNSIGNED_INT, values, "glGetPixelMapuiv");
}

void glGetPixelMapusv(GLenum map, GLushort* values)
{
    sxgl_get_pixel_map(map, GL_UNSIGNED_SHORT, values, "glGetPixelMapusv");
}

static void sxgl_transfer_rgba(const struct sxgl_pixel_transfer* transfer, double rgba[4], int clamp)
{
    int channel;
    for (channel = 0; channel < 4; ++channel) {
        double value = rgba[channel] * transfer->scale[channel] + transfer->bias[channel];
        if (transfer->map_colour) {
            const struct sxgl_pixel_map* map = &transfer->maps[GL_PIXEL_MAP_R_TO_R - GL_PIXEL_MAP_I_TO_I + channel];
            value = map->values[(int)round(sxgl_pixel_clamp(value) * (map->size - 1))];
        }
        rgba[channel] = clamp ? sxgl_pixel_clamp(value) : value;
    }
}

static double sxgl_transfer_depth(const struct sxgl_pixel_transfer* transfer, double depth)
{
    return sxgl_pixel_clamp(depth * transfer->scale[4] + transfer->bias[4]);
}

/* Index transfer uses 32 fractional bits and unsigned, zero-filled shifts.
 * Split the conversion before scaling so a negative value never has to be
 * converted directly to an unsigned integer. */
static uint64_t sxgl_transfer_index(const struct sxgl_pixel_transfer* transfer, double value)
{
    const double unit = 4294967296.0;
    double integer = isfinite(value) ? floor(value) : 0.0;
    uint64_t fraction = isfinite(value) ? (uint64_t)((value - integer) * unit) : 0u;
    uint32_t integral = (uint32_t)(int64_t)fmod(integer, unit);
    uint64_t fixed = ((uint64_t)integral << 32) + fraction;
    int shift = transfer->index_shift;

    if (shift <= -64 || shift >= 64) {
        fixed = 0;
    } else if (shift < 0) {
        fixed >>= -shift;
    } else {
        fixed <<= shift;
    }
    return fixed + ((uint64_t)(uint32_t)transfer->index_offset << 32);
}

static void sxgl_transfer_colour_index(const struct sxgl_pixel_transfer* transfer, double index, double rgba[4])
{
    uint32_t address = (uint32_t)((sxgl_transfer_index(transfer, index) + UINT64_C(0x80000000)) >> 32);
    int channel;
    for (channel = 0; channel < 4; ++channel) {
        const struct sxgl_pixel_map* map = &transfer->maps[GL_PIXEL_MAP_I_TO_R - GL_PIXEL_MAP_I_TO_I + channel];
        rgba[channel] = map->values[address & (unsigned)(map->size - 1)];
    }
}

static uint32_t sxgl_transfer_stencil(const struct sxgl_pixel_transfer* transfer, double index)
{
    uint32_t value = (uint32_t)(sxgl_transfer_index(transfer, index) >> 32);
    if (transfer->map_stencil) {
        const struct sxgl_pixel_map* map = &transfer->maps[GL_PIXEL_MAP_S_TO_S - GL_PIXEL_MAP_I_TO_I];
        double entry = map->values[value & (unsigned)(map->size - 1)];
        value = (uint32_t)(int64_t)(isfinite(entry) ? fmod(entry, 4294967296.0) : 0.0);
    }
    return value;
}

struct sxgl_pixel_layout {
    size_t stride;
    size_t skip_pixels;
    size_t skip_rows;
    GLenum type;
    GLenum format;
    int components;
    int bytes;
    int swap;
    int lsb_first;
};

static int sxgl_pixel_components(GLenum format)
{
    switch (format) {
    case GL_RGBA:
    case GL_BGRA: return 4;
    case GL_RGB:
    case GL_BGR: return 3;
    case GL_LUMINANCE_ALPHA: return 2;
    case GL_RED:
    case GL_GREEN:
    case GL_BLUE:
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_COLOR_INDEX:
    case GL_STENCIL_INDEX:
    case GL_DEPTH_COMPONENT: return 1;
    default: return 0;
    }
}

static int sxgl_pixel_component_bytes(GLenum type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT: return 2;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT: return 4;
    default: return 0;
    }
}

static int sxgl_pixel_layout(struct sxgl_context* context, struct sxgl_pixel_layout* layout, const GLint* store,
    GLenum format, GLenum type, int width, int height, const char* call)
{
    unsigned bits;
    uint64_t stride;
    int components = sxgl_pixel_components(format);
    int bytes = sxgl_pixel_component_bytes(type);

    if (components == 0 || (bytes == 0 && (type != GL_BITMAP ||
            (format != GL_COLOR_INDEX && format != GL_STENCIL_INDEX)))) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "invalid pixel format or type");
        return 0;
    }
    bits = type == GL_BITMAP ? 1u : (unsigned)(components * bytes) * 8u;
    stride = sxgl_pixel_stride(store, width, bits);
    if (width != 0 && height != 0 && !sxgl_pixel_layout_fits(stride, store, width, height, bits)) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "pixel layout exceeds addressable memory");
        return 0;
    }
    layout->stride = (size_t)stride;
    layout->skip_pixels = (size_t)store[SXGL_STORE_SKIP_PIXELS];
    layout->skip_rows = (size_t)store[SXGL_STORE_SKIP_ROWS];
    layout->type = type;
    layout->format = format;
    layout->components = components;
    layout->bytes = bytes;
    layout->swap = store[SXGL_STORE_SWAP_BYTES];
    layout->lsb_first = store[SXGL_STORE_LSB_FIRST];
    return 1;
}

static unsigned sxgl_bit_shift(size_t bit, int lsb_first)
{
    unsigned shift = (unsigned)(bit & 7u);
    return lsb_first ? shift : 7u - shift;
}

static int sxgl_bitmap_bit(const GLubyte* row, size_t bit, int lsb_first)
{
    return (row[bit / 8u] >> sxgl_bit_shift(bit, lsb_first)) & 1u;
}

/* The guest stores scalar types in little-endian order. Byte access also
 * handles unaligned client addresses and byte swapping for floating point. */
static uint32_t sxgl_pixel_word(const unsigned char* value, int bytes, int swap)
{
    uint32_t word = 0;
    int byte;
    for (byte = 0; byte < bytes; ++byte) {
        word |= (uint32_t)value[swap ? bytes - 1 - byte : byte] << (8 * byte);
    }
    return word;
}

static void sxgl_store_pixel_word(unsigned char* value, int bytes, int swap, uint32_t word)
{
    int byte;
    for (byte = 0; byte < bytes; ++byte) {
        value[swap ? bytes - 1 - byte : byte] = (unsigned char)(word >> (8 * byte));
    }
}

static int sxgl_pixel_signed(GLenum type)
{
    return type == GL_BYTE || type == GL_SHORT || type == GL_INT;
}

static double sxgl_pixel_maximum(int bytes)
{
    return bytes == 4 ? UINT_MAX : (1u << (bytes * 8)) - 1u;
}

static double sxgl_unpack_value(const struct sxgl_pixel_layout* layout, const unsigned char* source, int component)
{
    uint32_t word = sxgl_pixel_word(source, layout->bytes, layout->swap);
    double value;
    int is_signed = sxgl_pixel_signed(layout->type);

    if (layout->type == GL_FLOAT) {
        float real;
        memcpy(&real, &word, sizeof(real));
        return real;
    }
    if (is_signed) {
        uint64_t sign = UINT64_C(1) << (layout->bytes * 8 - 1);
        value = word & sign ? (double)((int64_t)word - (int64_t)(sign * 2u)) : (double)word;
    } else {
        value = word;
    }
    if (!component) {
        return value;
    }
    return (is_signed ? value * 2.0 + 1.0 : value) / sxgl_pixel_maximum(layout->bytes);
}

static void sxgl_unpack_pixel(const struct sxgl_pixel_layout* layout, const void* pixels, int x, int y, double out[4])
{
    const unsigned char* row = (const unsigned char*)pixels + (layout->skip_rows + (size_t)y) * layout->stride;
    size_t column = layout->skip_pixels + (size_t)x;
    const unsigned char* source = row + column * (unsigned)(layout->components * layout->bytes);
    double values[4];
    int index;

    if (layout->type == GL_BITMAP) {
        out[0] = sxgl_bitmap_bit(row, column, layout->lsb_first);
        return;
    }
    for (index = 0; index < layout->components; ++index) {
        values[index] = sxgl_unpack_value(layout, source + index * layout->bytes,
            layout->format != GL_COLOR_INDEX && layout->format != GL_STENCIL_INDEX);
    }
    out[0] = out[1] = out[2] = 0.0;
    out[3] = 1.0;
    switch (layout->format) {
    case GL_RGBA:
        out[3] = values[3];
        /* fall through */
    case GL_RGB:
        out[0] = values[0]; out[1] = values[1]; out[2] = values[2];
        break;
    case GL_BGRA:
        out[3] = values[3];
        /* fall through */
    case GL_BGR:
        out[0] = values[2]; out[1] = values[1]; out[2] = values[0];
        break;
    case GL_LUMINANCE_ALPHA:
        out[3] = values[1];
        /* fall through */
    case GL_LUMINANCE:
        out[0] = out[1] = out[2] = values[0];
        break;
    case GL_ALPHA: out[3] = values[0]; break;
    case GL_BLUE: out[2] = values[0]; break;
    case GL_GREEN: out[1] = values[0]; break;
    default: out[0] = values[0]; break;
    }
}

static void sxgl_pack_pixel(const struct sxgl_pixel_layout* layout, void* pixels, int x, int y, const double in[4],
    uint32_t stencil)
{
    unsigned char* row = (unsigned char*)pixels + (layout->skip_rows + (size_t)y) * layout->stride;
    size_t column = layout->skip_pixels + (size_t)x;
    unsigned char* destination = row + column * (unsigned)(layout->components * layout->bytes);
    double values[4] = {in[0], in[1], in[2], in[3]};
    int index;

    if (layout->type == GL_BITMAP) {
        unsigned shift = sxgl_bit_shift(column, layout->lsb_first);
        unsigned char* byte = row + column / 8u;
        *byte = (unsigned char)((*byte & ~(1u << shift)) | ((stencil & 1u) << shift));
        return;
    }
    switch (layout->format) {
    case GL_BGR:
    case GL_BGRA: values[0] = in[2]; values[2] = in[0]; break;
    case GL_GREEN: values[0] = in[1]; break;
    case GL_BLUE: values[0] = in[2]; break;
    case GL_ALPHA: values[0] = in[3]; break;
    case GL_LUMINANCE:
    case GL_LUMINANCE_ALPHA: values[0] = in[0] + in[1] + in[2]; values[1] = in[3]; break;
    default: break;
    }
    for (index = 0; index < layout->components; ++index) {
        uint32_t word;
        double maximum = sxgl_pixel_maximum(layout->bytes);
        int is_signed = sxgl_pixel_signed(layout->type);

        if (layout->type == GL_FLOAT) {
            float real = layout->format == GL_STENCIL_INDEX ? (float)stencil : (float)sxgl_pixel_clamp(values[index]);
            memcpy(&word, &real, sizeof(word));
        } else if (layout->format == GL_STENCIL_INDEX) {
            word = stencil & (is_signed ? (uint32_t)maximum >> 1 : (uint32_t)maximum);
        } else {
            double scaled = sxgl_pixel_clamp(values[index]) * maximum;
            word = (uint32_t)(int64_t)round(is_signed ? (scaled - 1.0) / 2.0 : scaled);
        }
        sxgl_store_pixel_word(destination + index * layout->bytes, layout->bytes, layout->swap, word);
    }
}

/* Recorded images: unpacked with the pixel storage of the moment, and kept
 * tightly packed for whatever storage the list runs under. */
void sxgl_list_tight_unpack(GLint saved[6], int enter)
{
    GLint* unpack = g_sxgl_current->unpack;

    if (!enter) {
        memcpy(unpack, saved, sizeof(g_sxgl_current->unpack));
        return;
    }
    memcpy(saved, unpack, sizeof(g_sxgl_current->unpack));
    memset(unpack, 0, sizeof(g_sxgl_current->unpack));
    unpack[SXGL_STORE_ALIGNMENT] = 1;
}

/* The image as a tightly packed allocation, or NULL: no image, one whose
 * command will fail when it runs, or no memory (which the list remembers). */
static unsigned char* sxgl_list_image(struct sxgl_context* context, GLenum format, GLenum type, GLsizei width,
    GLsizei height, const void* pixels, size_t* bytes)
{
    const GLint* store = context->unpack;
    int components = sxgl_pixel_components(format);
    int size = sxgl_pixel_component_bytes(type);
    unsigned bits = type == GL_BITMAP ? 1u : (unsigned)(components * size) * 8u;
    uint64_t stride;
    uint64_t row_bytes;
    unsigned char* image;
    GLsizei row;

    *bytes = 0;
    if (pixels == 0 || width <= 0 || height <= 0 || components == 0 || bits == 0 ||
        (type == GL_BITMAP && format != GL_COLOR_INDEX && format != GL_STENCIL_INDEX)) {
        return 0;
    }
    stride = sxgl_pixel_stride(store, width, bits);
    row_bytes = ((uint64_t)width * bits + 7u) / 8u;
    if (!sxgl_pixel_layout_fits(stride, store, width, height, bits)) {
        return 0;
    }
    image = row_bytes <= (uint64_t)PTRDIFF_MAX / (unsigned)height ? malloc((size_t)(row_bytes * (unsigned)height)) : 0;
    if (image == 0) {
        context->lists.out_of_memory = 1;
        return 0;
    }
    *bytes = (size_t)(row_bytes * (unsigned)height);
    for (row = 0; row < height; ++row) {
        const unsigned char* in = (const unsigned char*)pixels +
            ((size_t)store[SXGL_STORE_SKIP_ROWS] + (size_t)row) * (size_t)stride;
        unsigned char* out = image + (size_t)row * (size_t)row_bytes;
        size_t index;

        if (type == GL_BITMAP) {
            memset(out, 0, (size_t)row_bytes);
            for (index = 0; index < (size_t)width; ++index) {
                if (sxgl_bitmap_bit(in, (size_t)store[SXGL_STORE_SKIP_PIXELS] + index, store[SXGL_STORE_LSB_FIRST])) {
                    out[index / 8u] |= (unsigned char)(1u << sxgl_bit_shift(index, 0));
                }
            }
            continue;
        }
        in += (size_t)store[SXGL_STORE_SKIP_PIXELS] * (size_t)(components * size);
        for (index = 0; index < (size_t)row_bytes; index += (size_t)size) {
            sxgl_store_pixel_word(out + index, size, 0, sxgl_pixel_word(in + index, size, store[SXGL_STORE_SWAP_BYTES]));
        }
    }
    return image;
}

#define SXGL_SAVE_IMAGE(name, format, type, width, height, pixels, ...)                                          \
    do {                                                                                                         \
        if (sxgl_recording()) {                                                                                  \
            size_t image_bytes;                                                                                  \
            unsigned char* image_copy = sxgl_list_image(g_sxgl_current, format, type, width, height, pixels,     \
                &image_bytes);                                                                                   \
            sxgl_list_record(&g_sxgl_current->lists, SXGL_OP_##name, __VA_ARGS__, (const void*)image_copy,       \
                image_bytes);                                                                                    \
            free(image_copy);                                                                                    \
            return;                                                                                              \
        }                                                                                                        \
    } while (0)

union sxgl_frame_pixel {
    uint32_t word; /* packed BGR or stencil index */
    float depth;
};

struct sxgl_frame_region {
    int x0, y0, x1, y1; /* GL window coordinates */
    const uint32_t* gpu_pixels;
};

static int sxgl_read_region(struct sxgl_context* context, GLenum format, int x, int y, int width, int height,
    struct sxgl_frame_region* region, const char* call);
static union sxgl_frame_pixel sxgl_read_frame_pixel(const struct sxgl_context* context,
    const struct sxgl_frame_region* region, GLenum format, int x, int y);
static void sxgl_frame_values(union sxgl_frame_pixel pixel, GLenum format, double values[4]);

/* A texel as it is stored: the channels the base format keeps, absent ones 1. */
static uint32_t sxgl_make_texel(GLenum base_format, double rgba[4])
{
    switch (base_format) {
    case GL_ALPHA:
        rgba[0] = rgba[1] = rgba[2] = 1.0;
        break;
    case GL_LUMINANCE:
        rgba[3] = 1.0;
        /* fall through */
    case GL_LUMINANCE_ALPHA:
        rgba[1] = rgba[2] = rgba[0];
        break;
    case GL_INTENSITY:
        rgba[1] = rgba[2] = rgba[3] = rgba[0];
        break;
    case GL_RGB:
        rgba[3] = 1.0;
        break;
    default:
        break;
    }
    return ((uint32_t)sxgl_to_byte((float)rgba[3]) << 24) | ((uint32_t)sxgl_to_byte((float)rgba[0]) << 16) |
        ((uint32_t)sxgl_to_byte((float)rgba[1]) << 8) | (uint32_t)sxgl_to_byte((float)rgba[2]);
}

/* Fills what of the ring the image does not define: all of it without a
 * border, and above and below a 1D image, which has no border there (and is
 * never sampled there, sxgl_t_over_w). */
static void sxgl_fill_ring(const struct sxgl_texture* texture, struct sxgl_texture_level* level)
{
    double rgba[4];
    uint32_t texel;
    int x, y;

    if (level->texels == 0) {
        return;
    }
    for (x = 0; x < 4; ++x) {
        rgba[x] = texture->border_colour[x];
    }
    texel = sxgl_make_texel(level->base_format, rgba);
    for (y = -1; y <= level->height; ++y) {
        int ring_row = y < 0 || y == level->height;
        if (level->border != 0 && !(texture->dimensions == 1 && ring_row)) {
            continue;
        }
        for (x = -1; x <= level->width; ++x) {
            if (ring_row || x < 0 || x == level->width) {
                level->origin[(ptrdiff_t)y * level->pitch + x] = texel;
            }
        }
    }
}

/* Writes width by height pixels at (x, y) of the image, which may start in
 * the ring (the border). */
static void sxgl_copy_texels(const struct sxgl_context* context, struct sxgl_texture_level* level, int x, int y,
    int width, int height, const struct sxgl_pixel_layout* layout, const void* pixels)
{
    int row, column;

    for (row = 0; row < height; ++row) {
        uint32_t* out = level->origin + (ptrdiff_t)(y + row) * level->pitch + x;
        for (column = 0; column < width; ++column) {
            double rgba[4];
            sxgl_unpack_pixel(layout, pixels, column, row, rgba);
            if (layout->format == GL_COLOR_INDEX) {
                sxgl_transfer_colour_index(&context->transfer, rgba[0], rgba);
            } else {
                sxgl_transfer_rgba(&context->transfer, rgba, 1);
            }
            out[column] = sxgl_make_texel(level->base_format, rgba);
        }
    }
}

/* The dimensions a target names, and whether it is a proxy: 0 when it is
 * neither 1D nor 2D. */
static int sxgl_target_dimensions(GLenum target, int* proxy)
{
    *proxy = target == GL_PROXY_TEXTURE_1D || target == GL_PROXY_TEXTURE_2D;
    if (target == GL_TEXTURE_1D || target == GL_PROXY_TEXTURE_1D) {
        return 1;
    }
    return target == GL_TEXTURE_2D || target == GL_PROXY_TEXTURE_2D ? 2 : 0;
}

/* The checks the image calls share. */
static int sxgl_tex_image_valid(struct sxgl_context* context, GLint level, GLsizei width, GLsizei height, GLint border,
    const char* call)
{
    if (level < 0 || level >= SXGL_MAX_TEXTURE_LEVELS) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "level outside [0, log2(GL_MAX_TEXTURE_SIZE)]");
        return 0;
    }
    if (border != 0 && border != 1) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "border 0 or 1");
        return 0;
    }
    if (width < 0 || height < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "negative size");
        return 0;
    }
    return 1;
}

/* A size, border included: a power of two up to 1024 plus the border on
 * each side, or 0, the null texture. */
static int sxgl_tex_size_valid(GLsizei size, GLint border)
{
    GLsizei inner = size - 2 * border;
    return size == 0 || (inner > 0 && (inner & (inner - 1)) == 0 && inner <= SXGL_MAX_TEXTURE_SIZE);
}

/* An image of that size (border included; a 1D one is given height 1),
 * cleared; 0 after raising the error. Built aside and swapped in by
 * sxgl_tex_replace: the sampler never sees a half-made image (the immutable
 * resource of D3D, behind GL's mutable call). */
static int sxgl_tex_prepare(struct sxgl_context* context, struct sxgl_texture_level* image, int dimensions,
    GLint internal_format, GLsizei width, GLsizei height, GLint border, const char* call)
{
    size_t count;

    memset(image, 0, sizeof(*image));
    if (!sxgl_tex_size_valid(width, border) || (dimensions == 2 && !sxgl_tex_size_valid(height, border))) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "size is not a power of two up to 1024 plus the border");
        return 0;
    }
    image->internal_format = internal_format;
    image->base_format = sxgl_base_format(internal_format);
    if (width == 0 || height == 0) {
        return 1;
    }
    image->border = border;
    image->width = width - 2 * border;
    image->height = dimensions == 2 ? height - 2 * border : 1;
    image->pitch = image->width + 2;
    count = (size_t)image->pitch * (size_t)(image->height + 2);
    image->texels = (uint32_t*)malloc(count * sizeof(uint32_t));
    if (image->texels == 0) {
        sxgl_raise(context, GL_OUT_OF_MEMORY, call, 0);
        return 0;
    }
    memset(image->texels, 0, count * sizeof(uint32_t));
    image->origin = image->texels + image->pitch + 1;
    return 1;
}

static void sxgl_tex_replace(struct sxgl_context* context, struct sxgl_texture* texture, GLint level,
    struct sxgl_texture_level* image)
{
    sxgl_fill_ring(texture, image);
    free(texture->levels[level].texels);
    texture->levels[level] = *image;
    texture->generation += 1u;
    context->pipeline_dirty = 1;
}

static void sxgl_tex_image(GLenum target, int expected, GLint level, GLint internal_format, GLsizei width,
    GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid* pixels, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_texture_level image;
    struct sxgl_pixel_layout layout;
    int proxy;
    int dimensions = sxgl_target_dimensions(target, &proxy);

    if (context == 0) {
        return;
    }
    if (dimensions != expected || format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "invalid target or pixel format");
        return;
    }
    if (sxgl_base_format(internal_format) == 0) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "unsupported internal format");
        return;
    }
    if (!sxgl_tex_image_valid(context, level, width, height, border, call)) {
        return;
    }
    if (proxy) {
        struct sxgl_texture_level* answer = &context->proxies[dimensions - 1][level];
        if (!sxgl_pixel_layout(context, &layout, context->unpack, format, type, 0, 0, call)) {
            return;
        }
        memset(answer, 0, sizeof(*answer));
        if (width != 0 && height != 0 && sxgl_tex_size_valid(width, border) &&
            (dimensions == 1 || sxgl_tex_size_valid(height, border))) {
            answer->internal_format = internal_format;
            answer->base_format = sxgl_base_format(internal_format);
            answer->border = border;
            answer->width = width - 2 * border;
            answer->height = dimensions == 2 ? height - 2 * border : 1;
        }
        return;
    }
    if (!sxgl_pixel_layout(context, &layout, context->unpack, format, type, pixels != 0 ? width : 0,
            pixels != 0 ? height : 0, call) ||
        !sxgl_tex_prepare(context, &image, dimensions, internal_format, width, height, border, call)) {
        return;
    }
    if (pixels != 0 && image.texels != 0) {
        sxgl_copy_texels(context, &image, -border, dimensions == 2 ? -border : 0, width, height, &layout, pixels);
    }
    sxgl_tex_replace(context, sxgl_target_texture(context, dimensions), level, &image);
}

void glTexImage1D(GLenum target, GLint level, GLint internal_format, GLsizei width, GLint border, GLenum format,
    GLenum type, const GLvoid* pixels)
{
    /* A proxy is answered at once, never recorded (section 5.4). */
    if (target != GL_PROXY_TEXTURE_1D) {
        /* A size that will be refused is not read: the program may not have it. */
        SXGL_SAVE_IMAGE(glTexImage1D, format, type, width, 1, width <= SXGL_MAX_TEXTURE_SIZE + 2 ? pixels : 0,
            "uuuuuuub", (unsigned)target, (unsigned)level, (unsigned)internal_format, (unsigned)width,
            (unsigned)border, (unsigned)format, (unsigned)type);
    }
    sxgl_tex_image(target, 1, level, internal_format, width, 1, border, format, type, pixels, "glTexImage1D");
}

void glTexImage2D(GLenum target, GLint level, GLint internal_format, GLsizei width, GLsizei height, GLint border,
    GLenum format, GLenum type, const GLvoid* pixels)
{
    /* A proxy is answered at once, never recorded (section 5.4). */
    if (target != GL_PROXY_TEXTURE_2D) {
        /* A size that will be refused is not read: the program may not have it. */
        SXGL_SAVE_IMAGE(glTexImage2D, format, type, width, height,
            width <= SXGL_MAX_TEXTURE_SIZE + 2 && height <= SXGL_MAX_TEXTURE_SIZE + 2 ? pixels : 0, "uuuuuuuub",
            (unsigned)target, (unsigned)level, (unsigned)internal_format, (unsigned)width, (unsigned)height,
            (unsigned)border, (unsigned)format, (unsigned)type);
    }
    sxgl_tex_image(target, 2, level, internal_format, width, height, border, format, type, pixels, "glTexImage2D");
}

/* The level a sub-image call writes, after its checks: x and y may reach
 * into the border. NULL after raising the error. */
static struct sxgl_texture_level* sxgl_sub_image_level(struct sxgl_context* context, GLenum target, int expected,
    GLint level, GLint x, GLint y, GLsizei width, GLsizei height, struct sxgl_texture** texture, const char* call)
{
    struct sxgl_texture_level* image;
    int proxy;
    int b;

    if (sxgl_target_dimensions(target, &proxy) != expected || proxy) {
        sxgl_raise(context, GL_INVALID_ENUM, call, expected == 1 ? "only GL_TEXTURE_1D" : "only GL_TEXTURE_2D");
        return 0;
    }
    if (level < 0 || level >= SXGL_MAX_TEXTURE_LEVELS) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "level outside [0, log2(GL_MAX_TEXTURE_SIZE)]");
        return 0;
    }
    *texture = sxgl_target_texture(context, expected);
    image = &(*texture)->levels[level];
    if (image->texels == 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, call, "no image defined at that level");
        return 0;
    }
    b = image->border;
    if (width < 0 || height < 0 || x < -b || (int64_t)x + width > (int64_t)image->width + b ||
        (expected == 2 && (y < -b || (int64_t)y + height > (int64_t)image->height + b))) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "outside the image");
        return 0;
    }
    return image;
}

static void sxgl_tex_sub_image(GLenum target, int expected, GLint level, GLint x, GLint y, GLsizei width,
    GLsizei height, GLenum format, GLenum type, const GLvoid* pixels, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_texture* texture;
    struct sxgl_texture_level* image;
    struct sxgl_pixel_layout layout;
    int proxy;

    if (context == 0) {
        return;
    }
    if (sxgl_target_dimensions(target, &proxy) == expected && !proxy &&
        (format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX)) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "invalid pixel format");
        return;
    }
    image = sxgl_sub_image_level(context, target, expected, level, x, y, width, height, &texture, call);
    if (image == 0 ||
        !sxgl_pixel_layout(context, &layout, context->unpack, format, type, pixels != 0 ? width : 0,
            pixels != 0 ? height : 0, call) ||
        pixels == 0 || width == 0 || height == 0) {
        return;
    }
    sxgl_copy_texels(context, image, x, y, width, height, &layout, pixels);
    texture->generation += 1u;
}

void glTexSubImage1D(GLenum target, GLint level, GLint x, GLsizei width, GLenum format, GLenum type,
    const GLvoid* pixels)
{
    SXGL_SAVE_IMAGE(glTexSubImage1D, format, type, width, 1, width <= SXGL_MAX_TEXTURE_SIZE + 2 ? pixels : 0,
        "uuuuuub", (unsigned)target, (unsigned)level, (unsigned)x, (unsigned)width, (unsigned)format, (unsigned)type);
    sxgl_tex_sub_image(target, 1, level, x, 0, width, 1, format, type, pixels, "glTexSubImage1D");
}

void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format,
    GLenum type, const GLvoid* pixels)
{
    SXGL_SAVE_IMAGE(glTexSubImage2D, format, type, width, height,
        width <= SXGL_MAX_TEXTURE_SIZE + 2 && height <= SXGL_MAX_TEXTURE_SIZE + 2 ? pixels : 0, "uuuuuuuub",
        (unsigned)target, (unsigned)level, (unsigned)x, (unsigned)y, (unsigned)width, (unsigned)height,
        (unsigned)format, (unsigned)type);
    sxgl_tex_sub_image(target, 2, level, x, y, width, height, format, type, pixels, "glTexSubImage2D");
}

/* The framebuffer as texels of `image`, from (x, y) to the image's
 * (x_offset, y_offset), which may be in the border. What lies outside the
 * framebuffer is undefined in GL: it keeps what the image had. 0 when the
 * transfer failed. */
static int sxgl_copy_frame(struct sxgl_context* context, struct sxgl_texture_level* image, GLint x_offset,
    GLint y_offset, GLint x, GLint y, GLsizei width, GLsizei height, const char* call)
{
    struct sxgl_frame_region region;
    int row, column;

    if (!sxgl_read_region(context, GL_RGBA, x, y, width, height, &region, call)) {
        return region.x0 >= region.x1 || region.y0 >= region.y1;
    }
    for (row = region.y0; row < region.y1; ++row) {
        uint32_t* out = image->origin + (ptrdiff_t)(y_offset + (int)((int64_t)row - y)) * image->pitch;
        for (column = region.x0; column < region.x1; ++column) {
            double rgba[4];
            sxgl_frame_values(sxgl_read_frame_pixel(context, &region, GL_RGBA, column, row), GL_RGBA, rgba);
            sxgl_transfer_rgba(&context->transfer, rgba, 1);
            out[x_offset + (int)((int64_t)column - x)] = sxgl_make_texel(image->base_format, rgba);
        }
    }
    return 1;
}

static void sxgl_copy_tex_image(GLenum target, int expected, GLint level, GLenum internal_format, GLint x, GLint y,
    GLsizei width, GLsizei height, GLint border, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_texture_level image;
    int proxy;

    if (context == 0) {
        return;
    }
    /* Unlike glTexImage, 1 to 4 are not internal formats here. */
    if (sxgl_target_dimensions(target, &proxy) != expected || proxy || internal_format <= 4 ||
        sxgl_base_format((GLint)internal_format) == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "invalid target or internal format");
        return;
    }
    if (!sxgl_tex_image_valid(context, level, width, height, border, call) ||
        !sxgl_tex_prepare(context, &image, expected, (GLint)internal_format, width, height, border, call)) {
        return;
    }
    if (image.texels != 0 &&
        !sxgl_copy_frame(context, &image, -border, expected == 2 ? -border : 0, x, y, width, height, call)) {
        free(image.texels);
        return;
    }
    sxgl_tex_replace(context, sxgl_target_texture(context, expected), level, &image);
}

void glCopyTexImage1D(GLenum target, GLint level, GLenum internal_format, GLint x, GLint y, GLsizei width,
    GLint border)
{
    SXGL_SAVE(glCopyTexImage1D, "uuuuuuu", (unsigned)target, (unsigned)level, (unsigned)internal_format, (unsigned)x,
        (unsigned)y, (unsigned)width, (unsigned)border);
    sxgl_copy_tex_image(target, 1, level, internal_format, x, y, width, 1, border, "glCopyTexImage1D");
}

void glCopyTexImage2D(GLenum target, GLint level, GLenum internal_format, GLint x, GLint y, GLsizei width,
    GLsizei height, GLint border)
{
    SXGL_SAVE(glCopyTexImage2D, "uuuuuuuu", (unsigned)target, (unsigned)level, (unsigned)internal_format, (unsigned)x,
        (unsigned)y, (unsigned)width, (unsigned)height, (unsigned)border);
    sxgl_copy_tex_image(target, 2, level, internal_format, x, y, width, height, border, "glCopyTexImage2D");
}

static void sxgl_copy_tex_sub_image(GLenum target, int expected, GLint level, GLint x_offset, GLint y_offset, GLint x,
    GLint y, GLsizei width, GLsizei height, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_texture* texture;
    struct sxgl_texture_level* image;

    if (context == 0) {
        return;
    }
    image = sxgl_sub_image_level(context, target, expected, level, x_offset, y_offset, width, height, &texture, call);
    if (image != 0 && sxgl_copy_frame(context, image, x_offset, y_offset, x, y, width, height, call)) {
        texture->generation += 1u;
    }
}

void glCopyTexSubImage1D(GLenum target, GLint level, GLint x_offset, GLint x, GLint y, GLsizei width)
{
    SXGL_SAVE(glCopyTexSubImage1D, "uuuuuu", (unsigned)target, (unsigned)level, (unsigned)x_offset, (unsigned)x,
        (unsigned)y, (unsigned)width);
    sxgl_copy_tex_sub_image(target, 1, level, x_offset, 0, x, y, width, 1, "glCopyTexSubImage1D");
}

void glCopyTexSubImage2D(GLenum target, GLint level, GLint x_offset, GLint y_offset, GLint x, GLint y, GLsizei width,
    GLsizei height)
{
    SXGL_SAVE(glCopyTexSubImage2D, "uuuuuuuu", (unsigned)target, (unsigned)level, (unsigned)x_offset,
        (unsigned)y_offset, (unsigned)x, (unsigned)y, (unsigned)width, (unsigned)height);
    sxgl_copy_tex_sub_image(target, 2, level, x_offset, y_offset, x, y, width, height, "glCopyTexSubImage2D");
}

void glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, GLvoid* pixels)
{
    struct sxgl_context* context = sxgl_enter("glGetTexImage");
    const struct sxgl_texture_level* image;
    struct sxgl_pixel_layout layout;
    int row, column, proxy, dimensions, b, rows;

    if (context == 0) {
        return;
    }
    dimensions = sxgl_target_dimensions(target, &proxy);
    if (dimensions == 0 || proxy || format == GL_COLOR_INDEX || format == GL_STENCIL_INDEX ||
        format == GL_DEPTH_COMPONENT) {
        sxgl_raise(context, GL_INVALID_ENUM, "glGetTexImage", "invalid target or pixel format");
        return;
    }
    if (level < 0 || level >= SXGL_MAX_TEXTURE_LEVELS) {
        sxgl_raise(context, GL_INVALID_VALUE, "glGetTexImage", "level outside [0, log2(GL_MAX_TEXTURE_SIZE)]");
        return;
    }
    image = &sxgl_target_texture(context, dimensions)->levels[level];
    b = image->border;
    rows = dimensions == 2 ? image->height + 2 * b : 1;
    if (!sxgl_pixel_layout(context, &layout, context->pack, format, type, image->width + 2 * b, rows,
            "glGetTexImage") || image->texels == 0 || pixels == 0) {
        return;
    }
    /* The border comes back with the image. */
    for (row = 0; row < rows; ++row) {
        const uint32_t* in = image->origin + (ptrdiff_t)(row - (dimensions == 2 ? b : 0)) * image->pitch - b;
        for (column = 0; column < image->width + 2 * b; ++column) {
            uint32_t texel = in[column];
            double rgba[4] = {((texel >> 16) & 0xffu) / 255.0, ((texel >> 8) & 0xffu) / 255.0, (texel & 0xffu) / 255.0,
                (texel >> 24) / 255.0};

            /* Section 6.1.4: luminance and intensity come back in red alone. */
            switch (image->base_format) {
            case GL_ALPHA:
                rgba[0] = rgba[1] = rgba[2] = 0.0;
                break;
            case GL_INTENSITY:
                rgba[3] = 1.0;
                /* fall through */
            case GL_LUMINANCE:
            case GL_LUMINANCE_ALPHA:
                rgba[1] = rgba[2] = 0.0;
                break;
            default:
                break;
            }
            sxgl_transfer_rgba(&context->transfer, rgba, 0);
            sxgl_pack_pixel(&layout, pixels, column, row, rgba, 0);
        }
    }
}

/* A level's parameter: 0 on error. */
static int sxgl_get_tex_level(GLenum target, GLint level, GLenum name, GLint* out, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    const struct sxgl_texture_level* image;
    GLenum base;
    int has, proxy, dimensions;

    if (context == 0) {
        return 0;
    }
    dimensions = sxgl_target_dimensions(target, &proxy);
    if (dimensions == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "a texture target or its proxy");
        return 0;
    }
    if (level < 0 || level >= SXGL_MAX_TEXTURE_LEVELS) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "level outside [0, log2(GL_MAX_TEXTURE_SIZE)]");
        return 0;
    }
    image = proxy ? &context->proxies[dimensions - 1][level] : &sxgl_target_texture(context, dimensions)->levels[level];
    base = image->base_format;
    switch (name) {
    case GL_TEXTURE_WIDTH: *out = image->width != 0 ? image->width + 2 * image->border : 0; return 1;
    case GL_TEXTURE_HEIGHT:
        *out = image->height == 0 ? 0 : dimensions == 2 ? image->height + 2 * image->border : 1;
        return 1;
    case GL_TEXTURE_BORDER: *out = image->border; return 1;
    case GL_TEXTURE_INTERNAL_FORMAT:
        /* 1 is the initial value; a refused proxy's is 0, as all its state. */
        *out = image->internal_format != 0 || proxy ? image->internal_format : 1;
        return 1;
    case GL_TEXTURE_RED_SIZE:
    case GL_TEXTURE_GREEN_SIZE:
    case GL_TEXTURE_BLUE_SIZE: has = base == GL_RGB || base == GL_RGBA; break;
    case GL_TEXTURE_ALPHA_SIZE: has = base == GL_ALPHA || base == GL_LUMINANCE_ALPHA || base == GL_RGBA; break;
    case GL_TEXTURE_LUMINANCE_SIZE: has = base == GL_LUMINANCE || base == GL_LUMINANCE_ALPHA; break;
    case GL_TEXTURE_INTENSITY_SIZE: has = base == GL_INTENSITY; break;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, call, 0);
        return 0;
    }
    *out = has ? 8 : 0;
    return 1;
}

void glGetTexLevelParameteriv(GLenum target, GLint level, GLenum name, GLint* values)
{
    GLint value;

    if (sxgl_get_tex_level(target, level, name, &value, "glGetTexLevelParameteriv") && values != 0) {
        values[0] = value;
    }
}

void glGetTexLevelParameterfv(GLenum target, GLint level, GLenum name, GLfloat* values)
{
    GLint value;

    if (sxgl_get_tex_level(target, level, name, &value, "glGetTexLevelParameterfv") && values != 0) {
        values[0] = (GLfloat)value;
    }
}

/* One texture's priority, the unit a list records. Every texture lives in
 * main memory, so a priority is kept and changes nothing. */
static void sxgl_prioritize(GLsizei count, GLuint name, GLclampf priority)
{
    SXGL_SAVE(glPrioritizeTextures, "uud", (unsigned)count, (unsigned)name, (double)priority);
    struct sxgl_context* context = sxgl_enter("glPrioritizeTextures");
    struct sxgl_texture* texture;

    if (context == 0) {
        return;
    }
    if (count < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glPrioritizeTextures", "negative count");
        return;
    }
    /* Texture 0 and names with no texture are passed over. */
    texture = count != 0 ? sxgl_texture_object(context, name) : 0;
    if (texture != 0) {
        texture->priority = sxgl_clamp01(priority);
    }
}

void glPrioritizeTextures(GLsizei count, const GLuint* names, const GLclampf* priorities)
{
    GLsizei index;

    if (count <= 0 || names == 0 || priorities == 0) {
        sxgl_prioritize(count < 0 ? -1 : 0, 0, 0.0f);
        return;
    }
    for (index = 0; index < count; ++index) {
        sxgl_prioritize(1, names[index], priorities[index]);
    }
}

GLboolean glAreTexturesResident(GLsizei count, const GLuint* names, GLboolean* residences)
{
    struct sxgl_context* context = sxgl_enter("glAreTexturesResident");
    GLsizei index;

    /* Nothing is written: that is the answer when every texture is resident. */
    (void)residences;
    if (context == 0) {
        return GL_FALSE;
    }
    if (count < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glAreTexturesResident", "negative count");
        return GL_FALSE;
    }
    for (index = 0; names != 0 && index < count; ++index) {
        const struct sxgl_texture* texture = sxgl_texture_object(context, names[index]);
        if (texture == 0 || !texture->bound) {
            sxgl_raise(context, GL_INVALID_VALUE, "glAreTexturesResident", "not a texture");
            return GL_FALSE;
        }
    }
    return GL_TRUE;
}

void glTexParameteri(GLenum target, GLenum name, GLint value)
{
    if (name == GL_TEXTURE_PRIORITY) {
        glTexParameterf(target, name, sxgl_int_to_colour(value));
        return;
    }
    SXGL_SAVE(glTexParameteri, "uuu", (unsigned)target, (unsigned)name, (unsigned)value);
    struct sxgl_context* context = sxgl_enter("glTexParameteri");
    struct sxgl_texture* texture;
    int proxy;
    int dimensions;

    if (context == 0) {
        return;
    }
    dimensions = sxgl_target_dimensions(target, &proxy);
    if (dimensions == 0 || proxy) {
        sxgl_raise(context, GL_INVALID_ENUM, "glTexParameteri", "GL_TEXTURE_1D or GL_TEXTURE_2D");
        return;
    }
    texture = sxgl_target_texture(context, dimensions);
    switch (name) {
    case GL_TEXTURE_MIN_FILTER:
    case GL_TEXTURE_MAG_FILTER:
        if (value != GL_NEAREST && value != GL_LINEAR &&
            (name == GL_TEXTURE_MAG_FILTER || !sxgl_is_mipmap_filter((GLenum)value))) {
            sxgl_raise(context, GL_INVALID_ENUM, "glTexParameteri",
                name == GL_TEXTURE_MAG_FILTER ? "magnification: GL_NEAREST or GL_LINEAR" : "minification filter");
            return;
        }
        if (name == GL_TEXTURE_MIN_FILTER) {
            texture->min_filter = (GLenum)value;
        } else {
            texture->mag_filter = (GLenum)value;
        }
        break;
    case GL_TEXTURE_WRAP_S:
    case GL_TEXTURE_WRAP_T:
        if (value != GL_REPEAT && value != GL_CLAMP && value != GL_CLAMP_TO_EDGE) {
            sxgl_raise(context, GL_INVALID_ENUM, "glTexParameteri", "wrap mode");
            return;
        }
        if (name == GL_TEXTURE_WRAP_S) {
            texture->wrap_s = (GLenum)value;
        } else {
            texture->wrap_t = (GLenum)value;
        }
        break;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, "glTexParameteri", "not a parameter of this call");
        return;
    }
    context->pipeline_dirty = 1;
}

void glTexEnvi(GLenum target, GLenum name, GLint value)
{
    SXGL_SAVE(glTexEnvi, "uuu", (unsigned)target, (unsigned)name, (unsigned)value);
    struct sxgl_context* context = sxgl_enter("glTexEnvi");

    if (context == 0) {
        return;
    }
    if (target != GL_TEXTURE_ENV || name != GL_TEXTURE_ENV_MODE) {
        sxgl_raise(context, GL_INVALID_ENUM, "glTexEnvi", "only GL_TEXTURE_ENV_MODE");
        return;
    }
    if (value != GL_MODULATE && value != GL_REPLACE && value != GL_DECAL && value != GL_BLEND) {
        sxgl_raise(context, GL_INVALID_ENUM, "glTexEnvi", "GL_MODULATE, GL_REPLACE, GL_DECAL or GL_BLEND");
        return;
    }
    context->texture_env = (GLenum)value;
    context->pipeline_dirty = 1;
}

void glTexParameterf(GLenum target, GLenum name, GLfloat value)
{
    if (name != GL_TEXTURE_PRIORITY) {
        glTexParameteri(target, name, sxgl_enum_of(value));
        return;
    }
    SXGL_SAVE(glTexParameterf, "uud", (unsigned)target, (unsigned)name, (double)value);
    struct sxgl_context* context = sxgl_enter("glTexParameterf");
    int proxy;
    int dimensions;

    if (context == 0) {
        return;
    }
    dimensions = sxgl_target_dimensions(target, &proxy);
    if (dimensions == 0 || proxy) {
        sxgl_raise(context, GL_INVALID_ENUM, "glTexParameterf", "GL_TEXTURE_1D or GL_TEXTURE_2D");
        return;
    }
    sxgl_target_texture(context, dimensions)->priority = sxgl_clamp01(value);
}

/* GL_TEXTURE_BORDER_COLOR, the one vector parameter. */
static void sxgl_tex_border_colour(GLenum target, const GLfloat* values)
{
    SXGL_SAVE(glTexParameterfv, "uub", (unsigned)target, (unsigned)GL_TEXTURE_BORDER_COLOR, (const void*)values,
        4 * sizeof(*values));
    struct sxgl_context* context = sxgl_enter("glTexParameterfv");
    struct sxgl_texture* texture;
    int proxy;
    int dimensions;
    int index;

    if (context == 0) {
        return;
    }
    dimensions = sxgl_target_dimensions(target, &proxy);
    if (dimensions == 0 || proxy) {
        sxgl_raise(context, GL_INVALID_ENUM, "glTexParameterfv", "GL_TEXTURE_1D or GL_TEXTURE_2D");
        return;
    }
    texture = sxgl_target_texture(context, dimensions);
    for (index = 0; index < 4; ++index) {
        texture->border_colour[index] = sxgl_clamp01(values[index]);
    }
    for (index = 0; index < SXGL_MAX_TEXTURE_LEVELS; ++index) {
        sxgl_fill_ring(texture, &texture->levels[index]);
    }
    texture->generation += 1u;
    context->pipeline_dirty = 1;
}

void glTexParameterfv(GLenum target, GLenum name, const GLfloat* values)
{
    if (values == 0) {
        return;
    }
    if (name == GL_TEXTURE_BORDER_COLOR) {
        sxgl_tex_border_colour(target, values);
        return;
    }
    glTexParameterf(target, name, values[0]);
}

void glTexParameteriv(GLenum target, GLenum name, const GLint* values)
{
    GLfloat colour[4];
    int index;

    if (values == 0) {
        return;
    }
    if (name == GL_TEXTURE_BORDER_COLOR) {
        for (index = 0; index < 4; ++index) {
            colour[index] = sxgl_int_to_colour(values[index]);
        }
        sxgl_tex_border_colour(target, colour);
        return;
    }
    glTexParameteri(target, name, values[0]);
}

/* A texture parameter, as how many values it has: 0 on error. `*colour`
 * says integer queries map them linearly, as they do colours. */
static int sxgl_get_tex_parameter(GLenum target, GLenum name, float out[4], int* colour, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    const struct sxgl_texture* texture;
    int proxy;
    int dimensions;

    *colour = 0;
    if (context == 0) {
        return 0;
    }
    dimensions = sxgl_target_dimensions(target, &proxy);
    if (dimensions == 0 || proxy) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "GL_TEXTURE_1D or GL_TEXTURE_2D");
        return 0;
    }
    texture = sxgl_target_texture(context, dimensions);
    switch (name) {
    case GL_TEXTURE_MIN_FILTER: out[0] = (float)texture->min_filter; return 1;
    case GL_TEXTURE_MAG_FILTER: out[0] = (float)texture->mag_filter; return 1;
    case GL_TEXTURE_WRAP_S: out[0] = (float)texture->wrap_s; return 1;
    case GL_TEXTURE_WRAP_T: out[0] = (float)texture->wrap_t; return 1;
    case GL_TEXTURE_PRIORITY: out[0] = texture->priority; *colour = 1; return 1;
    case GL_TEXTURE_RESIDENT: out[0] = 1.0f; return 1;
    case GL_TEXTURE_BORDER_COLOR:
        memcpy(out, texture->border_colour, sizeof(texture->border_colour));
        *colour = 1;
        return 4;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, call, "not a parameter of this call");
        return 0;
    }
}

void glGetTexParameteriv(GLenum target, GLenum name, GLint* values)
{
    float found[4];
    int colour;
    int count = values != 0 ? sxgl_get_tex_parameter(target, name, found, &colour, "glGetTexParameteriv") : 0;
    int index;

    for (index = 0; index < count; ++index) {
        values[index] = colour ? sxgl_colour_to_int(found[index]) : (GLint)found[index];
    }
}

void glGetTexParameterfv(GLenum target, GLenum name, GLfloat* values)
{
    float found[4];
    int colour;
    int count = values != 0 ? sxgl_get_tex_parameter(target, name, found, &colour, "glGetTexParameterfv") : 0;

    if (count != 0) {
        memcpy(values, found, (size_t)count * sizeof(*values));
    }
}

void glTexEnvf(GLenum target, GLenum name, GLfloat value)
{
    glTexEnvi(target, name, sxgl_enum_of(value));
}

void glTexEnvfv(GLenum target, GLenum name, const GLfloat* values)
{
    if (values == 0) {
        return;
    }
    if (target != GL_TEXTURE_ENV || name != GL_TEXTURE_ENV_COLOR) {
        glTexEnvi(target, name, sxgl_enum_of(values[0]));
        return;
    }
    SXGL_SAVE(glTexEnvfv, "uub", (unsigned)target, (unsigned)name, (const void*)values, 4 * sizeof(*values));
    struct sxgl_context* context = sxgl_enter("glTexEnvfv");

    if (context != 0) {
        sxgl_set4(context->texture_env_colour, sxgl_clamp01(values[0]), sxgl_clamp01(values[1]),
            sxgl_clamp01(values[2]), sxgl_clamp01(values[3]));
        context->pipeline_dirty = 1;
    }
}

void glTexEnviv(GLenum target, GLenum name, const GLint* values)
{
    GLfloat converted[4];
    int index;

    if (values == 0) {
        return;
    }
    if (target != GL_TEXTURE_ENV || name != GL_TEXTURE_ENV_COLOR) {
        glTexEnvi(target, name, values[0]);
        return;
    }
    for (index = 0; index < 4; ++index) {
        converted[index] = sxgl_int_to_colour(values[index]);
    }
    glTexEnvfv(target, name, converted);
}

/* The texture environment's query, as how many values it has: 0 on error. */
static int sxgl_get_tex_env(GLenum target, GLenum name, float out[4], const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);

    if (context == 0) {
        return 0;
    }
    if (target == GL_TEXTURE_ENV && name == GL_TEXTURE_ENV_MODE) {
        out[0] = (float)context->texture_env;
        return 1;
    }
    if (target == GL_TEXTURE_ENV && name == GL_TEXTURE_ENV_COLOR) {
        memcpy(out, context->texture_env_colour, sizeof(context->texture_env_colour));
        return 4;
    }
    sxgl_raise(context, GL_INVALID_ENUM, call, 0);
    return 0;
}

void glGetTexEnvfv(GLenum target, GLenum name, GLfloat* values)
{
    float found[4];
    int count = values != 0 ? sxgl_get_tex_env(target, name, found, "glGetTexEnvfv") : 0;

    if (count != 0) {
        memcpy(values, found, (size_t)count * sizeof(*values));
    }
}

void glGetTexEnviv(GLenum target, GLenum name, GLint* values)
{
    float found[4];
    int count = values != 0 ? sxgl_get_tex_env(target, name, found, "glGetTexEnviv") : 0;
    int index;

    for (index = 0; index < count; ++index) {
        values[index] = count == 4 ? sxgl_colour_to_int(found[index]) : (GLint)found[index];
    }
}

/* ------------------------------------------------------------------------
 * Texture coordinate generation (OpenGL 1.1, section 2.10.4)
 * ------------------------------------------------------------------------ */

static struct sxgl_tex_gen* sxgl_tex_gen_for(struct sxgl_context* context, GLenum coord, const char* call)
{
    if (coord < GL_S || coord > GL_Q) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "coordinate");
        return 0;
    }
    return &context->tex_gen[coord - GL_S];
}

static void sxgl_tex_gen_mode(GLenum coord, GLenum name, double value, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_tex_gen* gen;

    if (context == 0 || (gen = sxgl_tex_gen_for(context, coord, call)) == 0) {
        return;
    }
    if (name != GL_TEXTURE_GEN_MODE) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "parameter");
        return;
    }
    if (value != GL_OBJECT_LINEAR && value != GL_EYE_LINEAR &&
        (value != GL_SPHERE_MAP || coord == GL_R || coord == GL_Q)) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "mode");
        return;
    }
    gen->mode = (GLenum)value;
}

/* plane times the inverse of the modelview: row vector p with p * M = plane,
 * by Gauss-Jordan elimination on the transpose. 0 when M is singular. */
static int sxgl_plane_to_eye(const struct sxgl_matrix* matrix, const double plane[4], float out[4])
{
    double rows[4][5];
    int column, row, index;

    for (row = 0; row < 4; ++row) {
        for (column = 0; column < 4; ++column) {
            rows[row][column] = (double)matrix->m[row * 4 + column];
        }
        rows[row][4] = plane[row];
    }
    for (column = 0; column < 4; ++column) {
        int pivot = column;
        for (row = column + 1; row < 4; ++row) {
            if (fabs(rows[row][column]) > fabs(rows[pivot][column])) {
                pivot = row;
            }
        }
        if (!(fabs(rows[pivot][column]) > 0.0)) {
            return 0;
        }
        for (index = 0; index < 5; ++index) {
            double swap = rows[column][index];
            rows[column][index] = rows[pivot][index];
            rows[pivot][index] = swap;
        }
        for (row = 0; row < 4; ++row) {
            double factor = rows[row][column] / rows[column][column];
            if (row == column) {
                continue;
            }
            for (index = column; index < 5; ++index) {
                rows[row][index] -= factor * rows[column][index];
            }
        }
    }
    for (row = 0; row < 4; ++row) {
        out[row] = (float)(rows[row][4] / rows[row][row]);
    }
    return 1;
}

void glClipPlane(GLenum plane, const GLdouble* equation)
{
    if (equation != 0) {
        SXGL_SAVE(glClipPlane, "ub", (unsigned)plane, (const void*)equation, 4 * sizeof(*equation));
    }
    struct sxgl_context* context = sxgl_enter("glClipPlane");

    if (context == 0 || equation == 0) {
        return;
    }
    if (plane < GL_CLIP_PLANE0 || plane >= GL_CLIP_PLANE0 + SXGL_MAX_CLIP_PLANES) {
        sxgl_raise(context, GL_INVALID_ENUM, "glClipPlane", "no such plane");
        return;
    }
    /* Undefined with a singular modelview: the plane keeps its value. */
    (void)sxgl_plane_to_eye(&context->modelview[context->modelview_top], equation,
        context->clip_planes[plane - GL_CLIP_PLANE0]);
}

void glGetClipPlane(GLenum plane, GLdouble* equation)
{
    struct sxgl_context* context = sxgl_enter("glGetClipPlane");
    int index;

    if (context == 0 || equation == 0) {
        return;
    }
    if (plane < GL_CLIP_PLANE0 || plane >= GL_CLIP_PLANE0 + SXGL_MAX_CLIP_PLANES) {
        sxgl_raise(context, GL_INVALID_ENUM, "glGetClipPlane", "no such plane");
        return;
    }
    for (index = 0; index < 4; ++index) {
        equation[index] = context->clip_planes[plane - GL_CLIP_PLANE0][index];
    }
}

static void sxgl_tex_gen_plane(GLenum coord, GLenum name, const double plane[4], const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_tex_gen* gen;

    if (context == 0 || (gen = sxgl_tex_gen_for(context, coord, call)) == 0) {
        return;
    }
    if (name == GL_OBJECT_PLANE) {
        sxgl_set4(gen->object_plane, (float)plane[0], (float)plane[1], (float)plane[2], (float)plane[3]);
    } else {
        /* The specification leaves a singular modelview undefined: the
         * plane then keeps its previous value. */
        (void)sxgl_plane_to_eye(&context->modelview[context->modelview_top], plane, gen->eye_plane);
    }
}

static int sxgl_tex_gen_get(GLenum coord, GLenum name, float out[4], const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    const struct sxgl_tex_gen* gen;

    if (context == 0 || (gen = sxgl_tex_gen_for(context, coord, call)) == 0) {
        return 0;
    }
    switch (name) {
    case GL_TEXTURE_GEN_MODE:
        out[0] = (float)gen->mode;
        return 1;
    case GL_OBJECT_PLANE:
        memcpy(out, gen->object_plane, sizeof(gen->object_plane));
        return 4;
    case GL_EYE_PLANE:
        memcpy(out, gen->eye_plane, sizeof(gen->eye_plane));
        return 4;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, call, "parameter");
        return 0;
    }
}

void glTexGeni(GLenum coord, GLenum name, GLint value)
{
    SXGL_SAVE(glTexGeni, "uuu", (unsigned)coord, (unsigned)name, (unsigned)value);
    sxgl_tex_gen_mode(coord, name, (double)value, "glTexGeni");
}

void glTexGeniv(GLenum coord, GLenum name, const GLint* values)
{
    if (values != 0) {
        SXGL_SAVE(glTexGeniv, "uub", (unsigned)coord, (unsigned)name, (const void*)values,
            (name == GL_OBJECT_PLANE || name == GL_EYE_PLANE ? 4u : 1u) * sizeof(*values));
    }
    double plane[4] = {0.0, 0.0, 0.0, 0.0};
    int count = name == GL_OBJECT_PLANE || name == GL_EYE_PLANE ? 4 : 1;
    int index;

    if (values == 0) {
        return;
    }
    if (count == 1) {
        sxgl_tex_gen_mode(coord, name, (double)values[0], "glTexGeniv");
        return;
    }
    for (index = 0; index < count; ++index) {
        plane[index] = (double)values[index];
    }
    sxgl_tex_gen_plane(coord, name, plane, "glTexGeniv");
}

void glGetTexGeniv(GLenum coord, GLenum name, GLint* values)
{
    float found[4];
    int count = values != 0 ? sxgl_tex_gen_get(coord, name, found, "glGetTexGeniv") : 0;
    int index;

    for (index = 0; index < count; ++index) {
        values[index] = sxgl_round_int(found[index]);
    }
}

void glTexGenf(GLenum coord, GLenum name, GLfloat value)
{
    SXGL_SAVE(glTexGenf, "uud", (unsigned)coord, (unsigned)name, (double)value);
    sxgl_tex_gen_mode(coord, name, (double)value, "glTexGenf");
}

void glTexGenfv(GLenum coord, GLenum name, const GLfloat* values)
{
    if (values != 0) {
        SXGL_SAVE(glTexGenfv, "uub", (unsigned)coord, (unsigned)name, (const void*)values,
            (name == GL_OBJECT_PLANE || name == GL_EYE_PLANE ? 4u : 1u) * sizeof(*values));
    }
    double plane[4] = {0.0, 0.0, 0.0, 0.0};
    int count = name == GL_OBJECT_PLANE || name == GL_EYE_PLANE ? 4 : 1;
    int index;

    if (values == 0) {
        return;
    }
    if (count == 1) {
        sxgl_tex_gen_mode(coord, name, (double)values[0], "glTexGenfv");
        return;
    }
    for (index = 0; index < count; ++index) {
        plane[index] = (double)values[index];
    }
    sxgl_tex_gen_plane(coord, name, plane, "glTexGenfv");
}

void glGetTexGenfv(GLenum coord, GLenum name, GLfloat* values)
{
    float found[4];
    int count = values != 0 ? sxgl_tex_gen_get(coord, name, found, "glGetTexGenfv") : 0;
    int index;

    for (index = 0; index < count; ++index) {
        values[index] = (GLfloat)found[index];
    }
}

void glTexGend(GLenum coord, GLenum name, GLdouble value)
{
    SXGL_SAVE(glTexGend, "uud", (unsigned)coord, (unsigned)name, (double)value);
    sxgl_tex_gen_mode(coord, name, (double)value, "glTexGend");
}

void glTexGendv(GLenum coord, GLenum name, const GLdouble* values)
{
    if (values != 0) {
        SXGL_SAVE(glTexGendv, "uub", (unsigned)coord, (unsigned)name, (const void*)values,
            (name == GL_OBJECT_PLANE || name == GL_EYE_PLANE ? 4u : 1u) * sizeof(*values));
    }
    double plane[4] = {0.0, 0.0, 0.0, 0.0};
    int count = name == GL_OBJECT_PLANE || name == GL_EYE_PLANE ? 4 : 1;
    int index;

    if (values == 0) {
        return;
    }
    if (count == 1) {
        sxgl_tex_gen_mode(coord, name, (double)values[0], "glTexGendv");
        return;
    }
    for (index = 0; index < count; ++index) {
        plane[index] = (double)values[index];
    }
    sxgl_tex_gen_plane(coord, name, plane, "glTexGendv");
}

void glGetTexGendv(GLenum coord, GLenum name, GLdouble* values)
{
    float found[4];
    int count = values != 0 ? sxgl_tex_gen_get(coord, name, found, "glGetTexGendv") : 0;
    int index;

    for (index = 0; index < count; ++index) {
        values[index] = (GLdouble)found[index];
    }
}

/* ------------------------------------------------------------------------
 * 4. Span routines
 * ------------------------------------------------------------------------ */

static inline int sxgl_clamp_byte(int32_t value)
{
    if (value < 0) {
        return 0;
    }
    if (value > 255) {
        return 255;
    }
    return (int)value;
}

static inline int sxgl_compare(GLenum function, float left, float right)
{
    switch (function) {
    case GL_NEVER:
        return 0;
    case GL_LESS:
        return left < right;
    case GL_EQUAL:
        return left == right;
    case GL_LEQUAL:
        return left <= right;
    case GL_GREATER:
        return left > right;
    case GL_NOTEQUAL:
        return left != right;
    case GL_GEQUAL:
        return left >= right;
    default:
        return 1;
    }
}

/* A texel's index along one axis, for GL_NEAREST: GL_CLAMP clamps the
 * coordinate to [0, 1], so it ends at the edge texel as GL_CLAMP_TO_EDGE does. */
static inline int sxgl_wrap(int64_t coordinate, int size, GLenum wrap)
{
    if (wrap == GL_REPEAT) {
        return (int)(coordinate & (int64_t)(size - 1));
    }
    if (coordinate < 0) {
        return 0;
    }
    if (coordinate >= size) {
        return size - 1;
    }
    return (int)coordinate;
}

/* The two texels GL_LINEAR blends along one axis, and the weight of the
 * second, 0..255. u is in texels, 16.16. GL_CLAMP clamps u to [0, size] and
 * may reach one texel past the image, into the ring: the border. */
static inline void sxgl_linear_axis(int64_t u, int size, GLenum wrap, int* first, int* second, uint32_t* weight)
{
    int64_t uu;

    if (wrap == GL_CLAMP) {
        uu = (u < 0 ? 0 : u > ((int64_t)size << 16) ? (int64_t)size << 16 : u) - 0x8000;
        *first = (int)(uu >> 16);
        *second = *first + 1;
    } else {
        uu = u - 0x8000;
        *first = sxgl_wrap(uu >> 16, size, wrap);
        *second = sxgl_wrap((uu >> 16) + 1, size, wrap);
    }
    *weight = (uint32_t)((uu >> 8) & 0xff);
}

/* u, v in texels of `level`, 16.16; the wrap modes are the texture's. */
static inline uint32_t sxgl_sample_nearest(
    const struct sxgl_texture* texture, const struct sxgl_texture_level* level, int64_t u, int64_t v)
{
    int x = sxgl_wrap(u >> 16, level->width, texture->wrap_s);
    int y = sxgl_wrap(v >> 16, level->height, texture->wrap_t);
    return level->origin[(ptrdiff_t)y * level->pitch + x];
}

static inline uint32_t sxgl_lerp_texel(uint32_t left, uint32_t right, uint32_t weight)
{
    /* Two channels per multiply: 0x00ff00ff lanes. */
    uint32_t inverse = 256u - weight;
    uint32_t rb = (((left & 0x00ff00ffu) * inverse + (right & 0x00ff00ffu) * weight) >> 8) & 0x00ff00ffu;
    uint32_t ag = ((((left >> 8) & 0x00ff00ffu) * inverse + ((right >> 8) & 0x00ff00ffu) * weight)) & 0xff00ff00u;
    return rb | ag;
}

static inline uint32_t sxgl_sample_linear(
    const struct sxgl_texture* texture, const struct sxgl_texture_level* level, int64_t u, int64_t v)
{
    int x0, x1, y0, y1;
    uint32_t fx, fy;
    const uint32_t* row0;
    const uint32_t* row1;

    sxgl_linear_axis(u, level->width, texture->wrap_s, &x0, &x1, &fx);
    sxgl_linear_axis(v, level->height, texture->wrap_t, &y0, &y1, &fy);
    row0 = level->origin + (ptrdiff_t)y0 * level->pitch;
    row1 = level->origin + (ptrdiff_t)y1 * level->pitch;
    return sxgl_lerp_texel(sxgl_lerp_texel(row0[x0], row0[x1], fx), sxgl_lerp_texel(row1[x0], row1[x1], fx), fy);
}

/* Where a pixel samples a mipmapped texture: the filter and the level or
 * two levels, chosen from its level of detail. */
struct sxgl_mip_choice {
    int linear; /* the filter within a level */
    int first; /* level */
    int second; /* level blended in, or -1 */
    uint32_t weight; /* of `second`, 0..256 */
};

/* OpenGL 1.1, section 3.8.5: lambda = log2(rho) decides between the
 * magnification filter on level 0 (lambda <= c) and the minification one,
 * which picks the nearest level or blends the two around lambda. */
static inline struct sxgl_mip_choice sxgl_choose_mip(const struct sxgl_texture* texture, int levels, float lambda)
{
    struct sxgl_mip_choice choice = {0, 0, -1, 0};
    GLenum min = texture->min_filter;
    float c = texture->mag_filter == GL_LINEAR &&
            (min == GL_NEAREST_MIPMAP_NEAREST || min == GL_NEAREST_MIPMAP_LINEAR)
        ? 0.5f
        : 0.0f;
    int last = levels - 1;

    if (lambda <= c) {
        choice.linear = texture->mag_filter == GL_LINEAR;
        return choice;
    }
    choice.linear = min == GL_LINEAR_MIPMAP_NEAREST || min == GL_LINEAR_MIPMAP_LINEAR;
    if (min == GL_NEAREST_MIPMAP_NEAREST || min == GL_LINEAR_MIPMAP_NEAREST) {
        int level = lambda <= 0.5f ? 0 : (int)ceilf(lambda + 0.5f) - 1;
        choice.first = level > last ? last : level;
        return choice;
    }
    if (lambda >= (float)last) {
        choice.first = last;
        return choice;
    }
    choice.first = (int)lambda;
    choice.second = choice.first + 1;
    choice.weight = (uint32_t)((lambda - (float)choice.first) * 256.0f);
    return choice;
}

/* A texture coordinate over q. A projective q may be zero, where the result
 * is undefined but has to stay finite. */
static inline float sxgl_inverse_q(float q)
{
    return fabsf(q) > 1e-30f ? 1.0f / q : 0.0f;
}

/* A 16.16 texture coordinate, bounded so that stepping it across a segment
 * cannot overflow. NaN, from an undefined coordinate, takes the lower bound. */
static inline int64_t sxgl_texel_fixed(float value)
{
    if (!(value > -0x1p55f)) {
        return -((int64_t)1 << 55);
    }
    return value < 0x1p55f ? (int64_t)value : (int64_t)1 << 55;
}

static inline float sxgl_lambda_of(float rho_squared)
{
    /* log2(sqrt(x)) = log2(x) / 2; bounded, because rho has no limit where a
     * projective q reaches zero. */
    return rho_squared > 0.0f ? 0.5f * log2f(rho_squared < 1e30f ? rho_squared : 1e30f) : -1.0f;
}

/* lambda = log2(rho) where the span's q, s/w and t/w are q, sq and tq, for a
 * texture of width by height texels at level 0. rho is the one the
 * specification prefers to its approximations: the larger of the lengths of
 * the texel coordinates' derivatives along x and along y, both from the plane
 * equations. A GPU approximates it per 2x2 pixels, each its own way within
 * the bounds the specification sets, so the two backends choose slightly
 * different levels where lambda changes fast. */
static inline float sxgl_lambda(const struct sxgl_span* span, float q, float sq, float tq, float width, float height)
{
    float inverse_squared = 1.0f / (q * q);
    float dudx = (span->dsq * q - sq * span->dq) * inverse_squared * width;
    float dvdx = (span->dtq * q - tq * span->dq) * inverse_squared * height;
    float dudy = (span->dsq_dy * q - sq * span->dq_dy) * inverse_squared * width;
    float dvdy = (span->dtq_dy * q - tq * span->dq_dy) * inverse_squared * height;
    float along_x = dudx * dudx + dvdx * dvdx;
    float along_y = dudy * dudy + dvdy * dvdy;
    float rho_squared = along_x > along_y ? along_x : along_y;

    return sxgl_lambda_of(rho_squared);
}

/* A blend factor for one channel: source (s) and destination (d) colour, both
 * 0..255, and the source alpha; the result is 0..256. */
static inline int sxgl_blend_factor(GLenum factor, int s, int d, int alpha)
{
    switch (factor) {
    case GL_ZERO:
        return 0;
    case GL_ONE:
        return 256;
    case GL_SRC_COLOR:
        return s + (s >> 7);
    case GL_ONE_MINUS_SRC_COLOR:
        return 256 - (s + (s >> 7));
    case GL_SRC_ALPHA:
        return alpha + (alpha >> 7);
    case GL_ONE_MINUS_SRC_ALPHA:
        return 256 - (alpha + (alpha >> 7));
    case GL_DST_ALPHA:
        /* No alpha in the colour buffer: destination alpha is 1. */
        return 256;
    case GL_ONE_MINUS_DST_ALPHA:
        return 0;
    case GL_DST_COLOR:
        return d + (d >> 7);
    case GL_ONE_MINUS_DST_COLOR:
        return 256 - (d + (d >> 7));
    case GL_SRC_ALPHA_SATURATE:
        /* min(As, 1 - Ad), and destination alpha is 1. */
        return 0;
    default:
        return 0;
    }
}

static inline void sxgl_stencil_write(const struct sxgl_stencil_state* stencil, uint8_t* pixel, GLenum operation)
{
    unsigned value = *pixel;

    switch (operation) {
    case GL_ZERO: value = 0; break;
    case GL_REPLACE: value = (unsigned)stencil->reference; break;
    case GL_INCR: value += value < SXGL_STENCIL_MASK; break;
    case GL_DECR: value -= value > 0; break;
    case GL_INVERT: value ^= SXGL_STENCIL_MASK; break;
    default: return; /* GL_KEEP */
    }
    *pixel = (uint8_t)((*pixel & ~stencil->write_mask) | (value & stencil->write_mask));
}

/* Colour and fog at pixel x of the span and their steps to pixel x + steps,
 * exact at both and linear between, as the texture coordinates are. Both are
 * pixels the triangle covers, where 1/w is positive; the clamp is for what
 * snapping the vertices to the subpixel grid moves. */
static __attribute__((noinline)) void sxgl_perspective_segment(const struct sxgl_span* span, int x, int steps,
    int32_t value[5], int32_t step[5])
{
    float w0 = span->w + span->dw * (float)x;
    float w1 = w0 + span->dw * (float)steps;
    float inverse0 = w0 > 0.0f ? 1.0f / w0 : 0.0f;
    float inverse1 = w1 > 0.0f ? 1.0f / w1 : 0.0f;
    float scale = steps > 0 ? 1.0f / (float)steps : 0.0f;
    int index;

    for (index = 0; index < 5; ++index) {
        const float limit = index < 4 ? 255.0f * 65536.0f : 65536.0f;
        float c0 = span->over_w[index] + span->dover_w[index] * (float)x;
        float c1 = (c0 + span->dover_w[index] * (float)steps) * inverse1;

        c0 *= inverse0;
        c0 = c0 > 0.0f ? (c0 < limit ? c0 : limit) : 0.0f;
        c1 = c1 > 0.0f ? (c1 < limit ? c1 : limit) : 0.0f;
        value[index] = (int32_t)c0;
        step[index] = (int32_t)((c1 - c0) * scale);
    }
}

/* The one inner loop. Every specialized routine is this function with
 * `features` a compile-time constant, so each `if (features & ...)` folds away;
 * the generic routine is the same code with the features read at run time. */
/* A logic operation on packed pixels, source s and destination d. */
static uint32_t sxgl_logic(GLenum op, uint32_t s, uint32_t d)
{
    switch (op) {
    case GL_CLEAR: return 0u;
    case GL_AND: return s & d;
    case GL_AND_REVERSE: return s & ~d;
    case GL_AND_INVERTED: return ~s & d;
    case GL_NOOP: return d;
    case GL_XOR: return s ^ d;
    case GL_OR: return s | d;
    case GL_NOR: return ~(s | d);
    case GL_EQUIV: return ~(s ^ d);
    case GL_INVERT: return ~d;
    case GL_OR_REVERSE: return s | ~d;
    case GL_COPY_INVERTED: return ~s;
    case GL_OR_INVERTED: return ~s | d;
    case GL_NAND: return ~(s & d);
    case GL_SET: return ~0u;
    default: return s;
    }
}

static inline __attribute__((always_inline)) uint64_t sxgl_span_core(
    const struct sxgl_pipeline* pipeline, const struct sxgl_span* span, const uint32_t features)
{
    uint32_t* colour = span->colour;
    float* depth = span->depth;
    const struct sxgl_texture* texture = pipeline->texture;
    float z = span->z;
    int32_t r = span->r, g = span->g, b = span->b, a = span->a;
    int32_t fog = span->fog;
    int32_t value[5] = {0, 0, 0, 0, 0}; /* with SXGL_F_PERSPECTIVE, the segment's */
    int32_t step[5] = {0, 0, 0, 0, 0};
    float q = span->q, sq = span->sq, tq = span->tq;
    int64_t u = 0, v = 0, du = 0, dv = 0;
    const struct sxgl_texture_level* level0 = texture != 0 ? &texture->levels[0] : 0;
    float texture_width = texture != 0 ? (float)level0->width * 65536.0f : 0.0f;
    float texture_height = texture != 0 ? (float)level0->height * 65536.0f : 0.0f;
    /* lambda, when the filter mipmaps: exact at both ends of a segment and
     * interpolated linearly between them, as the texture coordinates are. */
    float lambda = 0.0f;
    float dlambda = 0.0f;
    uint64_t written = 0;
    int x = 0;
    int count = span->count;

    while (x < count) {
        int segment = count - x < SXGL_PERSPECTIVE_STEP ? count - x : SXGL_PERSPECTIVE_STEP;
        int end = x + segment;

        if (features & SXGL_F_PERSPECTIVE) {
            sxgl_perspective_segment(span, x, end == count ? segment - 1 : segment, value, step);
            if (features & SXGL_F_VARY) {
                r = value[0];
                g = value[1];
                b = value[2];
                a = value[3];
            }
            fog = value[4];
        }
        if (features & SXGL_F_TEX) {
            float inverse = sxgl_inverse_q(q);
            float next_q = q + span->dq * (float)segment;
            float next_sq = sq + span->dsq * (float)segment;
            float next_tq = tq + span->dtq * (float)segment;
            float next_inverse = sxgl_inverse_q(next_q);
            float u0 = sq * inverse * texture_width;
            float v0 = tq * inverse * texture_height;
            float u1 = next_sq * next_inverse * texture_width;
            float v1 = next_tq * next_inverse * texture_height;
            u = sxgl_texel_fixed(u0);
            v = sxgl_texel_fixed(v0);
            du = sxgl_texel_fixed((u1 - u0) / (float)segment);
            dv = sxgl_texel_fixed((v1 - v0) / (float)segment);
            if (features & SXGL_F_TEX_EXPLICIT_LOD) {
                lambda = span->lod;
            } else if (features & SXGL_F_TEX_MIPMAP) {
                float width = (float)level0->width;
                float height = (float)level0->height;
                lambda = sxgl_lambda(span, q, sq, tq, width, height);
                dlambda = (sxgl_lambda(span, next_q, next_sq, next_tq, width, height) - lambda) / (float)segment;
            }
            q = next_q;
            sq = next_sq;
            tq = next_tq;
        }

        for (; x < end; ++x) {
            int cr, cg, cb, ca;
            int depth_pass = 1;
            float fragment_depth = (features & SXGL_F_DEPTH_OFFSET) ? sxgl_clamp01(z + span->depth_offset) : z;

            /* A stippled-out fragment is never produced (section 3.5.2). */
            if ((features & SXGL_F_STIPPLE) && ((span->stipple >> ((span->stipple_x + x) & 31)) & 1u) == 0u) {
                goto next;
            }
            if ((features & SXGL_F_COVERAGE) && span->coverage[x] == 0u) {
                goto next;
            }

            if (features & SXGL_F_DEPTH_TEST) {
                if (features & SXGL_F_GENERIC) {
                    depth_pass = sxgl_compare(pipeline->depth_func, fragment_depth, depth[x]);
                } else if (features & SXGL_F_DEPTH_LEQUAL) {
                    depth_pass = fragment_depth <= depth[x];
                } else {
                    depth_pass = fragment_depth < depth[x];
                }
                /* Without stencil, an early depth rejection has no side effects. */
                if (!(features & SXGL_F_STENCIL_TEST) && !depth_pass) {
                    goto next;
                }
            }

            if (features & SXGL_F_VARY) {
                cr = sxgl_clamp_byte(r >> 16);
                cg = sxgl_clamp_byte(g >> 16);
                cb = sxgl_clamp_byte(b >> 16);
                ca = sxgl_clamp_byte(a >> 16);
            } else {
                cr = r >> 16;
                cg = g >> 16;
                cb = b >> 16;
                ca = a >> 16;
            }

            if (features & SXGL_F_TEX) {
                uint32_t texel;
                if (features & SXGL_F_TEX_MIPMAP) {
                    struct sxgl_mip_choice mip = sxgl_choose_mip(texture, pipeline->texture_levels, lambda);
                    const struct sxgl_texture_level* image = &texture->levels[mip.first];
                    int64_t mu = u >> pipeline->level_shift[mip.first][0];
                    int64_t mv = v >> pipeline->level_shift[mip.first][1];
                    texel = mip.linear ? sxgl_sample_linear(texture, image, mu, mv)
                                       : sxgl_sample_nearest(texture, image, mu, mv);
                    if (mip.second >= 0) {
                        uint32_t other;
                        image = &texture->levels[mip.second];
                        mu = u >> pipeline->level_shift[mip.second][0];
                        mv = v >> pipeline->level_shift[mip.second][1];
                        other = mip.linear ? sxgl_sample_linear(texture, image, mu, mv)
                                           : sxgl_sample_nearest(texture, image, mu, mv);
                        texel = sxgl_lerp_texel(texel, other, mip.weight);
                    }
                } else if (features & SXGL_F_TEX_LINEAR) {
                    texel = sxgl_sample_linear(texture, level0, u, v);
                } else {
                    texel = sxgl_sample_nearest(texture, level0, u, v);
                }
                int tr = (int)((texel >> 16) & 0xffu);
                int tg = (int)((texel >> 8) & 0xffu);
                int tb = (int)(texel & 0xffu);
                int ta = (int)(texel >> 24);
                GLenum env = (features & SXGL_F_GENERIC) ? pipeline->texture_env
                    : (features & SXGL_F_TEX_REPLACE) ? GL_REPLACE
                                                      : GL_MODULATE;
                if (env == GL_REPLACE) {
                    if (pipeline->texture_env_rule != SXGL_ENV_KEEP_RGB) {
                        cr = tr;
                        cg = tg;
                        cb = tb;
                    }
                    if (pipeline->texture_env_rule != SXGL_ENV_KEEP_ALPHA) {
                        ca = ta;
                    }
                } else if (env == GL_BLEND) {
                    const int* constant = pipeline->texture_env_colour;
                    if (pipeline->texture_env_rule != SXGL_ENV_KEEP_RGB) {
                        cr = cr + (((constant[0] - cr) * (tr + (tr >> 7))) >> 8);
                        cg = cg + (((constant[1] - cg) * (tg + (tg >> 7))) >> 8);
                        cb = cb + (((constant[2] - cb) * (tb + (tb >> 7))) >> 8);
                    }
                    if (pipeline->texture_env_rule == SXGL_ENV_BLEND_ALPHA) {
                        ca = ca + (((constant[3] - ca) * (ta + (ta >> 7))) >> 8);
                    } else {
                        ca = (ca * (ta + 1)) >> 8;
                    }
                } else if (env == GL_DECAL) {
                    cr = cr + (((tr - cr) * (ta + (ta >> 7))) >> 8);
                    cg = cg + (((tg - cg) * (ta + (ta >> 7))) >> 8);
                    cb = cb + (((tb - cb) * (ta + (ta >> 7))) >> 8);
                } else {
                    cr = (cr * (tr + 1)) >> 8;
                    cg = (cg * (tg + 1)) >> 8;
                    cb = (cb * (tb + 1)) >> 8;
                    ca = (ca * (ta + 1)) >> 8;
                }
            }

            /* After texturing and before the alpha test; fog, the only
             * stage between, leaves alpha alone (section 3.11). */
            if (features & SXGL_F_COVERAGE) {
                ca = (ca * (int)span->coverage[x] + 8) >> 4;
            }

            if (features & SXGL_F_ALPHA_TEST) {
                int pass;
                if (features & SXGL_F_GENERIC) {
                    pass = sxgl_compare(pipeline->alpha_func, (float)ca, (float)pipeline->alpha_reference);
                } else {
                    pass = ca >= pipeline->alpha_threshold;
                }
                if (!pass) {
                    goto next;
                }
            }

            if (features & SXGL_F_STENCIL_TEST) {
                const struct sxgl_stencil_state* stencil = &pipeline->stencil;
                uint8_t* pixel = &span->stencil[x];
                unsigned reference = (unsigned)stencil->reference & stencil->value_mask;
                unsigned stored = *pixel & stencil->value_mask;

                if (!sxgl_compare(stencil->function, (float)reference, (float)stored)) {
                    sxgl_stencil_write(stencil, pixel, stencil->fail);
                    goto next;
                }
                sxgl_stencil_write(stencil, pixel, depth_pass ? stencil->depth_pass : stencil->depth_fail);
                if (!depth_pass) {
                    goto next;
                }
            }

            if (features & SXGL_F_FOG) {
                int32_t f = fog >> 8; /* 0..256 */
                if (f < 0) {
                    f = 0;
                } else if (f > 256) {
                    f = 256;
                }
                cr = (cr * f + pipeline->fog_red * (256 - f)) >> 8;
                cg = (cg * f + pipeline->fog_green * (256 - f)) >> 8;
                cb = (cb * f + pipeline->fog_blue * (256 - f)) >> 8;
            }

            if (features & SXGL_F_LOGIC_OP) {
                uint32_t source = ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | (uint32_t)cb;
                uint32_t rgb = sxgl_logic(pipeline->logic_op, source, colour[x]);
                cr = (int)((rgb >> 16) & 0xffu);
                cg = (int)((rgb >> 8) & 0xffu);
                cb = (int)(rgb & 0xffu);
            } else if (features & SXGL_F_BLEND) {
                uint32_t destination = colour[x];
                int old_r = (int)((destination >> 16) & 0xffu);
                int old_g = (int)((destination >> 8) & 0xffu);
                int old_b = (int)(destination & 0xffu);
                if (features & SXGL_F_GENERIC) {
                    GLenum sf = pipeline->blend_source;
                    GLenum df = pipeline->blend_destination;
                    cr = (cr * sxgl_blend_factor(sf, cr, old_r, ca) + old_r * sxgl_blend_factor(df, cr, old_r, ca)) >> 8;
                    cg = (cg * sxgl_blend_factor(sf, cg, old_g, ca) + old_g * sxgl_blend_factor(df, cg, old_g, ca)) >> 8;
                    cb = (cb * sxgl_blend_factor(sf, cb, old_b, ca) + old_b * sxgl_blend_factor(df, cb, old_b, ca)) >> 8;
                    if (cr > 255) {
                        cr = 255;
                    }
                    if (cg > 255) {
                        cg = 255;
                    }
                    if (cb > 255) {
                        cb = 255;
                    }
                } else if (features & SXGL_F_BLEND_ADD) {
                    cr = cr + old_r > 255 ? 255 : cr + old_r;
                    cg = cg + old_g > 255 ? 255 : cg + old_g;
                    cb = cb + old_b > 255 ? 255 : cb + old_b;
                } else {
                    int weight = ca + (ca >> 7);
                    cr = old_r + (((cr - old_r) * weight) >> 8);
                    cg = old_g + (((cg - old_g) * weight) >> 8);
                    cb = old_b + (((cb - old_b) * weight) >> 8);
                }
            }

            if (!(features & SXGL_F_COLOUR_MASK) || pipeline->rgb_write_mask != 0u) {
                uint32_t rgb = ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | (uint32_t)cb;
                if (features & SXGL_F_COLOUR_MASK) {
                    rgb = (rgb & pipeline->rgb_write_mask) | (colour[x] & (0x00ffffffu & ~pipeline->rgb_write_mask));
                }
                colour[x] = pipeline->alpha_bits | rgb;
                written += 1;
            } else if (features & SXGL_F_DEPTH_WRITE) {
                written += 1;
            }
            if (features & SXGL_F_DEPTH_WRITE) {
                depth[x] = fragment_depth;
            }

        next:
            if (features & (SXGL_F_DEPTH_TEST | SXGL_F_DEPTH_WRITE)) {
                z += span->dz;
            }
            if (features & SXGL_F_VARY) {
                r += (features & SXGL_F_PERSPECTIVE) ? step[0] : span->dr;
                g += (features & SXGL_F_PERSPECTIVE) ? step[1] : span->dg;
                b += (features & SXGL_F_PERSPECTIVE) ? step[2] : span->db;
                a += (features & SXGL_F_PERSPECTIVE) ? step[3] : span->da;
            }
            if (features & SXGL_F_FOG) {
                fog += (features & SXGL_F_PERSPECTIVE) ? step[4] : span->dfog;
            }
            if (features & SXGL_F_TEX) {
                u += du;
                v += dv;
            }
            if (features & SXGL_F_TEX_MIPMAP) {
                lambda += dlambda;
            }
        }
    }
    return written;
}

#define SXGL_SPECIALIZE(name, features)                                                                   \
    static uint64_t name(const struct sxgl_pipeline* pipeline, const struct sxgl_span* span)              \
    {                                                                                                     \
        return sxgl_span_core(pipeline, span, (features));                                                \
    }                                                                                                     \
    static uint64_t name##_perspective(const struct sxgl_pipeline* pipeline, const struct sxgl_span* span) \
    {                                                                                                     \
        return sxgl_span_core(pipeline, span, (features) | SXGL_F_PERSPECTIVE);                           \
    }

#define SXGL_DEPTH (SXGL_F_DEPTH_TEST | SXGL_F_DEPTH_WRITE)
#define SXGL_WORLD (SXGL_DEPTH | SXGL_F_VARY | SXGL_F_TEX | SXGL_F_FOG)
#define SXGL_WORLD_TINTED (SXGL_DEPTH | SXGL_F_TEX | SXGL_F_FOG)

/* The specializations: the combinations the consumers in the tree draw with.
 * Gears is flat and Gouraud over a depth buffer. The forest of the SUN game is
 * textured and fogged, Gouraud-lit or (the needles) one colour per quad, with
 * alpha-tested cut-outs and an additive glow that ignores the fog. Anything
 * else takes the generic routine, correct and slower. */
static uint64_t sxgl_span_flat_depth(const struct sxgl_pipeline* pipeline, const struct sxgl_span* span)
{
    return sxgl_span_core(pipeline, span, SXGL_DEPTH);
}
SXGL_SPECIALIZE(sxgl_span_smooth_depth, SXGL_DEPTH | SXGL_F_VARY)
SXGL_SPECIALIZE(sxgl_span_world_nearest, SXGL_WORLD)
SXGL_SPECIALIZE(sxgl_span_world_linear, SXGL_WORLD | SXGL_F_TEX_LINEAR)
SXGL_SPECIALIZE(sxgl_span_world_cutout, SXGL_WORLD | SXGL_F_ALPHA_TEST)
SXGL_SPECIALIZE(sxgl_span_world_cutout_linear, SXGL_WORLD | SXGL_F_ALPHA_TEST | SXGL_F_TEX_LINEAR)
SXGL_SPECIALIZE(sxgl_span_tinted_nearest, SXGL_WORLD_TINTED)
SXGL_SPECIALIZE(sxgl_span_tinted_linear, SXGL_WORLD_TINTED | SXGL_F_TEX_LINEAR)
SXGL_SPECIALIZE(sxgl_span_tinted_cutout, SXGL_WORLD_TINTED | SXGL_F_ALPHA_TEST)
SXGL_SPECIALIZE(sxgl_span_tinted_cutout_linear, SXGL_WORLD_TINTED | SXGL_F_ALPHA_TEST | SXGL_F_TEX_LINEAR)
SXGL_SPECIALIZE(sxgl_span_glow, SXGL_F_DEPTH_TEST | SXGL_F_VARY | SXGL_F_BLEND | SXGL_F_BLEND_ADD)
SXGL_SPECIALIZE(sxgl_span_smooth, SXGL_F_VARY)

static uint64_t sxgl_span_generic(const struct sxgl_pipeline* pipeline, const struct sxgl_span* span);

struct sxgl_specialization {
    uint32_t features;
    sxgl_span_fn routine;
};

#define SXGL_SPECIALIZED(features, routine) \
    {(features), routine}, {(features) | SXGL_F_PERSPECTIVE, routine##_perspective}

static const struct sxgl_specialization g_sxgl_specializations[] = {
    {SXGL_DEPTH, sxgl_span_flat_depth},
    SXGL_SPECIALIZED(SXGL_DEPTH | SXGL_F_VARY, sxgl_span_smooth_depth),
    SXGL_SPECIALIZED(SXGL_WORLD, sxgl_span_world_nearest),
    SXGL_SPECIALIZED(SXGL_WORLD | SXGL_F_TEX_LINEAR, sxgl_span_world_linear),
    SXGL_SPECIALIZED(SXGL_WORLD | SXGL_F_ALPHA_TEST, sxgl_span_world_cutout),
    SXGL_SPECIALIZED(SXGL_WORLD | SXGL_F_ALPHA_TEST | SXGL_F_TEX_LINEAR, sxgl_span_world_cutout_linear),
    SXGL_SPECIALIZED(SXGL_WORLD_TINTED, sxgl_span_tinted_nearest),
    SXGL_SPECIALIZED(SXGL_WORLD_TINTED | SXGL_F_TEX_LINEAR, sxgl_span_tinted_linear),
    SXGL_SPECIALIZED(SXGL_WORLD_TINTED | SXGL_F_ALPHA_TEST, sxgl_span_tinted_cutout),
    SXGL_SPECIALIZED(SXGL_WORLD_TINTED | SXGL_F_ALPHA_TEST | SXGL_F_TEX_LINEAR, sxgl_span_tinted_cutout_linear),
    SXGL_SPECIALIZED(SXGL_F_DEPTH_TEST | SXGL_F_VARY | SXGL_F_BLEND | SXGL_F_BLEND_ADD, sxgl_span_glow),
    SXGL_SPECIALIZED(SXGL_F_VARY, sxgl_span_smooth),
};

/* The features of the routine being run, for the generic one: it is the only
 * routine that reads them at run time. Set right before each call. */
static uint32_t g_sxgl_generic_features;

static uint64_t sxgl_span_generic(const struct sxgl_pipeline* pipeline, const struct sxgl_span* span)
{
    return sxgl_span_core(pipeline, span, g_sxgl_generic_features | SXGL_F_GENERIC);
}

static sxgl_span_fn sxgl_find_routine(uint32_t features)
{
    size_t index;

    if ((features & SXGL_F_GENERIC) == 0) {
        for (index = 0; index < sizeof(g_sxgl_specializations) / sizeof(g_sxgl_specializations[0]); ++index) {
            if (g_sxgl_specializations[index].features == features) {
                return g_sxgl_specializations[index].routine;
            }
        }
    }
    return sxgl_span_generic;
}

/* Freezes the state the span loop depends on (the PSO). */
static void sxgl_validate(struct sxgl_context* context)
{
    struct sxgl_pipeline* pipeline = &context->pipeline;
    const struct sxgl_texture* texture = sxgl_active_texture(context);
    uint32_t features = 0;
    int generic = 0;
    int vary;
    int linear;
    int channel;

    if (!context->pipeline_dirty) {
        return;
    }
    memset(pipeline, 0, sizeof(*pipeline));
    pipeline->alpha_bits = context->alpha_bits;
    pipeline->rgb_write_mask = sxgl_rgb_write_mask(sxgl_drawn_mask(context));
    if (pipeline->rgb_write_mask != 0x00ffffffu) {
        features |= SXGL_F_COLOUR_MASK;
    }

    if (context->stencil_state.enabled) {
        features |= SXGL_F_STENCIL_TEST;
        pipeline->stencil = context->stencil_state;
    }
    if (context->depth_test) {
        features |= SXGL_F_DEPTH_TEST;
        if (context->depth_mask) {
            features |= SXGL_F_DEPTH_WRITE;
        }
        pipeline->depth_func = context->depth_func;
        if (context->depth_func == GL_LEQUAL) {
            features |= SXGL_F_DEPTH_LEQUAL;
        } else if (context->depth_func != GL_LESS) {
            generic = 1;
        }
    }
    if (texture != 0 && sxgl_texture_levels(texture) > 0) {
        features |= SXGL_F_TEX;
        pipeline->texture = texture;
        pipeline->texture_levels = sxgl_texture_levels(texture);
        if (sxgl_is_mipmap_filter(texture->min_filter)) {
            int level;
            features |= SXGL_F_TEX_MIPMAP;
            generic = 1;
            for (level = 0; level < pipeline->texture_levels; ++level) {
                int shift_s = 0;
                int shift_t = 0;
                while ((texture->levels[level].width << shift_s) < texture->levels[0].width) {
                    shift_s += 1;
                }
                while ((texture->levels[level].height << shift_t) < texture->levels[0].height) {
                    shift_t += 1;
                }
                pipeline->level_shift[level][0] = shift_s;
                pipeline->level_shift[level][1] = shift_t;
            }
        }
        pipeline->texture_env = context->texture_env;
        pipeline->texture_env_rule = sxgl_env_rule(context->texture_env, texture->levels[0].base_format);
        for (channel = 0; channel < 4; ++channel) {
            pipeline->texture_env_colour[channel] = sxgl_to_byte(context->texture_env_colour[channel]);
        }
        if (context->texture_env == GL_REPLACE) {
            features |= SXGL_F_TEX_REPLACE;
        } else if (context->texture_env != GL_MODULATE) {
            generic = 1;
        }
    }
    if (context->alpha_test && context->alpha_func != GL_ALWAYS) {
        int reference = sxgl_to_byte(context->alpha_reference);
        features |= SXGL_F_ALPHA_TEST;
        pipeline->alpha_func = context->alpha_func;
        pipeline->alpha_reference = reference;
        if (context->alpha_func == GL_GEQUAL) {
            pipeline->alpha_threshold = reference;
        } else if (context->alpha_func == GL_GREATER) {
            pipeline->alpha_threshold = reference + 1;
        } else {
            generic = 1;
        }
    }
    if (context->colour_logic_op) {
        /* It replaces blending (section 4.1.7). */
        if (context->logic_op_mode != GL_COPY) {
            features |= SXGL_F_LOGIC_OP;
            pipeline->logic_op = context->logic_op_mode;
            generic = 1;
        }
    } else if (context->blend && !(context->blend_source == GL_ONE && context->blend_destination == GL_ZERO)) {
        features |= SXGL_F_BLEND;
        pipeline->blend_source = context->blend_source;
        pipeline->blend_destination = context->blend_destination;
        if (context->blend_source == GL_ONE && context->blend_destination == GL_ONE) {
            features |= SXGL_F_BLEND_ADD;
        } else if (!(context->blend_source == GL_SRC_ALPHA && context->blend_destination == GL_ONE_MINUS_SRC_ALPHA)) {
            generic = 1;
        }
    }
    if (context->fog) {
        features |= SXGL_F_FOG;
        pipeline->fog_red = sxgl_to_byte(context->fog_colour[0]);
        pipeline->fog_green = sxgl_to_byte(context->fog_colour[1]);
        pipeline->fog_blue = sxgl_to_byte(context->fog_colour[2]);
    }
    if (context->polygon_stipple) {
        features |= SXGL_F_STIPPLE;
        memcpy(pipeline->stipple, context->polygon_stipple_pattern, sizeof(pipeline->stipple));
    }
    if (generic) {
        features |= SXGL_F_GENERIC;
    }
    pipeline->features = features;
    for (vary = 0; vary < 2; ++vary) {
        for (linear = 0; linear < 2; ++linear) {
            uint32_t key = features;
            if (vary) {
                key |= SXGL_F_VARY;
            }
            if (linear && (features & SXGL_F_TEX) != 0) {
                key |= SXGL_F_TEX_LINEAR;
            }
            pipeline->routine[vary][linear][0] = sxgl_find_routine(key);
            pipeline->routine[vary][linear][1] = sxgl_find_routine(key | SXGL_F_PERSPECTIVE);
        }
    }
    context->pipeline_dirty = 0;
}

/* ------------------------------------------------------------------------
 * 3. Setup and rasterization
 * ------------------------------------------------------------------------ */

static int64_t sxgl_floor_div(int64_t numerator, int64_t denominator)
{
    int64_t quotient = numerator / denominator;
    if ((numerator % denominator) != 0 && ((numerator < 0) != (denominator < 0))) {
        quotient -= 1;
    }
    return quotient;
}

static int64_t sxgl_ceil_div(int64_t numerator, int64_t denominator)
{
    return -sxgl_floor_div(-numerator, denominator);
}

struct sxgl_edge {
    int64_t x0;
    int64_t y0;
    int64_t dx;
    int64_t dy;
    int64_t bias; /* 0 on a top or left edge, -1 elsewhere: the fill rule */
};

static void sxgl_edge_init(struct sxgl_edge* edge, int64_t ax, int64_t ay, int64_t bx, int64_t by)
{
    edge->x0 = ax;
    edge->y0 = ay;
    edge->dx = bx - ax;
    edge->dy = by - ay;
    /* With the triangle wound so its area is positive in buffer coordinates
     * (y down), a top edge runs right along a horizontal and a left edge runs
     * up. A pixel centre exactly on an edge belongs to the triangle only when
     * the edge is top or left, so two triangles sharing the edge never both
     * draw it and never both skip it. */
    edge->bias = ((edge->dy == 0 && edge->dx > 0) || edge->dy < 0) ? 0 : -1;
}

/* Narrows [*first, *last] (pixel columns) to where the edge function at the
 * centres of row `centre_y` (subpixels) is inside. */
static void sxgl_edge_span(const struct sxgl_edge* edge, int64_t centre_y, int* first, int* last)
{
    const int64_t half = SXGL_SUBPIXEL_ONE / 2;
    /* E(px) = dx * (cy - y0) - dy * (px * ONE + half - x0) = c + a * px */
    int64_t c = edge->dx * (centre_y - edge->y0) - edge->dy * (half - edge->x0) + edge->bias;
    int64_t a = -edge->dy * SXGL_SUBPIXEL_ONE;

    if (a == 0) {
        if (c < 0) {
            *first = 1;
            *last = 0;
        }
        return;
    }
    if (a > 0) {
        int64_t bound = sxgl_ceil_div(-c, a);
        if (bound > *first) {
            *first = bound > (int64_t)*last + 1 ? *last + 1 : (int)bound;
        }
    } else {
        int64_t bound = sxgl_floor_div(c, -a);
        if (bound < *last) {
            *last = bound < (int64_t)*first - 1 ? *first - 1 : (int)bound;
        }
    }
}

struct sxgl_gradient {
    float value; /* at the reference vertex */
    float dx;
    float dy;
};

static struct sxgl_gradient sxgl_plane(float a0, float a1, float a2, float dx1, float dy1, float dx2, float dy2,
    float inverse_determinant)
{
    struct sxgl_gradient gradient;
    float d1 = a1 - a0;
    float d2 = a2 - a0;

    gradient.value = a0;
    gradient.dx = (d1 * dy2 - d2 * dy1) * inverse_determinant;
    gradient.dy = (d2 * dx1 - d1 * dx2) * inverse_determinant;
    return gradient;
}

static float sxgl_at(const struct sxgl_gradient* gradient, float x, float y)
{
    return gradient->value + gradient->dx * x + gradient->dy * y;
}

static int sxgl_colours_differ(const struct sxgl_window_vertex* a, const struct sxgl_window_vertex* b,
    const struct sxgl_window_vertex* c)
{
    int channel;

    for (channel = 0; channel < 4; ++channel) {
        if (a->colour[channel] != b->colour[channel] || a->colour[channel] != c->colour[channel]) {
            return 1;
        }
    }
    return 0;
}

/* Minification or magnification for a filter that does not mipmap, decided
 * per triangle by comparing the texel area it covers with its pixel area: the
 * specialized routines keep one filter for a whole triangle. A mipmapping
 * filter decides per pixel instead (sxgl_choose_mip). */
static int sxgl_use_linear(const struct sxgl_texture* texture, const struct sxgl_window_vertex* v[3], float pixel_area)
{
    float s[3];
    float t[3];
    float texel_area;
    int index;

    if (texture == 0) {
        return 0;
    }
    if (texture->min_filter == texture->mag_filter) {
        return texture->mag_filter == GL_LINEAR;
    }
    for (index = 0; index < 3; ++index) {
        float inverse = sxgl_inverse_q(v[index]->q);
        s[index] = v[index]->sq * inverse * (float)texture->levels[0].width;
        t[index] = v[index]->tq * inverse * (float)texture->levels[0].height;
    }
    if (texture->dimensions == 1) {
        /* rho is the length of the gradient of s: texels per pixel, squared,
         * against one. */
        float dx = (s[1] - s[0]) * (v[2]->y - v[0]->y) - (s[2] - s[0]) * (v[1]->y - v[0]->y);
        float dy = (s[2] - s[0]) * (v[1]->x - v[0]->x) - (s[1] - s[0]) * (v[2]->x - v[0]->x);
        texel_area = (dx * dx + dy * dy) / (4.0f * pixel_area);
    } else {
        texel_area = fabsf((s[1] - s[0]) * (t[2] - t[0]) - (s[2] - s[0]) * (t[1] - t[0]));
    }
    if (texel_area > pixel_area) {
        return texture->min_filter == GL_LINEAR;
    }
    return texture->mag_filter == GL_LINEAR;
}

static int32_t sxgl_fixed(float value)
{
    return (int32_t)(value * 65536.0f);
}

/* Whether colour or fog needs perspective: whether interpolating it linearly
 * in the window could be off by more than one colour level. Along an edge
 * whose ends' w are in the ratio r that error is at most
 * (sqrt(r) - 1) / (sqrt(r) + 1), which (r - 1) / 4 bounds, of the difference
 * between them. An orthographic view never needs it. */
static int sxgl_needs_perspective(const struct sxgl_window_vertex* v[3], int vary, int fog)
{
    float least = v[0]->inverse_w;
    float most = least;
    float difference = 0.0f;
    int index;
    int channel;

    for (index = 1; index < 3; ++index) {
        least = v[index]->inverse_w < least ? v[index]->inverse_w : least;
        most = v[index]->inverse_w > most ? v[index]->inverse_w : most;
    }
    if (least == most) {
        return 0;
    }
    for (index = 0; index < 3; ++index) {
        const struct sxgl_window_vertex* next = v[(index + 1) % 3];
        for (channel = 0; channel < 4 && vary; ++channel) {
            float d = fabsf(v[index]->colour[channel] - next->colour[channel]);
            difference = d > difference ? d : difference;
        }
        if (fog) {
            float d = fabsf(v[index]->fog - next->fog) * 255.0f;
            difference = d > difference ? d : difference;
        }
    }
    return difference * (most - least) > 4.0f * least;
}

/* A triangle set up for the span routines: its attributes as planes over the
 * window, in pixels from its snapped first vertex. */
struct sxgl_setup {
    float x0, y0;
    struct sxgl_gradient z, q, sq, tq, r, g, b, a, fog, w;
    struct sxgl_gradient over_w[5]; /* colour and fog over w, 16.16, with perspective */
    int32_t flat[4]; /* 16.16: the colour, when it does not vary */
    int vary, linear, perspective;
};

/* `v` is wound with a positive area in buffer coordinates, and X, Y are its
 * snapped vertices. `need_w` sets up 1/w even without perspective. */
static inline __attribute__((always_inline)) void sxgl_setup_triangle(const struct sxgl_context* context,
    const struct sxgl_window_vertex* v[3], const int64_t X[3], const int64_t Y[3], int need_w, struct sxgl_setup* setup)
{
    const struct sxgl_pipeline* pipeline = &context->pipeline;
    float dx1 = (float)(X[1] - X[0]) / (float)SXGL_SUBPIXEL_ONE;
    float dy1 = (float)(Y[1] - Y[0]) / (float)SXGL_SUBPIXEL_ONE;
    float dx2 = (float)(X[2] - X[0]) / (float)SXGL_SUBPIXEL_ONE;
    float dy2 = (float)(Y[2] - Y[0]) / (float)SXGL_SUBPIXEL_ONE;
    float determinant = dx1 * dy2 - dx2 * dy1;
    float inverse_determinant = 1.0f / determinant;
    int index;

    setup->x0 = (float)X[0] / (float)SXGL_SUBPIXEL_ONE;
    setup->y0 = (float)Y[0] / (float)SXGL_SUBPIXEL_ONE;
#define SXGL_PLANE(field) sxgl_plane(v[0]->field, v[1]->field, v[2]->field, dx1, dy1, dx2, dy2, inverse_determinant)
    setup->z = SXGL_PLANE(z);
    setup->q = SXGL_PLANE(q);
    setup->sq = SXGL_PLANE(sq);
    setup->tq = SXGL_PLANE(tq);
    setup->r = SXGL_PLANE(colour[0]);
    setup->g = SXGL_PLANE(colour[1]);
    setup->b = SXGL_PLANE(colour[2]);
    setup->a = SXGL_PLANE(colour[3]);
    setup->fog = SXGL_PLANE(fog);
#undef SXGL_PLANE

    setup->vary = sxgl_colours_differ(v[0], v[1], v[2]);
    setup->perspective = (setup->vary || (pipeline->features & SXGL_F_FOG) != 0) &&
        sxgl_needs_perspective(v, setup->vary, (pipeline->features & SXGL_F_FOG) != 0);
    if (__builtin_expect(setup->perspective || need_w, 0)) {
        setup->w = sxgl_plane(v[0]->inverse_w, v[1]->inverse_w, v[2]->inverse_w, dx1, dy1, dx2, dy2,
            inverse_determinant);
    }
    if (__builtin_expect(setup->perspective, 0)) {
        for (index = 0; index < 5; ++index) {
            float at[3];
            int corner;
            for (corner = 0; corner < 3; ++corner) {
                at[corner] = (index < 4 ? v[corner]->colour[index] : v[corner]->fog) * 65536.0f * v[corner]->inverse_w;
            }
            setup->over_w[index] = sxgl_plane(at[0], at[1], at[2], dx1, dy1, dx2, dy2, inverse_determinant);
        }
    }
    setup->linear = (pipeline->features & SXGL_F_TEX) != 0 && (pipeline->features & SXGL_F_TEX_MIPMAP) == 0 &&
        sxgl_use_linear(pipeline->texture, v, determinant > 0.0f ? determinant * 0.5f : -determinant * 0.5f);
    if (!setup->vary) {
        /* A constant colour is the vertex colour itself, rounded once. */
        struct sxgl_gradient* channels[4] = {&setup->r, &setup->g, &setup->b, &setup->a};
        for (index = 0; index < 4; ++index) {
            channels[index]->dx = channels[index]->dy = 0.0f;
            setup->flat[index] = sxgl_clamp_byte((int32_t)(v[0]->colour[index] + 0.5f)) << 16;
        }
    }
}

/* The span routine's features for a triangle so set up. */
static inline uint32_t sxgl_setup_features(const struct sxgl_context* context, const struct sxgl_setup* setup)
{
    uint32_t features = context->pipeline.features | (setup->vary ? SXGL_F_VARY : 0u) |
        (setup->linear ? SXGL_F_TEX_LINEAR : 0u) | (setup->perspective ? SXGL_F_PERSPECTIVE : 0u);
    if (context->polygon_offset_fill && context->depth_test) {
        features |= SXGL_F_DEPTH_OFFSET;
    }
    return features;
}

/* A span of the triangle from column `first` of buffer row `row`: all but its
 * count. */
static inline __attribute__((always_inline)) void sxgl_setup_span(const struct sxgl_context* context,
    const struct sxgl_setup* setup, int row, int first, float depth_offset, struct sxgl_span* span)
{
    float px = (float)first + 0.5f - setup->x0;
    float py = (float)row + 0.5f - setup->y0;
    int index;

    span->colour = context->colour.pixels + (size_t)row * (context->colour.info.pitch / 4u) + (size_t)first;
    span->depth = context->depth + (size_t)row * (size_t)context->width + (size_t)first;
    span->stencil = context->stencil + (size_t)row * (size_t)context->width + (size_t)first;
    span->z = sxgl_at(&setup->z, px, py);
    span->dz = setup->z.dx;
    span->depth_offset = depth_offset;
    span->q = sxgl_at(&setup->q, px, py);
    span->dq = setup->q.dx;
    span->sq = sxgl_at(&setup->sq, px, py);
    span->dsq = setup->sq.dx;
    span->tq = sxgl_at(&setup->tq, px, py);
    span->dtq = setup->tq.dx;
    span->dq_dy = setup->q.dy;
    span->dsq_dy = setup->sq.dy;
    span->dtq_dy = setup->tq.dy;
    span->stipple = context->pipeline.stipple[(context->height - 1 - row) & 31];
    span->stipple_x = first;
    if (setup->vary) {
        span->r = sxgl_fixed(sxgl_at(&setup->r, px, py));
        span->g = sxgl_fixed(sxgl_at(&setup->g, px, py));
        span->b = sxgl_fixed(sxgl_at(&setup->b, px, py));
        span->a = sxgl_fixed(sxgl_at(&setup->a, px, py));
    } else {
        span->r = setup->flat[0];
        span->g = setup->flat[1];
        span->b = setup->flat[2];
        span->a = setup->flat[3];
    }
    span->dr = sxgl_fixed(setup->r.dx);
    span->dg = sxgl_fixed(setup->g.dx);
    span->db = sxgl_fixed(setup->b.dx);
    span->da = sxgl_fixed(setup->a.dx);
    span->fog = sxgl_fixed(sxgl_at(&setup->fog, px, py));
    span->dfog = sxgl_fixed(setup->fog.dx);
    if (setup->perspective) {
        span->w = sxgl_at(&setup->w, px, py);
        span->dw = setup->w.dx;
        for (index = 0; index < 5; ++index) {
            span->over_w[index] = sxgl_at(&setup->over_w[index], px, py);
            span->dover_w[index] = setup->over_w[index].dx;
        }
    }
}

static void sxgl_raster_triangle(struct sxgl_context* context, const struct sxgl_window_vertex* v0,
    const struct sxgl_window_vertex* v1, const struct sxgl_window_vertex* v2, float depth_offset)
{
    const struct sxgl_window_vertex* v[3];
    int64_t X[3];
    int64_t Y[3];
    int64_t area;
    struct sxgl_edge edges[3];
    int region_x0, region_y0, region_x1, region_y1;
    int row_first;
    int row_last;
    int row;
    struct sxgl_setup setup;
    const struct sxgl_pipeline* pipeline = &context->pipeline;
    sxgl_span_fn routine;
    uint32_t routine_features;
    int index;
    int touched_x0 = context->width;
    int touched_x1 = 0;
    int touched_y0 = context->height;
    int touched_y1 = 0;

    v[0] = v0;
    v[1] = v1;
    v[2] = v2;
    for (index = 0; index < 3; ++index) {
        if (!(fabsf(v[index]->x) < SXGL_MAX_WINDOW_COORD) || !(fabsf(v[index]->y) < SXGL_MAX_WINDOW_COORD)) {
            return;
        }
        X[index] = (int64_t)lrintf(v[index]->x * (float)SXGL_SUBPIXEL_ONE);
        Y[index] = (int64_t)lrintf(v[index]->y * (float)SXGL_SUBPIXEL_ONE);
    }
    area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    if (area == 0) {
        return;
    }
    if (area < 0) {
        const struct sxgl_window_vertex* swap_vertex = v[1];
        int64_t swap_x = X[1];
        int64_t swap_y = Y[1];
        v[1] = v[2];
        X[1] = X[2];
        Y[1] = Y[2];
        v[2] = swap_vertex;
        X[2] = swap_x;
        Y[2] = swap_y;
    }
    sxgl_edge_init(&edges[0], X[0], Y[0], X[1], Y[1]);
    sxgl_edge_init(&edges[1], X[1], Y[1], X[2], Y[2]);
    sxgl_edge_init(&edges[2], X[2], Y[2], X[0], Y[0]);

    sxgl_write_region(context, &region_x0, &region_y0, &region_x1, &region_y1);
    {
        int64_t min_y = Y[0] < Y[1] ? (Y[0] < Y[2] ? Y[0] : Y[2]) : (Y[1] < Y[2] ? Y[1] : Y[2]);
        int64_t max_y = Y[0] > Y[1] ? (Y[0] > Y[2] ? Y[0] : Y[2]) : (Y[1] > Y[2] ? Y[1] : Y[2]);
        int64_t first = sxgl_ceil_div(min_y - SXGL_SUBPIXEL_ONE / 2, SXGL_SUBPIXEL_ONE);
        int64_t last = sxgl_floor_div(max_y - SXGL_SUBPIXEL_ONE / 2, SXGL_SUBPIXEL_ONE);
        row_first = first < region_y0 ? region_y0 : (int)first;
        row_last = last > region_y1 - 1 ? region_y1 - 1 : (int)last;
    }
    if (row_first > row_last || region_x0 >= region_x1) {
        return;
    }

    sxgl_setup_triangle(context, v, X, Y, 0, &setup);
    routine = pipeline->routine[setup.vary][setup.linear][setup.perspective];
    routine_features = sxgl_setup_features(context, &setup);
    if (context->polygon_offset_fill && context->depth_test) {
        routine = sxgl_span_generic;
    }
    g_sxgl_generic_features = routine_features & ~SXGL_F_GENERIC;

    context->stats.triangles_rasterized += 1;

    for (row = row_first; row <= row_last; ++row) {
        int64_t centre_y = (int64_t)row * SXGL_SUBPIXEL_ONE + SXGL_SUBPIXEL_ONE / 2;
        int first = region_x0;
        int last = region_x1 - 1;
        struct sxgl_span span;

        sxgl_edge_span(&edges[0], centre_y, &first, &last);
        sxgl_edge_span(&edges[1], centre_y, &first, &last);
        sxgl_edge_span(&edges[2], centre_y, &first, &last);
        if (first > last) {
            continue;
        }

        sxgl_setup_span(context, &setup, row, first, depth_offset, &span);
        span.count = last - first + 1;

        context->stats.fragments_written += routine(pipeline, &span);

        if (first < touched_x0) {
            touched_x0 = first;
        }
        if (last + 1 > touched_x1) {
            touched_x1 = last + 1;
        }
        if (row < touched_y0) {
            touched_y0 = row;
        }
        touched_y1 = row + 1;
    }
    (void)routine_features;
    if (pipeline->rgb_write_mask != 0u) {
        sxgl_damage(context, touched_x0, touched_y0, touched_x1, touched_y1);
    }
}

/* ------------------------------------------------------------------------
 * 2. Clipping and the viewport
 * ------------------------------------------------------------------------ */

/* The planes that cut now, as bits. */
static unsigned sxgl_active_planes(const struct sxgl_context* context)
{
    unsigned active = (1u << SXGL_FRUSTUM_PLANES) - 1u;
    int plane;

    for (plane = 0; plane < SXGL_MAX_CLIP_PLANES; ++plane) {
        if (context->clip_plane_enabled[plane]) {
            active |= 1u << (SXGL_FRUSTUM_PLANES + plane);
        }
    }
    return active;
}

static inline float sxgl_frustum_distance(const struct sxgl_vertex* vertex, int plane)
{
    const float* c = vertex->clip;
    switch (plane) {
    case 0:
        return c[3] + c[0];
    case 1:
        return c[3] - c[0];
    case 2:
        return c[3] + c[1];
    case 3:
        return c[3] - c[1];
    case 4:
        return c[3] + c[2];
    default:
        return c[3] - c[2];
    }
}

static float sxgl_plane_distance(const struct sxgl_context* context, const struct sxgl_vertex* vertex, int plane)
{
    const float* p;
    const float* e = vertex->eye;

    if (plane < SXGL_FRUSTUM_PLANES) {
        return sxgl_frustum_distance(vertex, plane);
    }
    p = context->clip_planes[plane - SXGL_FRUSTUM_PLANES];
    return p[0] * e[0] + p[1] * e[1] + p[2] * e[2] + p[3] * e[3];
}

static void sxgl_lerp_vertex(struct sxgl_vertex* out, const struct sxgl_vertex* a, const struct sxgl_vertex* b, float t)
{
    int index;

    for (index = 0; index < 4; ++index) {
        out->clip[index] = a->clip[index] + (b->clip[index] - a->clip[index]) * t;
        out->eye[index] = a->eye[index] + (b->eye[index] - a->eye[index]) * t;
        out->colour[index] = a->colour[index] + (b->colour[index] - a->colour[index]) * t;
        out->tex[index] = a->tex[index] + (b->tex[index] - a->tex[index]) * t;
    }
    out->fog = a->fog + (b->fog - a->fog) * t;
}

/* Sutherland-Hodgman against one plane. The intersection is always computed
 * from the inside vertex towards the outside one, so an edge shared by two
 * triangles is cut at exactly the same point in both. */
static int sxgl_clip_plane(const struct sxgl_context* context, const struct sxgl_vertex* in, int count,
    struct sxgl_vertex* out, int plane)
{
    int produced = 0;
    int index;

    for (index = 0; index < count; ++index) {
        const struct sxgl_vertex* current = &in[index];
        const struct sxgl_vertex* next = &in[(index + 1) % count];
        float current_distance = sxgl_plane_distance(context, current, plane);
        float next_distance = sxgl_plane_distance(context, next, plane);

        if (current_distance >= 0.0f) {
            out[produced++] = *current;
        }
        if ((current_distance >= 0.0f) != (next_distance >= 0.0f)) {
            /* Leaving, the new vertex starts an edge along the plane, which
             * is no boundary of the polygon; entering, it starts what is
             * left of the edge it cuts. */
            if (current_distance >= 0.0f) {
                sxgl_lerp_vertex(&out[produced], current, next, current_distance / (current_distance - next_distance));
                out[produced].edge = 0;
            } else {
                sxgl_lerp_vertex(&out[produced], next, current, next_distance / (next_distance - current_distance));
                out[produced].edge = current->edge;
            }
            produced += 1;
        }
    }
    return produced;
}

static void sxgl_to_window(const struct sxgl_context* context, const struct sxgl_vertex* in,
    struct sxgl_window_vertex* out, int y_down)
{
    float inverse_w = 1.0f / in->clip[3];
    float ndc_x = in->clip[0] * inverse_w;
    float ndc_y = in->clip[1] * inverse_w;
    float ndc_z = in->clip[2] * inverse_w;
    float window_y = (float)context->viewport_y + (ndc_y + 1.0f) * 0.5f * (float)context->viewport_height;
    int index;

    out->x = (float)context->viewport_x + (ndc_x + 1.0f) * 0.5f * (float)context->viewport_width;
    /* Triangles use buffer coordinates; point and line coverage uses GL's origin. */
    out->y = y_down ? (float)context->height - window_y : window_y;
    out->z = context->depth_near + (ndc_z + 1.0f) * 0.5f * (context->depth_far - context->depth_near);
    out->inverse_w = inverse_w;
    out->q = in->tex[3] * inverse_w;
    out->sq = in->tex[0] * inverse_w;
    out->tq = sxgl_t_over_w(context, in->tex[1] * inverse_w, out->q);
    for (index = 0; index < 4; ++index) {
        out->colour[index] = sxgl_clamp01(in->colour[index]) * 255.0f;
    }
    out->fog = in->fog;
}

static void sxgl_gpu_state(struct sxgl_context* context, struct sxgl_gpu_state* state)
{
    int index;

    memset(state, 0, sizeof(*state));
    state->viewport[0] = context->viewport_x;
    state->viewport[1] = context->viewport_y;
    state->viewport[2] = context->viewport_width;
    state->viewport[3] = context->viewport_height;
    state->depth_range[0] = context->depth_near;
    state->depth_range[1] = context->depth_far;
    state->scissor_test = context->scissor_test;
    if (context->scissor_test) {
        state->scissor[0] = context->scissor_x;
        state->scissor[1] = context->scissor_y;
        state->scissor[2] = context->scissor_width;
        state->scissor[3] = context->scissor_height;
    }
    state->depth_test = context->depth_test;
    state->depth_func = context->depth_func;
    state->depth_mask = context->depth_mask;
    if (context->stencil_state.enabled) {
        state->stencil = context->stencil_state;
    }
    state->cull_face = context->cull_face;
    state->cull_mode = context->cull_mode;
    state->front_face = context->front_face;
    state->alpha_test = context->alpha_test;
    state->alpha_func = context->alpha_func;
    state->alpha_reference = context->alpha_reference;
    state->blend = context->blend;
    state->blend_source = context->blend_source;
    state->blend_destination = context->blend_destination;
    state->colour_mask = sxgl_drawn_mask(context) & SXGL_COLOR_MASK_RGB;
    if (context->colour_logic_op) {
        state->logic_op = context->logic_op_mode;
    }
    state->fog = context->fog;
    if (context->fog) {
        memcpy(state->fog_colour, context->fog_colour, sizeof(state->fog_colour));
    }
    {
        struct sxgl_texture* texture = sxgl_active_texture(context);
        int levels = sxgl_texture_levels(texture);
        if (levels > 0) {
            state->texture = &texture->gpu;
            for (index = 0; index < levels; ++index) {
                state->texels[index] = texture->levels[index].origin;
                state->texel_pitch[index] = texture->levels[index].pitch;
            }
            state->texture_levels = levels;
            state->texture_width = texture->levels[0].width;
            state->texture_height = texture->levels[0].height;
            state->texture_generation = texture->generation;
            state->texture_env = context->texture_env;
            state->texture_env_rule = sxgl_env_rule(context->texture_env, texture->levels[0].base_format);
            if (context->texture_env == GL_BLEND) {
                memcpy(state->texture_env_colour, context->texture_env_colour, sizeof(state->texture_env_colour));
            }
            state->min_filter = texture->min_filter;
            state->mag_filter = texture->mag_filter;
            state->wrap_s = texture->wrap_s;
            state->wrap_t = texture->wrap_t;
            state->texture_border = texture->levels[0].border;
            if (texture->wrap_s == GL_CLAMP || texture->wrap_t == GL_CLAMP) {
                /* The ring holds the border colour as this format keeps it. */
                uint32_t texel = texture->levels[0].origin[-texture->levels[0].pitch - 1];
                state->border_colour[0] = (float)((texel >> 16) & 0xffu) / 255.0f;
                state->border_colour[1] = (float)((texel >> 8) & 0xffu) / 255.0f;
                state->border_colour[2] = (float)(texel & 0xffu) / 255.0f;
                state->border_colour[3] = (float)(texel >> 24) / 255.0f;
            }
        }
    }

}

/* Sends a triangle to VirGL, where frustum clipping and culling take place. */
static int sxgl_gpu_draw(struct sxgl_context* context, const struct sxgl_vertex* a, const struct sxgl_vertex* b,
    const struct sxgl_vertex* c)
{
    struct sxgl_gpu_state state;
    struct sxgl_gpu_vertex vertices[3];
    const struct sxgl_vertex* source[3] = {a, b, c};
    int x0, y0, x1, y1;
    int index;

    sxgl_gpu_state(context, &state);
    /* Only application polygons get fill offset. Point and line quads and
     * scissored clears build their own rasterizer state with offset off. */
    if (context->polygon_stipple) {
        state.stipple = 1;
        memcpy(state.stipple_pattern, context->polygon_stipple_pattern, sizeof(state.stipple_pattern));
    }
    if (context->polygon_offset_fill) {
        state.polygon_offset_fill = 1;
        state.polygon_offset_factor = context->polygon_offset_factor;
        state.polygon_offset_units = context->polygon_offset_units;
    }
    for (index = 0; index < 3; ++index) {
        memcpy(vertices[index].clip, source[index]->clip, sizeof(vertices[index].clip));
        memcpy(vertices[index].colour, source[index]->colour, sizeof(vertices[index].colour));
        vertices[index].tex[0] = source[index]->tex[0];
        vertices[index].tex[1] = sxgl_t_over_w(context, source[index]->tex[1], source[index]->tex[3]);
        vertices[index].q = source[index]->tex[3];
        if (state.texture != 0 && vertices[index].q != 1.0f) {
            state.projective = 1;
        }
        vertices[index].fog = source[index]->fog;
        vertices[index].lod = 0.0f;
    }
    if (sxgl_gpu_triangle(context->gpu, &state, &vertices[0], &vertices[1], &vertices[2]) != 0) {
        return -1;
    }
    context->stats.triangles_rasterized += 1;
    if (state.colour_mask == 0u) {
        return 0;
    }

    sxgl_write_region(context, &x0, &y0, &x1, &y1);
    {
        int left = context->viewport_x;
        int right = context->viewport_x + context->viewport_width;
        int top = context->height - (context->viewport_y + context->viewport_height);
        int bottom = context->height - context->viewport_y;
        x0 = left > x0 ? left : x0;
        x1 = right < x1 ? right : x1;
        y0 = top > y0 ? top : y0;
        y1 = bottom < y1 ? bottom : y1;
    }
    sxgl_damage(context, x0, y0, x1, y1);
    return 0;
}

/* Whether the triangle shows its back face, in GL's terms: front faces are
 * the ones wound as glFrontFace says once in the window, which with a
 * viewport of positive size is the orientation of the clip-space
 * determinant. A degenerate triangle counts as front. */
static float sxgl_clip_determinant(const struct sxgl_vertex* a, const struct sxgl_vertex* b,
    const struct sxgl_vertex* c)
{
    const float* p = a->clip;
    const float* q = b->clip;
    const float* r = c->clip;
    return p[0] * (q[1] * r[3] - r[1] * q[3]) - q[0] * (p[1] * r[3] - r[1] * p[3]) +
        r[0] * (p[1] * q[3] - q[1] * p[3]);
}

static int sxgl_shows_back(const struct sxgl_context* context, const struct sxgl_vertex* a,
    const struct sxgl_vertex* b, const struct sxgl_vertex* c)
{
    float determinant = sxgl_clip_determinant(a, b, c);
    int counter_clockwise = determinant > 0.0f;

    if (determinant == 0.0f) {
        return 0;
    }
    return counter_clockwise != (context->front_face == GL_CCW);
}

/* A clipped triangle can become a fan. Use its largest fan triangle to
 * compute one slope before subpixel snapping, so every piece gets the same
 * offset even when another piece has a nearly collinear edge. */
static float sxgl_polygon_depth_offset(const struct sxgl_context* context,
    const struct sxgl_window_vertex* window, int count)
{
    double largest_area = 0.0;
    double slope = 0.0;
    int i;

    if (context->polygon_offset_factor != 0.0f) {
        for (i = 1; i + 1 < count; ++i) {
            double dx1 = (double)window[i].x - window[0].x;
            double dy1 = (double)window[i].y - window[0].y;
            double dx2 = (double)window[i + 1].x - window[0].x;
            double dy2 = (double)window[i + 1].y - window[0].y;
            double area = fabs(dx1 * dy2 - dx2 * dy1);
            if (area > largest_area) {
                double dz1 = (double)window[i].z - window[0].z;
                double dz2 = (double)window[i + 1].z - window[0].z;
                double dx = fabs(dz1 * dy2 - dz2 * dy1);
                double dy = fabs(dx1 * dz2 - dx2 * dz1);
                largest_area = area;
                slope = (dx > dy ? dx : dy) / area;
            }
        }
    }
    /* GL 1.1 §3.5.5 permits max(|dz/dx|, |dz/dy|). One binary32 epsilon
     * bounds depth buffer spacing over the whole window range. */
    return (float)(slope * context->polygon_offset_factor + 0x1p-23 * context->polygon_offset_units);
}

static void sxgl_draw_triangle(struct sxgl_context* context, const struct sxgl_vertex* a, const struct sxgl_vertex* b,
    const struct sxgl_vertex* c, const struct sxgl_vertex* provoking)
{
    struct sxgl_vertex buffers[2][SXGL_CLIP_MAX_VERTICES];
    struct sxgl_window_vertex window[SXGL_CLIP_MAX_VERTICES];
    int count = 3;
    int current = 0;
    int plane;
    int index;
    unsigned active = sxgl_active_planes(context);
    unsigned outside_all = active;
    unsigned outside_any = 0;
    float area = 0.0f;
    float depth_offset = 0.0f;
    int front;

    context->stats.triangles_submitted += 1;
    buffers[0][0] = *a;
    buffers[0][1] = *b;
    buffers[0][2] = *c;
    /* Two-sided lighting lit every vertex for both faces; the triangle takes
     * the colours of the face it shows. The facing is the sign of the
     * determinant of the clip-space x, y and w (homogeneous rasterization):
     * it is the facing of the visible part even before clipping, and both
     * backends need it here, before the GPU sees the triangle. */
    if (context->lighting && context->light_model_two_side && sxgl_shows_back(context, a, b, c)) {
        for (index = 0; index < 3; ++index) {
            memcpy(buffers[0][index].colour, buffers[0][index].back_colour, sizeof(buffers[0][index].colour));
        }
        if (context->shade_model == GL_FLAT && provoking != 0) {
            for (index = 0; index < 3; ++index) {
                memcpy(buffers[0][index].colour, provoking->back_colour, sizeof(provoking->back_colour));
            }
        }
    } else if (context->shade_model == GL_FLAT && provoking != 0) {
        for (index = 0; index < 3; ++index) {
            memcpy(buffers[0][index].colour, provoking->colour, sizeof(provoking->colour));
        }
    }

    for (index = 0; index < 3; ++index) {
        unsigned outside = 0;
        for (plane = 0; plane < SXGL_FRUSTUM_PLANES && context->gpu == 0; ++plane) {
            if (sxgl_frustum_distance(&buffers[0][index], plane) < 0.0f) {
                outside |= 1u << plane;
            }
        }
        for (plane = SXGL_FRUSTUM_PLANES; active >> plane != 0; ++plane) {
            if ((active & (1u << plane)) != 0 &&
                sxgl_plane_distance(context, &buffers[0][index], plane) < 0.0f) {
                outside |= 1u << plane;
            }
        }
        outside_all &= outside;
        outside_any |= outside;
    }
    if (outside_all != 0) {
        return;
    }
    /* The program's planes first, for both backends: the GPU then takes what
     * is left and clips it to the frustum itself. */
    for (plane = SXGL_FRUSTUM_PLANES; plane < SXGL_PLANES && count >= 3; ++plane) {
        if ((outside_any & (1u << plane)) == 0) {
            continue;
        }
        count = sxgl_clip_plane(context, buffers[current], count, buffers[current ^ 1], plane);
        current ^= 1;
    }
    if (context->gpu != 0 && count >= 3) {
        for (index = 1; index + 1 < count; ++index) {
            if (sxgl_gpu_draw(context, &buffers[current][0], &buffers[current][index],
                    &buffers[current][index + 1]) != 0) {
                break;
            }
        }
        if (index + 1 >= count) {
            return;
        }
        sxgl_gpu_lost(context);
        /* The frustum was not tested for the GPU. */
        outside_any = (1u << SXGL_FRUSTUM_PLANES) - 1u;
    }
    for (plane = 0; plane < SXGL_FRUSTUM_PLANES && count >= 3; ++plane) {
        if ((outside_any & (1u << plane)) == 0) {
            continue;
        }
        count = sxgl_clip_plane(context, buffers[current], count, buffers[current ^ 1], plane);
        current ^= 1;
    }
    if (count < 3) {
        return;
    }

    for (index = 0; index < count; ++index) {
        sxgl_to_window(context, &buffers[current][index], &window[index], 1);
    }
    /* Facing from the window-space area of the whole clipped polygon, in GL's
     * y-up orientation: positive is counter-clockwise. */
    for (index = 0; index < count; ++index) {
        const struct sxgl_window_vertex* p = &window[index];
        const struct sxgl_window_vertex* n = &window[(index + 1) % count];
        area += p->x * (-n->y) - n->x * (-p->y);
    }
    if (area == 0.0f) {
        return;
    }
    front = (area > 0.0f) == (context->front_face == GL_CCW);
    if (context->cull_face) {
        if (context->cull_mode == GL_FRONT_AND_BACK) {
            return;
        }
        if ((context->cull_mode == GL_BACK && !front) || (context->cull_mode == GL_FRONT && front)) {
            return;
        }
    }

    if (context->polygon_offset_fill && context->depth_test) {
        depth_offset = sxgl_polygon_depth_offset(context, window, count);
    }
    sxgl_validate(context);
    for (index = 1; index + 1 < count; ++index) {
        sxgl_raster_triangle(context, &window[0], &window[index], &window[index + 1], depth_offset);
    }
}

/* Points and lines share coverage rules across backends. Software writes
 * spans, while VirGL rasterizes pixel-aligned quads using the same fragment
 * state as triangles. Host GL profiles need not support legacy line stipple. */
struct sxgl_primitive_target {
    int x0, y0, x1, y1; /* write region, in GL window coordinates */
    struct sxgl_gpu_state gpu_state;
};

static void sxgl_primitive_target(struct sxgl_context* context, struct sxgl_primitive_target* target)
{
    int top, bottom;

    sxgl_write_region(context, &target->x0, &top, &target->x1, &bottom);
    target->y0 = context->height - bottom;
    target->y1 = context->height - top;
    if (context->gpu != 0) {
        sxgl_gpu_state(context, &target->gpu_state);
        /* Coverage can extend past the original viewport. We already clipped
         * the primitive and its write region, so draw in the bitmap viewport. */
        target->gpu_state.viewport[0] = 0;
        target->gpu_state.viewport[1] = 0;
        target->gpu_state.viewport[2] = context->width;
        target->gpu_state.viewport[3] = context->height;
        target->gpu_state.depth_range[0] = 0.0f;
        target->gpu_state.depth_range[1] = 1.0f;
        target->gpu_state.scissor_test = 0;
        target->gpu_state.cull_face = 0;
        target->gpu_state.explicit_lod = 1;
    }
    sxgl_validate(context);
}

/* One pixel-aligned quad of a point or line for VirGL, GL window columns
 * x0..x1 and rows y0..y1, with one set of attributes. */
static int sxgl_primitive_quad(struct sxgl_context* context, const struct sxgl_primitive_target* target,
    const struct sxgl_window_vertex* v, float lod, float z, int x0, int y0, int x1, int y1, float coverage)
{
    const struct sxgl_texture* texture = context->pipeline.texture;
    struct sxgl_gpu_vertex corners[4];
    int corner, channel;

    memset(corners, 0, sizeof(corners));
    for (corner = 0; corner < 4; ++corner) {
        corners[corner].clip[0] = 2.0f * (float)((corner & 1) ? x1 : x0) / (float)context->width - 1.0f;
        corners[corner].clip[1] = 2.0f * (float)((corner & 2) ? y1 : y0) / (float)context->height - 1.0f;
        corners[corner].clip[2] = z * 2.0f - 1.0f;
        corners[corner].clip[3] = 1.0f;
        for (channel = 0; channel < 4; ++channel) {
            corners[corner].colour[channel] = v->colour[channel] / 255.0f;
        }
        corners[corner].tex[0] = v->sq * sxgl_inverse_q(v->q);
        corners[corner].tex[1] = v->tq * sxgl_inverse_q(v->q);
        corners[corner].fog = v->fog;
        /* VirGL's sampler switches filters at lambda = 0. For the GL
         * filters that switch at 0.5, send magnification explicitly. */
        corners[corner].lod = lod <= 0.0f ||
                (texture != 0 && texture->mag_filter == GL_LINEAR && lod <= 0.5f &&
                    (texture->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                     texture->min_filter == GL_NEAREST_MIPMAP_LINEAR))
            ? -1.0f : lod;
        corners[corner].coverage = coverage;
    }
    if (sxgl_gpu_triangle(context->gpu, &target->gpu_state, &corners[0], &corners[1], &corners[3]) != 0 ||
        sxgl_gpu_triangle(context->gpu, &target->gpu_state, &corners[0], &corners[3], &corners[2]) != 0) {
        return -1;
    }
    return 0;
}

/* Fragments with one set of attributes over a rectangle of GL window pixels,
 * clipped to the write region. `coverage`, when not NULL, holds each pixel's
 * coverage in sixteenths, `width` to a row and the bottom row first, and the
 * target's GPU state has coverage on. */
static void sxgl_primitive_rect(struct sxgl_context* context, const struct sxgl_primitive_target* target,
    const struct sxgl_window_vertex* v, float lod, int x, int y, int width, int height, const uint8_t* coverage)
{
    int x0 = x < target->x0 ? target->x0 : x;
    int x1 = x + width > target->x1 ? target->x1 : x + width;
    int y0 = y < target->y0 ? target->y0 : y;
    int y1 = y + height > target->y1 ? target->y1 : y + height;
    int top = context->height - y1;
    int bottom = context->height - y0;
    struct sxgl_span span = {0};
    /* Points, lines and pixels are not stippled as polygons are. */
    uint32_t features = context->pipeline.features & ~SXGL_F_STIPPLE;
    const struct sxgl_texture* texture = context->pipeline.texture;
    float z = sxgl_clamp01(v->z + context->edge_depth_offset);
    int row;

    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    if (context->gpu != 0) {
        int failed = 0;
        if (coverage == 0) {
            failed = sxgl_primitive_quad(context, target, v, lod, z, x0, y0, x1, y1, 1.0f);
        }
        /* A quad for each run of pixels with the same coverage. */
        for (row = y0; coverage != 0 && row < y1 && !failed; ++row) {
            const uint8_t* line = coverage + (size_t)(row - y) * (size_t)width + (size_t)(x0 - x);
            int first = 0;
            while (first < x1 - x0 && !failed) {
                int end = first + 1;
                while (end < x1 - x0 && line[end] == line[first]) {
                    ++end;
                }
                if (line[first] != 0u) {
                    failed = sxgl_primitive_quad(context, target, v, lod, z, x0 + first, row, x0 + end, row + 1,
                        (float)line[first] / 16.0f);
                }
                first = end;
            }
        }
        if (!failed) {
            if (target->gpu_state.colour_mask != 0u) {
                sxgl_damage(context, x0, top, x1, bottom);
            }
            return;
        }
        sxgl_gpu_lost(context);
    }

    if (texture != 0) {
        if (features & SXGL_F_TEX_MIPMAP) {
            features |= SXGL_F_TEX_EXPLICIT_LOD;
        } else if ((lod > 0.0f ? texture->min_filter : texture->mag_filter) == GL_LINEAR) {
            features |= SXGL_F_TEX_LINEAR;
        }
    }
    span.count = x1 - x0;
    span.z = z;
    span.q = v->q;
    span.sq = v->sq;
    span.tq = v->tq;
    span.r = (int32_t)(v->colour[0] + 0.5f) << 16;
    span.g = (int32_t)(v->colour[1] + 0.5f) << 16;
    span.b = (int32_t)(v->colour[2] + 0.5f) << 16;
    span.a = (int32_t)(v->colour[3] + 0.5f) << 16;
    span.fog = sxgl_fixed(v->fog);
    span.lod = lod;
    if (coverage != 0) {
        features |= SXGL_F_COVERAGE;
    }
    for (row = top; row < bottom; ++row) {
        span.colour = context->colour.pixels + (size_t)row * (context->colour.info.pitch / 4u) + (size_t)x0;
        span.depth = context->depth + (size_t)row * (size_t)context->width + (size_t)x0;
        span.stencil = context->stencil + (size_t)row * (size_t)context->width + (size_t)x0;
        if (coverage != 0) {
            /* Buffer row `row` is GL row height - 1 - row. */
            span.coverage = coverage + (size_t)(context->height - 1 - row - y) * (size_t)width + (size_t)(x0 - x);
        }
        context->stats.fragments_written += sxgl_span_core(&context->pipeline, &span, features | SXGL_F_GENERIC);
    }
    if (context->pipeline.rgb_write_mask != 0u) {
        sxgl_damage(context, x0, top, x1, bottom);
    }
}

static int sxgl_primitive_window(const struct sxgl_context* context, const struct sxgl_vertex* vertex,
    struct sxgl_window_vertex* window)
{
    if (!(vertex->clip[3] > 0.0f)) {
        return 0;
    }
    sxgl_to_window(context, vertex, window, 0);
    return fabsf(window->x) < SXGL_MAX_WINDOW_COORD && fabsf(window->y) < SXGL_MAX_WINDOW_COORD;
}

static int sxgl_primitive_width(float width)
{
    if (width >= SXGL_MAX_POINT_LINE_WIDTH) {
        return SXGL_MAX_POINT_LINE_WIDTH;
    }
    return width < 0.5f ? 1 : (int)floorf(width + 0.5f);
}

/* Antialiasing (sections 3.3.2, 3.4.2 and 3.5.6): a fragment's coverage is
 * how many of 16 samples, on a 4x4 grid in its pixel, the primitive's region
 * holds. The CPU works it out for both backends, so they agree on every
 * pixel; it multiplies the fragment's alpha. */
static const float k_sxgl_sample_offsets[4] = {0.125f, 0.375f, 0.625f, 0.875f};

/* The samples of the pixel whose corner is (x, y) that are inside every
 * half-plane a x + b y + c >= 0 of a convex region. */
static int sxgl_convex_coverage(const float (*planes)[3], int count, float x, float y)
{
    int partial = 0;
    int inside = 0;
    int index, i, j;

    /* Samples lie within 3/8 of the centre on each axis. */
    for (index = 0; index < count; ++index) {
        const float* p = planes[index];
        float centre = p[0] * (x + 0.5f) + p[1] * (y + 0.5f) + p[2];
        float reach = 0.375f * (fabsf(p[0]) + fabsf(p[1]));
        if (centre < -reach) {
            return 0;
        }
        if (centre < reach) {
            partial = 1;
        }
    }
    if (!partial) {
        return 16;
    }
    for (j = 0; j < 4; ++j) {
        for (i = 0; i < 4; ++i) {
            float sx = x + k_sxgl_sample_offsets[i];
            float sy = y + k_sxgl_sample_offsets[j];
            for (index = 0; index < count; ++index) {
                const float* p = planes[index];
                if (p[0] * sx + p[1] * sy + p[2] < 0.0f) {
                    break;
                }
            }
            inside += index == count;
        }
    }
    return inside;
}

/* The columns a convex polygon reaches in the band of rows y..y+1: 0 when it
 * misses the band. */
static int sxgl_convex_band(const float (*points)[2], int count, float y, float* left, float* right)
{
    float lo = 0.0f, hi = 0.0f;
    int found = 0;
    int index, side;

    for (index = 0; index < count; ++index) {
        const float* a = points[index];
        const float* b = points[(index + 1) % count];
        if (a[1] >= y && a[1] <= y + 1.0f) {
            lo = found && lo < a[0] ? lo : a[0];
            hi = found && hi > a[0] ? hi : a[0];
            found = 1;
        }
        for (side = 0; side < 2; ++side) {
            float line = y + (float)side;
            if ((a[1] < line && b[1] > line) || (a[1] > line && b[1] < line)) {
                float x = a[0] + (line - a[1]) * (b[0] - a[0]) / (b[1] - a[1]);
                lo = found && lo < x ? lo : x;
                hi = found && hi > x ? hi : x;
                found = 1;
            }
        }
    }
    *left = lo;
    *right = hi;
    return found;
}

static float sxgl_smooth_width(float width)
{
    return width < 1.0f ? 1.0f : (width > (float)SXGL_MAX_POINT_LINE_WIDTH ? (float)SXGL_MAX_POINT_LINE_WIDTH : width);
}

/* A smooth point is a disc of the point size, unrounded, about the vertex. */
static void sxgl_draw_smooth_point(struct sxgl_context* context, const struct sxgl_window_vertex* window)
{
    uint8_t coverage[(SXGL_MAX_POINT_LINE_WIDTH + 2) * (SXGL_MAX_POINT_LINE_WIDTH + 2)];
    struct sxgl_primitive_target target;
    float radius = sxgl_smooth_width(context->point_size) * 0.5f;
    int x0 = (int)floorf(window->x - radius);
    int y0 = (int)floorf(window->y - radius);
    int width = (int)ceilf(window->x + radius) - x0;
    int height = (int)ceilf(window->y + radius) - y0;
    int row, column, i, j;

    for (row = 0; row < height; ++row) {
        for (column = 0; column < width; ++column) {
            int inside = 0;
            for (j = 0; j < 4; ++j) {
                for (i = 0; i < 4; ++i) {
                    float dx = (float)(x0 + column) + k_sxgl_sample_offsets[i] - window->x;
                    float dy = (float)(y0 + row) + k_sxgl_sample_offsets[j] - window->y;
                    inside += dx * dx + dy * dy <= radius * radius;
                }
            }
            coverage[row * width + column] = (uint8_t)inside;
        }
    }
    sxgl_primitive_target(context, &target);
    target.gpu_state.coverage = 1;
    sxgl_primitive_rect(context, &target, window, 0.0f, x0, y0, width, height, coverage);
}

static void sxgl_draw_point(struct sxgl_context* context, const struct sxgl_vertex* vertex)
{
    struct sxgl_window_vertex window;
    struct sxgl_primitive_target target;
    int width = sxgl_primitive_width(context->point_size);
    float round_offset = (width & 1) ? 0.0f : 0.5f;
    unsigned active = sxgl_active_planes(context);
    int plane;

    for (plane = 0; active >> plane != 0; ++plane) {
        if ((active & (1u << plane)) != 0 && sxgl_plane_distance(context, vertex, plane) < 0.0f) {
            return;
        }
    }
    if (!sxgl_primitive_window(context, vertex, &window)) {
        return;
    }
    if (context->render_mode != GL_RENDER) {
        sxgl_feedback_point(context, vertex);
        return;
    }
    if (context->point_smooth) {
        sxgl_draw_smooth_point(context, &window);
        return;
    }
    sxgl_primitive_target(context, &target);
    sxgl_primitive_rect(context, &target, &window, 0.0f, (int)floorf(window.x + round_offset) - width / 2,
        (int)floorf(window.y + round_offset) - width / 2, width, width, 0);
}

/* A pixel's open diamond is a square in (major + minor, major - minor).
 * Intersect the segment with both slabs and omit a diamond containing its
 * final endpoint. Endpoints are perturbed before this test (GL 1.1 §3.4.1). */
static int sxgl_exits_diamond(double major, double minor, double dm, double dn)
{
    double enter = 0.0;
    double exit = 2.0;
    double start[2] = {major + minor, major - minor};
    double delta[2] = {dm + dn, dm - dn};
    int axis;

    for (axis = 0; axis < 2; ++axis) {
        double first, last;
        if (delta[axis] == 0.0) {
            if (start[axis] <= -0.5 || start[axis] >= 0.5) {
                return 0;
            }
            continue;
        }
        first = (-0.5 - start[axis]) / delta[axis];
        last = (0.5 - start[axis]) / delta[axis];
        if (first > last) {
            double swap = first;
            first = last;
            last = swap;
        }
        if (first > enter) {
            enter = first;
        }
        if (last < exit) {
            exit = last;
        }
    }
    return enter < exit && exit <= 1.0;
}

/* A line's fragment attributes at t along p..q, and its level of detail. */
static void sxgl_line_sample(const struct sxgl_window_vertex* p, const struct sxgl_window_vertex* q, float t,
    const struct sxgl_texture* texture, float length_squared, struct sxgl_window_vertex* sample, float* lod)
{
    int channel;

    sample->z = p->z + (q->z - p->z) * t;
    sample->q = p->q + (q->q - p->q) * t;
    sample->sq = p->sq + (q->sq - p->sq) * t;
    sample->tq = p->tq + (q->tq - p->tq) * t;
    /* Colour and fog with perspective, like a triangle's. */
    {
        float w = p->inverse_w + (q->inverse_w - p->inverse_w) * t;
        t = w > 0.0f ? sxgl_clamp01(t * q->inverse_w / w) : t;
    }
    sample->fog = p->fog + (q->fog - p->fog) * t;
    for (channel = 0; channel < 4; ++channel) {
        sample->colour[channel] = p->colour[channel] + (q->colour[channel] - p->colour[channel]) * t;
    }
    *lod = 0.0f;
    if (texture != 0) {
        float inverse_squared = 1.0f / (sample->q * sample->q);
        float du = (q->sq * p->q - p->sq * q->q) * inverse_squared * texture->levels[0].width;
        float dv = (q->tq * p->q - p->tq * q->q) * inverse_squared * texture->levels[0].height;
        float rho_squared = (du * du + dv * dv) / length_squared;
        *lod = sxgl_lambda_of(rho_squared);
    }
}

/* A smooth line is the rectangle of the line width, unrounded, along the
 * segment, with no caps. Its fragments take the attributes where their centre
 * projects on the segment. The stipple counts unit lengths along it. */
static void sxgl_draw_smooth_line(struct sxgl_context* context, const struct sxgl_window_vertex* p,
    const struct sxgl_window_vertex* q)
{
    struct sxgl_primitive_target target;
    const struct sxgl_texture* texture;
    float dx = q->x - p->x;
    float dy = q->y - p->y;
    float length_squared = dx * dx + dy * dy;
    float length = sqrtf(length_squared);
    float ux = dx / length;
    float uy = dy / length;
    float half = sxgl_smooth_width(context->line_width) * 0.5f;
    float across = -uy * p->x + ux * p->y;
    float planes[4][3] = {
        {ux, uy, -(ux * p->x + uy * p->y)},
        {-ux, -uy, ux * q->x + uy * q->y},
        {-uy, ux, half - across},
        {uy, -ux, half + across},
    };
    float corners[4][2] = {
        {p->x - uy * half, p->y + ux * half},
        {q->x - uy * half, q->y + ux * half},
        {q->x + uy * half, q->y - ux * half},
        {p->x + uy * half, p->y - ux * half},
    };
    unsigned phase = context->line_stipple_phase;
    unsigned repeat = (unsigned)context->line_stipple_repeat;
    float low = corners[0][1], high = corners[0][1];
    int row, last_row, index;

    for (index = 1; index < 4; ++index) {
        low = corners[index][1] < low ? corners[index][1] : low;
        high = corners[index][1] > high ? corners[index][1] : high;
    }
    sxgl_primitive_target(context, &target);
    target.gpu_state.coverage = 1;
    texture = context->pipeline.texture;
    row = (int)floorf(low);
    last_row = (int)ceilf(high) - 1;
    row = row < target.y0 ? target.y0 : row;
    last_row = last_row > target.y1 - 1 ? target.y1 - 1 : last_row;
    for (; row <= last_row; ++row) {
        float left, right;
        int x, last;
        if (!sxgl_convex_band((const float (*)[2])corners, 4, (float)row, &left, &right)) {
            continue;
        }
        x = (int)floorf(left);
        last = (int)ceilf(right) - 1;
        x = x < target.x0 ? target.x0 : x;
        last = last > target.x1 - 1 ? target.x1 - 1 : last;
        for (; x <= last; ++x) {
            struct sxgl_window_vertex sample;
            float along, lod;
            uint8_t covered = (uint8_t)sxgl_convex_coverage((const float (*)[3])planes, 4, (float)x, (float)row);
            if (covered == 0u) {
                continue;
            }
            along = ((float)x + 0.5f - p->x) * ux + ((float)row + 0.5f - p->y) * uy;
            if (context->line_stipple) {
                unsigned count = phase + (unsigned)(along > 0.0f ? along : 0.0f);
                if ((context->line_stipple_pattern & (1u << ((count / repeat) & 15u))) == 0) {
                    continue;
                }
            }
            sxgl_line_sample(p, q, sxgl_clamp01(along / length), texture, length_squared, &sample, &lod);
            sxgl_primitive_rect(context, &target, &sample, lod, x, row, 1, 1, &covered);
        }
    }
    if (context->line_stipple) {
        context->line_stipple_phase = (phase + (unsigned)ceilf(length)) % (16u * repeat);
    }
}

static void sxgl_draw_line(struct sxgl_context* context, const struct sxgl_vertex* a, const struct sxgl_vertex* b)
{
    struct sxgl_vertex clipped[2] = {*a, *b};
    struct sxgl_window_vertex p, q;
    struct sxgl_primitive_target target;
    const struct sxgl_texture* texture;
    float dx, dy, length_squared;
    double major, minor, dm, dn;
    int column, last, step, x_major, plane;
    int width = sxgl_primitive_width(context->line_width);
    unsigned active = sxgl_active_planes(context);

    if (context->shade_model == GL_FLAT) {
        memcpy(clipped[0].colour, b->colour, sizeof(b->colour));
    }
    if (context->primitive == GL_LINES) {
        context->line_stipple_phase = 0;
    }
    for (plane = 0; active >> plane != 0; ++plane) {
        float d0, d1;
        if ((active & (1u << plane)) == 0) {
            continue;
        }
        d0 = sxgl_plane_distance(context, &clipped[0], plane);
        d1 = sxgl_plane_distance(context, &clipped[1], plane);
        if (d0 < 0.0f && d1 < 0.0f) {
            return;
        }
        if (d0 < 0.0f) {
            sxgl_lerp_vertex(&clipped[0], &clipped[1], &clipped[0], d1 / (d1 - d0));
        } else if (d1 < 0.0f) {
            sxgl_lerp_vertex(&clipped[1], &clipped[0], &clipped[1], d0 / (d0 - d1));
        }
    }
    if (!sxgl_primitive_window(context, &clipped[0], &p) || !sxgl_primitive_window(context, &clipped[1], &q)) {
        return;
    }
    if (context->render_mode != GL_RENDER) {
        sxgl_feedback_line(context, &clipped[0], &clipped[1]);
        return;
    }
    dx = q.x - p.x;
    dy = q.y - p.y;
    length_squared = dx * dx + dy * dy;
    if (length_squared == 0.0f) {
        return;
    }
    if (context->line_smooth) {
        sxgl_draw_smooth_line(context, &p, &q);
        return;
    }
    x_major = fabsf(dx) >= fabsf(dy);
    dm = x_major ? dx : dy;
    dn = x_major ? dy : dx;
    /* Subtract (epsilon, epsilon squared) in GL window coordinates. */
    major = (x_major ? p.x : p.y) - (x_major ? 1e-5 : 1e-10);
    minor = (x_major ? p.y : p.x) - (x_major ? 1e-10 : 1e-5) - (width - 1) * 0.5;
    step = dm > 0.0 ? 1 : -1;
    column = (int)floor(major);
    last = (int)floor(major + dm);
    sxgl_primitive_target(context, &target);
    texture = context->pipeline.texture;

    for (; column != last + step; column += step) {
        double offset = column + 0.5 - major;
        double along = offset / dm;
        int row = (int)floor(minor + dn * sxgl_clamp01((float)along));
        int candidate;

        for (candidate = row - 1; candidate <= row + 1; ++candidate) {
            struct sxgl_window_vertex sample;
            float t, lod = 0.0f;
            int x, y;

            if (!sxgl_exits_diamond(-offset, minor - (candidate + 0.5), dm, dn)) {
                continue;
            }
            if (context->line_stipple) {
                unsigned repeat = (unsigned)context->line_stipple_repeat;
                unsigned bit = context->line_stipple_phase / repeat;
                if (++context->line_stipple_phase == 16u * repeat) {
                    context->line_stipple_phase = 0;
                }
                if ((context->line_stipple_pattern & (1u << bit)) == 0) {
                    break;
                }
            }
            x = x_major ? column : candidate;
            y = x_major ? candidate : column;
            /* A wide line replicates the center band's attributes across its
             * width. Project that band's center onto the original segment. */
            t = sxgl_clamp01(((x + (x_major ? 0.5f : width * 0.5f) - p.x) * dx +
                (y + (x_major ? width * 0.5f : 0.5f) - p.y) * dy) / length_squared);
            sxgl_line_sample(&p, &q, t, texture, length_squared, &sample, &lod);
            sxgl_primitive_rect(context, &target, &sample, lod, x, y, x_major ? 1 : width, x_major ? width : 1, 0);
            break;
        }
    }
}

/* A corner of a smooth polygon's quad for VirGL, at buffer position (x, y),
 * in the projective plane of the triangle it belongs to, so the GPU
 * interpolates what the triangle would have. */
static void sxgl_setup_corner(const struct sxgl_context* context, const struct sxgl_setup* setup, float x, float y,
    float depth_offset, float coverage, struct sxgl_gpu_vertex* out)
{
    float px = x - setup->x0;
    float py = y - setup->y0;
    float inverse_w = sxgl_at(&setup->w, px, py);
    const struct sxgl_gradient* colour[4] = {&setup->r, &setup->g, &setup->b, &setup->a};
    float w, z;
    int channel;

    /* Past the polygon by under a pixel, 1/w stays positive but for a
     * frustum's worth of perspective. */
    if (!(inverse_w > 1e-20f)) {
        inverse_w = 1e-20f;
    }
    w = 1.0f / inverse_w;
    z = sxgl_clamp01(sxgl_at(&setup->z, px, py) + depth_offset);
    memset(out, 0, sizeof(*out));
    out->clip[0] = (2.0f * x / (float)context->width - 1.0f) * w;
    out->clip[1] = (1.0f - 2.0f * y / (float)context->height) * w;
    out->clip[2] = (2.0f * z - 1.0f) * w;
    out->clip[3] = w;
    for (channel = 0; channel < 4; ++channel) {
        float value = setup->perspective ? sxgl_at(&setup->over_w[channel], px, py) / 65536.0f * w
            : setup->vary             ? sxgl_at(colour[channel], px, py)
                                      : (float)setup->flat[channel] / 65536.0f;
        out->colour[channel] = sxgl_clamp01(value / 255.0f);
    }
    out->fog = setup->perspective ? sxgl_at(&setup->over_w[4], px, py) / 65536.0f * w : sxgl_at(&setup->fog, px, py);
    out->tex[0] = sxgl_at(&setup->sq, px, py) * w;
    out->tex[1] = sxgl_at(&setup->tq, px, py) * w;
    out->q = sxgl_at(&setup->q, px, py) * w;
    out->coverage = coverage;
}

/* GL_POLYGON_SMOOTH (section 3.5.6): each pixel the polygon touches gets its
 * coverage of the pixel. A pixel belongs to one triangle of the fan, the one
 * whose wedge about the first vertex holds its centre, and takes that
 * triangle's attributes, extrapolated where the centre is outside; so a
 * pixel is drawn once and an inner edge of the fan shows no seam. Software
 * writes spans with a coverage mask, VirGL a quad for each run of one
 * coverage. `window` is the clipped polygon in buffer coordinates. */
static void sxgl_raster_smooth_polygon(struct sxgl_context* context, const struct sxgl_window_vertex* window,
    int count, float depth_offset)
{
    struct sxgl_primitive_target target;
    const struct sxgl_window_vertex** order;
    float (*planes)[3];
    float (*points)[2];
    struct sxgl_setup* setups;
    int* valid;
    uint8_t* coverage;
    int* owner;
    unsigned char* memory;
    size_t bytes;
    double area = 0.0;
    float low, high;
    int top, bottom, row, last_row, index, triangles = 0;
    int touched_x0 = context->width, touched_x1 = 0, touched_y0 = context->height, touched_y1 = 0;
    const struct sxgl_pipeline* pipeline = &context->pipeline;

    for (index = 0; index < count; ++index) {
        const struct sxgl_window_vertex* p = &window[index];
        const struct sxgl_window_vertex* n = &window[(index + 1) % count];
        if (!(fabsf(p->x) < SXGL_MAX_WINDOW_COORD) || !(fabsf(p->y) < SXGL_MAX_WINDOW_COORD)) {
            return;
        }
        area += (double)p->x * n->y - (double)n->x * p->y;
    }
    if (area == 0.0) {
        return;
    }
    bytes = (size_t)count * (sizeof(*order) + sizeof(*planes) + sizeof(*points) + sizeof(*setups) + sizeof(*valid)) +
        (size_t)context->width * (sizeof(*coverage) + sizeof(*owner));
    memory = (unsigned char*)malloc(bytes);
    if (memory == 0) {
        sxgl_raise(context, GL_OUT_OF_MEMORY, "glEnd", "the smooth polygon's coverage");
        return;
    }
    /* The pointers first, for their alignment. */
    order = (const struct sxgl_window_vertex**)memory;
    setups = (struct sxgl_setup*)(order + count);
    planes = (float (*)[3])(setups + count);
    points = (float (*)[2])(planes + count);
    valid = (int*)(points + count);
    owner = valid + count;
    coverage = (uint8_t*)(owner + context->width);

    /* Wound with a positive area in buffer coordinates, as the spans need. */
    for (index = 0; index < count; ++index) {
        order[index] = &window[area > 0.0 ? index : (count - index) % count];
        points[index][0] = order[index]->x;
        points[index][1] = order[index]->y;
    }
    for (index = 0; index < count; ++index) {
        const float* a = points[index];
        const float* b = points[(index + 1) % count];
        float dx = b[0] - a[0];
        float dy = b[1] - a[1];
        planes[index][0] = -dy;
        planes[index][1] = dx;
        planes[index][2] = dy * a[0] - dx * a[1];
    }
    sxgl_primitive_target(context, &target);
    target.gpu_state.explicit_lod = 0;
    target.gpu_state.coverage = 1;
    if (context->polygon_stipple) {
        target.gpu_state.stipple = 1;
        memcpy(target.gpu_state.stipple_pattern, context->polygon_stipple_pattern,
            sizeof(target.gpu_state.stipple_pattern));
    }
    for (index = 0; index < count && target.gpu_state.texture != 0; ++index) {
        if (window[index].q != window[index].inverse_w) {
            target.gpu_state.projective = 1;
        }
    }
    /* Triangle i of the fan is (0, i, i + 1). */
    for (index = 1; index + 1 < count; ++index) {
        const struct sxgl_window_vertex* v[3] = {order[0], order[index], order[index + 1]};
        int64_t X[3], Y[3];
        int corner;
        for (corner = 0; corner < 3; ++corner) {
            X[corner] = (int64_t)lrintf(v[corner]->x * (float)SXGL_SUBPIXEL_ONE);
            Y[corner] = (int64_t)lrintf(v[corner]->y * (float)SXGL_SUBPIXEL_ONE);
        }
        valid[index] = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]) > 0;
        if (valid[index]) {
            sxgl_setup_triangle(context, v, X, Y, 1, &setups[index]);
            triangles += 1;
        }
    }
    context->stats.triangles_rasterized += (uint64_t)triangles;

    top = context->height - target.y1;
    bottom = context->height - target.y0;
    low = high = points[0][1];
    for (index = 1; index < count; ++index) {
        low = points[index][1] < low ? points[index][1] : low;
        high = points[index][1] > high ? points[index][1] : high;
    }
    row = (int)floorf(low);
    last_row = (int)ceilf(high) - 1;
    row = row < top ? top : row;
    last_row = last_row > bottom - 1 ? bottom - 1 : last_row;
    for (; triangles > 0 && row <= last_row; ++row) {
        float left, right;
        int first, last, x, run;
        if (!sxgl_convex_band((const float (*)[2])points, count, (float)row, &left, &right)) {
            continue;
        }
        first = (int)floorf(left);
        last = (int)ceilf(right) - 1;
        first = first < target.x0 ? target.x0 : first;
        last = last > target.x1 - 1 ? target.x1 - 1 : last;
        if (first > last) {
            continue;
        }
        for (x = first; x <= last; ++x) {
            float cx = (float)x + 0.5f - points[0][0];
            float cy = (float)row + 0.5f - points[0][1];
            int chosen = -1;
            int i;
            coverage[x - first] = (uint8_t)sxgl_convex_coverage((const float (*)[3])planes, count, (float)x, (float)row);
            /* The first triangle whose far inner edge has the centre on its
             * side or on it; the last takes the rest. */
            for (i = 1; i + 1 < count; ++i) {
                if (valid[i]) {
                    chosen = i;
                }
                if (chosen >= 0 && (i + 2 == count ||
                                       (points[i + 1][0] - points[0][0]) * cy - (points[i + 1][1] - points[0][1]) * cx <=
                                           0.0f)) {
                    break;
                }
            }
            owner[x - first] = chosen;
        }
        for (run = 0; run <= last - first;) {
            const struct sxgl_setup* setup = &setups[owner[run]];
            int end = run + 1;
            while (end <= last - first && owner[end] == owner[run]) {
                ++end;
            }
            if (context->gpu != 0) {
                int start = run;
                int failed = 0;
                while (start < end && !failed) {
                    int stop = start + 1;
                    struct sxgl_gpu_vertex corners[4];
                    int corner;
                    while (stop < end && coverage[stop] == coverage[start]) {
                        ++stop;
                    }
                    if (coverage[start] != 0u) {
                        for (corner = 0; corner < 4; ++corner) {
                            sxgl_setup_corner(context, setup, (float)(first + ((corner & 1) ? stop : start)),
                                (float)(row + ((corner & 2) ? 1 : 0)), depth_offset, (float)coverage[start] / 16.0f,
                                &corners[corner]);
                        }
                        failed = sxgl_gpu_triangle(context->gpu, &target.gpu_state, &corners[0], &corners[1],
                                     &corners[3]) != 0 ||
                            sxgl_gpu_triangle(context->gpu, &target.gpu_state, &corners[0], &corners[3],
                                &corners[2]) != 0;
                    }
                    start = stop;
                }
                if (failed) {
                    sxgl_gpu_lost(context);
                }
            }
            if (context->gpu == 0) {
                struct sxgl_span span;
                sxgl_setup_span(context, setup, row, first + run, depth_offset, &span);
                span.count = end - run;
                span.coverage = coverage + run;
                g_sxgl_generic_features = (sxgl_setup_features(context, setup) | SXGL_F_COVERAGE) & ~SXGL_F_GENERIC;
                context->stats.fragments_written += sxgl_span_generic(pipeline, &span);
            }
            run = end;
        }
        touched_x0 = first < touched_x0 ? first : touched_x0;
        touched_x1 = last + 1 > touched_x1 ? last + 1 : touched_x1;
        touched_y0 = row < touched_y0 ? row : touched_y0;
        touched_y1 = row + 1;
    }
    if (touched_x0 < touched_x1 && (context->gpu != 0 ? target.gpu_state.colour_mask != 0u
                                                       : pipeline->rgb_write_mask != 0u)) {
        sxgl_damage(context, touched_x0, touched_y0, touched_x1, touched_y1);
    }
    free(memory);
}

/* A polygon whose faces are not both filled (section 3.5.4), or a smooth one:
 * clipped whole, then filled, or its boundary drawn as lines or its boundary
 * vertices as points. The edge flags say which edges are boundary; clipping keeps them
 * (sxgl_clip_plane). The facing and the colours are the polygon's, as
 * sxgl_draw_triangle takes them for a triangle. */
static void sxgl_draw_polygon(struct sxgl_context* context, const struct sxgl_vertex* in, int count,
    const struct sxgl_vertex* provoking)
{
    struct sxgl_vertex stack_vertices[2][SXGL_CLIP_MAX_VERTICES];
    struct sxgl_window_vertex stack_window[SXGL_CLIP_MAX_VERTICES];
    struct sxgl_vertex* buffers[2] = {stack_vertices[0], stack_vertices[1]};
    struct sxgl_window_vertex* window = stack_window;
    struct sxgl_vertex* allocation = 0;
    unsigned active = sxgl_active_planes(context);
    int capacity = count + SXGL_PLANES;
    int current = 0;
    int plane, index, front;
    float determinant = 0.0f;
    float area = 0.0f;
    GLenum mode;

    if (count < 3) {
        return;
    }
    if (capacity > SXGL_CLIP_MAX_VERTICES) {
        size_t bytes = (size_t)capacity * (2u * sizeof(struct sxgl_vertex) + sizeof(struct sxgl_window_vertex));
        allocation = (struct sxgl_vertex*)malloc(bytes);
        if (allocation == 0) {
            sxgl_raise(context, GL_OUT_OF_MEMORY, "glEnd", "the polygon's vertices");
            return;
        }
        buffers[0] = allocation;
        buffers[1] = allocation + capacity;
        window = (struct sxgl_window_vertex*)(allocation + 2 * capacity);
    }
    context->stats.triangles_submitted += (uint64_t)(count - 2);
    memcpy(buffers[0], in, (size_t)count * sizeof(*in));
    for (index = 1; index + 1 < count; ++index) {
        determinant += sxgl_clip_determinant(&in[0], &in[index], &in[index + 1]);
    }
    if (context->lighting && context->light_model_two_side && determinant != 0.0f &&
        (determinant > 0.0f) != (context->front_face == GL_CCW)) {
        for (index = 0; index < count; ++index) {
            memcpy(buffers[0][index].colour,
                context->shade_model == GL_FLAT ? provoking->back_colour : buffers[0][index].back_colour,
                sizeof(provoking->colour));
        }
    } else if (context->shade_model == GL_FLAT) {
        for (index = 0; index < count; ++index) {
            memcpy(buffers[0][index].colour, provoking->colour, sizeof(provoking->colour));
        }
    }
    for (plane = 0; active >> plane != 0 && count >= 3; ++plane) {
        if ((active & (1u << plane)) != 0) {
            count = sxgl_clip_plane(context, buffers[current], count, buffers[current ^ 1], plane);
            current ^= 1;
        }
    }
    for (index = 0; index < count; ++index) {
        sxgl_to_window(context, &buffers[current][index], &window[index], 1);
    }
    for (index = 0; index < count; ++index) {
        const struct sxgl_window_vertex* p = &window[index];
        const struct sxgl_window_vertex* n = &window[(index + 1) % count];
        area += p->x * (-n->y) - n->x * (-p->y);
    }
    front = (area > 0.0f) == (context->front_face == GL_CCW);
    if (count < 3 || area == 0.0f ||
        (context->cull_face && (context->cull_mode == GL_FRONT_AND_BACK ||
                                   (context->cull_mode == GL_BACK && !front) ||
                                   (context->cull_mode == GL_FRONT && front)))) {
        free(allocation);
        return;
    }
    mode = context->polygon_mode[front ? 0 : 1];
    if (mode == GL_FILL && context->render_mode != GL_RENDER) {
        sxgl_feedback_polygon(context, buffers[current], count);
        free(allocation);
        return;
    }
    if (mode == GL_FILL && context->polygon_smooth) {
        sxgl_raster_smooth_polygon(context, window, count,
            context->polygon_offset_fill && context->depth_test ? sxgl_polygon_depth_offset(context, window, count)
                                                                : 0.0f);
        free(allocation);
        return;
    }
    if (mode == GL_FILL) {
        float depth_offset = 0.0f;
        if (context->gpu != 0) {
            for (index = 1; index + 1 < count; ++index) {
                if (sxgl_gpu_draw(context, &buffers[current][0], &buffers[current][index],
                        &buffers[current][index + 1]) != 0) {
                    break;
                }
            }
            if (index + 1 >= count) {
                free(allocation);
                return;
            }
            sxgl_gpu_lost(context);
        }
        if (context->polygon_offset_fill && context->depth_test) {
            depth_offset = sxgl_polygon_depth_offset(context, window, count);
        }
        sxgl_validate(context);
        for (index = 1; index + 1 < count; ++index) {
            sxgl_raster_triangle(context, &window[0], &window[index], &window[index + 1], depth_offset);
        }
        free(allocation);
        return;
    }
    if ((mode == GL_LINE ? context->polygon_offset_line : context->polygon_offset_point) && context->depth_test) {
        context->edge_depth_offset = sxgl_polygon_depth_offset(context, window, count);
    }
    /* The boundary is one line loop: the stipple runs on round it. */
    context->line_stipple_phase = 0;
    context->feedback_reset = 1;
    for (index = 0; index < count; ++index) {
        const struct sxgl_vertex* vertex = &buffers[current][index];
        if (!vertex->edge) {
            continue;
        }
        if (mode == GL_LINE) {
            sxgl_draw_line(context, vertex, &buffers[current][(index + 1) % count]);
        } else {
            sxgl_draw_point(context, vertex);
        }
    }
    context->edge_depth_offset = 0.0f;
    free(allocation);
}

/* A triangle of a strip or fan, or a quad of a strip, as a polygon: all its
 * edges are boundary (section 2.6.2: edge flags are for independent
 * triangles, quads and polygons). */
static void sxgl_draw_bounded(struct sxgl_context* context, const struct sxgl_vertex* a, const struct sxgl_vertex* b,
    const struct sxgl_vertex* c, const struct sxgl_vertex* d, const struct sxgl_vertex* provoking)
{
    struct sxgl_vertex polygon[4];
    int count = d != 0 ? 4 : 3;
    int index;

    polygon[0] = *a;
    polygon[1] = *b;
    polygon[2] = *c;
    if (d != 0) {
        polygon[3] = *d;
    }
    for (index = 0; index < count; ++index) {
        polygon[index].edge = 1;
    }
    sxgl_draw_polygon(context, polygon, count, provoking);
}

/* Keeps a vertex of a GL_POLYGON drawn as points or lines; 0 when out of
 * memory, which glEnd reports. */
static int sxgl_hold_polygon_vertex(struct sxgl_context* context, const struct sxgl_vertex* vertex)
{
    if (context->polygon_count == context->polygon_capacity) {
        int capacity = context->polygon_capacity == 0 ? 16 : context->polygon_capacity * 2;
        struct sxgl_vertex* grown = capacity <= INT_MAX / 2 && (size_t)capacity <= PTRDIFF_MAX / sizeof(*grown)
            ? (struct sxgl_vertex*)malloc((size_t)capacity * sizeof(*grown))
            : 0;
        if (grown == 0) {
            return 0;
        }
        if (context->polygon_vertices != 0) {
            memcpy(grown, context->polygon_vertices, (size_t)context->polygon_count * sizeof(*grown));
            free(context->polygon_vertices);
        }
        context->polygon_vertices = grown;
        context->polygon_capacity = capacity;
    }
    context->polygon_vertices[context->polygon_count++] = *vertex;
    return 1;
}

/* ------------------------------------------------------------------------
 * 1. Vertices
 * ------------------------------------------------------------------------ */

/* OpenGL 1.1's lighting equation (section 2.13.1) for one face: its
 * material, and the normal as that face sees it. The result is clamped to
 * [0, 1], as GL clamps a lit colour. */
static void sxgl_light_face(const struct sxgl_context* context, const struct sxgl_material* material,
    const float normal[3], const float eye[4], float out[4])
{
    float viewer[3] = {0.0f, 0.0f, 1.0f};
    float length;
    int index;
    int light_index;

    if (context->light_model_local_viewer) {
        float w = eye[3] != 0.0f ? eye[3] : 1.0f;
        viewer[0] = -eye[0] / w;
        viewer[1] = -eye[1] / w;
        viewer[2] = -eye[2] / w;
        length = sqrtf(viewer[0] * viewer[0] + viewer[1] * viewer[1] + viewer[2] * viewer[2]);
        if (length > 1e-12f) {
            viewer[0] /= length;
            viewer[1] /= length;
            viewer[2] /= length;
        }
    }

    for (index = 0; index < 3; ++index) {
        out[index] = material->emission[index] + material->ambient[index] * context->light_model_ambient[index];
    }

    for (light_index = 0; light_index < SXGL_MAX_LIGHTS; ++light_index) {
        const struct sxgl_light* light = &context->lights[light_index];
        float direction[3];
        float attenuation = 1.0f;
        float spot = 1.0f;
        float n_dot_l;
        float specular = 0.0f;

        if (!light->enabled) {
            continue;
        }
        if (light->position[3] == 0.0f) {
            direction[0] = light->position[0];
            direction[1] = light->position[1];
            direction[2] = light->position[2];
            length = sqrtf(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]);
        } else {
            float w = eye[3] != 0.0f ? eye[3] : 1.0f;
            float distance;
            direction[0] = light->position[0] / light->position[3] - eye[0] / w;
            direction[1] = light->position[1] / light->position[3] - eye[1] / w;
            direction[2] = light->position[2] / light->position[3] - eye[2] / w;
            distance = sqrtf(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]);
            length = distance;
            attenuation = light->attenuation[0] + light->attenuation[1] * distance +
                light->attenuation[2] * distance * distance;
            attenuation = attenuation > 0.0f ? 1.0f / attenuation : 1.0f;
        }
        if (length > 1e-12f) {
            direction[0] /= length;
            direction[1] /= length;
            direction[2] /= length;
        }
        if (light->spot_cutoff != 180.0f && light->position[3] != 0.0f) {
            const float* sd = light->spot_direction;
            float sd_length = sqrtf(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
            float cosine = sd_length > 1e-12f
                ? -(direction[0] * sd[0] + direction[1] * sd[1] + direction[2] * sd[2]) / sd_length
                : 0.0f;
            if (cosine < light->spot_cos_cutoff) {
                spot = 0.0f;
            } else {
                spot = light->spot_exponent == 0.0f ? 1.0f : powf(cosine, light->spot_exponent);
            }
        }
        if (spot == 0.0f) {
            continue;
        }
        n_dot_l = normal[0] * direction[0] + normal[1] * direction[1] + normal[2] * direction[2];
        if (n_dot_l < 0.0f) {
            n_dot_l = 0.0f;
        }
        /* The specular term exists only where the diffuse one does (f_i). */
        if (n_dot_l > 0.0f) {
            float half[3];
            float n_dot_h;
            half[0] = direction[0] + viewer[0];
            half[1] = direction[1] + viewer[1];
            half[2] = direction[2] + viewer[2];
            length = sqrtf(half[0] * half[0] + half[1] * half[1] + half[2] * half[2]);
            n_dot_h = length > 1e-12f ? (normal[0] * half[0] + normal[1] * half[1] + normal[2] * half[2]) / length
                                      : 0.0f;
            if (n_dot_h > 0.0f) {
                specular = material->shininess == 0.0f ? 1.0f : powf(n_dot_h, material->shininess);
            } else {
                specular = material->shininess == 0.0f ? 1.0f : 0.0f;
            }
        }
        for (index = 0; index < 3; ++index) {
            out[index] += attenuation * spot *
                (light->ambient[index] * material->ambient[index] +
                    n_dot_l * light->diffuse[index] * material->diffuse[index] +
                    specular * light->specular[index] * material->specular[index]);
        }
    }
    for (index = 0; index < 3; ++index) {
        out[index] = sxgl_clamp01(out[index]);
    }
    out[3] = sxgl_clamp01(material->diffuse[3]);
}

/* The current normal in eye space. */
static void sxgl_eye_normal(struct sxgl_context* context, float normal[3])
{
    int index;

    if (context->normal_matrix_dirty) {
        sxgl_update_normal_matrix(context);
    }
    for (index = 0; index < 3; ++index) {
        normal[index] = context->normal_matrix[index * 3 + 0] * context->current_normal[0] +
            context->normal_matrix[index * 3 + 1] * context->current_normal[1] +
            context->normal_matrix[index * 3 + 2] * context->current_normal[2];
    }
    /* The normal as transformed, rescaled to unit length only when
     * GL_NORMALIZE asks: a program that scales its modelview and leaves it
     * off gets the lighting any other implementation would give it. */
    if (context->normalize) {
        float length = sqrtf(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
        if (length > 1e-12f) {
            normal[0] /= length;
            normal[1] /= length;
            normal[2] /= length;
        }
    }
}

/* The vertex's texture coordinates: the current ones, those glTexGen
 * replaces, then all four through the texture matrix. */
static void sxgl_texture_coordinates(struct sxgl_context* context, const float object[4], const float eye[4],
    float out[4])
{
    float in[4] = {context->current_tex[0], context->current_tex[1], context->current_tex[2],
        context->current_tex[3]};
    float sphere[2] = {0.0f, 0.0f};
    int coord;

    if ((context->tex_gen[0].enabled && context->tex_gen[0].mode == GL_SPHERE_MAP) ||
        (context->tex_gen[1].enabled && context->tex_gen[1].mode == GL_SPHERE_MAP)) {
        float w = eye[3] != 0.0f ? eye[3] : 1.0f;
        float u[3] = {eye[0] / w, eye[1] / w, eye[2] / w};
        float length = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        float normal[3];
        float reflected[3];
        float twice_dot;
        float m;
        int index;

        sxgl_eye_normal(context, normal);
        for (index = 0; index < 3; ++index) {
            u[index] = length > 1e-12f ? u[index] / length : 0.0f;
        }
        twice_dot = 2.0f * (normal[0] * u[0] + normal[1] * u[1] + normal[2] * u[2]);
        for (index = 0; index < 3; ++index) {
            reflected[index] = u[index] - normal[index] * twice_dot;
        }
        m = 2.0f * sqrtf(reflected[0] * reflected[0] + reflected[1] * reflected[1] +
            (reflected[2] + 1.0f) * (reflected[2] + 1.0f));
        /* m is 0 only at the map's rim, where the direction is undefined. */
        sphere[0] = m > 1e-12f ? reflected[0] / m + 0.5f : 0.5f;
        sphere[1] = m > 1e-12f ? reflected[1] / m + 0.5f : 0.5f;
    }
    for (coord = 0; coord < 4; ++coord) {
        const struct sxgl_tex_gen* gen = &context->tex_gen[coord];
        const float* plane = gen->mode == GL_OBJECT_LINEAR ? gen->object_plane : gen->eye_plane;
        const float* point = gen->mode == GL_OBJECT_LINEAR ? object : eye;

        if (!gen->enabled) {
            continue;
        }
        in[coord] = gen->mode == GL_SPHERE_MAP
            ? sphere[coord]
            : plane[0] * point[0] + plane[1] * point[1] + plane[2] * point[2] + plane[3] * point[3];
    }
    if (context->texture_matrix_identity) {
        memcpy(out, in, sizeof(in));
    } else {
        sxgl_transform(&context->texture_matrix[context->texture_top], in, out);
    }
}

/* Lights a vertex: the front face's colour into `front`, and the back face's
 * into `back` when the light model is two-sided. */
static void sxgl_light_vertex(struct sxgl_context* context, const float eye[4], float front[4], float back[4])
{
    float normal[3];

    sxgl_eye_normal(context, normal);
    sxgl_light_face(context, &context->materials[0], normal, eye, front);
    if (context->light_model_two_side) {
        normal[0] = -normal[0];
        normal[1] = -normal[1];
        normal[2] = -normal[2];
        sxgl_light_face(context, &context->materials[1], normal, eye, back);
    }
}

static float sxgl_fog_factor(const struct sxgl_context* context, float distance)
{
    float factor;

    switch (context->fog_mode) {
    case GL_LINEAR:
        factor = context->fog_end == context->fog_start
            ? 1.0f
            : (context->fog_end - distance) / (context->fog_end - context->fog_start);
        break;
    case GL_EXP2: {
        float exponent = context->fog_density * distance;
        factor = expf(-(exponent * exponent));
        break;
    }
    default:
        factor = expf(-(context->fog_density * distance));
        break;
    }
    return sxgl_clamp01(factor);
}

static void sxgl_raster_pos(float x, float y, float z, float w, const char* call)
{
    SXGL_SAVE(glRasterPos4f, "dddd", (double)x, (double)y, (double)z, (double)w);
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_vertex vertex;
    struct sxgl_window_vertex window;
    const float object[4] = {x, y, z, w};
    float eye[4];
    unsigned active;
    int plane, channel;

    if (context == 0) {
        return;
    }
    context->raster.valid = 0;
    active = sxgl_active_planes(context);
    sxgl_transform(&context->modelview[context->modelview_top], object, eye);
    sxgl_transform(&context->projection[context->projection_top], eye, vertex.clip);
    if (!(vertex.clip[3] > 0.0f) || !isfinite(vertex.clip[3])) {
        return;
    }
    memcpy(vertex.eye, eye, sizeof(eye));
    for (plane = 0; active >> plane != 0; ++plane) {
        if ((active & (1u << plane)) != 0 && !(sxgl_plane_distance(context, &vertex, plane) >= 0.0f)) {
            return;
        }
    }
    if (context->lighting) {
        sxgl_light_vertex(context, eye, vertex.colour, vertex.back_colour);
    } else {
        memcpy(vertex.colour, context->current_colour, sizeof(vertex.colour));
    }
    sxgl_texture_coordinates(context, object, eye, vertex.tex);
    vertex.fog = 1.0f;
    sxgl_to_window(context, &vertex, &window, 0);
    if (!isfinite(window.x) || !isfinite(window.y) || !isfinite(window.z)) {
        return;
    }
    sxgl_set4(context->raster.position, window.x, window.y, window.z, vertex.clip[3]);
    for (channel = 0; channel < 4; ++channel) {
        context->raster.colour[channel] = sxgl_clamp01(vertex.colour[channel]);
    }
    memcpy(context->raster.tex, vertex.tex, sizeof(context->raster.tex));
    context->raster.distance = fabsf(eye[2] / (eye[3] != 0.0f ? eye[3] : 1.0f));
    context->raster.index = context->current_index;
    context->raster.valid = 1;
    if (context->render_mode == GL_SELECT) {
        sxgl_select_hit(context, window.z);
    }
}

#define SXGL_RASTER_POS(suffix, type)                                                                    \
    void glRasterPos2##suffix(type x, type y)                                                            \
    {                                                                                                    \
        sxgl_raster_pos((float)x, (float)y, 0.0f, 1.0f, "glRasterPos2" #suffix);                         \
    }                                                                                                    \
    void glRasterPos3##suffix(type x, type y, type z)                                                    \
    {                                                                                                    \
        sxgl_raster_pos((float)x, (float)y, (float)z, 1.0f, "glRasterPos3" #suffix);                     \
    }                                                                                                    \
    void glRasterPos4##suffix(type x, type y, type z, type w)                                            \
    {                                                                                                    \
        sxgl_raster_pos((float)x, (float)y, (float)z, (float)w, "glRasterPos4" #suffix);                 \
    }                                                                                                    \
    void glRasterPos2##suffix##v(const type* coords)                                                     \
    {                                                                                                    \
        sxgl_raster_pos((float)coords[0], (float)coords[1], 0.0f, 1.0f, "glRasterPos2" #suffix "v");     \
    }                                                                                                    \
    void glRasterPos3##suffix##v(const type* coords)                                                     \
    {                                                                                                    \
        sxgl_raster_pos((float)coords[0], (float)coords[1], (float)coords[2], 1.0f,                      \
            "glRasterPos3" #suffix "v");                                                                 \
    }                                                                                                    \
    void glRasterPos4##suffix##v(const type* coords)                                                     \
    {                                                                                                    \
        sxgl_raster_pos((float)coords[0], (float)coords[1], (float)coords[2], (float)coords[3],          \
            "glRasterPos4" #suffix "v");                                                                 \
    }

SXGL_RASTER_POS(d, GLdouble)
SXGL_RASTER_POS(f, GLfloat)
SXGL_RASTER_POS(i, GLint)
SXGL_RASTER_POS(s, GLshort)

#undef SXGL_RASTER_POS

static int sxgl_read_region(struct sxgl_context* context, GLenum format, int x, int y, int width, int height,
    struct sxgl_frame_region* region, const char* call)
{
    int64_t right = (int64_t)x + width;
    int64_t top = (int64_t)y + height;

    region->x0 = x > 0 ? x : 0;
    region->y0 = y > 0 ? y : 0;
    region->x1 = right < context->width ? (int)right : context->width;
    region->y1 = top < context->height ? (int)top : context->height;
    region->gpu_pixels = 0;
    if (region->x0 >= region->x1 || region->y0 >= region->y1) {
        return 0;
    }
    if (context->gpu != 0) {
        region->gpu_pixels = sxgl_gpu_read_pixels(context->gpu, format, region->x0, context->height - region->y1,
            region->x1, context->height - region->y0);
        if (region->gpu_pixels == 0) {
            sxgl_gpu_lost(context);
            sxgl_raise(context, GL_INVALID_OPERATION, call, "framebuffer transfer failed");
            return 0;
        }
    }
    return 1;
}

static union sxgl_frame_pixel sxgl_read_frame_pixel(const struct sxgl_context* context,
    const struct sxgl_frame_region* region, GLenum format, int x, int y)
{
    union sxgl_frame_pixel pixel;
    size_t row = (size_t)(context->height - 1 - y);
    size_t offset = row * (size_t)context->width + (size_t)x;

    if (region->gpu_pixels != 0) {
        uint32_t packed = region->gpu_pixels[offset];
        if (format == GL_DEPTH_COMPONENT) {
            pixel.depth = (float)((double)sxgl_gpu_depth_stencil(context->gpu, packed, format) / 16777215.0);
        } else {
            pixel.word = format == GL_STENCIL_INDEX ? sxgl_gpu_depth_stencil(context->gpu, packed, format) : packed;
        }
    } else if (format == GL_DEPTH_COMPONENT) {
        pixel.depth = context->depth[offset];
    } else if (format == GL_STENCIL_INDEX) {
        pixel.word = context->stencil[offset];
    } else {
        pixel.word = context->colour.pixels[row * (context->colour.info.pitch / 4u) + (size_t)x];
    }
    return pixel;
}

static void sxgl_frame_values(union sxgl_frame_pixel pixel, GLenum format, double values[4])
{
    if (format == GL_DEPTH_COMPONENT) {
        values[0] = pixel.depth;
    } else if (format == GL_STENCIL_INDEX) {
        values[0] = pixel.word;
    } else {
        values[0] = ((pixel.word >> 16) & 0xffu) / 255.0;
        values[1] = ((pixel.word >> 8) & 0xffu) / 255.0;
        values[2] = (pixel.word & 0xffu) / 255.0;
        values[3] = 1.0; /* the context has zero destination alpha bits */
    }
}

static int sxgl_pixel_size_valid(struct sxgl_context* context, int width, int height, const char* call)
{
    if (width >= 0 && height >= 0) {
        return 1;
    }
    sxgl_raise(context, GL_INVALID_VALUE, call, "negative rectangle size");
    return 0;
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid* pixels)
{
    struct sxgl_context* context = sxgl_enter("glReadPixels");
    struct sxgl_pixel_layout layout;
    struct sxgl_frame_region region;
    int column, row;

    if (context == 0 || !sxgl_pixel_size_valid(context, width, height, "glReadPixels") ||
        !sxgl_pixel_layout(context, &layout, context->pack, format, type, width, height, "glReadPixels")) {
        return;
    }
    if (format == GL_COLOR_INDEX) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glReadPixels", "the context is RGBA");
        return;
    }
    if (pixels == 0 || !sxgl_read_region(context, format, x, y, width, height, &region, "glReadPixels")) {
        return;
    }
    for (row = region.y0; row < region.y1; ++row) {
        for (column = region.x0; column < region.x1; ++column) {
            union sxgl_frame_pixel pixel = sxgl_read_frame_pixel(context, &region, format, column, row);
            double values[4] = {0.0};
            uint32_t stencil = 0;

            sxgl_frame_values(pixel, format, values);
            if (format == GL_STENCIL_INDEX) {
                stencil = sxgl_transfer_stencil(&context->transfer, values[0]);
            } else if (format == GL_DEPTH_COMPONENT) {
                values[0] = sxgl_transfer_depth(&context->transfer, values[0]);
            } else {
                sxgl_transfer_rgba(&context->transfer, values, 0);
            }
            sxgl_pack_pixel(&layout, pixels, column - x, row - y, values, stencil);
        }
    }
}

struct sxgl_pixel_source {
    GLenum format;
    const struct sxgl_pixel_layout* layout; /* NULL for a framebuffer snapshot */
    const void* data;
    int x, y, width, height; /* available source rectangle within the requested image */
};

struct sxgl_zoom_axis {
    double origin, zoom;
    int start, end; /* destination pixels */
};

static struct sxgl_zoom_axis sxgl_zoom_axis(double origin, double zoom, int start, int size, int low, int high)
{
    struct sxgl_zoom_axis axis = {origin, zoom, 0, 0};
    double edge0, edge1;

    if (!isfinite(origin) || !isfinite(zoom) || zoom == 0.0 || low >= high) {
        return axis;
    }
    edge0 = origin + start * zoom;
    edge1 = origin + ((double)start + size) * zoom;
    /* Pixel centres on the lower edge are included and the upper edge
     * is excluded, even when the source advances in reverse. */
    axis.start = (int)fmin(high, fmax(low, ceil(fmin(edge0, edge1) - 0.5)));
    axis.end = (int)fmin(high, fmax(low, ceil(fmax(edge0, edge1) - 0.5)));
    return axis;
}

static int sxgl_zoom_source(const struct sxgl_zoom_axis* axis, int position, int start, int size, int* end)
{
    double ratio = (position + 0.5 - axis->origin) / axis->zoom;
    double source = axis->zoom > 0.0 ? floor(ratio) : ceil(ratio) - 1.0;
    int index = (int)fmin((double)start + size - 1.0, fmax(start, source));
    double upper = axis->origin + ((double)index + (axis->zoom > 0.0)) * axis->zoom;

    *end = (int)fmin(axis->end, fmax(position + 1, ceil(upper - 0.5)));
    return index;
}

static void sxgl_write_stencil_rectangle(struct sxgl_context* context, int x0, int y0, int x1, int y1, uint32_t value)
{
    uint8_t mask = (uint8_t)context->stencil_state.write_mask;
    int top = context->height - y1;
    int bottom = context->height - y0;
    int row, x;

    if (mask == 0) {
        return;
    }
    if (context->gpu != 0) {
        if (sxgl_gpu_clear(context->gpu, 0u, 0, mask, (const float[4]){0}, 0.0f, (uint8_t)value,
                x0, top, x1, bottom) == 0) {
            return;
        }
        sxgl_gpu_lost(context);
    }
    for (row = top; row < bottom; ++row) {
        uint8_t* stencil = context->stencil + (size_t)row * (size_t)context->width;
        for (x = x0; x < x1; ++x) {
            stencil[x] = (uint8_t)((stencil[x] & ~mask) | (value & mask));
        }
    }
}

static struct sxgl_window_vertex sxgl_raster_fragment(const struct sxgl_context* context)
{
    struct sxgl_window_vertex fragment = {0};
    int channel;

    fragment.z = context->raster.position[2];
    fragment.q = 1.0f;
    fragment.sq = context->raster.tex[0] * sxgl_inverse_q(context->raster.tex[3]);
    fragment.tq = sxgl_t_over_w(context, context->raster.tex[1] * sxgl_inverse_q(context->raster.tex[3]), fragment.q);
    fragment.fog = context->fog ? sxgl_fog_factor(context, context->raster.distance) : 1.0f;
    for (channel = 0; channel < 4; ++channel) {
        fragment.colour[channel] = context->raster.colour[channel] * 255.0f;
    }
    return fragment;
}

static void sxgl_draw_pixel_source(struct sxgl_context* context, const struct sxgl_pixel_source* source)
{
    struct sxgl_primitive_target target;
    struct sxgl_window_vertex fragment = sxgl_raster_fragment(context);
    struct sxgl_zoom_axis horiz, vert;
    int x, y, next_x, next_y;

    sxgl_primitive_target(context, &target);
    horiz = sxgl_zoom_axis(context->raster.position[0], context->transfer.zoom[0],
        source->x, source->width, target.x0, target.x1);
    vert = sxgl_zoom_axis(context->raster.position[1], context->transfer.zoom[1],
        source->y, source->height, target.y0, target.y1);
    for (y = vert.start; y < vert.end; y = next_y) {
        int row = sxgl_zoom_source(&vert, y, source->y, source->height, &next_y) - source->y;
        for (x = horiz.start; x < horiz.end; x = next_x) {
            int column = sxgl_zoom_source(&horiz, x, source->x, source->width, &next_x) - source->x;
            double values[4];
            int channel;

            if (source->layout != 0) {
                sxgl_unpack_pixel(source->layout, source->data, column, row, values);
            } else {
                const union sxgl_frame_pixel* snapshot = source->data;
                sxgl_frame_values(snapshot[(size_t)row * (size_t)source->width + (size_t)column], source->format,
                    values);
            }
            if (source->format == GL_STENCIL_INDEX) {
                sxgl_write_stencil_rectangle(context, x, y, next_x, next_y,
                    sxgl_transfer_stencil(&context->transfer, values[0]));
                continue;
            }
            if (source->format == GL_DEPTH_COMPONENT) {
                fragment.z = (float)sxgl_transfer_depth(&context->transfer, values[0]);
            } else {
                if (source->format == GL_COLOR_INDEX) {
                    sxgl_transfer_colour_index(&context->transfer, values[0], values);
                } else {
                    sxgl_transfer_rgba(&context->transfer, values, 1);
                }
                for (channel = 0; channel < 4; ++channel) {
                    fragment.colour[channel] = (float)(values[channel] * 255.0);
                }
            }
            sxgl_primitive_rect(context, &target, &fragment, 0.0f, x, y, next_x - x, next_y - y, 0);
        }
    }
}

void glDrawPixels(GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid* pixels)
{
    SXGL_SAVE_IMAGE(glDrawPixels, format, type, width, height, pixels, "uuuub", (unsigned)width, (unsigned)height,
        (unsigned)format, (unsigned)type);
    struct sxgl_context* context = sxgl_enter("glDrawPixels");
    struct sxgl_pixel_layout layout;
    struct sxgl_pixel_source source = {format, &layout, pixels, 0, 0, width, height};

    if (context == 0 || !sxgl_pixel_size_valid(context, width, height, "glDrawPixels") ||
        !sxgl_pixel_layout(context, &layout, context->unpack, format, type, width, height, "glDrawPixels")) {
        return;
    }
    if (context->render_mode != GL_RENDER) {
        sxgl_feedback_pixels(context, GL_DRAW_PIXEL_TOKEN);
        return;
    }
    if (context->raster.valid && width > 0 && height > 0 && pixels != 0) {
        sxgl_draw_pixel_source(context, &source);
    }
}

void glCopyPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum type)
{
    SXGL_SAVE(glCopyPixels, "uuuuu", (unsigned)x, (unsigned)y, (unsigned)width, (unsigned)height, (unsigned)type);
    struct sxgl_context* context = sxgl_enter("glCopyPixels");
    struct sxgl_frame_region region;
    struct sxgl_pixel_source source = {0};
    union sxgl_frame_pixel* snapshot;
    size_t count;
    int row, column;

    if (context == 0 || !sxgl_pixel_size_valid(context, width, height, "glCopyPixels")) {
        return;
    }
    switch (type) {
    case GL_COLOR: source.format = GL_RGBA; break;
    case GL_DEPTH: source.format = GL_DEPTH_COMPONENT; break;
    case GL_STENCIL: source.format = GL_STENCIL_INDEX; break;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, "glCopyPixels", "invalid copy type");
        return;
    }
    if (context->render_mode != GL_RENDER) {
        sxgl_feedback_pixels(context, GL_COPY_PIXEL_TOKEN);
        return;
    }
    if (!context->raster.valid ||
        !sxgl_read_region(context, source.format, x, y, width, height, &region, "glCopyPixels")) {
        return;
    }
    source.width = region.x1 - region.x0;
    source.height = region.y1 - region.y0;
    source.x = region.x0 - x;
    source.y = region.y0 - y;
    count = (size_t)source.width * (size_t)source.height;
    snapshot = malloc(count * sizeof(*snapshot));
    if (snapshot == 0) {
        sxgl_raise(context, GL_OUT_OF_MEMORY, "glCopyPixels", 0);
        return;
    }
    /* Snapshot before sending any fragments, including overlapping copies. */
    for (row = 0; row < source.height; ++row) {
        for (column = 0; column < source.width; ++column) {
            snapshot[(size_t)row * (size_t)source.width + (size_t)column] =
                sxgl_read_frame_pixel(context, &region, source.format, region.x0 + column, region.y0 + row);
        }
    }
    source.data = snapshot;
    sxgl_draw_pixel_source(context, &source);
    free(snapshot);
}

void glBitmap(GLsizei width, GLsizei height, GLfloat xorig, GLfloat yorig, GLfloat xmove, GLfloat ymove,
    const GLubyte* bitmap)
{
    SXGL_SAVE_IMAGE(glBitmap, GL_COLOR_INDEX, GL_BITMAP, width, height, bitmap, "uuddddb", (unsigned)width,
        (unsigned)height, (double)xorig, (double)yorig, (double)xmove, (double)ymove);
    struct sxgl_context* context = sxgl_enter("glBitmap");
    struct sxgl_primitive_target target;
    struct sxgl_window_vertex fragment;
    uint64_t stride;
    double left, bottom, x0, x1, y0, y1;
    int y;

    if (context == 0) {
        return;
    }
    if (width < 0 || height < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glBitmap", 0);
        return;
    }
    if (!context->raster.valid) {
        return;
    }
    if (context->render_mode != GL_RENDER) {
        sxgl_feedback_pixels(context, GL_BITMAP_TOKEN);
        context->raster.position[0] += xmove;
        context->raster.position[1] += ymove;
        return;
    }
    left = floor((double)context->raster.position[0] - xorig);
    bottom = floor((double)context->raster.position[1] - yorig);
    stride = sxgl_pixel_stride(context->unpack, width, 1);
    if (width != 0 && height != 0 && bitmap != 0 &&
        !sxgl_pixel_layout_fits(stride, context->unpack, width, height, 1)) {
        sxgl_raise(context, GL_INVALID_VALUE, "glBitmap", "pixel layout exceeds addressable memory");
        return;
    }
    context->raster.position[0] += xmove;
    context->raster.position[1] += ymove;
    if (width == 0 || height == 0 || bitmap == 0 || !isfinite(left) || !isfinite(bottom)) {
        return;
    }
    sxgl_primitive_target(context, &target);
    x0 = left > target.x0 ? left : target.x0;
    x1 = left + width < target.x1 ? left + width : target.x1;
    y0 = bottom > target.y0 ? bottom : target.y0;
    y1 = bottom + height < target.y1 ? bottom + height : target.y1;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    fragment = sxgl_raster_fragment(context);
    for (y = (int)y0; y < (int)y1; ++y) {
        size_t row_index = (size_t)context->unpack[SXGL_STORE_SKIP_ROWS] + (size_t)(y - bottom);
        const GLubyte* row = bitmap + row_index * (size_t)stride;
        size_t bit = (size_t)context->unpack[SXGL_STORE_SKIP_PIXELS] + (size_t)(x0 - left);
        int lsb = context->unpack[SXGL_STORE_LSB_FIRST];
        int x = (int)x0;

        while (x < (int)x1) {
            int start = x;
            while (x < (int)x1 && sxgl_bitmap_bit(row, bit, lsb)) {
                ++bit;
                ++x;
            }
            if (x > start) {
                sxgl_primitive_rect(context, &target, &fragment, 0.0f, start, y, x - start, 1, 0);
            } else {
                ++bit;
                ++x;
            }
        }
    }
}

static void sxgl_assemble(struct sxgl_context* context, const struct sxgl_vertex* vertex);

static void sxgl_vertex4(struct sxgl_context* context, float x, float y, float z, float w)
{
    struct sxgl_vertex vertex;
    float object[4];
    float eye[4];

    object[0] = x;
    object[1] = y;
    object[2] = z;
    object[3] = w;
    sxgl_transform(&context->modelview[context->modelview_top], object, eye);
    sxgl_transform(&context->projection[context->projection_top], eye, vertex.clip);
    if (context->lighting) {
        sxgl_light_vertex(context, eye, vertex.colour, vertex.back_colour);
    } else {
        /* Clamped before clipping interpolates it (section 2.13.6): a signed
         * or floating-point colour may be outside [0, 1]. */
        int channel;
        for (channel = 0; channel < 4; ++channel) {
            vertex.colour[channel] = sxgl_clamp01(context->current_colour[channel]);
        }
    }
    memcpy(vertex.eye, eye, sizeof(eye));
    vertex.edge = context->current_edge_flag;
    sxgl_texture_coordinates(context, object, eye, vertex.tex);
    /* GL lets the fog distance be the eye-space depth; it is what keeps fog
     * from swimming as the view turns. */
    vertex.fog = context->fog ? sxgl_fog_factor(context, fabsf(eye[2] / (eye[3] != 0.0f ? eye[3] : 1.0f))) : 1.0f;
    sxgl_assemble(context, &vertex);
}

/* ------------------------------------------------------------------------
 * 2. Primitive assembly
 * ------------------------------------------------------------------------ */

static int sxgl_valid_primitive(GLenum mode)
{
    return mode <= GL_POLYGON;
}

static void sxgl_assemble(struct sxgl_context* context, const struct sxgl_vertex* vertex)
{
    struct sxgl_vertex* held = context->primitive_vertices;
    int count = context->primitive_count;

    /* Points or lines for either face, or smooth polygons: whole polygons,
     * with their edges. */
    if (context->polygon_mode[0] != GL_FILL || context->polygon_mode[1] != GL_FILL || context->polygon_smooth ||
        context->render_mode != GL_RENDER) {
        switch (context->primitive) {
        case GL_TRIANGLES:
            held[count] = *vertex;
            if (count == 2) {
                sxgl_draw_polygon(context, held, 3, &held[2]);
                context->primitive_count = 0;
                return;
            }
            context->primitive_count = count + 1;
            return;
        case GL_TRIANGLE_STRIP:
            if (count >= 2) {
                if ((count & 1) == 0) {
                    sxgl_draw_bounded(context, &held[0], &held[1], vertex, 0, vertex);
                } else {
                    sxgl_draw_bounded(context, &held[1], &held[0], vertex, 0, vertex);
                }
                held[0] = held[1];
                held[1] = *vertex;
            } else {
                held[count] = *vertex;
            }
            context->primitive_count = count + 1;
            return;
        case GL_TRIANGLE_FAN:
            if (count >= 2) {
                sxgl_draw_bounded(context, &held[0], &held[1], vertex, 0, vertex);
                held[1] = *vertex;
            } else {
                held[count] = *vertex;
            }
            context->primitive_count = count + 1;
            return;
        case GL_QUADS:
            held[count] = *vertex;
            if (count == 3) {
                sxgl_draw_polygon(context, held, 4, &held[3]);
                context->primitive_count = 0;
                return;
            }
            context->primitive_count = count + 1;
            return;
        case GL_QUAD_STRIP:
            if (count >= 2 && (count & 1) == 0) {
                held[2] = *vertex;
            } else if (count >= 2) {
                sxgl_draw_bounded(context, &held[0], &held[1], vertex, &held[2], vertex);
                held[0] = held[2];
                held[1] = *vertex;
            } else {
                held[count] = *vertex;
            }
            context->primitive_count = count + 1;
            return;
        case GL_POLYGON:
            if (!sxgl_hold_polygon_vertex(context, vertex)) {
                context->polygon_out_of_memory = 1;
            }
            return;
        default:
            break;
        }
    }

    switch (context->primitive) {
    case GL_POINTS:
        sxgl_draw_point(context, vertex);
        return;
    case GL_LINES:
        if (count == 1) {
            sxgl_draw_line(context, &held[0], vertex);
            context->primitive_count = 0;
            return;
        }
        held[0] = *vertex;
        break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        if (count == 0) {
            held[0] = *vertex;
        } else {
            sxgl_draw_line(context, &held[1], vertex);
        }
        held[1] = *vertex;
        context->primitive_count = count == 0 ? 1 : 2;
        return;
    case GL_TRIANGLES:
        held[count] = *vertex;
        if (count == 2) {
            sxgl_draw_triangle(context, &held[0], &held[1], &held[2], &held[2]);
            context->primitive_count = 0;
            return;
        }
        break;
    case GL_TRIANGLE_STRIP:
        if (count < 2) {
            held[count] = *vertex;
            break;
        }
        /* held[2] tracks the parity: every other triangle is wound the other
         * way round so that the whole strip keeps one facing. */
        if ((count & 1) == 0) {
            sxgl_draw_triangle(context, &held[0], &held[1], vertex, vertex);
        } else {
            sxgl_draw_triangle(context, &held[1], &held[0], vertex, vertex);
        }
        held[0] = held[1];
        held[1] = *vertex;
        break;
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:
        if (count < 2) {
            held[count] = *vertex;
            break;
        }
        /* A polygon's flat colour is its first vertex's, a fan's the last. */
        sxgl_draw_triangle(context, &held[0], &held[1], vertex,
            context->primitive == GL_POLYGON ? &held[0] : vertex);
        held[1] = *vertex;
        break;
    case GL_QUADS:
        held[count] = *vertex;
        if (count == 3) {
            sxgl_draw_triangle(context, &held[0], &held[1], &held[2], &held[3]);
            sxgl_draw_triangle(context, &held[0], &held[2], &held[3], &held[3]);
            context->primitive_count = 0;
            return;
        }
        break;
    case GL_QUAD_STRIP:
        if (count < 2) {
            held[count] = *vertex;
            break;
        }
        if ((count & 1) == 0) {
            held[2] = *vertex;
            break;
        }
        /* held[0], held[1] the previous pair; held[2], vertex the new one. */
        sxgl_draw_triangle(context, &held[0], &held[1], vertex, vertex);
        sxgl_draw_triangle(context, &held[0], vertex, &held[2], vertex);
        held[0] = held[2];
        held[1] = *vertex;
        break;
    default:
        return;
    }
    context->primitive_count = count + 1;
}

void glPointSize(GLfloat size)
{
    SXGL_SAVE(glPointSize, "d", (double)size);
    struct sxgl_context* context = sxgl_enter("glPointSize");

    if (context != 0) {
        if (size > 0.0f) {
            context->point_size = size;
        } else {
            sxgl_raise(context, GL_INVALID_VALUE, "glPointSize", "size must be positive");
        }
    }
}

void glLineWidth(GLfloat width)
{
    SXGL_SAVE(glLineWidth, "d", (double)width);
    struct sxgl_context* context = sxgl_enter("glLineWidth");

    if (context != 0) {
        if (width > 0.0f) {
            context->line_width = width;
        } else {
            sxgl_raise(context, GL_INVALID_VALUE, "glLineWidth", "width must be positive");
        }
    }
}

void glLineStipple(GLint factor, GLushort pattern)
{
    SXGL_SAVE(glLineStipple, "uu", (unsigned)factor, (unsigned)pattern);
    struct sxgl_context* context = sxgl_enter("glLineStipple");

    if (context != 0) {
        context->line_stipple_repeat = factor < 1 ? 1 : (factor > 256 ? 256 : factor);
        context->line_stipple_pattern = pattern;
    }
}

void glPolygonMode(GLenum face, GLenum mode)
{
    SXGL_SAVE(glPolygonMode, "uu", (unsigned)face, (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glPolygonMode");

    if (context == 0) {
        return;
    }
    if ((face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK) ||
        (mode != GL_POINT && mode != GL_LINE && mode != GL_FILL)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glPolygonMode", 0);
        return;
    }
    if (face != GL_BACK) {
        context->polygon_mode[0] = mode;
    }
    if (face != GL_FRONT) {
        context->polygon_mode[1] = mode;
    }
}

/* The stipple is a 32x32 bitmap, unpacked as glBitmap's are. */
void glPolygonStipple(const GLubyte* mask)
{
    SXGL_SAVE_IMAGE(glPolygonStipple, GL_COLOR_INDEX, GL_BITMAP, 32, 32, mask, "b");
    struct sxgl_context* context = sxgl_enter("glPolygonStipple");
    struct sxgl_pixel_layout layout;
    int row, column;

    if (context == 0 || mask == 0 ||
        !sxgl_pixel_layout(context, &layout, context->unpack, GL_COLOR_INDEX, GL_BITMAP, 32, 32,
            "glPolygonStipple")) {
        return;
    }
    for (row = 0; row < 32; ++row) {
        uint32_t bits = 0;
        for (column = 0; column < 32; ++column) {
            double value[4];
            sxgl_unpack_pixel(&layout, mask, column, row, value);
            bits |= value[0] != 0.0 ? 1u << column : 0u;
        }
        context->polygon_stipple_pattern[row] = bits;
    }
    context->pipeline_dirty = 1;
}

void glGetPolygonStipple(GLubyte* mask)
{
    struct sxgl_context* context = sxgl_enter("glGetPolygonStipple");
    struct sxgl_pixel_layout layout;
    int row, column;

    if (context == 0 || mask == 0 ||
        !sxgl_pixel_layout(context, &layout, context->pack, GL_COLOR_INDEX, GL_BITMAP, 32, 32,
            "glGetPolygonStipple")) {
        return;
    }
    for (row = 0; row < 32; ++row) {
        for (column = 0; column < 32; ++column) {
            const double none[4] = {0.0, 0.0, 0.0, 0.0};
            sxgl_pack_pixel(&layout, mask, column, row, none, (context->polygon_stipple_pattern[row] >> column) & 1u);
        }
    }
}

/* Legal between glBegin and glEnd, as the other vertex attributes are. */
void glEdgeFlag(GLboolean flag)
{
    SXGL_SAVE(glEdgeFlag, "u", (unsigned)flag);
    if (g_sxgl_current != 0) {
        g_sxgl_current->current_edge_flag = flag != GL_FALSE;
    }
}

void glEdgeFlagv(const GLboolean* flag)
{
    if (flag != 0) {
        glEdgeFlag(*flag);
    }
}

static void sxgl_finish_primitive(struct sxgl_context* context)
{
    if (context->primitive == GL_LINE_LOOP && context->primitive_count >= 2) {
        sxgl_draw_line(context, &context->primitive_vertices[1], &context->primitive_vertices[0]);
    }
    if (context->polygon_out_of_memory) {
        sxgl_raise(context, GL_OUT_OF_MEMORY, "glEnd", "the polygon's vertices");
    } else if (context->primitive == GL_POLYGON && context->polygon_count >= 3) {
        /* A polygon's flat colour is its first vertex's. */
        sxgl_draw_polygon(context, context->polygon_vertices, context->polygon_count, &context->polygon_vertices[0]);
    }
    context->primitive_count = 0;
    context->polygon_count = 0;
    context->polygon_out_of_memory = 0;
}

void glBegin(GLenum mode)
{
    SXGL_SAVE(glBegin, "u", (unsigned)mode);
    struct sxgl_context* context = sxgl_enter("glBegin");

    if (context == 0) {
        return;
    }
    if (!sxgl_valid_primitive(mode)) {
        sxgl_raise(context, GL_INVALID_ENUM, "glBegin", "unknown primitive mode");
        return;
    }
    context->inside_begin = 1;
    context->primitive = mode;
    context->primitive_count = 0;
    context->polygon_count = 0;
    context->polygon_out_of_memory = 0;
    context->line_stipple_phase = 0;
    context->feedback_reset = 1;
}

void glEnd(void)
{
    SXGL_SAVE(glEnd, "");
    struct sxgl_context* context = g_sxgl_current;

    if (context == 0) {
        return;
    }
    if (!context->inside_begin) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glEnd", "without glBegin");
        return;
    }
    /* Leftover vertices of an incomplete primitive are dropped, as in GL. */
    sxgl_finish_primitive(context);
    context->inside_begin = 0;
}

static void sxgl_immediate_vertex(float x, float y, float z, float w)
{
    SXGL_SAVE(glVertex4f, "dddd", (double)x, (double)y, (double)z, (double)w);
    struct sxgl_context* context = g_sxgl_current;

    if (context == 0) {
        return;
    }
    if (!context->inside_begin) {
        /* Undefined in GL; here, a reported no-op. */
        sxgl_raise(context, GL_INVALID_OPERATION, "glVertex", "outside glBegin/glEnd");
        return;
    }
    sxgl_vertex4(context, x, y, z, w);
}

static void sxgl_immediate_colour(float red, float green, float blue, float alpha)
{
    SXGL_SAVE(glColor4f, "dddd", (double)red, (double)green, (double)blue, (double)alpha);
    struct sxgl_context* context = g_sxgl_current;

    if (context == 0) {
        return;
    }
    sxgl_set4(context->current_colour, red, green, blue, alpha);
    sxgl_track_colour(context);
}

static void sxgl_immediate_normal(float x, float y, float z)
{
    SXGL_SAVE(glNormal3f, "ddd", (double)x, (double)y, (double)z);
    struct sxgl_context* context = g_sxgl_current;

    if (context == 0) {
        return;
    }
    context->current_normal[0] = x;
    context->current_normal[1] = y;
    context->current_normal[2] = z;
}

static void sxgl_immediate_tex(float s, float t, float r, float q)
{
    SXGL_SAVE(glTexCoord4f, "dddd", (double)s, (double)t, (double)r, (double)q);

    if (g_sxgl_current != 0) {
        sxgl_set4(g_sxgl_current->current_tex, s, t, r, q);
    }
}

static void sxgl_immediate_index(float index)
{
    SXGL_SAVE(glIndexf, "d", (double)index);

    if (g_sxgl_current != 0) {
        g_sxgl_current->current_index = index;
    }
}

/* glRect is defined as the polygon's four calls (section 2.10). */
static void sxgl_rect(float x1, float y1, float x2, float y2)
{
    SXGL_SAVE(glRectf, "dddd", (double)x1, (double)y1, (double)x2, (double)y2);

    if (sxgl_enter("glRect") == 0) {
        return;
    }
    glBegin(GL_POLYGON);
    sxgl_immediate_vertex(x1, y1, 0.0f, 1.0f);
    sxgl_immediate_vertex(x2, y1, 0.0f, 1.0f);
    sxgl_immediate_vertex(x2, y2, 0.0f, 1.0f);
    sxgl_immediate_vertex(x1, y2, 0.0f, 1.0f);
    glEnd();
}

/* Integer colours and normals map linearly to [0, 1], or [-1, 1] when signed
 * (table 2.6); floats are taken as they are. */
#define SXGL_NORM_b(v) ((float)((2.0f * (float)(v) + 1.0f) / 255.0f))
#define SXGL_NORM_s(v) ((float)((2.0f * (float)(v) + 1.0f) / 65535.0f))
#define SXGL_NORM_i(v) sxgl_int_to_colour(v)
#define SXGL_NORM_ub(v) ((float)(v) / 255.0f)
#define SXGL_NORM_us(v) ((float)(v) / 65535.0f)
#define SXGL_NORM_ui(v) ((float)((double)(v) / 4294967295.0))
#define SXGL_NORM_f(v) (v)
#define SXGL_NORM_d(v) ((float)(v))

#define SXGL_COORDINATES(suffix, type)                                                                   \
    void glVertex2##suffix(type x, type y)                                                               \
    {                                                                                                    \
        sxgl_immediate_vertex((float)x, (float)y, 0.0f, 1.0f);                                           \
    }                                                                                                    \
    void glVertex3##suffix(type x, type y, type z)                                                       \
    {                                                                                                    \
        sxgl_immediate_vertex((float)x, (float)y, (float)z, 1.0f);                                       \
    }                                                                                                    \
    void glVertex4##suffix(type x, type y, type z, type w)                                               \
    {                                                                                                    \
        sxgl_immediate_vertex((float)x, (float)y, (float)z, (float)w);                                   \
    }                                                                                                    \
    void glVertex2##suffix##v(const type* v)                                                             \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            sxgl_immediate_vertex((float)v[0], (float)v[1], 0.0f, 1.0f);                                 \
        }                                                                                                \
    }                                                                                                    \
    void glVertex3##suffix##v(const type* v)                                                             \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            sxgl_immediate_vertex((float)v[0], (float)v[1], (float)v[2], 1.0f);                          \
        }                                                                                                \
    }                                                                                                    \
    void glVertex4##suffix##v(const type* v)                                                             \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            sxgl_immediate_vertex((float)v[0], (float)v[1], (float)v[2], (float)v[3]);                   \
        }                                                                                                \
    }                                                                                                    \
    void glTexCoord1##suffix(type s)                                                                     \
    {                                                                                                    \
        sxgl_immediate_tex((float)s, 0.0f, 0.0f, 1.0f);                                                  \
    }                                                                                                    \
    void glTexCoord2##suffix(type s, type t)                                                             \
    {                                                                                                    \
        sxgl_immediate_tex((float)s, (float)t, 0.0f, 1.0f);                                              \
    }                                                                                                    \
    void glTexCoord3##suffix(type s, type t, type r)                                                     \
    {                                                                                                    \
        sxgl_immediate_tex((float)s, (float)t, (float)r, 1.0f);                                          \
    }                                                                                                    \
    void glTexCoord4##suffix(type s, type t, type r, type q)                                             \
    {                                                                                                    \
        sxgl_immediate_tex((float)s, (float)t, (float)r, (float)q);                                      \
    }                                                                                                    \
    void glTexCoord1##suffix##v(const type* v)                                                           \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            sxgl_immediate_tex((float)v[0], 0.0f, 0.0f, 1.0f);                                           \
        }                                                                                                \
    }                                                                                                    \
    void glTexCoord2##suffix##v(const type* v)                                                           \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            sxgl_immediate_tex((float)v[0], (float)v[1], 0.0f, 1.0f);                                    \
        }                                                                                                \
    }                                                                                                    \
    void glTexCoord3##suffix##v(const type* v)                                                           \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            sxgl_immediate_tex((float)v[0], (float)v[1], (float)v[2], 1.0f);                             \
        }                                                                                                \
    }                                                                                                    \
    void glTexCoord4##suffix##v(const type* v)                                                           \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            sxgl_immediate_tex((float)v[0], (float)v[1], (float)v[2], (float)v[3]);                      \
        }                                                                                                \
    }                                                                                                    \
    void glRect##suffix(type x1, type y1, type x2, type y2)                                              \
    {                                                                                                    \
        sxgl_rect((float)x1, (float)y1, (float)x2, (float)y2);                                           \
    }                                                                                                    \
    void glRect##suffix##v(const type* a, const type* b)                                                 \
    {                                                                                                    \
        if (a != 0 && b != 0) {                                                                          \
            sxgl_rect((float)a[0], (float)a[1], (float)b[0], (float)b[1]);                               \
        }                                                                                                \
    }

#define SXGL_COLOURS(suffix, type)                                                                       \
    void glColor3##suffix(type r, type g, type b)                                                        \
    {                                                                                                    \
        sxgl_immediate_colour(SXGL_NORM_##suffix(r), SXGL_NORM_##suffix(g), SXGL_NORM_##suffix(b), 1.0f); \
    }                                                                                                    \
    void glColor4##suffix(type r, type g, type b, type a)                                                \
    {                                                                                                    \
        sxgl_immediate_colour(SXGL_NORM_##suffix(r), SXGL_NORM_##suffix(g), SXGL_NORM_##suffix(b),       \
            SXGL_NORM_##suffix(a));                                                                      \
    }                                                                                                    \
    void glColor3##suffix##v(const type* v)                                                              \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            glColor3##suffix(v[0], v[1], v[2]);                                                          \
        }                                                                                                \
    }                                                                                                    \
    void glColor4##suffix##v(const type* v)                                                              \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            glColor4##suffix(v[0], v[1], v[2], v[3]);                                                    \
        }                                                                                                \
    }

#define SXGL_NORMALS(suffix, type)                                                                       \
    void glNormal3##suffix(type x, type y, type z)                                                       \
    {                                                                                                    \
        sxgl_immediate_normal(SXGL_NORM_##suffix(x), SXGL_NORM_##suffix(y), SXGL_NORM_##suffix(z));      \
    }                                                                                                    \
    void glNormal3##suffix##v(const type* v)                                                             \
    {                                                                                                    \
        if (v != 0) {                                                                                    \
            glNormal3##suffix(v[0], v[1], v[2]);                                                         \
        }                                                                                                \
    }

#define SXGL_INDEXES(suffix, type)                                                                       \
    void glIndex##suffix(type index)                                                                     \
    {                                                                                                    \
        sxgl_immediate_index((float)index);                                                              \
    }                                                                                                    \
    void glIndex##suffix##v(const type* index)                                                           \
    {                                                                                                    \
        if (index != 0) {                                                                                \
            sxgl_immediate_index((float)*index);                                                         \
        }                                                                                                \
    }

SXGL_COORDINATES(d, GLdouble)
SXGL_COORDINATES(f, GLfloat)
SXGL_COORDINATES(i, GLint)
SXGL_COORDINATES(s, GLshort)
SXGL_COLOURS(b, GLbyte)
SXGL_COLOURS(d, GLdouble)
SXGL_COLOURS(f, GLfloat)
SXGL_COLOURS(i, GLint)
SXGL_COLOURS(s, GLshort)
SXGL_COLOURS(ub, GLubyte)
SXGL_COLOURS(ui, GLuint)
SXGL_COLOURS(us, GLushort)
SXGL_NORMALS(b, GLbyte)
SXGL_NORMALS(d, GLdouble)
SXGL_NORMALS(f, GLfloat)
SXGL_NORMALS(i, GLint)
SXGL_NORMALS(s, GLshort)
SXGL_INDEXES(d, GLdouble)
SXGL_INDEXES(f, GLfloat)
SXGL_INDEXES(i, GLint)
SXGL_INDEXES(s, GLshort)
SXGL_INDEXES(ub, GLubyte)

/* ------------------------------------------------------------------------
 * Client arrays
 * ------------------------------------------------------------------------ */

static struct sxgl_array* sxgl_array_for(struct sxgl_context* context, GLenum array)
{
    switch (array) {
    case GL_VERTEX_ARRAY:
        return &context->vertex_array;
    case GL_COLOR_ARRAY:
        return &context->colour_array;
    case GL_NORMAL_ARRAY:
        return &context->normal_array;
    case GL_TEXTURE_COORD_ARRAY:
        return &context->tex_array;
    case GL_INDEX_ARRAY:
        return &context->index_array;
    case GL_EDGE_FLAG_ARRAY:
        return &context->edge_flag_array;
    default:
        return 0;
    }
}

static void sxgl_client_state(GLenum array, int enabled, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_array* target;

    if (context == 0) {
        return;
    }
    target = sxgl_array_for(context, array);
    if (target == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, call, 0);
        return;
    }
    target->enabled = enabled;
}

void glEnableClientState(GLenum array)
{
    sxgl_client_state(array, 1, "glEnableClientState");
}

void glDisableClientState(GLenum array)
{
    sxgl_client_state(array, 0, "glDisableClientState");
}

/* The bytes of one component, 0 for a type no array has. */
static int sxgl_component_bytes(GLenum type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
        return 2;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:
        return 4;
    case GL_DOUBLE:
        return 8;
    default:
        return 0;
    }
}

/* The types each array takes (table 2.4), as bits of type - GL_BYTE. */
#define SXGL_TYPE_BIT(type) (1u << ((type) - GL_BYTE))
#define SXGL_REAL_TYPES (SXGL_TYPE_BIT(GL_FLOAT) | SXGL_TYPE_BIT(GL_DOUBLE))
#define SXGL_COORD_TYPES (SXGL_REAL_TYPES | SXGL_TYPE_BIT(GL_SHORT) | SXGL_TYPE_BIT(GL_INT))
#define SXGL_NORMAL_TYPES (SXGL_COORD_TYPES | SXGL_TYPE_BIT(GL_BYTE))
#define SXGL_INDEX_TYPES (SXGL_COORD_TYPES | SXGL_TYPE_BIT(GL_UNSIGNED_BYTE))
#define SXGL_COLOUR_TYPES                                                                                \
    (SXGL_NORMAL_TYPES | SXGL_TYPE_BIT(GL_UNSIGNED_BYTE) | SXGL_TYPE_BIT(GL_UNSIGNED_SHORT) |            \
        SXGL_TYPE_BIT(GL_UNSIGNED_INT))

static void sxgl_pointer(GLenum array, int smallest, int largest, unsigned types, GLint size, GLenum type,
    GLsizei stride, const GLvoid* pointer, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_array* target;

    if (context == 0) {
        return;
    }
    if (sxgl_component_bytes(type) == 0 || (types & SXGL_TYPE_BIT(type)) == 0) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "type");
        return;
    }
    if (size < smallest || size > largest || stride < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "size or stride");
        return;
    }
    target = sxgl_array_for(context, array);
    target->size = size;
    target->type = type;
    target->stride = stride;
    target->pointer = (const unsigned char*)pointer;
}

void glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* pointer)
{
    sxgl_pointer(GL_VERTEX_ARRAY, 2, 4, SXGL_COORD_TYPES, size, type, stride, pointer, "glVertexPointer");
}

void glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* pointer)
{
    sxgl_pointer(GL_COLOR_ARRAY, 3, 4, SXGL_COLOUR_TYPES, size, type, stride, pointer, "glColorPointer");
}

void glNormalPointer(GLenum type, GLsizei stride, const GLvoid* pointer)
{
    sxgl_pointer(GL_NORMAL_ARRAY, 3, 3, SXGL_NORMAL_TYPES, 3, type, stride, pointer, "glNormalPointer");
}

void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* pointer)
{
    sxgl_pointer(GL_TEXTURE_COORD_ARRAY, 1, 4, SXGL_COORD_TYPES, size, type, stride, pointer, "glTexCoordPointer");
}

void glIndexPointer(GLenum type, GLsizei stride, const GLvoid* pointer)
{
    sxgl_pointer(GL_INDEX_ARRAY, 1, 1, SXGL_INDEX_TYPES, 1, type, stride, pointer, "glIndexPointer");
}

/* An array of GLboolean, which glEdgeFlagPointer takes with no size or type. */
void glEdgeFlagPointer(GLsizei stride, const GLvoid* pointer)
{
    struct sxgl_context* context = sxgl_enter("glEdgeFlagPointer");

    if (context == 0) {
        return;
    }
    if (stride < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glEdgeFlagPointer", "negative stride");
        return;
    }
    context->edge_flag_array.stride = stride;
    context->edge_flag_array.pointer = (const unsigned char*)pointer;
}

void glGetPointerv(GLenum name, GLvoid** out)
{
    struct sxgl_context* context = sxgl_enter("glGetPointerv");
    const struct sxgl_array* array;

    if (context == 0 || out == 0) {
        return;
    }
    switch (name) {
    case GL_VERTEX_ARRAY_POINTER:
        array = &context->vertex_array;
        break;
    case GL_NORMAL_ARRAY_POINTER:
        array = &context->normal_array;
        break;
    case GL_COLOR_ARRAY_POINTER:
        array = &context->colour_array;
        break;
    case GL_INDEX_ARRAY_POINTER:
        array = &context->index_array;
        break;
    case GL_TEXTURE_COORD_ARRAY_POINTER:
        array = &context->tex_array;
        break;
    case GL_EDGE_FLAG_ARRAY_POINTER:
        array = &context->edge_flag_array;
        break;
    case GL_SELECTION_BUFFER_POINTER:
        *out = context->select_buffer;
        return;
    case GL_FEEDBACK_BUFFER_POINTER:
        *out = context->feedback_buffer;
        return;
    default:
        sxgl_raise(context, GL_INVALID_ENUM, "glGetPointerv", 0);
        return;
    }
    *out = (GLvoid*)array->pointer;
}

/* Table 2.5: sizes (0: the array is off) and byte offsets. */
static const struct sxgl_interleaved {
    unsigned char tex, colour, normal, vertex; /* components */
    unsigned char colour_bytes; /* GL_UNSIGNED_BYTE colours */
    unsigned char colour_at, normal_at, vertex_at, stride;
} g_sxgl_interleaved[] = {
    {0, 0, 0, 2, 0, 0, 0, 0, 8}, /* GL_V2F */
    {0, 0, 0, 3, 0, 0, 0, 0, 12}, /* GL_V3F */
    {0, 4, 0, 2, 1, 0, 0, 4, 12}, /* GL_C4UB_V2F */
    {0, 4, 0, 3, 1, 0, 0, 4, 16}, /* GL_C4UB_V3F */
    {0, 3, 0, 3, 0, 0, 0, 12, 24}, /* GL_C3F_V3F */
    {0, 0, 3, 3, 0, 0, 0, 12, 24}, /* GL_N3F_V3F */
    {0, 4, 3, 3, 0, 0, 16, 28, 40}, /* GL_C4F_N3F_V3F */
    {2, 0, 0, 3, 0, 0, 0, 8, 20}, /* GL_T2F_V3F */
    {4, 0, 0, 4, 0, 0, 0, 16, 32}, /* GL_T4F_V4F */
    {2, 4, 0, 3, 1, 8, 0, 12, 24}, /* GL_T2F_C4UB_V3F */
    {2, 3, 0, 3, 0, 8, 0, 20, 32}, /* GL_T2F_C3F_V3F */
    {2, 0, 3, 3, 0, 0, 8, 20, 32}, /* GL_T2F_N3F_V3F */
    {2, 4, 3, 3, 0, 8, 24, 36, 48}, /* GL_T2F_C4F_N3F_V3F */
    {4, 4, 3, 4, 0, 16, 32, 44, 60}, /* GL_T4F_C4F_N3F_V4F */
};

void glInterleavedArrays(GLenum format, GLsizei stride, const GLvoid* pointer)
{
    struct sxgl_context* context = sxgl_enter("glInterleavedArrays");
    const unsigned char* base = (const unsigned char*)pointer;
    const struct sxgl_interleaved* layout;

    if (context == 0) {
        return;
    }
    if (format < GL_V2F || format > GL_T4F_C4F_N3F_V4F) {
        sxgl_raise(context, GL_INVALID_ENUM, "glInterleavedArrays", "format");
        return;
    }
    if (stride < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glInterleavedArrays", "negative stride");
        return;
    }
    layout = &g_sxgl_interleaved[format - GL_V2F];
    stride = stride != 0 ? stride : layout->stride;
    context->index_array.enabled = 0;
    context->edge_flag_array.enabled = 0;
    context->tex_array.enabled = layout->tex != 0;
    if (layout->tex != 0) {
        glTexCoordPointer(layout->tex, GL_FLOAT, stride, base);
    }
    context->colour_array.enabled = layout->colour != 0;
    if (layout->colour != 0) {
        glColorPointer(layout->colour, layout->colour_bytes ? GL_UNSIGNED_BYTE : GL_FLOAT, stride,
            base + layout->colour_at);
    }
    context->normal_array.enabled = layout->normal != 0;
    if (layout->normal != 0) {
        glNormalPointer(GL_FLOAT, stride, base + layout->normal_at);
    }
    context->vertex_array.enabled = 1;
    glVertexPointer(layout->vertex, GL_FLOAT, stride, base + layout->vertex_at);
}

static const unsigned char* sxgl_element(const struct sxgl_array* array, GLint index)
{
    GLsizei stride = array->stride != 0 ? array->stride : array->size * sxgl_component_bytes(array->type);
    return array->pointer + (ptrdiff_t)index * stride;
}

/* One element of an array, over the components `out` already has; integers
 * map linearly when `normalized`. The data may be unaligned. */
static void sxgl_fetch(const struct sxgl_array* array, GLint index, int normalized, float* out)
{
    const unsigned char* in = sxgl_element(array, index);
    int component;

    if (array->type == GL_FLOAT) {
        memcpy(out, in, (size_t)array->size * sizeof(float));
        return;
    }
#define FETCH(type, suffix)                                                          \
    do {                                                                             \
        type value;                                                                  \
        memcpy(&value, in + (size_t)component * sizeof(value), sizeof(value));       \
        out[component] = normalized ? SXGL_NORM_##suffix(value) : (float)value;      \
    } while (0)
    for (component = 0; component < array->size; ++component) {
        switch (array->type) {
        case GL_BYTE:
            FETCH(GLbyte, b);
            break;
        case GL_UNSIGNED_BYTE:
            FETCH(GLubyte, ub);
            break;
        case GL_SHORT:
            FETCH(GLshort, s);
            break;
        case GL_UNSIGNED_SHORT:
            FETCH(GLushort, us);
            break;
        case GL_INT:
            FETCH(GLint, i);
            break;
        case GL_UNSIGNED_INT:
            FETCH(GLuint, ui);
            break;
        default:
            FETCH(GLdouble, d);
            break;
        }
    }
#undef FETCH
}

static int sxgl_array_on(const struct sxgl_array* array)
{
    return array->enabled && array->pointer != 0;
}

/* One element of the enabled arrays; returns which attributes it has. The
 * colour index is not among them: no drawing reads it. */
static unsigned sxgl_fetch_element(const struct sxgl_context* context, GLint index, struct sxgl_saved_vertex* out)
{
    unsigned flags = 0;

    if (sxgl_array_on(&context->colour_array)) {
        flags |= SXGL_SAVED_COLOUR;
        out->colour[3] = 1.0f;
        sxgl_fetch(&context->colour_array, index, 1, out->colour);
    }
    if (sxgl_array_on(&context->normal_array)) {
        flags |= SXGL_SAVED_NORMAL;
        sxgl_fetch(&context->normal_array, index, 1, out->normal);
    }
    if (sxgl_array_on(&context->tex_array)) {
        flags |= SXGL_SAVED_TEX;
        sxgl_set4(out->tex, 0.0f, 0.0f, 0.0f, 1.0f);
        sxgl_fetch(&context->tex_array, index, 0, out->tex);
    }
    if (sxgl_array_on(&context->edge_flag_array)) {
        flags |= SXGL_SAVED_EDGE;
        out->edge = *sxgl_element(&context->edge_flag_array, index) != 0;
    }
    if (sxgl_array_on(&context->vertex_array)) {
        sxgl_set4(out->position, 0.0f, 0.0f, 0.0f, 1.0f);
        sxgl_fetch(&context->vertex_array, index, 0, out->position);
    }
    return flags;
}

/* The element's commands, one by one (section 2.8): recorded or run like
 * any other, and legal between glBegin and glEnd. */
void glArrayElement(GLint index)
{
    struct sxgl_context* context = g_sxgl_current;
    struct sxgl_saved_vertex vertex;
    unsigned flags;

    if (context == 0) {
        return;
    }
    flags = sxgl_fetch_element(context, index, &vertex);
    if (sxgl_array_on(&context->index_array)) {
        float value;
        sxgl_fetch(&context->index_array, index, 0, &value);
        glIndexf(value);
    }
    if (flags & SXGL_SAVED_COLOUR) {
        glColor4fv(vertex.colour);
    }
    if (flags & SXGL_SAVED_NORMAL) {
        glNormal3fv(vertex.normal);
    }
    if (flags & SXGL_SAVED_TEX) {
        glTexCoord4fv(vertex.tex);
    }
    if (flags & SXGL_SAVED_EDGE) {
        glEdgeFlag((GLboolean)vertex.edge);
    }
    if (sxgl_array_on(&context->vertex_array)) {
        glVertex4fv(vertex.position);
    }
}

/* glArrayElement: the element sets the current attributes, then the vertex. */
static void sxgl_emit_element(struct sxgl_context* context, const struct sxgl_saved_vertex* vertex, unsigned flags)
{
    if (flags & SXGL_SAVED_COLOUR) {
        memcpy(context->current_colour, vertex->colour, sizeof(context->current_colour));
        sxgl_track_colour(context);
    }
    if (flags & SXGL_SAVED_NORMAL) {
        memcpy(context->current_normal, vertex->normal, sizeof(context->current_normal));
    }
    if (flags & SXGL_SAVED_TEX) {
        memcpy(context->current_tex, vertex->tex, sizeof(context->current_tex));
    }
    if (flags & SXGL_SAVED_EDGE) {
        context->current_edge_flag = vertex->edge;
    }
    sxgl_vertex4(context, vertex->position[0], vertex->position[1], vertex->position[2], vertex->position[3]);
}

static void sxgl_array_element(struct sxgl_context* context, GLint index)
{
    struct sxgl_saved_vertex vertex;
    unsigned flags = sxgl_fetch_element(context, index, &vertex);

    sxgl_emit_element(context, &vertex, flags);
}

/* Checks a draw and starts its primitive; NULL when it raised an error. */
static struct sxgl_context* sxgl_enter_primitive(GLenum mode, GLsizei count, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);

    if (context == 0) {
        return 0;
    }
    if (!sxgl_valid_primitive(mode)) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "unknown primitive mode");
        return 0;
    }
    if (count < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "negative count");
        return 0;
    }
    context->primitive = mode;
    context->primitive_count = 0;
    context->polygon_count = 0;
    context->polygon_out_of_memory = 0;
    context->line_stipple_phase = 0;
    return context;
}

static struct sxgl_context* sxgl_enter_draw(GLenum mode, GLsizei count, const char* call)
{
    struct sxgl_context* context = sxgl_enter_primitive(mode, count, call);

    if (context == 0 || !context->vertex_array.enabled || context->vertex_array.pointer == 0) {
        /* No vertex array: GL draws nothing. */
        return 0;
    }
    return context;
}

static GLint sxgl_index(GLenum type, const void* indices, GLsizei index)
{
    if (type == GL_UNSIGNED_BYTE) {
        return ((const GLubyte*)indices)[index];
    }
    if (type == GL_UNSIGNED_SHORT) {
        return ((const GLushort*)indices)[index];
    }
    return (GLint)((const GLuint*)indices)[index];
}

/* A client array draw goes to the list as the vertices it names now. With
 * no indices the elements are `first` on. */
static void sxgl_save_arrays(struct sxgl_context* context, GLenum mode, GLint first, GLsizei count, GLenum type,
    const void* indices)
{
    struct sxgl_saved_vertex* vertices = 0;
    unsigned flags = 0;
    GLsizei index;
    GLsizei used = count;

    if (count > 0 && (!context->vertex_array.enabled || context->vertex_array.pointer == 0 ||
            !sxgl_valid_primitive(mode))) {
        used = 0;
    }
    if (used > 0) {
        if ((size_t)used <= PTRDIFF_MAX / sizeof(*vertices)) {
            vertices = malloc((size_t)used * sizeof(*vertices));
        }
        if (vertices == 0) {
            context->lists.out_of_memory = 1;
            return;
        }
        memset(vertices, 0, (size_t)used * sizeof(*vertices));
        for (index = 0; index < used; ++index) {
            flags = sxgl_fetch_element(context, indices != 0 ? sxgl_index(type, indices, index) : first + index,
                &vertices[index]);
        }
    }
    sxgl_list_record(&context->lists, SXGL_OP_arrays, "uuub", (unsigned)mode, (unsigned)used, flags,
        (const void*)vertices, used > 0 ? (size_t)used * sizeof(*vertices) : (size_t)0);
    free(vertices);
}

void sxgl_draw_saved(GLenum mode, GLsizei count, unsigned flags, const struct sxgl_saved_vertex* vertices)
{
    struct sxgl_context* context = sxgl_enter_primitive(mode, count, "glDrawArrays (display list)");
    GLsizei index;

    if (context == 0) {
        return;
    }
    for (index = 0; index < count; ++index) {
        sxgl_emit_element(context, &vertices[index], flags);
    }
    sxgl_finish_primitive(context);
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    struct sxgl_context* context;
    GLsizei index;

    if (sxgl_recording()) {
        sxgl_save_arrays(g_sxgl_current, mode, first, count, 0, 0);
        return;
    }
    context = sxgl_enter_draw(mode, count, "glDrawArrays");
    if (context == 0) {
        return;
    }
    for (index = 0; index < count; ++index) {
        sxgl_array_element(context, first + index);
    }
    sxgl_finish_primitive(context);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices)
{
    struct sxgl_context* context;
    GLsizei index;

    if (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT) {
        if (sxgl_recording()) {
            /* A mode no primitive has: running it raises the same error. */
            sxgl_save_arrays(g_sxgl_current, GL_INVALID_ENUM, 0, 0, 0, 0);
        } else if (g_sxgl_current != 0) {
            sxgl_raise(g_sxgl_current, GL_INVALID_ENUM, "glDrawElements", "index type");
        }
        return;
    }
    if (sxgl_recording()) {
        sxgl_save_arrays(g_sxgl_current, mode, 0, indices != 0 || count < 0 ? count : 0, type, indices);
        return;
    }
    context = sxgl_enter_draw(mode, count, "glDrawElements");
    if (context == 0 || indices == 0) {
        return;
    }
    for (index = 0; index < count; ++index) {
        sxgl_array_element(context, sxgl_index(type, indices, index));
    }
    sxgl_finish_primitive(context);
}

/* ------------------------------------------------------------------------
 * Display lists (OpenGL 1.1, section 5.4)
 * ------------------------------------------------------------------------ */

void glNewList(GLuint list, GLenum mode)
{
    struct sxgl_context* context = sxgl_enter("glNewList");

    if (context == 0) {
        return;
    }
    if (list == 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glNewList", "list 0");
    } else if (mode != GL_COMPILE && mode != GL_COMPILE_AND_EXECUTE) {
        sxgl_raise(context, GL_INVALID_ENUM, "glNewList", "mode");
    } else if (context->lists.building != 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glNewList", "a list is being built");
    } else if (sxgl_list_begin(&context->lists, list, mode) != 0) {
        sxgl_raise(context, GL_OUT_OF_MEMORY, "glNewList", 0);
    }
}

void glEndList(void)
{
    struct sxgl_context* context = sxgl_enter("glEndList");

    if (context == 0) {
        return;
    }
    if (context->lists.building == 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glEndList", "without glNewList");
    } else if (sxgl_list_end(&context->lists) != 0) {
        sxgl_raise(context, GL_OUT_OF_MEMORY, "glEndList", 0);
    }
}

/* The two calls are legal between glBegin and glEnd. */
void glCallList(GLuint list)
{
    SXGL_SAVE(glCallList, "u", (unsigned)list);
    if (g_sxgl_current != 0) {
        sxgl_list_call(&g_sxgl_current->lists, list);
    }
}

void glCallLists(GLsizei count, GLenum type, const GLvoid* names)
{
    SXGL_SAVE(glCallLists, "uub", (unsigned)count, (unsigned)type, (const void*)names,
        count > 0 ? (size_t)count * sxgl_list_name_bytes(type) : (size_t)0);
    if (g_sxgl_current == 0) {
        return;
    }
    if (count < 0) {
        sxgl_raise(g_sxgl_current, GL_INVALID_VALUE, "glCallLists", "negative count");
    } else if (sxgl_list_name_bytes(type) == 0) {
        sxgl_raise(g_sxgl_current, GL_INVALID_ENUM, "glCallLists", "type");
    } else if (names != 0) {
        sxgl_list_call_many(&g_sxgl_current->lists, count, type, names);
    }
}

void glListBase(GLuint base)
{
    SXGL_SAVE(glListBase, "u", (unsigned)base);
    struct sxgl_context* context = sxgl_enter("glListBase");

    if (context != 0) {
        context->lists.base = base;
    }
}

GLuint glGenLists(GLsizei range)
{
    struct sxgl_context* context = sxgl_enter("glGenLists");

    if (context == 0) {
        return 0;
    }
    if (range < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glGenLists", "negative range");
        return 0;
    }
    return range != 0 ? sxgl_list_generate(&context->lists, (GLuint)range) : 0u;
}

void glDeleteLists(GLuint list, GLsizei range)
{
    struct sxgl_context* context = sxgl_enter("glDeleteLists");

    if (context == 0) {
        return;
    }
    if (range < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glDeleteLists", "negative range");
        return;
    }
    sxgl_list_delete(&context->lists, list, (GLuint)range);
}

GLboolean glIsList(GLuint list)
{
    struct sxgl_context* context = sxgl_enter("glIsList");

    return context != 0 && sxgl_list_exists(&context->lists, list) ? GL_TRUE : GL_FALSE;
}

/* ------------------------------------------------------------------------
 * Attribute stacks (OpenGL 1.1, section 6.1.11; the groups are tables 6.5 to
 * 6.25)
 * ------------------------------------------------------------------------ */

/* What glPushAttrib saved: `state` holds the fields of the groups in `mask`,
 * and nothing else in it is defined. */
struct sxgl_texture_parameters {
    GLenum min_filter;
    GLenum mag_filter;
    GLenum wrap_s;
    GLenum wrap_t;
    float priority;
    float border_colour[4];
};

struct sxgl_attrib {
    GLbitfield mask;
    /* The bound textures' with GL_TEXTURE_BIT: [0] the 1D one, [1] the 2D. */
    struct sxgl_texture_parameters textures[2];
    struct sxgl_context state;
};

/* Copies the groups in `mask`: the same list saves and restores. A state
 * variable added to the context joins its group here, and a capability
 * GL_ENABLE_BIT as well. */
static void sxgl_copy_attribs(struct sxgl_context* to, const struct sxgl_context* from, GLbitfield mask)
{
    int index;

#define COPY(field) memcpy(&to->field, &from->field, sizeof(to->field))
    if (mask & GL_CURRENT_BIT) {
        COPY(current_edge_flag);
        COPY(current_colour);
        COPY(current_normal);
        COPY(current_tex);
        COPY(current_index);
        COPY(raster);
    }
    if (mask & GL_POINT_BIT) {
        COPY(point_size);
        COPY(point_smooth);
    }
    if (mask & GL_LINE_BIT) {
        COPY(line_smooth);
        COPY(line_stipple);
        COPY(line_width);
        COPY(line_stipple_repeat);
        COPY(line_stipple_pattern);
    }
    if (mask & GL_POLYGON_STIPPLE_BIT) {
        COPY(polygon_stipple_pattern);
    }
    if (mask & GL_POLYGON_BIT) {
        COPY(polygon_mode);
        COPY(polygon_smooth);
        COPY(polygon_stipple);
        COPY(cull_face);
        COPY(cull_mode);
        COPY(front_face);
        COPY(polygon_offset_point);
        COPY(polygon_offset_line);
        COPY(polygon_offset_fill);
        COPY(polygon_offset_factor);
        COPY(polygon_offset_units);
    }
    if (mask & GL_ACCUM_BUFFER_BIT) {
        COPY(accum_clear);
    }
    if (mask & GL_PIXEL_MODE_BIT) {
        COPY(read_buffer);
        /* Not the pixel maps. */
        COPY(transfer.scale);
        COPY(transfer.bias);
        COPY(transfer.zoom);
        COPY(transfer.map_colour);
        COPY(transfer.map_stencil);
        COPY(transfer.index_shift);
        COPY(transfer.index_offset);
    }
    if (mask & GL_LIGHTING_BIT) {
        COPY(lighting);
        COPY(colour_material);
        COPY(colour_material_face);
        COPY(colour_material_mode);
        COPY(lights);
        COPY(light_model_ambient);
        COPY(light_model_local_viewer);
        COPY(light_model_two_side);
        COPY(materials);
        COPY(shade_model);
    }
    if (mask & GL_FOG_BIT) {
        COPY(fog);
        COPY(fog_mode);
        COPY(fog_density);
        COPY(fog_start);
        COPY(fog_end);
        COPY(fog_colour);
        COPY(fog_index);
    }
    if (mask & GL_DEPTH_BUFFER_BIT) {
        COPY(depth_test);
        COPY(depth_func);
        COPY(depth_mask);
        COPY(clear_depth);
    }
    if (mask & GL_STENCIL_BUFFER_BIT) {
        COPY(stencil_state);
        COPY(clear_stencil);
    }
    if (mask & GL_VIEWPORT_BIT) {
        COPY(viewport_x);
        COPY(viewport_y);
        COPY(viewport_width);
        COPY(viewport_height);
        COPY(depth_near);
        COPY(depth_far);
    }
    if (mask & GL_TRANSFORM_BIT) {
        COPY(matrix_mode);
        COPY(clip_planes);
        COPY(clip_plane_enabled);
        COPY(normalize);
    }
    if (mask & GL_ENABLE_BIT) {
        COPY(clip_plane_enabled);
        COPY(depth_test);
        COPY(stencil_state.enabled);
        COPY(cull_face);
        COPY(polygon_offset_point);
        COPY(polygon_offset_line);
        COPY(polygon_offset_fill);
        COPY(lighting);
        COPY(colour_material);
        COPY(fog);
        COPY(normalize);
        COPY(alpha_test);
        COPY(blend);
        COPY(scissor_test);
        COPY(line_stipple);
        COPY(polygon_stipple);
        COPY(point_smooth);
        COPY(line_smooth);
        COPY(polygon_smooth);
        COPY(dither);
        COPY(colour_logic_op);
        COPY(index_logic_op);
        COPY(texture_1d);
        COPY(texture_2d);
        for (index = 0; index < 4; ++index) {
            COPY(tex_gen[index].enabled);
        }
        for (index = 0; index < SXGL_MAX_LIGHTS; ++index) {
            COPY(lights[index].enabled);
        }
        COPY(map_enabled);
        COPY(auto_normal);
    }
    if (mask & GL_EVAL_BIT) {
        COPY(map_enabled);
        COPY(auto_normal);
        COPY(grid_segments);
        COPY(grid1_domain);
        COPY(grid2_domain);
    }
    if (mask & GL_COLOR_BUFFER_BIT) {
        COPY(draw_buffer);
        COPY(dither);
        COPY(colour_logic_op);
        COPY(index_logic_op);
        COPY(logic_op_mode);
        COPY(index_mask);
        COPY(clear_index);
        COPY(alpha_test);
        COPY(alpha_func);
        COPY(alpha_reference);
        COPY(blend);
        COPY(blend_source);
        COPY(blend_destination);
        COPY(clear_colour);
        COPY(colour_mask);
    }
    if (mask & GL_HINT_BIT) {
        COPY(perspective_hint);
        COPY(fog_hint);
        COPY(smooth_hint);
    }
    if (mask & GL_LIST_BIT) {
        COPY(lists.base);
    }
    if (mask & GL_TEXTURE_BIT) {
        COPY(texture_1d);
        COPY(texture_2d);
        COPY(bound_texture_1d);
        COPY(bound_texture);
        COPY(texture_env);
        COPY(texture_env_colour);
        COPY(tex_gen);
    }
    if (mask & GL_SCISSOR_BIT) {
        COPY(scissor_test);
        COPY(scissor_x);
        COPY(scissor_y);
        COPY(scissor_width);
        COPY(scissor_height);
    }
#undef COPY
}

void glPushAttrib(GLbitfield mask)
{
    SXGL_SAVE(glPushAttrib, "u", (unsigned)mask);
    struct sxgl_context* context = sxgl_enter("glPushAttrib");
    struct sxgl_attrib* entry;
    int index;

    if (context == 0) {
        return;
    }
    if (context->attrib_top >= SXGL_ATTRIB_DEPTH) {
        sxgl_raise(context, GL_STACK_OVERFLOW, "glPushAttrib", 0);
        return;
    }
    entry = context->attribs[context->attrib_top];
    if (entry == 0) {
        entry = (struct sxgl_attrib*)malloc(sizeof(*entry));
        if (entry == 0) {
            sxgl_raise(context, GL_OUT_OF_MEMORY, "glPushAttrib", 0);
            return;
        }
        context->attribs[context->attrib_top] = entry;
    }
    entry->mask = mask;
    sxgl_copy_attribs(&entry->state, context, mask);
    for (index = 0; index < 2 && (mask & GL_TEXTURE_BIT) != 0; ++index) {
        const struct sxgl_texture* texture = sxgl_target_texture(context, index + 1);
        struct sxgl_texture_parameters* saved = &entry->textures[index];
        saved->min_filter = texture->min_filter;
        saved->mag_filter = texture->mag_filter;
        saved->wrap_s = texture->wrap_s;
        saved->wrap_t = texture->wrap_t;
        saved->priority = texture->priority;
        memcpy(saved->border_colour, texture->border_colour, sizeof(saved->border_colour));
    }
    context->attrib_top += 1;
}

void glPopAttrib(void)
{
    SXGL_SAVE(glPopAttrib, "");
    struct sxgl_context* context = sxgl_enter("glPopAttrib");
    const struct sxgl_attrib* entry;
    int index;

    if (context == 0) {
        return;
    }
    if (context->attrib_top == 0) {
        sxgl_raise(context, GL_STACK_UNDERFLOW, "glPopAttrib", 0);
        return;
    }
    context->attrib_top -= 1;
    entry = context->attribs[context->attrib_top];
    sxgl_copy_attribs(context, &entry->state, entry->mask);
    for (index = 0; index < 2 && (entry->mask & GL_TEXTURE_BIT) != 0; ++index) {
        struct sxgl_texture* texture = sxgl_target_texture(context, index + 1);
        const struct sxgl_texture_parameters* saved = &entry->textures[index];
        if (texture == 0) {
            /* Deleted since: deletion unbinds, here as anywhere. */
            *(index == 0 ? &context->bound_texture_1d : &context->bound_texture) = 0;
            continue;
        }
        texture->min_filter = saved->min_filter;
        texture->mag_filter = saved->mag_filter;
        texture->wrap_s = saved->wrap_s;
        texture->wrap_t = saved->wrap_t;
        texture->priority = saved->priority;
        if (memcmp(texture->border_colour, saved->border_colour, sizeof(saved->border_colour)) != 0) {
            int level;
            memcpy(texture->border_colour, saved->border_colour, sizeof(saved->border_colour));
            for (level = 0; level < SXGL_MAX_TEXTURE_LEVELS; ++level) {
                sxgl_fill_ring(texture, &texture->levels[level]);
            }
            texture->generation += 1u;
        }
    }
    context->pipeline_dirty = 1;
    /* The colour, the material or the tracking itself may have changed. */
    if (entry->mask & (GL_CURRENT_BIT | GL_LIGHTING_BIT | GL_ENABLE_BIT)) {
        sxgl_track_colour(context);
    }
}

void glPushClientAttrib(GLbitfield mask)
{
    struct sxgl_context* context = sxgl_enter("glPushClientAttrib");
    struct sxgl_client_attrib* entry;

    if (context == 0) {
        return;
    }
    if (context->client_attrib_top >= SXGL_CLIENT_ATTRIB_DEPTH) {
        sxgl_raise(context, GL_STACK_OVERFLOW, "glPushClientAttrib", 0);
        return;
    }
    entry = &context->client_attribs[context->client_attrib_top++];
    entry->mask = mask;
    memcpy(entry->pack, context->pack, sizeof(entry->pack));
    memcpy(entry->unpack, context->unpack, sizeof(entry->unpack));
    entry->arrays[0] = context->vertex_array;
    entry->arrays[1] = context->colour_array;
    entry->arrays[2] = context->normal_array;
    entry->arrays[3] = context->tex_array;
    entry->arrays[4] = context->index_array;
    entry->arrays[5] = context->edge_flag_array;
}

void glPopClientAttrib(void)
{
    struct sxgl_context* context = sxgl_enter("glPopClientAttrib");
    const struct sxgl_client_attrib* entry;

    if (context == 0) {
        return;
    }
    if (context->client_attrib_top == 0) {
        sxgl_raise(context, GL_STACK_UNDERFLOW, "glPopClientAttrib", 0);
        return;
    }
    entry = &context->client_attribs[--context->client_attrib_top];
    if (entry->mask & GL_CLIENT_PIXEL_STORE_BIT) {
        memcpy(context->pack, entry->pack, sizeof(context->pack));
        memcpy(context->unpack, entry->unpack, sizeof(context->unpack));
    }
    if (entry->mask & GL_CLIENT_VERTEX_ARRAY_BIT) {
        context->vertex_array = entry->arrays[0];
        context->colour_array = entry->arrays[1];
        context->normal_array = entry->arrays[2];
        context->tex_array = entry->arrays[3];
        context->index_array = entry->arrays[4];
        context->edge_flag_array = entry->arrays[5];
    }
}

/* ------------------------------------------------------------------------
 * Evaluators (section 5.1)
 * ------------------------------------------------------------------------ */

/* Slot order of the maps, as their targets run: GL_MAP1_COLOR_4 + slot. */
enum { SXGL_MAP_COLOUR, SXGL_MAP_INDEX, SXGL_MAP_NORMAL, SXGL_MAP_TEX1, SXGL_MAP_TEX2, SXGL_MAP_TEX3, SXGL_MAP_TEX4,
    SXGL_MAP_VERTEX3, SXGL_MAP_VERTEX4 };
static const int k_sxgl_map_size[SXGL_MAPS] = {4, 1, 3, 1, 2, 3, 4, 3, 4};
/* What an undefined map evaluates to: its one control point. */
static const float k_sxgl_map_initial[SXGL_MAPS][4] = {{1, 1, 1, 1}, {1, 0, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 0},
    {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 1}, {0, 0, 0, 0}, {0, 0, 0, 1}};

/* The map a target names, and whether it is 1D or 2D; -1 for no map. */
static int sxgl_map_slot(GLenum target, int* dimensions)
{
    if (target >= GL_MAP1_COLOR_4 && target <= GL_MAP1_VERTEX_4) {
        *dimensions = 1;
        return (int)(target - GL_MAP1_COLOR_4);
    }
    if (target >= GL_MAP2_COLOR_4 && target <= GL_MAP2_VERTEX_4) {
        *dimensions = 2;
        return (int)(target - GL_MAP2_COLOR_4);
    }
    return -1;
}

static void sxgl_maps_free(struct sxgl_context* context)
{
    int dimension, slot;

    for (dimension = 0; dimension < 2; ++dimension) {
        for (slot = 0; slot < SXGL_MAPS; ++slot) {
            free(context->maps[dimension][slot].points);
            context->maps[dimension][slot].points = 0;
        }
    }
}

/* Validates and stores a map; `point(i, j, c)` reads the caller's control
 * points, i along u and j along v. */
static void sxgl_define_map(GLenum target, float u1, float u2, GLint ustride, GLint uorder, float v1, float v2,
    GLint vstride, GLint vorder, const float* fpoints, const double* dpoints, int want, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    struct sxgl_map* map;
    float* points;
    int dimensions = 0;
    int slot = sxgl_map_slot(target, &dimensions);
    int size, i, j, c;

    if (context == 0) {
        return;
    }
    if (slot < 0 || dimensions != want) {
        sxgl_raise(context, GL_INVALID_ENUM, call, "not a map target");
        return;
    }
    size = k_sxgl_map_size[slot];
    if (u1 == u2 || (want == 2 && v1 == v2)) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "an empty domain");
        return;
    }
    if (ustride < size || (want == 2 && vstride < size)) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "a stride shorter than a point");
        return;
    }
    if (uorder < 1 || uorder > SXGL_MAX_EVAL_ORDER || vorder < 1 || vorder > SXGL_MAX_EVAL_ORDER) {
        sxgl_raise(context, GL_INVALID_VALUE, call, "an order outside 1 to GL_MAX_EVAL_ORDER");
        return;
    }
    if (fpoints == 0 && dpoints == 0) {
        return;
    }
    points = (float*)malloc((size_t)uorder * (size_t)vorder * (size_t)size * sizeof(float));
    if (points == 0) {
        sxgl_raise(context, GL_OUT_OF_MEMORY, call, "the control points");
        return;
    }
    for (i = 0; i < uorder; ++i) {
        for (j = 0; j < vorder; ++j) {
            for (c = 0; c < size; ++c) {
                size_t at = (size_t)i * (size_t)ustride + (size_t)j * (size_t)vstride + (size_t)c;
                points[((size_t)i * (size_t)vorder + (size_t)j) * (size_t)size + (size_t)c] =
                    fpoints != 0 ? fpoints[at] : (float)dpoints[at];
            }
        }
    }
    map = &context->maps[dimensions - 1][slot];
    free(map->points);
    map->points = points;
    map->order[0] = uorder;
    map->order[1] = vorder;
    map->domain[0] = u1;
    map->domain[1] = u2;
    map->domain[2] = want == 2 ? v1 : 0.0f;
    map->domain[3] = want == 2 ? v2 : 1.0f;
}

/* A list keeps the points packed, as floats, `size` apart along v and
 * `size * vorder` along u; it records nothing it could not read. */
static void sxgl_save_map(GLenum target, float u1, float u2, GLint ustride, GLint uorder, float v1, float v2,
    GLint vstride, GLint vorder, const float* fpoints, const double* dpoints, int want)
{
    int dimensions = 0;
    int slot = sxgl_map_slot(target, &dimensions);
    int size = slot >= 0 ? k_sxgl_map_size[slot] : 0;
    int valid = slot >= 0 && dimensions == want && uorder >= 1 && uorder <= SXGL_MAX_EVAL_ORDER && vorder >= 1 &&
        vorder <= SXGL_MAX_EVAL_ORDER && ustride >= size && (want == 1 || vstride >= size) &&
        (fpoints != 0 || dpoints != 0);
    size_t count = valid ? (size_t)uorder * (size_t)vorder * (size_t)size : 0u;
    float* packed = count != 0 ? (float*)malloc(count * sizeof(float)) : 0;
    int i, j, c;

    for (i = 0; packed != 0 && i < uorder; ++i) {
        for (j = 0; j < vorder; ++j) {
            for (c = 0; c < size; ++c) {
                size_t at = (size_t)i * (size_t)ustride + (size_t)j * (size_t)vstride + (size_t)c;
                packed[((size_t)i * (size_t)vorder + (size_t)j) * (size_t)size + (size_t)c] =
                    fpoints != 0 ? fpoints[at] : (float)dpoints[at];
            }
        }
    }
    if (valid && packed == 0) {
        g_sxgl_current->lists.out_of_memory = 1;
        return;
    }
    if (want == 1) {
        sxgl_list_record(&g_sxgl_current->lists, SXGL_OP_glMap1f, "uddiib", (unsigned)target, (double)u1, (double)u2,
            (unsigned)(valid ? size : ustride), (unsigned)uorder, (const void*)packed, count * sizeof(float));
    } else {
        sxgl_list_record(&g_sxgl_current->lists, SXGL_OP_glMap2f, "uddiiddiib", (unsigned)target, (double)u1,
            (double)u2, (unsigned)(valid ? size * vorder : ustride), (unsigned)uorder, (double)v1, (double)v2,
            (unsigned)(valid ? size : vstride), (unsigned)vorder, (const void*)packed, count * sizeof(float));
    }
    free(packed);
}

void glMap1f(GLenum target, GLfloat u1, GLfloat u2, GLint stride, GLint order, const GLfloat* points)
{
    if (sxgl_recording()) {
        sxgl_save_map(target, u1, u2, stride, order, 0.0f, 1.0f, 0, 1, points, 0, 1);
        return;
    }
    sxgl_define_map(target, u1, u2, stride, order, 0.0f, 1.0f, 0, 1, points, 0, 1, "glMap1f");
}

void glMap1d(GLenum target, GLdouble u1, GLdouble u2, GLint stride, GLint order, const GLdouble* points)
{
    if (sxgl_recording()) {
        sxgl_save_map(target, (float)u1, (float)u2, stride, order, 0.0f, 1.0f, 0, 1, 0, points, 1);
        return;
    }
    sxgl_define_map(target, (float)u1, (float)u2, stride, order, 0.0f, 1.0f, 0, 1, 0, points, 1, "glMap1d");
}

void glMap2f(GLenum target, GLfloat u1, GLfloat u2, GLint ustride, GLint uorder, GLfloat v1, GLfloat v2,
    GLint vstride, GLint vorder, const GLfloat* points)
{
    if (sxgl_recording()) {
        sxgl_save_map(target, u1, u2, ustride, uorder, v1, v2, vstride, vorder, points, 0, 2);
        return;
    }
    sxgl_define_map(target, u1, u2, ustride, uorder, v1, v2, vstride, vorder, points, 0, 2, "glMap2f");
}

void glMap2d(GLenum target, GLdouble u1, GLdouble u2, GLint ustride, GLint uorder, GLdouble v1, GLdouble v2,
    GLint vstride, GLint vorder, const GLdouble* points)
{
    if (sxgl_recording()) {
        sxgl_save_map(target, (float)u1, (float)u2, ustride, uorder, (float)v1, (float)v2, vstride, vorder, 0,
            points, 2);
        return;
    }
    sxgl_define_map(target, (float)u1, (float)u2, ustride, uorder, (float)v1, (float)v2, vstride, vorder, 0, points,
        2, "glMap2d");
}

/* What glGetMap answers, as floats; the count, or 0 after an error. */
static int sxgl_get_map(GLenum target, GLenum query, float* out, size_t room, const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);
    const struct sxgl_map* map;
    int dimensions = 0;
    int slot = sxgl_map_slot(target, &dimensions);
    size_t count, index;

    if (context == 0) {
        return 0;
    }
    if (slot < 0 || (query != GL_COEFF && query != GL_ORDER && query != GL_DOMAIN)) {
        sxgl_raise(context, GL_INVALID_ENUM, call, 0);
        return 0;
    }
    map = &context->maps[dimensions - 1][slot];
    if (query == GL_ORDER) {
        out[0] = (float)map->order[0];
        out[1] = (float)map->order[1];
        return dimensions;
    }
    if (query == GL_DOMAIN) {
        memcpy(out, map->domain, 4 * sizeof(float));
        return 2 * dimensions;
    }
    count = (size_t)map->order[0] * (size_t)map->order[1] * (size_t)k_sxgl_map_size[slot];
    for (index = 0; index < count && index < room; ++index) {
        out[index] = map->points != 0 ? map->points[index] : k_sxgl_map_initial[slot][index];
    }
    return (int)count;
}

#define SXGL_MAP_ROOM (SXGL_MAX_EVAL_ORDER * SXGL_MAX_EVAL_ORDER * 4)

void glGetMapfv(GLenum target, GLenum query, GLfloat* v)
{
    static float values[SXGL_MAP_ROOM];
    int count = sxgl_get_map(target, query, values, SXGL_MAP_ROOM, "glGetMapfv");

    if (count > 0) {
        memcpy(v, values, (size_t)count * sizeof(float));
    }
}

void glGetMapdv(GLenum target, GLenum query, GLdouble* v)
{
    static float values[SXGL_MAP_ROOM];
    int count = sxgl_get_map(target, query, values, SXGL_MAP_ROOM, "glGetMapdv");
    int index;

    for (index = 0; index < count; ++index) {
        v[index] = (GLdouble)values[index];
    }
}

void glGetMapiv(GLenum target, GLenum query, GLint* v)
{
    static float values[SXGL_MAP_ROOM];
    int count = sxgl_get_map(target, query, values, SXGL_MAP_ROOM, "glGetMapiv");
    int index;

    for (index = 0; index < count; ++index) {
        v[index] = (GLint)lroundf(values[index]);
    }
}

/* The Bezier curve of `order` points `stride` floats apart, each of `size`
 * floats, at t (de Casteljau), and its derivative in t when asked. */
static void sxgl_bezier(const float* points, int order, int stride, int size, float t, float* out, float* derivative)
{
    float work[SXGL_MAX_EVAL_ORDER][4];
    int level, i, c;

    for (i = 0; i < order; ++i) {
        for (c = 0; c < size; ++c) {
            work[i][c] = points[i * stride + c];
        }
    }
    for (c = 0; c < size && derivative != 0; ++c) {
        derivative[c] = 0.0f;
    }
    for (level = order - 1; level >= 1; --level) {
        if (level == 1 && derivative != 0) {
            /* The last two points' difference, times the degree. */
            for (c = 0; c < size; ++c) {
                derivative[c] = (float)(order - 1) * (work[1][c] - work[0][c]);
            }
        }
        for (i = 0; i < level; ++i) {
            for (c = 0; c < size; ++c) {
                work[i][c] += t * (work[i + 1][c] - work[i][c]);
            }
        }
    }
    for (c = 0; c < size; ++c) {
        out[c] = work[0][c];
    }
}

/* A map at (u, v), with its partial derivatives in u and v when asked. */
static void sxgl_map_at(const struct sxgl_map* map, int slot, int dimensions, float u, float v, float out[4],
    float du[4], float dv[4])
{
    int size = k_sxgl_map_size[slot];
    float s = (u - map->domain[0]) / (map->domain[1] - map->domain[0]);
    float t = (v - map->domain[2]) / (map->domain[3] - map->domain[2]);
    int c;

    if (map->points == 0) {
        for (c = 0; c < 4; ++c) {
            out[c] = k_sxgl_map_initial[slot][c];
            if (du != 0) {
                du[c] = 0.0f;
                dv[c] = 0.0f;
            }
        }
        return;
    }
    if (dimensions == 1) {
        sxgl_bezier(map->points, map->order[0], size, size, s, out, 0);
        return;
    }
    {
        /* Each row along v first, then the rows along u. */
        float rows[SXGL_MAX_EVAL_ORDER][4];
        float row_slopes[SXGL_MAX_EVAL_ORDER][4];
        int i;

        for (i = 0; i < map->order[0]; ++i) {
            sxgl_bezier(map->points + (size_t)i * (size_t)map->order[1] * (size_t)size, map->order[1], size, size, t,
                rows[i], du != 0 ? row_slopes[i] : 0);
        }
        sxgl_bezier(&rows[0][0], map->order[0], 4, size, s, out, du);
        if (du != 0) {
            sxgl_bezier(&row_slopes[0][0], map->order[0], 4, size, s, dv, 0);
            for (c = 0; c < size; ++c) {
                du[c] /= map->domain[1] - map->domain[0];
                dv[c] /= map->domain[3] - map->domain[2];
            }
        }
    }
}

/* glEvalCoord: the enabled maps' values stand in for the current ones for
 * one vertex, which they do not change (section 5.1). The highest-dimension
 * texture and vertex maps win. */
static void sxgl_eval(struct sxgl_context* context, int dimensions, float u, float v)
{
    const struct sxgl_map* maps = context->maps[dimensions - 1];
    const int* enabled = context->map_enabled[dimensions - 1];
    float colour[4], normal[3], tex[4], index = context->current_index;
    float value[4], du[4], dv[4];
    int vertex_slot = enabled[SXGL_MAP_VERTEX4] ? SXGL_MAP_VERTEX4 : enabled[SXGL_MAP_VERTEX3] ? SXGL_MAP_VERTEX3 : -1;
    int slot, c;

    memcpy(colour, context->current_colour, sizeof(colour));
    memcpy(normal, context->current_normal, sizeof(normal));
    memcpy(tex, context->current_tex, sizeof(tex));
    if (enabled[SXGL_MAP_COLOUR]) {
        sxgl_map_at(&maps[SXGL_MAP_COLOUR], SXGL_MAP_COLOUR, dimensions, u, v, context->current_colour, 0, 0);
        sxgl_track_colour(context);
    }
    if (enabled[SXGL_MAP_INDEX]) {
        sxgl_map_at(&maps[SXGL_MAP_INDEX], SXGL_MAP_INDEX, dimensions, u, v, value, 0, 0);
        context->current_index = value[0];
    }
    if (dimensions == 2 && context->auto_normal && vertex_slot >= 0) {
        float p[4];
        sxgl_map_at(&maps[vertex_slot], vertex_slot, 2, u, v, p, du, dv);
        if (vertex_slot == SXGL_MAP_VERTEX4) {
            /* The derivatives of p / w, times w squared. */
            for (c = 0; c < 3; ++c) {
                du[c] = du[c] * p[3] - p[c] * du[3];
                dv[c] = dv[c] * p[3] - p[c] * dv[3];
            }
        }
        {
            float n[3] = {du[1] * dv[2] - du[2] * dv[1], du[2] * dv[0] - du[0] * dv[2], du[0] * dv[1] - du[1] * dv[0]};
            float length = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            for (c = 0; c < 3; ++c) {
                context->current_normal[c] = length > 0.0f ? n[c] / length : n[c];
            }
        }
    } else if (enabled[SXGL_MAP_NORMAL]) {
        sxgl_map_at(&maps[SXGL_MAP_NORMAL], SXGL_MAP_NORMAL, dimensions, u, v, value, 0, 0);
        memcpy(context->current_normal, value, sizeof(context->current_normal));
    }
    for (slot = SXGL_MAP_TEX4; slot >= SXGL_MAP_TEX1; --slot) {
        if (enabled[slot]) {
            float coordinates[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            sxgl_map_at(&maps[slot], slot, dimensions, u, v, value, 0, 0);
            memcpy(coordinates, value, (size_t)k_sxgl_map_size[slot] * sizeof(float));
            memcpy(context->current_tex, coordinates, sizeof(coordinates));
            break;
        }
    }
    if (vertex_slot >= 0) {
        sxgl_map_at(&maps[vertex_slot], vertex_slot, dimensions, u, v, value, 0, 0);
        if (!context->inside_begin) {
            sxgl_raise(context, GL_INVALID_OPERATION, "glEvalCoord", "outside glBegin/glEnd");
        } else {
            sxgl_vertex4(context, value[0], value[1], value[2], vertex_slot == SXGL_MAP_VERTEX4 ? value[3] : 1.0f);
        }
    }
    memcpy(context->current_colour, colour, sizeof(colour));
    memcpy(context->current_normal, normal, sizeof(normal));
    memcpy(context->current_tex, tex, sizeof(tex));
    context->current_index = index;
    if (enabled[SXGL_MAP_COLOUR]) {
        sxgl_track_colour(context);
    }
}

void glEvalCoord1d(GLdouble u)
{
    SXGL_SAVE(glEvalCoord1d, "d", (double)u);
    if (g_sxgl_current != 0) {
        sxgl_eval(g_sxgl_current, 1, (float)u, 0.0f);
    }
}

void glEvalCoord2d(GLdouble u, GLdouble v)
{
    SXGL_SAVE(glEvalCoord2d, "dd", (double)u, (double)v);
    if (g_sxgl_current != 0) {
        sxgl_eval(g_sxgl_current, 2, (float)u, (float)v);
    }
}

void glEvalCoord1f(GLfloat u)
{
    glEvalCoord1d(u);
}

void glEvalCoord1fv(const GLfloat* u)
{
    glEvalCoord1d(u[0]);
}

void glEvalCoord1dv(const GLdouble* u)
{
    glEvalCoord1d(u[0]);
}

void glEvalCoord2f(GLfloat u, GLfloat v)
{
    glEvalCoord2d(u, v);
}

void glEvalCoord2fv(const GLfloat* u)
{
    glEvalCoord2d(u[0], u[1]);
}

void glEvalCoord2dv(const GLdouble* u)
{
    glEvalCoord2d(u[0], u[1]);
}

void glMapGrid1d(GLint un, GLdouble u1, GLdouble u2)
{
    SXGL_SAVE(glMapGrid1d, "udd", (unsigned)un, (double)u1, (double)u2);
    struct sxgl_context* context = sxgl_enter("glMapGrid1");

    if (context == 0) {
        return;
    }
    if (un <= 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glMapGrid1", "no segments");
        return;
    }
    context->grid_segments[0] = un;
    context->grid1_domain[0] = (float)u1;
    context->grid1_domain[1] = (float)u2;
}

void glMapGrid1f(GLint un, GLfloat u1, GLfloat u2)
{
    glMapGrid1d(un, u1, u2);
}

void glMapGrid2d(GLint un, GLdouble u1, GLdouble u2, GLint vn, GLdouble v1, GLdouble v2)
{
    SXGL_SAVE(glMapGrid2d, "uddudd", (unsigned)un, (double)u1, (double)u2, (unsigned)vn, (double)v1, (double)v2);
    struct sxgl_context* context = sxgl_enter("glMapGrid2");

    if (context == 0) {
        return;
    }
    if (un <= 0 || vn <= 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glMapGrid2", "no segments");
        return;
    }
    context->grid_segments[1] = un;
    context->grid_segments[2] = vn;
    context->grid2_domain[0] = (float)u1;
    context->grid2_domain[1] = (float)u2;
    context->grid2_domain[2] = (float)v1;
    context->grid2_domain[3] = (float)v2;
}

void glMapGrid2f(GLint un, GLfloat u1, GLfloat u2, GLint vn, GLfloat v1, GLfloat v2)
{
    glMapGrid2d(un, u1, u2, vn, v1, v2);
}

/* Grid point i of n from a to b, b itself at n. */
static float sxgl_grid(int i, int n, float a, float b)
{
    return i == n ? b : a + (float)i * (b - a) / (float)n;
}

static void sxgl_eval_point2(struct sxgl_context* context, int i, int j)
{
    sxgl_eval(context, 2, sxgl_grid(i, context->grid_segments[1], context->grid2_domain[0], context->grid2_domain[1]),
        sxgl_grid(j, context->grid_segments[2], context->grid2_domain[2], context->grid2_domain[3]));
}

void glEvalPoint1(GLint i)
{
    SXGL_SAVE(glEvalPoint1, "u", (unsigned)i);
    struct sxgl_context* context = g_sxgl_current;

    if (context != 0) {
        sxgl_eval(context, 1, sxgl_grid(i, context->grid_segments[0], context->grid1_domain[0],
            context->grid1_domain[1]), 0.0f);
    }
}

void glEvalPoint2(GLint i, GLint j)
{
    SXGL_SAVE(glEvalPoint2, "uu", (unsigned)i, (unsigned)j);
    if (g_sxgl_current != 0) {
        sxgl_eval_point2(g_sxgl_current, i, j);
    }
}

void glEvalMesh1(GLenum mode, GLint i1, GLint i2)
{
    SXGL_SAVE(glEvalMesh1, "uuu", (unsigned)mode, (unsigned)i1, (unsigned)i2);
    struct sxgl_context* context = sxgl_enter("glEvalMesh1");
    int i;

    if (context == 0) {
        return;
    }
    if (mode != GL_POINT && mode != GL_LINE) {
        sxgl_raise(context, GL_INVALID_ENUM, "glEvalMesh1", 0);
        return;
    }
    glBegin(mode == GL_POINT ? GL_POINTS : GL_LINE_STRIP);
    for (i = i1; i <= i2; ++i) {
        sxgl_eval(context, 1, sxgl_grid(i, context->grid_segments[0], context->grid1_domain[0],
            context->grid1_domain[1]), 0.0f);
    }
    glEnd();
}

void glEvalMesh2(GLenum mode, GLint i1, GLint i2, GLint j1, GLint j2)
{
    SXGL_SAVE(glEvalMesh2, "uuuuu", (unsigned)mode, (unsigned)i1, (unsigned)i2, (unsigned)j1, (unsigned)j2);
    struct sxgl_context* context = sxgl_enter("glEvalMesh2");
    int i, j;

    if (context == 0) {
        return;
    }
    if (mode != GL_POINT && mode != GL_LINE && mode != GL_FILL) {
        sxgl_raise(context, GL_INVALID_ENUM, "glEvalMesh2", 0);
        return;
    }
    if (mode == GL_FILL) {
        for (i = i1; i < i2; ++i) {
            glBegin(GL_QUAD_STRIP);
            for (j = j1; j <= j2; ++j) {
                sxgl_eval_point2(context, i, j);
                sxgl_eval_point2(context, i + 1, j);
            }
            glEnd();
        }
    } else if (mode == GL_LINE) {
        for (i = i1; i <= i2; ++i) {
            glBegin(GL_LINE_STRIP);
            for (j = j1; j <= j2; ++j) {
                sxgl_eval_point2(context, i, j);
            }
            glEnd();
        }
        for (j = j1; j <= j2; ++j) {
            glBegin(GL_LINE_STRIP);
            for (i = i1; i <= i2; ++i) {
                sxgl_eval_point2(context, i, j);
            }
            glEnd();
        }
    } else {
        glBegin(GL_POINTS);
        for (i = i1; i <= i2; ++i) {
            for (j = j1; j <= j2; ++j) {
                sxgl_eval_point2(context, i, j);
            }
        }
        glEnd();
    }
}

/* ------------------------------------------------------------------------
 * Selection and feedback (sections 5.2 and 5.3)
 * ------------------------------------------------------------------------ */

/* In both modes primitives go through transform, clipping and culling as
 * ever and stop where rasterization would begin: sxgl_draw_point,
 * sxgl_draw_line and sxgl_draw_polygon hand them here instead, and nothing
 * reaches the framebuffer or the GPU. */

static void sxgl_select_write(struct sxgl_context* context, GLuint value)
{
    if (context->select_count < context->select_size) {
        context->select_buffer[context->select_count] = value;
    }
    context->select_count += 1;
}

static GLuint sxgl_select_depth(float z)
{
    double scaled = (double)sxgl_clamp01(z) * 4294967295.0;
    return (GLuint)(scaled + 0.5);
}

/* The hit record for the names on the stack, if a primitive hit since the
 * stack last changed. */
static void sxgl_select_flush(struct sxgl_context* context)
{
    int index;

    if (!context->select_hit) {
        return;
    }
    sxgl_select_write(context, (GLuint)context->name_depth);
    sxgl_select_write(context, sxgl_select_depth(context->select_min));
    sxgl_select_write(context, sxgl_select_depth(context->select_max));
    for (index = 0; index < context->name_depth; ++index) {
        sxgl_select_write(context, context->name_stack[index]);
    }
    context->select_hits += 1;
    context->select_hit = 0;
    context->select_min = 1.0f;
    context->select_max = 0.0f;
}

static void sxgl_select_hit(struct sxgl_context* context, float z)
{
    context->select_hit = 1;
    context->select_min = z < context->select_min ? z : context->select_min;
    context->select_max = z > context->select_max ? z : context->select_max;
}

static void sxgl_feedback_value(struct sxgl_context* context, float value)
{
    if (context->feedback_count < context->feedback_size) {
        context->feedback_buffer[context->feedback_count] = value;
    }
    context->feedback_count += 1;
}

/* A vertex as the feedback type has it: window x, y (GL's, up) and z, clip
 * w, the colour and the texture coordinates. */
static void sxgl_feedback_vertex(struct sxgl_context* context, float x, float y, float z, float w,
    const float colour[4], const float tex[4])
{
    GLenum type = context->feedback_type;
    int index;

    sxgl_feedback_value(context, x);
    sxgl_feedback_value(context, y);
    if (type != GL_2D) {
        sxgl_feedback_value(context, z);
    }
    if (type == GL_4D_COLOR_TEXTURE) {
        sxgl_feedback_value(context, w);
    }
    if (type == GL_3D_COLOR || type == GL_3D_COLOR_TEXTURE || type == GL_4D_COLOR_TEXTURE) {
        for (index = 0; index < 4; ++index) {
            sxgl_feedback_value(context, sxgl_clamp01(colour[index]));
        }
    }
    if (type == GL_3D_COLOR_TEXTURE || type == GL_4D_COLOR_TEXTURE) {
        for (index = 0; index < 4; ++index) {
            sxgl_feedback_value(context, tex[index]);
        }
    }
}

/* A clipped vertex of a point, line or polygon. */
static void sxgl_feedback_clipped(struct sxgl_context* context, const struct sxgl_vertex* vertex)
{
    struct sxgl_window_vertex window;

    sxgl_to_window(context, vertex, &window, 0);
    if (context->render_mode == GL_SELECT) {
        sxgl_select_hit(context, window.z);
    } else {
        sxgl_feedback_vertex(context, window.x, window.y, window.z, vertex->clip[3], vertex->colour, vertex->tex);
    }
}

static void sxgl_feedback_point(struct sxgl_context* context, const struct sxgl_vertex* vertex)
{
    if (context->render_mode == GL_FEEDBACK) {
        sxgl_feedback_value(context, (float)GL_POINT_TOKEN);
    }
    sxgl_feedback_clipped(context, vertex);
}

static void sxgl_feedback_line(struct sxgl_context* context, const struct sxgl_vertex* a, const struct sxgl_vertex* b)
{
    if (context->render_mode == GL_FEEDBACK) {
        /* The first segment after the stipple restarts says so. */
        int reset = context->feedback_reset || context->primitive == GL_LINES;
        sxgl_feedback_value(context, (float)(reset ? GL_LINE_RESET_TOKEN : GL_LINE_TOKEN));
    }
    context->feedback_reset = 0;
    sxgl_feedback_clipped(context, a);
    sxgl_feedback_clipped(context, b);
}

static void sxgl_feedback_polygon(struct sxgl_context* context, const struct sxgl_vertex* vertices, int count)
{
    int index;

    if (context->render_mode == GL_FEEDBACK) {
        sxgl_feedback_value(context, (float)GL_POLYGON_TOKEN);
        sxgl_feedback_value(context, (float)count);
    }
    for (index = 0; index < count; ++index) {
        sxgl_feedback_clipped(context, &vertices[index]);
    }
}

/* glBitmap, glDrawPixels and glCopyPixels outside GL_RENDER: a token and the
 * raster position in feedback, nothing in selection. */
static void sxgl_feedback_pixels(struct sxgl_context* context, GLenum token)
{
    if (context->render_mode != GL_FEEDBACK || !context->raster.valid) {
        return;
    }
    sxgl_feedback_value(context, (float)token);
    sxgl_feedback_vertex(context, context->raster.position[0], context->raster.position[1],
        context->raster.position[2], context->raster.position[3], context->raster.colour, context->raster.tex);
}

GLint glRenderMode(GLenum mode)
{
    struct sxgl_context* context = sxgl_enter("glRenderMode");
    GLint result = 0;

    if (context == 0) {
        return 0;
    }
    if (mode != GL_RENDER && mode != GL_SELECT && mode != GL_FEEDBACK) {
        sxgl_raise(context, GL_INVALID_ENUM, "glRenderMode", 0);
        return 0;
    }
    if (mode == GL_SELECT && context->select_buffer == 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glRenderMode", "no selection buffer");
        return 0;
    }
    if (mode == GL_FEEDBACK && context->feedback_buffer == 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glRenderMode", "no feedback buffer");
        return 0;
    }
    /* What the mode being left made: hit records, or feedback values; -1
     * when they did not fit. */
    if (context->render_mode == GL_SELECT) {
        sxgl_select_flush(context);
        result = context->select_count > context->select_size ? -1 : (GLint)context->select_hits;
    } else if (context->render_mode == GL_FEEDBACK) {
        result = context->feedback_count > context->feedback_size ? -1 : (GLint)context->feedback_count;
    }
    context->render_mode = mode;
    context->select_count = 0;
    context->select_hits = 0;
    context->select_hit = 0;
    context->select_min = 1.0f;
    context->select_max = 0.0f;
    context->name_depth = 0;
    context->feedback_count = 0;
    return result;
}

void glSelectBuffer(GLsizei size, GLuint* buffer)
{
    struct sxgl_context* context = sxgl_enter("glSelectBuffer");

    if (context == 0) {
        return;
    }
    if (context->render_mode == GL_SELECT) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glSelectBuffer", "in selection mode");
        return;
    }
    if (size < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glSelectBuffer", 0);
        return;
    }
    context->select_buffer = buffer;
    context->select_size = (size_t)size;
}

void glFeedbackBuffer(GLsizei size, GLenum type, GLfloat* buffer)
{
    struct sxgl_context* context = sxgl_enter("glFeedbackBuffer");

    if (context == 0) {
        return;
    }
    if (context->render_mode == GL_FEEDBACK) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glFeedbackBuffer", "in feedback mode");
        return;
    }
    if (type != GL_2D && type != GL_3D && type != GL_3D_COLOR && type != GL_3D_COLOR_TEXTURE &&
        type != GL_4D_COLOR_TEXTURE) {
        sxgl_raise(context, GL_INVALID_ENUM, "glFeedbackBuffer", 0);
        return;
    }
    if (size < 0) {
        sxgl_raise(context, GL_INVALID_VALUE, "glFeedbackBuffer", 0);
        return;
    }
    context->feedback_buffer = buffer;
    context->feedback_size = (size_t)size;
    context->feedback_type = type;
}

/* The name stack: outside selection mode the commands do nothing. */
static struct sxgl_context* sxgl_enter_names(const char* call)
{
    struct sxgl_context* context = sxgl_enter(call);

    if (context == 0 || context->render_mode != GL_SELECT) {
        return 0;
    }
    sxgl_select_flush(context);
    return context;
}

void glInitNames(void)
{
    SXGL_SAVE(glInitNames, "");
    struct sxgl_context* context = sxgl_enter_names("glInitNames");

    if (context != 0) {
        context->name_depth = 0;
    }
}

void glLoadName(GLuint name)
{
    SXGL_SAVE(glLoadName, "u", (unsigned)name);
    struct sxgl_context* context = sxgl_enter_names("glLoadName");

    if (context == 0) {
        return;
    }
    if (context->name_depth == 0) {
        sxgl_raise(context, GL_INVALID_OPERATION, "glLoadName", "the name stack is empty");
        return;
    }
    context->name_stack[context->name_depth - 1] = name;
}

void glPushName(GLuint name)
{
    SXGL_SAVE(glPushName, "u", (unsigned)name);
    struct sxgl_context* context = sxgl_enter_names("glPushName");

    if (context == 0) {
        return;
    }
    if (context->name_depth == SXGL_MAX_NAME_STACK) {
        sxgl_raise(context, GL_STACK_OVERFLOW, "glPushName", 0);
        return;
    }
    context->name_stack[context->name_depth++] = name;
}

void glPopName(void)
{
    SXGL_SAVE(glPopName, "");
    struct sxgl_context* context = sxgl_enter_names("glPopName");

    if (context == 0) {
        return;
    }
    if (context->name_depth == 0) {
        sxgl_raise(context, GL_STACK_UNDERFLOW, "glPopName", 0);
        return;
    }
    context->name_depth -= 1;
}

void glPassThrough(GLfloat token)
{
    SXGL_SAVE(glPassThrough, "d", (double)token);
    struct sxgl_context* context = sxgl_enter("glPassThrough");

    if (context == 0 || context->render_mode != GL_FEEDBACK) {
        return;
    }
    sxgl_feedback_value(context, (float)GL_PASS_THROUGH_TOKEN);
    sxgl_feedback_value(context, token);
}
