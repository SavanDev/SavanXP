#pragma once

/* Display lists, inside SxGL (sxgl_list.c; docs/desktop/SXGL.md, "Display
 * lists"). A recorded command is an operation and its arguments; running it
 * calls the OpenGL entry point again, with recording off.
 */

#include <stddef.h>

#include "sxgfx/sxgl.h"

#define SXGL_MAX_LIST_NESTING 64

enum sxgl_list_op {
    SXGL_OP_glViewport,
    SXGL_OP_glDepthRange,
    SXGL_OP_glScissor,
    SXGL_OP_glClearColor,
    SXGL_OP_glClearDepth,
    SXGL_OP_glClearStencil,
    SXGL_OP_glClear,
    SXGL_OP_glMatrixMode,
    SXGL_OP_glLoadIdentity,
    SXGL_OP_glLoadMatrixf,
    SXGL_OP_glMultMatrixf,
    SXGL_OP_glPushMatrix,
    SXGL_OP_glPopMatrix,
    SXGL_OP_glTranslatef,
    SXGL_OP_glScalef,
    SXGL_OP_glRotatef,
    SXGL_OP_glFrustum,
    SXGL_OP_glOrtho,
    SXGL_OP_glClipPlane,
    SXGL_OP_glDepthFunc,
    SXGL_OP_glDepthMask,
    SXGL_OP_glStencilFunc,
    SXGL_OP_glStencilOp,
    SXGL_OP_glStencilMask,
    SXGL_OP_glColorMask,
    SXGL_OP_glLogicOp,
    SXGL_OP_glDrawBuffer,
    SXGL_OP_glReadBuffer,
    SXGL_OP_glAccum,
    SXGL_OP_glClearAccum,
    SXGL_OP_glIndexMask,
    SXGL_OP_glClearIndex,
    SXGL_OP_glMap1f,
    SXGL_OP_glMap2f,
    SXGL_OP_glMapGrid1d,
    SXGL_OP_glMapGrid2d,
    SXGL_OP_glEvalCoord1d,
    SXGL_OP_glEvalCoord2d,
    SXGL_OP_glEvalPoint1,
    SXGL_OP_glEvalPoint2,
    SXGL_OP_glEvalMesh1,
    SXGL_OP_glEvalMesh2,
    SXGL_OP_glInitNames,
    SXGL_OP_glLoadName,
    SXGL_OP_glPushName,
    SXGL_OP_glPopName,
    SXGL_OP_glPassThrough,
    SXGL_OP_glCullFace,
    SXGL_OP_glFrontFace,
    SXGL_OP_glPolygonOffset,
    SXGL_OP_glPolygonMode,
    SXGL_OP_glPolygonStipple,
    SXGL_OP_glEdgeFlag,
    SXGL_OP_glShadeModel,
    SXGL_OP_glAlphaFunc,
    SXGL_OP_glBlendFunc,
    SXGL_OP_glEnable,
    SXGL_OP_glDisable,
    SXGL_OP_glHint,
    SXGL_OP_glLightf,
    SXGL_OP_glLighti,
    SXGL_OP_glLightfv,
    SXGL_OP_glLightiv,
    SXGL_OP_glLightModelf,
    SXGL_OP_glLightModeli,
    SXGL_OP_glLightModelfv,
    SXGL_OP_glLightModeliv,
    SXGL_OP_glMaterialf,
    SXGL_OP_glMateriali,
    SXGL_OP_glMaterialfv,
    SXGL_OP_glMaterialiv,
    SXGL_OP_glColorMaterial,
    SXGL_OP_glFogf,
    SXGL_OP_glFogi,
    SXGL_OP_glFogfv,
    SXGL_OP_glBindTexture,
    SXGL_OP_glPixelTransferf,
    SXGL_OP_glPixelTransferi,
    SXGL_OP_glPixelZoom,
    SXGL_OP_glPixelMapfv,
    SXGL_OP_glPixelMapuiv,
    SXGL_OP_glPixelMapusv,
    SXGL_OP_glTexParameteri,
    SXGL_OP_glTexParameterf,
    SXGL_OP_glPrioritizeTextures,
    SXGL_OP_glCopyTexImage2D,
    SXGL_OP_glCopyTexImage1D,
    SXGL_OP_glCopyTexSubImage1D,
    SXGL_OP_glTexParameterfv,
    SXGL_OP_glCopyTexSubImage2D,
    SXGL_OP_glTexEnvi,
    SXGL_OP_glTexEnvfv,
    SXGL_OP_glTexGeni,
    SXGL_OP_glTexGeniv,
    SXGL_OP_glTexGenf,
    SXGL_OP_glTexGenfv,
    SXGL_OP_glTexGend,
    SXGL_OP_glTexGendv,
    SXGL_OP_glCopyPixels,
    SXGL_OP_glPointSize,
    SXGL_OP_glLineWidth,
    SXGL_OP_glLineStipple,
    SXGL_OP_glBegin,
    SXGL_OP_glEnd,
    SXGL_OP_glColor4f,
    SXGL_OP_glNormal3f,
    SXGL_OP_glTexCoord4f,
    SXGL_OP_glRasterPos4f,
    SXGL_OP_glVertex4f,
    SXGL_OP_glIndexf,
    SXGL_OP_glRectf,
    SXGL_OP_glCallList,
    SXGL_OP_glCallLists,
    SXGL_OP_glListBase,
    SXGL_OP_glPushAttrib,
    SXGL_OP_glPopAttrib,
    SXGL_OP_glTexImage1D,
    SXGL_OP_glTexSubImage1D,
    SXGL_OP_glTexImage2D,
    SXGL_OP_glTexSubImage2D,
    SXGL_OP_glDrawPixels,
    SXGL_OP_glBitmap,
    SXGL_OP_arrays,
};

struct sxgl_list_entry {
    GLuint name;
    struct sxgl_list* list; /* NULL: a name with an empty list */
};

struct sxgl_list_state {
    struct sxgl_list_entry* entries; /* sorted by name */
    size_t count;
    size_t capacity;
    GLuint base;
    GLuint index; /* the list being built, or 0 */
    GLenum mode;
    struct sxgl_list* building;
    int recording; /* building a list, and not running one meanwhile */
    int out_of_memory;
    int depth;
};

/* Records a command. `format` has one letter per argument: u (unsigned),
 * d (double), or b, only last, for a pointer and a size_t: that many bytes
 * are copied, or none for a null pointer. GL_COMPILE_AND_EXECUTE runs it too. */
void sxgl_list_record(struct sxgl_list_state* lists, enum sxgl_list_op op, const char* format, ...);
void sxgl_list_call(struct sxgl_list_state* lists, GLuint name);
void sxgl_list_call_many(struct sxgl_list_state* lists, GLsizei count, GLenum type, const void* names);
/* The bytes of one name of glCallLists, 0 for a type that is not one. */
size_t sxgl_list_name_bytes(GLenum type);
int sxgl_list_exists(const struct sxgl_list_state* lists, GLuint name);
/* The first of `range` unused consecutive names, now in use; 0 when there
 * are none or no memory. */
GLuint sxgl_list_generate(struct sxgl_list_state* lists, GLuint range);
void sxgl_list_delete(struct sxgl_list_state* lists, GLuint first, GLuint range);
/* 0, or -1 when out of memory. */
int sxgl_list_begin(struct sxgl_list_state* lists, GLuint name, GLenum mode);
int sxgl_list_end(struct sxgl_list_state* lists);
void sxgl_list_destroy(struct sxgl_list_state* lists);

/* What sxgl.c runs for the commands that are not entry points as called:
 * images, recorded tightly packed, and the vertices of a client array draw. */
struct sxgl_saved_vertex {
    float position[4];
    float colour[4];
    float normal[3];
    float tex[4];
    int edge;
};
#define SXGL_SAVED_COLOUR 0x1u
#define SXGL_SAVED_NORMAL 0x2u
#define SXGL_SAVED_TEX 0x4u
#define SXGL_SAVED_EDGE 0x8u
void sxgl_list_tight_unpack(GLint saved[6], int enter);
void sxgl_draw_saved(GLenum mode, GLsizei count, unsigned flags, const struct sxgl_saved_vertex* vertices);
