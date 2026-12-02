#include "common.h"
#include "client.h"
#include "input.h"
#include "platform/platform.h"
#include "vid_common.h"
#include "savanxp/libc.h"
#include <dlfcn.h>
#include <sxgfx/sxgl.h>

static struct savanxp_gfx_context window;
static uint32_t *pixels;
static int width, height;
static int mouse_x, mouse_y;
static float motion_x, motion_y;
static uint32_t mouse_buttons;
static qboolean opened;
static qboolean mouse_grabbed;
static qboolean fullscreen;

/* ref_gl draws with SxGL, which the client maps from libsxgl only when that
 * renderer asks for a GL context: ref_soft never loads it. The context draws
 * into the window surface itself, and GL_SwapBuffers presents what changed. */
static struct {
    void *image;
    struct sxgl_context *(*context_create_ex)(const struct sx_bitmap *, unsigned);
    int (*context_resize)(struct sxgl_context *, const struct sx_bitmap *);
    void (*context_destroy)(struct sxgl_context *);
    int (*context_backend)(const struct sxgl_context *);
    void (*make_current)(struct sxgl_context *);
    void (*swap_buffers)(struct sxgl_context *, struct sx_rect *);
    void (*set_debug_sink)(struct sxgl_context *, sxgl_debug_sink, void *);
    sxgl_proc (*get_proc_address)(const char *);
} sxgl;
static struct sxgl_context *gl;
static struct sx_bitmap surface;
/* The window shows its surface only after one whole present, and a resize
 * leaves nothing on screen to update: both present the whole surface. */
static qboolean present_whole;
static qboolean presented;

static qboolean load_sxgl(void)
{
    sxgl.image = dlopen("libsxgl.so.0.4", RTLD_NOW);
    if (!sxgl.image) {
        Con_Printf(S_ERROR "%s: %s\n", __func__, dlerror());
        return false;
    }
    *(void **)&sxgl.context_create_ex = dlsym(sxgl.image, "sxgl_context_create_ex");
    *(void **)&sxgl.context_resize = dlsym(sxgl.image, "sxgl_context_resize");
    *(void **)&sxgl.context_destroy = dlsym(sxgl.image, "sxgl_context_destroy");
    *(void **)&sxgl.context_backend = dlsym(sxgl.image, "sxgl_context_backend");
    *(void **)&sxgl.make_current = dlsym(sxgl.image, "sxgl_make_current");
    *(void **)&sxgl.swap_buffers = dlsym(sxgl.image, "sxgl_swap_buffers");
    *(void **)&sxgl.set_debug_sink = dlsym(sxgl.image, "sxgl_set_debug_sink");
    *(void **)&sxgl.get_proc_address = dlsym(sxgl.image, "sxgl_get_proc_address");
    if (sxgl.context_create_ex && sxgl.context_resize && sxgl.context_destroy &&
        sxgl.context_backend && sxgl.make_current && sxgl.swap_buffers &&
        sxgl.set_debug_sink && sxgl.get_proc_address)
        return true;
    Con_Printf(S_ERROR "%s: libsxgl.so.0.4 lacks the context calls\n", __func__);
    dlclose(sxgl.image);
    memset(&sxgl, 0, sizeof(sxgl));
    return false;
}

static void gl_debug(const char *message, void *user)
{
    (void)user;
    Con_Reportf("SxGL: %s\n", message);
}

static void wrap_surface(void)
{
    sx_bitmap_wrap(&surface, window.pixels, &window.info, SX_PIXEL_FORMAT_BGRX8888);
}

/* -sxglsoft keeps the context off the GPU, so a frame can be compared with
 * ref_soft independently of the host's driver. */
static qboolean create_gl_context(void)
{
    unsigned flags = Sys_CheckParm("-sxglsoft") ? SXGL_CONTEXT_SOFTWARE : 0;

    wrap_surface();
    gl = sxgl.context_create_ex(&surface, flags);
    if (!gl) {
        Con_Printf(S_ERROR "%s: sxgl_context_create_ex failed\n", __func__);
        return false;
    }
    sxgl.make_current(gl);
    sxgl.set_debug_sink(gl, gl_debug, NULL);
    glw_state.context = gl;
    present_whole = true;
    return true;
}

static void open_window(void)
{
    if (gfx_open(&window) < 0)
        return;
    if (gfx_acquire(&window) < 0) {
        gfx_close(&window);
        return;
    }
    opened = true;
    gfx_handle_close(1);
    gfx_set_title(&window, "Xash3D");
}

qboolean R_Init_Video(ref_graphic_apis_t type)
{
    if (type == REF_SOFTWARE) {
        glw_state.software = true;
        open_window();
        return opened && VID_SetMode();
    }
    if (type != REF_GL)
        return false;

    glw_state.software = false;
    refState.desktopBitsPixel = 32;
    ref.dllFuncs.GL_SetupAttributes(glw_state.safe);
    if (!load_sxgl())
        return false;
    open_window();
    if (!opened || !VID_SetMode() || !create_gl_context())
        return false;
    ref.dllFuncs.GL_InitExtensions();
    host.renderinfo_changed = false;
    return true;
}

void R_Free_Video(void)
{
    free(pixels);
    pixels = NULL;
    width = height = 0;
    if (gl) {
        sxgl.make_current(NULL);
        sxgl.context_destroy(gl);
        gl = NULL;
        glw_state.context = NULL;
    }
    if (sxgl.image) {
        ref.dllFuncs.GL_ClearExtensions();
        dlclose(sxgl.image);
        memset(&sxgl, 0, sizeof(sxgl));
    }
    if (opened) {
        Platform_SetMouseGrab(false);
        gfx_release(&window);
        gfx_close(&window);
        opened = false;
        fullscreen = false;
    }
}

static void apply_mode(void)
{
    int w = window.info.width;
    int h = window.info.height;
    VID_SetDisplayTransform(&w, &h);
    R_SaveVideoMode(window.info.width, window.info.height, w, h, false);
    if (gl) {
        wrap_surface();
        if (sxgl.context_resize(gl, &surface) != 0)
            Con_Printf(S_ERROR "%s: sxgl_context_resize failed\n", __func__);
        present_whole = true;
    }
}

qboolean VID_SetMode(void)
{
    return R_ChangeDisplaySettings(window_width.value, window_height.value, vid_fullscreen.value) == rserr_ok;
}

rserr_t R_ChangeDisplaySettings(int w, int h, window_mode_t mode)
{
    if (!opened)
        return rserr_invalid_context;

    if (w < VID_MIN_WIDTH || h < VID_MIN_HEIGHT) {
        w = 640;
        h = 480;
    }
    qboolean want_fullscreen = mode != WINDOW_MODE_WINDOWED;
    if (want_fullscreen != fullscreen) {
        if (gfx_set_fullscreen(&window, want_fullscreen) < 0)
            return rserr_invalid_fullscreen;
        fullscreen = want_fullscreen;
    }
    if (!fullscreen && (w != (int)window.info.width || h != (int)window.info.height)) {
        if (gfx_request_content_size(&window, w, h) < 0)
            return rserr_invalid_mode;
        gfx_wait_content_size(&window, 250);
    }
    apply_mode();
    return rserr_ok;
}

qboolean SW_CreateBuffer(int w, int h, uint *stride, uint *bpp, uint *r, uint *g, uint *b)
{
    if (!opened || w != (int)window.info.width || h != (int)window.info.height)
        return false;
    uint32_t *next = calloc(1, window.info.buffer_size);
    if (!next)
        return false;
    free(pixels);
    pixels = next;
    width = w;
    height = h;
    *stride = window.info.pitch / sizeof(*pixels);
    *bpp = sizeof(*pixels);
    *r = 0x00ff0000;
    *g = 0x0000ff00;
    *b = 0x000000ff;
    return true;
}

void *SW_LockBuffer(void) { return pixels; }
void SW_UnlockBuffer(void)
{
    if (opened && pixels && width == (int)window.info.width && height == (int)window.info.height)
        gfx_present(&window, pixels);
}

int R_MaxVideoModes(void) { return 0; }
vidmode_t *R_GetVideoMode(int mode) { return NULL; }
void *GL_GetProcAddress(const char *name)
{
    return sxgl.get_proc_address ? (void *)sxgl.get_proc_address(name) : NULL;
}

/* SxGL has one visual, so a request changes nothing. */
int GL_SetAttribute(int attr, int value) { return 0; }

/* The visual SxGL reports through glGetIntegerv: 8-bit RGB without
 * destination alpha, 24-bit depth, 8-bit stencil, OpenGL 1.1. */
int GL_GetAttribute(int attr, int *value)
{
    switch (attr) {
    case REF_GL_RED_SIZE:
    case REF_GL_GREEN_SIZE:
    case REF_GL_BLUE_SIZE:
    case REF_GL_STENCIL_SIZE: *value = 8; return 0;
    case REF_GL_DEPTH_SIZE: *value = 24; return 0;
    case REF_GL_DOUBLEBUFFER:
    case REF_GL_CONTEXT_MAJOR_VERSION:
    case REF_GL_CONTEXT_MINOR_VERSION: *value = 1; return 0;
    default: *value = 0; return 0;
    }
}

void GL_SwapBuffers(void)
{
    struct sx_rect damage;

    if (!gl || !opened)
        return;
    sxgl.swap_buffers(gl, &damage);
    if (present_whole) {
        if (gfx_present(&window, window.pixels) >= 0) {
            if (!presented)
                Con_Printf("Video: presented the first SxGL frame, %u x %u\n",
                    window.info.width, window.info.height);
            presented = true;
            present_whole = false;
        }
    } else if (damage.width > 0 && damage.height > 0)
        gfx_present_region(&window, window.pixels, damage.x, damage.y, damage.width, damage.height);
}

/* The window system has no vertical sync to ask for. */
void GL_UpdateSwapInterval(void) { ClearBits(gl_vsync.flags, FCVAR_CHANGED); }
void Platform_Minimize_f(void) {}
ref_window_type_t R_GetWindowHandle(void **handle, ref_window_type_t type)
{
    if (handle)
        *handle = NULL;
    return REF_WINDOW_TYPE_NULL;
}

static int keycode(const struct savanxp_input_event *event)
{
    if (event->key >= SAVANXP_KEY_F1 && event->key <= SAVANXP_KEY_F12)
        return K_F1 + event->key - SAVANXP_KEY_F1;
    switch (event->key) {
    case SAVANXP_KEY_BACKSPACE: return K_BACKSPACE;
    case SAVANXP_KEY_TAB: return K_TAB;
    case SAVANXP_KEY_ENTER: return K_ENTER;
    case SAVANXP_KEY_ESC: return K_ESCAPE;
    case SAVANXP_KEY_UP: return K_UPARROW;
    case SAVANXP_KEY_DOWN: return K_DOWNARROW;
    case SAVANXP_KEY_LEFT: return K_LEFTARROW;
    case SAVANXP_KEY_RIGHT: return K_RIGHTARROW;
    case SAVANXP_KEY_SHIFT: return K_SHIFT;
    case SAVANXP_KEY_CTRL: return K_CTRL;
    case SAVANXP_KEY_ALT: return K_ALT;
    case SAVANXP_KEY_HOME: return K_HOME;
    case SAVANXP_KEY_END: return K_END;
    case SAVANXP_KEY_PAGE_UP: return K_PGUP;
    case SAVANXP_KEY_PAGE_DOWN: return K_PGDN;
    case SAVANXP_KEY_INSERT: return K_INS;
    case SAVANXP_KEY_DELETE: return K_DEL;
    default:
        if (event->key >= 32 && event->key < 127)
            return Q_tolower(event->key);
        return 0;
    }
}

static void pointer_buttons(uint32_t buttons, int32_t wheel)
{
    for (int i = 0; i < 3; ++i) {
        uint32_t bit = 1u << i;
        if ((mouse_buttons ^ buttons) & bit)
            IN_MouseEvent(i, (buttons & bit) != 0);
    }
    mouse_buttons = buttons;
    int key = wheel > 0 ? K_MWHEELUP : K_MWHEELDOWN;
    for (; wheel != 0; wheel += wheel > 0 ? -1 : 1) {
        Key_Event(key, true);
        Key_Event(key, false);
    }
}

void Platform_RunEvents(void)
{
    if (!opened)
        return;
    if (gfx_should_close(&window))
        Sys_Quit("Window closed");

    struct savanxp_input_event key;
    while (gfx_poll_event(&window, &key) > 0) {
        if (key.type == SAVANXP_INPUT_EVENT_RESIZED) {
            if (gfx_apply_resize_event(&window, &key) >= 0)
                apply_mode();
            continue;
        }
        int code = keycode(&key);
        qboolean down = key.type == SAVANXP_INPUT_EVENT_KEY_DOWN;
        if (code)
            Key_Event(code, down);
        if (down && host.textmode && key.ascii >= 32 && key.ascii != 127 && code != '\x60')
            CL_CharEvent(key.ascii);
    }

    struct savanxp_gui_pointer_event pointer;
    while (gfx_poll_window_pointer(&window, &pointer) > 0) {
        mouse_x = pointer.x;
        mouse_y = pointer.y;
        if (!mouse_grabbed)
            pointer_buttons(pointer.buttons, pointer.wheel);
    }
    struct savanxp_gui_pointer_motion motion;
    while (gfx_poll_window_motion(&window, &motion) > 0) {
        if (mouse_grabbed) {
            motion_x += motion.dx;
            motion_y += motion.dy;
            pointer_buttons(motion.buttons, motion.wheel);
        }
    }
}

void Platform_MouseMove(float *x, float *y)
{
    *x = motion_x;
    *y = motion_y;
    motion_x = motion_y = 0;
}
void Platform_GetMousePos(int *x, int *y)
{
    if (x) *x = mouse_x;
    if (y) *y = mouse_y;
}
void Platform_SetMousePos(int x, int y) {}
void Platform_SetCursorType(VGUI_DefaultCursor type)
{
    if (!opened || type == dc_none)
        return;

    uint32_t shape = SAVANXP_CURSOR_ARROW;
    switch (type) {
    case dc_ibeam: shape = SAVANXP_CURSOR_TEXT; break;
    case dc_hourglass: shape = SAVANXP_CURSOR_WAIT; break;
    case dc_sizenwse: shape = SAVANXP_CURSOR_RESIZE_NWSE; break;
    case dc_sizenesw: shape = SAVANXP_CURSOR_RESIZE_NESW; break;
    case dc_sizewe: shape = SAVANXP_CURSOR_RESIZE_H; break;
    case dc_sizens: shape = SAVANXP_CURSOR_RESIZE_V; break;
    case dc_sizeall: shape = SAVANXP_CURSOR_MOVE; break;
    case dc_no: shape = SAVANXP_CURSOR_UNAVAILABLE; break;
    case dc_hand: shape = SAVANXP_CURSOR_LINK; break;
    default: break;
    }
    gfx_desktop_set_cursor_shape(&window, shape);
}
void Platform_SetMouseGrab(qboolean enable)
{
    if (opened && enable != mouse_grabbed && gfx_set_pointer_capture(&window, enable) >= 0) {
        mouse_grabbed = enable;
        motion_x = motion_y = 0;
    }
}
qboolean Platform_GetMouseGrab(void) { return mouse_grabbed; }

platform_orientation_t Platform_GetDisplayOrientation(void)
{
    return ORIENTATION_LANDSCAPE;
}
void VID_Info_f(void)
{
    if (gl)
        Con_Printf("SavanXP SxGL %s surface: %u x %u\n",
            sxgl.context_backend(gl) == SXGL_BACKEND_GPU ? "GPU" : "software",
            window.info.width, window.info.height);
    else
        Con_Printf("SavanXP software surface: %d x %d\n", width, height);
}
