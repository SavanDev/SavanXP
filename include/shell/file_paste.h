#pragma once

/*
 * What Cut, Copy, Paste and a drop of files share between the programs that
 * do them: Files and the desktop (docs/desktop/FILES.md, "Cut, Copy and
 * Paste"; docs/desktop/DRAG_AND_DROP.md).
 *
 * The formats: a file travels as its file:// URI in text/uri-list (RFC 2483,
 * one per CRLF-ended line), its path as plain text, and
 * FILE_PASTE_DROP_EFFECT saying "copy" or "move" (Windows' Preferred
 * DropEffect). The rules: where a paste of one file into a folder puts it
 * (file_paste_plan), and what its refusals say (file_paste_describe).
 *
 * Plain logic: no system call except through file_copy_free_name, which asks
 * the copy engine's I/O.
 */

#include "shell/file_copy.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FILE_PASTE_DROP_EFFECT "application/x-savanxp-drop-effect"
/* The longest URI of a path: every byte %XX, and the scheme. */
#define FILE_PASTE_URI_CAPACITY (FILE_COPY_PATH_CAPACITY * 3 + 16)
/* A list naming one file: its URI and CRLF. */
#define FILE_PASTE_LIST_CAPACITY (FILE_PASTE_URI_CAPACITY + 2)

/* `path` as a file:// URI: the unreserved characters and '/' as they are,
 * every other byte %XX (RFC 3986). 0, or -1 when it does not fit. */
int file_paste_uri_from_path(const char *path, char *uri, size_t capacity);

/* The path of a file:// URI of `length` bytes: an empty host or
 * "localhost", %XX decoded. Another scheme or host, %00, or a relative path
 * is refused. 0, or -1. */
int file_paste_path_from_uri(const char *uri, size_t length, char *path, size_t capacity);

/* A text/uri-list naming `path` alone. Its length, or -1. */
int file_paste_list_from_path(const char *path, char *list, size_t capacity);

/* The one path a text/uri-list names, comment lines skipped. 1 with a path,
 * 0 when it names none, -1 when it names several or a URI this cannot read. */
int file_paste_path_from_list(const char *list, size_t length, char *path, size_t capacity);

/* 1 when a drop effect's bytes say "move". */
int file_paste_effect_is_move(const char *effect, size_t length);

/* The last component of `path`; "/" for the root. */
const char *file_paste_base_name(const char *path);

/* The folder `path` is in; "/" for the root and what is directly in it. */
void file_paste_parent(const char *path, char *out, size_t capacity);

enum file_paste_plan_result
{
    FILE_PASTE_GO = 0,
    /* A move into the folder it is already in: nothing to do. */
    FILE_PASTE_ALREADY_THERE = 1,
    /* A copy found no free name ("Copy (99) of ..." taken). */
    FILE_PASTE_NO_FREE_NAME = 2,
    FILE_PASTE_TOO_LONG = 3,
};

/* Where a paste of `source` into `folder` goes: the name it gets and the
 * path. A copy takes a free name (its own, else "Copy of ...", as
 * file_copy_free_name); a move keeps its own, and the copy engine refuses
 * it when the name is taken. Then file_copy_begin(source, target,
 * move ? FILE_COPY_MOVE : 0) runs it. */
int file_paste_plan(const char *source, const char *folder, int move, char *name, size_t name_capacity,
                    char *target, size_t target_capacity);

/* What to tell the person when file_copy_begin refused a paste of
 * `source_name` as `name` with `result` (-errno): into itself, a name
 * already taken, or the error. */
void file_paste_describe(int result, int move, const char *source_name, const char *name, char *out,
                         size_t capacity);

#ifdef __cplusplus
}
#endif
