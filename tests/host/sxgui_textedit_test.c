/* SXGUI_TEXTEDIT with a document the toolkit owns: the buffer grows past any
 * starting size, and undo/redo walk the edits back and forth by step. Keys go
 * in through sxgui_handle_key, as a window's would. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sxgfx/sxgui.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static char g_clipboard[256];
static int clip_get(char *buffer, int capacity)
{
    int length = (int)strlen(g_clipboard);
    if (length == 0 || capacity <= 0) return 0;
    snprintf(buffer, (size_t)capacity, "%s", g_clipboard);
    return length;
}
static int clip_set(const char *text)
{
    snprintf(g_clipboard, sizeof(g_clipboard), "%s", text);
    return 0;
}
static const struct sxgui_host g_host = {0, clip_get, clip_set};

static struct sxgui_context g_ctx;

static void key(unsigned int code, int ascii, unsigned int modifiers)
{
    struct savanxp_input_event event = {SAVANXP_INPUT_EVENT_KEY_DOWN, code, ascii, modifiers};
    sxgui_handle_key(&g_ctx, &event);
}
static void type(const char *text)
{
    for (; *text != '\0'; ++text)
    {
        if (*text == '\n') key(SAVANXP_KEY_ENTER, 0, 0);
        else key((unsigned char)*text, *text, 0);
    }
}
static void ctrl(int letter, unsigned int extra) { key((unsigned)letter, letter, SAVANXP_KEY_MOD_CTRL | extra); }

/* A program's colouring: "Sub" in blue wherever a line starts with it. */
static int colorize(const char *line, int length, int number, struct sxgui_text_span *spans, int max, void *user)
{
    (void)number; (void)user;
    if (max < 1 || length < 3 || memcmp(line, "Sub", 3) != 0) return 0;
    spans[0].start = 0;
    spans[0].length = 3;
    spans[0].color = 0x0000FFu;
    return 1;
}
static unsigned marks(int line, void *user)
{
    (void)user;
    return line == 1 ? SXGUI_TEXTEDIT_MARK_BREAKPOINT : line == 2 ? SXGUI_TEXTEDIT_MARK_CURRENT : 0u;
}

int main(void)
{
    static uint32_t pixels[320 * 200];
    struct savanxp_fb_info info = {320, 200, 320 * 4, 32, sizeof(pixels)};
    struct sxgui_widget widgets[1];
    struct sxgui_widget *w = &widgets[0];
    char fixed[8] = "";
    char big[3000];
    int index;

    sxgui_set_host(&g_host);

    /* A fixed buffer keeps its old behaviour: it stops at capacity, no undo. */
    widgets[0] = sxgui_textedit(sx_rect_make(0, 0, 300, 180), fixed, (int)sizeof(fixed));
    sxgui_context_init(&g_ctx, pixels, &info, widgets, 1);
    sxgui_focus(&g_ctx, 0);
    type("abcdefghij");
    CHECK(strcmp(fixed, "abcdefg") == 0);
    CHECK(!sxgui_textedit_can_undo(w));
    ctrl('z', 0);
    CHECK(strcmp(fixed, "abcdefg") == 0);

    /* A document: grows from its initial text. */
    CHECK(sxgui_textedit_document(w, "Sub Main\n") == 0);
    CHECK(w->edit_buffer != fixed && strcmp(w->edit_buffer, "Sub Main\n") == 0);
    CHECK(w->modified == 0 && w->caret == 0);
    w->caret = 9;
    for (index = 0; index < (int)sizeof(big) - 1; ++index) big[index] = (char)('a' + index % 26);
    big[sizeof(big) - 1] = '\0';
    type(big);
    CHECK((int)strlen(w->edit_buffer) == 9 + (int)sizeof(big) - 1);
    CHECK(w->edit_capacity > (int)sizeof(big));
    CHECK(w->modified == 1);
    /* The whole run of typing is one step. */
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n") == 0);
    CHECK(w->caret == 9);
    CHECK(!sxgui_textedit_can_undo(w) && sxgui_textedit_can_redo(w));
    ctrl('y', 0);
    CHECK((int)strlen(w->edit_buffer) == 9 + (int)sizeof(big) - 1);
    CHECK(sxgui_textedit_undo(w) == 1 && strcmp(w->edit_buffer, "Sub Main\n") == 0);

    /* Enter closes the run: each line undoes on its own. */
    type("  x = 1\n  y = 2");
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x = 1\n  y = 2") == 0);
    CHECK(!sxgui_textedit_can_redo(w)); /* a new edit drops what was undone */
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x = 1\n") == 0);
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x = 1") == 0);
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n") == 0);
    ctrl('Z', SAVANXP_KEY_MOD_SHIFT); /* Ctrl+Shift+Z redoes */
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x = 1") == 0);

    /* A run of Backspace is one step, and so is a run of Delete. */
    key(SAVANXP_KEY_BACKSPACE, 0, 0);
    key(SAVANXP_KEY_BACKSPACE, 0, 0);
    key(SAVANXP_KEY_BACKSPACE, 0, 0);
    key(SAVANXP_KEY_BACKSPACE, 0, 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x") == 0);
    w->caret = 0;
    key(SAVANXP_KEY_DELETE, 0, 0);
    key(SAVANXP_KEY_DELETE, 0, 0);
    key(SAVANXP_KEY_DELETE, 0, 0);
    key(SAVANXP_KEY_DELETE, 0, 0);
    CHECK(strcmp(w->edit_buffer, "Main\n  x") == 0);
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x") == 0 && w->caret == 4);
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x = 1") == 0);

    /* Typing over a selection undoes as one step: back to the selected text. */
    w->sel_anchor = 0;
    w->caret = 3;
    type("Function");
    CHECK(strcmp(w->edit_buffer, "Function Main\n  x = 1") == 0);
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n  x = 1") == 0);

    /* Cut and paste are steps of their own, and a paste grows the buffer. */
    w->sel_anchor = 0;
    w->caret = 4;
    ctrl('x', 0);
    CHECK(strcmp(g_clipboard, "Sub ") == 0 && strcmp(w->edit_buffer, "Main\n  x = 1") == 0);
    w->caret = (int)strlen(w->edit_buffer);
    ctrl('v', 0);
    CHECK(strcmp(w->edit_buffer, "Main\n  x = 1Sub ") == 0);
    CHECK(sxgui_textedit_undo(w) && strcmp(w->edit_buffer, "Main\n  x = 1") == 0);
    CHECK(sxgui_textedit_undo(w) && strcmp(w->edit_buffer, "Sub Main\n  x = 1") == 0);
    CHECK(sxgui_textedit_redo(w) && strcmp(w->edit_buffer, "Main\n  x = 1") == 0);

    /* Loading another document empties the history. */
    CHECK(sxgui_textedit_document(w, 0) == 0);
    CHECK(w->edit_buffer[0] == '\0' && !sxgui_textedit_can_undo(w) && !sxgui_textedit_can_redo(w));

    /* The history is bounded: past the limit the oldest steps are forgotten,
     * and what is kept still undoes correctly. */
    for (index = 0; index < 5000; ++index)
    {
        type("x\n");
    }
    CHECK((int)strlen(w->edit_buffer) == 10000);
    for (index = 0; sxgui_textedit_undo(w); ++index)
    {
    }
    CHECK(index > 0 && index < 10000);
    CHECK((int)strlen(w->edit_buffer) == 10000 - index);

    /* The code editor's options. AUTO_INDENT: Enter repeats the blanks, and
     * one undo takes the line break and its indent together. */
    CHECK(sxgui_textedit_document(w, "Sub Main\n    x = 1\nEnd Sub") == 0);
    w->edit_flags = SXGUI_TEXTEDIT_LINE_NUMBERS | SXGUI_TEXTEDIT_AUTO_INDENT;
    w->caret = 18; /* end of "    x = 1" */
    type("\ny = 2");
    CHECK(strcmp(w->edit_buffer, "Sub Main\n    x = 1\n    y = 2\nEnd Sub") == 0);
    ctrl('z', 0);
    ctrl('z', 0);
    CHECK(strcmp(w->edit_buffer, "Sub Main\n    x = 1\nEnd Sub") == 0);

    /* Gutter, marks and colour, on the painted pixels: a red breakpoint in
     * the gutter on line 2, "Sub" in blue on line 1, line 3 tinted as the
     * current one, and the text pushed right of the gutter. */
    w->edit_colorize = colorize;
    w->edit_marks = marks;
    sxgui_paint_content(&g_ctx);
    {
        int blue_y = -1, red_y = -1, red_x = 320, tint_y = -1, text_x = 320, x, y;
        for (y = 0; y < 180; ++y)
        {
            for (x = 0; x < 300; ++x)
            {
                uint32_t p = pixels[y * 320 + x] & 0xFFFFFFu;
                if (p == 0x0000FFu && blue_y < 0) blue_y = y;
                if (p == 0xC00000u) { if (red_y < 0) red_y = y; if (x < red_x) red_x = x; }
                if (p == 0xFFFFA0u && tint_y < 0) tint_y = y;
                if (p == 0x000000u && y > 4 && y < 14 && x > 2 && x < text_x) text_x = x; /* line 1 only: the arrow is black too */
            }
        }
        CHECK(blue_y >= 0 && red_y > blue_y && tint_y > red_y);
        CHECK(red_x < 16);
        CHECK(text_x > 30); /* past the marks and three digits of numbers */
        /* The line under a point, and whether it is on the mark column. */
        {
            int in_marks = 0;
            CHECK(sxgui_textedit_line_at(w, 5, red_y, &in_marks) == 1 && in_marks);
            CHECK(sxgui_textedit_line_at(w, 60, blue_y, &in_marks) == 0 && !in_marks);
            CHECK(sxgui_textedit_line_at(w, 60, 179, NULL) == -1);
            CHECK(sxgui_textedit_line_at(w, 400, blue_y, NULL) == -1);
        }
    }
    w->edit_colorize = 0;
    w->edit_marks = 0;
    w->edit_flags = 0;

    /* A program rewriting part of the document: one step of undo, and the
     * caret moved where the program says. */
    CHECK(sxgui_textedit_document(w, "Version = \"1.0\"\nKind = Console") == 0);
    CHECK(sxgui_textedit_replace(w, 10, 15, "\"2.0\"") == 1);
    CHECK(strcmp(w->edit_buffer, "Version = \"2.0\"\nKind = Console") == 0 && w->caret == 15 && w->modified);
    CHECK(sxgui_textedit_undo(w) && strcmp(w->edit_buffer, "Version = \"1.0\"\nKind = Console") == 0);
    CHECK(sxgui_textedit_redo(w) && strcmp(w->edit_buffer, "Version = \"2.0\"\nKind = Console") == 0);
    CHECK(sxgui_textedit_replace(w, 15, 99, 0) == 1 && strcmp(w->edit_buffer, "Version = \"2.0\"") == 0);
    sxgui_textedit_set_caret(w, 1000);
    CHECK(w->caret == 15 && w->sel_anchor == -1);

    /* A character beyond ASCII arrives as its code point and is stored as
     * UTF-8; the caret and the edits move over it whole. */
    CHECK(sxgui_textedit_document(w, "") == 0);
    key(0xf1, 0xf1, 0);              /* n with tilde */
    key('o', 'o', 0);
    key(0x20ac, 0x20ac, 0);          /* euro sign, three bytes */
    CHECK(strcmp(w->edit_buffer, "\xc3\xb1o\xe2\x82\xac") == 0 && w->caret == 6);
    key(SAVANXP_KEY_LEFT, 0, 0);
    CHECK(w->caret == 3);
    key(SAVANXP_KEY_LEFT, 0, 0);
    key(SAVANXP_KEY_LEFT, 0, 0);
    CHECK(w->caret == 0);
    key(SAVANXP_KEY_RIGHT, 0, 0);
    CHECK(w->caret == 2);
    key(SAVANXP_KEY_DELETE, 0, 0);
    CHECK(strcmp(w->edit_buffer, "\xc3\xb1\xe2\x82\xac") == 0 && w->caret == 2);
    key(SAVANXP_KEY_DELETE, 0, 0);
    CHECK(strcmp(w->edit_buffer, "\xc3\xb1") == 0);
    key(SAVANXP_KEY_BACKSPACE, 0, 0);
    CHECK(strcmp(w->edit_buffer, "") == 0 && w->caret == 0);
    key(0x7f, 0x7f, 0);              /* DEL is not text */
    key(0x85, 0x85, 0);              /* nor is a C1 control */
    CHECK(strcmp(w->edit_buffer, "") == 0);
    /* Up and down keep the byte column only as far as a character boundary. */
    CHECK(sxgui_textedit_document(w, "\xc3\xa1\xc3\xa9\nab") == 0);
    w->caret = 5 + 1;                /* after the 'a' of the second line */
    key(SAVANXP_KEY_UP, 0, 0);
    CHECK(w->caret == 0);
    w->caret = 5 + 2;
    key(SAVANXP_KEY_UP, 0, 0);
    CHECK(w->caret == 2);

    sxgui_textedit_release(w);
    CHECK(w->edit_state == 0 && w->edit_buffer == 0);

    /* A single-line field does the same. */
    {
        char line[6] = "";
        struct sxgui_widget field[1];
        field[0] = sxgui_textfield(sx_rect_make(0, 0, 200, 22), line, (int)sizeof(line));
        sxgui_context_init(&g_ctx, pixels, &info, field, 1);
        sxgui_focus(&g_ctx, 0);
        key(0xe1, 0xe1, 0);          /* a with acute */
        key('b', 'b', 0);
        CHECK(strcmp(line, "\xc3\xa1" "b") == 0 && field[0].caret == 3);
        key(SAVANXP_KEY_LEFT, 0, 0);
        key(SAVANXP_KEY_LEFT, 0, 0);
        CHECK(field[0].caret == 0);
        key(SAVANXP_KEY_DELETE, 0, 0);
        CHECK(strcmp(line, "b") == 0);
        key(SAVANXP_KEY_END, 0, 0);
        key(0x20ac, 0x20ac, 0);
        key(0x20ac, 0x20ac, 0);      /* would not fit: 1 + 3 + 3 + NUL > 6 */
        CHECK(strcmp(line, "b\xe2\x82\xac") == 0);
        key(SAVANXP_KEY_BACKSPACE, 0, 0);
        CHECK(strcmp(line, "b") == 0 && field[0].caret == 1);
    }

    if (failures) return 1;
    puts("SXGUI TEXTEDIT TEST PASS");
    return 0;
}
