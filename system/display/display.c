/*
 * Display Properties.
 *
 * The desktop's look, in the shape of the period's Display control panel: a
 * Desktop tab that picks the wallpaper, its position and the colour behind it,
 * an Appearance tab with the interface's fonts and the visual effects, and a
 * Settings tab with the screen's resolution and colour quality. Every tab
 * shows the result before anything is applied.
 *
 * This program never draws the real background. It writes the configuration
 * (write_wallpaper) and the desktop, which re-reads it, repaints on its own.
 * The resolution it asks windowd for (sxnwm_set_display_mode), and saves only
 * once the user keeps it. The fonts it saves in appearance.cfg and announces
 * through windowd (sxnwm_settings_changed), and every window takes them. How
 * the pieces fit is in
 * docs/desktop/DISPLAY_PROPERTIES.md.
 *
 * A SUN program (docs/userland/SUN.md). The format of desktop.cfg, the image
 * decoding and the painting are shared with the POSIX desktop
 * (sxgfx/wallpaper.h); the files and the memory are this program's own.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "sxfont/font.h"
#include "sxfont/ui.h"
#include "sxgfx/gfx2d.h"
#include "sxgfx/pixels.h"
#include "sxgfx/sxchrome.h"
#include "sxgfx/sxgui.h"
#include "sxgfx/wallpaper.h"
#include "sxn/sxn.h"
#include "sxn/sxneffects.h"
#include "sxn/sxnfiledlg.h"
#include "sxn/sxngui.h"
#include "sxn/sxnprofile.h"

#include "display.sunres.h"

static struct sxngui_app g_app;

/* ---- the user's files ------------------------------------------------------
 *
 * desktop.cfg and display.cfg in the person's profile, found as the desktop
 * finds them: sxn_settings_path here, savanxp_settings_path there. */

/* The saved resolution, one line, "mode=<width>x<height>": the format the
 * desktop reads when it starts (display_settings_read_mode). */
#define DISPLAY_MODE_NAME "display.cfg"

/* Reads a whole small file into `text`, NUL-terminated. 0, or -1. */
static int read_small_file(const char *path, char *text, size_t capacity)
{
    long handle = sxn_open_file(path, SXN_FILE_READ);
    size_t total = 0;

    if (handle < 0)
    {
        return -1;
    }
    while (total + 1 < capacity)
    {
        long result = sxn_read(handle, text + total, (unsigned long)(capacity - 1 - total));

        if (result <= 0)
        {
            break;
        }
        total += (size_t)result;
    }
    (void)sxn_close(handle);
    text[total] = '\0';
    return 0;
}

/* Saves a whole small setting in the person's profile. 0, or the negative
 * status. */
static long write_setting(const char *name, const char *text, size_t length)
{
    char path[DESKTOP_WALLPAPER_PATH_MAX];
    long result = sxn_settings_path(name, 1, path, sizeof(path));

    return result < 0 ? result : sxn_write_file(path, text, (unsigned long)length);
}

/* The configuration the desktop shows; the defaults when there is none. */
static void read_wallpaper_config(struct desktop_wallpaper_config *config)
{
    char path[DESKTOP_WALLPAPER_PATH_MAX];
    char text[DESKTOP_WALLPAPER_CONFIG_BYTES];

    if (sxn_settings_path(DESKTOP_WALLPAPER_CONFIG_NAME, 0, path, sizeof(path)) == 0 &&
        read_small_file(path, text, sizeof(text)) == 0)
    {
        desktop_wallpaper_parse_config(config, text);
        return;
    }
    desktop_wallpaper_default_config(config);
}

/* ---- images ----------------------------------------------------------------
 *
 * The previews' images, decoded as the desktop decodes them: the file read
 * into a section that is dropped once decoded, the pixels in a section of
 * their own, off the heap. */

static void *map_section(uint64_t bytes, long *section)
{
    long view;

    *section = sxn_section_create(bytes, SXN_SECTION_READ | SXN_SECTION_WRITE);
    if (*section <= 0)
    {
        *section = 0;
        return 0;
    }
    view = sxn_map_view(*section, SXN_SECTION_READ | SXN_SECTION_WRITE);
    if (view <= 0)
    {
        (void)sxn_close(*section);
        *section = 0;
        return 0;
    }
    return (void *)(uintptr_t)view;
}

static void unmap_section(void *view, long section)
{
    if (view != 0)
    {
        (void)sxn_unmap_view((uint64_t)(uintptr_t)view);
    }
    if (section > 0)
    {
        (void)sxn_close(section);
    }
}

static void display_image_unload(struct desktop_wallpaper_image *image)
{
    if (image == 0)
    {
        return;
    }
    unmap_section(image->pixels, image->section);
    memset(image, 0, sizeof(*image));
}

/* 0 with the image decoded, or -1 with it empty. Whatever it held before is
 * released. */
static int display_image_load(struct desktop_wallpaper_image *image, const char *path)
{
    struct sxn_file_info info;
    unsigned char *data = 0;
    long data_section = 0;
    long handle;
    size_t done = 0;
    int width = 0;
    int height = 0;
    int loaded = 0;

    if (image == 0)
    {
        return -1;
    }
    display_image_unload(image);
    if (path == 0 || path[0] != '/' || sxn_query_path(path, &info) < 0 || info.type != SXN_FILE_TYPE_FILE ||
        info.size == 0 || info.size > DESKTOP_WALLPAPER_MAX_FILE_BYTES)
    {
        return -1;
    }
    handle = sxn_open_file(path, SXN_FILE_READ);
    if (handle < 0)
    {
        return -1;
    }
    data = (unsigned char *)map_section(info.size, &data_section);
    while (data != 0 && done < info.size)
    {
        long result = sxn_read(handle, data + done, (unsigned long)(info.size - done));

        if (result <= 0)
        {
            break;
        }
        done += (size_t)result;
    }
    (void)sxn_close(handle);
    if (data != 0 && done == info.size &&
        desktop_wallpaper_image_plan(data, (size_t)info.size, &width, &height) == 0)
    {
        size_t count = (size_t)width * (size_t)height;

        image->pixels = (uint32_t *)map_section((uint64_t)count * sizeof(uint32_t), &image->section);
        loaded = image->pixels != 0 &&
                 desktop_wallpaper_image_decode(data, (size_t)info.size, image->pixels, count) == 0;
    }
    unmap_section(data, data_section);
    if (!loaded)
    {
        display_image_unload(image);
        return -1;
    }
    image->width = width;
    image->height = height;
    return 0;
}

/* ---- layout ---------------------------------------------------------------
 *
 * A fixed layout, as a property sheet has. Everything on a page is placed
 * from the page's rect (sxgui_tabs_page), so the numbers here are the sheet's
 * outer size and the spacing inside it. */
#define DISPLAY_MARGIN SXGUI_DIALOG_MARGIN
#define DISPLAY_SHEET_WIDTH 380
#define DISPLAY_PAGE_HEIGHT 356
#define DISPLAY_PAGE_PAD 10

/* The monitor drawn at the top of both pages. Its screen keeps the real
 * screen's proportions, so the preview is what the desktop will look like. */
#define DISPLAY_PREVIEW_WIDTH 152
#define DISPLAY_BEZEL 10
#define DISPLAY_STAND_HEIGHT 22
#define DISPLAY_MONITOR_TOP 12
#define DISPLAY_CONTROLS_GAP 8

#define DISPLAY_LIST_WIDTH 228
#define DISPLAY_LIST_HEIGHT 132
#define DISPLAY_ROW 18
#define DISPLAY_GROUP_HEIGHT 86

/* An image no larger than this on both sides is a pattern: picking it from
 * the list tiles it, as picking a large one stretches it. */
#define DISPLAY_TILE_THRESHOLD 256

#define DISPLAY_TAB_DESKTOP 0
#define DISPLAY_TAB_APPEARANCE 1
#define DISPLAY_TAB_SETTINGS 2

/* The period's order: Appearance between Desktop and Settings. */
static const char *const k_tab_labels[] = {"Desktop", "Appearance", "Settings"};
#define DISPLAY_TAB_COUNT ((int)(sizeof(k_tab_labels) / sizeof(k_tab_labels[0])))

enum display_widget
{
    W_TABS = 0,
    /* Desktop */
    W_BACKGROUND_LABEL,
    W_BACKGROUND_LIST,
    W_BROWSE,
    W_POSITION_LABEL,
    W_POSITION,
    W_COLOR_LABEL,
    W_COLOR,
    /* Appearance */
    W_ITEM_LABEL,
    W_ITEM,
    W_FONT_LABEL,
    W_FONT,
    W_SIZE_LABEL,
    W_SIZE,
    W_EFFECTS,
    /* Settings */
    W_DISPLAY_LABEL,
    W_DISPLAY_NAME,
    W_RESOLUTION_GROUP,
    W_LESS,
    W_RESOLUTION,
    W_MORE,
    W_RESOLUTION_TEXT,
    W_QUALITY_GROUP,
    W_QUALITY,
    W_RESOLUTION_NOTE,
    /* Under the sheet */
    W_OK,
    W_CANCEL,
    W_APPLY,
    W_COUNT
};

static struct sxgui_widget g_widgets[W_COUNT];

#define DISPLAY_FIRST_DESKTOP_WIDGET W_BACKGROUND_LABEL
#define DISPLAY_LAST_DESKTOP_WIDGET W_COLOR
#define DISPLAY_FIRST_APPEARANCE_WIDGET W_ITEM_LABEL
#define DISPLAY_LAST_APPEARANCE_WIDGET W_EFFECTS
#define DISPLAY_FIRST_SETTINGS_WIDGET W_DISPLAY_LABEL
#define DISPLAY_LAST_SETTINGS_WIDGET W_RESOLUTION_NOTE

/* ---- state ---------------------------------------------------------------- */

/* What the desktop shows now, and what the dialog would apply. Apply is
 * enabled while they differ. */
static uint32_t g_effects_saved = SXN_EFFECTS_ALL;
static uint32_t g_effects_pending = SXN_EFFECTS_ALL;
static int g_effects_unsaved;
static int g_effects_available;
static struct sxgui_widget g_effect_widgets[6];
static struct sxgui_dialog g_effect_dialog;

static struct desktop_wallpaper_config g_saved;
static struct desktop_wallpaper_config g_pending;
/* The pending wallpaper, decoded for the previews. */
static struct desktop_wallpaper_image g_preview;

static int g_screen_width = 1280;
static int g_screen_height = 800;
/* The preview's size, fixed at start-up from the screen's proportions: the
 * controls under it are placed once, so it does not follow a new mode. */
static int g_preview_width = DISPLAY_PREVIEW_WIDTH;
static int g_preview_height = 0;

/* ---- the background list -------------------------------------------------
 *
 * "(None)" first, then every BMP, PNG and JPEG in /system/wallpapers, then
 * whatever the user picked with Browse. The list shows names; the paths are
 * kept beside them. */
#define DISPLAY_MAX_BACKGROUNDS 64
#define DISPLAY_NAME_CAPACITY 64

struct background_entry
{
    char name[DISPLAY_NAME_CAPACITY];
    char path[DESKTOP_WALLPAPER_PATH_MAX];
};

static struct background_entry g_backgrounds[DISPLAY_MAX_BACKGROUNDS];
static const char *g_background_names[DISPLAY_MAX_BACKGROUNDS];
static int g_background_count = 0;

static char lower_char(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static int compare_names(const char *left, const char *right)
{
    while (*left != '\0' && lower_char(*left) == lower_char(*right))
    {
        ++left;
        ++right;
    }
    return (int)(unsigned char)lower_char(*left) - (int)(unsigned char)lower_char(*right);
}

/* The extensions listed from /system/wallpapers. What decides whether the desktop
 * can draw a file is its contents (desktop_wallpaper_image_load); the
 * extension only keeps other files out of the list. */
static int has_image_extension(const char *name)
{
    size_t length = strlen(name);

    return length > 4 && (compare_names(name + length - 4, ".bmp") == 0 ||
                          compare_names(name + length - 4, ".png") == 0 ||
                          compare_names(name + length - 4, ".jpg") == 0 ||
                          compare_names(name + length - 4, ".gif") == 0 ||
                          (length > 5 && compare_names(name + length - 5, ".jpeg") == 0));
}

/* The name a path shows in the list: its file name without the extension. */
static void name_from_path(const char *path, char *name, size_t capacity)
{
    const char *start = strrchr(path, '/');
    size_t length;

    start = start != 0 ? start + 1 : path;
    length = strlen(start);
    if (has_image_extension(start))
    {
        length = (size_t)(strrchr(start, '.') - start);
    }
    if (length >= capacity)
    {
        length = capacity - 1;
    }
    memcpy(name, start, length);
    name[length] = '\0';
}

static void copy_text(char *destination, size_t capacity, const char *source)
{
    size_t length = strlen(source);

    if (length >= capacity)
    {
        length = capacity - 1;
    }
    memcpy(destination, source, length);
    destination[length] = '\0';
}

static int find_background(const char *path)
{
    int index;

    for (index = 0; index < g_background_count; ++index)
    {
        if (strcmp(g_backgrounds[index].path, path) == 0)
        {
            return index;
        }
    }
    return -1;
}

/* Adds a path to the list if it is not there. Returns its row, or -1 when
 * the list is full. */
static int add_background(const char *path)
{
    struct background_entry *entry;
    int existing = find_background(path);

    if (existing >= 0)
    {
        return existing;
    }
    if (g_background_count >= DISPLAY_MAX_BACKGROUNDS)
    {
        return -1;
    }
    entry = &g_backgrounds[g_background_count];
    copy_text(entry->path, sizeof(entry->path), path);
    if (path[0] == '\0')
    {
        copy_text(entry->name, sizeof(entry->name), "(None)");
    }
    else
    {
        name_from_path(path, entry->name, sizeof(entry->name));
    }
    g_background_names[g_background_count] = entry->name;
    return g_background_count++;
}

static void scan_backgrounds(void)
{
    struct sxn_directory_entry item;
    long directory;
    int first;
    int index;

    g_background_count = 0;
    (void)add_background("");
    first = g_background_count;

    directory = sxn_open_directory(DESKTOP_WALLPAPER_DIRECTORY);
    if (directory >= 0)
    {
        while (sxn_read_directory(directory, &item) > 0)
        {
            char path[DESKTOP_WALLPAPER_PATH_MAX];

            if (item.info.type == SXN_FILE_TYPE_DIRECTORY || !has_image_extension(item.name))
            {
                continue;
            }
            if (snprintf(path, sizeof(path), "%s/%s", DESKTOP_WALLPAPER_DIRECTORY, item.name) >= (int)sizeof(path))
            {
                continue;
            }
            (void)add_background(path);
        }
        (void)sxn_close(directory);
    }

    /* Insertion sort by name; a few dozen entries at most. */
    for (index = first + 1; index < g_background_count; ++index)
    {
        struct background_entry moving = g_backgrounds[index];
        int slot = index;

        while (slot > first && compare_names(g_backgrounds[slot - 1].name, moving.name) > 0)
        {
            g_backgrounds[slot] = g_backgrounds[slot - 1];
            --slot;
        }
        g_backgrounds[slot] = moving;
    }
    for (index = 0; index < g_background_count; ++index)
    {
        g_background_names[index] = g_backgrounds[index].name;
    }
}

static void refresh_list_widget(void)
{
    struct sxgui_widget *list = &g_widgets[W_BACKGROUND_LIST];

    list->items = g_background_names;
    list->item_count = g_background_count;
}

/* ---- colours -------------------------------------------------------------- */

struct named_color
{
    const char *name;
    uint32_t rgb;
};

/* The classic 16, plus the system's own teal and the period's desktop blue. */
static const struct named_color k_colors[] = {
    {"Teal", 0x008080u},
    {"Desktop Blue", 0x3a6ea5u},
    {"Black", 0x000000u},
    {"White", 0xffffffu},
    {"Gray", 0x808080u},
    {"Silver", 0xc0c0c0u},
    {"Maroon", 0x800000u},
    {"Red", 0xff0000u},
    {"Olive", 0x808000u},
    {"Yellow", 0xffff00u},
    {"Green", 0x008000u},
    {"Lime", 0x00ff00u},
    {"Aqua", 0x00ffffu},
    {"Navy", 0x000080u},
    {"Blue", 0x0000ffu},
    {"Purple", 0x800080u},
    {"Fuchsia", 0xff00ffu},
};
#define DISPLAY_NAMED_COLORS ((int)(sizeof(k_colors) / sizeof(k_colors[0])))
/* The last row of the colour list opens the dialog for any other colour. */
#define DISPLAY_COLOR_OTHER DISPLAY_NAMED_COLORS

static const char *g_color_names[DISPLAY_NAMED_COLORS + 1];

static int color_index(uint32_t rgb)
{
    int index;

    for (index = 0; index < DISPLAY_NAMED_COLORS; ++index)
    {
        if (k_colors[index].rgb == rgb)
        {
            return index;
        }
    }
    return DISPLAY_COLOR_OTHER;
}

static uint32_t painter_color(uint32_t rgb)
{
    return gfx_rgb((uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb);
}

/* ---- resolution ----------------------------------------------------------
 *
 * The slider's stops are the usual modes the adapter and the session can take,
 * plus the current mode when it is not one of them. The adapter says what it
 * takes (GPU_IOC_GET_CONNECTOR_PROPERTIES, a query any program may make); the
 * session never goes past SAVANXP_DISPLAY_SESSION_MAX_*, what its full-screen
 * memory was allocated for, unless it booted in a larger mode. */
struct display_mode
{
    uint32_t width;
    uint32_t height;
};

static const struct display_mode k_usual_modes[] = {
    {640, 480},
    {800, 600},
    {1024, 768},
    {1152, 864},
    {1280, 720},
    {1280, 800},
    {1280, 1024},
    {1440, 900},
    {1600, 900},
    {1600, 1200},
    {1920, 1080},
    {1920, 1200},
};
#define DISPLAY_USUAL_MODES ((int)(sizeof(k_usual_modes) / sizeof(k_usual_modes[0])))

static struct display_mode g_modes[DISPLAY_USUAL_MODES + 1];
static int g_mode_count = 0;
static int g_current_mode = 0;  /* the mode on the screen */
static int g_pending_mode = 0;  /* the mode the slider shows */
static int g_mode_mutable = 0;  /* the adapter can change it at all */
static char g_resolution_text[48];
static char g_adapter_text[64];

/* Sorted by size, so the slider goes from less to more. */
static void add_mode(uint32_t width, uint32_t height)
{
    unsigned long area = (unsigned long)width * height;
    int slot = g_mode_count;
    int index;

    for (index = 0; index < g_mode_count; ++index)
    {
        if (g_modes[index].width == width && g_modes[index].height == height)
        {
            return;
        }
    }
    if (g_mode_count >= (int)(sizeof(g_modes) / sizeof(g_modes[0])))
    {
        return;
    }
    while (slot > 0)
    {
        const struct display_mode *before = &g_modes[slot - 1];
        unsigned long before_area = (unsigned long)before->width * before->height;

        if (before_area < area || (before_area == area && before->width < width))
        {
            break;
        }
        g_modes[slot] = g_modes[slot - 1];
        --slot;
    }
    g_modes[slot].width = width;
    g_modes[slot].height = height;
    ++g_mode_count;
}

static int find_mode(uint32_t width, uint32_t height)
{
    int index;

    for (index = 0; index < g_mode_count; ++index)
    {
        if (g_modes[index].width == width && g_modes[index].height == height)
        {
            return index;
        }
    }
    return 0;
}

static void build_modes(void)
{
    struct savanxp_gpu_connector_properties properties;
    struct savanxp_gpu_info info;
    const char *adapter = "the display adapter";
    long device = sxn_open_device("gpu0", SXN_DEVICE_READ);
    int have_properties = 0;
    int index;

    memset(&properties, 0, sizeof(properties));
    memset(&info, 0, sizeof(info));
    if (device >= 0)
    {
        if (sxn_device_control(device, GPU_IOC_GET_INFO, (unsigned long)&info) == 0 &&
            info.width != 0 && info.height != 0)
        {
            g_screen_width = (int)info.width;
            g_screen_height = (int)info.height;
        }
        have_properties =
            sxn_device_control(device, GPU_IOC_GET_CONNECTOR_PROPERTIES, (unsigned long)&properties) == 0;
        (void)sxn_close(device);
    }
    if (info.backend == SAVANXP_GPU_BACKEND_VIRTIO)
    {
        adapter = "VirtIO GPU";
    }
    else if (info.backend == SAVANXP_GPU_BACKEND_FRAMEBUFFER)
    {
        adapter = "the boot framebuffer";
    }
    snprintf(g_adapter_text, sizeof(g_adapter_text), "Default Monitor on %s", adapter);

    g_mode_mutable = have_properties &&
        (properties.flags & SAVANXP_GPU_CONNECTOR_FLAG_MUTABLE_MODE_SETTING) != 0u;
    g_mode_count = 0;
    if (g_mode_mutable)
    {
        uint32_t max_width = properties.max_width < SAVANXP_DISPLAY_SESSION_MAX_WIDTH
            ? properties.max_width : SAVANXP_DISPLAY_SESSION_MAX_WIDTH;
        uint32_t max_height = properties.max_height < SAVANXP_DISPLAY_SESSION_MAX_HEIGHT
            ? properties.max_height : SAVANXP_DISPLAY_SESSION_MAX_HEIGHT;

        for (index = 0; index < DISPLAY_USUAL_MODES; ++index)
        {
            const struct display_mode *mode = &k_usual_modes[index];

            if (mode->width <= max_width && mode->height <= max_height &&
                (unsigned long)mode->width * mode->height * 4ul <= (unsigned long)properties.max_bytes)
            {
                add_mode(mode->width, mode->height);
            }
        }
    }
    add_mode((uint32_t)g_screen_width, (uint32_t)g_screen_height);
    g_current_mode = find_mode((uint32_t)g_screen_width, (uint32_t)g_screen_height);
    g_pending_mode = g_current_mode;
}

/* The text under the slider, centred in its group. */
static void update_resolution_text(void)
{
    struct sxgui_widget *label = &g_widgets[W_RESOLUTION_TEXT];
    const struct sxgui_widget *group = &g_widgets[W_RESOLUTION_GROUP];
    int width;

    snprintf(g_resolution_text, sizeof(g_resolution_text), "%u by %u pixels",
        (unsigned int)g_modes[g_pending_mode].width, (unsigned int)g_modes[g_pending_mode].height);
    width = gfx_text_width(g_resolution_text) + 2;
    label->rect.x = group->rect.x + (group->rect.width - width) / 2;
    label->rect.width = width;
}

static const char *const k_quality_names[] = {"Highest (32 bit)"};

/* ---- the interface's fonts ------------------------------------------------
 *
 * appearance.cfg (sxfont/ui.h): a face and a size for the window text and
 * for title bars, and whether fonts are smoothed (on Effects). The faces
 * offered are the
 * TrueType files in /system/fonts, named as their files name themselves. */

#define DISPLAY_FONT_DIRECTORY "/system/fonts"
#define DISPLAY_MAX_FONTS 32
#define DISPLAY_FONT_NAME_MAX (SX_FONT_NAME_MAX * 2)

static const char *const k_item_names[SXFONT_UI_ITEMS] = {"Menus and window text", "Title bars"};

struct font_entry
{
    char path[SXFONT_UI_PATH_MAX];
    char name[DISPLAY_FONT_NAME_MAX];
};

static struct font_entry g_fonts[DISPLAY_MAX_FONTS];
static const char *g_font_names[DISPLAY_MAX_FONTS];
static int g_font_count = 0;
static int g_fonts_scanned = 0;

/* "10" .. "20": the sizes the item on show may take. */
static char g_size_text[SXFONT_UI_CAPTION_MAX_SIZE + 1][4];
static const char *g_size_names[SXFONT_UI_CAPTION_MAX_SIZE + 1];

static struct sxfont_ui_config g_appearance_saved;
static struct sxfont_ui_config g_appearance_pending;
/* The pending configuration's faces, for the preview; NULL without
 * libsxfont, and then the preview draws with the faces on screen. */
static struct sxfont_ui_faces *g_appearance_faces;
static int g_appearance_faces_stale = 1;

static int find_font(const char *path)
{
    int index;

    for (index = 0; index < g_font_count; ++index)
    {
        if (strcmp(g_fonts[index].path, path) == 0)
        {
            return index;
        }
    }
    return -1;
}

/* The family, and the style unless it is the regular one. */
static void font_name(struct sx_font_engine *engine, const char *path, char *name, size_t capacity)
{
    size_t size = 0;
    void *data = sxngui_read_whole_file(path, &size);
    struct sx_font_face *face = 0;
    struct sx_font_face_info info;
    const char *base = strrchr(path, '/');

    snprintf(name, capacity, "%s", base != 0 ? base + 1 : path);
    if (data == 0)
    {
        return;
    }
    if (engine != 0 && sx_font_face_open(engine, data, size, 0, &face) == SX_FONT_OK &&
        sx_font_face_info(face, &info) == SX_FONT_OK && info.family[0] != '\0')
    {
        if (info.style[0] == '\0' || strcmp(info.style, "Regular") == 0)
        {
            snprintf(name, capacity, "%s", info.family);
        }
        else
        {
            snprintf(name, capacity, "%s %s", info.family, info.style);
        }
    }
    if (face != 0)
    {
        sx_font_face_close(face);
    }
    free(data);
}

static int add_font(struct sx_font_engine *engine, const char *path)
{
    int index = find_font(path);

    if (index >= 0)
    {
        return index;
    }
    if (g_font_count == DISPLAY_MAX_FONTS || path[0] != '/' || strlen(path) >= SXFONT_UI_PATH_MAX)
    {
        return -1;
    }
    index = g_font_count++;
    copy_text(g_fonts[index].path, sizeof(g_fonts[index].path), path);
    font_name(engine, path, g_fonts[index].name, sizeof(g_fonts[index].name));
    return index;
}

/* The files in /system/fonts, by name, and the ones the configuration names
 * from elsewhere. Read the first time the Appearance tab shows: opening a
 * dozen faces costs a moment the other tabs need not wait for. */
static void scan_fonts(void)
{
    struct sx_font_engine *engine = 0;
    long directory;
    int index;

    if (g_fonts_scanned)
    {
        return;
    }
    g_fonts_scanned = 1;
    (void)sx_font_engine_create(&engine);
    directory = sxn_open_directory(DISPLAY_FONT_DIRECTORY);
    if (directory >= 0)
    {
        struct sxn_directory_entry entry;

        while (sxn_read_directory(directory, &entry) > 0)
        {
            size_t length = strlen(entry.name);
            char path[SXFONT_UI_PATH_MAX];

            if (length > 4 && lower_char(entry.name[length - 4]) == '.' && lower_char(entry.name[length - 3]) == 't' &&
                lower_char(entry.name[length - 2]) == 't' && lower_char(entry.name[length - 1]) == 'f')
            {
                snprintf(path, sizeof(path), "%s/%s", DISPLAY_FONT_DIRECTORY, entry.name);
                (void)add_font(engine, path);
            }
        }
        (void)sxn_close(directory);
    }
    /* By name, as a font list is. */
    for (index = 1; index < g_font_count; ++index)
    {
        struct font_entry moving = g_fonts[index];
        int at = index;

        while (at > 0 && compare_names(g_fonts[at - 1].name, moving.name) > 0)
        {
            g_fonts[at] = g_fonts[at - 1];
            --at;
        }
        g_fonts[at] = moving;
    }
    for (index = 0; index < SXFONT_UI_ITEMS; ++index)
    {
        (void)add_font(engine, g_appearance_pending.items[index].path);
    }
    sx_font_engine_destroy(engine);
    for (index = 0; index < g_font_count; ++index)
    {
        g_font_names[index] = g_fonts[index].name;
    }
    g_widgets[W_FONT].items = g_font_names;
    g_widgets[W_FONT].item_count = g_font_count;
}

/* The item on show's font and size in the two lists. */
static void sync_appearance_controls(void)
{
    int item = g_widgets[W_ITEM].value;
    unsigned min_size;
    unsigned max_size;
    unsigned size;
    int count = 0;

    if (item < 0 || item >= SXFONT_UI_ITEMS)
    {
        item = 0;
    }
    min_size = sxfont_ui_min_size(item);
    max_size = sxfont_ui_max_size(item);
    for (size = min_size; size <= max_size; ++size)
    {
        snprintf(g_size_text[count], sizeof(g_size_text[count]), "%u", size);
        g_size_names[count] = g_size_text[count];
        ++count;
    }
    g_widgets[W_SIZE].items = g_size_names;
    g_widgets[W_SIZE].item_count = count;
    g_widgets[W_SIZE].value = (int)(g_appearance_pending.items[item].size - min_size);
    g_widgets[W_FONT].value = find_font(g_appearance_pending.items[item].path);
}

/* The preview's faces follow the pending configuration. */
static void refresh_appearance_faces(void)
{
    if (!g_appearance_faces_stale)
    {
        return;
    }
    g_appearance_faces_stale = 0;
    sxfont_ui_faces_close(g_appearance_faces);
    g_appearance_faces = sxfont_ui_faces_open(&g_appearance_pending, sxngui_read_whole_file);
}

static void read_appearance_config(struct sxfont_ui_config *config)
{
    char path[SXFONT_UI_PATH_MAX];

    if (sxn_settings_path(SXFONT_UI_SETTINGS_NAME, 0, path, sizeof(path)) == 0)
    {
        sxfont_ui_read_config(config, sxngui_read_whole_file, path);
        return;
    }
    sxfont_ui_default_config(config);
}

/* ---- painting ------------------------------------------------------------- */

static struct sx_rect page_rect(void)
{
    return sxgui_tabs_page(&g_widgets[W_TABS]);
}

/* Where the preview's screen goes: centred at the top of the page. */
static struct sx_rect preview_screen_rect(void)
{
    struct sx_rect page = page_rect();
    int height = g_preview_height;

    if (height <= 0)
    {
        /* Reserve the list, its label and the bottom margin before sizing
         * the monitor. Square and portrait screens must fit the same page. */
        int max_height = page.height - DISPLAY_MONITOR_TOP - DISPLAY_BEZEL * 2 -
            DISPLAY_STAND_HEIGHT - DISPLAY_CONTROLS_GAP - DISPLAY_ROW -
            DISPLAY_LIST_HEIGHT - DISPLAY_PAGE_PAD;

        height = (DISPLAY_PREVIEW_WIDTH * g_screen_height) / (g_screen_width > 0 ? g_screen_width : 1);
        if (height > max_height)
        {
            g_preview_width = (DISPLAY_PREVIEW_WIDTH * max_height) / height;
            height = max_height;
        }
        g_preview_height = height;
    }
    return sx_rect_make(
        page.x + (page.width - g_preview_width) / 2,
        page.y + DISPLAY_MONITOR_TOP + DISPLAY_BEZEL,
        g_preview_width,
        height);
}

/* The bottom of the monitor, stand included: where a page's controls start. */
static int monitor_bottom(void)
{
    struct sx_rect screen = preview_screen_rect();

    return screen.y + screen.height + DISPLAY_BEZEL + DISPLAY_STAND_HEIGHT;
}

/* A period CRT: a light bezel with rounded corners, the screen sunk into it,
 * a power light, and a neck and foot under it. */
static void paint_monitor(struct sx_painter *painter, struct sx_rect screen)
{
    const uint32_t bezel = gfx_rgb(236, 233, 216);
    const uint32_t bezel_shadow = gfx_rgb(160, 158, 146);
    const uint32_t bezel_light = gfx_rgb(255, 255, 255);
    struct sx_rect outer = sx_rect_make(
        screen.x - DISPLAY_BEZEL,
        screen.y - DISPLAY_BEZEL,
        screen.width + DISPLAY_BEZEL * 2,
        screen.height + DISPLAY_BEZEL * 2);
    int foot_y = outer.y + outer.height;
    int centre = outer.x + outer.width / 2;
    struct sx_point neck[4];

    /* Neck, then the foot over it. */
    neck[0] = (struct sx_point){centre - 22, foot_y};
    neck[1] = (struct sx_point){centre + 22, foot_y};
    neck[2] = (struct sx_point){centre + 34, foot_y + 12};
    neck[3] = (struct sx_point){centre - 34, foot_y + 12};
    sx_painter_fill_polygon(painter, neck, 4, bezel_shadow);
    sx_painter_fill_round_rect(painter, sx_rect_make(centre - 50, foot_y + 10, 100, 11), 5, bezel);
    sx_painter_draw_round_rect(painter, sx_rect_make(centre - 50, foot_y + 10, 100, 11), 5, bezel_shadow);

    sx_painter_fill_round_rect(painter, outer, 7, bezel);
    sx_painter_draw_round_rect(painter, outer, 7, bezel_shadow);
    sx_painter_hline(painter, outer.x + 7, outer.y + 1, outer.width - 14, bezel_light);
    sx_painter_vline(painter, outer.x + 1, outer.y + 7, outer.height - 14, bezel_light);

    /* Power light, bottom right of the bezel. */
    sx_painter_fill_ellipse(
        painter,
        sx_rect_make(outer.x + outer.width - 14, outer.y + outer.height - 8, 5, 5),
        gfx_rgb(64, 176, 72));

    sxgui_draw_sunken_edge(painter, sx_rect_make(
        screen.x - SXGUI_BORDER_SUNKEN,
        screen.y - SXGUI_BORDER_SUNKEN,
        screen.width + SXGUI_BORDER_SUNKEN * 2,
        screen.height + SXGUI_BORDER_SUNKEN * 2));
}

/* The taskbar, at the preview's scale: a face-coloured strip with a raised
 * edge and the Start button at its left. */
static void paint_preview_taskbar(struct sx_painter *painter, struct sx_rect screen)
{
    int height = (DESKTOP_WALLPAPER_TASKBAR_HEIGHT * screen.height) / (g_screen_height > 0 ? g_screen_height : 1);
    struct sx_rect bar;

    if (height < 4)
    {
        height = 4;
    }
    bar = sx_rect_make(screen.x, screen.y + screen.height - height, screen.width, height);
    sx_painter_fill_rect(painter, bar, SXGUI_COLOR_FACE);
    sx_painter_hline(painter, bar.x, bar.y, bar.width, SXGUI_COLOR_LIGHT);
    sx_painter_fill_rect(painter, sx_rect_make(bar.x + 2, bar.y + 1, height * 2, height - 2), SXGUI_COLOR_BEVEL);
    sx_painter_fill_rect(painter, sx_rect_make(bar.x + 2, bar.y + 1, height * 2 - 1, height - 3), SXGUI_COLOR_FACE);
    sx_painter_hline(painter, bar.x + 2, bar.y + 1, height * 2 - 1, SXGUI_COLOR_LIGHT);
}

static void paint_preview(struct sx_painter *painter, int with_taskbar)
{
    struct sx_rect screen = preview_screen_rect();

    paint_monitor(painter, screen);
    desktop_wallpaper_paint(painter, screen, g_screen_width, g_screen_height, &g_pending, &g_preview);
    if (with_taskbar && sx_painter_push_clip(painter, screen))
    {
        paint_preview_taskbar(painter, screen);
        sx_painter_pop_clip(painter);
    }
}

/* The colour combobox shows the colour itself, not its name. */
static void paint_color_swatch(struct sx_painter *painter)
{
    const struct sxgui_widget *combo = &g_widgets[W_COLOR];
    struct sx_rect swatch = sx_rect_make(
        combo->rect.x + SXGUI_BORDER_SUNKEN + 3,
        combo->rect.y + SXGUI_BORDER_SUNKEN + 3,
        combo->rect.width - SXGUI_BORDER_SUNKEN * 2 - SXGUI_SCROLLBAR_THICKNESS - 6,
        combo->rect.height - SXGUI_BORDER_SUNKEN * 2 - 6);

    sx_painter_fill_rect(painter, swatch, painter_color(g_pending.color));
    sx_painter_draw_frame(painter, swatch, SXGUI_COLOR_TEXT);
}

/* The colour quality's spectrum: what 32 bits can show, as a hue band. */
static void paint_spectrum(struct sx_painter *painter)
{
    const struct sxgui_widget *quality = &g_widgets[W_QUALITY];
    struct sx_rect band = sx_rect_make(quality->rect.x, quality->rect.y + quality->rect.height + 8, quality->rect.width, 12);
    int x;

    for (x = 0; x < band.width; ++x)
    {
        /* Six segments of the hue wheel, red to red. */
        int position = (x * 6 * 255) / (band.width > 1 ? band.width - 1 : 1);
        int segment = position / 255;
        int ramp = position % 255;
        int r = 0;
        int g = 0;
        int b = 0;

        switch (segment)
        {
        case 0: r = 255; g = ramp; break;
        case 1: r = 255 - ramp; g = 255; break;
        case 2: g = 255; b = ramp; break;
        case 3: g = 255 - ramp; b = 255; break;
        case 4: r = ramp; b = 255; break;
        default: r = 255; b = 255 - ramp; break;
        }
        sx_painter_vline(painter, band.x + x, band.y, band.height, gfx_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b));
    }
    sxgui_draw_sunken_edge(painter, sx_rect_make(band.x - 1, band.y - 1, band.width + 2, band.height + 2));
}

/* ---- the Appearance preview ----------------------------------------------- */

#define DISPLAY_APPEARANCE_PREVIEW_HEIGHT 176

static struct sx_rect appearance_preview_rect(void)
{
    struct sx_rect page = page_rect();

    return sx_rect_make(page.x + DISPLAY_PAGE_PAD, page.y + DISPLAY_PAGE_PAD,
        page.width - DISPLAY_PAGE_PAD * 2, DISPLAY_APPEARANCE_PREVIEW_HEIGHT);
}

static uint32_t mix_colour(uint32_t from, uint32_t to, int step, int steps)
{
    int r = (int)((from >> 16) & 0xffu) + ((int)((to >> 16) & 0xffu) - (int)((from >> 16) & 0xffu)) * step / steps;
    int g = (int)((from >> 8) & 0xffu) + ((int)((to >> 8) & 0xffu) - (int)((from >> 8) & 0xffu)) * step / steps;
    int b = (int)(from & 0xffu) + ((int)(to & 0xffu) - (int)(from & 0xffu)) * step / steps;

    return gfx_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

/* The caption's height for the title face on show, as a title bar keeps
 * room around its text. */
static int preview_caption_height(struct sx_painter *painter)
{
    int previous = sx_painter_set_font(painter, SX_FONT_UI_TITLE);
    int height = sx_painter_text_height(painter) + 4;

    (void)sx_painter_set_font(painter, previous);
    return height < 18 ? 18 : height;
}

/* A framed window with its caption, as windowd draws one; the client area
 * it leaves is returned. */
static struct sx_rect paint_preview_window(struct sx_painter *painter, struct sx_rect frame, const char *title, int active)
{
    int caption_height = preview_caption_height(painter);
    struct sx_rect caption = sx_rect_make(frame.x + 3, frame.y + 3, frame.width - 6, caption_height);
    uint32_t left = active ? SXCHROME_COLOR_CAPTION_ACTIVE : SXCHROME_COLOR_CAPTION_INACTIVE;
    uint32_t right = active ? SXCHROME_COLOR_CAPTION_ACTIVE_GRADIENT : SXCHROME_COLOR_CAPTION_INACTIVE_GRADIENT;
    int x;

    sxchrome_fill_raised(painter, frame, SXCHROME_COLOR_FACE, 0);
    for (x = 0; x < caption.width; ++x)
    {
        sx_painter_vline(painter, caption.x + x, caption.y, caption.height,
            mix_colour(left, right, x, caption.width > 1 ? caption.width - 1 : 1));
    }
    if (sx_painter_push_clip(painter, caption))
    {
        int previous = sx_painter_set_font(painter, SX_FONT_UI_TITLE);

        sx_painter_draw_text(painter, caption.x + 4, caption.y + (caption.height - sx_painter_text_height(painter)) / 2,
            title, active ? SXCHROME_COLOR_CAPTION_TEXT : SXCHROME_COLOR_CAPTION_INACTIVE_TEXT);
        (void)sx_painter_set_font(painter, previous);
        sx_painter_pop_clip(painter);
    }
    return sx_rect_make(frame.x + 3, caption.y + caption.height + 1, frame.width - 6,
        frame.height - caption_height - 7);
}

/* The period's sample: an inactive window, an active one with its menu
 * and its text, and a message box over them, in the pending faces. */
static void paint_appearance_preview(struct sx_painter *painter)
{
    struct sx_rect area = appearance_preview_rect();
    struct sx_rect client;
    int text_height;
    int x;

    refresh_appearance_faces();
    if (g_appearance_faces != 0)
    {
        sxfont_ui_faces_install(g_appearance_faces);
    }
    sxgui_draw_sunken_edge(painter, area);
    area = sx_rect_make(area.x + SXGUI_BORDER_SUNKEN, area.y + SXGUI_BORDER_SUNKEN,
        area.width - SXGUI_BORDER_SUNKEN * 2, area.height - SXGUI_BORDER_SUNKEN * 2);
    if (sx_painter_push_clip(painter, area))
    {
        text_height = sx_painter_text_height(painter);
        sx_painter_fill_rect(painter, area, painter_color(g_pending.color));

        (void)paint_preview_window(painter, sx_rect_make(area.x + 8, area.y + 8, area.width - 52, 84),
            "Inactive Window", 0);

        client = paint_preview_window(painter, sx_rect_make(area.x + 18, area.y + 36, area.width - 34, area.height - 44),
            "Active Window", 1);
        /* The menu bar: a normal entry, a disabled one, a selected one. */
        x = client.x + 6;
        sx_painter_draw_text(painter, x, client.y + 2, "Normal", SXGUI_COLOR_TEXT);
        x += sx_painter_text_width(painter, "Normal") + 12;
        sxchrome_draw_text_disabled(painter, x, client.y + 2, "Disabled");
        x += sx_painter_text_width(painter, "Disabled") + 12;
        sx_painter_fill_rect(painter, sx_rect_make(x - 4, client.y, sx_painter_text_width(painter, "Selected") + 8, text_height + 4),
            SXGUI_COLOR_SELECT);
        sx_painter_draw_text(painter, x, client.y + 2, "Selected", SXGUI_COLOR_SELECT_TEXT);
        {
            struct sx_rect field = sx_rect_make(client.x + 2, client.y + text_height + 6, client.width - 4,
                client.y + client.height - (client.y + text_height + 6) - 2);

            sxgui_draw_sunken_edge(painter, field);
            sx_painter_fill_rect(painter, sx_rect_make(field.x + 2, field.y + 2, field.width - 4, field.height - 4),
                SXGUI_COLOR_FIELD);
            sx_painter_draw_text(painter, field.x + 6, field.y + 4, "Window Text", SXGUI_COLOR_TEXT);
        }

        {
            int box_width = 152;
            int box_height = preview_caption_height(painter) + text_height * 2 + 34;
            struct sx_rect box = sx_rect_make(area.x + area.width - box_width - 30, area.y + area.height - box_height - 14,
                box_width, box_height);
            struct sx_rect button;

            client = paint_preview_window(painter, box, "Message Box", 1);
            sx_painter_draw_text(painter, client.x + 8, client.y + 6, "Message Text", SXGUI_COLOR_TEXT);
            button = sx_rect_make(client.x + (client.width - 60) / 2, client.y + client.height - text_height - 12,
                60, text_height + 8);
            sxchrome_fill_raised(painter, button, SXCHROME_COLOR_FACE, 0);
            sx_painter_draw_text(painter, button.x + (button.width - sx_painter_text_width(painter, "OK")) / 2,
                button.y + (button.height - text_height) / 2, "OK", SXGUI_COLOR_TEXT);
        }
        sx_painter_pop_clip(painter);
    }
    /* The rest of the sheet keeps the faces on screen. */
    if (g_appearance_faces != 0)
    {
        sxfont_ui_faces_install(sxfont_ui_current());
    }
}

static void on_paint(struct sxngui_app *app)
{
    struct sx_painter *painter = &app->ui.painter;

    if (!sx_painter_push_clip(painter, page_rect()))
    {
        return;
    }
    if (g_widgets[W_TABS].value == DISPLAY_TAB_SETTINGS)
    {
        paint_preview(painter, 1);
        paint_spectrum(painter);
    }
    else if (g_widgets[W_TABS].value == DISPLAY_TAB_APPEARANCE)
    {
        paint_appearance_preview(painter);
    }
    else
    {
        paint_preview(painter, 0);
        paint_color_swatch(painter);
    }
    sx_painter_pop_clip(painter);
}

/* ---- pending changes ------------------------------------------------------ */

static void set_widget_enabled(struct sxgui_widget *widget, int enabled)
{
    if (enabled)
    {
        widget->flags &= ~(uint32_t)SXGUI_FLAG_DISABLED;
    }
    else
    {
        widget->flags |= SXGUI_FLAG_DISABLED;
    }
}

/* Brings the controls in line with g_pending after it changed. */
static void sync_controls(void)
{
    int row = find_background(g_pending.path);

    g_widgets[W_BACKGROUND_LIST].value = row;
    g_widgets[W_POSITION].value = g_pending.position;
    /* Position means nothing without an image, as in the period's dialog. */
    set_widget_enabled(&g_widgets[W_POSITION], g_pending.path[0] != '\0');
    g_widgets[W_COLOR].value = color_index(g_pending.color);
    g_widgets[W_RESOLUTION].value = g_pending_mode;
    update_resolution_text();
    set_widget_enabled(&g_widgets[W_APPLY],
        !desktop_wallpaper_config_equal(&g_pending, &g_saved) || g_pending_mode != g_current_mode ||
        g_effects_pending != g_effects_saved || g_effects_unsaved ||
        !sxfont_ui_config_equal(&g_appearance_pending, &g_appearance_saved));
    sync_appearance_controls();
    sxngui_app_request_repaint(&g_app);
}

static void select_background(const char *path)
{
    copy_text(g_pending.path, sizeof(g_pending.path), path);
    if (path[0] != '\0' && display_image_load(&g_preview, path) == 0)
    {
        /* A pattern tiles, a picture fills the screen; a picture the user
         * centred stays centred. */
        if (g_preview.width <= DISPLAY_TILE_THRESHOLD && g_preview.height <= DISPLAY_TILE_THRESHOLD)
        {
            g_pending.position = DESKTOP_WALLPAPER_TILE;
        }
        else if (g_pending.position == DESKTOP_WALLPAPER_TILE)
        {
            g_pending.position = DESKTOP_WALLPAPER_STRETCH;
        }
    }
    else
    {
        display_image_unload(&g_preview);
    }
    sync_controls();
}

static void write_wallpaper(void)
{
    char text[DESKTOP_WALLPAPER_CONFIG_BYTES];
    int length;

    if (desktop_wallpaper_config_equal(&g_pending, &g_saved))
    {
        return;
    }
    length = desktop_wallpaper_format_config(&g_pending, text, sizeof(text));
    if (length >= 0 && write_setting(DESKTOP_WALLPAPER_CONFIG_NAME, text, (size_t)length) == 0)
    {
        g_saved = g_pending;
    }
}

/* A kept resolution, for the desktop to set again when the session starts. */
static void write_mode(const struct display_mode *mode)
{
    char text[48];
    int length = snprintf(text, sizeof(text), "mode=%ux%u\n", (unsigned int)mode->width, (unsigned int)mode->height);

    if (length > 0 && length < (int)sizeof(text))
    {
        (void)write_setting(DISPLAY_MODE_NAME, text, (size_t)length);
    }
}

/* ---- dialogs ---------------------------------------------------------------
 *
 * A prompt with a field, for the RGB value of "Other..." in the colour list
 * (Browse uses the common Open dialog instead). The OK button checks the
 * field and leaves the dialog open, with the reason in its prompt, when the
 * value cannot be used. */
#define DISPLAY_DIALOG_WIDTH 320
#define DISPLAY_DIALOG_HEIGHT 104

enum dialog_widget
{
    D_PROMPT = 0,
    D_FIELD,
    D_OK,
    D_CANCEL,
    D_COUNT
};

static struct sxgui_widget g_dialog_widgets[D_COUNT];
static struct sxgui_dialog g_dialog;
static char g_dialog_text[DESKTOP_WALLPAPER_PATH_MAX];
static void (*g_dialog_accept)(void);

static void on_dialog_ok(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    if (g_dialog_accept != 0)
    {
        g_dialog_accept();
    }
}

static void on_dialog_cancel(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sxgui_dialog_end(&g_app.ui, 0);
}

static void open_prompt(const char *title, const char *prompt, const char *initial, void (*accept)(void))
{
    const int inner = DISPLAY_DIALOG_WIDTH - SXGUI_DIALOG_MARGIN * 2;
    const int buttons_y = DISPLAY_DIALOG_HEIGHT - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_HEIGHT;

    copy_text(g_dialog_text, sizeof(g_dialog_text), initial);
    g_dialog_accept = accept;

    g_dialog_widgets[D_PROMPT] = sxgui_label(sx_rect_make(SXGUI_DIALOG_MARGIN, SXGUI_DIALOG_MARGIN, inner, DISPLAY_ROW), prompt);
    g_dialog_widgets[D_FIELD] = sxgui_textfield(
        sx_rect_make(SXGUI_DIALOG_MARGIN, SXGUI_DIALOG_MARGIN + DISPLAY_ROW + 4, inner, SXGUI_FIELD_HEIGHT),
        g_dialog_text,
        (int)sizeof(g_dialog_text));
    g_dialog_widgets[D_FIELD].caret = (int)strlen(g_dialog_text);
    g_dialog_widgets[D_OK] = sxgui_button(
        sx_rect_make(DISPLAY_DIALOG_WIDTH - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_WIDTH * 2 - SXGUI_GAP, buttons_y,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "OK", on_dialog_ok, 0);
    g_dialog_widgets[D_CANCEL] = sxgui_button(
        sx_rect_make(DISPLAY_DIALOG_WIDTH - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_WIDTH, buttons_y,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "Cancel", on_dialog_cancel, 0);

    memset(&g_dialog, 0, sizeof(g_dialog));
    g_dialog.title = title;
    g_dialog.widgets = g_dialog_widgets;
    g_dialog.widget_count = D_COUNT;
    g_dialog.initial_focus = D_FIELD;
    g_dialog.default_button = D_OK;
    sxgui_dialog_begin(&g_app.ui, &g_dialog, DISPLAY_DIALOG_WIDTH, DISPLAY_DIALOG_HEIGHT);
    sxngui_app_request_repaint(&g_app);
}

static void accept_color(void)
{
    uint32_t value = 0;
    const char *text = g_dialog_text;
    int digits = 0;

    if (*text == '#')
    {
        ++text;
    }
    for (; *text != '\0'; ++text, ++digits)
    {
        char c = lower_char(*text);

        if (c >= '0' && c <= '9')
        {
            value = (value << 4) | (uint32_t)(c - '0');
        }
        else if (c >= 'a' && c <= 'f')
        {
            value = (value << 4) | (uint32_t)(c - 'a' + 10);
        }
        else
        {
            break;
        }
    }
    if (*text != '\0' || digits != 6)
    {
        g_dialog_widgets[D_PROMPT].text = "Six hexadecimal digits, as in 3A6EA5.";
        sxngui_app_request_repaint(&g_app);
        return;
    }
    sxgui_dialog_end(&g_app.ui, 1);
    g_pending.color = value;
    sync_controls();
}

/* ---- keeping a new resolution ------------------------------------------------
 *
 * A mode the monitor cannot show must not stick, so a new one is a trial: the
 * dialog asks whether to keep it and goes back to the previous mode unless
 * the answer is Yes within DISPLAY_CONFIRM_SECONDS. Closing the question with
 * Esc is a No. Only a kept mode is saved (write_mode). */
#define DISPLAY_CONFIRM_SECONDS 15
#define DISPLAY_CONFIRM_WIDTH 340
#define DISPLAY_CONFIRM_HEIGHT 96

enum confirm_widget
{
    C_QUESTION = 0,
    C_COUNTDOWN,
    C_YES,
    C_NO,
    C_COUNT
};

static struct sxgui_widget g_confirm_widgets[C_COUNT];
static char g_countdown_text[64];
static int g_confirm_open = 0;
static unsigned long g_confirm_deadline_ms = 0;
static int g_previous_mode = 0;
static int g_quit_after_confirm = 0;

/* A one-button notice. */
#define DISPLAY_MESSAGE_HEIGHT 72
static struct sxgui_widget g_message_widgets[2];

static void show_message(const char *title, const char *text)
{
    const int inner = DISPLAY_CONFIRM_WIDTH - SXGUI_DIALOG_MARGIN * 2;

    g_message_widgets[0] = sxgui_label(sx_rect_make(SXGUI_DIALOG_MARGIN, SXGUI_DIALOG_MARGIN, inner, DISPLAY_ROW), text);
    g_message_widgets[1] = sxgui_button(
        sx_rect_make(DISPLAY_CONFIRM_WIDTH - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_WIDTH,
                     DISPLAY_MESSAGE_HEIGHT - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_HEIGHT,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "OK", on_dialog_cancel, 0);
    memset(&g_dialog, 0, sizeof(g_dialog));
    g_dialog.title = title;
    g_dialog.widgets = g_message_widgets;
    g_dialog.widget_count = 2;
    g_dialog.initial_focus = 1;
    g_dialog.default_button = 1;
    sxgui_dialog_begin(&g_app.ui, &g_dialog, DISPLAY_CONFIRM_WIDTH, DISPLAY_MESSAGE_HEIGHT);
    sxngui_app_request_repaint(&g_app);
}

static void set_screen_mode(int mode)
{
    g_current_mode = mode;
    g_pending_mode = mode;
    g_screen_width = (int)g_modes[mode].width;
    g_screen_height = (int)g_modes[mode].height;
}

static void finish_confirm(int keep)
{
    g_confirm_open = 0;
    if (keep)
    {
        write_mode(&g_modes[g_current_mode]);
    }
    else
    {
        (void)sxnwm_set_display_mode(&g_app.wm, g_modes[g_previous_mode].width, g_modes[g_previous_mode].height);
        set_screen_mode(g_previous_mode);
        g_quit_after_confirm = 0;
    }
    sync_controls();
    if (g_quit_after_confirm)
    {
        sxngui_app_quit(&g_app, 0);
    }
}

static void on_confirm_yes(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    g_confirm_open = 0;
    sxgui_dialog_end(&g_app.ui, 1);
    finish_confirm(1);
}

static void on_confirm_no(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    g_confirm_open = 0;
    sxgui_dialog_end(&g_app.ui, 0);
    finish_confirm(0);
}

static void update_countdown(void)
{
    unsigned long now = sxngui_uptime_ms();
    unsigned long left = now < g_confirm_deadline_ms ? (g_confirm_deadline_ms - now + 999ul) / 1000ul : 0ul;

    snprintf(g_countdown_text, sizeof(g_countdown_text), "Reverting in %lu second%s.", left, left == 1ul ? "" : "s");
}

static void open_confirm(void)
{
    const int inner = DISPLAY_CONFIRM_WIDTH - SXGUI_DIALOG_MARGIN * 2;
    const int buttons_y = DISPLAY_CONFIRM_HEIGHT - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_HEIGHT;

    g_confirm_deadline_ms = sxngui_uptime_ms() + DISPLAY_CONFIRM_SECONDS * 1000ul;
    update_countdown();
    g_confirm_widgets[C_QUESTION] = sxgui_label(
        sx_rect_make(SXGUI_DIALOG_MARGIN, SXGUI_DIALOG_MARGIN, inner, DISPLAY_ROW),
        "Your desktop has been reconfigured. Keep these settings?");
    g_confirm_widgets[C_COUNTDOWN] = sxgui_label(
        sx_rect_make(SXGUI_DIALOG_MARGIN, SXGUI_DIALOG_MARGIN + DISPLAY_ROW + 2, inner, DISPLAY_ROW),
        g_countdown_text);
    g_confirm_widgets[C_YES] = sxgui_button(
        sx_rect_make(DISPLAY_CONFIRM_WIDTH - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_WIDTH * 2 - SXGUI_GAP, buttons_y,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "Yes", on_confirm_yes, 0);
    g_confirm_widgets[C_NO] = sxgui_button(
        sx_rect_make(DISPLAY_CONFIRM_WIDTH - SXGUI_DIALOG_MARGIN - SXGUI_BUTTON_WIDTH, buttons_y,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "No", on_confirm_no, 0);

    memset(&g_dialog, 0, sizeof(g_dialog));
    g_dialog.title = "Monitor Settings";
    g_dialog.widgets = g_confirm_widgets;
    g_dialog.widget_count = C_COUNT;
    g_dialog.initial_focus = C_YES;
    g_dialog.default_button = C_YES;
    g_confirm_open = 1;
    sxgui_dialog_begin(&g_app.ui, &g_dialog, DISPLAY_CONFIRM_WIDTH, DISPLAY_CONFIRM_HEIGHT);
    sxngui_app_request_repaint(&g_app);
}

/* The countdown, and the question closed by Esc (the toolkit ends a dialog
 * on Esc without a callback). */
static void on_tick(struct sxngui_app *app)
{
    if (!g_confirm_open)
    {
        return;
    }
    if (!sxgui_dialog_active(&app->ui))
    {
        finish_confirm(0);
        return;
    }
    if (sxngui_uptime_ms() >= g_confirm_deadline_ms)
    {
        g_confirm_open = 0;
        sxgui_dialog_end(&app->ui, 0);
        finish_confirm(0);
        return;
    }
    update_countdown();
    sxngui_app_request_repaint(app);
}

/* Applies visual effects and wallpaper, then tries a new resolution. With
 * `quit` the dialog closes afterwards -- after the question, when there is
 * one, and not at all when the mode is turned down. */
static void apply_pending(int quit)
{
    char text[96];
    const struct display_mode *mode = &g_modes[g_pending_mode];
    long result;

    if (g_effects_pending != g_effects_saved || g_effects_unsaved) {
        struct sxn_effects_reply reply;
        result = sxneffects_request(SXN_EFFECTS_SET, g_effects_pending, &reply);
        if (result < 0) {
            show_message("Effects", "The visual effects could not be applied. Please try again.");
            return;
        }
        g_effects_saved = reply.effects;
        g_effects_unsaved = reply.save_status < 0;
        sync_controls();
        if (g_effects_unsaved) {
            show_message("Effects", "Applied for this session. Saving failed; Apply retries.");
            return;
        }
    }
    if (!sxfont_ui_config_equal(&g_appearance_pending, &g_appearance_saved))
    {
        char config[SXFONT_UI_CONFIG_BYTES];
        size_t length = sxfont_ui_format_config(&g_appearance_pending, config, sizeof(config));

        if (length == 0 || write_setting(SXFONT_UI_SETTINGS_NAME, config, length) < 0)
        {
            show_message("Appearance", "The fonts could not be saved. Please try again.");
            return;
        }
        g_appearance_saved = g_appearance_pending;
        /* Every window takes the new faces, this sheet included: the frame
         * reloads them when windowd's settings record comes back. */
        if (sxnwm_settings_changed(&g_app.wm, SAVANXP_WM_SETTINGS_FONTS) < 0)
        {
            (void)sxngui_reload_interface_faces();
            show_message("Appearance", "The fonts were saved. Open windows show them when they start again.");
        }
        sync_controls();
    }
    write_wallpaper();
    if (g_pending_mode == g_current_mode || !g_mode_mutable)
    {
        sync_controls();
        if (quit)
        {
            sxngui_app_quit(&g_app, 0);
        }
        return;
    }

    result = sxnwm_set_display_mode(&g_app.wm, mode->width, mode->height);
    if (result < 0)
    {
        g_pending_mode = g_current_mode;
        sync_controls();
        snprintf(text, sizeof(text), "The display adapter did not accept %u by %u pixels.",
            (unsigned int)mode->width, (unsigned int)mode->height);
        show_message("Display Properties", text);
        return;
    }
    g_previous_mode = g_current_mode;
    set_screen_mode(g_pending_mode);
    g_quit_after_confirm = quit;
    sync_controls();
    open_confirm();
}

/* ---- interaction ---------------------------------------------------------- */

static void on_effects_ok(struct sxgui_widget *widget, void *user) {
    (void)widget; (void)user;
    g_effects_pending = (g_effect_widgets[1].value ? SXN_EFFECTS_WINDOWS : 0) |
        (g_effect_widgets[2].value ? SXN_EFFECTS_CURSOR : 0);
    if ((g_effect_widgets[3].value != 0) != (g_appearance_pending.smoothing != 0))
    {
        g_appearance_pending.smoothing = g_effect_widgets[3].value != 0;
        g_appearance_faces_stale = 1;
    }
    sxgui_dialog_end(&g_app.ui, 1);
    sync_controls();
}
static void on_effects(struct sxgui_widget *widget, void *user) {
    struct sxn_effects_reply reply;
    (void)widget; (void)user;
    /* Refresh the effective state; retain edits already pending in this sheet. */
    if (sxneffects_request(SXN_EFFECTS_QUERY, 0, &reply) < 0) {
        show_message("Effects", "Visual effects settings are unavailable. Please try again.");
        return;
    }
    if (!g_effects_available || g_effects_pending == g_effects_saved) g_effects_pending = reply.effects;
    g_effects_saved = reply.effects;
    g_effects_unsaved = reply.save_status < 0;
    g_effects_available = 1;
    g_effect_widgets[0] = sxgui_label(sx_rect_make(12, 12, 320, 18), "Visual effects:");
    g_effect_widgets[1] = sxgui_checkbox(sx_rect_make(12, 38, 320, 22),
        "Show shadows under windows", !!(g_effects_pending & SXN_EFFECTS_WINDOWS));
    g_effect_widgets[2] = sxgui_checkbox(sx_rect_make(12, 66, 320, 22),
        "Show shadow under mouse pointer", !!(g_effects_pending & SXN_EFFECTS_CURSOR));
    /* Font smoothing belongs to the interface faces (appearance.cfg), not
     * to compositord; the sheet's Apply saves each where it belongs. */
    g_effect_widgets[3] = sxgui_checkbox(sx_rect_make(12, 94, 320, 22),
        "Smooth edges of screen fonts", g_appearance_pending.smoothing != 0);
    g_effect_widgets[4] = sxgui_button(sx_rect_make(174, 132, 75, 23), "OK", on_effects_ok, 0);
    g_effect_widgets[5] = sxgui_button(sx_rect_make(257, 132, 75, 23), "Cancel", on_dialog_cancel, 0);
    memset(&g_effect_dialog, 0, sizeof(g_effect_dialog));
    g_effect_dialog.title = "Effects";
    g_effect_dialog.widgets = g_effect_widgets;
    g_effect_dialog.widget_count = 6;
    g_effect_dialog.initial_focus = 1;
    g_effect_dialog.default_button = 4;
    sync_controls();
    sxgui_dialog_begin(&g_app.ui, &g_effect_dialog, 344, 167);
}

static void show_tab(int tab)
{
    int index;

    if (tab == DISPLAY_TAB_APPEARANCE)
    {
        scan_fonts();
        sync_appearance_controls();
    }
    for (index = DISPLAY_FIRST_DESKTOP_WIDGET; index <= DISPLAY_LAST_SETTINGS_WIDGET; ++index)
    {
        int page = index <= DISPLAY_LAST_DESKTOP_WIDGET ? DISPLAY_TAB_DESKTOP
            : index <= DISPLAY_LAST_APPEARANCE_WIDGET  ? DISPLAY_TAB_APPEARANCE
                                                       : DISPLAY_TAB_SETTINGS;
        int visible = tab == page;

        if (index == W_RESOLUTION_NOTE && g_mode_mutable)
        {
            visible = 0;
        }
        if (visible)
        {
            g_widgets[index].flags |= SXGUI_FLAG_VISIBLE;
        }
        else
        {
            g_widgets[index].flags &= ~(uint32_t)SXGUI_FLAG_VISIBLE;
        }
    }
    sxngui_app_request_repaint(&g_app);
}

static void on_tab_changed(struct sxgui_widget *widget, void *user)
{
    (void)user;
    show_tab(widget->value);
}

static void on_background_changed(struct sxgui_widget *widget, void *user)
{
    (void)user;
    if (widget->value >= 0 && widget->value < g_background_count &&
        strcmp(g_backgrounds[widget->value].path, g_pending.path) != 0)
    {
        select_background(g_backgrounds[widget->value].path);
    }
}

/* The Open dialog has ended: NULL when it was cancelled. The dialog is closed
 * by now, so a notice can open in its place. */
static void on_browse_done(struct sxngui_app *app, const char *path, void *user)
{
    struct desktop_wallpaper_image probe;
    int row;

    (void)app;
    (void)user;
    if (path == 0)
    {
        return;
    }
    memset(&probe, 0, sizeof(probe));
    if (display_image_load(&probe, path) < 0)
    {
        show_message("Browse", "That file is not an image this system can show.");
        return;
    }
    display_image_unload(&probe);

    row = add_background(path);
    if (row < 0)
    {
        show_message("Browse", "The list is full.");
        return;
    }
    refresh_list_widget();
    select_background(g_backgrounds[row].path);
}

/* Browse opens the common Open dialog in the current wallpaper's folder, or
 * in the shipped wallpapers' when there is none. */
static void on_browse(struct sxgui_widget *widget, void *user)
{
    static char directory[DESKTOP_WALLPAPER_PATH_MAX];
    struct sxn_file_dialog_request request;
    char *slash;

    (void)widget;
    (void)user;
    copy_text(directory, sizeof(directory), DESKTOP_WALLPAPER_DIRECTORY);
    if (g_pending.path[0] == '/')
    {
        copy_text(directory, sizeof(directory), g_pending.path);
        slash = strrchr(directory, '/');
        if (slash == directory)
        {
            slash[1] = '\0';
        }
        else if (slash != 0)
        {
            *slash = '\0';
        }
    }
    memset(&request, 0, sizeof(request));
    request.mode = SXN_FILE_DIALOG_OPEN;
    request.title = "Browse";
    request.initial_directory = directory;
    request.filter_description = "Images (*.bmp;*.png;*.jpg;*.jpeg;*.gif)";
    request.filter_patterns = "*.bmp;*.png;*.jpg;*.jpeg;*.gif";
    request.on_done = on_browse_done;
    (void)sxn_file_dialog_begin(&g_app, &request);
}

static void on_position_changed(struct sxgui_widget *widget, void *user)
{
    (void)user;
    if (widget->value >= 0 && widget->value < DESKTOP_WALLPAPER_POSITION_COUNT)
    {
        g_pending.position = widget->value;
        sync_controls();
    }
}

static void on_color_changed(struct sxgui_widget *widget, void *user)
{
    char current[8];

    (void)user;
    if (widget->value >= 0 && widget->value < DISPLAY_NAMED_COLORS)
    {
        g_pending.color = k_colors[widget->value].rgb;
        sync_controls();
        return;
    }
    snprintf(current, sizeof(current), "%06X", (unsigned int)(g_pending.color & 0xffffffu));
    open_prompt("Other Color", "Red, green and blue, as RRGGBB:", current, accept_color);
}

static void on_item_changed(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sync_controls();
}

static void on_font_changed(struct sxgui_widget *widget, void *user)
{
    int item = g_widgets[W_ITEM].value;

    (void)user;
    if (item >= 0 && item < SXFONT_UI_ITEMS && widget->value >= 0 && widget->value < g_font_count &&
        strcmp(g_appearance_pending.items[item].path, g_fonts[widget->value].path) != 0)
    {
        copy_text(g_appearance_pending.items[item].path, sizeof(g_appearance_pending.items[item].path),
            g_fonts[widget->value].path);
        g_appearance_faces_stale = 1;
        sync_controls();
    }
}

static void on_size_changed(struct sxgui_widget *widget, void *user)
{
    int item = g_widgets[W_ITEM].value;
    unsigned size;

    (void)user;
    if (item < 0 || item >= SXFONT_UI_ITEMS || widget->value < 0)
    {
        return;
    }
    size = sxfont_ui_min_size(item) + (unsigned)widget->value;
    if (size <= sxfont_ui_max_size(item) && size != g_appearance_pending.items[item].size)
    {
        g_appearance_pending.items[item].size = size;
        g_appearance_faces_stale = 1;
        sync_controls();
    }
}

/* Another program changed the fonts (or this one, through windowd): the
 * frame has the new faces in; what is saved is what the file says now. */
static void on_settings(struct sxngui_app *app, uint32_t changed)
{
    (void)app;
    if ((changed & SAVANXP_WM_SETTINGS_FONTS) != 0u)
    {
        int pending_edits = !sxfont_ui_config_equal(&g_appearance_pending, &g_appearance_saved);

        read_appearance_config(&g_appearance_saved);
        if (!pending_edits)
        {
            g_appearance_pending = g_appearance_saved;
            g_appearance_faces_stale = 1;
        }
        sync_controls();
    }
}

static void on_ok(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    apply_pending(1);
}

static void on_cancel(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sxngui_app_quit(&g_app, 0);
}

static void on_apply(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    apply_pending(0);
}

static void on_resolution_changed(struct sxgui_widget *widget, void *user)
{
    (void)user;
    if (widget->value >= 0 && widget->value < g_mode_count)
    {
        g_pending_mode = widget->value;
        sync_controls();
    }
}

/* Enter is OK, as on any property sheet, unless a dialog or an open drop-down
 * list is the one taking the keys. */
static int on_key(struct sxngui_app *app, const struct savanxp_input_event *event)
{
    if (event->type == SAVANXP_INPUT_EVENT_KEY_DOWN && event->key == SAVANXP_KEY_ENTER &&
        !sxgui_dialog_active(&app->ui) && app->ui.popup_owner < 0)
    {
        on_ok(0, 0);
        return 1;
    }
    return 0;
}

/* ---- start-up ------------------------------------------------------------- */

static void read_screen_size(void)
{
    struct savanxp_system_info info;

    memset(&info, 0, sizeof(info));
    if (sxn_system_info(&info) >= 0 && info.framebuffer_ready != 0 &&
        info.framebuffer_width != 0 && info.framebuffer_height != 0)
    {
        g_screen_width = (int)info.framebuffer_width;
        g_screen_height = (int)info.framebuffer_height;
    }
}

static void build_widgets(void)
{
    const int sheet_height = sxgui_tabs_height() + DISPLAY_PAGE_HEIGHT + SXGUI_BORDER_RAISED * 2;
    struct sx_rect page;
    int top;
    int x;
    int right_x;
    int right_width;
    int group_width;
    int group_y;
    int buttons_y;
    int index;

    g_widgets[W_TABS] = sxgui_tabs(
        sx_rect_make(DISPLAY_MARGIN, DISPLAY_MARGIN, DISPLAY_SHEET_WIDTH, sheet_height),
        k_tab_labels, DISPLAY_TAB_COUNT, DISPLAY_TAB_DESKTOP);
    g_widgets[W_TABS].on_action = on_tab_changed;

    page = page_rect();
    top = monitor_bottom() + DISPLAY_CONTROLS_GAP;
    x = page.x + DISPLAY_PAGE_PAD;

    /* Desktop: the list on the left, its options in a column on the right. */
    right_x = x + DISPLAY_LIST_WIDTH + DISPLAY_PAGE_PAD;
    right_width = page.x + page.width - DISPLAY_PAGE_PAD - right_x;
    g_widgets[W_BACKGROUND_LABEL] = sxgui_label(sx_rect_make(x, top, DISPLAY_LIST_WIDTH, DISPLAY_ROW), "Background:");
    g_widgets[W_BACKGROUND_LIST] = sxgui_listbox(
        sx_rect_make(x, top + DISPLAY_ROW, DISPLAY_LIST_WIDTH, DISPLAY_LIST_HEIGHT),
        g_background_names, g_background_count);
    g_widgets[W_BACKGROUND_LIST].on_action = on_background_changed;
    g_widgets[W_BROWSE] = sxgui_button(
        sx_rect_make(right_x, top + DISPLAY_ROW, right_width, SXGUI_BUTTON_HEIGHT),
        "Browse...", on_browse, 0);
    g_widgets[W_POSITION_LABEL] = sxgui_label(
        sx_rect_make(right_x, top + DISPLAY_ROW + SXGUI_BUTTON_HEIGHT + 10, right_width, DISPLAY_ROW), "Position:");
    {
        static const char *position_names[DESKTOP_WALLPAPER_POSITION_COUNT];

        for (index = 0; index < DESKTOP_WALLPAPER_POSITION_COUNT; ++index)
        {
            position_names[index] = desktop_wallpaper_position_name(index);
        }
        g_widgets[W_POSITION] = sxgui_combobox(
            sx_rect_make(right_x, g_widgets[W_POSITION_LABEL].rect.y + DISPLAY_ROW, right_width, SXGUI_FIELD_HEIGHT),
            position_names, DESKTOP_WALLPAPER_POSITION_COUNT, g_pending.position);
        g_widgets[W_POSITION].on_action = on_position_changed;
    }
    g_widgets[W_COLOR_LABEL] = sxgui_label(
        sx_rect_make(right_x, g_widgets[W_POSITION].rect.y + SXGUI_FIELD_HEIGHT + 8, right_width, DISPLAY_ROW), "Color:");
    for (index = 0; index < DISPLAY_NAMED_COLORS; ++index)
    {
        g_color_names[index] = k_colors[index].name;
    }
    g_color_names[DISPLAY_COLOR_OTHER] = "Other...";
    g_widgets[W_COLOR] = sxgui_combobox(
        sx_rect_make(right_x, g_widgets[W_COLOR_LABEL].rect.y + DISPLAY_ROW, right_width, SXGUI_FIELD_HEIGHT),
        g_color_names, DISPLAY_NAMED_COLORS + 1, color_index(g_pending.color));
    g_widgets[W_COLOR].on_action = on_color_changed;

    /* Settings: which display, then two groups side by side. */
    g_widgets[W_DISPLAY_LABEL] = sxgui_label(sx_rect_make(x, top, page.width - DISPLAY_PAGE_PAD * 2, DISPLAY_ROW), "Display:");
    g_widgets[W_DISPLAY_NAME] = sxgui_label(
        sx_rect_make(x, top + DISPLAY_ROW, page.width - DISPLAY_PAGE_PAD * 2, DISPLAY_ROW), g_adapter_text);
    group_y = top + DISPLAY_ROW * 2 + 8;
    group_width = (page.width - DISPLAY_PAGE_PAD * 3) / 2;
    g_widgets[W_RESOLUTION_GROUP] = sxgui_groupbox(sx_rect_make(x, group_y, group_width, DISPLAY_GROUP_HEIGHT), "Screen resolution");
    g_widgets[W_LESS] = sxgui_label(sx_rect_make(x + 8, group_y + 22, 30, DISPLAY_ROW), "Less");
    g_widgets[W_MORE] = sxgui_label(sx_rect_make(x + group_width - 8 - 32, group_y + 22, 32, DISPLAY_ROW), "More");
    {
        int slider_x = g_widgets[W_LESS].rect.x + g_widgets[W_LESS].rect.width + 2;

        g_widgets[W_RESOLUTION] = sxgui_trackbar(
            sx_rect_make(slider_x, group_y + 18, g_widgets[W_MORE].rect.x - 4 - slider_x, SXGUI_TRACKBAR_HEIGHT),
            0, g_mode_count - 1, g_current_mode);
        g_widgets[W_RESOLUTION].on_action = on_resolution_changed;
        set_widget_enabled(&g_widgets[W_RESOLUTION], g_mode_mutable && g_mode_count > 1);
    }
    g_widgets[W_RESOLUTION_TEXT] = sxgui_label(sx_rect_make(x, group_y + 58, group_width, DISPLAY_ROW), g_resolution_text);
    {
        int quality_x = x + group_width + DISPLAY_PAGE_PAD;

        g_widgets[W_QUALITY_GROUP] = sxgui_groupbox(sx_rect_make(quality_x, group_y, group_width, DISPLAY_GROUP_HEIGHT), "Color quality");
        g_widgets[W_QUALITY] = sxgui_combobox(
            sx_rect_make(quality_x + 8, group_y + 20, group_width - 16, SXGUI_FIELD_HEIGHT),
            k_quality_names, 1, 0);
    }
    g_widgets[W_RESOLUTION_NOTE] = sxgui_label(
        sx_rect_make(x, group_y + DISPLAY_GROUP_HEIGHT + 8, page.width - DISPLAY_PAGE_PAD * 2, DISPLAY_ROW),
        "This display adapter cannot change its resolution.");
    g_widgets[W_RESOLUTION_NOTE].flags |= SXGUI_FLAG_DISABLED;

    /* Appearance: the preview, then the item and its font and size, and
     * Effects at the bottom right, where the period's sheet has it. */
    {
        struct sx_rect preview = appearance_preview_rect();
        int item_y = preview.y + preview.height + 10;
        int font_y = item_y + DISPLAY_ROW + SXGUI_FIELD_HEIGHT + 8;
        int font_width = 236;
        int size_x = x + font_width + DISPLAY_PAGE_PAD;
        int size_width = page.x + page.width - DISPLAY_PAGE_PAD - size_x;

        g_widgets[W_ITEM_LABEL] = sxgui_label(sx_rect_make(x, item_y, font_width, DISPLAY_ROW), "Item:");
        g_widgets[W_ITEM] = sxgui_combobox(sx_rect_make(x, item_y + DISPLAY_ROW, font_width, SXGUI_FIELD_HEIGHT),
            k_item_names, SXFONT_UI_ITEMS, SXFONT_UI_ITEM_BODY);
        g_widgets[W_ITEM].on_action = on_item_changed;
        g_widgets[W_FONT_LABEL] = sxgui_label(sx_rect_make(x, font_y, font_width, DISPLAY_ROW), "Font:");
        g_widgets[W_FONT] = sxgui_combobox(sx_rect_make(x, font_y + DISPLAY_ROW, font_width, SXGUI_FIELD_HEIGHT),
            g_font_names, 0, -1);
        g_widgets[W_FONT].on_action = on_font_changed;
        g_widgets[W_SIZE_LABEL] = sxgui_label(sx_rect_make(size_x, font_y, size_width, DISPLAY_ROW), "Size:");
        g_widgets[W_SIZE] = sxgui_combobox(sx_rect_make(size_x, font_y + DISPLAY_ROW, size_width, SXGUI_FIELD_HEIGHT),
            g_size_names, 0, 0);
        g_widgets[W_SIZE].on_action = on_size_changed;
    }
    g_widgets[W_EFFECTS] = sxgui_button(
        sx_rect_make(x + page.width - DISPLAY_PAGE_PAD * 2 - 85,
            page.y + page.height - DISPLAY_PAGE_PAD - SXGUI_BUTTON_HEIGHT, 85, SXGUI_BUTTON_HEIGHT),
        "Effects...", on_effects, 0);

    /* OK, Cancel and Apply, right-aligned under the sheet. */
    buttons_y = g_widgets[W_TABS].rect.y + g_widgets[W_TABS].rect.height + SXGUI_GAP * 2;
    g_widgets[W_APPLY] = sxgui_button(
        sx_rect_make(DISPLAY_MARGIN + DISPLAY_SHEET_WIDTH - SXGUI_BUTTON_WIDTH, buttons_y,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "Apply", on_apply, 0);
    g_widgets[W_CANCEL] = sxgui_button(
        sx_rect_make(g_widgets[W_APPLY].rect.x - SXGUI_GAP - SXGUI_BUTTON_WIDTH, buttons_y,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "Cancel", on_cancel, 0);
    g_widgets[W_OK] = sxgui_button(
        sx_rect_make(g_widgets[W_CANCEL].rect.x - SXGUI_GAP - SXGUI_BUTTON_WIDTH, buttons_y,
                     SXGUI_BUTTON_WIDTH, SXGUI_BUTTON_HEIGHT),
        "OK", on_ok, 0);
}

int main(void)
{
    struct sxn_effects_reply effects;
    if (sxneffects_request(SXN_EFFECTS_QUERY, 0, &effects) == 0) {
        g_effects_saved = g_effects_pending = effects.effects;
        g_effects_unsaved = effects.save_status < 0;
        g_effects_available = 1;
    }
    read_screen_size();
    build_modes();

    read_wallpaper_config(&g_saved);
    g_pending = g_saved;
    read_appearance_config(&g_appearance_saved);
    g_appearance_pending = g_appearance_saved;
    scan_backgrounds();
    /* A wallpaper from elsewhere on the disk joins the list, as one picked
     * with Browse would. */
    (void)add_background(g_pending.path);
    (void)display_image_load(&g_preview, g_pending.path);

    build_widgets();
    refresh_list_widget();

    if (sxngui_app_init(&g_app, &sun_resources, g_widgets, W_COUNT) < 0)
    {
        (void)sxn_log("display: no window from windowd");
        sxn_exit(1);
    }
    (void)sxngui_app_set_content_size(
        &g_app,
        DISPLAY_MARGIN * 2 + DISPLAY_SHEET_WIDTH,
        g_widgets[W_OK].rect.y + SXGUI_BUTTON_HEIGHT + DISPLAY_MARGIN);
    g_app.on_paint = on_paint;
    g_app.on_key = on_key;
    g_app.on_settings = on_settings;
    /* The countdown of "Keep these settings?". */
    g_app.on_tick = on_tick;
    g_app.tick_interval_ms = 250;

    show_tab(DISPLAY_TAB_DESKTOP);
    sync_controls();
    sxgui_focus(&g_app.ui, W_BACKGROUND_LIST);
    sxn_exit(sxngui_app_run(&g_app));
    return 0;
}
