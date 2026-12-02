/* What Savan BASIC's editor offers at the caret (system/sxbide/complete.c):
 * a two-file project in text, and the list at chosen places of it. */
#include <stdio.h>
#include <string.h>

#include "complete.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static const char g_form[] =
    "SxBASIC Form 1\n"
    "\n"
    "Begin Form MainForm\n"
    "    Text = \"Readings\"\n"
    "    Begin ListBox ReadingsList\n"
    "        Width = 120\n"
    "    End\n"
    "    Begin Menu FileMenu\n"
    "        Begin MenuItem FileExit\n"
    "            Text = \"Exit\"\n"
    "        End\n"
    "    End\n"
    "    Begin Button AddButton\n"
    "        Text = \"Add\"\n"
    "    End\n"
    "End\n"
    "\n"
    "Public Accepted As Boolean\n"
    "Dim readingCount As Integer, total As Double\n"
    "\n"
    "Private Sub AddButton_Click()\n"
    "    Dim celsius As Double = Conversions.Parse(\"1, 2\")\n"
    "    ReadingsList.\n"
    "    Me.AddButton.\n"
    "    Print \"say Me.\"\n"
    "    ' a comment Me.\n"
    "    x = 12.\n"
    "End Sub\n"
    "\n"
    "Public Function Average(values() As Double, ByRef count As Integer) As Double\n"
    "    For Each v In values\n"
    "        \n"
    "    Next\n"
    "End Function\n"
    "Unknown.\n";

static const char g_module[] =
    "' The conversions.\n"
    "Public Const Freezing = 32\n"
    "Private Const Scale = 1.8\n"
    "Dim cache As String\n"
    "\n"
    "Function Parse(text As String) As Double\n"
    "    Dim inner As Integer\n"
    "    Return CDbl(text)\n"
    "End Function\n"
    "\n"
    "Private Sub Helper()\n"
    "End Sub\n";

static struct ide_completion g_out;

static int has(const char *name)
{
    for (int i = 0; i < g_out.count; i++) {
        if (strcmp(g_out.items[i], name) == 0) return 1;
    }
    return 0;
}

/* The caret right after the first `marker` in a file's text. */
static int after(const char *text, const char *marker)
{
    const char *at = strstr(text, marker);
    return at ? (int)(at - text) + (int)strlen(marker) : -1;
}

int main(void)
{
    const struct ide_source sources[] = {
        {"MainForm.sbf", g_form, 1},
        {"lib/Conversions.bas", g_module, 0},
    };
    const int count = 2;

    /* A control's members: what code reads, writes and calls, not what only
     * the form file sets. */
    CHECK(ide_complete(sources, count, 0, after(g_form, "    ReadingsList."), &g_out) > 0);
    CHECK(g_out.member == 1);
    CHECK(g_out.start == after(g_form, "    ReadingsList."));
    CHECK(has("AddItem") && has("ListCount") && has("ListIndex") && has("Clear") && has("Visible"));
    CHECK(!has("Interval") && !has("Default") && !has("Show"));

    /* Sorted, case not mattering. */
    for (int i = 1; i < g_out.count; i++) {
        char a[64], b[64];
        int k;
        for (k = 0; g_out.items[i - 1][k] && k < 63; k++) a[k] = (char)(g_out.items[i - 1][k] | 0x20);
        a[k] = 0;
        for (k = 0; g_out.items[i][k] && k < 63; k++) b[k] = (char)(g_out.items[i][k] | 0x20);
        b[k] = 0;
        CHECK(strcmp(a, b) < 0);
    }

    /* Through the form: Me.Control. */
    CHECK(ide_complete(sources, count, 0, after(g_form, "Me.AddButton."), &g_out) > 0);
    CHECK(has("Text") && has("SetFocus") && !has("AddItem") && !has("Cancel"));

    /* The form itself: its controls, menus too, its members and its Public
     * names, from inside it and from a module. */
    CHECK(ide_complete(sources, count, 0, after(g_form, "Me."), &g_out) > 0);
    CHECK(has("ReadingsList") && has("FileExit") && has("AddButton"));
    CHECK(has("Show") && has("ShowModal") && has("Hide") && has("Text") && has("Width"));
    CHECK(has("Accepted") && has("Average"));
    CHECK(!has("readingCount") && !has("AddButton_Click") && !has("Resizable"));

    /* A module's Public names. */
    CHECK(ide_complete(sources, count, 0, after(g_form, "Conversions."), &g_out) > 0);
    CHECK(has("Parse") && has("Freezing"));
    CHECK(!has("Scale") && !has("cache") && !has("Helper") && !has("inner"));

    /* Everything a procedure's line sees. */
    CHECK(ide_complete(sources, count, 0, after(g_form, "Dim celsius"), &g_out) > 0);
    CHECK(g_out.member == 0);
    CHECK(g_out.start == after(g_form, "    Dim ")); /* the word being typed */
    CHECK(has("Dim") && has("End") && has("Me") && !has("Rem")); /* the language's words */
    CHECK(has("Len") && has("MsgBox") && has("mbYesNo") && has("NewLine")); /* built in */
    CHECK(has("MainForm") && has("Conversions")); /* the forms and modules */
    CHECK(has("ReadingsList") && has("readingCount") && has("total") && has("Accepted")); /* this file */
    CHECK(has("AddButton_Click") && has("Average"));
    CHECK(has("celsius")); /* this procedure's own */
    CHECK(has("Parse") && has("Freezing")); /* other modules' Public names */
    CHECK(!has("values") && !has("count") && !has("v")); /* another procedure's */
    CHECK(!has("Scale") && !has("cache") && !has("Helper") && !has("inner"));

    /* Parameters and For's variable inside theirs. */
    CHECK(ide_complete(sources, count, 0, after(g_form, "In values\n        "), &g_out) > 0);
    CHECK(has("values") && has("count") && has("v") && !has("celsius"));

    /* Inside a module, its own Private names too. */
    CHECK(ide_complete(sources, count, 1, after(g_module, "    Return "), &g_out) > 0);
    CHECK(has("Scale") && has("cache") && has("Helper") && has("inner") && has("text") && has("Parse"));
    CHECK(has("MainForm") && !has("Accepted") && !has("ReadingsList"));

    /* Nothing in a string, a comment, a number, the form's block, or after
     * an unknown name. */
    CHECK(ide_complete(sources, count, 0, after(g_form, "say Me."), &g_out) == 0);
    CHECK(ide_complete(sources, count, 0, after(g_form, "comment Me."), &g_out) == 0);
    CHECK(ide_complete(sources, count, 1, after(g_module, "' The con"), &g_out) == 0);
    CHECK(ide_complete(sources, count, 0, after(g_form, "x = 12."), &g_out) == 0);
    CHECK(ide_complete(sources, count, 0, after(g_form, "x = 1"), &g_out) == 0);
    CHECK(ide_complete(sources, count, 0, after(g_form, "Begin ListBox Readings"), &g_out) == 0);
    CHECK(ide_complete(sources, count, 0, after(g_form, "Unknown."), &g_out) == 0);
    CHECK(ide_complete(sources, count, 0, -1, &g_out) == 0);
    CHECK(ide_complete(sources, count, 5, 0, &g_out) == 0);

    if (failures == 0) printf("sxbide complete test: OK\n");
    return failures == 0 ? 0 : 1;
}
