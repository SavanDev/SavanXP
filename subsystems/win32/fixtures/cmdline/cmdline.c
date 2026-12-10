/*
 * cmdline.exe -- What winhost makes of a SavanXP path given to a program, as
 * Files gives the document it opens (docs/userland/WIN32.md, "winhost"). It
 * writes its command line past the program name and whether the first
 * argument names a folder it can see. win32test runs it under winhost with
 * /system/win/drive_c/tests, /system and /p: the two folders arrive as C:\tests
 * and Z:\system, and the switch as it was. SavanXP's own; Windows has no such
 * paths to give it.
 */
#include <windows.h>

static void say(const char *text) {
    DWORD written = 0;
    DWORD length = 0;
    while (text[length] != 0) {
        ++length;
    }
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &written, NULL);
}

void WINAPI start(void) {
    const WCHAR *line = GetCommandLineW();
    /* Past the program name, quoted or not, and the blanks after it. */
    if (*line == '"') {
        ++line;
        while (*line != 0 && *line != '"') {
            ++line;
        }
        if (*line == '"') {
            ++line;
        }
    } else {
        while (*line > ' ') {
            ++line;
        }
    }
    while (*line == ' ' || *line == '\t') {
        ++line;
    }
    char narrow[256];
    WCHAR first[256];
    int n = 0;
    while (line[n] != 0 && n < 255) {
        narrow[n] = line[n] < 0x80u ? (char)line[n] : '?';
        ++n;
    }
    narrow[n] = 0;
    n = 0;
    while (line[n] > ' ' && n < 255) {
        first[n] = line[n];
        ++n;
    }
    first[n] = 0;
    say("cmdline: [");
    say(narrow);
    say("]\r\n");
    const DWORD attributes = GetFileAttributesW(first);
    say("cmdline: first argument is a folder: ");
    say(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? "yes" : "no");
    say("\r\n");
    ExitProcess(0);
}
