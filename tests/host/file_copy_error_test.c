#include "shell/file_copy.h"

#include <savanxp/volume.h>

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Exercise failures and destination conflicts on the copy engine. */
static struct file_copy op;
static int entries, injected, reported;
static int fault_phase;
static int occupy_destination;
static const char *fault_directory = "src";

struct dirent *__real_readdir(DIR *);
struct dirent *__wrap_readdir(DIR *directory)
{
    int watched = op.state == fault_phase && strcmp(op.from, fault_directory) == 0;
    if (watched && entries == 1)
    {
        ++injected;
        errno = EIO;
        return NULL;
    }
    struct dirent *entry = __real_readdir(directory);
    if (entry && watched && strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
        ++entries;
    return entry;
}

long savanxp_rename_noreplace(const char *from, const char *to)
{
    if (!occupy_destination) return -EXDEV;
    int fd = open(to, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, "d", 1) == 1 && close(fd) == 0);
    return syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE) == 0 ? 0 : -errno;
}

long savanxp_file_revision(int fd)
{
    struct stat info;
    return fstat(fd, &info) < 0 ? -errno : (long)info.st_ino;
}

long savanxp_write_if_unchanged(int fd, const void *data, size_t size, uint64_t *revision)
{
    assert((uint64_t)savanxp_file_revision(fd) == *revision);
    return write(fd, data, size);
}

long savanxp_delete_if_unchanged(const char *path, const char *witness, const uint64_t revisions[2])
{
    (void)path;
    (void)witness;
    (void)revisions;
    assert(0 && "an incomplete copy must never enter removal");
    return -EIO;
}

/* The host's filesystem records modes; a test that copies from FAT says so. */
static long volume_flags = SAVANXP_VOLUME_RECORDS_OWNERS;
long savanxp_volume_flags(int fd)
{
    (void)fd;
    return volume_flags;
}

/* A file of `bytes`, copied whole with the volume flags given; the copy's
 * permission bits. The source keeps `mode`. */
static unsigned copied_mode(const char *bytes, size_t length, mode_t mode, long flags)
{
    struct stat info;
    char data[8];
    int fd = open("source", O_CREAT | O_EXCL | O_WRONLY, mode);
    assert(fd >= 0 && write(fd, bytes, length) == (ssize_t)length && close(fd) == 0);
    volume_flags = flags;
    assert(file_copy_begin(&op, "source", "copy", FILE_COPY_NO_COUNT) == 0);
    int result;
    do { result = file_copy_step(&op); } while (result > 0);
    assert(result == 0);
    volume_flags = SAVANXP_VOLUME_RECORDS_OWNERS;
    /* The bytes the head was read from are all in the copy. */
    fd = open("copy", O_RDONLY);
    assert(fd >= 0 && read(fd, data, sizeof(data)) == (ssize_t)length && close(fd) == 0);
    assert(memcmp(data, bytes, length) == 0);
    assert(stat("copy", &info) == 0 && unlink("copy") == 0 && unlink("source") == 0);
    return (unsigned)(info.st_mode & 0777);
}

static void check_modes(void)
{
    static const unsigned char elf[] = {0x7f, 'E', 'L', 'F', 2, 1};
    static const char text[] = "notes";

    assert(file_copy_mode(0100644, 0, elf, sizeof(elf)) == 0755);
    assert(file_copy_mode(0100444, 0, elf, sizeof(elf)) == 0555);
    assert(file_copy_mode(0100644, 1, elf, sizeof(elf)) == 0644);
    assert(file_copy_mode(0100644, 0, (const unsigned char *)text, 5) == 0644);
    assert(file_copy_mode(0100644, 0, elf, 3) == 0644);
    /* From FAT a program comes out runnable, a document does not; from a
     * volume that records modes the source's bits stand. */
    assert(copied_mode((const char *)elf, sizeof(elf), 0644, 0) == 0755);
    assert(copied_mode(text, 5, 0644, 0) == 0644);
    assert(copied_mode((const char *)elf, sizeof(elf), 0644, SAVANXP_VOLUME_RECORDS_OWNERS) == 0644);
}

/* A copy keeps its source's modification time (file_copy_io_set_time). */
static void check_mtime(void)
{
    struct stat info;
    struct timespec times[2] = {{0, UTIME_OMIT}, {1234567890, 0}};
    int fd = open("dated", O_CREAT | O_EXCL | O_WRONLY, 0644);
    assert(fd >= 0 && write(fd, "x", 1) == 1 && close(fd) == 0);
    assert(utimensat(AT_FDCWD, "dated", times, 0) == 0);
    assert(file_copy_begin(&op, "dated", "dated-copy", FILE_COPY_NO_COUNT) == 0);
    int result;
    do { result = file_copy_step(&op); } while (result > 0);
    assert(result == 0);
    assert(stat("dated-copy", &info) == 0 && info.st_mtime == 1234567890);
    assert(unlink("dated-copy") == 0 && unlink("dated") == 0);
}

static void report(const char *path, const char *what, int error, void *user)
{
    (void)user;
    assert(strcmp(path, fault_directory) == 0 && strcmp(what, "read folder") == 0 && error == EIO);
    ++reported;
}

static int matches(const char *path, char value)
{
    char data[2];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t count = read(fd, data, sizeof(data));
    assert(close(fd) == 0);
    return count == 1 && data[0] == value;
}

int main(void)
{
    char scratch[] = "/tmp/sx-copy-error-XXXXXX";
    umask(0);
    assert(mkdtemp(scratch) && chdir(scratch) == 0);
    check_modes();
    check_mtime();
    assert(mkdir("src", 0700) == 0);
    const char *paths[] = {"src/a", "src/b"};
    for (int i = 0; i < 2; ++i)
    {
        int fd = open(paths[i], O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(fd >= 0 && write(fd, paths[i] + 4, 1) == 1 && close(fd) == 0);
    }
    /* The destination can become another name for the open source after
     * preflight. The descriptor identity check must precede truncation. */
    assert(file_copy_begin(&op, "src/a", "alias", FILE_COPY_MERGE | FILE_COPY_NO_COUNT) == 0);
    assert(link("src/a", "alias") == 0 && file_copy_step(&op) == -EINVAL);
    assert(matches("src/a", 'a') && matches("alias", 'a') && unlink("alias") == 0);

    /* The destination is created after preflight, just before the rename. */
    occupy_destination = 1;
    assert(file_copy_begin(&op, "src/a", "late", FILE_COPY_MOVE) == -EEXIST);
    assert(matches("src/a", 'a') && matches("late", 'd') && unlink("late") == 0);
    occupy_destination = 0;

    for (int move = 0; move < 2; ++move)
    {
        for (int phase = FILE_COPY_COUNTING; phase <= FILE_COPY_COPYING; ++phase)
        {
            fault_phase = phase;
            entries = injected = reported = 0;
            op.report = report;
            assert(file_copy_begin(&op, "src", "dst", FILE_COPY_KEEP_GOING | (move ? FILE_COPY_MOVE : 0)) == 0);
            int result;
            do { result = file_copy_step(&op); } while (result > 0);
            assert(result == -EIO && op.state == FILE_COPY_FAILED && injected == 1 && reported == 1);
            assert(matches("src/a", 'a') && matches("src/b", 'b'));
            if (phase == FILE_COPY_COPYING)
            {
                assert(matches("dst/a", 'a') + matches("dst/b", 'b') == 1);
                assert(unlink("dst/a") == 0 || unlink("dst/b") == 0);
                assert(rmdir("dst") == 0);
            }
            else assert(access("dst", F_OK) == -1 && errno == ENOENT);
        }
    }
    assert(mkdir("src/nested", 0700) == 0 && link("src/a", "src/nested/a") == 0);
    fault_directory = "src/nested";
    fault_phase = FILE_COPY_COPYING;
    for (int move = 0; move < 2; ++move)
    {
        entries = injected = reported = 0;
        assert(file_copy_begin(&op, "src", "dst", FILE_COPY_KEEP_GOING | (move ? FILE_COPY_MOVE : 0)) == 0);
        int result;
        do { result = file_copy_step(&op); } while (result > 0);
        assert(result == (move ? -EIO : 0) && op.failures == 1 && injected == 1 && reported == 1);
        assert(matches("dst/a", 'a') && matches("dst/b", 'b'));
        assert(matches("src/a", 'a') && matches("src/b", 'b') && matches("src/nested/a", 'a'));
        assert(unlink("dst/nested/a") == 0 && rmdir("dst/nested") == 0);
        assert(unlink("dst/a") == 0 && unlink("dst/b") == 0 && rmdir("dst") == 0);
    }
    assert(unlink("src/nested/a") == 0 && rmdir("src/nested") == 0);
    assert(unlink("src/a") == 0 && unlink("src/b") == 0 && rmdir("src") == 0);
    assert(chdir("/") == 0 && rmdir(scratch) == 0);
    return 0;
}
