/* The completion list of SXGUI_TEXTEDIT: what it shows as the word grows,
 * the keys and clicks that move through it and choose an item, and when it
 * closes by itself. Keys and pointer go in through the toolkit's handlers, as
 * a window's would. */
#include <stdio.h>
#include <string.h>
#include "sxgfx/sxgui.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static struct sxgui_context g_ctx;
static struct sxgui_widget g_widgets[1];
static int g_changes;

static int key(unsigned int code, int ascii)
{
    struct savanxp_input_event event = {SAVANXP_INPUT_EVENT_KEY_DOWN, code, ascii, 0};
    return sxgui_handle_key(&g_ctx, &event);
}
static void type(const char *text)
{
    for (; *text != '\0'; ++text) key((unsigned char)*text, *text);
}
static void press(int x, int y)
{
    struct savanxp_gui_pointer_event down = {x, y, 0, SAVANXP_MOUSE_BUTTON_LEFT};
    struct savanxp_gui_pointer_event up = {x, y, 0, 0};
    sxgui_handle_pointer(&g_ctx, &down);
    sxgui_handle_pointer(&g_ctx, &up);
}
static void wheel(int x, int y, int ticks)
{
    struct savanxp_gui_pointer_event event = {x, y, ticks, 0};
    sxgui_handle_pointer(&g_ctx, &event);
}
static void on_change(struct sxgui_widget *widget, void *user)
{
    (void)user;
    if (widget->action == SXGUI_ACTION_CHANGE) ++g_changes;
}
static const char *text(void) { return g_widgets[0].edit_buffer; }
static const char *selected(const char *const *items)
{
    int at = sxgui_completion_selected(&g_ctx);
    return at >= 0 ? items[at] : "";
}
/* A fresh editor holding `document`, with the caret at its end. */
static void reset(const char *document)
{
    sxgui_completion_close(&g_ctx);
    (void)sxgui_textedit_document(&g_widgets[0], document);
    sxgui_textedit_set_caret(&g_widgets[0], (int)strlen(document));
    sxgui_focus(&g_ctx, 0);
    g_changes = 0;
}

int main(void)
{
    static uint32_t pixels[320 * 200];
    struct savanxp_fb_info info = {320, 200, 320 * 4, 32, sizeof(pixels)};
    static const char *const members[] = {"AddItem", "Clear", "Enabled", "Text", "Top", "Visible"};
    static const char *const many[] = {"a00", "a01", "a02", "a03", "a04", "a05", "a06", "a07", "a08", "a09",
                                       "a10", "a11", "a12", "a13", "a14", "a15", "a16", "a17", "a18", "a19"};
    const int member_count = (int)(sizeof(members) / sizeof(members[0]));
    struct sx_rect rect;

    g_widgets[0] = sxgui_textedit(sx_rect_make(0, 0, 300, 180), NULL, 0);
    g_widgets[0].on_action = on_change;
    sxgui_context_init(&g_ctx, pixels, &info, g_widgets, 1);
    CHECK(!sxgui_completion_active(&g_ctx));
    CHECK(sxgui_completion_selected(&g_ctx) == -1);

    /* It opens on every item, the first selected, under the word. */
    reset("Text1.");
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    CHECK(sxgui_completion_active(&g_ctx));
    CHECK(strcmp(selected(members), "AddItem") == 0);
    rect = g_ctx.completion_rect;
    CHECK(rect.height > 0 && rect.y >= 0);
    sxgui_paint(&g_ctx);
    CHECK(sxgui_completion_active(&g_ctx));

    /* Typing narrows it; the arrows move among what is shown. */
    type("t");
    CHECK(strcmp(text(), "Text1.t") == 0);
    CHECK(strcmp(selected(members), "Text") == 0);
    CHECK(key(SAVANXP_KEY_DOWN, 0) == 1);
    CHECK(strcmp(selected(members), "Top") == 0);
    CHECK(key(SAVANXP_KEY_DOWN, 0) == 1);
    CHECK(strcmp(selected(members), "Top") == 0);
    CHECK(key(SAVANXP_KEY_UP, 0) == 1);
    CHECK(strcmp(selected(members), "Text") == 0);
    type("o");
    CHECK(strcmp(selected(members), "Top") == 0);

    /* Enter puts the item in, in its own case, as one step of undo. */
    CHECK(key(SAVANXP_KEY_ENTER, 0) == 1);
    CHECK(strcmp(text(), "Text1.Top") == 0);
    CHECK(!sxgui_completion_active(&g_ctx));
    CHECK(g_changes >= 1);
    CHECK(g_widgets[0].modified);
    CHECK(sxgui_textedit_undo(&g_widgets[0]) == 1);
    CHECK(strcmp(text(), "Text1.to") == 0);

    /* The word spelled in full selects that item over a longer one. */
    reset("x = ");
    CHECK(sxgui_completion_open(&g_ctx, 0, 4, members, member_count) == 1);
    type("TEXT");
    CHECK(strcmp(selected(members), "Text") == 0);

    /* Esc closes it and types nothing. */
    reset("Text1.");
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    CHECK(key(SAVANXP_KEY_ESC, 27) == 1);
    CHECK(!sxgui_completion_active(&g_ctx));
    CHECK(strcmp(text(), "Text1.") == 0);

    /* A character that cannot be in a name closes it and is typed. */
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    type("Cl(");
    CHECK(!sxgui_completion_active(&g_ctx));
    CHECK(strcmp(text(), "Text1.Cl(") == 0);

    /* So does a word nothing begins with, and going back past the start. */
    reset("Text1.");
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    type("z");
    CHECK(!sxgui_completion_active(&g_ctx));
    reset("Text1.");
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    key(SAVANXP_KEY_BACKSPACE, 8);
    CHECK(!sxgui_completion_active(&g_ctx));
    CHECK(strcmp(text(), "Text1") == 0);

    /* Nothing to offer: it does not open at all. */
    reset("Text1.q");
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 0);
    CHECK(!sxgui_completion_active(&g_ctx));

    /* Tab takes the whole word, the part after the caret too. */
    reset("Text1.Visxyz = 1");
    sxgui_textedit_set_caret(&g_widgets[0], 9);
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    CHECK(strcmp(selected(members), "Visible") == 0);
    CHECK(key(SAVANXP_KEY_TAB, 9) == 1);
    CHECK(strcmp(text(), "Text1.Visible = 1") == 0);
    CHECK(g_widgets[0].caret == 13);

    /* Choosing what is already there changes nothing. */
    reset("Text1.Top");
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    CHECK(key(SAVANXP_KEY_ENTER, 0) == 1);
    CHECK(g_changes == 0);
    CHECK(!sxgui_textedit_can_undo(&g_widgets[0]));

    /* A click on a row chooses it. */
    reset("Text1.");
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    rect = g_ctx.completion_rect;
    /* Six rows shown: the second starts one row height below the frame. */
    press(rect.x + 10, rect.y + 1 + (rect.height - 2) / member_count + 2);
    CHECK(!sxgui_completion_active(&g_ctx));
    CHECK(strcmp(text(), "Text1.Clear") == 0);

    /* A press elsewhere closes it and still reaches the editor. */
    reset("Text1.\nsecond line");
    sxgui_textedit_set_caret(&g_widgets[0], 6);
    CHECK(sxgui_completion_open(&g_ctx, 0, 6, members, member_count) == 1);
    rect = g_ctx.completion_rect;
    press(250, 170);
    CHECK(!sxgui_completion_active(&g_ctx));
    CHECK(g_widgets[0].caret != 6);

    /* A long list shows eight rows with a scrollbar; PgDn and the wheel
     * scroll it, and the selection stays in view. */
    reset("v = ");
    CHECK(sxgui_completion_open(&g_ctx, 0, 4, many, 20) == 1);
    rect = g_ctx.completion_rect;
    CHECK(rect.width >= 120 + SXGUI_SCROLLBAR_THICKNESS);
    CHECK(key(SAVANXP_KEY_PAGE_DOWN, 0) == 1);
    CHECK(strcmp(selected(many), "a07") == 0);
    CHECK(key(SAVANXP_KEY_PAGE_DOWN, 0) == 1);
    CHECK(strcmp(selected(many), "a14") == 0);
    CHECK(g_ctx.completion_scroll == 7);
    wheel(rect.x + 10, rect.y + 10, -1);
    CHECK(g_ctx.completion_scroll == 10);
    CHECK(sxgui_completion_active(&g_ctx));
    sxgui_paint(&g_ctx);
    type("a1");
    CHECK(strcmp(selected(many), "a14") == 0);
    type("9");
    CHECK(strcmp(selected(many), "a19") == 0);

    /* Losing the focus closes it. */
    sxgui_focus(&g_ctx, -1);
    sxgui_paint(&g_ctx);
    CHECK(!sxgui_completion_active(&g_ctx));

    sxgui_textedit_release(&g_widgets[0]);
    if (failures == 0) printf("sxgui completion test: OK\n");
    return failures == 0 ? 0 : 1;
}
