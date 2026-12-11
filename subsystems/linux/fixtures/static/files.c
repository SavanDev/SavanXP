/* L2 fixture "files": the file calls of a static program.
 *
 *   files write DIR   create DIR/l2-files.dat, check it, and leave it there
 *   files check DIR   read back what "write" left, after a restart
 *   files remove DIR  delete it
 *   files links DIR   symbolic links in DIR, made and removed again
 *   files exclusive DIR  O_CREAT | O_EXCL in DIR, its files removed again
 *   files append DIR  O_APPEND in DIR, its file removed again
 *   files positioned DIR pread and pwrite in DIR, the file removed again
 *
 * Covers open, read, write, writev, lseek, fstat, stat, close, short reads,
 * the end of file, and the errors ENOENT, EBADF and ENOTTY; "links" covers
 * symlink, readlink, lstat, rename and unlink of a link, ENOENT through a
 * dangling one, ELOOP and EINVAL; "exclusive" covers O_EXCL with O_CREAT on a
 * new name, an existing file, a directory and a dangling link, and without it;
 * "append" covers O_APPEND through two openings, after a seek, with writev,
 * with O_RDWR, and set and cleared by fcntl F_SETFL;
 * "positioned" covers pread and pwrite, the offset they leave, the end of
 * file, pwrite (musl's, through pwritev2) and the bare pwrite64 on an O_APPEND
 * descriptor, EINVAL, EBADF and ESPIPE.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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

static int file_is(const char *path, const char *want)
{
    char buf[64];
    size_t length = strlen(want);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    return n == (ssize_t)length && memcmp(buf, want, length) == 0;
}

static void append(const char *dir)
{
    char path[512];
    join(path, sizeof path, dir, "va-append");

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    expect(fd >= 0 && write(fd, "abc", 3) == 3, "create with three bytes");
    if (fd >= 0) {
        close(fd);
    }
    int one = open(path, O_WRONLY | O_APPEND);
    int two = open(path, O_WRONLY | O_APPEND);
    expect(one >= 0 && two >= 0, "two O_APPEND openings");
    expect(lseek(one, 0, SEEK_CUR) == 0, "O_APPEND opens at offset 0");
    expect((fcntl(one, F_GETFL) & O_APPEND) != 0, "F_GETFL reports O_APPEND");
    expect(write(one, "11", 2) == 2 && write(two, "22", 2) == 2 && write(one, "33", 2) == 2,
           "the openings take turns");
    expect(file_is(path, "abc112233"), "each write went to the end");
    expect(lseek(one, 0, SEEK_SET) == 0 && write(one, "44", 2) == 2, "write after a seek to 0");
    expect(lseek(one, 0, SEEK_CUR) == 11, "the offset follows the write");
    struct iovec iov[2] = {{(void *)"5", 1}, {(void *)"6", 1}};
    expect(writev(two, iov, 2) == 2, "writev");
    expect(file_is(path, "abc11223344" "56"), "the seek and writev appended");
    expect(fcntl(one, F_SETFL, fcntl(one, F_GETFL) & ~O_APPEND) == 0, "F_SETFL clears O_APPEND");
    expect((fcntl(one, F_GETFL) & O_APPEND) == 0 && lseek(one, 0, SEEK_SET) == 0 && write(one, "Z", 1) == 1,
           "write at 0 without it");
    expect(file_is(path, "Zbc11223344" "56"), "the first byte was replaced");
    if (one >= 0) {
        close(one);
    }
    if (two >= 0) {
        close(two);
    }
    fd = open(path, O_WRONLY);
    expect(fd >= 0 && fcntl(fd, F_SETFL, O_APPEND) == 0 && write(fd, "7", 1) == 1, "F_SETFL sets O_APPEND");
    if (fd >= 0) {
        close(fd);
    }
    char buf[4];
    fd = open(path, O_RDWR | O_APPEND);
    expect(fd >= 0 && read(fd, buf, 3) == 3 && memcmp(buf, "Zbc", 3) == 0, "O_RDWR | O_APPEND reads from the start");
    expect(fd >= 0 && write(fd, "8", 1) == 1 && lseek(fd, 0, SEEK_CUR) == 15, "and writes at the end");
    if (fd >= 0) {
        close(fd);
    }
    expect(file_is(path, "Zbc11223344" "5678"), "the whole file");
    expect(unlink(path) == 0, "unlink");
}

static void positioned(const char *dir)
{
    char path[512], buf[16];
    int pipe_fds[2];
    join(path, sizeof path, dir, "vd-at.dat");

    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    expect(fd >= 0 && write(fd, "0123456789", 10) == 10, "file written");
    expect(lseek(fd, 2, SEEK_SET) == 2, "seek to 2");
    expect(pwrite(fd, "AB", 2, 6) == 2, "pwrite at 6");
    expect(pread(fd, buf, 4, 5) == 4 && memcmp(buf, "5AB8", 4) == 0, "pread sees it");
    expect(lseek(fd, 0, SEEK_CUR) == 2, "the offset stays at 2");
    expect(read(fd, buf, 1) == 1 && buf[0] == '2', "read goes on from it");
    expect(pread(fd, buf, sizeof buf, 8) == 2, "short pread at the end");
    expect(pread(fd, buf, sizeof buf, 10) == 0, "pread at the end of file");
    expect(pwrite(fd, "Z", 1, 12) == 1, "pwrite past the end");
    struct stat st;
    expect(fstat(fd, &st) == 0 && st.st_size == 13, "the file grew to 13");
    expect(pread(fd, buf, 3, 10) == 3 && buf[0] == 0 && buf[1] == 0 && buf[2] == 'Z', "the gap reads as zeros");
    errno = 0;
    expect(pread(fd, buf, 1, -1) == -1 && errno == EINVAL, "negative offset EINVAL");
    if (fd >= 0) {
        close(fd);
    }
    fd = open(path, O_RDONLY);
    errno = 0;
    expect(fd >= 0 && pwrite(fd, "x", 1, 0) == -1 && errno == EBADF, "pwrite read-only EBADF");
    if (fd >= 0) {
        close(fd);
    }
    /* musl's pwrite asks pwritev2 for RWF_NOAPPEND, so it writes at its
     * offset on an O_APPEND descriptor, as POSIX states, where the bare
     * pwrite64 system call would write at the end. */
    fd = open(path, O_RDWR | O_APPEND);
    expect(fd >= 0 && pwrite(fd, "Q", 1, 0) == 1, "pwrite on O_APPEND");
    expect(fstat(fd, &st) == 0 && st.st_size == 13 && pread(fd, buf, 1, 0) == 1 && buf[0] == 'Q',
           "it went to its offset");
    expect(lseek(fd, 0, SEEK_CUR) == 0, "and left the offset");
    expect(syscall(SYS_pwrite64, fd, "R", 1, 0) == 1, "bare pwrite64 on O_APPEND");
    expect(fstat(fd, &st) == 0 && st.st_size == 14 && pread(fd, buf, 1, 13) == 1 && buf[0] == 'R' &&
               pread(fd, buf, 1, 0) == 1 && buf[0] == 'Q',
           "it went to the end, as Linux does");
    if (fd >= 0) {
        close(fd);
    }
    expect(pipe(pipe_fds) == 0, "pipe");
    errno = 0;
    expect(pread(pipe_fds[0], buf, 1, 0) == -1 && errno == ESPIPE, "pread on a pipe ESPIPE");
    errno = 0;
    expect(pwrite(pipe_fds[1], "x", 1, 0) == -1 && errno == ESPIPE, "pwrite on a pipe ESPIPE");
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    expect(unlink(path) == 0, "unlink");
}

int main(int argc, char **argv)
{
    char path[512];
    if (argc != 3) {
        fprintf(stderr, "usage: files write|check|remove|links|exclusive|append|positioned DIR\n");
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
    } else if (strcmp(argv[1], "append") == 0) {
        append(argv[2]);
    } else if (strcmp(argv[1], "positioned") == 0) {
        positioned(argv[2]);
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
