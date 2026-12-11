/* L2 fixture "files": the file calls of a static program.
 *
 *   files write DIR   create DIR/l2-files.dat, check it, and leave it there
 *   files check DIR   read back what "write" left, after a restart
 *   files remove DIR  delete it
 *   files links DIR   symbolic links in DIR, made and removed again
 *   files exclusive DIR  O_CREAT | O_EXCL in DIR, its files removed again
 *
 * Covers open, read, write, writev, lseek, fstat, stat, close, short reads,
 * the end of file, and the errors ENOENT, EBADF and ENOTTY; "links" covers
 * symlink, readlink, lstat, rename and unlink of a link, ENOENT through a
 * dangling one, ELOOP and EINVAL; "exclusive" covers O_EXCL with O_CREAT on a
 * new name, an existing file, a directory and a dangling link, and without it.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <termios.h>
#include <unistd.h>

#define SIZE 10000

static int fail;

static void expect(int ok, const char *what)
{
    printf("%s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) {
        fail = 1;
    }
}

static unsigned char byte_at(int i)
{
    return (unsigned char)((i * 13 + 5) & 0xff);
}

static int check_contents(const char *path)
{
    unsigned char buf[200];
    struct stat st;
    int fd = open(path, O_RDONLY);
    expect(fd >= 0, "open for reading");
    if (fd < 0) {
        return 1;
    }
    expect(fstat(fd, &st) == 0 && st.st_size == SIZE && S_ISREG(st.st_mode), "fstat size");
    expect(lseek(fd, 5000, SEEK_SET) == 5000, "lseek set");
    int ok = read(fd, buf, 100) == 100;
    for (int i = 0; ok && i < 100; i++) {
        ok = buf[i] == byte_at(5000 + i);
    }
    expect(ok, "read middle");
    expect(lseek(fd, -10, SEEK_END) == SIZE - 10, "lseek end");
    ssize_t n = read(fd, buf, sizeof buf);
    expect(n == 10 && buf[9] == byte_at(SIZE - 1), "short read at end");
    expect(read(fd, buf, sizeof buf) == 0, "read at end of file");
    expect(lseek(fd, 0, SEEK_CUR) == SIZE, "lseek cur");
    errno = 0;
    expect(write(fd, buf, 1) == -1 && errno == EBADF, "write to read-only EBADF");
    expect(close(fd) == 0, "close");
    errno = 0;
    expect(read(fd, buf, 1) == -1 && errno == EBADF, "read closed EBADF");
    expect(stat(path, &st) == 0 && st.st_size == SIZE, "stat path");
    return 0;
}

static void join(char *out, size_t size, const char *dir, const char *leaf)
{
    snprintf(out, size, "%s/%s", dir, leaf);
}

static void links(const char *dir)
{
    char target[512], link[512], moved[512], dangling[512], loop[512], absolute[512], buf[600];
    struct stat st;
    join(target, sizeof target, dir, "l9-target");
    join(link, sizeof link, dir, "l9-link");
    join(moved, sizeof moved, dir, "l9-moved");
    join(dangling, sizeof dangling, dir, "l9-dangling");
    join(loop, sizeof loop, dir, "l9-loop");
    join(absolute, sizeof absolute, dir, "l9-absolute");

    int fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    expect(fd >= 0 && write(fd, "linked", 6) == 6, "target written");
    if (fd >= 0) {
        close(fd);
    }
    expect(symlink("l9-target", link) == 0, "symlink relative");
    expect(lstat(link, &st) == 0 && S_ISLNK(st.st_mode) && st.st_size == 9, "lstat sees the link");
    expect(stat(link, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 6, "stat follows it");
    ssize_t n = readlink(link, buf, sizeof buf);
    expect(n == 9 && memcmp(buf, "l9-target", 9) == 0, "readlink");
    n = readlink(link, buf, 4);
    expect(n == 4 && memcmp(buf, "l9-t", 4) == 0, "readlink truncates");
    fd = open(link, O_RDONLY);
    expect(fd >= 0 && read(fd, buf, sizeof buf) == 6 && memcmp(buf, "linked", 6) == 0, "open through the link");
    if (fd >= 0) {
        close(fd);
    }
    expect(symlink(target, absolute) == 0, "symlink absolute");
    n = readlink(absolute, buf, sizeof buf);
    expect(n == (ssize_t)strlen(target) && memcmp(buf, target, (size_t)n) == 0, "readlink absolute as written");
    expect(stat(absolute, &st) == 0 && st.st_size == 6, "stat through the absolute link");
    errno = 0;
    expect(symlink("x", link) == -1 && errno == EEXIST, "symlink existing EEXIST");
    errno = 0;
    expect(readlink(target, buf, sizeof buf) == -1 && errno == EINVAL, "readlink of a file EINVAL");
    expect(rename(link, moved) == 0, "rename the link");
    expect(lstat(moved, &st) == 0 && S_ISLNK(st.st_mode) && stat(target, &st) == 0, "the link moved, not the target");
    expect(symlink("l9-none", dangling) == 0, "symlink dangling");
    errno = 0;
    expect(open(dangling, O_RDONLY) == -1 && errno == ENOENT, "open dangling ENOENT");
    expect(lstat(dangling, &st) == 0 && S_ISLNK(st.st_mode), "lstat dangling");
    expect(symlink("l9-loop", loop) == 0, "symlink to itself");
    errno = 0;
    expect(open(loop, O_RDONLY) == -1 && errno == ELOOP, "open loop ELOOP");
    expect(unlink(moved) == 0 && unlink(absolute) == 0 && unlink(dangling) == 0 && unlink(loop) == 0,
           "unlink the links");
    errno = 0;
    expect(lstat(moved, &st) == -1 && errno == ENOENT, "lstat after unlink ENOENT");
    expect(stat(target, &st) == 0 && st.st_size == 6, "the target stays");
    expect(unlink(target) == 0, "unlink the target");
}

static void exclusive(const char *dir)
{
    char fresh[512], dangling[512];
    join(fresh, sizeof fresh, dir, "vd-fresh");
    join(dangling, sizeof dangling, dir, "vd-dangling");

    int fd = open(fresh, O_WRONLY | O_CREAT | O_EXCL, 0644);
    expect(fd >= 0 && write(fd, "new", 3) == 3, "O_EXCL creates a new name");
    if (fd >= 0) {
        close(fd);
    }
    errno = 0;
    expect(open(fresh, O_WRONLY | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST, "O_EXCL on an existing file EEXIST");
    errno = 0;
    expect(open(fresh, O_RDWR | O_CREAT | O_EXCL | O_TRUNC, 0644) == -1 && errno == EEXIST,
           "O_EXCL with O_TRUNC leaves the file EEXIST");
    struct stat st;
    expect(stat(fresh, &st) == 0 && st.st_size == 3, "the file keeps its bytes");
    fd = open(fresh, O_WRONLY | O_CREAT, 0644);
    expect(fd >= 0, "O_CREAT without O_EXCL opens it");
    if (fd >= 0) {
        close(fd);
    }
    fd = open(fresh, O_RDONLY | O_EXCL);
    expect(fd >= 0, "O_EXCL without O_CREAT opens it");
    if (fd >= 0) {
        close(fd);
    }
    errno = 0;
    expect(open(dir, O_RDONLY | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST, "O_EXCL on a directory EEXIST");
    expect(symlink("vd-none", dangling) == 0, "symlink dangling");
    errno = 0;
    expect(open(dangling, O_WRONLY | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST,
           "O_EXCL on a dangling link EEXIST");
    errno = 0;
    expect(stat(dangling, &st) == -1 && errno == ENOENT, "the link's target was not made");
    expect(unlink(dangling) == 0 && unlink(fresh) == 0, "unlink both");
}

int main(int argc, char **argv)
{
    char path[512];
    if (argc != 3) {
        fprintf(stderr, "usage: files write|check|remove|links|exclusive DIR\n");
        return 2;
    }
    snprintf(path, sizeof path, "%s/l2-files.dat", argv[2]);

    if (strcmp(argv[1], "write") == 0) {
        unsigned char data[SIZE];
        for (int i = 0; i < SIZE; i++) {
            data[i] = byte_at(i);
        }
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        expect(fd >= 0, "create");
        if (fd < 0) {
            return 1;
        }
        expect(write(fd, data, 4000) == 4000, "write");
        struct iovec iov[2] = {{data + 4000, 3000}, {data + 7000, 3000}};
        expect(writev(fd, iov, 2) == 6000, "writev");
        expect(close(fd) == 0, "close after write");
        check_contents(path);
        errno = 0;
        char missing[600];
        snprintf(missing, sizeof missing, "%s/no-such-file", argv[2]);
        expect(open(missing, O_RDONLY) == -1 && errno == ENOENT, "open missing ENOENT");
        struct termios t;
        fd = open(path, O_RDONLY);
        errno = 0;
        expect(tcgetattr(fd, &t) == -1 && errno == ENOTTY, "tcgetattr on file ENOTTY");
        expect(!isatty(fd), "isatty on file");
        close(fd);
    } else if (strcmp(argv[1], "check") == 0) {
        check_contents(path);
    } else if (strcmp(argv[1], "links") == 0) {
        links(argv[2]);
    } else if (strcmp(argv[1], "exclusive") == 0) {
        exclusive(argv[2]);
    } else if (strcmp(argv[1], "remove") == 0) {
        expect(unlink(path) == 0, "unlink");
        errno = 0;
        struct stat st;
        expect(stat(path, &st) == -1 && errno == ENOENT, "stat after unlink ENOENT");
    } else {
        return 2;
    }
    printf("files %s %s\n", argv[1], fail ? "FAILED" : "ok");
    return fail;
}
