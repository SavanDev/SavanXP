/*
 * sxfs3_scale_test.c -- the V3-B scale targets of SXFS_V3_FORMAT.md, "Limits".
 *
 *   volume     a 64 GiB volume (a sparse file), with an 8 GiB file
 *              fallocated across groups and one written past 60 GiB
 *   directory  100 000 entries in one directory: every name found again,
 *              readdir counts them, half removed, counted again
 *   inodes     1 000 000 inodes in the volume
 *
 * The volume lives in a sparse file under $TMPDIR, so only what is written
 * takes disk. At the end the image goes to the C validator through a private
 * mapping (sxfs3_validate_in_place): verdict ok, nothing leaked, orphaned or
 * unreachable, and the inode count the test made. The Python reader is not
 * run here: at a million inodes it would take minutes; the writer test holds
 * the two readers to the same answers on smaller images.
 *
 * Each phase prints its time, so a regression in how the library scales
 * shows up as a number before it shows up as a timeout.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "sxfs3.h"
#include "sxfs3_validator.h"

#define BS SXFS3_BLOCK_SIZE
#define GIB (1024ull * 1024ull * 1024ull)
#define VOLUME_BLOCKS (64ull * GIB / BS)
#define DIR_ENTRIES 100000u
#define INODE_TARGET 1000000u
#define FILES_PER_DIR 1000u

static void die(const char* format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "sxfs3-scale-test: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    exit(1);
}

#define CHECK(expression)                                                                      \
    do {                                                                                       \
        const int check_rc_ = (expression);                                                    \
        if (check_rc_ != SXFS3_OK) {                                                           \
            die("%s:%d: %s -> %s", __FILE__, __LINE__, #expression, sxfs3_strerror(check_rc_)); \
        }                                                                                      \
    } while (0)

static int fd;

static int dev_read(void* cookie, uint64_t block, uint32_t count, void* buffer) {
    (void)cookie;
    const size_t want = (size_t)count * BS;
    return pread(fd, buffer, want, (off_t)(block * BS)) == (ssize_t)want ? 0 : -1;
}

static int dev_write(void* cookie, uint64_t block, uint32_t count, const void* buffer) {
    (void)cookie;
    const size_t want = (size_t)count * BS;
    return pwrite(fd, buffer, want, (off_t)(block * BS)) == (ssize_t)want ? 0 : -1;
}

/* Ordering against a host crash is not what this test is about. */
static int dev_flush(void* cookie) {
    (void)cookie;
    return 0;
}

static struct sxfs3_backend backend = {NULL, dev_read, dev_write, dev_flush, NULL};

static double clock_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static double phase_start;

static void phase(const char* name) {
    const double now = clock_now();
    if (name != NULL) {
        printf("  %-40s %6.1f s\n", name, now - phase_start);
        fflush(stdout);
    }
    phase_start = now;
}

static struct sxfs3_volume* mount(unsigned flags) {
    struct sxfs3_volume* v = NULL;
    CHECK(sxfs3_open(&backend, flags, &v, NULL));
    return v;
}

static int count_entry(void* cookie, const char* name, uint32_t length, uint64_t ino, uint8_t type) {
    (void)name;
    (void)length;
    (void)ino;
    (void)type;
    ++*(uint64_t*)cookie;
    return 0;
}

static uint64_t count_dir(struct sxfs3_volume* v, const char* path) {
    uint64_t ino = 0;
    CHECK(sxfs3_lookup(v, path, &ino));
    uint64_t count = 0;
    CHECK(sxfs3_readdir(v, ino, count_entry, &count));
    return count;
}

static void dir_name(uint32_t i, char* out, size_t capacity) {
    snprintf(out, capacity, "big/entry-%06u-%08x", i, i * 2654435761u);
}

int main(void) {
    const char* tmp = getenv("TMPDIR");
    char path[4096];
    snprintf(path, sizeof(path), "%s/sxfs3-scale-XXXXXX", tmp != NULL && *tmp ? tmp : "/tmp");
    fd = mkstemp(path);
    if (fd < 0) {
        die("could not create a scratch image: %s", strerror(errno));
    }
    unlink(path); /* gone when the test exits, however it exits */
    if (ftruncate(fd, (off_t)(VOLUME_BLOCKS * BS)) != 0) {
        die("could not size the scratch image: %s", strerror(errno));
    }
    printf("sxfs3-scale-test: 64 GiB volume, %u-entry directory, %u inodes\n", DIR_ENTRIES, INODE_TARGET);
    phase(NULL);

    /* --- The volume -------------------------------------------------- */
    struct sxfs3_mkfs_options options;
    memset(&options, 0, sizeof(options));
    options.total_blocks = VOLUME_BLOCKS;
    for (int i = 0; i < 16; ++i) {
        options.uuid[i] = (uint8_t)(0x30 + i);
        options.hash_seed[i] = (uint8_t)(0x91 * i + 7);
    }
    CHECK(sxfs3_mkfs(&backend, &options));
    struct sxfs3_volume* v = mount(SXFS3_OPEN_WRITE);
    if (sxfs3_superblock(v)->group_count != 512) {
        die("a 64 GiB volume has %u groups, expected 512", sxfs3_superblock(v)->group_count);
    }
    phase("format and open 64 GiB");

    uint64_t ino = 0;
    CHECK(sxfs3_create(v, "sparse", 0644, 0, 0, &ino));
    CHECK(sxfs3_fallocate(v, ino, 0, 8 * GIB));
    struct sxfs3_stat st;
    CHECK(sxfs3_stat(v, ino, &st));
    /* allocated_blocks also counts the extent tree's own node blocks. */
    if (st.size != 8 * GIB || st.allocated_blocks < 8 * GIB / BS || st.allocated_blocks > 8 * GIB / BS + 64) {
        die("the 8 GiB fallocate gave size %" PRIu64 ", %" PRIu64 " blocks", st.size, st.allocated_blocks);
    }
    const char tail[] = "past sixty gibibytes";
    CHECK(sxfs3_write(v, ino, 60 * GIB + 123, tail, sizeof(tail)));
    char back[sizeof(tail)];
    size_t got = 0;
    CHECK(sxfs3_read(v, ino, 60 * GIB + 123, back, sizeof(back), &got));
    if (got != sizeof(tail) || memcmp(back, tail, sizeof(tail)) != 0) {
        die("the write past 60 GiB did not read back");
    }
    CHECK(sxfs3_read(v, ino, 4 * GIB, back, sizeof(back), &got));
    for (size_t i = 0; i < got; ++i) {
        if (back[i] != 0) {
            die("an unwritten block read back nonzero");
        }
    }
    phase("8 GiB fallocate, write past 60 GiB");
    /* Free it again, so the inode walk below is about inodes. */
    CHECK(sxfs3_truncate(v, ino, 0));
    CHECK(sxfs3_unlink(v, "sparse"));
    phase("truncate and unlink it");

    /* --- One directory of 100 000 entries ------------------------------ */
    CHECK(sxfs3_mkdir(v, "big", 0755, 0, 0, NULL));
    char name[96];
    CHECK(sxfs3_batch_begin(v));
    for (uint32_t i = 0; i < DIR_ENTRIES; ++i) {
        dir_name(i, name, sizeof(name));
        CHECK(sxfs3_create(v, name, 0644, 0, 0, NULL));
    }
    CHECK(sxfs3_batch_end(v));
    phase("create 100 000 names in one directory");
    for (uint32_t i = 0; i < DIR_ENTRIES; ++i) {
        dir_name((i * 7919u) % DIR_ENTRIES, name, sizeof(name));
        CHECK(sxfs3_lookup(v, name, &ino));
    }
    if (sxfs3_lookup(v, "big/entry-absent", &ino) != SXFS3_ERR_NOT_FOUND) {
        die("an absent name was found");
    }
    uint64_t counted = count_dir(v, "big");
    if (counted != DIR_ENTRIES) {
        die("readdir counted %" PRIu64 " entries, expected %u", counted, DIR_ENTRIES);
    }
    phase("look every name up, readdir");
    CHECK(sxfs3_batch_begin(v));
    for (uint32_t i = 0; i < DIR_ENTRIES; i += 2) {
        dir_name(i, name, sizeof(name));
        CHECK(sxfs3_unlink(v, name));
    }
    CHECK(sxfs3_batch_end(v));
    counted = count_dir(v, "big");
    if (counted != DIR_ENTRIES / 2) {
        die("after removing half, readdir counted %" PRIu64, counted);
    }
    for (uint32_t i = 1; i < DIR_ENTRIES; i += 2) {
        dir_name(i, name, sizeof(name));
        CHECK(sxfs3_lookup(v, name, &ino));
    }
    phase("remove half, count and look up the rest");

    /* --- A million inodes ------------------------------------------------ */
    /* Root, big, its 50 000 survivors, then directories of 1000 files. */
    uint64_t inodes = 2 + DIR_ENTRIES / 2;
    CHECK(sxfs3_mkdir(v, "many", 0755, 0, 0, NULL));
    inodes += 1;
    CHECK(sxfs3_batch_begin(v));
    for (uint32_t d = 0; inodes < INODE_TARGET; ++d) {
        snprintf(name, sizeof(name), "many/d%04u", d);
        CHECK(sxfs3_mkdir(v, name, 0755, 0, 0, NULL));
        inodes += 1;
        for (uint32_t f = 0; f < FILES_PER_DIR && inodes < INODE_TARGET; ++f) {
            snprintf(name, sizeof(name), "many/d%04u/f%04u", d, f);
            CHECK(sxfs3_create(v, name, 0644, 0, 0, NULL));
            inodes += 1;
        }
    }
    CHECK(sxfs3_batch_end(v));
    if (sxfs3_superblock(v)->used_inodes != INODE_TARGET) {
        die("the superblock counts %" PRIu64 " inodes, expected %u", sxfs3_superblock(v)->used_inodes, INODE_TARGET);
    }
    phase("create up to 1 000 000 inodes");
    CHECK(sxfs3_close(v));
    phase("close");

    /* --- Read back --------------------------------------------------- */
    v = mount(0);
    CHECK(sxfs3_lookup(v, "many/d0500/f0999", &ino));
    dir_name(DIR_ENTRIES - 1, name, sizeof(name));
    CHECK(sxfs3_lookup(v, name, &ino));
    dir_name(DIR_ENTRIES - 2, name, sizeof(name));
    if (sxfs3_lookup(v, name, &ino) != SXFS3_ERR_NOT_FOUND) {
        die("a removed name came back after reopening");
    }
    if (count_dir(v, "big") != DIR_ENTRIES / 2 || count_dir(v, "many/d0003") != FILES_PER_DIR) {
        die("a read-only open counts different directories");
    }
    struct sxfs3_check_report check;
    CHECK(sxfs3_check(v, &check));
    if (check.inodes != INODE_TARGET || check.leaked || check.lost || check.double_claimed || check.unreachable ||
        check.bad || check.unreadable_dirs || check.orphans) {
        die("sxfs3_check: %" PRIu64 " inodes, leaked %" PRIu64 ", lost %" PRIu64 ", unreachable %" PRIu64
            ", bad %" PRIu64, check.inodes, check.leaked, check.lost, check.unreachable, check.bad);
    }
    CHECK(sxfs3_close(v));
    phase("reopen read-only, look up, count, sxfs3_check");

    uint8_t* data = mmap(NULL, (size_t)(VOLUME_BLOCKS * BS), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
    if (data == MAP_FAILED) {
        die("could not map the image: %s", strerror(errno));
    }
    struct sxfs3_text report = {NULL, 0, 0};
    const char* why = NULL;
    sxfs3_validate_in_place(data, VOLUME_BLOCKS, &report, &why);
    munmap(data, (size_t)(VOLUME_BLOCKS * BS));
    char want_inodes[32];
    snprintf(want_inodes, sizeof(want_inodes), "inodes %u", INODE_TARGET);
    const char* expected[] = {"verdict ok", want_inodes, "orphans 0", "unreachable 0", "leaked 0"};
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        if (report.count <= i || strcmp(report.lines[i], expected[i]) != 0) {
            die("the validator says '%s' where '%s' was expected (%s)", report.count > i ? report.lines[i] : "-",
                expected[i], why != NULL ? why : "no rule named");
        }
    }
    sxfs3_text_free(&report);
    phase("validate");
    close(fd);
    printf("sxfs3-scale-test: ok\n");
    return 0;
}
