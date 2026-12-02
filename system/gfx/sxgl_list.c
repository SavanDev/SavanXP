/* SxGL's display lists (OpenGL 1.1, section 5.4).
 *
 * A list is an array of 8-byte words: each command a header (operation and
 * length) followed by its arguments, with data the program passed by pointer
 * copied in. Commands are validated when they run, as GL says, so recording
 * never raises their errors.
 */

#include "sxgl_list.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

union sxgl_list_word {
    double real;
    uint64_t word;
    struct {
        uint32_t op;
        uint32_t length; /* in words, this one included */
    } head;
};

struct sxgl_list {
    union sxgl_list_word* words;
    size_t count;
    size_t capacity;
};

/* A short vector is padded to this: a command that fails on an unknown name
 * still has something to point at. */
#define SXGL_LIST_MIN_BLOB 4u

static void sxgl_list_free(struct sxgl_list* list)
{
    if (list != 0) {
        free(list->words);
        free(list);
    }
}

static void sxgl_list_run_command(struct sxgl_list_state* lists, const union sxgl_list_word* head)
{
    const union sxgl_list_word* v = head + 1;
    uint32_t arguments = head->head.length - 1u;
    GLint saved[6];

#define BLOB(index) (arguments > (index) ? (const void*)&v[index] : (const void*)0)
    switch ((enum sxgl_list_op)head->head.op) {
    case SXGL_OP_glViewport:
        glViewport((GLint)v[0].word, (GLint)v[1].word, (GLsizei)v[2].word, (GLsizei)v[3].word);
        break;
    case SXGL_OP_glDepthRange:
        glDepthRange((GLclampd)v[0].real, (GLclampd)v[1].real);
        break;
    case SXGL_OP_glScissor:
        glScissor((GLint)v[0].word, (GLint)v[1].word, (GLsizei)v[2].word, (GLsizei)v[3].word);
        break;
    case SXGL_OP_glClearColor:
        glClearColor((GLclampf)v[0].real, (GLclampf)v[1].real, (GLclampf)v[2].real, (GLclampf)v[3].real);
        break;
    case SXGL_OP_glClearDepth:
        glClearDepth((GLclampd)v[0].real);
        break;
    case SXGL_OP_glClearStencil:
        glClearStencil((GLint)v[0].word);
        break;
    case SXGL_OP_glLogicOp:
        glLogicOp((GLenum)v[0].word);
        break;
    case SXGL_OP_glDrawBuffer:
        glDrawBuffer((GLenum)v[0].word);
        break;
    case SXGL_OP_glReadBuffer:
        glReadBuffer((GLenum)v[0].word);
        break;
    case SXGL_OP_glAccum:
        glAccum((GLenum)v[0].word, (GLfloat)v[1].real);
        break;
    case SXGL_OP_glClearAccum:
        glClearAccum((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLfloat)v[3].real);
        break;
    case SXGL_OP_glIndexMask:
        glIndexMask((GLuint)v[0].word);
        break;
    case SXGL_OP_glClearIndex:
        glClearIndex((GLfloat)v[0].real);
        break;
    case SXGL_OP_glMap1f:
        glMap1f((GLenum)v[0].word, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLint)v[3].word, (GLint)v[4].word,
            (const GLfloat*)BLOB(5));
        break;
    case SXGL_OP_glMap2f:
        glMap2f((GLenum)v[0].word, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLint)v[3].word, (GLint)v[4].word,
            (GLfloat)v[5].real, (GLfloat)v[6].real, (GLint)v[7].word, (GLint)v[8].word, (const GLfloat*)BLOB(9));
        break;
    case SXGL_OP_glMapGrid1d:
        glMapGrid1d((GLint)v[0].word, v[1].real, v[2].real);
        break;
    case SXGL_OP_glMapGrid2d:
        glMapGrid2d((GLint)v[0].word, v[1].real, v[2].real, (GLint)v[3].word, v[4].real, v[5].real);
        break;
    case SXGL_OP_glEvalCoord1d:
        glEvalCoord1d(v[0].real);
        break;
    case SXGL_OP_glEvalCoord2d:
        glEvalCoord2d(v[0].real, v[1].real);
        break;
    case SXGL_OP_glEvalPoint1:
        glEvalPoint1((GLint)v[0].word);
        break;
    case SXGL_OP_glEvalPoint2:
        glEvalPoint2((GLint)v[0].word, (GLint)v[1].word);
        break;
    case SXGL_OP_glEvalMesh1:
        glEvalMesh1((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word);
        break;
    case SXGL_OP_glEvalMesh2:
        glEvalMesh2((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word, (GLint)v[3].word, (GLint)v[4].word);
        break;
    case SXGL_OP_glInitNames:
        glInitNames();
        break;
    case SXGL_OP_glLoadName:
        glLoadName((GLuint)v[0].word);
        break;
    case SXGL_OP_glPushName:
        glPushName((GLuint)v[0].word);
        break;
    case SXGL_OP_glPopName:
        glPopName();
        break;
    case SXGL_OP_glPassThrough:
        glPassThrough((GLfloat)v[0].real);
        break;
    case SXGL_OP_glClear:
        glClear((GLbitfield)v[0].word);
        break;
    case SXGL_OP_glMatrixMode:
        glMatrixMode((GLenum)v[0].word);
        break;
    case SXGL_OP_glLoadIdentity:
        glLoadIdentity();
        break;
    case SXGL_OP_glLoadMatrixf:
        glLoadMatrixf((const GLfloat*)BLOB(0));
        break;
    case SXGL_OP_glMultMatrixf:
        glMultMatrixf((const GLfloat*)BLOB(0));
        break;
    case SXGL_OP_glPushMatrix:
        glPushMatrix();
        break;
    case SXGL_OP_glPopMatrix:
        glPopMatrix();
        break;
    case SXGL_OP_glTranslatef:
        glTranslatef((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real);
        break;
    case SXGL_OP_glScalef:
        glScalef((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real);
        break;
    case SXGL_OP_glRotatef:
        glRotatef((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLfloat)v[3].real);
        break;
    case SXGL_OP_glFrustum:
        glFrustum((GLdouble)v[0].real, (GLdouble)v[1].real, (GLdouble)v[2].real, (GLdouble)v[3].real,
            (GLdouble)v[4].real, (GLdouble)v[5].real);
        break;
    case SXGL_OP_glClipPlane:
        glClipPlane((GLenum)v[0].word, (const GLdouble*)BLOB(1));
        break;
    case SXGL_OP_glOrtho:
        glOrtho((GLdouble)v[0].real, (GLdouble)v[1].real, (GLdouble)v[2].real, (GLdouble)v[3].real,
            (GLdouble)v[4].real, (GLdouble)v[5].real);
        break;
    case SXGL_OP_glDepthFunc:
        glDepthFunc((GLenum)v[0].word);
        break;
    case SXGL_OP_glDepthMask:
        glDepthMask((GLboolean)v[0].word);
        break;
    case SXGL_OP_glStencilFunc:
        glStencilFunc((GLenum)v[0].word, (GLint)v[1].word, (GLuint)v[2].word);
        break;
    case SXGL_OP_glStencilOp:
        glStencilOp((GLenum)v[0].word, (GLenum)v[1].word, (GLenum)v[2].word);
        break;
    case SXGL_OP_glStencilMask:
        glStencilMask((GLuint)v[0].word);
        break;
    case SXGL_OP_glColorMask:
        glColorMask((GLboolean)v[0].word, (GLboolean)v[1].word, (GLboolean)v[2].word, (GLboolean)v[3].word);
        break;
    case SXGL_OP_glCullFace:
        glCullFace((GLenum)v[0].word);
        break;
    case SXGL_OP_glFrontFace:
        glFrontFace((GLenum)v[0].word);
        break;
    case SXGL_OP_glPolygonOffset:
        glPolygonOffset((GLfloat)v[0].real, (GLfloat)v[1].real);
        break;
    case SXGL_OP_glPolygonMode:
        glPolygonMode((GLenum)v[0].word, (GLenum)v[1].word);
        break;
    case SXGL_OP_glPolygonStipple:
        sxgl_list_tight_unpack(saved, 1);
        glPolygonStipple((const GLubyte*)BLOB(0));
        sxgl_list_tight_unpack(saved, 0);
        break;
    case SXGL_OP_glEdgeFlag:
        glEdgeFlag((GLboolean)v[0].word);
        break;
    case SXGL_OP_glShadeModel:
        glShadeModel((GLenum)v[0].word);
        break;
    case SXGL_OP_glAlphaFunc:
        glAlphaFunc((GLenum)v[0].word, (GLclampf)v[1].real);
        break;
    case SXGL_OP_glBlendFunc:
        glBlendFunc((GLenum)v[0].word, (GLenum)v[1].word);
        break;
    case SXGL_OP_glEnable:
        glEnable((GLenum)v[0].word);
        break;
    case SXGL_OP_glDisable:
        glDisable((GLenum)v[0].word);
        break;
    case SXGL_OP_glHint:
        glHint((GLenum)v[0].word, (GLenum)v[1].word);
        break;
    case SXGL_OP_glLightf:
        glLightf((GLenum)v[0].word, (GLenum)v[1].word, (GLfloat)v[2].real);
        break;
    case SXGL_OP_glLighti:
        glLighti((GLenum)v[0].word, (GLenum)v[1].word, (GLint)v[2].word);
        break;
    case SXGL_OP_glLightfv:
        glLightfv((GLenum)v[0].word, (GLenum)v[1].word, (const GLfloat*)BLOB(2));
        break;
    case SXGL_OP_glLightiv:
        glLightiv((GLenum)v[0].word, (GLenum)v[1].word, (const GLint*)BLOB(2));
        break;
    case SXGL_OP_glLightModelf:
        glLightModelf((GLenum)v[0].word, (GLfloat)v[1].real);
        break;
    case SXGL_OP_glLightModeli:
        glLightModeli((GLenum)v[0].word, (GLint)v[1].word);
        break;
    case SXGL_OP_glLightModelfv:
        glLightModelfv((GLenum)v[0].word, (const GLfloat*)BLOB(1));
        break;
    case SXGL_OP_glLightModeliv:
        glLightModeliv((GLenum)v[0].word, (const GLint*)BLOB(1));
        break;
    case SXGL_OP_glMaterialf:
        glMaterialf((GLenum)v[0].word, (GLenum)v[1].word, (GLfloat)v[2].real);
        break;
    case SXGL_OP_glMateriali:
        glMateriali((GLenum)v[0].word, (GLenum)v[1].word, (GLint)v[2].word);
        break;
    case SXGL_OP_glMaterialfv:
        glMaterialfv((GLenum)v[0].word, (GLenum)v[1].word, (const GLfloat*)BLOB(2));
        break;
    case SXGL_OP_glMaterialiv:
        glMaterialiv((GLenum)v[0].word, (GLenum)v[1].word, (const GLint*)BLOB(2));
        break;
    case SXGL_OP_glColorMaterial:
        glColorMaterial((GLenum)v[0].word, (GLenum)v[1].word);
        break;
    case SXGL_OP_glFogf:
        glFogf((GLenum)v[0].word, (GLfloat)v[1].real);
        break;
    case SXGL_OP_glFogi:
        glFogi((GLenum)v[0].word, (GLint)v[1].word);
        break;
    case SXGL_OP_glFogfv:
        glFogfv((GLenum)v[0].word, (const GLfloat*)BLOB(1));
        break;
    case SXGL_OP_glBindTexture:
        glBindTexture((GLenum)v[0].word, (GLuint)v[1].word);
        break;
    case SXGL_OP_glPixelTransferf:
        glPixelTransferf((GLenum)v[0].word, (GLfloat)v[1].real);
        break;
    case SXGL_OP_glPixelTransferi:
        glPixelTransferi((GLenum)v[0].word, (GLint)v[1].word);
        break;
    case SXGL_OP_glPixelZoom:
        glPixelZoom((GLfloat)v[0].real, (GLfloat)v[1].real);
        break;
    case SXGL_OP_glPixelMapfv:
        glPixelMapfv((GLenum)v[0].word, (GLsizei)v[1].word, (const GLfloat*)BLOB(2));
        break;
    case SXGL_OP_glPixelMapuiv:
        glPixelMapuiv((GLenum)v[0].word, (GLsizei)v[1].word, (const GLuint*)BLOB(2));
        break;
    case SXGL_OP_glPixelMapusv:
        glPixelMapusv((GLenum)v[0].word, (GLsizei)v[1].word, (const GLushort*)BLOB(2));
        break;
    case SXGL_OP_glTexParameteri:
        glTexParameteri((GLenum)v[0].word, (GLenum)v[1].word, (GLint)v[2].word);
        break;
    case SXGL_OP_glTexParameterf:
        glTexParameterf((GLenum)v[0].word, (GLenum)v[1].word, (GLfloat)v[2].real);
        break;
    case SXGL_OP_glPrioritizeTextures: {
        GLuint name = (GLuint)v[1].word;
        GLclampf priority = (GLclampf)v[2].real;
        glPrioritizeTextures((GLsizei)v[0].word, &name, &priority);
        break;
    }
    case SXGL_OP_glCopyTexImage2D:
        glCopyTexImage2D((GLenum)v[0].word, (GLint)v[1].word, (GLenum)v[2].word, (GLint)v[3].word, (GLint)v[4].word,
            (GLsizei)v[5].word, (GLsizei)v[6].word, (GLint)v[7].word);
        break;
    case SXGL_OP_glCopyTexImage1D:
        glCopyTexImage1D((GLenum)v[0].word, (GLint)v[1].word, (GLenum)v[2].word, (GLint)v[3].word, (GLint)v[4].word,
            (GLsizei)v[5].word, (GLint)v[6].word);
        break;
    case SXGL_OP_glCopyTexSubImage1D:
        glCopyTexSubImage1D((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word, (GLint)v[3].word,
            (GLint)v[4].word, (GLsizei)v[5].word);
        break;
    case SXGL_OP_glTexParameterfv:
        glTexParameterfv((GLenum)v[0].word, (GLenum)v[1].word, (const GLfloat*)BLOB(2));
        break;
    case SXGL_OP_glCopyTexSubImage2D:
        glCopyTexSubImage2D((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word, (GLint)v[3].word,
            (GLint)v[4].word, (GLint)v[5].word, (GLsizei)v[6].word, (GLsizei)v[7].word);
        break;
    case SXGL_OP_glTexEnvi:
        glTexEnvi((GLenum)v[0].word, (GLenum)v[1].word, (GLint)v[2].word);
        break;
    case SXGL_OP_glTexGeni:
        glTexGeni((GLenum)v[0].word, (GLenum)v[1].word, (GLint)v[2].word);
        break;
    case SXGL_OP_glTexGeniv:
        glTexGeniv((GLenum)v[0].word, (GLenum)v[1].word, (const GLint*)BLOB(2));
        break;
    case SXGL_OP_glTexGenf:
        glTexGenf((GLenum)v[0].word, (GLenum)v[1].word, (GLfloat)v[2].real);
        break;
    case SXGL_OP_glTexGenfv:
        glTexGenfv((GLenum)v[0].word, (GLenum)v[1].word, (const GLfloat*)BLOB(2));
        break;
    case SXGL_OP_glTexGend:
        glTexGend((GLenum)v[0].word, (GLenum)v[1].word, (GLdouble)v[2].real);
        break;
    case SXGL_OP_glTexGendv:
        glTexGendv((GLenum)v[0].word, (GLenum)v[1].word, (const GLdouble*)BLOB(2));
        break;
    case SXGL_OP_glCopyPixels:
        glCopyPixels((GLint)v[0].word, (GLint)v[1].word, (GLsizei)v[2].word, (GLsizei)v[3].word, (GLenum)v[4].word);
        break;
    case SXGL_OP_glPointSize:
        glPointSize((GLfloat)v[0].real);
        break;
    case SXGL_OP_glLineWidth:
        glLineWidth((GLfloat)v[0].real);
        break;
    case SXGL_OP_glLineStipple:
        glLineStipple((GLint)v[0].word, (GLushort)v[1].word);
        break;
    case SXGL_OP_glBegin:
        glBegin((GLenum)v[0].word);
        break;
    case SXGL_OP_glEnd:
        glEnd();
        break;
    case SXGL_OP_glColor4f:
        glColor4f((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLfloat)v[3].real);
        break;
    case SXGL_OP_glNormal3f:
        glNormal3f((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real);
        break;
    case SXGL_OP_glTexCoord4f:
        glTexCoord4f((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLfloat)v[3].real);
        break;
    case SXGL_OP_glRasterPos4f:
        glRasterPos4f((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLfloat)v[3].real);
        break;
    case SXGL_OP_glVertex4f:
        glVertex4f((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLfloat)v[3].real);
        break;
    case SXGL_OP_glIndexf:
        glIndexf((GLfloat)v[0].real);
        break;
    case SXGL_OP_glRectf:
        glRectf((GLfloat)v[0].real, (GLfloat)v[1].real, (GLfloat)v[2].real, (GLfloat)v[3].real);
        break;
    case SXGL_OP_glTexEnvfv:
        glTexEnvfv((GLenum)v[0].word, (GLenum)v[1].word, (const GLfloat*)BLOB(2));
        break;
    case SXGL_OP_glCallList:
        sxgl_list_call(lists, (GLuint)v[0].word);
        break;
    case SXGL_OP_glCallLists:
        glCallLists((GLsizei)v[0].word, (GLenum)v[1].word, BLOB(2));
        break;
    case SXGL_OP_glPushAttrib:
        glPushAttrib((GLbitfield)v[0].word);
        break;
    case SXGL_OP_glPopAttrib:
        glPopAttrib();
        break;
    case SXGL_OP_glListBase:
        glListBase((GLuint)v[0].word);
        break;
    case SXGL_OP_glTexImage1D:
        sxgl_list_tight_unpack(saved, 1);
        glTexImage1D((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word, (GLsizei)v[3].word, (GLint)v[4].word,
            (GLenum)v[5].word, (GLenum)v[6].word, BLOB(7));
        sxgl_list_tight_unpack(saved, 0);
        break;
    case SXGL_OP_glTexSubImage1D:
        sxgl_list_tight_unpack(saved, 1);
        glTexSubImage1D((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word, (GLsizei)v[3].word,
            (GLenum)v[4].word, (GLenum)v[5].word, BLOB(6));
        sxgl_list_tight_unpack(saved, 0);
        break;
    case SXGL_OP_glTexImage2D:
        sxgl_list_tight_unpack(saved, 1);
        glTexImage2D((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word, (GLsizei)v[3].word, (GLsizei)v[4].word,
            (GLint)v[5].word, (GLenum)v[6].word, (GLenum)v[7].word, BLOB(8));
        sxgl_list_tight_unpack(saved, 0);
        break;
    case SXGL_OP_glTexSubImage2D:
        sxgl_list_tight_unpack(saved, 1);
        glTexSubImage2D((GLenum)v[0].word, (GLint)v[1].word, (GLint)v[2].word, (GLint)v[3].word, (GLsizei)v[4].word,
            (GLsizei)v[5].word, (GLenum)v[6].word, (GLenum)v[7].word, BLOB(8));
        sxgl_list_tight_unpack(saved, 0);
        break;
    case SXGL_OP_glDrawPixels:
        sxgl_list_tight_unpack(saved, 1);
        glDrawPixels((GLsizei)v[0].word, (GLsizei)v[1].word, (GLenum)v[2].word, (GLenum)v[3].word, BLOB(4));
        sxgl_list_tight_unpack(saved, 0);
        break;
    case SXGL_OP_glBitmap:
        sxgl_list_tight_unpack(saved, 1);
        glBitmap((GLsizei)v[0].word, (GLsizei)v[1].word, (GLfloat)v[2].real, (GLfloat)v[3].real, (GLfloat)v[4].real,
            (GLfloat)v[5].real, BLOB(6));
        sxgl_list_tight_unpack(saved, 0);
        break;
    case SXGL_OP_arrays:
        sxgl_draw_saved((GLenum)v[0].word, (GLsizei)v[1].word, (unsigned)v[2].word, BLOB(3));
        break;
    }
#undef BLOB
}

/* Room for `needed` words at the end of the list being built. */
static union sxgl_list_word* sxgl_list_room(struct sxgl_list* list, size_t needed)
{
    if (needed > list->capacity - list->count) {
        size_t capacity = list->capacity != 0 ? list->capacity : 64u;
        union sxgl_list_word* grown;

        while (capacity - list->count < needed) {
            if (capacity > SIZE_MAX / sizeof(*grown) / 2u) {
                return 0;
            }
            capacity *= 2u;
        }
        grown = malloc(capacity * sizeof(*grown));
        if (grown == 0) {
            return 0;
        }
        if (list->count != 0) {
            memcpy(grown, list->words, list->count * sizeof(*grown));
        }
        free(list->words);
        list->words = grown;
        list->capacity = capacity;
    }
    return list->words + list->count;
}

void sxgl_list_record(struct sxgl_list_state* lists, enum sxgl_list_op op, const char* format, ...)
{
    struct sxgl_list* list = lists->building;
    size_t fixed = strlen(format);
    size_t blob_words = 0;
    size_t start = list->count;
    union sxgl_list_word* out;
    va_list arguments;
    size_t index;

    if (lists->out_of_memory) {
        return;
    }
    out = sxgl_list_room(list, 1u + fixed);
    if (out == 0) {
        lists->out_of_memory = 1;
        return;
    }
    va_start(arguments, format);
    for (index = 0; index < fixed && format[index] != 'b'; ++index) {
        if (format[index] == 'd') {
            out[1u + index].real = va_arg(arguments, double);
        } else {
            out[1u + index].word = va_arg(arguments, unsigned);
        }
    }
    if (index < fixed) {
        const void* data = va_arg(arguments, const void*);
        size_t bytes = va_arg(arguments, size_t);

        fixed = index;
        if (data != 0) {
            blob_words = bytes / sizeof(*out) + (bytes % sizeof(*out) != 0);
            blob_words = blob_words < SXGL_LIST_MIN_BLOB ? SXGL_LIST_MIN_BLOB : blob_words;
            out = blob_words < UINT32_MAX - 1u - fixed ? sxgl_list_room(list, 1u + fixed + blob_words) : 0;
            /* The fixed arguments lie past count: a move has to bring them. */
            if (out != 0) {
                va_list again;
                size_t argument;

                va_start(again, format);
                for (argument = 0; argument < fixed; ++argument) {
                    if (format[argument] == 'd') {
                        out[1u + argument].real = va_arg(again, double);
                    } else {
                        out[1u + argument].word = va_arg(again, unsigned);
                    }
                }
                va_end(again);
                memset(out + 1u + fixed, 0, blob_words * sizeof(*out));
                memcpy(out + 1u + fixed, data, bytes);
            }
        }
    }
    va_end(arguments);
    if (out == 0) {
        lists->out_of_memory = 1;
        return;
    }
    out->head.op = (uint32_t)op;
    out->head.length = (uint32_t)(1u + fixed + blob_words);
    list->count += out->head.length;
    if (lists->mode == GL_COMPILE_AND_EXECUTE) {
        lists->recording = 0;
        sxgl_list_run_command(lists, list->words + start);
        lists->recording = 1;
    }
}

/* ------------------------------------------------------------------------
 * Names
 * ------------------------------------------------------------------------ */

/* The first entry whose name is not below `name`. */
static size_t sxgl_list_find(const struct sxgl_list_state* lists, GLuint name)
{
    size_t low = 0;
    size_t high = lists->count;

    while (low < high) {
        size_t middle = low + (high - low) / 2u;
        if (lists->entries[middle].name < name) {
            low = middle + 1u;
        } else {
            high = middle;
        }
    }
    return low;
}

int sxgl_list_exists(const struct sxgl_list_state* lists, GLuint name)
{
    size_t at = sxgl_list_find(lists, name);
    return at < lists->count && lists->entries[at].name == name;
}

/* Opens a gap of `range` entries at `at`. */
static int sxgl_list_insert(struct sxgl_list_state* lists, size_t at, size_t range)
{
    if (range > lists->capacity - lists->count) {
        size_t capacity = lists->capacity != 0 ? lists->capacity : 16u;
        struct sxgl_list_entry* grown;

        while (capacity - lists->count < range) {
            if (capacity > SIZE_MAX / sizeof(*grown) / 2u) {
                return -1;
            }
            capacity *= 2u;
        }
        grown = malloc(capacity * sizeof(*grown));
        if (grown == 0) {
            return -1;
        }
        if (lists->count != 0) {
            memcpy(grown, lists->entries, lists->count * sizeof(*grown));
        }
        free(lists->entries);
        lists->entries = grown;
        lists->capacity = capacity;
    }
    if (at < lists->count) {
        memmove(lists->entries + at + range, lists->entries + at, (lists->count - at) * sizeof(*lists->entries));
    }
    lists->count += range;
    return 0;
}

GLuint sxgl_list_generate(struct sxgl_list_state* lists, GLuint range)
{
    uint64_t first = 1;
    size_t at;
    GLuint index;

    for (at = 0; at < lists->count && lists->entries[at].name - first < range; ++at) {
        first = (uint64_t)lists->entries[at].name + 1u;
    }
    if (first + range - 1u > UINT32_MAX || sxgl_list_insert(lists, at, range) != 0) {
        return 0;
    }
    for (index = 0; index < range; ++index) {
        lists->entries[at + index].name = (GLuint)first + index;
        lists->entries[at + index].list = 0;
    }
    return (GLuint)first;
}

void sxgl_list_delete(struct sxgl_list_state* lists, GLuint first, GLuint range)
{
    size_t from = sxgl_list_find(lists, first);
    size_t to = from;

    while (to < lists->count && lists->entries[to].name - first < range) {
        sxgl_list_free(lists->entries[to].list);
        ++to;
    }
    if (to > from) {
        memmove(lists->entries + from, lists->entries + to, (lists->count - to) * sizeof(*lists->entries));
        lists->count -= to - from;
    }
}

int sxgl_list_begin(struct sxgl_list_state* lists, GLuint name, GLenum mode)
{
    lists->building = malloc(sizeof(*lists->building));
    if (lists->building == 0) {
        return -1;
    }
    memset(lists->building, 0, sizeof(*lists->building));
    lists->index = name;
    lists->mode = mode;
    lists->out_of_memory = 0;
    lists->recording = 1;
    return 0;
}

/* The old contents stay callable until here, and stay if memory ran out. */
int sxgl_list_end(struct sxgl_list_state* lists)
{
    GLuint name = lists->index;
    size_t at = sxgl_list_find(lists, name);
    int failed = lists->out_of_memory;

    if (!failed && !sxgl_list_exists(lists, name)) {
        failed = sxgl_list_insert(lists, at, 1u) != 0;
        if (!failed) {
            lists->entries[at].name = name;
            lists->entries[at].list = 0;
        }
    }
    if (failed) {
        sxgl_list_free(lists->building);
    } else {
        sxgl_list_free(lists->entries[at].list);
        lists->entries[at].list = lists->building;
    }
    lists->building = 0;
    lists->index = 0;
    lists->mode = 0;
    lists->recording = 0;
    return failed ? -1 : 0;
}

void sxgl_list_destroy(struct sxgl_list_state* lists)
{
    size_t index;

    for (index = 0; index < lists->count; ++index) {
        sxgl_list_free(lists->entries[index].list);
    }
    free(lists->entries);
    sxgl_list_free(lists->building);
    memset(lists, 0, sizeof(*lists));
}

/* ------------------------------------------------------------------------
 * Running
 * ------------------------------------------------------------------------ */

/* An undefined name does nothing, and so does a call nested too deep. No
 * command in a list can define or delete one, so its words stay put. */
void sxgl_list_call(struct sxgl_list_state* lists, GLuint name)
{
    size_t at = sxgl_list_find(lists, name);
    const struct sxgl_list* list;
    size_t word;

    if (at >= lists->count || lists->entries[at].name != name || lists->depth >= SXGL_MAX_LIST_NESTING) {
        return;
    }
    list = lists->entries[at].list;
    if (list == 0) {
        return;
    }
    lists->depth += 1;
    for (word = 0; word < list->count; word += list->words[word].head.length) {
        sxgl_list_run_command(lists, list->words + word);
    }
    lists->depth -= 1;
}

size_t sxgl_list_name_bytes(GLenum type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_2_BYTES:
        return 2;
    case GL_3_BYTES:
        return 3;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:
    case GL_4_BYTES:
        return 4;
    default:
        return 0;
    }
}

/* The offset a name adds to the base: signed types wrap, as unsigned sums do. */
static GLuint sxgl_list_offset(GLenum type, const unsigned char* name)
{
    GLshort half;
    GLushort unsigned_half;
    GLuint full;
    GLfloat real;

    switch (type) {
    case GL_BYTE:
        return (GLuint)(GLint)(GLbyte)name[0];
    case GL_UNSIGNED_BYTE:
        return name[0];
    case GL_SHORT:
        memcpy(&half, name, sizeof(half));
        return (GLuint)(GLint)half;
    case GL_UNSIGNED_SHORT:
        memcpy(&unsigned_half, name, sizeof(unsigned_half));
        return unsigned_half;
    case GL_FLOAT:
        memcpy(&real, name, sizeof(real));
        /* Out of range, NaN included, has no defined name. */
        return real > -9.2e18f && real < 9.2e18f ? (GLuint)(int64_t)real : 0u;
    case GL_2_BYTES:
        return ((GLuint)name[0] << 8) | name[1];
    case GL_3_BYTES:
        return ((GLuint)name[0] << 16) | ((GLuint)name[1] << 8) | name[2];
    case GL_4_BYTES:
        return ((GLuint)name[0] << 24) | ((GLuint)name[1] << 16) | ((GLuint)name[2] << 8) | name[3];
    default:
        memcpy(&full, name, sizeof(full));
        return full;
    }
}

void sxgl_list_call_many(struct sxgl_list_state* lists, GLsizei count, GLenum type, const void* names)
{
    const unsigned char* name = names;
    size_t bytes = sxgl_list_name_bytes(type);
    /* A list that calls glListBase does not move the rest of this call. */
    GLuint base = lists->base;
    GLsizei index;

    for (index = 0; index < count; ++index) {
        sxgl_list_call(lists, base + sxgl_list_offset(type, name + (size_t)index * bytes));
    }
}
