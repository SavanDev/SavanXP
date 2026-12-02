/* sxgltest: SxGL's GPU backend against its software rasterizer
 * (docs/roadmaps/open/VIRGL_ROADMAP.md).
 *
 * Draws each scene twice, into two bitmaps, once per backend, and compares
 * them pixel by pixel. The scenes touch what the GPU backend translates:
 * depth test and depth range, culling and front faces, smooth colour, fog,
 * blending, the alpha test, the scissor and a scissored clear; then textures
 * under each environment and filter, an update between two draws, and a
 * perspective textured quad under fog; then OpenGL 1.1 lighting, which both
 * backends take as lit vertex colours, mipmaps, points and lines, polygon
 * depth offset, colour masks, stencil, bitmaps, pixel rectangles and texture
 * coordinates (texture matrix, glTexGen, projective q), display lists against
 * the scenes they record, a scene drawn after glPopAttrib undid another, the
 * other vertex calls and array types, user clip planes, colour and fog
 * in perspective, and every texture environment over every base format with
 * texture 0 and copies from the framebuffer, 1D textures, GL_CLAMP and
 * border texels, polygon modes, edge flags and the polygon stipple, and
 * point, line and polygon smoothing, logic operations and draw buffers,
 * evaluators, and selection and feedback.
 * The two rasterizers do
 * not agree on every edge pixel, so the check is a tolerance per channel and a
 * budget of pixels allowed past it.
 *
 * Without a 3D device the GPU context falls back to software, which the test
 * reports and accepts. Prints SXGLTEST PASS or SXGLTEST FAIL.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sxgfx/gfx2d.h"
#include "sxgfx/sxgl.h"
#include "sxn/sxn.h"

#define WIDTH 160
#define HEIGHT 120
/* A channel this far apart is a different pixel. */
#define TOLERANCE 6
/* Edge pixels the two rasterizers may disagree on: 0.5% of the image. */
#define MISMATCH_BUDGET (WIDTH * HEIGHT / 200)

static int g_failures;

static void report(const char* text)
{
    (void)sxn_log(text);
}

static void check(int ok, const char* what)
{
    char line[160];

    if (ok) {
        return;
    }
    g_failures += 1;
    snprintf(line, sizeof(line), "sxgltest: FAILED %s", what);
    report(line);
}

static void quad(float x0, float y0, float x1, float y1, float z)
{
    glVertex3f(x0, y0, z);
    glVertex3f(x1, y0, z);
    glVertex3f(x1, y1, z);
    glVertex3f(x0, y1, z);
}

static void draw_scene(void)
{
    static const float fog_colour[4] = {0.3f, 0.3f, 0.6f, 1.0f};

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    /* Depth: the green quad is nearer and drawn second, the blue one is
     * farther and drawn last; green must win where they overlap. */
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glBegin(GL_QUADS);
    glColor3f(1.0f, 0.0f, 0.0f);
    quad(-0.9f, 0.1f, -0.1f, 0.9f, 0.5f);
    glColor3f(0.0f, 1.0f, 0.0f);
    quad(-0.6f, 0.3f, 0.2f, 0.8f, -0.5f);
    glColor3f(0.0f, 0.0f, 1.0f);
    quad(-0.4f, 0.2f, 0.4f, 0.6f, 0.0f);
    glEnd();
    glDisable(GL_DEPTH_TEST);

    /* Smooth colour, and a clockwise triangle that culling removes. */
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glBegin(GL_TRIANGLES);
    glColor3f(1.0f, 0.0f, 0.0f);
    glVertex3f(0.1f, 0.1f, 0.0f);
    glColor3f(0.0f, 1.0f, 0.0f);
    glVertex3f(0.9f, 0.1f, 0.0f);
    glColor3f(0.0f, 0.0f, 1.0f);
    glVertex3f(0.5f, 0.9f, 0.0f);
    glColor3f(1.0f, 1.0f, 1.0f);
    glVertex3f(0.1f, -0.1f, 0.0f);
    glVertex3f(0.9f, -0.1f, 0.0f);
    glVertex3f(0.5f, -0.9f, 0.0f);
    glEnd();
    glDisable(GL_CULL_FACE);

    /* Fog over a quad whose depth goes from near to far. */
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1.0, 1.0, -1.0, 1.0, 1.0, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 1.0f);
    glFogf(GL_FOG_END, 6.0f);
    glFogfv(GL_FOG_COLOR, fog_colour);
    glBegin(GL_QUADS);
    glColor3f(1.0f, 0.8f, 0.2f);
    glVertex3f(-0.9f, -0.9f, -1.2f);
    glVertex3f(-0.1f, -0.9f, -1.2f);
    glVertex3f(-0.1f, -0.1f, -5.0f);
    glVertex3f(-0.9f, -0.1f, -5.0f);
    glEnd();
    glDisable(GL_FOG);

    /* Blending, then the alpha test, back in orthographic projection. */
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBegin(GL_QUADS);
    glColor4f(1.0f, 1.0f, 1.0f, 0.5f);
    quad(-0.75f, -0.75f, -0.25f, -0.25f, 0.0f);
    glEnd();
    glDisable(GL_BLEND);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER, 0.5f);
    glBegin(GL_QUADS);
    glColor4f(0.0f, 1.0f, 1.0f, 0.25f); /* rejected */
    quad(0.2f, -0.9f, 0.5f, -0.6f, 0.0f);
    glColor4f(1.0f, 0.0f, 1.0f, 0.75f); /* kept */
    quad(0.6f, -0.9f, 0.9f, -0.6f, 0.0f);
    glEnd();
    glDisable(GL_ALPHA_TEST);

    /* A scissored clear and a scissored draw. */
    glEnable(GL_SCISSOR_TEST);
    glScissor(4, 4, 20, 12);
    glClearColor(1.0f, 1.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(130, 90, 24, 24);
    glBegin(GL_TRIANGLES);
    glColor3f(0.0f, 1.0f, 1.0f);
    glVertex3f(-1.0f, -1.0f, 0.0f);
    glVertex3f(1.0f, -1.0f, 0.0f);
    glVertex3f(1.0f, 1.0f, 0.0f);
    glEnd();
    glDisable(GL_SCISSOR_TEST);
}

/* An 8x8 RGBA checker: opaque red and half-transparent white, with a green
 * column so orientation shows. */
static void make_texels(unsigned char* texels, int flip)
{
    int x;
    int y;

    for (y = 0; y < 8; ++y) {
        for (x = 0; x < 8; ++x) {
            unsigned char* texel = texels + (y * 8 + x) * 4;
            int odd = ((x + y) & 1) ^ flip;
            texel[0] = x == 0 ? 0 : (odd ? 255 : 240);
            texel[1] = x == 0 ? 255 : (odd ? 255 : 30);
            texel[2] = x == 0 ? 0 : (odd ? 255 : 30);
            texel[3] = odd ? 128 : 255;
        }
    }
}

/* The corners are nudged off round numbers: where a texel edge falls exactly
 * on a pixel centre, the two rasterizers may break the tie differently, and
 * that is not a difference worth failing on. */
static void textured_quad(float x0, float y0, float x1, float y1, float repeat)
{
    x0 += 0.0131f;
    x1 -= 0.0071f;
    y0 += 0.0173f;
    y1 -= 0.0093f;
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex3f(x0, y0, 0.0f);
    glTexCoord2f(repeat, 0.0f);
    glVertex3f(x1, y0, 0.0f);
    glTexCoord2f(repeat, repeat);
    glVertex3f(x1, y1, 0.0f);
    glTexCoord2f(0.0f, repeat);
    glVertex3f(x0, y1, 0.0f);
    glEnd();
}

static void draw_textures(void)
{
    static const float fog_colour[4] = {0.2f, 0.2f, 0.2f, 1.0f};
    unsigned char texels[8 * 8 * 4];
    GLuint names[2];

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.0f, 0.0f, 0.3f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glGenTextures(2, names);
    make_texels(texels, 0);
    glBindTexture(GL_TEXTURE_2D, names[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glEnable(GL_TEXTURE_2D);

    /* MODULATE, nearest, repeated twice, tinted. */
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glColor4f(0.5f, 1.0f, 1.0f, 1.0f);
    textured_quad(-0.95f, 0.05f, -0.35f, 0.95f, 2.0f);
    /* REPLACE: the texel's colour and alpha, under blending. */
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    textured_quad(-0.3f, 0.05f, 0.3f, 0.95f, 1.0f);
    glDisable(GL_BLEND);
    /* DECAL over a coloured fragment. */
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL);
    glColor4f(0.0f, 0.0f, 1.0f, 1.0f);
    textured_quad(0.35f, 0.05f, 0.95f, 0.95f, 1.0f);

    /* The texels change between two draws: each draw has to see its own. */
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    textured_quad(-0.95f, -0.95f, -0.65f, -0.05f, 1.0f);
    make_texels(texels, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    textured_quad(-0.6f, -0.95f, -0.3f, -0.05f, 1.0f);

    /* A second texture, linear and clamped, magnified. */
    glBindTexture(GL_TEXTURE_2D, names[1]);
    make_texels(texels, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    textured_quad(-0.25f, -0.95f, 0.25f, -0.05f, 1.5f);

    /* Perspective texturing under fog. */
    glBindTexture(GL_TEXTURE_2D, names[0]);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1.0, 1.0, -1.0, 1.0, 1.0, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 1.0f);
    glFogf(GL_FOG_END, 6.0f);
    glFogfv(GL_FOG_COLOR, fog_colour);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex3f(0.3f, -0.9f, -1.2f);
    glTexCoord2f(4.0f, 0.0f);
    glVertex3f(0.9f, -0.9f, -1.2f);
    glTexCoord2f(4.0f, 4.0f);
    glVertex3f(0.9f, -0.1f, -5.0f);
    glTexCoord2f(0.0f, 4.0f);
    glVertex3f(0.3f, -0.1f, -5.0f);
    glEnd();
    glDisable(GL_FOG);
    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(2, names);
}

/* A grid of quads with one normal per vertex bent towards the edges, so that
 * per-vertex lighting varies across it: x0..x1 by y0..y1 at depth z, wound
 * clockwise when `clockwise`. */
static void lit_grid(float x0, float y0, float x1, float y1, float z, int clockwise)
{
    const int cells = 6;
    int row;
    int column;

    glBegin(GL_QUADS);
    for (row = 0; row < cells; ++row) {
        for (column = 0; column < cells; ++column) {
            static const int corners[2][4][2] = {{{0, 0}, {1, 0}, {1, 1}, {0, 1}}, {{0, 0}, {0, 1}, {1, 1}, {1, 0}}};
            int corner;
            for (corner = 0; corner < 4; ++corner) {
                float u = (float)(column + corners[clockwise][corner][0]) / (float)cells;
                float v = (float)(row + corners[clockwise][corner][1]) / (float)cells;
                glNormal3f((u - 0.5f) * 1.2f, (v - 0.5f) * 1.2f, 1.0f);
                glVertex3f(x0 + (x1 - x0) * u, y0 + (y1 - y0) * v, z);
            }
        }
    }
    glEnd();
}

/* OpenGL 1.1 lighting, which SxGL computes per vertex before either backend
 * sees a triangle: specular highlights, a local viewer, lights beyond the
 * first four, two-sided lighting choosing the back material by the facing,
 * and GL_NORMALIZE under a scaled modelview. */
static void draw_lighting(void)
{
    static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    static const float grey[4] = {0.1f, 0.1f, 0.1f, 1.0f};
    static const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    static const float warm[4] = {0.9f, 0.6f, 0.3f, 1.0f};
    static const float cool[4] = {0.2f, 0.4f, 0.9f, 1.0f};
    static const float green[4] = {0.3f, 0.8f, 0.3f, 1.0f};
    static const float back_red[4] = {0.8f, 0.2f, 0.2f, 1.0f};
    static const float light0[4] = {0.5f, 0.5f, 1.0f, 0.0f};
    static const float light5[4] = {-0.6f, 0.2f, 0.5f, 1.0f};
    static const float light7[4] = {0.0f, -1.0f, 0.6f, 0.0f};
    static const float light5_colour[4] = {0.2f, 0.6f, 0.2f, 1.0f};
    static const float light7_colour[4] = {0.5f, 0.2f, 0.6f, 1.0f};

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-0.4, 0.4, -0.3, 0.3, 1.0, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, grey);
    glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE);
    glLightfv(GL_LIGHT0, GL_POSITION, light0);
    glLightfv(GL_LIGHT5, GL_POSITION, light5);
    glLightfv(GL_LIGHT5, GL_DIFFUSE, light5_colour);
    glLightfv(GL_LIGHT5, GL_SPECULAR, white);
    glLightf(GL_LIGHT5, GL_LINEAR_ATTENUATION, 0.3f);
    glLightfv(GL_LIGHT7, GL_POSITION, light7);
    glLightfv(GL_LIGHT7, GL_DIFFUSE, light7_colour);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_LIGHT5);
    glEnable(GL_LIGHT7);

    /* Left: a shiny warm surface. */
    glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, warm);
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
    glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 24.0f);
    lit_grid(-1.1f, -0.2f, -0.2f, 0.8f, -3.0f, 0);

    /* Right: wound clockwise, so it shows its back: two-sided lighting gives
     * it the back material, lit with the normal reversed. */
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
    glMaterialfv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, green);
    glMaterialfv(GL_BACK, GL_AMBIENT_AND_DIFFUSE, back_red);
    glMaterialfv(GL_BACK, GL_EMISSION, grey);
    lit_grid(0.2f, -0.2f, 1.1f, 0.8f, -3.0f, 1);
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);
    glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, black);

    /* Bottom: the same grid scaled up, with GL_NORMALIZE on and colour
     * material feeding the diffuse colour. */
    glEnable(GL_NORMALIZE);
    glEnable(GL_COLOR_MATERIAL);
    glColorMaterial(GL_FRONT, GL_DIFFUSE);
    glColor3fv(cool);
    glPushMatrix();
    glTranslatef(0.0f, -0.65f, -3.0f);
    glScalef(2.5f, 0.8f, 1.0f);
    lit_grid(-0.4f, -0.4f, 0.4f, 0.4f, 0.0f, 0);
    glPopMatrix();

    glDisable(GL_COLOR_MATERIAL);
    glDisable(GL_NORMALIZE);
    glDisable(GL_LIGHT7);
    glDisable(GL_LIGHT5);
    glDisable(GL_LIGHT0);
    glDisable(GL_LIGHTING);
    glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_FALSE);
}

/* A 64x64 texture and its whole chain down to 1x1, level i in one colour of
 * its own, so the level a square samples shows in its colour. */
static void upload_solid_chain(void)
{
    static const uint32_t colours[7] = {0xff0000u, 0x00ff00u, 0x0000ffu, 0xffff00u, 0x00ffffu, 0xff00ffu, 0xffffffu};
    static unsigned char texels[64 * 64 * 4];
    int size = 64;
    int level;
    int index;

    for (level = 0; level < 7; ++level, size /= 2) {
        for (index = 0; index < size * size; ++index) {
            texels[index * 4 + 0] = (unsigned char)(colours[level] >> 16);
            texels[index * 4 + 1] = (unsigned char)(colours[level] >> 8);
            texels[index * 4 + 2] = (unsigned char)colours[level];
            texels[index * 4 + 3] = 255;
        }
        glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    }
}

/* A rectangle of pixel_width by pixel_height pixels centred at (x, y) in the
 * -1..1 orthographic view, s from 0 to s_repeat and t from 0 to t_repeat:
 * rho is 64 * s_repeat / pixel_width along x and 64 * t_repeat /
 * pixel_height along y. */
static void rectangle_pixels(float x, float y, int pixel_width, int pixel_height, float s_repeat, float t_repeat)
{
    float half_width = (float)pixel_width / (float)WIDTH;
    float half_height = (float)pixel_height / (float)HEIGHT;

    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex3f(x - half_width, y - half_height, 0.0f);
    glTexCoord2f(s_repeat, 0.0f);
    glVertex3f(x + half_width, y - half_height, 0.0f);
    glTexCoord2f(s_repeat, t_repeat);
    glVertex3f(x + half_width, y + half_height, 0.0f);
    glTexCoord2f(0.0f, t_repeat);
    glVertex3f(x - half_width, y + half_height, 0.0f);
    glEnd();
}

/* Mipmaps on the GPU: the levels reach it, its sampler mipmaps and the last
 * level ends the chain. Every rectangle is aligned with the screen, so the
 * texture coordinates change along one axis each and every way of computing
 * rho the specification allows gives the same lambda: the two backends must
 * agree exactly. (Under perspective lambda is the implementation's own within
 * those bounds; the host test checks SxGL's there.) No rectangle has lambda
 * between 0 and 0.5, where SxGL switches to minification at c as the
 * specification says and a GPU may switch at 0. */
static void draw_mipmaps(void)
{
    GLuint name;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glColor3f(1.0f, 1.0f, 1.0f);
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    upload_solid_chain();
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    /* Top right: lambda 2, the nearest level: level 2. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    rectangle_pixels(0.5f, 0.45f, 32, 32, 2.0f, 2.0f);
    /* Bottom right: lambda 1.5, levels 1 and 2 half and half. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    rectangle_pixels(0.5f, -0.45f, 32, 32, 1.41421356f, 1.41421356f);
    /* Top left: minified 8 times along x and twice along y; rho is the
     * larger: lambda 3, level 3. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    rectangle_pixels(-0.5f, 0.45f, 32, 16, 4.0f, 0.5f);
    /* Bottom left: lambda 0.8 rounds to level 1. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    rectangle_pixels(-0.5f, -0.45f, 32, 32, 0.87055056f, 0.87055056f);

    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(1, &name);
}

static void draw_points_and_lines(void)
{
    static const GLfloat loop[][2] = {{20.5f, 20.5f}, {46.5f, 20.5f}, {46.5f, 35.5f}, {20.5f, 35.5f}};
    static const GLubyte indices[] = {0, 1, 2, 3};
    GLuint texture;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT_AND_BACK);
    glPointSize(5);
    glBegin(GL_POINTS);
    glColor3f(0, 1, 0);
    glVertex3f(25.5f, 85.5f, 0.5f);
    glColor3f(1, 0, 0);
    glVertex3f(25.5f, 85.5f, -0.5f);
    glVertex2f(-0.5f, 60.5f);
    glEnd();
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);

    glColor3ub(64, 0, 0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, loop);
    glDrawElements(GL_LINE_LOOP, 4, GL_UNSIGNED_BYTE, indices);
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisable(GL_BLEND);

    glLineWidth(3);
    glLineStipple(2, 0x5555);
    glEnable(GL_LINE_STIPPLE);
    glEnable(GL_SCISSOR_TEST);
    glScissor(62, 0, WIDTH - 62, HEIGHT);
    glColor3f(1, 1, 0);
    glBegin(GL_LINE_STRIP);
    glVertex2f(61.5f, 84.5f);
    glVertex2f(68.5f, 84.5f);
    glVertex2f(97.5f, 84.5f);
    glEnd();
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_LINE_STIPPLE);

    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    upload_solid_chain();
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glEnable(GL_TEXTURE_2D);
    glBegin(GL_POINTS);
    glTexCoord2f(0.5f, 0.5f);
    glVertex2f(94.5f, 50.5f);
    glEnd();
    glBegin(GL_LINES);
    glTexCoord2f(0, 0);
    glVertex2f(105.5f, 50.5f);
    glTexCoord2f(2, 0);
    glVertex2f(137.5f, 50.5f);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(1, &texture);

    glPointSize(1);
    glLineWidth(1);
}

static void offset_slope_quad(float x0, float y0, float depth_shift)
{
    glBegin(GL_QUADS);
    glVertex3f(x0, y0, 0.5f - depth_shift);
    glVertex3f(x0 + 32, y0, -0.5f - depth_shift);
    glVertex3f(x0 + 32, y0 + 24, -0.5f - depth_shift);
    glVertex3f(x0, y0 + 24, 0.5f - depth_shift);
    glEnd();
}

static void draw_polygon_offset(void)
{
    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0, 0, 0, 1);
    glClearDepth(1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);

    glEnable(GL_DEPTH_TEST);
    glColor3f(1, 0, 0);
    glBegin(GL_QUADS);
    quad(8, 8, 40, 32, 0);
    quad(56, 8, 88, 32, 0);
    glEnd();
    offset_slope_quad(8, 50, 0);
    offset_slope_quad(56, 50, 0);

    glColor3f(0, 1, 0);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(0, -32);
    glBegin(GL_QUADS);
    quad(8, 8, 40, 32, 0);
    glEnd();
    glPolygonOffset(0, 32);
    glBegin(GL_QUADS);
    quad(56, 8, 88, 32, 0);
    glEnd();
    glPolygonOffset(-1, 0);
    offset_slope_quad(8, 50, 3.0f / 128.0f);
    glPolygonOffset(-0.5f, 0);
    offset_slope_quad(56, 50, 3.0f / 128.0f);

    /* Verify that the closer biased depth survived even with offset off. */
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDepthFunc(GL_GREATER);
    glColor3f(0, 0, 1);
    glBegin(GL_QUADS);
    quad(16, 16, 24, 24, 0);
    glEnd();

    /* While fill offset is active, neither a scissored depth clear nor the
     * internal quads for native points and lines should receive it. */
    glEnable(GL_POLYGON_OFFSET_FILL);
    glEnable(GL_POLYGON_OFFSET_POINT);
    glEnable(GL_POLYGON_OFFSET_LINE);
    glPolygonOffset(0, 16777216.0f);
    glDepthFunc(GL_EQUAL);
    glColor3f(1, 0, 1);
    glBegin(GL_QUADS);
    quad(100, 50, 132, 74, 0);
    glEnd();
    glEnable(GL_SCISSOR_TEST);
    glScissor(100, 8, 32, 32);
    glClearDepth(0.5);
    glClear(GL_DEPTH_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glDepthFunc(GL_EQUAL);
    glColor3f(1, 1, 0);
    glBegin(GL_POINTS);
    glVertex2f(108.5f, 20.5f);
    glEnd();
    glBegin(GL_LINES);
    glVertex2f(116.5f, 20.5f);
    glVertex2f(128.5f, 20.5f);
    glEnd();

    glDisable(GL_POLYGON_OFFSET_POINT);
    glDisable(GL_POLYGON_OFFSET_LINE);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
}

static void draw_colour_mask(void)
{
    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(40.0f / 255, 80.0f / 255, 120.0f / 255, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);

    glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    glClearColor(192.0f / 255, 16.0f / 255, 48.0f / 255, 0);
    glClearDepth(0.75);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_EQUAL);
    glColor3ub(224, 0, 112);
    glBegin(GL_QUADS);
    quad(8, 48, 40, 72, -0.5f);
    glEnd();
    glDisable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glEnable(GL_SCISSOR_TEST);
    glScissor(8, 8, 32, 24);
    glClearColor(0, 160.0f / 255, 0, 1);
    glClearDepth(0.25);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glColor3ub(16, 32, 48);
    glBegin(GL_QUADS);
    quad(56, 8, 88, 32, 0);
    glEnd();

    glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    glBlendFunc(GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA);
    glColor4ub(128, 144, 160, 0);
    glBegin(GL_QUADS);
    quad(56, 48, 88, 72, 0);
    glEnd();
    glDisable(GL_BLEND);

    glColorMask(GL_FALSE, GL_FALSE, GL_TRUE, GL_FALSE);
    glColor3ub(255, 255, 224);
    glPointSize(3);
    glBegin(GL_POINTS);
    glVertex2f(16.5f, 20.5f);
    glEnd();
    glBegin(GL_LINES);
    glVertex2f(24.5f, 20.5f);
    glVertex2f(36.5f, 20.5f);
    glEnd();
    glPointSize(1);

    /* Neither a masked clear nor a draw with RGB off may damage colour.
     * Both still affect the visibility of later draws. */
    glEnable(GL_DEPTH_TEST);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glClearColor(0, 0, 0, 1);
    glClearDepth(0.375);
    glScissor(104, 8, 16, 24);
    glEnable(GL_SCISSOR_TEST);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glBegin(GL_QUADS);
    quad(104, 48, 136, 72, 0.5f);
    glEnd();
    glFinish();

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glColor3ub(16, 32, 64);
    glBegin(GL_QUADS);
    quad(104, 8, 136, 32, 0);
    quad(104, 48, 136, 72, 0);
    glEnd();
    glDisable(GL_DEPTH_TEST);
}

static void stencil_quad(float x0, float y0, float x1, float y1, float z)
{
    glBegin(GL_QUADS);
    quad(x0, y0, x1, y1, z);
    glEnd();
}

static void draw_stencil(void)
{
    static const struct {
        GLenum operation;
        GLint initial;
        GLint reference;
        GLuint mask;
        GLint expected;
    } operations[] = {
        {GL_INCR, 255, 0, 0xff, 255}, {GL_DECR, 0, 0, 0xff, 0},
        {GL_INVERT, 0x35, 0, 0xff, 0xca}, {GL_INCR, 0x7f, 0, 0xf0, 0x8f},
        {GL_ZERO, 0xbe, 0, 0x0f, 0xb0}, {GL_REPLACE, 0xa0, 0x3c, 0x0f, 0xac},
    };
    static const struct {
        GLenum function;
        float z;
        GLubyte alpha;
        GLint expected;
    } branches[] = {
        {GL_NEVER, -0.5f, 0, 10}, {GL_NEVER, 0.5f, 255, 0},
        {GL_ALWAYS, -0.5f, 255, 11}, {GL_ALWAYS, 0.5f, 255, 9},
    };
    GLint bits = 0;
    unsigned i;

    glGetIntegerv(GL_STENCIL_BITS, &bits);
    check(bits == 8, "eight stencil bits on the active backend");
    glViewport(0, 0, WIDTH, HEIGHT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glClearColor(0, 0, 0, 1);
    glClearDepth(0.5);
    glClearStencil(0xa5);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    /* Full masked clear, then a scissored clear even with fragment tests
     * set to reject. The depth mask protects the simultaneous depth clear. */
    glStencilMask(0x0f);
    glClearStencil(0x33);
    glClear(GL_STENCIL_BUFFER_BIT);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_NEVER, 0, 0xff);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_NEVER, 1);
    glDepthMask(GL_FALSE);
    glClearDepth(0);
    glScissor(16, 8, 40, 16);
    glEnable(GL_SCISSOR_TEST);
    glStencilMask(0xf0);
    glClearStencil(0x5a);
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_ALPHA_TEST);
    glDepthMask(GL_TRUE);
    glStencilMask(0xff00);
    glClearStencil(0);
    glClear(GL_STENCIL_BUFFER_BIT);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glStencilFunc(GL_EQUAL, 0x53, 0xff);
    glColor3ub(0, 255, 0);
    stencil_quad(8, 4, 72, 32, 0.5f);
    glDisable(GL_DEPTH_TEST);
    glStencilFunc(GL_EQUAL, 0xe3, 0x8f);
    glColor3ub(0, 0, 255);
    stencil_quad(8, 4, 72, 32, 0);

    /* The same buffer controls points and lines, and respects their scissor. */
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glStencilMask(0xff);
    glStencilFunc(GL_ALWAYS, 44, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glEnable(GL_SCISSOR_TEST);
    glScissor(80, 4, 20, 28);
    glBegin(GL_POINTS);
    glVertex2f(88.5f, 20.5f);
    glEnd();
    glBegin(GL_LINES);
    glVertex2f(92.5f, 20.5f);
    glVertex2f(110.5f, 20.5f);
    glEnd();
    glDisable(GL_SCISSOR_TEST);
    glFinish();
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glStencilFunc(GL_EQUAL, 44, 0xff);
    glColor3ub(255, 255, 0);
    stencil_quad(80, 4, 120, 32, 0);

    for (i = 0; i < sizeof(operations) / sizeof(operations[0]); ++i) {
        int x = 8 + (int)i * 24;
        glEnable(GL_SCISSOR_TEST);
        glScissor(x, 40, 16, 16);
        glStencilMask(0xff);
        glClearStencil(operations[i].initial);
        glClear(GL_STENCIL_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glStencilMask(operations[i].mask);
        glStencilFunc(GL_ALWAYS, operations[i].reference, 0);
        glStencilOp(GL_KEEP, GL_KEEP, operations[i].operation);
        stencil_quad((float)x, 40, (float)x + 16, 56, 0);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glStencilFunc(GL_EQUAL, operations[i].expected, 0xff);
        glColor3ub(0, 255, 255);
        stencil_quad((float)x, 40, (float)x + 16, 56, 0);
    }

    glStencilMask(0xff);
    glClearDepth(0.5);
    glClearStencil(10);
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER, 0.5f);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glStencilOp(GL_ZERO, GL_INCR, GL_DECR);
    for (i = 0; i < sizeof(branches) / sizeof(branches[0]); ++i) {
        float x = 8.0f + (float)i * 32.0f;
        glStencilFunc(branches[i].function, 0, 0xff);
        glColor4ub(255, 0, 0, branches[i].alpha);
        stencil_quad(x, 72, x + 24, 96, branches[i].z);
    }
    glDisable(GL_ALPHA_TEST);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glColor3ub(255, 0, 255);
    for (i = 0; i < sizeof(branches) / sizeof(branches[0]); ++i) {
        float x = 8.0f + (float)i * 32.0f;
        glStencilFunc(GL_EQUAL, branches[i].expected, 0xff);
        stencil_quad(x, 72, x + 24, 96, 0.25f);
    }
    glDepthMask(GL_TRUE);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
}

static void draw_bitmaps(void)
{
    static const GLubyte mask[] = {0xff, 0xff, 0x80, 0x01, 0x00, 0x02};
    static const GLubyte pair[] = {0xc0};
    GLfloat position[4];
    GLboolean valid;

    glViewport(0, 0, WIDTH, HEIGHT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glClearColor(0, 0, 0, 1);
    glClearDepth(0.5);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    glColor3ub(255, 255, 0);
    glRasterPos2f(20.5f, 20.5f);
    glColor3ub(255, 0, 0);
    glPixelStoref(GL_UNPACK_ROW_LENGTH, 8.7f);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 7);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    glPixelStorei(GL_UNPACK_LSB_FIRST, 1);
    glScissor(20, 19, 20, 4);
    glEnable(GL_SCISSOR_TEST);
    glBitmap(3, 2, 0.75f, 0.75f, 8.0f, 0.0f, mask);
    glDisable(GL_SCISSOR_TEST);
    glGetFloatv(GL_CURRENT_RASTER_POSITION, position);
    check(position[0] > 28.49f && position[0] < 28.51f && position[1] > 20.49f && position[1] < 20.51f, "bitmap motion is applied even when parts are scissored");
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_LSB_FIRST, 0);
    glBitmap(2, 1, 0, 0, 0, 0, pair);

    glRasterPos2i(-1, 40);
    glBitmap(2, 1, -41, 0, 41, 0, pair);
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(!valid, "Bitmap preserves an invalid current raster position");

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glEnable(GL_ALPHA_TEST);
    glDepthFunc(GL_LESS);
    glAlphaFunc(GL_GREATER, 0.5f);
    glStencilFunc(GL_ALWAYS, 5, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glColor4ub(255, 255, 255, 0);
    glRasterPos3f(40.5f, 50.5f, 1);
    glBitmap(2, 1, 0, 0, 0, 0, pair);
    glColor4ub(255, 255, 255, 255);
    glRasterPos3f(41.5f, 50.5f, 1);
    glBitmap(2, 1, 0, 0, 0, 0, pair);
    glRasterPos3f(43.5f, 50.5f, -1);
    glBitmap(2, 1, 0, 0, 0, 0, pair);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_ALPHA_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilFunc(GL_EQUAL, 5, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glColor3ub(0, 255, 255);
    glRasterPos2f(40.5f, 50.5f);
    glBitmap(5, 1, 0, 0, 0, 0, (const GLubyte[]){0xf8});
    glDisable(GL_STENCIL_TEST);
}

static void draw_pixel_rectangles(void)
{
    static const GLubyte rgb[] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0};
    static const GLfloat z[] = {0.25f, 0.5f};
    static const GLubyte indices[] = {1, 2, 3, 4};
    static const GLuint stencil_map[] = {0, 7, 9, 11};
    GLubyte rgba[8] = {0};
    GLubyte read_stencil[6] = {0, 0, 0xee, 0xee, 0, 0};
    GLfloat depth[2] = {0};

    glViewport(0, 0, WIDTH, HEIGHT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glClearColor(0, 0, 0, 1);
    glClearDepth(0.75);
    glClearStencil(0xa0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glRasterPos2f(26.75f, 12.25f);
    glPixelZoom(-2.0f, 2.0f);
    glDrawPixels(2, 2, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    glReadPixels(23, 12, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    check(rgba[0] == 0 && rgba[1] == 255 && rgba[2] == 0 && rgba[3] == 255 && rgba[5] == 255,
        "readback sees the current queued colour rectangle");
    glReadPixels(25, 14, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    check(rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 255 && rgba[3] == 255,
        "colour readback selects the other source row in GL coordinates");
    glPixelZoom(1, 1);
    glRasterPos2f(24.25f, 12.25f);
    glPixelTransferf(GL_GREEN_SCALE, 0);
    glPixelTransferf(GL_BLUE_BIAS, 1);
    glCopyPixels(23, 12, 4, 2, GL_COLOR);
    glPixelTransferf(GL_GREEN_SCALE, 1);
    glPixelTransferf(GL_BLUE_BIAS, 0);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
    glColor3ub(255, 255, 255);
    glRasterPos2f(45.25f, 20.25f);
    glDrawPixels(1, 2, GL_DEPTH_COMPONENT, GL_FLOAT, z);
    glReadPixels(45, 20, 1, 2, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    check(depth[0] > 0.249999f && depth[0] < 0.250001f && depth[1] > 0.499999f && depth[1] < 0.500001f,
        "depth readback returns both rows of the native depth attachment");
    glRasterPos2f(46.25f, 20.25f);
    glPixelTransferf(GL_DEPTH_BIAS, 0.125f);
    glCopyPixels(45, 20, 1, 2, GL_DEPTH);
    glPixelTransferf(GL_DEPTH_BIAS, 0);
    glReadPixels(46, 20, 1, 2, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    check(depth[0] > 0.374999f && depth[0] < 0.375001f && depth[1] > 0.624999f && depth[1] < 0.625001f,
        "depth copy writes the transferred values");

    glDepthFunc(GL_NEVER);
    glStencilMask(0x0f);
    glPixelMapuiv(GL_PIXEL_MAP_S_TO_S, 4, stencil_map);
    glPixelTransferi(GL_MAP_STENCIL, 1);
    glRasterPos2f(75.25f, 35.25f);
    glDrawPixels(2, 2, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, indices);
    glPixelTransferi(GL_MAP_STENCIL, 0);
    glPixelTransferi(GL_INDEX_OFFSET, 1);
    glRasterPos2f(76.25f, 35.25f);
    glCopyPixels(75, 35, 2, 2, GL_STENCIL);
    glPixelTransferi(GL_INDEX_OFFSET, 0);
    glReadPixels(76, 35, 2, 2, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, read_stencil);
    check(read_stencil[0] == 0xa8 && read_stencil[1] == 0xaa &&
            read_stencil[4] == 0xac && read_stencil[5] == 0xa1 &&
            read_stencil[2] == 0xee && read_stencil[3] == 0xee,
        "stencil read and overlap copy preserve rows, stencil mask and index transfer");

    glDisable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_EQUAL, 0xac, 0xff);
    glColor3ub(0, 255, 255);
    glRasterPos2f(76.25f, 36.25f);
    glBitmap(2, 1, 0, 0, 0, 0, (const GLubyte[]){0xc0});
    glDisable(GL_STENCIL_TEST);
    glStencilMask(0xff);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

/* Texture matrix, glTexGen and projective texturing. The rectangles use a
 * two by two texture, so each has few texel edges. */
static void draw_texture_coordinates(void)
{
    static const uint32_t texels[4] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffffffu};
    static const GLfloat s_object[4] = {1.5f / 64.0f, 0.0f, 0.0f, 0.0f};
    static const GLfloat q_object[4] = {1.0f / 64.0f, 0.0f, 0.0f, 1.0f};
    static const GLfloat s_eye[4] = {1.0f / 64.0f, 0.0f, 0.0f, 0.0f};
    static const GLfloat t_eye[4] = {0.0f, 1.0f / 48.0f, 0.0f, 0.0f};
    GLuint name;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glColor3f(1.0f, 1.0f, 1.0f);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_BGRA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);

    /* Bottom left: the texture matrix shifts s by half. */
    glMatrixMode(GL_TEXTURE);
    glPushMatrix();
    glTranslatef(0.5f, 0.0f, 0.0f);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0);
    glVertex2f(8, 8);
    glTexCoord2f(1, 0);
    glVertex2f(72, 8);
    glTexCoord2f(1, 1);
    glVertex2f(72, 56);
    glTexCoord2f(0, 1);
    glVertex2f(8, 56);
    glEnd();
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);

    /* Bottom right: q grows from 1 to 2, so s / q reaches 0.5 half way. */
    glTexCoord2f(0.0f, 0.25f);
    glPushMatrix();
    glTranslatef(88.0f, 8.0f, 0.0f);
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
    glTexGenfv(GL_S, GL_OBJECT_PLANE, s_object);
    glTexGeni(GL_Q, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
    glTexGenfv(GL_Q, GL_OBJECT_PLANE, q_object);
    glEnable(GL_TEXTURE_GEN_S);
    glEnable(GL_TEXTURE_GEN_Q);
    glBegin(GL_QUADS);
    quad(0, 0, 64, 40, 0);
    glEnd();
    glBegin(GL_LINES);
    glVertex2f(0.0f, 44.5f);
    glVertex2f(64.0f, 44.5f);
    glEnd();
    glDisable(GL_TEXTURE_GEN_Q);

    /* Top left: the eye plane keeps the modelview it was set under. */
    glLoadIdentity();
    glTranslatef(8.0f, 64.0f, 0.0f);
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
    glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
    glTexGenfv(GL_S, GL_EYE_PLANE, s_eye);
    glTexGenfv(GL_T, GL_EYE_PLANE, t_eye);
    glEnable(GL_TEXTURE_GEN_T);
    glLoadIdentity();
    glBegin(GL_QUADS);
    quad(8, 64, 72, 112, 0);
    glEnd();

    /* Top right: a sphere map in perspective, over a plane facing the eye.
     * Left of the axis the reflection leans to s < 0.5. */
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1, 1, -0.75, 0.75, 1, 10);
    glMatrixMode(GL_MODELVIEW);
    glViewport(88, 64, 64, 48);
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
    glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
    glNormal3f(0, 0, 1);
    glBegin(GL_QUADS);
    quad(-2, -1.5f, 2, 1.5f, -2);
    glEnd();

    glDisable(GL_TEXTURE_GEN_S);
    glDisable(GL_TEXTURE_GEN_T);
    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(1, &name);
    glViewport(0, 0, WIDTH, HEIGHT);
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glLoadIdentity();
}

/* Records a scene and draws it through a list that calls its list. */
static void draw_listed(void (*scene)(void))
{
    GLuint list = glGenLists(2);

    glNewList(list, GL_COMPILE);
    scene();
    glEndList();
    glNewList(list + 1, GL_COMPILE);
    glCallList(list);
    glEndList();
    /* What GL_COMPILE drew, if anything, shows in the cleared frame. */
    glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glCallList(list + 1);
    glDeleteLists(list, 2);
}

static void draw_listed_scene(void)
{
    draw_listed(draw_scene);
}

static void draw_listed_points_and_lines(void)
{
    draw_listed(draw_points_and_lines);
}

/* Moves the state both backends translate, draws with it, and lets
 * glPopAttrib undo it: the scene after it is the one drawn without. */
static void draw_after_pop(void)
{
    static const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};

    glPushAttrib(GL_ALL_ATTRIB_BITS);
    draw_points_and_lines();
    glEnable(GL_LIGHTING);
    glEnable(GL_COLOR_MATERIAL);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, red);
    glShadeModel(GL_FLAT);
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogfv(GL_FOG_COLOR, red);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_NEVER, 1, 0xff);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_NEVER, 0.5f);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ZERO, GL_ONE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_NEVER);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT_AND_BACK);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(5.0f, 5.0f);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glDepthMask(GL_FALSE);
    glEnable(GL_SCISSOR_TEST);
    glScissor(3, 3, 5, 5);
    glViewport(7, 7, 20, 20);
    glDepthRange(0.4, 0.6);
    glBegin(GL_QUADS);
    quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f);
    glEnd();
    glPopAttrib();
    draw_scene();
}

/* Vertices with w, texture coordinates with q, integer colours and arrays of
 * every width. Colours are constant per primitive and edges axis-aligned. */
static void draw_vertex_variants(void)
{
    static const uint32_t texels[4] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffffffu};
    static const GLshort shorts[8] = {88, 8, 152, 8, 152, 56, 88, 56};
    static const GLdouble tex[16] = {0, 0, 0, 2, 2, 0, 0, 2, 2, 2, 0, 2, 0, 2, 0, 2};
    static const struct {
        GLubyte colour[4];
        GLfloat position[3];
    } interleaved[4] = {{{255, 0, 255, 255}, {8, 64, 0}}, {{255, 0, 255, 255}, {72, 64, 0}},
        {{255, 0, 255, 255}, {72, 112, 0}}, {{255, 0, 255, 255}, {8, 112, 0}}};
    static const GLushort colours[3] = {0, 65535, 65535};
    GLuint name;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_BGRA, GL_UNSIGNED_BYTE, texels);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glColor3i(0x7fffffff, 0x7fffffff, 0x7fffffff);

    /* Bottom left: w 2 doubles the coordinates, q 4 the texture's. */
    glEnable(GL_TEXTURE_2D);
    glBegin(GL_QUADS);
    glTexCoord4i(0, 0, 0, 4);
    glVertex4i(16, 16, 0, 2);
    glTexCoord4s(4, 0, 0, 4);
    glVertex4s(144, 16, 0, 2);
    glTexCoord4d(4, 4, 0, 4);
    glVertex4d(144, 112, 0, 2);
    glTexCoord4f(0, 4, 0, 4);
    glVertex4f(16, 112, 0, 2);
    glEnd();
    /* Bottom right: arrays of shorts and doubles. */
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glVertexPointer(2, GL_SHORT, 0, shorts);
    glTexCoordPointer(4, GL_DOUBLE, 0, tex);
    glDrawArrays(GL_QUADS, 0, 4);
    glDisable(GL_TEXTURE_2D);
    /* Top left: interleaved. */
    glInterleavedArrays(GL_C4UB_V3F, 0, interleaved);
    glDrawArrays(GL_QUADS, 0, 4);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
    /* Top right: a rectangle. */
    glColor3usv(colours);
    glRects(88, 64, 152, 112);
    glColor3ub(255, 255, 255);
    glTexCoord1s(0);
    glDeleteTextures(1, &name);
}

/* User clip planes over polygons, points and lines, textured and smooth, one
 * polygon through the eye plane in perspective, and a depth-offset decal. */
static void draw_clip_planes(void)
{
    static const uint32_t texels[4] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffffffu};
    static const GLdouble left[4] = {1, 0, 0, -24};
    static const GLdouble slanted[4] = {1, 1, 0, -60};
    static const GLdouble right[4] = {-1, 0, 0, 64};
    static const GLdouble far_floor[4] = {0, 0, -1, -2};
    GLuint name;
    int x;

    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, 0, HEIGHT, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_BGRA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glColor3ub(255, 255, 255);

    /* Bottom left: a textured square cut by three planes, blended so a pixel
     * drawn twice shows, under a decal with polygon offset. */
    glClipPlane(GL_CLIP_PLANE0, left);
    glClipPlane(GL_CLIP_PLANE2, slanted);
    glClipPlane(GL_CLIP_PLANE5, right);
    glEnable(GL_CLIP_PLANE0);
    glEnable(GL_CLIP_PLANE2);
    glEnable(GL_CLIP_PLANE5);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glEnable(GL_TEXTURE_2D);
    glColor3ub(100, 100, 100);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0);
    glVertex2i(8, 8);
    glTexCoord2f(1, 0);
    glVertex2i(72, 8);
    glTexCoord2f(1, 1);
    glVertex2i(72, 56);
    glTexCoord2f(0, 1);
    glVertex2i(8, 56);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-1.0f, -4.0f);
    glColor3ub(0, 0, 100);
    glRecti(44, 8, 72, 56);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    /* Top left: points and lines under two of them. */
    glDisable(GL_CLIP_PLANE2);
    glColor3ub(255, 255, 0);
    glBegin(GL_POINTS);
    for (x = 10; x < 72; x += 4) {
        glVertex2f((GLfloat)x + 0.5f, 70.5f);
    }
    glEnd();
    glBegin(GL_LINES);
    glVertex2f(8.0f, 80.5f);
    glVertex2f(72.0f, 80.5f);
    glVertex2f(72.0f, 110.5f);
    glVertex2f(8.0f, 90.5f);
    glEnd();

    /* Above them, a smooth strip. */
    glEnable(GL_CLIP_PLANE2);
    glBegin(GL_QUADS);
    glColor3ub(255, 0, 0);
    glVertex2i(8, 112);
    glVertex2i(72, 112);
    glColor3ub(0, 0, 255);
    glVertex2i(72, 119);
    glVertex2i(8, 119);
    glEnd();
    glDisable(GL_CLIP_PLANE2);

    /* Right: a smooth floor that passes behind the eye, cut ahead of it. */
    glDisable(GL_CLIP_PLANE0);
    glDisable(GL_CLIP_PLANE5);
    glClipPlane(GL_CLIP_PLANE1, far_floor);
    glEnable(GL_CLIP_PLANE1);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1, 1, -1, 1, 1, 100);
    glViewport(88, 8, 64, 104);
    glBegin(GL_QUADS);
    glColor3ub(255, 0, 0);
    glVertex3i(-40, -1, 6);
    glColor3ub(0, 255, 0);
    glVertex3i(40, -1, 6);
    glColor3ub(0, 0, 255);
    glVertex3i(40, -1, -60);
    glColor3ub(255, 255, 255);
    glVertex3i(-40, -1, -60);
    glEnd();
    glDeleteTextures(1, &name);
    glMatrixMode(GL_MODELVIEW);
    glPopAttrib();
    glMatrixMode(GL_MODELVIEW);
}

/* Smooth, fogged polygons and a line in perspective that cross every side of
 * the frustum: colour and fog are the whole polygon's, not the cut one's. */
static void draw_perspective_colour(void)
{
    static const float fog_colour[4] = {0.0f, 0.0f, 0.4f, 1.0f};

    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1, 1, -0.75, 0.75, 1, 100);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glBegin(GL_QUADS);
    glColor3ub(255, 0, 0);
    glVertex3i(-40, -1, 20);
    glColor3ub(0, 255, 0);
    glVertex3i(40, -1, 20);
    glColor3ub(0, 0, 255);
    glVertex3i(40, -1, -60);
    glColor3ub(255, 255, 255);
    glVertex3i(-40, -1, -60);
    glEnd();
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 0.0f);
    glFogf(GL_FOG_END, 60.0f);
    glFogfv(GL_FOG_COLOR, fog_colour);
    glEnable(GL_FOG);
    glBegin(GL_QUADS);
    glColor3ub(255, 255, 0);
    glVertex3i(-30, 1, -1);
    glVertex3i(30, 1, -1);
    glColor3ub(255, 0, 255);
    glVertex3i(30, 1, -55);
    glVertex3i(-30, 1, -55);
    glEnd();
    glDisable(GL_FOG);
    glBegin(GL_LINES);
    glColor3ub(0, 0, 0);
    glVertex3f(0.5f, -0.5f, 1.0f);
    glColor3ub(255, 255, 255);
    glVertex3f(0.5f, -0.5f, -40.0f);
    glEnd();
    glPopAttrib();
}

/* A textured rectangle in window coordinates, its corner at (x, y). */
static void window_rectangle(float x, float y, int width, int height)
{
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex2f(x, y);
    glTexCoord2f(1.0f, 0.0f);
    glVertex2f(x + (float)width, y);
    glTexCoord2f(1.0f, 1.0f);
    glVertex2f(x + (float)width, y + (float)height);
    glTexCoord2f(0.0f, 1.0f);
    glVertex2f(x, y + (float)height);
    glEnd();
}

/* Every environment over every base format, with blending so that alpha
 * shows, on texture 0 (filled from a framebuffer copy) and on a named one. The
 * environment colour changes between draws, and goes back to one used before
 * a draw that did not need it. */
static void draw_texture_environments(void)
{
    static const GLint formats[6] = {GL_ALPHA8, GL_LUMINANCE8, GL_LUMINANCE8_ALPHA8, GL_INTENSITY8, GL_RGB8, GL_RGBA8};
    static const GLint modes[4] = {GL_REPLACE, GL_MODULATE, GL_BLEND, GL_DECAL};
    static const float orange[4] = {1.0f, 0.5f, 0.1f, 0.25f};
    static const float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    unsigned char texels[4 * 4 * 4];
    GLuint name;
    int row;
    int column;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.2f, 0.1f, 0.4f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, WIDTH, 0.0, HEIGHT, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    for (row = 0; row < 16; ++row) {
        texels[row * 4] = (unsigned char)(row * 16);
        texels[row * 4 + 1] = (unsigned char)(255 - row * 12);
        texels[row * 4 + 2] = (unsigned char)(row * 5 + 60);
        texels[row * 4 + 3] = (unsigned char)(40 + row * 13);
    }
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, orange);
    glColor4f(0.9f, 0.4f, 0.6f, 0.7f);
    for (column = 0; column < 6; ++column) {
        glTexImage2D(GL_TEXTURE_2D, 0, formats[column], 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
        for (row = 0; row < 4; ++row) {
            if (modes[row] == GL_DECAL && column < 4) {
                continue; /* undefined */
            }
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, modes[row]);
            window_rectangle(2.0f + (float)column * 20.0f, 2.0f + (float)row * 20.0f, 16, 16);
        }
    }
    /* GL_BLEND black after a draw that needed no constant, and orange again. */
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND);
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, black);
    window_rectangle(122.0f, 2.0f, 16, 16);
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, orange);
    window_rectangle(122.0f, 22.0f, 16, 16);
    glDisable(GL_BLEND);

    /* Texture 0, from what has just been drawn; then a piece of it again,
     * after a draw that still sees the first copy. */
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glBindTexture(GL_TEXTURE_2D, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, 32, 32, 0);
    window_rectangle(2.0f, 84.0f, 32, 32);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 80, 60, 16, 16);
    window_rectangle(42.0f, 84.0f, 32, 32);
    /* Points and lines take the environment too. */
    glBindTexture(GL_TEXTURE_2D, name);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND);
    glTexCoord2f(0.6f, 0.6f);
    glPointSize(9.0f);
    glBegin(GL_POINTS);
    glVertex2f(100.5f, 100.5f);
    glEnd();
    glPointSize(1.0f);
    glBegin(GL_LINES);
    glVertex2f(110.5f, 90.5f);
    glVertex2f(150.5f, 90.5f);
    glEnd();
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glBindTexture(GL_TEXTURE_2D, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, 0, GL_RGB, GL_UNSIGNED_BYTE, 0);
    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(1, &name);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
}

static int channel_distance(uint32_t a, uint32_t b, int shift)
{
    int left = (int)((a >> shift) & 0xffu);
    int right = (int)((b >> shift) & 0xffu);
    return left > right ? left - right : right - left;
}

static uint32_t pixel_at(const struct sx_bitmap* bitmap, int x, int y)
{
    return bitmap->pixels[(size_t)y * (bitmap->info.pitch / 4u) + (size_t)x] & 0x00ffffffu;
}

/* A textured rectangle in window coordinates, s from s0 to s1 and t from t0
 * to t1. */
static void st_rectangle(float x, float y, float width, float height, float s0, float s1, float t0, float t1)
{
    glBegin(GL_QUADS);
    glTexCoord2f(s0, t0);
    glVertex2f(x, y);
    glTexCoord2f(s1, t0);
    glVertex2f(x + width, y);
    glTexCoord2f(s1, t1);
    glVertex2f(x + width, y + height);
    glTexCoord2f(s0, t1);
    glVertex2f(x, y + height);
    glEnd();
}

/* An 8x8 image of four colours in quadrants, with a ring of blue and green
 * around it when `border`; the levels below are solid colours. */
static void upload_bordered(GLenum target, int border, int levels)
{
    static const unsigned char quadrants[4][4] = {
        {230, 40, 40, 255}, {40, 200, 60, 255}, {250, 220, 30, 255}, {255, 255, 255, 160}};
    static const unsigned char solid[6][4] = {
        {200, 0, 200, 255}, {0, 200, 200, 255}, {120, 60, 0, 255}, {0, 0, 0, 255}, {90, 90, 90, 255},
        {255, 128, 0, 255}};
    unsigned char texels[10 * 10 * 4];
    int level;

    for (level = 0; level < levels; ++level) {
        int size = (8 >> level) + 2 * border;
        int rows = target == GL_TEXTURE_1D ? 1 : size;
        int x, y;
        for (y = 0; y < rows; ++y) {
            for (x = 0; x < size; ++x) {
                unsigned char* texel = texels + (y * size + x) * 4;
                int inner_x = x - border, inner_y = target == GL_TEXTURE_1D ? 0 : y - border;
                int inner = (8 >> level);
                if (inner_x < 0 || inner_x >= inner || inner_y < 0 || inner_y >= inner) {
                    texel[0] = 0;
                    texel[1] = inner_x < 0 || inner_y < 0 ? 60 : 230;
                    texel[2] = inner_x < 0 || inner_y < 0 ? 240 : 40;
                    texel[3] = 255;
                } else if (level == 0) {
                    memcpy(texel, quadrants[(inner_x * 2 / inner) + (inner_y * 2 / inner) * 2], 4);
                } else {
                    memcpy(texel, solid[level - 1], 4);
                }
            }
        }
        if (target == GL_TEXTURE_1D) {
            glTexImage1D(GL_TEXTURE_1D, level, GL_RGBA, size, border, GL_RGBA, GL_UNSIGNED_BYTE, texels);
        } else {
            glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, size, size, border, GL_RGBA, GL_UNSIGNED_BYTE, texels);
        }
    }
}

/* 1D textures, GL_CLAMP against the border colour, and border texels under
 * each wrap mode and filter, mipmapped and not. */
static void draw_borders(void)
{
    static const float orange[4] = {1.0f, 0.5f, 0.0f, 1.0f};
    static const GLenum wraps[3] = {GL_CLAMP, GL_REPEAT, GL_CLAMP_TO_EDGE};
    GLuint names[3];
    int border;
    int index;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, WIDTH, 0.0, HEIGHT, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glGenTextures(3, names);

    /* Rows 0 and 1: a 2D texture without and with a border, the three wrap
     * modes, linear and then nearest, magnified past both edges. */
    glEnable(GL_TEXTURE_2D);
    for (border = 0; border < 2; ++border) {
        glBindTexture(GL_TEXTURE_2D, names[border]);
        upload_bordered(GL_TEXTURE_2D, border, 1);
        glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, orange);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        for (index = 0; index < 6; ++index) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, index < 3 ? GL_LINEAR : GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wraps[index % 3]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wraps[(index + 1) % 3]);
            st_rectangle(2.0f + (float)index * 26.0f, 2.0f + (float)border * 26.0f, 24.0f, 24.0f, -0.35f, 1.3f,
                -0.2f, 1.45f);
        }
    }
    /* Row 2: the bordered one mipmapped, minified, under both mipmap
     * filters, and in perspective. */
    upload_bordered(GL_TEXTURE_2D, 1, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    st_rectangle(2.0f, 54.0f, 8.0f, 8.0f, -0.25f, 2.25f, 0.0f, 2.5f);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    st_rectangle(14.0f, 54.0f, 12.0f, 6.0f, -0.25f, 2.25f, 0.0f, 1.25f);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    st_rectangle(30.0f, 54.0f, 8.0f, 8.0f, -0.25f, 2.25f, 0.0f, 2.5f);
    glDisable(GL_TEXTURE_2D);

    /* Row 3: 1D textures, without and with a border, while t runs. */
    glEnable(GL_TEXTURE_1D);
    for (border = 0; border < 2; ++border) {
        glBindTexture(GL_TEXTURE_1D, names[2]);
        upload_bordered(GL_TEXTURE_1D, border, 1);
        glTexParameterfv(GL_TEXTURE_1D, GL_TEXTURE_BORDER_COLOR, orange);
        glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        for (index = 0; index < 3; ++index) {
            glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_WRAP_S, (GLint)wraps[index]);
            st_rectangle(2.0f + (float)(border * 3 + index) * 26.0f, 66.0f, 24.0f, 16.0f, -0.35f, 1.3f, -4.0f, 9.0f);
        }
    }
    glDisable(GL_TEXTURE_1D);
    glDeleteTextures(3, names);
}

/* Polygon modes, edge flags and the stipple: outlines and vertices of
 * quads, strips and a clipped polygon, an outline brought forward by polygon
 * offset, and stippled polygons, plain, smooth, textured and with a border
 * texture. The stipple is not symmetric, so that a flipped row shows. */
static void draw_polygons(void)
{
    static const GLdouble cut[4] = {-1.0, 0.2, 0.0, 70.0};
    static const unsigned char texels[4 * 4 * 4] = {
        255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255,
        0, 255, 255, 255, 255, 0, 255, 255, 255, 255, 255, 255, 80, 80, 80, 255,
        255, 128, 0, 255, 0, 128, 255, 255, 128, 255, 0, 255, 60, 0, 120, 255,
        200, 200, 200, 255, 20, 90, 40, 255, 90, 20, 40, 255, 40, 40, 140, 255};
    static unsigned char bordered[6 * 6 * 4];
    GLubyte stipple[128];
    GLuint names[2];
    int row, index;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.05f, 0.05f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, WIDTH, 0.0, HEIGHT, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    /* Row 0: outlines with an edge left out, points, and a strip as lines. */
    glPolygonMode(GL_FRONT, GL_LINE);
    glPolygonMode(GL_BACK, GL_POINT);
    glPointSize(3.0f);
    glLineWidth(2.0f);
    glBegin(GL_QUADS);
    glColor3f(1.0f, 0.8f, 0.2f);
    glVertex2f(4.0f, 4.0f);
    glEdgeFlag(GL_FALSE);
    glVertex2f(34.0f, 6.0f);
    glEdgeFlag(GL_TRUE);
    glColor3f(0.2f, 0.8f, 1.0f);
    glVertex2f(30.0f, 34.0f);
    glVertex2f(6.0f, 30.0f);
    /* clockwise: its back, as points */
    glVertex2f(44.0f, 4.0f);
    glVertex2f(46.0f, 32.0f);
    glVertex2f(74.0f, 30.0f);
    glVertex2f(70.0f, 6.0f);
    glEnd();
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glLineWidth(1.0f);
    glBegin(GL_TRIANGLE_STRIP);
    glColor3f(1.0f, 0.3f, 0.3f);
    glVertex2f(84.0f, 4.0f);
    glVertex2f(84.0f, 34.0f);
    glColor3f(0.3f, 1.0f, 0.3f);
    glVertex2f(114.0f, 4.0f);
    glVertex2f(114.0f, 34.0f);
    glVertex2f(144.0f, 8.0f);
    glEnd();

    /* Row 1: a polygon cut by a plane, outlined, and a filled polygon with
     * its outline offset in front. */
    glClipPlane(GL_CLIP_PLANE0, cut);
    glEnable(GL_CLIP_PLANE0);
    glBegin(GL_POLYGON);
    glColor3f(1.0f, 1.0f, 1.0f);
    glVertex2f(10.0f, 40.0f);
    glVertex2f(60.0f, 42.0f);
    glVertex2f(90.0f, 58.0f);
    glVertex2f(60.0f, 76.0f);
    glVertex2f(12.0f, 72.0f);
    glEnd();
    glDisable(GL_CLIP_PLANE0);
    glEnable(GL_DEPTH_TEST);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glColor3f(0.2f, 0.2f, 0.7f);
    glRectf(100.0f, 40.0f, 150.0f, 76.0f);
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glEnable(GL_POLYGON_OFFSET_LINE);
    glPolygonOffset(0.0f, -4.0f);
    glColor3f(1.0f, 1.0f, 0.0f);
    glRectf(100.0f, 40.0f, 150.0f, 76.0f);
    glDisable(GL_POLYGON_OFFSET_LINE);
    glDisable(GL_DEPTH_TEST);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

    /* Row 2: the stipple, an L-shaped mark in each 32x32 cell. */
    for (row = 0; row < 32; ++row) {
        unsigned bits = row < 4 ? 0xffffffffu : (row < 20 ? 0x0000000fu : 0x00f000f0u);
        stipple[row * 4 + 0] = (GLubyte)(bits >> 24);
        stipple[row * 4 + 1] = (GLubyte)(bits >> 16);
        stipple[row * 4 + 2] = (GLubyte)(bits >> 8);
        stipple[row * 4 + 3] = (GLubyte)bits;
    }
    glPolygonStipple(stipple);
    glEnable(GL_POLYGON_STIPPLE);
    glBegin(GL_TRIANGLES);
    glColor3f(1.0f, 0.0f, 0.0f);
    glVertex2f(2.0f, 80.0f);
    glColor3f(0.0f, 1.0f, 0.0f);
    glVertex2f(40.0f, 80.0f);
    glColor3f(0.0f, 0.0f, 1.0f);
    glVertex2f(20.0f, 118.0f);
    glEnd();
    glGenTextures(2, names);
    glBindTexture(GL_TEXTURE_2D, names[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_2D);
    glColor3f(1.0f, 1.0f, 1.0f);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex2f(46.3f, 80.3f);
    glTexCoord2f(1.0f, 0.0f);
    glVertex2f(96.9f, 80.3f);
    glTexCoord2f(1.0f, 1.0f);
    glVertex2f(96.9f, 118.9f);
    glTexCoord2f(0.0f, 1.0f);
    glVertex2f(46.3f, 118.9f);
    glEnd();
    for (index = 0; index < 36; ++index) {
        memcpy(bordered + index * 4, texels + (index % 16) * 4, 4);
    }
    glBindTexture(GL_TEXTURE_2D, names[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 6, 6, 1, GL_RGBA, GL_UNSIGNED_BYTE, bordered);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glBegin(GL_QUADS);
    glTexCoord2f(-0.2f, 0.0f);
    glVertex2f(102.0f, 80.0f);
    glTexCoord2f(1.2f, 0.0f);
    glVertex2f(156.0f, 80.0f);
    glTexCoord2f(1.2f, 1.0f);
    glVertex2f(156.0f, 118.0f);
    glTexCoord2f(-0.2f, 1.0f);
    glVertex2f(102.0f, 118.0f);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_POLYGON_STIPPLE);
    glDeleteTextures(2, names);
    glPointSize(1.0f);
}

/* Smooth points, lines and polygons, blended: discs of whole and fractional
 * sizes, wide, slanted, stippled and shaded lines, and polygons plain, shaded,
 * textured, stippled and in perspective with fog. */
static void draw_smoothing(void)
{
    static const unsigned char texels[4 * 4 * 4] = {
        255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255,
        0, 255, 255, 255, 255, 0, 255, 255, 255, 255, 255, 255, 80, 80, 80, 255,
        255, 128, 0, 255, 0, 128, 255, 255, 128, 255, 0, 255, 60, 0, 120, 255,
        200, 200, 200, 255, 20, 90, 40, 255, 90, 20, 40, 255, 40, 40, 140, 255};
    GLubyte stipple[128];
    GLuint name;
    int index;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.05f, 0.05f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, WIDTH, 0.0, HEIGHT, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    /* Row 0: points of sizes 1 to 9.5, at whole and fractional centres. */
    glEnable(GL_POINT_SMOOTH);
    for (index = 0; index < 8; ++index) {
        glPointSize(1.0f + (float)index * 1.2f);
        glBegin(GL_POINTS);
        glColor3f(1.0f, 0.3f + 0.08f * (float)index, 0.2f);
        glVertex2f(8.0f + (float)index * 18.0f, 10.0f);
        glColor3f(0.2f, 0.9f, 1.0f);
        glVertex2f(8.3f + (float)index * 18.0f, 26.6f);
        glEnd();
    }
    glDisable(GL_POINT_SMOOTH);
    glPointSize(1.0f);

    /* Row 1: lines, a shaded strip, a wide slanted one and a stippled one. */
    glEnable(GL_LINE_SMOOTH);
    glBegin(GL_LINE_STRIP);
    glColor3f(1.0f, 0.0f, 0.0f);
    glVertex2f(4.0f, 38.0f);
    glColor3f(0.0f, 1.0f, 0.0f);
    glVertex2f(40.0f, 58.3f);
    glColor3f(0.0f, 0.0f, 1.0f);
    glVertex2f(70.2f, 40.7f);
    glEnd();
    glLineWidth(3.5f);
    glColor3f(1.0f, 1.0f, 0.4f);
    glBegin(GL_LINES);
    glVertex2f(78.0f, 38.0f);
    glVertex2f(110.5f, 60.0f);
    glEnd();
    glLineWidth(1.5f);
    glEnable(GL_LINE_STIPPLE);
    glLineStipple(2, 0x0f0f);
    glColor3f(0.8f, 0.6f, 1.0f);
    glBegin(GL_LINES);
    glVertex2f(116.0f, 58.0f);
    glVertex2f(156.0f, 39.0f);
    glEnd();
    glDisable(GL_LINE_STIPPLE);
    glLineWidth(1.0f);
    glDisable(GL_LINE_SMOOTH);

    /* Row 2: polygons. */
    glEnable(GL_POLYGON_SMOOTH);
    glBegin(GL_TRIANGLES);
    glColor3f(1.0f, 0.0f, 0.0f);
    glVertex2f(3.3f, 66.2f);
    glColor3f(0.0f, 1.0f, 0.0f);
    glVertex2f(36.6f, 70.1f);
    glColor3f(0.0f, 0.0f, 1.0f);
    glVertex2f(14.7f, 92.9f);
    glEnd();
    glColor3f(0.9f, 0.9f, 0.3f);
    glBegin(GL_POLYGON);
    glVertex2f(44.5f, 66.5f);
    glVertex2f(70.2f, 68.0f);
    glVertex2f(78.8f, 80.3f);
    glVertex2f(62.1f, 94.6f);
    glVertex2f(46.0f, 88.0f);
    glEnd();
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_2D);
    glColor3f(1.0f, 1.0f, 1.0f);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex2f(84.6f, 66.3f);
    glTexCoord2f(1.0f, 0.0f);
    glVertex2f(118.2f, 69.1f);
    glTexCoord2f(1.0f, 1.0f);
    glVertex2f(114.9f, 95.2f);
    glTexCoord2f(0.0f, 1.0f);
    glVertex2f(86.1f, 92.7f);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(1, &name);
    for (index = 0; index < 128; ++index) {
        stipple[index] = (index / 4) % 4 < 2 ? 0xcc : 0x33;
    }
    glPolygonStipple(stipple);
    glEnable(GL_POLYGON_STIPPLE);
    glColor3f(0.3f, 1.0f, 0.6f);
    glBegin(GL_TRIANGLES);
    glVertex2f(124.4f, 66.6f);
    glVertex2f(156.3f, 70.2f);
    glVertex2f(138.8f, 94.1f);
    glEnd();
    glDisable(GL_POLYGON_STIPPLE);

    /* Row 3: a quad in perspective with fog. */
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1.0, 1.0, -0.75, 0.75, 1.0, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 1.0f);
    glFogf(GL_FOG_END, 6.0f);
    glBegin(GL_QUADS);
    glColor3f(1.0f, 0.4f, 0.1f);
    glVertex3f(-0.9f, -0.72f, -1.2f);
    glColor3f(0.1f, 0.4f, 1.0f);
    glVertex3f(0.95f, -0.71f, -1.3f);
    glColor3f(0.1f, 1.0f, 0.4f);
    glVertex3f(1.4f, -0.3f, -4.5f);
    glColor3f(1.0f, 1.0f, 1.0f);
    glVertex3f(-1.3f, -0.32f, -4.0f);
    glEnd();
    glDisable(GL_FOG);
    glDisable(GL_POLYGON_SMOOTH);
    glDisable(GL_BLEND);
}

/* The 16 logic operations on triangles, smooth points and a pixel rectangle,
 * and a draw buffer of GL_NONE. Every colour is constant: an operation turns
 * the one-level differences of shading into any difference at all. */
static void draw_logic_ops(void)
{
    static const GLenum ops[16] = {GL_CLEAR, GL_AND, GL_AND_REVERSE, GL_COPY, GL_AND_INVERTED, GL_NOOP, GL_XOR,
        GL_OR, GL_NOR, GL_EQUIV, GL_INVERT, GL_OR_REVERSE, GL_COPY_INVERTED, GL_OR_INVERTED, GL_NAND, GL_SET};
    static unsigned char pixels[12 * 12 * 4];
    int index;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.05f, 0.05f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, WIDTH, 0.0, HEIGHT, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    for (index = 0; index < 8; ++index) {
        glColor3ub((GLubyte)(index * 37), (GLubyte)(200 - index * 21), (GLubyte)(90 + index * 19));
        glRectf((float)index * 20.0f, 0.0f, (float)index * 20.0f + 20.0f, HEIGHT);
    }

    glEnable(GL_COLOR_LOGIC_OP);
    for (index = 0; index < 16; ++index) {
        float x = 4.0f + (float)(index % 8) * 19.0f;
        float y = 6.0f + (float)(index / 8) * 26.0f;
        glLogicOp(ops[index]);
        glColor3ub(0xc8, 0x5a, 0x33);
        glBegin(GL_TRIANGLES);
        glVertex2f(x, y);
        glVertex2f(x + 16.0f, y);
        glVertex2f(x + 8.0f, y + 20.0f);
        glEnd();
    }
    glLogicOp(GL_XOR);
    glEnable(GL_POINT_SMOOTH);
    glPointSize(6.5f);
    glBegin(GL_POINTS);
    for (index = 0; index < 8; ++index) {
        glColor3ub(255, 255, (GLubyte)(index * 32));
        glVertex2f(10.0f + (float)index * 19.0f, 70.0f);
    }
    glEnd();
    glDisable(GL_POINT_SMOOTH);
    glPointSize(1.0f);
    for (index = 0; index < 12 * 12; ++index) {
        pixels[index * 4 + 0] = (unsigned char)(index * 7);
        pixels[index * 4 + 1] = (unsigned char)(255 - index);
        pixels[index * 4 + 2] = (unsigned char)(index * 3);
        pixels[index * 4 + 3] = 255;
    }
    glLogicOp(GL_EQUIV);
    glRasterPos2f(20.0f, 84.0f);
    glDrawPixels(12, 12, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glDisable(GL_COLOR_LOGIC_OP);

    glDrawBuffer(GL_NONE);
    glColor3f(1.0f, 1.0f, 1.0f);
    glRectf(60.0f, 84.0f, 150.0f, 116.0f);
    glDrawBuffer(GL_BACK);
}

/* Evaluators: a lit bicubic patch with automatic normals and a colour map,
 * in perspective, and a rational curve as a line strip and as points. */
static void draw_evaluators(void)
{
    static GLfloat patch[4][4][3];
    static const GLfloat colours[2][2][4] = {{{1, 0.2f, 0.2f, 1}, {0.2f, 1, 0.2f, 1}}, {{0.2f, 0.2f, 1, 1}, {1, 1, 0.2f, 1}}};
    static const GLfloat curve[4][4] = {{-1.6f, -1.1f, 0, 1}, {-0.4f, 0.4f, 0, 0.5f}, {0.6f, -0.9f, 0, 2}, {1.5f, 0.9f, 0, 1}};
    static const GLfloat light[4] = {0.3f, 0.5f, 1.0f, 0.0f};
    int i, j;

    for (i = 0; i < 4; ++i) {
        for (j = 0; j < 4; ++j) {
            patch[i][j][0] = -1.2f + 0.8f * (float)i;
            patch[i][j][1] = -1.0f + 0.7f * (float)j;
            patch[i][j][2] = ((i == 1 || i == 2) && (j == 1 || j == 2)) ? 0.9f : -0.2f * (float)(i + j);
        }
    }
    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.05f, 0.05f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-0.8, 0.8, -0.6, 0.6, 1.0, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glTranslatef(0.0f, 0.0f, -3.5f);
    glRotatef(-35.0f, 1.0f, 0.0f, 0.0f);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glLightfv(GL_LIGHT0, GL_POSITION, light);
    glEnable(GL_COLOR_MATERIAL);
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
    glMap2f(GL_MAP2_VERTEX_3, 0.0f, 1.0f, 3, 4, 0.0f, 1.0f, 12, 4, &patch[0][0][0]);
    glMap2f(GL_MAP2_COLOR_4, 0.0f, 1.0f, 4, 2, 0.0f, 1.0f, 8, 2, &colours[0][0][0]);
    glEnable(GL_MAP2_VERTEX_3);
    glEnable(GL_MAP2_COLOR_4);
    glEnable(GL_AUTO_NORMAL);
    glMapGrid2f(12, 0.0f, 1.0f, 10, 0.0f, 1.0f);
    glEvalMesh2(GL_FILL, 0, 12, 0, 10);
    glDisable(GL_LIGHTING);
    glDisable(GL_COLOR_MATERIAL);
    glDisable(GL_AUTO_NORMAL);
    glDisable(GL_MAP2_COLOR_4);
    glDisable(GL_DEPTH_TEST);
    glColor3f(1.0f, 1.0f, 1.0f);
    glEvalMesh2(GL_LINE, 2, 10, 2, 8);
    glDisable(GL_MAP2_VERTEX_3);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glTranslatef(0.0f, 0.0f, -3.0f);
    glMap1f(GL_MAP1_VERTEX_4, 0.0f, 1.0f, 4, 4, &curve[0][0]);
    glEnable(GL_MAP1_VERTEX_4);
    glMapGrid1f(40, 0.0f, 1.0f);
    glColor3f(1.0f, 0.8f, 0.2f);
    glLineWidth(2.0f);
    glEvalMesh1(GL_LINE, 0, 40);
    glLineWidth(1.0f);
    glPointSize(3.0f);
    glColor3f(0.2f, 1.0f, 1.0f);
    glBegin(GL_POINTS);
    for (i = 0; i <= 8; ++i) {
        glEvalCoord1f((float)i / 8.0f);
    }
    glEnd();
    glPointSize(1.0f);
    glDisable(GL_MAP1_VERTEX_4);
}

/* Selection and feedback between two rendered quads: nothing in between may
 * reach the image, and each context answers the same records. [0] holds the
 * software context's, [1] the GPU's. */
static GLuint g_select_records[2][64];
static GLfloat g_feedback_values[2][256];
static GLint g_select_hits[2];
static GLint g_feedback_count[2];
static int g_select_pass;

static void draw_selection(void)
{
    int pass = g_select_pass++ & 1;

    glViewport(0, 0, WIDTH, HEIGHT);
    glClearColor(0.05f, 0.05f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1.0, 1.0, -0.75, 0.75, 1.0, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glColor3f(0.2f, 0.6f, 1.0f);
    glRectf(-0.9f, -0.6f, -0.1f, 0.6f);

    memset(g_select_records[pass], 0, sizeof(g_select_records[pass]));
    glSelectBuffer(64, g_select_records[pass]);
    glRenderMode(GL_SELECT);
    glInitNames();
    glPushName(10);
    glBegin(GL_TRIANGLES);
    glColor3f(1.0f, 0.0f, 0.0f);
    glVertex3f(-0.8f, -0.5f, -2.0f);
    glVertex3f(0.8f, -0.4f, -3.0f);
    glVertex3f(0.0f, 0.7f, -4.0f);
    glEnd();
    glPushName(20);
    glBegin(GL_LINES);
    glVertex3f(-2.0f, 0.0f, -1.5f);
    glVertex3f(2.0f, 0.2f, -5.0f);
    glEnd();
    glLoadName(30);
    glPointSize(5.0f);
    glBegin(GL_POINTS);
    glVertex3f(0.3f, 0.3f, -2.5f);
    glEnd();
    glPointSize(1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    g_select_hits[pass] = glRenderMode(GL_RENDER);

    memset(g_feedback_values[pass], 0, sizeof(g_feedback_values[pass]));
    glFeedbackBuffer(256, GL_3D_COLOR, g_feedback_values[pass]);
    glRenderMode(GL_FEEDBACK);
    glBegin(GL_QUADS);
    glColor3f(1.0f, 1.0f, 0.0f);
    glVertex3f(-0.5f, -0.5f, -2.0f);
    glColor3f(0.0f, 1.0f, 1.0f);
    glVertex3f(0.5f, -0.5f, -2.0f);
    glVertex3f(0.5f, 0.5f, -12.0f);
    glVertex3f(-0.5f, 0.5f, -2.0f);
    glEnd();
    glPassThrough(7.0f);
    glRasterPos3f(0.0f, 0.0f, -2.0f);
    glBitmap(0, 0, 0.0f, 0.0f, 0.0f, 0.0f, 0);
    g_feedback_count[pass] = glRenderMode(GL_RENDER);

    glColor3f(1.0f, 0.5f, 0.2f);
    glRectf(0.1f, -0.6f, 0.9f, 0.6f);
}

/* Draws `scene` with both contexts and compares the two images. */
static void compare_scene(const char* name, void (*scene)(void), struct sxgl_context* software_context,
    struct sx_bitmap* software, struct sxgl_context* gpu_context, struct sx_bitmap* gpu, int budget)
{
    struct sx_rect damage;
    char line[200];
    int mismatches = 0;
    int worst = 0;
    int x;
    int y;

    sxgl_make_current(software_context);
    scene();
    check(glGetError() == GL_NO_ERROR, "the software scene raises no error");
    sxgl_swap_buffers(software_context, &damage);

    sxgl_make_current(gpu_context);
    scene();
    check(glGetError() == GL_NO_ERROR, "the GPU scene raises no error");
    sxgl_swap_buffers(gpu_context, &damage);
    check(damage.width == WIDTH && damage.height == HEIGHT, "the GPU frame reports the whole buffer as damage");

    for (y = 0; y < HEIGHT; ++y) {
        for (x = 0; x < WIDTH; ++x) {
            uint32_t a = pixel_at(software, x, y);
            uint32_t b = pixel_at(gpu, x, y);
            int distance = channel_distance(a, b, 0);
            int green = channel_distance(a, b, 8);
            int red = channel_distance(a, b, 16);
            if (green > distance) {
                distance = green;
            }
            if (red > distance) {
                distance = red;
            }
            if (distance > worst) {
                worst = distance;
            }
            if (distance > TOLERANCE) {
                if (mismatches < 6) {
                    snprintf(line, sizeof(line), "sxgltest: %s (%d,%d) software %06x gpu %06x", name, x, y,
                        (unsigned)a, (unsigned)b);
                    report(line);
                }
                mismatches += 1;
            }
        }
    }
    snprintf(line, sizeof(line), "sxgltest: %s: %d of %d pixels differ by more than %d (worst %d, budget %d)", name,
        mismatches, WIDTH * HEIGHT, TOLERANCE, worst, budget);
    report(line);
    check(mismatches <= budget, "the GPU image matches the software one");
}

static void check_listed(const char* name, void (*direct)(void), void (*listed)(void),
    struct sxgl_context* software_context, struct sx_bitmap* software, struct sxgl_context* gpu_context,
    struct sx_bitmap* gpu)
{
    uint32_t* reference = malloc(sizeof(uint32_t) * WIDTH * HEIGHT);
    int backend;

    if (reference == 0) {
        check(0, "memory for the reference frame");
        return;
    }
    for (backend = 0; backend < 2; ++backend) {
        const struct sx_bitmap* bitmap = backend == 0 ? software : gpu;
        struct sxgl_context* context = backend == 0 ? software_context : gpu_context;
        struct sx_rect damage;
        char line[160];
        int different = 0;
        int index;

        sxgl_make_current(context);
        direct();
        sxgl_swap_buffers(context, &damage);
        for (index = 0; index < WIDTH * HEIGHT; ++index) {
            reference[index] = pixel_at(bitmap, index % WIDTH, index / WIDTH);
        }
        listed();
        check(glGetError() == GL_NO_ERROR, "the listed scene raises no error");
        sxgl_swap_buffers(context, &damage);
        for (index = 0; index < WIDTH * HEIGHT; ++index) {
            different += reference[index] != pixel_at(bitmap, index % WIDTH, index / WIDTH);
        }
        snprintf(line, sizeof(line), "sxgltest: %s, %s: %d pixels differ", name, backend == 0 ? "software" : "gpu",
            different);
        report(line);
        check(different == 0, "a recorded scene draws what the direct one does");
    }
    free(reference);
}

int main(void)
{
    struct sx_bitmap software;
    struct sx_bitmap gpu;
    struct sxgl_context* software_context;
    struct sxgl_context* gpu_context;
    int gpu_backend;
    uint32_t background;

    if (!sx_bitmap_create(&software, WIDTH, HEIGHT, SX_PIXEL_FORMAT_BGRX8888) ||
        !sx_bitmap_create(&gpu, WIDTH, HEIGHT, SX_PIXEL_FORMAT_BGRX8888)) {
        report("SXGLTEST FAIL");
        sxn_exit(1);
    }
    software_context = sxgl_context_create_ex(&software, SXGL_CONTEXT_SOFTWARE);
    gpu_context = sxgl_context_create_ex(&gpu, SXGL_CONTEXT_GPU);
    check(software_context != 0 && gpu_context != 0, "both contexts are created");
    if (software_context == 0 || gpu_context == 0) {
        report("SXGLTEST FAIL");
        sxn_exit(1);
    }
    check(sxgl_context_backend(software_context) == SXGL_BACKEND_SOFTWARE, "the software context stays software");
    gpu_backend = sxgl_context_backend(gpu_context);
    if (gpu_backend != SXGL_BACKEND_GPU) {
        report("sxgltest: no 3D device; the GPU context fell back to software");
    } else {
        sxgl_make_current(gpu_context);
        report((const char*)glGetString(GL_RENDERER));
    }

    compare_scene("scene", draw_scene, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    /* Spot checks that do not depend on the other backend being right. */
    check(pixel_at(&gpu, 10, HEIGHT - 10) == 0xffff00u, "the scissored clear is yellow at its corner");
    check(pixel_at(&gpu, 30, HEIGHT - 30) != 0xffff00u, "and only inside the scissor");
    check(channel_distance(pixel_at(&gpu, 120, 90), 0x1a1a1au, 0) <= 1 &&
            channel_distance(pixel_at(&gpu, 120, 90), 0x1a1a1au, 8) <= 1 &&
            channel_distance(pixel_at(&gpu, 120, 90), 0x1a1a1au, 16) <= 1,
        "the clockwise triangle is culled");

    compare_scene("textures", draw_textures, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    compare_scene("lighting", draw_lighting, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    check(pixel_at(&gpu, WIDTH / 4, HEIGHT / 3) != 0 && pixel_at(&gpu, 3 * WIDTH / 4, HEIGHT / 3) != 0,
        "both lit surfaces are drawn");
    compare_scene("mipmaps", draw_mipmaps, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    /* Spot checks of the GPU's choice of level, at each rectangle's centre. */
    check(pixel_at(&gpu, 3 * WIDTH / 4, HEIGHT / 2 - 27) == 0x0000ffu, "lambda 2 samples level 2 alone");
    check(channel_distance(pixel_at(&gpu, 3 * WIDTH / 4, HEIGHT / 2 + 27), 0x008080u, 0) <= 3 &&
            channel_distance(pixel_at(&gpu, 3 * WIDTH / 4, HEIGHT / 2 + 27), 0x008080u, 8) <= 3 &&
            channel_distance(pixel_at(&gpu, 3 * WIDTH / 4, HEIGHT / 2 + 27), 0x008080u, 16) <= 3,
        "lambda 1.5 blends levels 1 and 2");
    check(pixel_at(&gpu, WIDTH / 4, HEIGHT / 2 - 27) == 0xffff00u, "rho is the larger direction's: level 3");
    check(pixel_at(&gpu, WIDTH / 4, HEIGHT / 2 + 27) == 0x00ff00u, "lambda 0.8 rounds to level 1");
    compare_scene("points and lines", draw_points_and_lines, software_context, &software, gpu_context, &gpu, 0);
    check(pixel_at(&gpu, 25, HEIGHT - 1 - 85) == 0x00ff00u &&
            pixel_at(&gpu, 0, HEIGHT - 1 - 60) == 0,
        "point depth testing and clip volume");
    check(pixel_at(&gpu, 20, HEIGHT - 1 - 20) == 0x400000u &&
            pixel_at(&gpu, 20, HEIGHT - 1 - 28) == 0x400000u,
        "the indexed line loop closes and blends at the corner once");
    check(pixel_at(&gpu, 61, HEIGHT - 1 - 84) == 0 &&
            pixel_at(&gpu, 62, HEIGHT - 1 - 83) == 0xffff00u &&
            pixel_at(&gpu, 68, HEIGHT - 1 - 84) == 0 &&
            pixel_at(&gpu, 69, HEIGHT - 1 - 85) == 0xffff00u,
        "wide stippled lines keep phase across both the scissor and the joint");
    check(pixel_at(&gpu, 94, HEIGHT - 1 - 50) == 0xff0000u &&
            pixel_at(&gpu, 120, HEIGHT - 1 - 50) == 0x0000ffu,
        "a point samples level zero and a minified line samples level two");
    compare_scene("polygon offset", draw_polygon_offset, software_context, &software, gpu_context, &gpu, 0);
    check(pixel_at(&gpu, 30, HEIGHT - 1 - 20) == 0x00ff00u &&
            pixel_at(&gpu, 72, HEIGHT - 1 - 20) == 0xff0000u,
        "signed units change the depth test for coplanar polygons");
    check(pixel_at(&gpu, 20, HEIGHT - 1 - 20) == 0x0000ffu, "the biased depth was stored");
    check(pixel_at(&gpu, 24, HEIGHT - 1 - 60) == 0x00ff00u &&
            pixel_at(&gpu, 72, HEIGHT - 1 - 60) == 0xff0000u,
        "slope factor operates at both magnitudes");
    check(pixel_at(&gpu, 116, HEIGHT - 1 - 60) == 0xff00ffu, "biased depth clamps to one");
    check(pixel_at(&gpu, 108, HEIGHT - 1 - 20) == 0xffff00u &&
            pixel_at(&gpu, 122, HEIGHT - 1 - 20) == 0xffff00u,
        "scissored clear, points and lines are unbiased with polygon offset enabled");
    compare_scene("colour mask", draw_colour_mask, software_context, &software, gpu_context, &gpu, 0);
    check(pixel_at(&gpu, 1, HEIGHT - 1 - 1) == 0xc05030u &&
            pixel_at(&gpu, 12, HEIGHT - 1 - 12) == 0xc0a030u,
        "full and scissored clears preserve the respective disabled channels");
    check(pixel_at(&gpu, 24, HEIGHT - 1 - 60) == 0xe05070u, "full masked colour clear also clears depth");
    check(pixel_at(&gpu, 70, HEIGHT - 1 - 20) == 0xc07030u &&
            pixel_at(&gpu, 70, HEIGHT - 1 - 60) == 0x8050a0u,
        "partial colour writes apply after blending, including destination alpha");
    check(pixel_at(&gpu, 16, HEIGHT - 1 - 20) == 0xc0a0e0u &&
            pixel_at(&gpu, 32, HEIGHT - 1 - 20) == 0xc0a0e0u,
        "points and lines use the same write mask as polygons");
    check(pixel_at(&gpu, 112, HEIGHT - 1 - 20) == 0xc05030u &&
            pixel_at(&gpu, 128, HEIGHT - 1 - 20) == 0x102040u &&
            pixel_at(&gpu, 112, HEIGHT - 1 - 60) == 0xc05030u,
        "masked combined clears and depth-only draws preserve colour and change depth");
    compare_scene("stencil", draw_stencil, software_context, &software, gpu_context, &gpu, 0);
    check(pixel_at(&gpu, 16, HEIGHT - 1 - 8) == 0x00ff00u &&
            pixel_at(&gpu, 15, HEIGHT - 1 - 8) == 0x0000ffu &&
            pixel_at(&gpu, 16, HEIGHT - 1 - 24) == 0x0000ffu,
        "full and scissored stencil clears replace selected bits and protect depth");
    check(pixel_at(&gpu, 88, HEIGHT - 1 - 20) == 0xffff00u &&
            pixel_at(&gpu, 99, HEIGHT - 1 - 20) == 0xffff00u && pixel_at(&gpu, 100, HEIGHT - 1 - 20) == 0,
        "stencil-only point and line draws obey the scissor");
    for (int i = 0; i < 6; ++i) {
        check(pixel_at(&gpu, 16 + i * 24, HEIGHT - 1 - 47) == 0x00ffffu,
            "stencil operations saturate and update only writable bits");
    }
    for (int i = 0; i < 4; ++i) {
        check(pixel_at(&gpu, 20 + i * 32, HEIGHT - 1 - 80) == 0xff00ffu,
            "alpha, stencil and depth outcomes leave the expected stencil value");
    }
    compare_scene("bitmaps", draw_bitmaps, software_context, &software, gpu_context, &gpu, 0);
    check(pixel_at(&gpu, 19, HEIGHT - 1 - 19) == 0 &&
            pixel_at(&gpu, 20, HEIGHT - 1 - 19) == 0xffff00u &&
            pixel_at(&gpu, 21, HEIGHT - 1 - 20) == 0xffff00u &&
            pixel_at(&gpu, 28, HEIGHT - 1 - 20) == 0xffff00u &&
            pixel_at(&gpu, 40, HEIGHT - 1 - 40) == 0,
        "bitmap origin, packed rows, scissor, motion and captured colour");
    check(pixel_at(&gpu, 40, HEIGHT - 1 - 50) == 0 &&
            pixel_at(&gpu, 41, HEIGHT - 1 - 50) == 0x00ffffu &&
            pixel_at(&gpu, 42, HEIGHT - 1 - 50) == 0x00ffffu &&
            pixel_at(&gpu, 43, HEIGHT - 1 - 50) == 0,
        "bitmap alpha and depth tests gate stencil writes even with the colour mask disabled");
    compare_scene("pixel rectangles", draw_pixel_rectangles, software_context, &software, gpu_context, &gpu, 0);
    check(pixel_at(&gpu, 24, HEIGHT - 1 - 12) == 0x0000ffu &&
            pixel_at(&gpu, 27, HEIGHT - 1 - 12) == 0xff00ffu &&
            pixel_at(&gpu, 46, HEIGHT - 1 - 21) == 0xffffffu &&
            pixel_at(&gpu, 76, HEIGHT - 1 - 36) == 0x00ffffu &&
            pixel_at(&gpu, 77, HEIGHT - 1 - 36) == 0,
        "rectangles preserve checked colour, depth-copy colour and masked stencil coverage");
    compare_scene("texture coordinates", draw_texture_coordinates, software_context, &software, gpu_context, &gpu,
        MISMATCH_BUDGET);
    check(pixel_at(&gpu, 20, HEIGHT - 1 - 20) == 0x00ff00u && pixel_at(&gpu, 60, HEIGHT - 1 - 20) == 0xff0000u,
        "the texture matrix shifts the texels");
    check(pixel_at(&gpu, 88 + 27, HEIGHT - 1 - 20) == 0xff0000u &&
            pixel_at(&gpu, 88 + 37, HEIGHT - 1 - 20) == 0x00ff00u &&
            pixel_at(&gpu, 88 + 27, HEIGHT - 1 - 52) == 0xff0000u &&
            pixel_at(&gpu, 88 + 37, HEIGHT - 1 - 52) == 0x00ff00u,
        "q divides per fragment, for triangles and lines");
    check(pixel_at(&gpu, 20, HEIGHT - 1 - 70) == 0xff0000u && pixel_at(&gpu, 60, HEIGHT - 1 - 70) == 0x00ff00u &&
            pixel_at(&gpu, 20, HEIGHT - 1 - 106) == 0x0000ffu && pixel_at(&gpu, 60, HEIGHT - 1 - 106) == 0xffffffu,
        "eye planes generate in eye space");
    check(pixel_at(&gpu, 100, HEIGHT - 1 - 70) == 0xff0000u && pixel_at(&gpu, 140, HEIGHT - 1 - 70) == 0x00ff00u &&
            pixel_at(&gpu, 100, HEIGHT - 1 - 106) == 0x0000ffu && pixel_at(&gpu, 140, HEIGHT - 1 - 106) == 0xffffffu,
        "the sphere map follows the reflection");
    compare_scene("vertex variants", draw_vertex_variants, software_context, &software, gpu_context, &gpu,
        MISMATCH_BUDGET);
    check(pixel_at(&gpu, 20, HEIGHT - 1 - 16) == 0xff0000u && pixel_at(&gpu, 60, HEIGHT - 1 - 16) == 0x00ff00u &&
            pixel_at(&gpu, 60, HEIGHT - 1 - 48) == 0xffffffu,
        "four-component vertices and texture coordinates");
    check(pixel_at(&gpu, 100, HEIGHT - 1 - 16) == 0xff0000u && pixel_at(&gpu, 140, HEIGHT - 1 - 16) == 0x00ff00u &&
            pixel_at(&gpu, 100, HEIGHT - 1 - 48) == 0x0000ffu,
        "arrays of shorts and doubles");
    check(pixel_at(&gpu, 40, HEIGHT - 1 - 90) == 0xff00ffu && pixel_at(&gpu, 120, HEIGHT - 1 - 90) == 0x00ffffu,
        "interleaved arrays and glRect");
    compare_scene("clip planes", draw_clip_planes, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    check(pixel_at(&gpu, 20, HEIGHT - 1 - 50) == 0 && pixel_at(&gpu, 30, HEIGHT - 1 - 20) == 0 &&
            pixel_at(&gpu, 34, HEIGHT - 1 - 46) == 0x000064u && pixel_at(&gpu, 68, HEIGHT - 1 - 20) == 0 &&
            pixel_at(&gpu, 50, HEIGHT - 1 - 46) == 0x6464c8u,
        "three planes cut a polygon, its decal with it");
    check(pixel_at(&gpu, 18, HEIGHT - 1 - 70) == 0 && pixel_at(&gpu, 26, HEIGHT - 1 - 70) == 0xffff00u &&
            pixel_at(&gpu, 20, HEIGHT - 1 - 80) == 0 && pixel_at(&gpu, 40, HEIGHT - 1 - 80) == 0xffff00u &&
            pixel_at(&gpu, 68, HEIGHT - 1 - 80) == 0,
        "points and lines");
    check(pixel_at(&gpu, 120, HEIGHT - 1 - 30) == 0 && pixel_at(&gpu, 120, HEIGHT - 1 - 45) != 0,
        "a floor through the eye plane");
    compare_scene("perspective colour", draw_perspective_colour, software_context, &software, gpu_context, &gpu,
        MISMATCH_BUDGET);
    compare_scene("texture environments", draw_texture_environments, software_context, &software, gpu_context, &gpu, 0);
    check(pixel_at(&gpu, 2, HEIGHT - 1 - 84) == pixel_at(&gpu, 0, HEIGHT - 1), "the copy starts at the window's corner");
    check(pixel_at(&gpu, 2 + 10, HEIGHT - 1 - (84 + 10)) == pixel_at(&gpu, 10, HEIGHT - 1 - 10) &&
            pixel_at(&gpu, 42 + 4, HEIGHT - 1 - (84 + 4)) == pixel_at(&gpu, 84, HEIGHT - 1 - 64) &&
            pixel_at(&gpu, 42 + 26, HEIGHT - 1 - (84 + 26)) == pixel_at(&gpu, 26, HEIGHT - 1 - 26),
        "texture 0 holds what was copied, and then the part copied over it");
    compare_scene("borders", draw_borders, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    /* Half the yellow quadrant (green 220) and half the orange colour (128). */
    check(channel_distance(pixel_at(&gpu, 2, HEIGHT - 1 - 14), 0x00ae00u, 8) < 25,
        "GL_CLAMP takes in the border colour at the edge");
    check(channel_distance(pixel_at(&gpu, 2, HEIGHT - 1 - 40), 0u, 0) > 100,
        "and a border texel where there is one");
    compare_scene("polygons", draw_polygons, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    /* The stipple's mark: rows 0 to 3 of a cell whole, then columns 28 to 31,
     * then 8 to 11 and 24 to 27. */
    background = pixel_at(&gpu, WIDTH - 1, HEIGHT - 1 - 78);
    check(pixel_at(&gpu, 70, HEIGHT - 1 - 97) != background && pixel_at(&gpu, 70, HEIGHT - 1 - 100) == background &&
            pixel_at(&gpu, 62, HEIGHT - 1 - 100) != background && pixel_at(&gpu, 64, HEIGHT - 1 - 100) == background &&
            pixel_at(&gpu, 70, HEIGHT - 1 - 116) == background && pixel_at(&gpu, 73, HEIGHT - 1 - 116) != background,
        "the stipple is laid in GL's window coordinates");
    compare_scene("smoothing", draw_smoothing, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    compare_scene("logic ops", draw_logic_ops, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    compare_scene("evaluators", draw_evaluators, software_context, &software, gpu_context, &gpu, MISMATCH_BUDGET);
    g_select_pass = 0;
    compare_scene("selection", draw_selection, software_context, &software, gpu_context, &gpu, 0);
    check(g_select_hits[0] == 3 && g_select_hits[1] == 3 &&
            memcmp(g_select_records[0], g_select_records[1], sizeof(g_select_records[0])) == 0,
        "selection makes the same hit records on both backends");
    check(g_feedback_count[0] > 0 && g_feedback_count[0] == g_feedback_count[1] &&
            memcmp(g_feedback_values[0], g_feedback_values[1], sizeof(g_feedback_values[0])) == 0,
        "feedback writes the same values on both backends");
    /* A recorded scene is the direct one, pixel for pixel, on each backend. */
    check_listed("display list: scene", draw_scene, draw_listed_scene, software_context, &software, gpu_context, &gpu);
    check_listed("display list: points and lines", draw_points_and_lines, draw_listed_points_and_lines,
        software_context, &software, gpu_context, &gpu);
    /* What glPopAttrib restores, each backend draws with. */
    check_listed("attribute stack", draw_scene, draw_after_pop, software_context, &software, gpu_context, &gpu);
    check(sxgl_context_backend(gpu_context) == gpu_backend, "the selected backend stays active");

    sxgl_context_destroy(gpu_context);
    sxgl_context_destroy(software_context);
    sx_bitmap_destroy(&gpu);
    sx_bitmap_destroy(&software);
    report(g_failures == 0 ? "SXGLTEST PASS" : "SXGLTEST FAIL");
    sxn_exit(g_failures == 0 ? 0 : 1);
    return 0;
}
