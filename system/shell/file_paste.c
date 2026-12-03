#include "shell/file_paste.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* See file_paste.h. */

int file_paste_uri_from_path(const char *path, char *uri, size_t capacity)
{
    static const char k_hex[] = "0123456789ABCDEF";
    const unsigned char *cursor = (const unsigned char *)path;
    size_t used;

    if (path == 0 || uri == 0 || capacity <= 7)
    {
        return -1;
    }
    memcpy(uri, "file://", 7);
    used = 7;
    for (; *cursor != '\0'; ++cursor)
    {
        unsigned char c = *cursor;
        int plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '.' || c == '_' || c == '~' || c == '/';

        if (used + (plain ? 1u : 3u) >= capacity)
        {
            return -1;
        }
        if (plain)
        {
            uri[used++] = (char)c;
        }
        else
        {
            uri[used++] = '%';
            uri[used++] = k_hex[c >> 4];
            uri[used++] = k_hex[c & 15u];
        }
    }
    uri[used] = '\0';
    return 0;
}

static int file_paste_hex_value(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

int file_paste_path_from_uri(const char *uri, size_t length, char *path, size_t capacity)
{
    size_t index = 7;
    size_t used = 0;

    if (uri == 0 || path == 0 || capacity == 0 || length < 8 || strncmp(uri, "file://", 7) != 0)
    {
        return -1;
    }
    if (uri[index] != '/')
    {
        if (length - index < 10 || strncmp(uri + index, "localhost/", 10) != 0)
        {
            return -1;
        }
        index += 9;
    }
    for (; index < length; ++index)
    {
        char c = uri[index];

        if (c == '%')
        {
            int high = index + 2 < length ? file_paste_hex_value(uri[index + 1]) : -1;
            int low = index + 2 < length ? file_paste_hex_value(uri[index + 2]) : -1;

            if (high < 0 || low < 0 || (high == 0 && low == 0))
            {
                return -1;
            }
            c = (char)(high * 16 + low);
            index += 2;
        }
        else if (c == '\0')
        {
            return -1;
        }
        if (used + 1 >= capacity)
        {
            return -1;
        }
        path[used++] = c;
    }
    path[used] = '\0';
    return path[0] == '/' ? 0 : -1;
}

int file_paste_list_from_path(const char *path, char *list, size_t capacity)
{
    size_t length;

    if (file_paste_uri_from_path(path, list, capacity) != 0)
    {
        return -1;
    }
    length = strlen(list);
    if (length + 3 > capacity)
    {
        return -1;
    }
    memcpy(list + length, "\r\n", 3);
    return (int)(length + 2);
}

int file_paste_path_from_list(const char *list, size_t length, char *path, size_t capacity)
{
    int found = 0;
    size_t start = 0;

    if (list == 0)
    {
        return 0;
    }
    while (start < length)
    {
        size_t end = start;
        size_t stop;

        while (end < length && list[end] != '\n')
        {
            ++end;
        }
        stop = end > start && list[end - 1] == '\r' ? end - 1 : end;
        if (stop > start && list[start] != '#')
        {
            if (found || file_paste_path_from_uri(list + start, stop - start, path, capacity) != 0)
            {
                return -1;
            }
            found = 1;
        }
        start = end + 1;
    }
    return found;
}

int file_paste_effect_is_move(const char *effect, size_t length)
{
    return effect != 0 && length == 4 && strncmp(effect, "move", 4) == 0;
}

const char *file_paste_base_name(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash == 0 ? path : slash[1] == '\0' ? "/" : slash + 1;
}

void file_paste_parent(const char *path, char *out, size_t capacity)
{
    size_t length;

    if (out == 0 || capacity == 0)
    {
        return;
    }
    snprintf(out, capacity, "%s", path != 0 ? path : "/");
    length = strlen(out);
    while (length > 1 && out[length - 1] == '/')
    {
        out[--length] = '\0';
    }
    while (length > 1 && out[length - 1] != '/')
    {
        out[--length] = '\0';
    }
    if (length > 1)
    {
        out[length - 1] = '\0';
    }
    if (out[0] != '/')
    {
        snprintf(out, capacity, "/");
    }
}

int file_paste_plan(const char *source, const char *folder, int move, char *name, size_t name_capacity,
                    char *target, size_t target_capacity)
{
    char parent[FILE_COPY_PATH_CAPACITY];
    const char *own = file_paste_base_name(source);

    file_paste_parent(source, parent, sizeof(parent));
    if (move && strcmp(parent, folder) == 0)
    {
        snprintf(name, name_capacity, "%s", own);
        return FILE_PASTE_ALREADY_THERE;
    }
    if (move)
    {
        if ((size_t)snprintf(name, name_capacity, "%s", own) >= name_capacity)
        {
            return FILE_PASTE_TOO_LONG;
        }
    }
    else if (file_copy_free_name(folder, own, name, name_capacity) != 0)
    {
        return FILE_PASTE_NO_FREE_NAME;
    }
    return file_copy_join(target, target_capacity, folder, name) == 0 ? FILE_PASTE_GO : FILE_PASTE_TOO_LONG;
}

void file_paste_describe(int result, int move, const char *source_name, const char *name, char *out,
                         size_t capacity)
{
    if (result == -EINVAL)
    {
        snprintf(out, capacity, "Cannot %s '%s' into itself.", move ? "move" : "copy", source_name);
    }
    else if (result == -EEXIST)
    {
        snprintf(out, capacity, "There is already an item named '%s' here.", name);
    }
    else
    {
        snprintf(out, capacity, "Cannot paste '%s': %s.", source_name, strerror(-result));
    }
}
