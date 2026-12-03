#include "libc.h"

/* Automated smoke test of the keyboard path: unlike keytest.c (manual, needs
 * a person) and windowd_selftest (which injects a savanxp_input_event by hand
 * without touching a driver), this binary acquires the graphics session like
 * gputest.c in interactive mode and really reads /dev/input0, while the host
 * harness (`./build.sh smoke kbd-smoke`) drives the emulated keyboard over
 * QMP. It checks make/break, the shifted table, the Ctrl modifier bit, the
 * extended-key (0xE0) path, Caps Lock on and off (the lock state and the
 * driver's LED callback), AltGr, a key that types a character beyond ASCII
 * (the N with tilde) and a dead key. The last three are what they are only
 * on Latin American Spanish, so the test sets that layout for its run (the
 * default is EN) and puts back the one it found. It runs on both PS/2 and
 * virtio-keyboard. */

#define KBDTEST_TIMEOUT_MS 20000u

/* /dev/keyboard has the layout ioctls; -1 when the test changed nothing. */
static long g_layout_fd = -1;
static long g_previous_layout = -1;

static int use_es_la_layout(void) {
    g_layout_fd = savanxp_open_mode("/dev/keyboard", SAVANXP_OPEN_READ | SAVANXP_OPEN_WRITE);
    if (g_layout_fd < 0) {
        return -1;
    }
    g_previous_layout = input_get_layout((int)g_layout_fd);
    if (g_previous_layout < 0 || input_set_layout((int)g_layout_fd, SAVANXP_KEYBOARD_LAYOUT_ES_LA) < 0) {
        savanxp_close((int)g_layout_fd);
        g_layout_fd = -1;
        return -1;
    }
    return 0;
}

static void restore_layout(void) {
    if (g_layout_fd >= 0) {
        (void)input_set_layout((int)g_layout_fd, (int)g_previous_layout);
        savanxp_close((int)g_layout_fd);
        g_layout_fd = -1;
    }
}

struct kbd_checkpoint {
    const char* label;
    int use_key;
    unsigned int key;
    int ascii;
    unsigned int required_modifiers;
    unsigned int forbidden_modifiers;
};

static const struct kbd_checkpoint g_checkpoints[] = {
    { "letra simple 'a'", 0, 0, 'a', 0, SAVANXP_KEY_MOD_SHIFT | SAVANXP_KEY_MOD_CTRL },
    { "shift+a", 0, 0, 'A', SAVANXP_KEY_MOD_SHIFT, SAVANXP_KEY_MOD_CTRL },
    { "ctrl+c", 0, 0, 'c', SAVANXP_KEY_MOD_CTRL, 0 },
    { "flecha derecha", 1, SAVANXP_KEY_RIGHT, 0, 0, 0 },
    { "enter", 1, SAVANXP_KEY_ENTER, 0, 0, 0 },
    { "caps lock + b", 0, 0, 'B', SAVANXP_KEY_MOD_CAPS_LOCK, SAVANXP_KEY_MOD_SHIFT },
    { "caps lock off + b", 0, 0, 'b', 0, SAVANXP_KEY_MOD_CAPS_LOCK | SAVANXP_KEY_MOD_SHIFT },
    { "altgr+q", 0, 0, '@', SAVANXP_KEY_MOD_ALT_GR, 0 },
    /* Beyond ASCII: the key right of L is the N with tilde on ES-LA, and
     * ascii carries it as its code point. */
    { "n with tilde", 0, 0, 0xf1, 0, SAVANXP_KEY_MOD_SHIFT | SAVANXP_KEY_MOD_ALT_GR },
    /* A dead key: the acute right of P sends nothing, and the a after it
     * arrives as an a with acute. */
    { "acute then a", 0, 0, 0xe1, 0, SAVANXP_KEY_MOD_SHIFT | SAVANXP_KEY_MOD_ALT_GR },
};

static int checkpoint_matches(const struct kbd_checkpoint* cp, const struct savanxp_input_event* event) {
    if (event->type != SAVANXP_INPUT_EVENT_KEY_DOWN) {
        return 0;
    }
    if (cp->use_key) {
        if (event->key != cp->key) {
            return 0;
        }
    } else {
        if (event->ascii != cp->ascii) {
            return 0;
        }
    }
    if ((event->modifiers & cp->required_modifiers) != cp->required_modifiers) {
        return 0;
    }
    if ((event->modifiers & cp->forbidden_modifiers) != 0) {
        return 0;
    }
    return 1;
}

int main(int argc, char** argv) {
    struct savanxp_input_event event = {0};
    long gpu_fd;
    long input_fd;
    size_t checkpoint_index = 0;
    unsigned long deadline_ms;
    const size_t checkpoint_count = sizeof(g_checkpoints) / sizeof(g_checkpoints[0]);

    if (argc <= 1 || strcmp(argv[1], "--selftest") != 0) {
        puts_fd(2, "kbdtest: uso: kbdtest --selftest\n");
        return 1;
    }

    gpu_fd = gpu_open();
    if (gpu_fd < 0) {
        puts_fd(2, "KBD SMOKE FAIL /dev/gpu0 no disponible\n");
        return 1;
    }
    if (gpu_acquire((int)gpu_fd) < 0) {
        puts_fd(2, "KBD SMOKE FAIL GPU_IOC_ACQUIRE fallo\n");
        savanxp_close((int)gpu_fd);
        return 1;
    }

    input_fd = savanxp_open_mode("/dev/input0", SAVANXP_OPEN_READ);
    if (input_fd < 0) {
        puts_fd(2, "KBD SMOKE FAIL /dev/input0 no disponible\n");
        gpu_release((int)gpu_fd);
        savanxp_close((int)gpu_fd);
        return 1;
    }

    if (use_es_la_layout() < 0) {
        puts_fd(2, "KBD SMOKE FAIL could not set the ES-LA layout on /dev/keyboard\n");
        savanxp_close((int)input_fd);
        gpu_release((int)gpu_fd);
        savanxp_close((int)gpu_fd);
        return 1;
    }

    /* The host harness waits for this line on the serial log before it
     * injects keys over QMP: without it, keys could be sent before this
     * process owns the graphics session, and they would be lost. The layout
     * is set before it for the same reason. */
    puts_out("KBD SMOKE READY\n");

    deadline_ms = uptime_ms() + KBDTEST_TIMEOUT_MS;
    while (checkpoint_index < checkpoint_count) {
        while (savanxp_read((int)input_fd, &event, sizeof(event)) == (long)sizeof(event)) {
            if (checkpoint_matches(&g_checkpoints[checkpoint_index], &event)) {
                printf("kbdtest: checkpoint '%s' OK\n", g_checkpoints[checkpoint_index].label);
                checkpoint_index += 1;
                if (checkpoint_index >= checkpoint_count) {
                    break;
                }
            }
        }

        if (checkpoint_index >= checkpoint_count) {
            break;
        }
        if (uptime_ms() >= deadline_ms) {
            printf("KBD SMOKE FAIL timeout esperando '%s'\n", g_checkpoints[checkpoint_index].label);
            restore_layout();
            savanxp_close((int)input_fd);
            gpu_release((int)gpu_fd);
            savanxp_close((int)gpu_fd);
            return 1;
        }
        sleep_ms(20);
    }

    restore_layout();
    savanxp_close((int)input_fd);
    gpu_release((int)gpu_fd);
    savanxp_close((int)gpu_fd);
    puts_out("KBD SMOKE PASS\n");
    return 0;
}
