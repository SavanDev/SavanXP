/* The one table of what SxGL implements (docs/roadmaps/open/SXGL_VERSIONS_ROADMAP.md).
 *
 * Every OpenGL entry point SxGL exports is registered here, grouped by where
 * it comes from: the core version, then one group per extension. The same
 * table answers sxgl_get_proc_address and builds GL_EXTENSIONS, so an
 * extension cannot be advertised without its entry points or the other way
 * round. The host test checks that the core group is exactly what <GL/gl.h>
 * declares.
 */

#include "sxgfx/sxgl.h"

#include "sxgl_procs.h"

#include <stddef.h>
#include <string.h>

struct sxgl_proc_entry {
    const char* name;
    sxgl_proc proc;
};

struct sxgl_extension_entry {
    const char* name; /* NULL for the core version */
    const struct sxgl_proc_entry* procs;
    size_t count;
};

#define SXGL_PROC(function) {#function, (sxgl_proc)function}

static const struct sxgl_proc_entry g_core_procs[] = {
    SXGL_PROC(glGetError),
    SXGL_PROC(glGetString),
    SXGL_PROC(glGetBooleanv),
    SXGL_PROC(glGetIntegerv),
    SXGL_PROC(glGetFloatv),
    SXGL_PROC(glGetDoublev),
    SXGL_PROC(glFlush),
    SXGL_PROC(glFinish),
    SXGL_PROC(glHint),
    SXGL_PROC(glEnable),
    SXGL_PROC(glDisable),
    SXGL_PROC(glIsEnabled),
    SXGL_PROC(glViewport),
    SXGL_PROC(glDepthRange),
    SXGL_PROC(glScissor),
    SXGL_PROC(glClearColor),
    SXGL_PROC(glClearDepth),
    SXGL_PROC(glClearStencil),
    SXGL_PROC(glClear),
    SXGL_PROC(glMatrixMode),
    SXGL_PROC(glLoadIdentity),
    SXGL_PROC(glLoadMatrixf),
    SXGL_PROC(glMultMatrixf),
    SXGL_PROC(glPushMatrix),
    SXGL_PROC(glPopMatrix),
    SXGL_PROC(glTranslatef),
    SXGL_PROC(glScalef),
    SXGL_PROC(glRotatef),
    SXGL_PROC(glFrustum),
    SXGL_PROC(glOrtho),
    SXGL_PROC(glDepthFunc),
    SXGL_PROC(glDepthMask),
    SXGL_PROC(glStencilFunc),
    SXGL_PROC(glStencilOp),
    SXGL_PROC(glStencilMask),
    SXGL_PROC(glColorMask),
    SXGL_PROC(glLogicOp),
    SXGL_PROC(glDrawBuffer),
    SXGL_PROC(glReadBuffer),
    SXGL_PROC(glAccum),
    SXGL_PROC(glClearAccum),
    SXGL_PROC(glIndexMask),
    SXGL_PROC(glClearIndex),
    SXGL_PROC(glCullFace),
    SXGL_PROC(glFrontFace),
    SXGL_PROC(glShadeModel),
    SXGL_PROC(glPolygonOffset),
    SXGL_PROC(glAlphaFunc),
    SXGL_PROC(glBlendFunc),
    SXGL_PROC(glLightf),
    SXGL_PROC(glLighti),
    SXGL_PROC(glLightfv),
    SXGL_PROC(glLightiv),
    SXGL_PROC(glGetLightfv),
    SXGL_PROC(glGetLightiv),
    SXGL_PROC(glLightModelf),
    SXGL_PROC(glLightModeli),
    SXGL_PROC(glLightModelfv),
    SXGL_PROC(glLightModeliv),
    SXGL_PROC(glMaterialf),
    SXGL_PROC(glMateriali),
    SXGL_PROC(glMaterialfv),
    SXGL_PROC(glMaterialiv),
    SXGL_PROC(glGetMaterialfv),
    SXGL_PROC(glGetMaterialiv),
    SXGL_PROC(glColorMaterial),
    SXGL_PROC(glFogf),
    SXGL_PROC(glFogi),
    SXGL_PROC(glFogfv),
    SXGL_PROC(glGenTextures),
    SXGL_PROC(glDeleteTextures),
    SXGL_PROC(glBindTexture),
    SXGL_PROC(glTexImage2D),
    SXGL_PROC(glTexSubImage2D),
    SXGL_PROC(glTexParameteri),
    SXGL_PROC(glPolygonMode),
    SXGL_PROC(glPolygonStipple),
    SXGL_PROC(glGetPolygonStipple),
    SXGL_PROC(glEdgeFlag),
    SXGL_PROC(glEdgeFlagv),
    SXGL_PROC(glEdgeFlagPointer),
    SXGL_PROC(glMap1f),
    SXGL_PROC(glMap1d),
    SXGL_PROC(glMap2f),
    SXGL_PROC(glMap2d),
    SXGL_PROC(glGetMapfv),
    SXGL_PROC(glGetMapdv),
    SXGL_PROC(glGetMapiv),
    SXGL_PROC(glEvalCoord1f),
    SXGL_PROC(glEvalCoord1d),
    SXGL_PROC(glEvalCoord1fv),
    SXGL_PROC(glEvalCoord1dv),
    SXGL_PROC(glEvalCoord2f),
    SXGL_PROC(glEvalCoord2d),
    SXGL_PROC(glEvalCoord2fv),
    SXGL_PROC(glEvalCoord2dv),
    SXGL_PROC(glMapGrid1f),
    SXGL_PROC(glMapGrid1d),
    SXGL_PROC(glMapGrid2f),
    SXGL_PROC(glMapGrid2d),
    SXGL_PROC(glEvalPoint1),
    SXGL_PROC(glEvalPoint2),
    SXGL_PROC(glEvalMesh1),
    SXGL_PROC(glEvalMesh2),
    SXGL_PROC(glRenderMode),
    SXGL_PROC(glSelectBuffer),
    SXGL_PROC(glFeedbackBuffer),
    SXGL_PROC(glInitNames),
    SXGL_PROC(glLoadName),
    SXGL_PROC(glPushName),
    SXGL_PROC(glPopName),
    SXGL_PROC(glPassThrough),
    SXGL_PROC(glTexImage1D),
    SXGL_PROC(glTexSubImage1D),
    SXGL_PROC(glCopyTexImage1D),
    SXGL_PROC(glCopyTexSubImage1D),
    SXGL_PROC(glCopyTexImage2D),
    SXGL_PROC(glCopyTexSubImage2D),
    SXGL_PROC(glGetTexImage),
    SXGL_PROC(glGetTexLevelParameteriv),
    SXGL_PROC(glGetTexLevelParameterfv),
    SXGL_PROC(glPrioritizeTextures),
    SXGL_PROC(glAreTexturesResident),
    SXGL_PROC(glTexEnvi),
    SXGL_PROC(glTexGeni),
    SXGL_PROC(glTexGeniv),
    SXGL_PROC(glTexGenf),
    SXGL_PROC(glTexGenfv),
    SXGL_PROC(glTexGend),
    SXGL_PROC(glTexGendv),
    SXGL_PROC(glGetTexGeniv),
    SXGL_PROC(glGetTexGenfv),
    SXGL_PROC(glGetTexGendv),
    SXGL_PROC(glRasterPos2d),
    SXGL_PROC(glRasterPos2dv),
    SXGL_PROC(glRasterPos3d),
    SXGL_PROC(glRasterPos3dv),
    SXGL_PROC(glRasterPos4d),
    SXGL_PROC(glRasterPos4dv),
    SXGL_PROC(glRasterPos2f),
    SXGL_PROC(glRasterPos2fv),
    SXGL_PROC(glRasterPos3f),
    SXGL_PROC(glRasterPos3fv),
    SXGL_PROC(glRasterPos4f),
    SXGL_PROC(glRasterPos4fv),
    SXGL_PROC(glRasterPos2i),
    SXGL_PROC(glRasterPos2iv),
    SXGL_PROC(glRasterPos3i),
    SXGL_PROC(glRasterPos3iv),
    SXGL_PROC(glRasterPos4i),
    SXGL_PROC(glRasterPos4iv),
    SXGL_PROC(glRasterPos2s),
    SXGL_PROC(glRasterPos2sv),
    SXGL_PROC(glRasterPos3s),
    SXGL_PROC(glRasterPos3sv),
    SXGL_PROC(glRasterPos4s),
    SXGL_PROC(glRasterPos4sv),
    SXGL_PROC(glBitmap),
    SXGL_PROC(glPixelStoref),
    SXGL_PROC(glPixelStorei),
    SXGL_PROC(glPixelTransferf),
    SXGL_PROC(glPixelTransferi),
    SXGL_PROC(glPixelZoom),
    SXGL_PROC(glPixelMapfv),
    SXGL_PROC(glPixelMapuiv),
    SXGL_PROC(glPixelMapusv),
    SXGL_PROC(glGetPixelMapfv),
    SXGL_PROC(glGetPixelMapuiv),
    SXGL_PROC(glGetPixelMapusv),
    SXGL_PROC(glDrawPixels),
    SXGL_PROC(glReadPixels),
    SXGL_PROC(glCopyPixels),
    SXGL_PROC(glPointSize),
    SXGL_PROC(glLineWidth),
    SXGL_PROC(glLineStipple),
    SXGL_PROC(glBegin),
    SXGL_PROC(glEnd),
    SXGL_PROC(glVertex2f),
    SXGL_PROC(glVertex3f),
    SXGL_PROC(glVertex3fv),
    SXGL_PROC(glColor3f),
    SXGL_PROC(glColor4f),
    SXGL_PROC(glColor3fv),
    SXGL_PROC(glColor4fv),
    SXGL_PROC(glColor3ub),
    SXGL_PROC(glColor4ub),
    SXGL_PROC(glNormal3f),
    SXGL_PROC(glNormal3fv),
    SXGL_PROC(glTexCoord2f),
    SXGL_PROC(glTexCoord2fv),
    SXGL_PROC(glEnableClientState),
    SXGL_PROC(glDisableClientState),
    SXGL_PROC(glVertexPointer),
    SXGL_PROC(glColorPointer),
    SXGL_PROC(glNormalPointer),
    SXGL_PROC(glTexCoordPointer),
    SXGL_PROC(glDrawArrays),
    SXGL_PROC(glDrawElements),
    SXGL_PROC(glNewList),
    SXGL_PROC(glEndList),
    SXGL_PROC(glCallList),
    SXGL_PROC(glCallLists),
    SXGL_PROC(glListBase),
    SXGL_PROC(glGenLists),
    SXGL_PROC(glDeleteLists),
    SXGL_PROC(glIsList),
    SXGL_PROC(glClipPlane),
    SXGL_PROC(glGetClipPlane),
    SXGL_PROC(glLoadMatrixd),
    SXGL_PROC(glMultMatrixd),
    SXGL_PROC(glTranslated),
    SXGL_PROC(glScaled),
    SXGL_PROC(glRotated),
    SXGL_PROC(glFogiv),
    SXGL_PROC(glIsTexture),
    SXGL_PROC(glTexParameterf),
    SXGL_PROC(glTexParameterfv),
    SXGL_PROC(glTexParameteriv),
    SXGL_PROC(glGetTexParameterfv),
    SXGL_PROC(glGetTexParameteriv),
    SXGL_PROC(glTexEnvf),
    SXGL_PROC(glTexEnvfv),
    SXGL_PROC(glTexEnviv),
    SXGL_PROC(glGetTexEnvfv),
    SXGL_PROC(glGetTexEnviv),
    SXGL_PROC(glVertex2d),
    SXGL_PROC(glVertex2dv),
    SXGL_PROC(glVertex3d),
    SXGL_PROC(glVertex3dv),
    SXGL_PROC(glVertex4d),
    SXGL_PROC(glVertex4dv),
    SXGL_PROC(glVertex2fv),
    SXGL_PROC(glVertex4f),
    SXGL_PROC(glVertex4fv),
    SXGL_PROC(glVertex2i),
    SXGL_PROC(glVertex2iv),
    SXGL_PROC(glVertex3i),
    SXGL_PROC(glVertex3iv),
    SXGL_PROC(glVertex4i),
    SXGL_PROC(glVertex4iv),
    SXGL_PROC(glVertex2s),
    SXGL_PROC(glVertex2sv),
    SXGL_PROC(glVertex3s),
    SXGL_PROC(glVertex3sv),
    SXGL_PROC(glVertex4s),
    SXGL_PROC(glVertex4sv),
    SXGL_PROC(glTexCoord1d),
    SXGL_PROC(glTexCoord1dv),
    SXGL_PROC(glTexCoord2d),
    SXGL_PROC(glTexCoord2dv),
    SXGL_PROC(glTexCoord3d),
    SXGL_PROC(glTexCoord3dv),
    SXGL_PROC(glTexCoord4d),
    SXGL_PROC(glTexCoord4dv),
    SXGL_PROC(glTexCoord1f),
    SXGL_PROC(glTexCoord1fv),
    SXGL_PROC(glTexCoord3f),
    SXGL_PROC(glTexCoord3fv),
    SXGL_PROC(glTexCoord4f),
    SXGL_PROC(glTexCoord4fv),
    SXGL_PROC(glTexCoord1i),
    SXGL_PROC(glTexCoord1iv),
    SXGL_PROC(glTexCoord2i),
    SXGL_PROC(glTexCoord2iv),
    SXGL_PROC(glTexCoord3i),
    SXGL_PROC(glTexCoord3iv),
    SXGL_PROC(glTexCoord4i),
    SXGL_PROC(glTexCoord4iv),
    SXGL_PROC(glTexCoord1s),
    SXGL_PROC(glTexCoord1sv),
    SXGL_PROC(glTexCoord2s),
    SXGL_PROC(glTexCoord2sv),
    SXGL_PROC(glTexCoord3s),
    SXGL_PROC(glTexCoord3sv),
    SXGL_PROC(glTexCoord4s),
    SXGL_PROC(glTexCoord4sv),
    SXGL_PROC(glColor3b),
    SXGL_PROC(glColor3bv),
    SXGL_PROC(glColor4b),
    SXGL_PROC(glColor4bv),
    SXGL_PROC(glColor3d),
    SXGL_PROC(glColor3dv),
    SXGL_PROC(glColor4d),
    SXGL_PROC(glColor4dv),
    SXGL_PROC(glColor3i),
    SXGL_PROC(glColor3iv),
    SXGL_PROC(glColor4i),
    SXGL_PROC(glColor4iv),
    SXGL_PROC(glColor3s),
    SXGL_PROC(glColor3sv),
    SXGL_PROC(glColor4s),
    SXGL_PROC(glColor4sv),
    SXGL_PROC(glColor3ubv),
    SXGL_PROC(glColor4ubv),
    SXGL_PROC(glColor3ui),
    SXGL_PROC(glColor3uiv),
    SXGL_PROC(glColor4ui),
    SXGL_PROC(glColor4uiv),
    SXGL_PROC(glColor3us),
    SXGL_PROC(glColor3usv),
    SXGL_PROC(glColor4us),
    SXGL_PROC(glColor4usv),
    SXGL_PROC(glNormal3b),
    SXGL_PROC(glNormal3bv),
    SXGL_PROC(glNormal3d),
    SXGL_PROC(glNormal3dv),
    SXGL_PROC(glNormal3i),
    SXGL_PROC(glNormal3iv),
    SXGL_PROC(glNormal3s),
    SXGL_PROC(glNormal3sv),
    SXGL_PROC(glIndexd),
    SXGL_PROC(glIndexdv),
    SXGL_PROC(glIndexf),
    SXGL_PROC(glIndexfv),
    SXGL_PROC(glIndexi),
    SXGL_PROC(glIndexiv),
    SXGL_PROC(glIndexs),
    SXGL_PROC(glIndexsv),
    SXGL_PROC(glIndexub),
    SXGL_PROC(glIndexubv),
    SXGL_PROC(glRectd),
    SXGL_PROC(glRectdv),
    SXGL_PROC(glRectf),
    SXGL_PROC(glRectfv),
    SXGL_PROC(glRecti),
    SXGL_PROC(glRectiv),
    SXGL_PROC(glRects),
    SXGL_PROC(glRectsv),
    SXGL_PROC(glIndexPointer),
    SXGL_PROC(glInterleavedArrays),
    SXGL_PROC(glGetPointerv),
    SXGL_PROC(glArrayElement),
    SXGL_PROC(glPushAttrib),
    SXGL_PROC(glPopAttrib),
    SXGL_PROC(glPushClientAttrib),
    SXGL_PROC(glPopClientAttrib),
};

/* GL_EXT_bgra is a pixel format: it adds a token and no entry point. */
static const struct sxgl_extension_entry g_extensions[] = {
    {NULL, g_core_procs, sizeof(g_core_procs) / sizeof(g_core_procs[0])},
    {"GL_EXT_bgra", NULL, 0},
};

#define SXGL_EXTENSION_COUNT (sizeof(g_extensions) / sizeof(g_extensions[0]))

sxgl_proc sxgl_get_proc_address(const char* name)
{
    size_t extension;
    size_t index;

    if (name == NULL) {
        return NULL;
    }
    for (extension = 0; extension < SXGL_EXTENSION_COUNT; ++extension) {
        const struct sxgl_extension_entry* entry = &g_extensions[extension];
        for (index = 0; index < entry->count; ++index) {
            if (strcmp(entry->procs[index].name, name) == 0) {
                return entry->procs[index].proc;
            }
        }
    }
    return NULL;
}

/* Built on first use. SxGL is single-threaded, and the string never changes
 * once built. Its size is checked against the table by the host test. */
static char g_extension_string[512];

const char* sxgl_extension_string(void)
{
    size_t extension;
    size_t used = 0;

    if (g_extension_string[0] != '\0') {
        return g_extension_string;
    }
    for (extension = 0; extension < SXGL_EXTENSION_COUNT; ++extension) {
        const char* name = g_extensions[extension].name;
        size_t length;

        if (name == NULL) {
            continue;
        }
        length = strlen(name);
        if (used + (used != 0 ? 1u : 0u) + length + 1u > sizeof(g_extension_string)) {
            break;
        }
        if (used != 0) {
            g_extension_string[used++] = ' ';
        }
        memcpy(g_extension_string + used, name, length);
        used += length;
    }
    g_extension_string[used] = '\0';
    return g_extension_string;
}
