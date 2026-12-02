/* SxGL's GPU backend: an encoder for the virgl command stream
 * (docs/roadmaps/open/VIRGL_ROADMAP.md, phase 4).
 *
 * One virgl context per SxGL context, with three resources: the colour render
 * target (backed by a section the readback lands in), a host-only depth
 * buffer, and a vertex buffer (backed by a section SxGL writes vertices into).
 *
 * Triangles are queued, not drawn: the vertices go into the vertex section and
 * the commands into a buffer. A run of triangles under one state is one
 * DRAW_VBO. A flush sends the vertices (TRANSFER_TO_HOST) and then the commands
 * (SUBMIT), both synchronous, so the vertex section and the command buffer are
 * free again as soon as the flush returns. Bound state survives a flush: the
 * host context keeps it.
 *
 * The render target is stored top row first, like the caller's bitmap: the
 * viewport flips y, and the scissor rectangle is given top-down with it.
 */

#include "sxgl_gpu.h"

#include <stdlib.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "sxgfx/virgl_protocol.h"

#define SXGL_GPU_COMMAND_DWORDS (SAVANXP_GPU_3D_MAX_SUBMIT_BYTES / 4u)
/* Room left for the draw that closes the open run, which a flush appends. */
#define SXGL_GPU_COMMAND_RESERVE (VIRGL_DRAW_VBO_SIZE + 1u)
#define SXGL_GPU_VERTEX_BUFFER_BYTES (1024u * 1024u)
/* position, colour, (s, t, coverage, lod or q), (fog colour rgb, fog factor) */
#define SXGL_GPU_VERTEX_FLOATS 16u
#define SXGL_GPU_VERTEX_STRIDE (SXGL_GPU_VERTEX_FLOATS * 4u)
#define SXGL_GPU_VERTEX_CAPACITY (SXGL_GPU_VERTEX_BUFFER_BYTES / SXGL_GPU_VERTEX_STRIDE)
/* What the host allocates for parsing a shader; ours are a few dozen tokens. */
#define SXGL_GPU_SHADER_TOKENS 300u

static const char k_vertex_shader[] =
    "VERT\n"
    "DCL IN[0]\n"
    "DCL IN[1]\n"
    "DCL IN[2]\n"
    "DCL IN[3]\n"
    "DCL OUT[0], POSITION\n"
    "DCL OUT[1], COLOR\n"
    "DCL OUT[2], GENERIC[0]\n"
    "DCL OUT[3], GENERIC[1]\n"
    "  0: MOV OUT[0], IN[0]\n"
    "  1: MOV OUT[1], IN[1]\n"
    "  2: MOV OUT[2], IN[2]\n"
    "  3: MOV OUT[3], IN[3]\n"
    "  4: END\n";

/* Fragment shaders, one per texture environment and fog, written the first
 * time a draw needs one. Colour, fog and texture coordinates are interpolated
 * with perspective, as the software rasterizer does, so what the frustum cuts
 * off a polygon does not change what is left. The arithmetic follows
 * the software spans: MODULATE multiplies, REPLACE takes the texel, DECAL
 * blends the texel's colour in by its alpha and keeps the fragment's alpha,
 * BLEND mixes the constant colour in by the texel's, channel by channel, the
 * environment rule says what of that the base format leaves alone,
 * and fog mixes the fog colour in by (1 - factor). GL_CLAMP is the sampler's
 * CLAMP_TO_BORDER with the coordinate clamped to [0, 1] first: the hosts'
 * own GL_CLAMP is GL_CLAMP_TO_EDGE in a core profile. The clamp would flatten
 * the derivatives that choose the level, so those are taken before it (TXD).
 * Its top is 1/128 of a texel short of 1 (CONST[1]): a GPU rounds the
 * coordinate to a fraction of a texel, and at 1 a nearest filter would take
 * the border colour. */
#define SXGL_GPU_ENV_NONE 0u
#define SXGL_GPU_ENV_MODULATE 1u
#define SXGL_GPU_ENV_REPLACE 2u
#define SXGL_GPU_ENV_DECAL 3u
#define SXGL_GPU_ENV_BLEND 4u
#define SXGL_GPU_FRAGMENT_VARIANTS 8192u /* the last bits: border texels, the stipple, coverage */
/* The fragment constants: CONST[0..15] for textures, [16..47] the stipple's
 * rows as two 16-bit halves, [48] how GPU rows map to GL's. */
#define SXGL_GPU_CONSTANTS 49u

struct sxgl_gpu_text {
    char text[6144];
    uint32_t length;
    unsigned line;
};

static void sxgl_gpu_text_add(struct sxgl_gpu_text* out, const char* text)
{
    while (*text != '\0' && out->length + 1u < sizeof(out->text)) {
        out->text[out->length++] = *text++;
    }
    out->text[out->length] = '\0';
}

/* An instruction, numbered the way TGSI text numbers them. */
static void sxgl_gpu_text_op(struct sxgl_gpu_text* out, const char* text)
{
    char label[8];
    unsigned line = out->line++;
    unsigned used = 0;

    label[used++] = ' ';
    label[used++] = ' ';
    if (line >= 100u) {
        label[used++] = (char)('0' + line / 100u);
    }
    if (line >= 10u) {
        label[used++] = (char)('0' + line / 10u % 10u);
    }
    label[used++] = (char)('0' + line % 10u);
    label[used++] = ':';
    label[used++] = ' ';
    label[used] = '\0';
    sxgl_gpu_text_add(out, label);
    sxgl_gpu_text_add(out, text);
    sxgl_gpu_text_add(out, "\n");
}

/* One level of the atlas into TEMP[dst]: the level in TEMP[7].<level>, the
 * coordinate in TEMP[2].xy, the filter's choice in TEMP[5].z. */
static void sxgl_gpu_atlas_level(struct sxgl_gpu_text* out, const char* level, const char* dst)
{
    static const char* const body[] = {
        "MOV TEMP[8], CONST[ADDR[0].x+5]",
        /* a = (s - floor(s) * repeat) * size */
        "FLR TEMP[9].xy, TEMP[2]",
        "MUL TEMP[9].xy, TEMP[9], CONST[4]",
        "ADD TEMP[9].xy, TEMP[2], -TEMP[9]",
        "MUL TEMP[9].xy, TEMP[9], TEMP[8].zwzw",
        /* within [edge / 2, size - max(edge / 2, a little)] */
        "MUL TEMP[10].xy, CONST[4].zwzw, IMM[1].xxxx",
        "MAX TEMP[9].xy, TEMP[9], TEMP[10]",
        "MAX TEMP[10].xy, TEMP[10], IMM[1].wwww",
        "ADD TEMP[10].xy, TEMP[8].zwzw, -TEMP[10]",
        "MIN TEMP[9].xy, TEMP[9], TEMP[10]",
        /* past the ring's first texel, at the level's place in the atlas */
        "ADD TEMP[9].xy, TEMP[9], TEMP[8].xyxy",
        "ADD TEMP[9].xy, TEMP[9], IMM[1].zzzz",
        "MUL TEMP[9].xy, TEMP[9], CONST[1].xyxy",
        "MOV TEMP[9].zw, IMM[0].xxxx",
        "TXL TEMP[11], TEMP[9], SAMP[0], 2D",
        "TXL TEMP[12], TEMP[9], SAMP[1], 2D",
    };
    char op[64];
    size_t index;
    size_t used = 0;
    const char* parts[3] = {"ARL ADDR[0].x, TEMP[7].", level, ""};

    for (index = 0; index < 2; ++index) {
        const char* part = parts[index];
        while (*part != '\0' && used + 1u < sizeof(op)) {
            op[used++] = *part++;
        }
    }
    op[used] = '\0';
    sxgl_gpu_text_op(out, op);
    for (index = 0; index < sizeof(body) / sizeof(body[0]); ++index) {
        sxgl_gpu_text_op(out, body[index]);
    }
    used = 0;
    parts[0] = "LRP ";
    parts[1] = dst;
    parts[2] = ", TEMP[5].zzzz, TEMP[12], TEMP[11]";
    for (index = 0; index < 3; ++index) {
        const char* part = parts[index];
        while (*part != '\0' && used + 1u < sizeof(op)) {
            op[used++] = *part++;
        }
    }
    op[used] = '\0';
    sxgl_gpu_text_op(out, op);
}

/* A texture with border texels, which no sampler takes: its levels sit in
 * one atlas, each inside its ring (sxgl_gpu_atlas), and the shader does what
 * the sampler would, as the software spans do: lambda from the derivatives,
 * the level or two levels the filter picks, the wrap, then two texels from
 * the atlas through a nearest and a linear sampler. The constants are
 * sxgl_gpu_atlas_constants'. */
static void sxgl_gpu_border_fetch(struct sxgl_gpu_text* out, int explicit_lod, int projective)
{
    static const char* const lambda[] = {
        "DDX TEMP[3], TEMP[2]",
        "DDY TEMP[4], TEMP[2]",
        "MUL TEMP[3].xy, TEMP[3], CONST[1].zwzw",
        "MUL TEMP[4].xy, TEMP[4], CONST[1].zwzw",
        "DP2 TEMP[3].x, TEMP[3], TEMP[3]",
        "DP2 TEMP[4].x, TEMP[4], TEMP[4]",
        "MAX TEMP[3].x, TEMP[3].xxxx, TEMP[4].xxxx",
        "LG2 TEMP[3].x, TEMP[3].xxxx",
        "MUL TEMP[5].x, TEMP[3].xxxx, IMM[1].xxxx",
    };
    static const char* const choice[] = {
        "MAX TEMP[5].x, TEMP[5].xxxx, IMM[2].xxxx",
        /* minification past c, and the filter that goes with it */
        "SGT TEMP[5].y, TEMP[5].xxxx, CONST[2].xxxx",
        "LRP TEMP[5].z, TEMP[5].yyyy, CONST[2].wwww, CONST[2].zzzz",
        /* the nearest level: ceil(lambda + 1/2) - 1 */
        "ADD TEMP[6].x, TEMP[5].xxxx, IMM[1].xxxx",
        "CEIL TEMP[6].x, TEMP[6].xxxx",
        "ADD TEMP[6].x, TEMP[6].xxxx, IMM[1].yyyy",
        /* or the two around lambda, the second weighed by its fraction
         * unless lambda is past the last level */
        "FLR TEMP[6].y, TEMP[5].xxxx",
        "ADD TEMP[6].z, TEMP[5].xxxx, -TEMP[6].yyyy",
        "SLT TEMP[6].w, TEMP[5].xxxx, CONST[2].yyyy",
        "MUL TEMP[6].z, TEMP[6].zzzz, TEMP[6].wwww",
        "MUL TEMP[7].x, TEMP[6].xxxx, CONST[3].xxxx",
        "MAD TEMP[7].x, TEMP[6].yyyy, CONST[3].yyyy, TEMP[7].xxxx",
        "MUL TEMP[7].x, TEMP[7].xxxx, TEMP[5].yyyy",
        "MAX TEMP[7].x, TEMP[7].xxxx, IMM[0].xxxx",
        "MIN TEMP[7].x, TEMP[7].xxxx, CONST[2].yyyy",
        "MUL TEMP[7].z, TEMP[6].zzzz, CONST[3].yyyy",
        "MUL TEMP[7].z, TEMP[7].zzzz, TEMP[5].yyyy",
        "ADD TEMP[7].y, TEMP[7].xxxx, IMM[1].zzzz",
        "MIN TEMP[7].y, TEMP[7].yyyy, CONST[2].yyyy",
    };
    size_t index;

    sxgl_gpu_text_op(out, "MOV TEMP[2], IN[1]");
    if (projective) {
        sxgl_gpu_text_op(out, "RCP TEMP[3].x, IN[1].wwww");
        sxgl_gpu_text_op(out, "MUL TEMP[2].xy, IN[1], TEMP[3].xxxx");
    }
    if (explicit_lod) {
        sxgl_gpu_text_op(out, "MOV TEMP[5].x, IN[1].wwww");
    } else {
        for (index = 0; index < sizeof(lambda) / sizeof(lambda[0]); ++index) {
            sxgl_gpu_text_op(out, lambda[index]);
        }
    }
    for (index = 0; index < sizeof(choice) / sizeof(choice[0]); ++index) {
        sxgl_gpu_text_op(out, choice[index]);
    }
    sxgl_gpu_atlas_level(out, "xxxx", "TEMP[1]");
    sxgl_gpu_atlas_level(out, "yyyy", "TEMP[13]");
    sxgl_gpu_text_op(out, "LRP TEMP[1], TEMP[7].zzzz, TEMP[13], TEMP[1]");
}

static void sxgl_gpu_fragment_text(struct sxgl_gpu_text* out, uint32_t env, int rule, int fog, int explicit_lod,
    int projective, uint32_t clamp, int border, int stipple, int coverage)
{
    static const char* const stipple_test[] = {
        /* the GL window pixel, modulo 32 */
        "FLR TEMP[14].xy, IN[POS]",
        "MAD TEMP[14].y, TEMP[14].yyyy, CONST[48].xxxx, CONST[48].yyyy",
        "MUL TEMP[15].xy, TEMP[14], IMM[3].xxxx",
        "FLR TEMP[15].xy, TEMP[15]",
        "MAD TEMP[14].xy, TEMP[15], -IMM[3].yyyy, TEMP[14]",
        /* the row's half that holds x, and x's bit in it */
        "ARL ADDR[0].x, TEMP[14].yyyy",
        "MOV TEMP[15], CONST[ADDR[0].x+16]",
        "SGE TEMP[14].z, TEMP[14].xxxx, IMM[3].zzzz",
        "LRP TEMP[15].x, TEMP[14].zzzz, TEMP[15].yyyy, TEMP[15].xxxx",
        "MAD TEMP[14].x, TEMP[14].zzzz, -IMM[3].zzzz, TEMP[14].xxxx",
        "EX2 TEMP[14].w, -TEMP[14].xxxx",
        "MUL TEMP[15].x, TEMP[15].xxxx, TEMP[14].wwww",
        "FLR TEMP[15].x, TEMP[15].xxxx",
        "MUL TEMP[15].y, TEMP[15].xxxx, IMM[1].xxxx",
        "FLR TEMP[15].y, TEMP[15].yyyy",
        "MAD TEMP[15].x, TEMP[15].yyyy, IMM[3].wwww, TEMP[15].xxxx",
        /* a clear bit discards the fragment */
        "ADD TEMP[15].x, TEMP[15].xxxx, -IMM[1].xxxx",
        "KILL_IF TEMP[15].xxxx",
    };
    /* GENERIC[0] holds the texture coordinates and, in z, the coverage. The
     * position follows the colour, GENERIC[0] and fog inputs. */
    int generic = env != SXGL_GPU_ENV_NONE || coverage;
    char position[8] = "IN[1]";
    size_t index;

    position[3] = (char)('1' + (generic ? 1 : 0) + (fog ? 1 : 0));
    memset(out, 0, sizeof(*out));
    sxgl_gpu_text_add(out, "FRAG\nPROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\nDCL IN[0], COLOR, PERSPECTIVE\n");
    if (generic) {
        sxgl_gpu_text_add(out, "DCL IN[1], GENERIC[0], PERSPECTIVE\n");
    }
    if (fog) {
        sxgl_gpu_text_add(out, generic ? "DCL IN[2], GENERIC[1], PERSPECTIVE\n" : "DCL IN[1], GENERIC[1], PERSPECTIVE\n");
    }
    if (stipple) {
        sxgl_gpu_text_add(out, "DCL ");
        sxgl_gpu_text_add(out, position);
        sxgl_gpu_text_add(out, ", POSITION\n");
    }
    sxgl_gpu_text_add(out, "DCL OUT[0], COLOR\n");
    if (env != SXGL_GPU_ENV_NONE) {
        sxgl_gpu_text_add(out, "DCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\n");
    }
    if (border) {
        sxgl_gpu_text_add(out, "DCL SAMP[1]\nDCL SVIEW[1], 2D, FLOAT\n");
    }
    if (stipple) {
        sxgl_gpu_text_add(out, "DCL CONST[0..48]\n");
    } else if (border) {
        sxgl_gpu_text_add(out, "DCL CONST[0..15]\n");
    } else if (env != SXGL_GPU_ENV_NONE) {
        sxgl_gpu_text_add(out, "DCL CONST[0..1]\n");
    }
    if (border || stipple) {
        sxgl_gpu_text_add(out, "DCL ADDR[0]\n");
    }
    sxgl_gpu_text_add(out, "DCL TEMP[0..15]\n");
    sxgl_gpu_text_add(out, "IMM[0] FLT32 { 0.0, 0.0, 0.0, 0.0 }\n");
    sxgl_gpu_text_add(out, "IMM[1] FLT32 { 0.5, -1.0, 1.0, 0.0078125 }\n");
    sxgl_gpu_text_add(out, "IMM[2] FLT32 { -64.0, 0.0, 0.0, 0.0 }\n");
    sxgl_gpu_text_add(out, "IMM[3] FLT32 { 0.03125, 32.0, 16.0, -2.0 }\n");
    for (index = 0; stipple && index < sizeof(stipple_test) / sizeof(stipple_test[0]); ++index) {
        if (index == 0) {
            char op[32] = "FLR TEMP[14].xy, ";
            size_t used = 17;
            const char* part = position;
            while (*part != '\0') {
                op[used++] = *part++;
            }
            op[used] = '\0';
            sxgl_gpu_text_op(out, op);
        } else {
            sxgl_gpu_text_op(out, stipple_test[index]);
        }
    }
    sxgl_gpu_text_op(out, "MOV TEMP[0], IN[0]");
    if (env != SXGL_GPU_ENV_NONE && border) {
        sxgl_gpu_border_fetch(out, explicit_lod, projective);
    } else if (env != SXGL_GPU_ENV_NONE && clamp != 0u) {
        static const char* const lower[4] = {"", "MAX TEMP[2].x, TEMP[2], IMM[0].xxxx",
            "MAX TEMP[2].y, TEMP[2], IMM[0].xxxx", "MAX TEMP[2].xy, TEMP[2], IMM[0].xxxx"};
        static const char* const upper[4] = {"", "MIN TEMP[2].x, TEMP[2], CONST[1]",
            "MIN TEMP[2].y, TEMP[2], CONST[1]", "MIN TEMP[2].xy, TEMP[2], CONST[1]"};

        sxgl_gpu_text_op(out, "MOV TEMP[2], IN[1]");
        if (projective) {
            sxgl_gpu_text_op(out, "RCP TEMP[3].x, IN[1].wwww");
            sxgl_gpu_text_op(out, "MUL TEMP[2].xy, IN[1], TEMP[3].xxxx");
        }
        if (!explicit_lod) {
            sxgl_gpu_text_op(out, "DDX TEMP[3], TEMP[2]");
            sxgl_gpu_text_op(out, "DDY TEMP[4], TEMP[2]");
        }
        sxgl_gpu_text_op(out, lower[clamp & 3u]);
        sxgl_gpu_text_op(out, upper[clamp & 3u]);
        sxgl_gpu_text_op(out, explicit_lod ? "TXL TEMP[1], TEMP[2], SAMP[0], 2D"
                                           : "TXD TEMP[1], TEMP[2], TEMP[3], TEMP[4], SAMP[0], 2D");
    } else if (env != SXGL_GPU_ENV_NONE) {
        sxgl_gpu_text_op(out, explicit_lod ? "TXL TEMP[1], IN[1], SAMP[0], 2D"
                : projective                       ? "TXP TEMP[1], IN[1], SAMP[0], 2D"
                                                   : "TEX TEMP[1], IN[1], SAMP[0], 2D");
    }
    if (env != SXGL_GPU_ENV_NONE) {
        if (env == SXGL_GPU_ENV_MODULATE) {
            sxgl_gpu_text_op(out, "MUL TEMP[0], TEMP[0], TEMP[1]");
        } else if (env == SXGL_GPU_ENV_REPLACE) {
            sxgl_gpu_text_op(out, rule == SXGL_ENV_KEEP_RGB ? "MOV TEMP[0].w, TEMP[1]"
                    : rule == SXGL_ENV_KEEP_ALPHA              ? "MOV TEMP[0].xyz, TEMP[1]"
                                                               : "MOV TEMP[0], TEMP[1]");
        } else if (env == SXGL_GPU_ENV_BLEND) {
            if (rule == SXGL_ENV_BLEND_ALPHA) {
                sxgl_gpu_text_op(out, "LRP TEMP[0], TEMP[1], CONST[0], TEMP[0]");
            } else {
                if (rule != SXGL_ENV_KEEP_RGB) {
                    sxgl_gpu_text_op(out, "LRP TEMP[0].xyz, TEMP[1], CONST[0], TEMP[0]");
                }
                sxgl_gpu_text_op(out, "MUL TEMP[0].w, TEMP[0], TEMP[1]");
            }
        } else {
            sxgl_gpu_text_op(out, "LRP TEMP[0].xyz, TEMP[1].wwww, TEMP[1], TEMP[0]");
        }
    }
    if (coverage) {
        sxgl_gpu_text_op(out, "MUL TEMP[0].w, TEMP[0].wwww, IN[1].zzzz");
    }
    if (fog) {
        sxgl_gpu_text_op(out, generic ? "LRP TEMP[0].xyz, IN[2].wwww, TEMP[0], IN[2]"
                                      : "LRP TEMP[0].xyz, IN[1].wwww, TEMP[0], IN[1]");
    }
    sxgl_gpu_text_op(out, "MOV OUT[0], TEMP[0]");
    sxgl_gpu_text_op(out, "END");
    out->length += 1u; /* the NUL travels with the text */
}

struct sxgl_gpu_texture {
    struct sxgl_gpu_texture* next;
    struct sxgl_gpu_texture** owner;
    long section;
    uint32_t* texels;
    uint32_t resource;
    uint32_t view;
    int width; /* of level 0 */
    int height;
    int levels;
    uint32_t generation;
    int uploaded;
    /* An atlas of a texture with border texels: width and height are the
     * atlas', gl_levels the texture's, and the ring was built for these
     * wrap modes. */
    int atlas;
    int gl_levels;
    GLenum ring_wrap[2];
};

struct sxgl_gpu {
    long device;
    uint32_t context;
    int width;
    int height;
    int failed;

    uint32_t depth_format;
    long colour_section;
    uint32_t* colour_pixels;
    uint32_t colour_resource;
    long depth_section;
    uint32_t* depth_pixels;
    uint32_t depth_resource;
    long vertex_section;
    float* vertices;
    uint32_t vertex_resource;

    uint32_t next_handle;
    uint32_t colour_surface;
    uint32_t depth_surface;
    uint32_t vertex_shader;
    uint32_t fragment[SXGL_GPU_FRAGMENT_VARIANTS];
    uint32_t bound_fragment;
    uint32_t vertex_elements;
    uint32_t sampler;
    uint32_t atlas_samplers[2]; /* nearest and linear, clamped to the edge */
    float constants[SXGL_GPU_CONSTANTS][4]; /* built by sxgl_gpu_apply, sent once */
    GLenum sampler_params[4]; /* min, mag, wrap s, wrap t of `sampler` */
    int sampler_levels; /* its max lod is this less one */
    float sampler_border[4];
    uint32_t bound_view;
    struct sxgl_gpu_texture* textures;
    uint32_t blend;
    uint32_t dsa;
    uint32_t rasterizer;

    struct sxgl_gpu_state state;
    int state_valid;

    uint32_t vertex_count;
    uint32_t run_first;
    uint32_t commands[SXGL_GPU_COMMAND_DWORDS];
    uint32_t command_count;
};

static uint32_t sxgl_gpu_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static int sxgl_gpu_control(struct sxgl_gpu* gpu, unsigned long code, void* argument)
{
    if (gpu->failed) {
        return -1;
    }
    if (sxgl_gpu_device_control(gpu->device, code, argument) != 0) {
        /* A lost device or a refused call: the context stops using the GPU
         * and SxGL falls back to software. */
        gpu->failed = 1;
        return -1;
    }
    return 0;
}

static uint32_t sxgl_gpu_handle(struct sxgl_gpu* gpu)
{
    gpu->next_handle += 1u;
    return gpu->next_handle;
}

/* ------------------------------------------------------------------------
 * The command buffer
 * ------------------------------------------------------------------------ */

static int sxgl_gpu_submit(struct sxgl_gpu* gpu)
{
    struct savanxp_gpu_3d_submit submit;

    if (gpu->command_count == 0u) {
        return gpu->failed ? -1 : 0;
    }
    submit.context_id = gpu->context;
    submit.size = gpu->command_count * 4u;
    submit.commands = (uint64_t)(uintptr_t)gpu->commands;
    gpu->command_count = 0;
    return sxgl_gpu_control(gpu, GPU_IOC_3D_SUBMIT, &submit);
}

static void sxgl_gpu_close_run(struct sxgl_gpu* gpu)
{
    uint32_t count = gpu->vertex_count - gpu->run_first;
    uint32_t* out;

    if (count == 0u) {
        return;
    }
    out = gpu->commands + gpu->command_count;
    out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_DRAW_VBO, 0, VIRGL_DRAW_VBO_SIZE);
    out[1] = gpu->run_first;
    out[2] = count;
    out[3] = PIPE_PRIM_TRIANGLES;
    out[4] = 0u; /* not indexed */
    out[5] = 1u; /* one instance */
    out[6] = 0u;
    out[7] = 0u;
    out[8] = 0u;
    out[9] = 0u;
    out[10] = gpu->run_first;
    out[11] = gpu->vertex_count - 1u;
    out[12] = 0u;
    gpu->command_count += VIRGL_DRAW_VBO_SIZE + 1u;
    gpu->run_first = gpu->vertex_count;
}

int sxgl_gpu_flush(struct sxgl_gpu* gpu)
{
    struct savanxp_gpu_3d_transfer transfer;

    if (gpu == 0 || gpu->failed) {
        return -1;
    }
    sxgl_gpu_close_run(gpu);
    if (gpu->vertex_count != 0u) {
        memset(&transfer, 0, sizeof(transfer));
        transfer.context_id = gpu->context;
        transfer.resource_id = gpu->vertex_resource;
        transfer.direction = SAVANXP_GPU_3D_TRANSFER_TO_HOST;
        transfer.width = gpu->vertex_count * SXGL_GPU_VERTEX_STRIDE;
        transfer.height = 1u;
        transfer.depth = 1u;
        if (sxgl_gpu_control(gpu, GPU_IOC_3D_TRANSFER, &transfer) != 0) {
            return -1;
        }
    }
    gpu->vertex_count = 0;
    gpu->run_first = 0;
    return sxgl_gpu_submit(gpu);
}

/* Room for `dwords` more, flushing first if needed. Returns where to write,
 * or 0 when the context failed. */
static uint32_t* sxgl_gpu_reserve(struct sxgl_gpu* gpu, uint32_t dwords)
{
    uint32_t* out;

    if (gpu->failed) {
        return 0;
    }
    if (gpu->command_count + dwords + SXGL_GPU_COMMAND_RESERVE > SXGL_GPU_COMMAND_DWORDS) {
        if (sxgl_gpu_flush(gpu) != 0) {
            return 0;
        }
    }
    out = gpu->commands + gpu->command_count;
    gpu->command_count += dwords;
    return out;
}

/* ------------------------------------------------------------------------
 * Objects
 * ------------------------------------------------------------------------ */

static uint32_t sxgl_gpu_create_shader(struct sxgl_gpu* gpu, uint32_t type, const char* text, uint32_t bytes)
{
    uint32_t dwords = (bytes + 3u) / 4u;
    uint32_t handle = sxgl_gpu_handle(gpu);
    uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_OBJ_SHADER_HEADER_SIZE + dwords);

    if (out == 0) {
        return 0;
    }
    out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SHADER, VIRGL_OBJ_SHADER_HEADER_SIZE + dwords);
    out[1] = handle;
    out[2] = type;
    out[3] = bytes;
    /* A token per byte of text is more than any shader here needs. */
    out[4] = bytes > SXGL_GPU_SHADER_TOKENS ? bytes : SXGL_GPU_SHADER_TOKENS;
    out[5] = 0u; /* no stream output */
    out[6 + dwords - 1u] = 0u;
    memcpy(out + 6, text, bytes);
    return handle;
}

static uint32_t sxgl_gpu_create_surface(struct sxgl_gpu* gpu, uint32_t resource, uint32_t format)
{
    uint32_t handle = sxgl_gpu_handle(gpu);
    uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_OBJ_SURFACE_SIZE);

    if (out == 0) {
        return 0;
    }
    out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, VIRGL_OBJ_SURFACE_SIZE);
    out[1] = handle;
    out[2] = resource;
    out[3] = format;
    out[4] = 0u;
    out[5] = 0u;
    return handle;
}

static void sxgl_gpu_bind(struct sxgl_gpu* gpu, uint32_t type, uint32_t handle)
{
    uint32_t* out = sxgl_gpu_reserve(gpu, 2u);
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_BIND_OBJECT, type, 1u);
        out[1] = handle;
    }
}

static void sxgl_gpu_destroy_object(struct sxgl_gpu* gpu, uint32_t type, uint32_t handle)
{
    uint32_t* out;

    if (handle == 0u) {
        return;
    }
    out = sxgl_gpu_reserve(gpu, 2u);
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_DESTROY_OBJECT, type, 1u);
        out[1] = handle;
    }
}

static void sxgl_gpu_bind_shader(struct sxgl_gpu* gpu, uint32_t handle, uint32_t type)
{
    uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_BIND_SHADER_SIZE);
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_BIND_SHADER, 0, VIRGL_BIND_SHADER_SIZE);
        out[1] = handle;
        out[2] = type;
    }
}

/* Replaces one of the three state objects: create, bind, destroy the old. */
static void sxgl_gpu_replace(struct sxgl_gpu* gpu, uint32_t type, uint32_t* current, const uint32_t* payload,
    uint32_t length)
{
    uint32_t handle = sxgl_gpu_handle(gpu);
    uint32_t* out = sxgl_gpu_reserve(gpu, 2u + length);

    if (out == 0) {
        return;
    }
    out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_CREATE_OBJECT, type, length + 1u);
    out[1] = handle;
    memcpy(out + 2, payload, length * 4u);
    sxgl_gpu_bind(gpu, type, handle);
    sxgl_gpu_destroy_object(gpu, type, *current);
    *current = handle;
}

static uint32_t sxgl_gpu_blend_factor(GLenum factor)
{
    switch (factor) {
    case GL_ZERO:
        return PIPE_BLENDFACTOR_ZERO;
    case GL_ONE:
        return PIPE_BLENDFACTOR_ONE;
    case GL_SRC_COLOR:
        return PIPE_BLENDFACTOR_SRC_COLOR;
    case GL_ONE_MINUS_SRC_COLOR:
        return PIPE_BLENDFACTOR_INV_SRC_COLOR;
    case GL_SRC_ALPHA:
        return PIPE_BLENDFACTOR_SRC_ALPHA;
    case GL_ONE_MINUS_SRC_ALPHA:
        return PIPE_BLENDFACTOR_INV_SRC_ALPHA;
    case GL_DST_ALPHA:
        /* The backing resource's alpha byte is not a GL destination channel. */
        return PIPE_BLENDFACTOR_ONE;
    case GL_ONE_MINUS_DST_ALPHA:
    case GL_SRC_ALPHA_SATURATE: /* min(As, 1 - Ad), with Ad = 1 */
        return PIPE_BLENDFACTOR_ZERO;
    case GL_DST_COLOR:
        return PIPE_BLENDFACTOR_DST_COLOR;
    case GL_ONE_MINUS_DST_COLOR:
        return PIPE_BLENDFACTOR_INV_DST_COLOR;
    default:
        return PIPE_BLENDFACTOR_ONE;
    }
}

static void sxgl_gpu_emit_blend(
    struct sxgl_gpu* gpu, int enabled, GLenum source, GLenum destination, uint32_t mask, GLenum logic_op)
{
    uint32_t payload[VIRGL_OBJ_BLEND_SIZE - 1u];
    uint32_t src = sxgl_gpu_blend_factor(source);
    uint32_t dst = sxgl_gpu_blend_factor(destination);

    memset(payload, 0, sizeof(payload));
    if (logic_op != 0u) {
        /* Gallium's function is GL's truth table with its bits reversed. */
        uint32_t table = (uint32_t)(logic_op - GL_CLEAR);
        uint32_t function = ((table & 1u) << 3) | ((table & 2u) << 1) | ((table & 4u) >> 1) | ((table & 8u) >> 3);
        payload[0] = VIRGL_OBJ_BLEND_S0_LOGICOP_ENABLE(1);
        payload[1] = VIRGL_OBJ_BLEND_S1_LOGICOP_FUNC(function);
        enabled = 0;
    }
    payload[2] = VIRGL_OBJ_BLEND_S2_BLEND_ENABLE(enabled) | VIRGL_OBJ_BLEND_S2_RGB_FUNC(PIPE_BLEND_ADD) |
        VIRGL_OBJ_BLEND_S2_RGB_SRC_FACTOR(src) | VIRGL_OBJ_BLEND_S2_RGB_DST_FACTOR(dst) |
        VIRGL_OBJ_BLEND_S2_ALPHA_FUNC(PIPE_BLEND_ADD) | VIRGL_OBJ_BLEND_S2_ALPHA_SRC_FACTOR(src) |
        VIRGL_OBJ_BLEND_S2_ALPHA_DST_FACTOR(dst) | VIRGL_OBJ_BLEND_S2_COLORMASK(mask);
    sxgl_gpu_replace(gpu, VIRGL_OBJECT_BLEND, &gpu->blend, payload, VIRGL_OBJ_BLEND_SIZE - 1u);
}

static uint32_t sxgl_gpu_stencil_op(GLenum op)
{
    switch (op) {
    case GL_ZERO: return PIPE_STENCIL_OP_ZERO;
    case GL_REPLACE: return PIPE_STENCIL_OP_REPLACE;
    case GL_INCR: return PIPE_STENCIL_OP_INCR;
    case GL_DECR: return PIPE_STENCIL_OP_DECR;
    case GL_INVERT: return PIPE_STENCIL_OP_INVERT;
    default: return PIPE_STENCIL_OP_KEEP;
    }
}

static uint32_t sxgl_gpu_stencil_bits(const struct sxgl_stencil_state* stencil)
{
    if (!stencil->enabled) {
        return 0u;
    }
    return VIRGL_OBJ_DSA_S1_STENCIL_ENABLE(1) | VIRGL_OBJ_DSA_S1_STENCIL_FUNC(stencil->function - GL_NEVER) |
        VIRGL_OBJ_DSA_S1_STENCIL_FAIL(sxgl_gpu_stencil_op(stencil->fail)) |
        VIRGL_OBJ_DSA_S1_STENCIL_ZFAIL(sxgl_gpu_stencil_op(stencil->depth_fail)) |
        VIRGL_OBJ_DSA_S1_STENCIL_ZPASS(sxgl_gpu_stencil_op(stencil->depth_pass)) |
        VIRGL_OBJ_DSA_S1_STENCIL_VALUEMASK(stencil->value_mask) |
        VIRGL_OBJ_DSA_S1_STENCIL_WRITEMASK(stencil->write_mask);
}

static void sxgl_gpu_emit_stencil_ref(struct sxgl_gpu* gpu, uint32_t reference)
{
    uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_SET_STENCIL_REF_SIZE);
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_STENCIL_REF, 0, VIRGL_SET_STENCIL_REF_SIZE);
        out[1] = reference | (reference << 8);
    }
}

static void sxgl_gpu_emit_dsa(struct sxgl_gpu* gpu, const struct sxgl_gpu_state* state, uint32_t stencil_bits)
{
    uint32_t payload[VIRGL_OBJ_DSA_SIZE - 1u];

    /* GL writes depth only when the test is enabled. Gallium uses the
     * front stencil state for both faces when two-sided stencil is off. */
    payload[0] = VIRGL_OBJ_DSA_S0_DEPTH_ENABLE(state->depth_test) |
        VIRGL_OBJ_DSA_S0_DEPTH_WRITEMASK(state->depth_test && state->depth_mask) |
        VIRGL_OBJ_DSA_S0_DEPTH_FUNC(state->depth_func - GL_NEVER) |
        VIRGL_OBJ_DSA_S0_ALPHA_ENABLED(state->alpha_test) | VIRGL_OBJ_DSA_S0_ALPHA_FUNC(state->alpha_func - GL_NEVER);
    payload[1] = stencil_bits;
    payload[2] = 0u;
    payload[3] = sxgl_gpu_bits(state->alpha_reference);
    sxgl_gpu_replace(gpu, VIRGL_OBJECT_DSA, &gpu->dsa, payload, VIRGL_OBJ_DSA_SIZE - 1u);
}

static void sxgl_gpu_emit_rasterizer(struct sxgl_gpu* gpu, uint32_t cull, const struct sxgl_gpu_state* state)
{
    uint32_t payload[VIRGL_OBJ_RS_SIZE - 1u];

    memset(payload, 0, sizeof(payload));
    payload[0] = VIRGL_OBJ_RS_S0_DEPTH_CLIP(1) | VIRGL_OBJ_RS_S0_CULL_FACE(cull) |
        VIRGL_OBJ_RS_S0_SCISSOR(state->scissor_test) | VIRGL_OBJ_RS_S0_FRONT_CCW(state->front_face == GL_CCW) |
        VIRGL_OBJ_RS_S0_CLAMP_VERTEX_COLOR(1) | VIRGL_OBJ_RS_S0_CLAMP_FRAGMENT_COLOR(1) |
        VIRGL_OBJ_RS_S0_HALF_PIXEL_CENTER(1) |
        VIRGL_OBJ_RS_S0_OFFSET_TRI(state->polygon_offset_fill);
    payload[1] = sxgl_gpu_bits(1.0f); /* point size */
    payload[3] = 0xffffu;             /* line stipple pattern */
    payload[4] = sxgl_gpu_bits(1.0f); /* line width */
    payload[5] = sxgl_gpu_bits(state->polygon_offset_units);
    payload[6] = sxgl_gpu_bits(state->polygon_offset_factor);
    sxgl_gpu_replace(gpu, VIRGL_OBJECT_RASTERIZER, &gpu->rasterizer, payload, VIRGL_OBJ_RS_SIZE - 1u);
}

/* x0..x1, y0..y1 in top-down pixels. */
static void sxgl_gpu_emit_scissor(struct sxgl_gpu* gpu, int x0, int y0, int x1, int y1)
{
    uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_SET_SCISSOR_STATE_SIZE(1u));
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_SCISSOR_STATE, 0, VIRGL_SET_SCISSOR_STATE_SIZE(1u));
        out[1] = 0u;
        out[2] = (uint32_t)x0 | ((uint32_t)y0 << 16);
        out[3] = (uint32_t)x1 | ((uint32_t)y1 << 16);
    }
}

/* A GL viewport (y from the bottom) onto the top-down target. */
static void sxgl_gpu_emit_viewport(struct sxgl_gpu* gpu, const int viewport[4], float near_value, float far_value)
{
    uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_SET_VIEWPORT_STATE_SIZE(1u));
    float half_width = (float)viewport[2] * 0.5f;
    float half_height = (float)viewport[3] * 0.5f;
    float top = (float)(gpu->height - (viewport[1] + viewport[3]));

    if (out == 0) {
        return;
    }
    out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_VIEWPORT_STATE, 0, VIRGL_SET_VIEWPORT_STATE_SIZE(1u));
    out[1] = 0u;
    out[2] = sxgl_gpu_bits(half_width);
    out[3] = sxgl_gpu_bits(-half_height);
    out[4] = sxgl_gpu_bits((far_value - near_value) * 0.5f);
    out[5] = sxgl_gpu_bits((float)viewport[0] + half_width);
    out[6] = sxgl_gpu_bits(top + half_height);
    out[7] = sxgl_gpu_bits((far_value + near_value) * 0.5f);
}

static uint32_t sxgl_gpu_cull(const struct sxgl_gpu_state* state)
{
    if (!state->cull_face) {
        return PIPE_FACE_NONE;
    }
    if (state->cull_mode == GL_FRONT) {
        return PIPE_FACE_FRONT;
    }
    if (state->cull_mode == GL_FRONT_AND_BACK) {
        return PIPE_FACE_FRONT_AND_BACK;
    }
    return PIPE_FACE_BACK;
}

static uint32_t sxgl_gpu_env(const struct sxgl_gpu_state* state)
{
    if (state->texture == 0) {
        return SXGL_GPU_ENV_NONE;
    }
    if (state->texture_env == GL_REPLACE) {
        return SXGL_GPU_ENV_REPLACE;
    }
    if (state->texture_env == GL_DECAL) {
        return SXGL_GPU_ENV_DECAL;
    }
    if (state->texture_env == GL_BLEND) {
        return SXGL_GPU_ENV_BLEND;
    }
    return SXGL_GPU_ENV_MODULATE;
}

static uint32_t sxgl_gpu_resource(struct sxgl_gpu* gpu, uint32_t target, uint32_t format, uint32_t bind,
    uint32_t width, uint32_t height, uint32_t last_level, long section, uint32_t bytes);

/* Level `level`'s size, for a level 0 of width by height. */
static int sxgl_gpu_level_size(int size, int level)
{
    size >>= level;
    return size > 0 ? size : 1;
}

/* The bytes of levels 0 to levels - 1, one after another, as the backing
 * holds them. */
static uint32_t sxgl_gpu_level_offset(int width, int height, int levels)
{
    uint32_t bytes = 0;
    int level;

    for (level = 0; level < levels; ++level) {
        bytes += (uint32_t)sxgl_gpu_level_size(width, level) * (uint32_t)sxgl_gpu_level_size(height, level) * 4u;
    }
    return bytes;
}

/* Where level `level` starts in a border texture's atlas: the levels one
 * under the other, each with its ring. */
static int sxgl_gpu_atlas_row(int height, int level)
{
    int row = 0;
    int index;

    for (index = 0; index < level; ++index) {
        row += sxgl_gpu_level_size(height, index) + 2;
    }
    return row;
}

/* The host copy of the texture `state` names, made or remade at its size and
 * number of levels. */
static struct sxgl_gpu_texture* sxgl_gpu_texture_for(struct sxgl_gpu* gpu, const struct sxgl_gpu_state* state)
{
    struct sxgl_gpu_texture* texture = *state->texture;
    int atlas = state->texture_border != 0;
    int width = atlas ? state->texture_width + 2 : state->texture_width;
    int height = atlas ? sxgl_gpu_atlas_row(state->texture_height, state->texture_levels) : state->texture_height;
    int levels = atlas ? 1 : state->texture_levels;
    uint32_t bytes = sxgl_gpu_level_offset(width, height, levels);
    void* view = 0;
    uint32_t* out;

    if (texture != 0 && texture->width == width && texture->height == height && texture->levels == levels &&
        texture->atlas == atlas && texture->gl_levels == state->texture_levels) {
        return texture;
    }
    if (texture != 0) {
        sxgl_gpu_texture_free(gpu, state->texture);
    }
    texture = (struct sxgl_gpu_texture*)malloc(sizeof(*texture));
    if (texture == 0) {
        gpu->failed = 1;
        return 0;
    }
    memset(texture, 0, sizeof(*texture));
    texture->section = sxgl_gpu_device_section(bytes, &view);
    texture->texels = (uint32_t*)view;
    texture->width = width;
    texture->height = height;
    texture->levels = levels;
    texture->atlas = atlas;
    texture->gl_levels = state->texture_levels;
    if (texture->section < 0) {
        free(texture);
        gpu->failed = 1;
        return 0;
    }
    texture->resource = sxgl_gpu_resource(gpu, PIPE_TEXTURE_2D, VIRGL_FORMAT_B8G8R8A8_UNORM,
        VIRGL_BIND_SAMPLER_VIEW, (uint32_t)texture->width, (uint32_t)texture->height,
        (uint32_t)(texture->levels - 1), texture->section, bytes);
    texture->view = sxgl_gpu_handle(gpu);
    out = sxgl_gpu_reserve(gpu, 1u + VIRGL_OBJ_SAMPLER_VIEW_SIZE);
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_VIEW, VIRGL_OBJ_SAMPLER_VIEW_SIZE);
        out[1] = texture->view;
        out[2] = texture->resource;
        out[3] = VIRGL_FORMAT_B8G8R8A8_UNORM | (PIPE_TEXTURE_2D << 24);
        out[4] = 0u;
        out[5] = (uint32_t)(texture->levels - 1) << 8;
        out[6] = VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_IDENTITY;
    }
    texture->owner = state->texture;
    texture->next = gpu->textures;
    gpu->textures = texture;
    *state->texture = texture;
    return texture;
}

static uint32_t sxgl_gpu_wrap(GLenum wrap)
{
    return wrap == GL_REPEAT ? PIPE_TEX_WRAP_REPEAT
        : wrap == GL_CLAMP       ? PIPE_TEX_WRAP_CLAMP_TO_BORDER
                                 : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
}

/* The filter within a level: a mipmapping filter names it first. */
static uint32_t sxgl_gpu_filter(GLenum filter)
{
    return filter == GL_LINEAR || filter == GL_LINEAR_MIPMAP_NEAREST || filter == GL_LINEAR_MIPMAP_LINEAR
        ? PIPE_TEX_FILTER_LINEAR
        : PIPE_TEX_FILTER_NEAREST;
}

/* The filter between levels. */
static uint32_t sxgl_gpu_mip_filter(GLenum filter)
{
    switch (filter) {
    case GL_NEAREST_MIPMAP_NEAREST:
    case GL_LINEAR_MIPMAP_NEAREST:
        return PIPE_TEX_MIPFILTER_NEAREST;
    case GL_NEAREST_MIPMAP_LINEAR:
    case GL_LINEAR_MIPMAP_LINEAR:
        return PIPE_TEX_MIPFILTER_LINEAR;
    default:
        return PIPE_TEX_MIPFILTER_NONE;
    }
}

/* Where a ring texel comes from: with GL_REPEAT the texel the image wraps
 * to, and otherwise the border's own. */
static int sxgl_gpu_ring_source(int index, int size, GLenum wrap)
{
    if (wrap == GL_REPEAT) {
        return index < 0 ? size - 1 : index == size ? 0 : index;
    }
    return index;
}

static void sxgl_gpu_bind_views(struct sxgl_gpu* gpu, uint32_t view, uint32_t count)
{
    uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_SET_SAMPLER_VIEWS_SIZE(count));
    uint32_t index;

    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_SAMPLER_VIEWS, 0, VIRGL_SET_SAMPLER_VIEWS_SIZE(count));
        out[1] = PIPE_SHADER_FRAGMENT;
        out[2] = 0u;
        for (index = 0; index < count; ++index) {
            out[3 + index] = view;
        }
    }
}

/* A border texture: the atlas built and sent when the texels or the wrap
 * modes changed, bound in slots 0 and 1, and the constants its shader reads,
 * which sxgl_gpu_apply sends. */
static void sxgl_gpu_apply_atlas(
    struct sxgl_gpu* gpu, const struct sxgl_gpu_state* state, struct sxgl_gpu_texture* texture)
{
    float (*constants)[4] = gpu->constants;
    uint32_t* out;
    int level;
    int filter;

    if (!texture->uploaded || texture->generation != state->texture_generation ||
        texture->ring_wrap[0] != state->wrap_s || texture->ring_wrap[1] != state->wrap_t) {
        struct savanxp_gpu_3d_transfer transfer;

        if (sxgl_gpu_flush(gpu) != 0) {
            return;
        }
        memset(texture->texels, 0, (size_t)texture->width * (size_t)texture->height * 4u);
        for (level = 0; level < texture->gl_levels; ++level) {
            int width = sxgl_gpu_level_size(state->texture_width, level);
            int height = sxgl_gpu_level_size(state->texture_height, level);
            int top = sxgl_gpu_atlas_row(state->texture_height, level);
            int x, y;

            for (y = -1; y <= height; ++y) {
                const uint32_t* row = state->texels[level] +
                    (ptrdiff_t)sxgl_gpu_ring_source(y, height, state->wrap_t) * state->texel_pitch[level];
                uint32_t* atlas_row = texture->texels + (size_t)(top + y + 1) * (size_t)texture->width + 1u;
                for (x = -1; x <= width; ++x) {
                    atlas_row[x] = row[sxgl_gpu_ring_source(x, width, state->wrap_s)];
                }
            }
        }
        memset(&transfer, 0, sizeof(transfer));
        transfer.context_id = gpu->context;
        transfer.resource_id = texture->resource;
        transfer.direction = SAVANXP_GPU_3D_TRANSFER_TO_HOST;
        transfer.width = (uint32_t)texture->width;
        transfer.height = (uint32_t)texture->height;
        transfer.depth = 1u;
        transfer.stride = (uint32_t)texture->width * 4u;
        if (sxgl_gpu_control(gpu, GPU_IOC_3D_TRANSFER, &transfer) != 0) {
            return;
        }
        texture->generation = state->texture_generation;
        texture->ring_wrap[0] = state->wrap_s;
        texture->ring_wrap[1] = state->wrap_t;
        texture->uploaded = 1;
    }
    for (filter = 0; filter < 2; ++filter) {
        if (gpu->atlas_samplers[filter] == 0u) {
            uint32_t pipe_filter = filter == 0 ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
            gpu->atlas_samplers[filter] = sxgl_gpu_handle(gpu);
            out = sxgl_gpu_reserve(gpu, 1u + VIRGL_OBJ_SAMPLER_STATE_SIZE);
            if (out == 0) {
                return;
            }
            memset(out, 0, (1u + VIRGL_OBJ_SAMPLER_STATE_SIZE) * 4u);
            out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_STATE,
                VIRGL_OBJ_SAMPLER_STATE_SIZE);
            out[1] = gpu->atlas_samplers[filter];
            out[2] = VIRGL_OBJ_SAMPLER_STATE_S0_WRAP_S(PIPE_TEX_WRAP_CLAMP_TO_EDGE) |
                VIRGL_OBJ_SAMPLER_STATE_S0_WRAP_T(PIPE_TEX_WRAP_CLAMP_TO_EDGE) |
                VIRGL_OBJ_SAMPLER_STATE_S0_WRAP_R(PIPE_TEX_WRAP_CLAMP_TO_EDGE) |
                VIRGL_OBJ_SAMPLER_STATE_S0_MIN_IMG_FILTER(pipe_filter) |
                VIRGL_OBJ_SAMPLER_STATE_S0_MIN_MIP_FILTER(PIPE_TEX_MIPFILTER_NONE) |
                VIRGL_OBJ_SAMPLER_STATE_S0_MAG_IMG_FILTER(pipe_filter);
        }
    }
    sxgl_gpu_bind_views(gpu, texture->view, 2u);
    out = sxgl_gpu_reserve(gpu, 1u + VIRGL_BIND_SAMPLER_STATES_SIZE(2u));
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_BIND_SAMPLER_STATES, 0, VIRGL_BIND_SAMPLER_STATES_SIZE(2u));
        out[1] = PIPE_SHADER_FRAGMENT;
        out[2] = 0u;
        out[3] = gpu->atlas_samplers[0];
        out[4] = gpu->atlas_samplers[1];
    }
    /* The ordinary path binds its own again. */
    gpu->bound_view = 0u;
    gpu->sampler_levels = -1;

    memcpy(constants[0], state->texture_env_colour, sizeof(constants[0]));
    constants[1][0] = 1.0f / (float)texture->width;
    constants[1][1] = 1.0f / (float)texture->height;
    constants[1][2] = (float)state->texture_width;
    constants[1][3] = (float)state->texture_height;
    constants[2][0] = state->mag_filter == GL_LINEAR && (state->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                          state->min_filter == GL_NEAREST_MIPMAP_LINEAR)
        ? 0.5f
        : 0.0f;
    constants[2][1] = (float)(state->texture_levels - 1);
    constants[2][2] = state->mag_filter == GL_LINEAR ? 1.0f : 0.0f;
    constants[2][3] = sxgl_gpu_filter(state->min_filter) == PIPE_TEX_FILTER_LINEAR ? 1.0f : 0.0f;
    constants[3][0] = state->min_filter == GL_NEAREST_MIPMAP_NEAREST || state->min_filter == GL_LINEAR_MIPMAP_NEAREST
        ? 1.0f
        : 0.0f;
    constants[3][1] = state->min_filter == GL_NEAREST_MIPMAP_LINEAR || state->min_filter == GL_LINEAR_MIPMAP_LINEAR
        ? 1.0f
        : 0.0f;
    constants[4][0] = state->wrap_s == GL_REPEAT ? 1.0f : 0.0f;
    constants[4][1] = state->wrap_t == GL_REPEAT ? 1.0f : 0.0f;
    constants[4][2] = state->wrap_s == GL_CLAMP_TO_EDGE ? 1.0f : 0.0f;
    constants[4][3] = state->wrap_t == GL_CLAMP_TO_EDGE ? 1.0f : 0.0f;
    for (level = 0; level < state->texture_levels && level < 11; ++level) {
        constants[5 + level][1] = (float)sxgl_gpu_atlas_row(state->texture_height, level);
        constants[5 + level][2] = (float)sxgl_gpu_level_size(state->texture_width, level);
        constants[5 + level][3] = (float)sxgl_gpu_level_size(state->texture_height, level);
    }
}

/* Uploads the texels when they changed, binds the view, and replaces the
 * sampler when the filters or wrap modes changed. */
static void sxgl_gpu_apply_texture(struct sxgl_gpu* gpu, const struct sxgl_gpu_state* state)
{
    struct sxgl_gpu_texture* texture = sxgl_gpu_texture_for(gpu, state);
    uint32_t* out;

    if (texture == 0 || gpu->failed) {
        return;
    }
    if (texture->atlas) {
        sxgl_gpu_apply_atlas(gpu, state, texture);
        return;
    }
    if (!texture->uploaded || texture->generation != state->texture_generation) {
        int level;

        /* Queued draws may still sample the old texels: send them first. */
        if (sxgl_gpu_flush(gpu) != 0) {
            return;
        }
        for (level = 0; level < texture->levels; ++level) {
            struct savanxp_gpu_3d_transfer transfer;
            int width = sxgl_gpu_level_size(texture->width, level);
            int height = sxgl_gpu_level_size(texture->height, level);
            uint32_t offset = sxgl_gpu_level_offset(texture->width, texture->height, level);

            int row;

            for (row = 0; row < height; ++row) {
                memcpy((unsigned char*)texture->texels + offset + (size_t)row * (size_t)width * 4u,
                    state->texels[level] + (size_t)row * (size_t)state->texel_pitch[level], (size_t)width * 4u);
            }
            memset(&transfer, 0, sizeof(transfer));
            transfer.context_id = gpu->context;
            transfer.resource_id = texture->resource;
            transfer.direction = SAVANXP_GPU_3D_TRANSFER_TO_HOST;
            transfer.level = (uint32_t)level;
            transfer.width = (uint32_t)width;
            transfer.height = (uint32_t)height;
            transfer.depth = 1u;
            transfer.stride = (uint32_t)width * 4u;
            transfer.offset = offset;
            if (sxgl_gpu_control(gpu, GPU_IOC_3D_TRANSFER, &transfer) != 0) {
                return;
            }
        }
        texture->generation = state->texture_generation;
        texture->uploaded = 1;
    }
    if (gpu->bound_view != texture->view) {
        sxgl_gpu_bind_views(gpu, texture->view, 1u);
        gpu->bound_view = texture->view;
    }
    if (gpu->sampler == 0u || gpu->sampler_params[0] != state->min_filter ||
        gpu->sampler_params[1] != state->mag_filter || gpu->sampler_params[2] != state->wrap_s ||
        gpu->sampler_params[3] != state->wrap_t || gpu->sampler_levels != texture->levels ||
        memcmp(gpu->sampler_border, state->border_colour, sizeof(gpu->sampler_border)) != 0) {
        float max_lod = (float)(texture->levels - 1);
        uint32_t handle = sxgl_gpu_handle(gpu);
        out = sxgl_gpu_reserve(gpu, 1u + VIRGL_OBJ_SAMPLER_STATE_SIZE);
        if (out == 0) {
            return;
        }
        memset(out, 0, (1u + VIRGL_OBJ_SAMPLER_STATE_SIZE) * 4u);
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_STATE, VIRGL_OBJ_SAMPLER_STATE_SIZE);
        out[1] = handle;
        out[2] = VIRGL_OBJ_SAMPLER_STATE_S0_WRAP_S(sxgl_gpu_wrap(state->wrap_s)) |
            VIRGL_OBJ_SAMPLER_STATE_S0_WRAP_T(sxgl_gpu_wrap(state->wrap_t)) |
            VIRGL_OBJ_SAMPLER_STATE_S0_WRAP_R(PIPE_TEX_WRAP_CLAMP_TO_EDGE) |
            VIRGL_OBJ_SAMPLER_STATE_S0_MIN_IMG_FILTER(sxgl_gpu_filter(state->min_filter)) |
            VIRGL_OBJ_SAMPLER_STATE_S0_MIN_MIP_FILTER(sxgl_gpu_mip_filter(state->min_filter)) |
            VIRGL_OBJ_SAMPLER_STATE_S0_MAG_IMG_FILTER(sxgl_gpu_filter(state->mag_filter));
        /* lod bias and min lod stay 0; the max lod is the last level. */
        memcpy(&out[5], &max_lod, sizeof(max_lod));
        memcpy(&out[6], state->border_colour, sizeof(state->border_colour));
        out = sxgl_gpu_reserve(gpu, 1u + VIRGL_BIND_SAMPLER_STATES_SIZE(1u));
        if (out != 0) {
            out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_BIND_SAMPLER_STATES, 0, VIRGL_BIND_SAMPLER_STATES_SIZE(1u));
            out[1] = PIPE_SHADER_FRAGMENT;
            out[2] = 0u;
            out[3] = handle;
        }
        sxgl_gpu_destroy_object(gpu, VIRGL_OBJECT_SAMPLER_STATE, gpu->sampler);
        gpu->sampler = handle;
        gpu->sampler_params[0] = state->min_filter;
        gpu->sampler_params[1] = state->mag_filter;
        gpu->sampler_params[2] = state->wrap_s;
        gpu->sampler_params[3] = state->wrap_t;
        gpu->sampler_levels = texture->levels;
        memcpy(gpu->sampler_border, state->border_colour, sizeof(gpu->sampler_border));
    }
}

void sxgl_gpu_texture_free(struct sxgl_gpu* gpu, struct sxgl_gpu_texture** slot)
{
    struct sxgl_gpu_texture* texture = slot != 0 ? *slot : 0;
    struct sxgl_gpu_texture** link;

    if (gpu == 0 || texture == 0) {
        return;
    }
    for (link = &gpu->textures; *link != 0; link = &(*link)->next) {
        if (*link == texture) {
            *link = texture->next;
            break;
        }
    }
    /* Queued draws may sample it: send them before it goes. */
    (void)sxgl_gpu_flush(gpu);
    if (!gpu->failed) {
        struct savanxp_gpu_3d_resource_ref ref;
        sxgl_gpu_destroy_object(gpu, VIRGL_OBJECT_SAMPLER_VIEW, texture->view);
        (void)sxgl_gpu_flush(gpu);
        ref.context_id = gpu->context;
        ref.resource_id = texture->resource;
        if (texture->resource != 0u) {
            (void)sxgl_gpu_device_control(gpu->device, GPU_IOC_3D_DESTROY_RESOURCE, &ref);
        }
    }
    if (gpu->bound_view == texture->view) {
        gpu->bound_view = 0;
    }
    if (gpu->state_valid && gpu->state.texture == slot) {
        gpu->state_valid = 0;
    }
    sxgl_gpu_device_section_free(texture->section, texture->texels);
    free(texture);
    *slot = 0;
}

/* Brings the host state to `state`, emitting only what changed. The open run
 * is drawn first: it was queued under the old state. */
static void sxgl_gpu_apply(struct sxgl_gpu* gpu, const struct sxgl_gpu_state* state)
{
    const struct sxgl_gpu_state* old = gpu->state_valid ? &gpu->state : 0;
    uint32_t stencil_bits;

    if (old != 0 && memcmp(old, state, sizeof(*state)) == 0) {
        return;
    }
    sxgl_gpu_close_run(gpu);
    if (old == 0 || memcmp(old->viewport, state->viewport, sizeof(state->viewport)) != 0 ||
        old->depth_range[0] != state->depth_range[0] || old->depth_range[1] != state->depth_range[1]) {
        sxgl_gpu_emit_viewport(gpu, state->viewport, state->depth_range[0], state->depth_range[1]);
    }
    if (state->scissor_test &&
        (old == 0 || !old->scissor_test || memcmp(old->scissor, state->scissor, sizeof(state->scissor)) != 0)) {
        int x0 = state->scissor[0] < 0 ? 0 : state->scissor[0];
        int x1 = state->scissor[0] + state->scissor[2];
        int y1 = gpu->height - state->scissor[1];
        int y0 = gpu->height - (state->scissor[1] + state->scissor[3]);
        if (x1 > gpu->width) {
            x1 = gpu->width;
        }
        if (y0 < 0) {
            y0 = 0;
        }
        if (y1 > gpu->height) {
            y1 = gpu->height;
        }
        if (x1 < x0) {
            x1 = x0;
        }
        if (y1 < y0) {
            y1 = y0;
        }
        sxgl_gpu_emit_scissor(gpu, x0, y0, x1, y1);
    }
    if (old == 0 || old->cull_face != state->cull_face || old->cull_mode != state->cull_mode ||
        old->front_face != state->front_face || old->scissor_test != state->scissor_test ||
        old->polygon_offset_fill != state->polygon_offset_fill ||
        old->polygon_offset_factor != state->polygon_offset_factor ||
        old->polygon_offset_units != state->polygon_offset_units) {
        /* front_ccw is GL's own sense even with the flipped viewport:
         * virglrenderer accounts for the flip itself (checked by sxgltest). */
        sxgl_gpu_emit_rasterizer(gpu, sxgl_gpu_cull(state), state);
    }
    stencil_bits = sxgl_gpu_stencil_bits(&state->stencil);
    if (old == 0 || old->depth_test != state->depth_test || old->depth_func != state->depth_func ||
        old->depth_mask != state->depth_mask || old->alpha_test != state->alpha_test ||
        old->alpha_func != state->alpha_func || old->alpha_reference != state->alpha_reference ||
        sxgl_gpu_stencil_bits(&old->stencil) != stencil_bits) {
        sxgl_gpu_emit_dsa(gpu, state, stencil_bits);
    }
    if (state->stencil.enabled &&
        (old == 0 || !old->stencil.enabled || old->stencil.reference != state->stencil.reference)) {
        sxgl_gpu_emit_stencil_ref(gpu, (uint32_t)state->stencil.reference);
    }
    if (old == 0 || old->blend != state->blend || old->blend_source != state->blend_source ||
        old->blend_destination != state->blend_destination || old->colour_mask != state->colour_mask ||
        old->logic_op != state->logic_op) {
        sxgl_gpu_emit_blend(gpu, state->blend, state->blend_source, state->blend_destination, state->colour_mask,
            state->logic_op);
    }
    memset(gpu->constants, 0, sizeof(gpu->constants));
    if (state->texture != 0) {
        sxgl_gpu_apply_texture(gpu, state);
    }
    {
        uint32_t env = sxgl_gpu_env(state);
        int explicit_lod = env != SXGL_GPU_ENV_NONE && state->explicit_lod;
        int projective = env != SXGL_GPU_ENV_NONE && !explicit_lod && state->projective;
        int rule = env == SXGL_GPU_ENV_REPLACE || env == SXGL_GPU_ENV_BLEND ? state->texture_env_rule : SXGL_ENV_WHOLE;
        int border = env != SXGL_GPU_ENV_NONE && state->texture_border != 0;
        uint32_t clamp = env == SXGL_GPU_ENV_NONE || border ? 0u
                                                            : (state->wrap_s == GL_CLAMP ? 1u : 0u) |
                (state->wrap_t == GL_CLAMP ? 2u : 0u);
        int stipple = state->stipple != 0;
        int coverage = state->coverage != 0;
        uint32_t constants = stipple ? SXGL_GPU_CONSTANTS : border ? 16u : env != SXGL_GPU_ENV_NONE ? 2u : 0u;
        uint32_t variant = env + (state->fog ? 8u : 0u) + (explicit_lod ? 16u : 0u) + (projective ? 32u : 0u) +
            (uint32_t)rule * 64u + clamp * 256u + (border ? 1024u : 0u) + (stipple ? 2048u : 0u) +
            (coverage ? 4096u : 0u);
        if (gpu->fragment[variant] == 0u) {
            struct sxgl_gpu_text text;
            sxgl_gpu_fragment_text(
                &text, env, rule, state->fog, explicit_lod, projective, clamp, border, stipple, coverage);
            gpu->fragment[variant] = sxgl_gpu_create_shader(gpu, PIPE_SHADER_FRAGMENT, text.text, text.length);
        }
        if (gpu->bound_fragment != gpu->fragment[variant]) {
            sxgl_gpu_bind_shader(gpu, gpu->fragment[variant], PIPE_SHADER_FRAGMENT);
            gpu->bound_fragment = gpu->fragment[variant];
        }
        /* The environment colour and where GL_CLAMP stops (a border
         * texture's are in place already), and the stipple. The state
         * changed, or this would not run. */
        if (env != SXGL_GPU_ENV_NONE && !border) {
            memcpy(gpu->constants[0], state->texture_env_colour, sizeof(state->texture_env_colour));
            gpu->constants[1][0] = 1.0f - 1.0f / (128.0f * (float)state->texture_width);
            gpu->constants[1][1] = 1.0f - 1.0f / (128.0f * (float)state->texture_height);
        }
        if (stipple) {
            int row;
            for (row = 0; row < 32; ++row) {
                gpu->constants[16 + row][0] = (float)(state->stipple_pattern[row] & 0xffffu);
                gpu->constants[16 + row][1] = (float)(state->stipple_pattern[row] >> 16);
            }
            /* The render target's rows run down from the top, GL's up. */
            gpu->constants[48][0] = -1.0f;
            gpu->constants[48][1] = (float)(gpu->height - 1);
        }
        if (constants != 0u) {
            uint32_t* out = sxgl_gpu_reserve(gpu, 1u + VIRGL_SET_CONSTANT_BUFFER_SIZE(constants * 4u));
            if (out != 0) {
                out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_CONSTANT_BUFFER, 0, VIRGL_SET_CONSTANT_BUFFER_SIZE(constants * 4u));
                out[1] = PIPE_SHADER_FRAGMENT;
                out[2] = 0u;
                memcpy(&out[3], gpu->constants, (size_t)constants * 4u * sizeof(float));
            }
        }
    }
    gpu->state = *state;
    gpu->state_valid = 1;
}

/* ------------------------------------------------------------------------
 * Resources
 * ------------------------------------------------------------------------ */

static uint32_t sxgl_gpu_resource(struct sxgl_gpu* gpu, uint32_t target, uint32_t format, uint32_t bind,
    uint32_t width, uint32_t height, uint32_t last_level, long section, uint32_t bytes)
{
    struct savanxp_gpu_3d_resource request;

    memset(&request, 0, sizeof(request));
    request.context_id = gpu->context;
    request.target = target;
    request.format = format;
    request.bind = bind;
    request.width = width;
    request.height = height;
    request.depth = 1u;
    request.array_size = 1u;
    request.last_level = last_level;
    request.section_handle = (int32_t)section;
    request.backing_size = bytes;
    if (sxgl_gpu_control(gpu, GPU_IOC_3D_CREATE_RESOURCE, &request) != 0) {
        return 0;
    }
    return request.resource_id;
}

static void sxgl_gpu_release_resource(struct sxgl_gpu* gpu, uint32_t* resource)
{
    struct savanxp_gpu_3d_resource_ref ref;

    if (*resource == 0u) {
        return;
    }
    ref.context_id = gpu->context;
    ref.resource_id = *resource;
    (void)sxgl_gpu_device_control(gpu->device, GPU_IOC_3D_DESTROY_RESOURCE, &ref);
    *resource = 0;
}

/* The colour target, its depth buffer and their surfaces, at the current
 * size, bound as the framebuffer. */
static int sxgl_gpu_make_targets(struct sxgl_gpu* gpu)
{
    uint32_t bytes = (uint32_t)gpu->width * (uint32_t)gpu->height * 4u;
    void* view = 0;
    uint32_t* out;

    gpu->colour_section = sxgl_gpu_device_section(bytes, &view);
    if (gpu->colour_section < 0) {
        gpu->failed = 1;
        return -1;
    }
    gpu->colour_pixels = (uint32_t*)view;
    gpu->colour_resource = sxgl_gpu_resource(gpu, PIPE_TEXTURE_2D, VIRGL_FORMAT_B8G8R8A8_UNORM,
        VIRGL_BIND_RENDER_TARGET, (uint32_t)gpu->width, (uint32_t)gpu->height, 0u, gpu->colour_section, bytes);
    gpu->depth_section = sxgl_gpu_device_section(bytes, &view);
    if (gpu->depth_section < 0) {
        gpu->failed = 1;
        return -1;
    }
    gpu->depth_pixels = (uint32_t*)view;
    gpu->depth_resource = sxgl_gpu_resource(gpu, PIPE_TEXTURE_2D, gpu->depth_format,
        VIRGL_BIND_DEPTH_STENCIL, (uint32_t)gpu->width, (uint32_t)gpu->height, 0u, gpu->depth_section, bytes);
    if (gpu->failed) {
        return -1;
    }
    gpu->colour_surface = sxgl_gpu_create_surface(gpu, gpu->colour_resource, VIRGL_FORMAT_B8G8R8A8_UNORM);
    gpu->depth_surface = sxgl_gpu_create_surface(gpu, gpu->depth_resource, gpu->depth_format);
    out = sxgl_gpu_reserve(gpu, 1u + VIRGL_SET_FRAMEBUFFER_STATE_SIZE(1u));
    if (out == 0) {
        return -1;
    }
    out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, VIRGL_SET_FRAMEBUFFER_STATE_SIZE(1u));
    out[1] = 1u;
    out[2] = gpu->depth_surface;
    out[3] = gpu->colour_surface;
    /* Viewport and scissor depend on the height: emit them again. */
    gpu->state_valid = 0;
    return sxgl_gpu_clear(gpu, 0u, 1, SXGL_STENCIL_MASK, (const float[4]){0}, 1.0f, 0, 0, 0, gpu->width, gpu->height);
}

static void sxgl_gpu_release_targets(struct sxgl_gpu* gpu)
{
    sxgl_gpu_destroy_object(gpu, VIRGL_OBJECT_SURFACE, gpu->colour_surface);
    sxgl_gpu_destroy_object(gpu, VIRGL_OBJECT_SURFACE, gpu->depth_surface);
    gpu->colour_surface = 0;
    gpu->depth_surface = 0;
    (void)sxgl_gpu_flush(gpu);
    sxgl_gpu_release_resource(gpu, &gpu->colour_resource);
    sxgl_gpu_release_resource(gpu, &gpu->depth_resource);
    sxgl_gpu_device_section_free(gpu->colour_section, gpu->colour_pixels);
    gpu->colour_section = -1;
    gpu->colour_pixels = 0;
    sxgl_gpu_device_section_free(gpu->depth_section, gpu->depth_pixels);
    gpu->depth_section = -1;
    gpu->depth_pixels = 0;
}

/* ------------------------------------------------------------------------
 * Lifecycle
 * ------------------------------------------------------------------------ */

/* The first packed depth/stencil format the host can render to. If neither
 * is supported, the context uses software to keep its eight stencil bits. */
static uint32_t sxgl_gpu_pick_depth_format(struct sxgl_gpu* gpu)
{
    static const uint32_t k_candidates[] = {
        VIRGL_FORMAT_S8_UINT_Z24_UNORM,
        VIRGL_FORMAT_Z24_UNORM_S8_UINT,
    };
    uint32_t caps[VIRGL_CAPS_MASK_DWORDS];
    struct savanxp_gpu_3d_capset capset;
    unsigned mask;
    unsigned index;

    memset(caps, 0, sizeof(caps));
    memset(&capset, 0, sizeof(capset));
    capset.data = (uint64_t)(uintptr_t)caps;
    capset.size = sizeof(caps);
    if (sxgl_gpu_device_control(gpu->device, GPU_IOC_3D_GET_CAPSET, &capset) != 0 || capset.size < sizeof(caps)) {
        return 0;
    }
    /* virglrenderer 1.3 leaves the depth/stencil mask empty and lists the
     * depth formats it can attach among the sampler formats: read that one
     * when the other is blank. */
    mask = VIRGL_CAPS_DEPTH_STENCIL_MASK_DWORD;
    for (index = 0; index < 16u && caps[mask + index] == 0u; ++index) {
    }
    if (index == 16u) {
        mask = VIRGL_CAPS_SAMPLER_MASK_DWORD;
    }
    for (index = 0; index < sizeof(k_candidates) / sizeof(k_candidates[0]); ++index) {
        uint32_t format = k_candidates[index];
        if ((caps[mask + format / 32u] & (1u << (format % 32u))) != 0) {
            return format;
        }
    }
    return 0;
}

struct sxgl_gpu* sxgl_gpu_create(int width, int height)
{
    struct savanxp_gpu_info info;
    struct savanxp_gpu_3d_context context;
    struct sxgl_gpu* gpu;
    void* view = 0;
    uint32_t* out;
    static const uint32_t k_offsets[4] = {0u, 16u, 32u, 48u};
    int index;

    if (width <= 0 || height <= 0) {
        return 0;
    }
    gpu = (struct sxgl_gpu*)malloc(sizeof(*gpu));
    if (gpu == 0) {
        return 0;
    }
    memset(gpu, 0, sizeof(*gpu));
    gpu->colour_section = -1;
    gpu->depth_section = -1;
    gpu->vertex_section = -1;
    gpu->width = width;
    gpu->height = height;
    gpu->device = sxgl_gpu_device_open();
    if (gpu->device < 0) {
        free(gpu);
        return 0;
    }
    memset(&info, 0, sizeof(info));
    memset(&context, 0, sizeof(context));
    memcpy(context.debug_name, "sxgl", 5);
    if (sxgl_gpu_device_control(gpu->device, GPU_IOC_GET_INFO, &info) != 0 ||
        (info.flags & SAVANXP_GPU_INFO_FLAG_3D) == 0 ||
        sxgl_gpu_device_control(gpu->device, GPU_IOC_3D_CREATE_CONTEXT, &context) != 0) {
        sxgl_gpu_device_close(gpu->device);
        free(gpu);
        return 0;
    }
    gpu->context = context.context_id;
    gpu->depth_format = sxgl_gpu_pick_depth_format(gpu);
    if (gpu->depth_format == 0u) {
        sxgl_gpu_destroy(gpu);
        return 0;
    }

    gpu->vertex_section = sxgl_gpu_device_section(SXGL_GPU_VERTEX_BUFFER_BYTES, &view);
    gpu->vertices = (float*)view;
    if (gpu->vertex_section < 0) {
        sxgl_gpu_destroy(gpu);
        return 0;
    }
    gpu->vertex_resource = sxgl_gpu_resource(gpu, PIPE_BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_VERTEX_BUFFER,
        SXGL_GPU_VERTEX_BUFFER_BYTES, 1u, 0u, gpu->vertex_section, SXGL_GPU_VERTEX_BUFFER_BYTES);

    gpu->vertex_shader =
        sxgl_gpu_create_shader(gpu, PIPE_SHADER_VERTEX, k_vertex_shader, (uint32_t)sizeof(k_vertex_shader));
    sxgl_gpu_bind_shader(gpu, gpu->vertex_shader, PIPE_SHADER_VERTEX);

    gpu->vertex_elements = sxgl_gpu_handle(gpu);
    out = sxgl_gpu_reserve(gpu, 1u + VIRGL_OBJ_VERTEX_ELEMENTS_SIZE(4u));
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(
            VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_VERTEX_ELEMENTS, VIRGL_OBJ_VERTEX_ELEMENTS_SIZE(4u));
        out[1] = gpu->vertex_elements;
        for (index = 0; index < 4; ++index) {
            out[2 + index * 4] = k_offsets[index];
            out[3 + index * 4] = 0u;
            out[4 + index * 4] = 0u;
            out[5 + index * 4] = VIRGL_FORMAT_R32G32B32A32_FLOAT;
        }
    }
    sxgl_gpu_bind(gpu, VIRGL_OBJECT_VERTEX_ELEMENTS, gpu->vertex_elements);
    out = sxgl_gpu_reserve(gpu, 1u + VIRGL_SET_VERTEX_BUFFERS_SIZE(1u));
    if (out != 0) {
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_VERTEX_BUFFERS, 0, VIRGL_SET_VERTEX_BUFFERS_SIZE(1u));
        out[1] = SXGL_GPU_VERTEX_STRIDE;
        out[2] = 0u;
        out[3] = gpu->vertex_resource;
    }

    if (sxgl_gpu_make_targets(gpu) != 0) {
        sxgl_gpu_destroy(gpu);
        return 0;
    }
    /* A renderer can expose a depth/stencil render target without supporting
     * transfers from it. Check the initialized attachment before the context
     * can receive any rendering that software would need to preserve. */
    {
        const uint32_t* pixel = sxgl_gpu_read_pixels(gpu, GL_DEPTH_COMPONENT, 0, 0, 1, 1);
        if (pixel == 0 || sxgl_gpu_depth_stencil(gpu, pixel[0], GL_DEPTH_COMPONENT) != 0xffffffu ||
            sxgl_gpu_depth_stencil(gpu, pixel[0], GL_STENCIL_INDEX) != 0u) {
            sxgl_gpu_destroy(gpu);
            return 0;
        }
    }
    return gpu;
}

void sxgl_gpu_destroy(struct sxgl_gpu* gpu)
{
    if (gpu == 0) {
        return;
    }
    /* The textures' host copies go with the context; only the sections and
     * the owners' pointers are left to clear. */
    while (gpu->textures != 0) {
        struct sxgl_gpu_texture* texture = gpu->textures;
        gpu->textures = texture->next;
        *texture->owner = 0;
        sxgl_gpu_device_section_free(texture->section, texture->texels);
        free(texture);
    }
    /* Destroying the context destroys every resource in it. */
    if (gpu->context != 0u) {
        (void)sxgl_gpu_device_control(gpu->device, GPU_IOC_3D_DESTROY_CONTEXT, (void*)(uintptr_t)gpu->context);
    }
    sxgl_gpu_device_section_free(gpu->colour_section, gpu->colour_pixels);
    sxgl_gpu_device_section_free(gpu->depth_section, gpu->depth_pixels);
    sxgl_gpu_device_section_free(gpu->vertex_section, gpu->vertices);
    sxgl_gpu_device_close(gpu->device);
    free(gpu);
}

int sxgl_gpu_resize(struct sxgl_gpu* gpu, int width, int height)
{
    if (gpu == 0 || gpu->failed || width <= 0 || height <= 0) {
        return -1;
    }
    sxgl_gpu_release_targets(gpu);
    gpu->width = width;
    gpu->height = height;
    if (sxgl_gpu_make_targets(gpu) != 0) {
        return -1;
    }
    return sxgl_gpu_flush(gpu);
}

/* ------------------------------------------------------------------------
 * Drawing
 * ------------------------------------------------------------------------ */

static void sxgl_gpu_put(float* out, const struct sxgl_gpu_vertex* vertex, const struct sxgl_gpu_state* state)
{
    memcpy(out, vertex->clip, 4u * sizeof(float));
    memcpy(out + 4, vertex->colour, 4u * sizeof(float));
    out[8] = vertex->tex[0];
    out[9] = vertex->tex[1];
    out[10] = state->coverage ? vertex->coverage : 0.0f;
    /* TXL takes the level from w, and TXP the divisor. */
    out[11] = state->projective ? vertex->q : vertex->lod;
    memcpy(out + 12, state->fog_colour, 3u * sizeof(float));
    out[15] = vertex->fog;
}

int sxgl_gpu_triangle(struct sxgl_gpu* gpu, const struct sxgl_gpu_state* state, const struct sxgl_gpu_vertex* a,
    const struct sxgl_gpu_vertex* b, const struct sxgl_gpu_vertex* c)
{
    float* out;

    if (gpu == 0 || gpu->failed) {
        return -1;
    }
    if (gpu->vertex_count + 3u > SXGL_GPU_VERTEX_CAPACITY && sxgl_gpu_flush(gpu) != 0) {
        return -1;
    }
    sxgl_gpu_apply(gpu, state);
    if (gpu->failed) {
        return -1;
    }
    out = gpu->vertices + (size_t)gpu->vertex_count * SXGL_GPU_VERTEX_FLOATS;
    sxgl_gpu_put(out, a, state);
    sxgl_gpu_put(out + SXGL_GPU_VERTEX_FLOATS, b, state);
    sxgl_gpu_put(out + 2u * SXGL_GPU_VERTEX_FLOATS, c, state);
    gpu->vertex_count += 3u;
    return 0;
}

int sxgl_gpu_clear(struct sxgl_gpu* gpu, uint32_t colour_mask, int clear_depth, uint8_t stencil_mask,
    const float colour[4], float depth, uint8_t stencil, int x0, int y0, int x1, int y1)
{
    uint32_t* out;
    uint64_t depth_bits;
    double depth_value = (double)depth;
    uint32_t full_clear = (colour_mask == SXGL_COLOR_MASK_RGB ? PIPE_CLEAR_COLOR0 : 0u) |
        (clear_depth ? PIPE_CLEAR_DEPTH : 0u) |
        (stencil_mask == SXGL_STENCIL_MASK ? PIPE_CLEAR_STENCIL : 0u);

    if (gpu == 0 || gpu->failed) {
        return -1;
    }
    if (full_clear != 0u && x0 <= 0 && y0 <= 0 && x1 >= gpu->width && y1 >= gpu->height) {
        sxgl_gpu_close_run(gpu);
        out = sxgl_gpu_reserve(gpu, 1u + VIRGL_OBJ_CLEAR_SIZE);
        if (out == 0) {
            return -1;
        }
        memcpy(&depth_bits, &depth_value, sizeof(depth_bits));
        out[0] = VIRGL_CMD_HEADER(VIRGL_CCMD_CLEAR, 0, VIRGL_OBJ_CLEAR_SIZE);
        out[1] = full_clear;
        out[2] = sxgl_gpu_bits(colour[0]);
        out[3] = sxgl_gpu_bits(colour[1]);
        out[4] = sxgl_gpu_bits(colour[2]);
        out[5] = sxgl_gpu_bits(colour[3]);
        out[6] = (uint32_t)depth_bits;
        out[7] = (uint32_t)(depth_bits >> 32);
        out[8] = stencil;
        if (full_clear & PIPE_CLEAR_COLOR0) {
            colour_mask = 0;
        }
        if (full_clear & PIPE_CLEAR_STENCIL) {
            stencil_mask = 0;
        }
        /* Keep a whole-buffer depth clear at its original precision. */
        clear_depth = 0;
    }
    if (colour_mask == 0u && !clear_depth && stencil_mask == 0u) {
        return gpu->failed ? -1 : 0;
    }

    /* VirGL CLEAR ignores scissor and write masks. Draw a quad with the
     * clear's own scissor and write masks, bypassing fragment rejection. */
    {
        struct sxgl_gpu_state state;
        struct sxgl_gpu_vertex corners[4];
        float z = depth * 2.0f - 1.0f;
        int corner;

        memset(&state, 0, sizeof(state));
        state.viewport[2] = gpu->width;
        state.viewport[3] = gpu->height;
        state.depth_range[1] = 1.0f;
        state.scissor_test = 1;
        state.scissor[0] = x0;
        state.scissor[1] = gpu->height - y1;
        state.scissor[2] = x1 - x0;
        state.scissor[3] = y1 - y0;
        state.depth_test = clear_depth;
        state.depth_func = GL_ALWAYS;
        state.depth_mask = 1;
        state.stencil.enabled = stencil_mask != 0u;
        state.stencil.function = GL_ALWAYS;
        state.stencil.fail = GL_KEEP;
        state.stencil.depth_fail = GL_KEEP;
        state.stencil.depth_pass = GL_REPLACE;
        state.stencil.reference = stencil;
        state.stencil.write_mask = stencil_mask;
        state.alpha_func = GL_ALWAYS;
        state.blend_source = GL_ONE;
        state.blend_destination = GL_ZERO;
        state.colour_mask = colour_mask;
        state.front_face = GL_CCW;
        for (corner = 0; corner < 4; ++corner) {
            memset(&corners[corner], 0, sizeof(corners[corner]));
            corners[corner].clip[0] = (corner & 1) ? 1.0f : -1.0f;
            corners[corner].clip[1] = (corner & 2) ? 1.0f : -1.0f;
            corners[corner].clip[2] = z;
            corners[corner].clip[3] = 1.0f;
            memcpy(corners[corner].colour, colour, 4u * sizeof(float));
            corners[corner].fog = 1.0f;
        }
        if (sxgl_gpu_triangle(gpu, &state, &corners[0], &corners[1], &corners[3]) != 0 ||
            sxgl_gpu_triangle(gpu, &state, &corners[0], &corners[3], &corners[2]) != 0) {
            return -1;
        }
        sxgl_gpu_close_run(gpu);
        return 0;
    }
}

const uint32_t* sxgl_gpu_read_pixels(struct sxgl_gpu* gpu, GLenum format, int x0, int top, int x1, int bottom)
{
    struct savanxp_gpu_3d_transfer transfer = {0};
    int depth_stencil = format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX;
    uint32_t stride;

    if (gpu == 0 || sxgl_gpu_flush(gpu) != 0) {
        return 0;
    }
    stride = (uint32_t)gpu->width * 4u;
    transfer.context_id = gpu->context;
    transfer.resource_id = depth_stencil ? gpu->depth_resource : gpu->colour_resource;
    transfer.direction = SAVANXP_GPU_3D_TRANSFER_FROM_HOST;
    transfer.x = (uint32_t)x0;
    transfer.y = (uint32_t)top;
    transfer.width = (uint32_t)(x1 - x0);
    transfer.height = (uint32_t)(bottom - top);
    transfer.depth = 1u;
    transfer.stride = stride;
    transfer.offset = (uint64_t)top * stride + (uint64_t)x0 * 4u;
    if (sxgl_gpu_control(gpu, GPU_IOC_3D_TRANSFER, &transfer) != 0) {
        return 0;
    }
    return depth_stencil ? gpu->depth_pixels : gpu->colour_pixels;
}

uint32_t sxgl_gpu_depth_stencil(const struct sxgl_gpu* gpu, uint32_t pixel, GLenum format)
{
    /* S8Z24 puts stencil in the low byte, like GL_UNSIGNED_INT_24_8.
     * Z24S8 puts it in the high byte. */
    if (gpu->depth_format == VIRGL_FORMAT_S8_UINT_Z24_UNORM) {
        return format == GL_DEPTH_COMPONENT ? pixel >> 8 : pixel & 0xffu;
    }
    return format == GL_DEPTH_COMPONENT ? pixel & 0xffffffu : pixel >> 24;
}

int sxgl_gpu_read(struct sxgl_gpu* gpu, const struct sx_bitmap* colour, uint32_t alpha_bits, int x0, int y0, int x1,
    int y1)
{
    const uint32_t* pixels;
    uint32_t pitch;
    int x;
    int y;

    if (gpu == 0) {
        return -1;
    }
    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > gpu->width) {
        x1 = gpu->width;
    }
    if (y1 > gpu->height) {
        y1 = gpu->height;
    }
    if (x0 >= x1 || y0 >= y1) {
        return sxgl_gpu_flush(gpu);
    }
    pixels = sxgl_gpu_read_pixels(gpu, GL_RGBA, x0, y0, x1, y1);
    if (pixels == 0) {
        return -1;
    }
    pitch = colour->info.pitch / 4u;
    for (y = y0; y < y1; ++y) {
        const uint32_t* source = pixels + (size_t)y * (size_t)gpu->width;
        uint32_t* destination = colour->pixels + (size_t)y * pitch;
        for (x = x0; x < x1; ++x) {
            destination[x] = (source[x] & 0x00ffffffu) | alpha_bits;
        }
    }
    return 0;
}
