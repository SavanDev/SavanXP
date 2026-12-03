/*
 * tasklist: the windows on the desktop, one line each, for the Command
 * Prompt or a script -- what `tasklist /v` shows of a window on Windows.
 *
 *   PID  STATUS                 TITLE
 *   41   active                 Notepad - /users/user/notes.txt
 *   57   minimized,maximized    Files - /users/user
 *
 * A task is an application's main window, as on the taskbar and in Task
 * Manager's Applications tab; its id is the process's pid. The list is a
 * copy the WM hands a program with no window (sxnwm_task_list_snapshot,
 * docs/desktop/WM_SUBSYSTEM.md#the-task-list-without-a-window): a window of
 * this program's own would take the focus and be on the list it prints.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "sxn/sxn.h"
#include "sxn/sxnwm.h"

static void write_text(long fd, const char *text)
{
    (void)sxn_write(fd, text, (unsigned long)strlen(text));
}

/* The flags as words, comma-separated; "-" for none. */
static void status_text(uint32_t flags, char *out, size_t capacity)
{
    static const struct
    {
        uint32_t flag;
        const char *word;
    } words[] = {
        {SAVANXP_WM_WINDOW_FLAG_ACTIVE, "active"},
        {SAVANXP_WM_WINDOW_FLAG_MINIMIZED, "minimized"},
        {SAVANXP_WM_WINDOW_FLAG_MAXIMIZED, "maximized"},
        {SAVANXP_WM_WINDOW_FLAG_NOT_RESPONDING, "not-responding"},
    };
    size_t used = 0;
    size_t index;

    out[0] = '\0';
    for (index = 0; index < sizeof(words) / sizeof(words[0]); ++index)
    {
        if ((flags & words[index].flag) == 0u)
        {
            continue;
        }
        used += (size_t)snprintf(out + used, capacity - used, "%s%s", used != 0 ? "," : "", words[index].word);
        if (used >= capacity)
        {
            break;
        }
    }
    if (out[0] == '\0')
    {
        snprintf(out, capacity, "-");
    }
}

int main(int argc, char **argv)
{
    /* Static: over ten KiB, every entry carries its icon. */
    static struct savanxp_wm_window_list list;
    char line[160];
    char status[64];
    uint32_t index;
    long result;

    (void)argv;
    if (argc > 1)
    {
        write_text(2, "usage: tasklist\n");
        sxn_exit(2);
    }
    result = sxnwm_task_list_snapshot(&list);
    if (result < 0)
    {
        snprintf(line, sizeof(line), "tasklist: %s\n",
                 result == -SAVANXP_ENOENT ? "no desktop session" : "the window manager did not answer");
        write_text(2, line);
        sxn_exit(1);
    }
    write_text(1, "PID  STATUS                 TITLE\n");
    for (index = 0; index < list.count; ++index)
    {
        const struct savanxp_wm_window_entry *entry = &list.windows[index];
        char title[SAVANXP_WM_WINDOW_TITLE_CAPACITY];

        memcpy(title, entry->title, sizeof(title));
        title[sizeof(title) - 1] = '\0';
        status_text(entry->flags, status, sizeof(status));
        snprintf(line, sizeof(line), "%-4u %-22s %s\n", (unsigned)entry->window_id, status, title);
        write_text(1, line);
    }
    sxn_exit(0);
    return 0;
}
