#include "shell/file_paste.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The formats and the paste's rules Files and the desktop share
 * (shell/file_paste.h), over the host's files. The copy engine's I/O links
 * its POSIX side; the SavanXP calls it needs only for copying are not run. */

long savanxp_file_revision(int fd)
{
    (void)fd;
    return -ENOSYS;
}

long savanxp_rename_noreplace(const char *old_path, const char *new_path)
{
    (void)old_path;
    (void)new_path;
    return -ENOSYS;
}

long savanxp_write_if_unchanged(int fd, const void *data, size_t size, uint64_t *revision)
{
    (void)fd;
    (void)data;
    (void)size;
    (void)revision;
    return -ENOSYS;
}

long savanxp_delete_if_unchanged(const char *path, const char *witness, const uint64_t revisions[2])
{
    (void)path;
    (void)witness;
    (void)revisions;
    return -ENOSYS;
}

long savanxp_volume_flags(int fd)
{
    (void)fd;
    return -ENOSYS;
}

static void check_uris(void)
{
    char uri[FILE_PASTE_URI_CAPACITY];
    char list[FILE_PASTE_LIST_CAPACITY];
    char path[FILE_COPY_PATH_CAPACITY];
    static const char k_list[] = "# a comment\r\nfile:///users/user/My%20notes.txt\r\n";
    static const char k_two[] = "file:///a\r\nfile:///b\r\n";

    /* A path becomes a percent-encoded URI and decodes back. */
    assert(file_paste_uri_from_path("/users/user/My notes \xc3\xbc.txt", uri, sizeof(uri)) == 0);
    assert(strcmp(uri, "file:///users/user/My%20notes%20%C3%BC.txt") == 0);
    assert(file_paste_path_from_uri(uri, strlen(uri), path, sizeof(path)) == 0);
    assert(strcmp(path, "/users/user/My notes \xc3\xbc.txt") == 0);
    /* localhost is this machine; another scheme, another host and a NUL are
     * refused, and so is a URI that does not fit. */
    assert(file_paste_path_from_uri("file://localhost/tmp/a", 22, path, sizeof(path)) == 0 &&
           strcmp(path, "/tmp/a") == 0);
    assert(file_paste_path_from_uri("http://host/a", 13, path, sizeof(path)) != 0);
    assert(file_paste_path_from_uri("file:///a%00b", 13, path, sizeof(path)) != 0);
    assert(file_paste_path_from_uri("file://other/a", 14, path, sizeof(path)) != 0);
    assert(file_paste_path_from_uri("file:///abcdef", 14, path, 4) != 0);
    assert(file_paste_uri_from_path("/a b", uri, 9) != 0);
    /* A list skips its comments, names one path, and two are not taken. */
    assert(file_paste_path_from_list(k_list, sizeof(k_list) - 1, path, sizeof(path)) == 1 &&
           strcmp(path, "/users/user/My notes.txt") == 0);
    assert(file_paste_path_from_list(k_two, sizeof(k_two) - 1, path, sizeof(path)) == -1);
    assert(file_paste_path_from_list("# only\r\n", 8, path, sizeof(path)) == 0);
    /* A list made from a path reads back as that path. */
    assert(file_paste_list_from_path("/users/user/a b", list, sizeof(list)) == (int)strlen(list));
    assert(strcmp(list, "file:///users/user/a%20b\r\n") == 0);
    assert(file_paste_path_from_list(list, strlen(list), path, sizeof(path)) == 1 &&
           strcmp(path, "/users/user/a b") == 0);
    assert(file_paste_effect_is_move("move", 4) && !file_paste_effect_is_move("copy", 4) &&
           !file_paste_effect_is_move("moved", 5));
}

static void check_names(void)
{
    char parent[FILE_COPY_PATH_CAPACITY];

    assert(strcmp(file_paste_base_name("/users/user/a.txt"), "a.txt") == 0);
    assert(strcmp(file_paste_base_name("/"), "/") == 0);
    file_paste_parent("/users/user/a.txt", parent, sizeof(parent));
    assert(strcmp(parent, "/users/user") == 0);
    file_paste_parent("/users/user/Desktop/", parent, sizeof(parent));
    assert(strcmp(parent, "/users/user") == 0);
    file_paste_parent("/a", parent, sizeof(parent));
    assert(strcmp(parent, "/") == 0);
    file_paste_parent("/", parent, sizeof(parent));
    assert(strcmp(parent, "/") == 0);
}

static void touch(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    assert(fd >= 0 && close(fd) == 0);
}

static void check_plans(const char *root)
{
    char from[FILE_COPY_PATH_CAPACITY];
    char into[FILE_COPY_PATH_CAPACITY];
    char name[256];
    char target[FILE_COPY_PATH_CAPACITY];
    char text[512];

    snprintf(from, sizeof(from), "%s/from/a.txt", root);
    snprintf(into, sizeof(into), "%s/into", root);
    /* A copy keeps its name where it is free... */
    assert(file_paste_plan(from, into, 0, name, sizeof(name), target, sizeof(target)) == FILE_PASTE_GO);
    assert(strcmp(name, "a.txt") == 0 && strncmp(target, into, strlen(into)) == 0 &&
           strcmp(target + strlen(into), "/a.txt") == 0);
    /* ...and takes "Copy of" where it is not, as in its own folder. */
    snprintf(into, sizeof(into), "%s/from", root);
    assert(file_paste_plan(from, into, 0, name, sizeof(name), target, sizeof(target)) == FILE_PASTE_GO);
    assert(strcmp(name, "Copy of a.txt") == 0);
    /* A move keeps its name, and into its own folder it is already there. */
    assert(file_paste_plan(from, into, 1, name, sizeof(name), target, sizeof(target)) == FILE_PASTE_ALREADY_THERE);
    snprintf(into, sizeof(into), "%s/into", root);
    assert(file_paste_plan(from, into, 1, name, sizeof(name), target, sizeof(target)) == FILE_PASTE_GO);
    assert(strcmp(name, "a.txt") == 0);
    assert(file_paste_plan(from, into, 1, name, sizeof(name), target, 8) == FILE_PASTE_TOO_LONG);

    file_paste_describe(-EINVAL, 1, "src", "src", text, sizeof(text));
    assert(strcmp(text, "Cannot move 'src' into itself.") == 0);
    file_paste_describe(-EEXIST, 1, "a.txt", "a.txt", text, sizeof(text));
    assert(strcmp(text, "There is already an item named 'a.txt' here.") == 0);
    file_paste_describe(-ENOENT, 0, "a.txt", "a.txt", text, sizeof(text));
    assert(strncmp(text, "Cannot paste 'a.txt': ", 22) == 0);
}

int main(void)
{
    char scratch[] = "/tmp/sx-paste-XXXXXX";
    char path[FILE_COPY_PATH_CAPACITY];

    check_uris();
    check_names();
    assert(mkdtemp(scratch) != NULL);
    snprintf(path, sizeof(path), "%s/from", scratch);
    assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/into", scratch);
    assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/from/a.txt", scratch);
    touch(path);
    check_plans(scratch);
    assert(unlink(path) == 0);
    snprintf(path, sizeof(path), "%s/from", scratch);
    assert(rmdir(path) == 0);
    snprintf(path, sizeof(path), "%s/into", scratch);
    assert(rmdir(path) == 0);
    assert(rmdir(scratch) == 0);
    return 0;
}
