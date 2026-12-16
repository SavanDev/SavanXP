/*
 * sxfs3_cli.c -- sxfs-cli's commands on SxFS v3 images, over libsxfs3.
 *
 * sxfs_cli.c hands a command here when its image starts with a v3
 * superblock (sxfs3_cli_is_v3), or for `create --v3`. The commands take the
 * same arguments and print the same shapes as their v2 versions, so the build
 * scripts drive either format alike:
 *
 *   create --v3 <image> <total_sectors>   a new, empty volume (sectors of
 *                                         512 bytes, a multiple of 8)
 *   info    <image>                       the size in sectors
 *   apply   <image> <manifest>            mkdir, file, owner, and the v3-only
 *                                         symlink <path>\t<target>,
 *                                         symlink-if-free (keeps a file or
 *                                         folder already at <path>) and
 *                                         link <path>\t<existing path>
 *   rm [-f] <image> <path>...             files, symbolic links, empty
 *                                         directories
 *   extract <image> <dir> [<owners>]      the tree as host files, symbolic
 *                                         links as host links
 *   check   <image>                       the validator's verdict; never writes
 *   recover <image>                       replays the journal, finishes the
 *                                         orphan list, marks the volume clean
 *
 * `repair` has no v3 version yet: a v3 volume recovers itself at open, and
 * what the validator calls corrupt is reported, not mended.
 */
#define _FILE_OFFSET_BITS 64
#define _DEFAULT_SOURCE

#include "sxfs3_cli.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "sxfs3.h"
#include "sxfs3_validator.h"
#include "sxfs/sxfs_format.h"
#include "sxfs/sxfs_ownership.h"

#define BS SXFS3_BLOCK_SIZE
#define SECTORS_PER_BLOCK (SXFS3_BLOCK_SIZE / 512u)
#define EXIT_NO_SPACE 3 /* the same code as v2's SXFS_CLI_EXIT_NO_SPACE */
#define COPY_CHUNK (1u << 20)

/* --- Backend over a file descriptor -------------------------------------- */

struct image {
    int fd;
    uint64_t blocks;
};

static int image_read(void* cookie, uint64_t block, uint32_t count, void* buffer) {
    const struct image* image = cookie;
    size_t want = (size_t)count * BS;
    uint8_t* out = buffer;
    off_t at = (off_t)(block * BS);
    while (want > 0) {
        ssize_t got = pread(image->fd, out, want, at);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return -1;
        }
        out += got;
        at += got;
        want -= (size_t)got;
    }
    return 0;
}

static int image_write(void* cookie, uint64_t block, uint32_t count, const void* buffer) {
    const struct image* image = cookie;
    size_t want = (size_t)count * BS;
    const uint8_t* in = buffer;
    off_t at = (off_t)(block * BS);
    while (want > 0) {
        ssize_t put = pwrite(image->fd, in, want, at);
        if (put < 0 && errno == EINTR) {
            continue;
        }
        if (put <= 0) {
            return -1;
        }
        in += put;
        at += put;
        want -= (size_t)put;
    }
    return 0;
}

/* The flush is the format's ordering point, so it reaches the host disk. */
static int image_flush(void* cookie) {
    const struct image* image = cookie;
    return fdatasync(image->fd) == 0 ? 0 : -1;
}

static int64_t image_now(void* cookie, uint32_t* nanoseconds) {
    (void)cookie;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    *nanoseconds = (uint32_t)now.tv_nsec;
    return (int64_t)now.tv_sec;
}

static int image_open(const char* path, int writable, struct image* image, struct sxfs3_backend* backend) {
    image->fd = open(path, writable ? O_RDWR : O_RDONLY);
    if (image->fd < 0) {
        fprintf(stderr, "sxfs-cli: could not open '%s': %s.\n", path, strerror(errno));
        return -1;
    }
    struct stat info;
    if (fstat(image->fd, &info) != 0) {
        close(image->fd);
        return -1;
    }
    image->blocks = (uint64_t)info.st_size / BS;
    backend->cookie = image;
    backend->read = image_read;
    backend->write = image_write;
    backend->flush = image_flush;
    backend->now = image_now;
    return 0;
}

static int exit_code_for(int rc) {
    return rc == SXFS3_ERR_NO_SPACE ? EXIT_NO_SPACE : 1;
}

static int volume_open(const char* path, int writable, struct image* image, struct sxfs3_volume** volume) {
    struct sxfs3_backend backend;
    if (image_open(path, writable, image, &backend) != 0) {
        return 1;
    }
    struct sxfs3_open_report report;
    const int rc = sxfs3_open(&backend, writable ? SXFS3_OPEN_WRITE : 0u, volume, &report);
    if (rc != SXFS3_OK) {
        fprintf(stderr, "sxfs-cli: '%s' could not be opened as SxFS v3: %s.\n", path, sxfs3_strerror(rc));
        close(image->fd);
        return 1;
    }
    if (writable && (report.replayed != 0 || report.orphans_freed != 0)) {
        fprintf(stderr, "sxfs-cli: '%s': %u journal transaction(s) replayed, %u orphan(s) released.\n", path,
            report.replayed, report.orphans_freed);
    }
    return 0;
}

static int volume_close(const char* path, struct image* image, struct sxfs3_volume* volume, int status) {
    const int rc = sxfs3_close(volume);
    if (rc != SXFS3_OK) {
        fprintf(stderr, "sxfs-cli: could not close '%s': %s.\n", path, sxfs3_strerror(rc));
        if (status == 0) {
            status = exit_code_for(rc);
        }
    }
    if (close(image->fd) != 0 && status == 0) {
        status = 1;
    }
    return status;
}

/* --- Detection ------------------------------------------------------------ */

int sxfs3_cli_is_v3(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    /* v2 shares the magic; the version that follows it tells them apart. */
    uint8_t head[12];
    const ssize_t got = pread(fd, head, sizeof(head), 0);
    close(fd);
    if (got != (ssize_t)sizeof(head) || !sxfs3_magic_equals((const char*)head, sxfs3_superblock_magic)) {
        return 0;
    }
    const uint32_t version = (uint32_t)head[8] | ((uint32_t)head[9] << 8) | ((uint32_t)head[10] << 16) |
                             ((uint32_t)head[11] << 24);
    return version == SXFS3_VERSION;
}

/* --- Paths ---------------------------------------------------------------- */

static const char* strip_root(const char* path) {
    while (*path == '/') {
        ++path;
    }
    return path;
}

/* The v2 policy of sxfs_ownership.h, so a v3 image built from the same
 * manifest gives every path the same owner and permissions. */
static void default_owner(const char* relative, int directory, uint32_t* uid, uint32_t* gid, uint16_t* mode) {
    uint16_t full = 0;
    sxfs_default_ownership(relative, directory ? SXFS_INODE_DIRECTORY : SXFS_INODE_FILE, uid, gid, &full);
    *mode = (uint16_t)(full & SXFS3_MODE_PERMISSIONS);
}

/* Creates every missing directory of `relative` (the whole path when
 * `include_last`, else its parent). */
static int make_parents(struct sxfs3_volume* volume, const char* relative, int include_last) {
    char buffer[4096];
    const size_t length = strlen(relative);
    if (length >= sizeof(buffer)) {
        return SXFS3_ERR_TOO_LONG;
    }
    memcpy(buffer, relative, length + 1);
    for (size_t i = 0; i <= length; ++i) {
        const int end = buffer[i] == '\0';
        if (buffer[i] != '/' && !end) {
            continue;
        }
        if (end && !include_last) {
            break;
        }
        if (i == 0) {
            continue;
        }
        buffer[i] = '\0';
        uint64_t ino = 0;
        int rc = sxfs3_lookup(volume, buffer, &ino);
        if (rc == SXFS3_ERR_NOT_FOUND) {
            uint32_t uid;
            uint32_t gid;
            uint16_t mode;
            default_owner(buffer, 1, &uid, &gid, &mode);
            rc = sxfs3_mkdir(volume, buffer, mode, uid, gid, &ino);
        } else if (rc == SXFS3_OK) {
            struct sxfs3_stat st;
            rc = sxfs3_stat(volume, ino, &st);
            if (rc == SXFS3_OK && sxfs3_mode_type(st.mode) != SXFS3_MODE_DIRECTORY) {
                rc = SXFS3_ERR_NOT_DIR;
            }
        }
        if (rc != SXFS3_OK) {
            return rc;
        }
        if (!end) {
            buffer[i] = '/';
        }
    }
    return SXFS3_OK;
}

/* --- create / info -------------------------------------------------------- */

static int fill_random(uint8_t* out, size_t length) {
    FILE* source = fopen("/dev/urandom", "rb");
    if (source == NULL) {
        return -1;
    }
    const size_t got = fread(out, 1, length, source);
    fclose(source);
    return got == length ? 0 : -1;
}

static int cmd_create(const char* path, const char* sectors_text) {
    char* end = NULL;
    errno = 0;
    const unsigned long long sectors = strtoull(sectors_text, &end, 10);
    if (errno != 0 || *sectors_text == '\0' || *end != '\0' || sectors % SECTORS_PER_BLOCK != 0 ||
        sectors / SECTORS_PER_BLOCK < SXFS3_MIN_TOTAL_BLOCKS || sectors / SECTORS_PER_BLOCK > (1ull << 48)) {
        fprintf(stderr, "sxfs-cli: a v3 image takes a multiple of %u sectors, at least %u.\n", SECTORS_PER_BLOCK,
            SXFS3_MIN_TOTAL_BLOCKS * SECTORS_PER_BLOCK);
        return 2;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        fprintf(stderr, "sxfs-cli: could not create '%s': %s.\n", path, strerror(errno));
        return 1;
    }
    /* Sparse, as v2's create: a hole reads as zeros and costs nothing. */
    if (ftruncate(fd, (off_t)(sectors * 512u)) != 0) {
        fprintf(stderr, "sxfs-cli: could not size '%s': %s.\n", path, strerror(errno));
        close(fd);
        unlink(path);
        return 1;
    }
    close(fd);

    struct image image;
    struct sxfs3_backend backend;
    if (image_open(path, 1, &image, &backend) != 0) {
        unlink(path);
        return 1;
    }
    struct sxfs3_mkfs_options options;
    memset(&options, 0, sizeof(options));
    options.total_blocks = sectors / SECTORS_PER_BLOCK;
    options.label = "SavanXP";
    default_owner("", 1, &options.root_uid, &options.root_gid, &options.root_mode);
    if (fill_random(options.uuid, sizeof(options.uuid)) != 0 ||
        fill_random(options.hash_seed, sizeof(options.hash_seed)) != 0) {
        fprintf(stderr, "sxfs-cli: could not read /dev/urandom.\n");
        close(image.fd);
        unlink(path);
        return 1;
    }
    const int rc = sxfs3_mkfs(&backend, &options);
    const int synced = fsync(image.fd);
    close(image.fd);
    if (rc != SXFS3_OK || synced != 0) {
        fprintf(stderr, "sxfs-cli: could not format '%s': %s.\n", path,
            rc != SXFS3_OK ? sxfs3_strerror(rc) : strerror(errno));
        unlink(path);
        return 1;
    }
    printf("sxfs-cli: v3 image '%s' created: %llu blocks of 4 KiB, %u-block journal.\n", path,
        (unsigned long long)options.total_blocks, sxfs3_default_journal_blocks(options.total_blocks));
    return 0;
}

static int cmd_info(const char* path) {
    struct image image;
    struct sxfs3_volume* volume = NULL;
    if (volume_open(path, 0, &image, &volume) != 0) {
        return 1;
    }
    const uint64_t blocks = sxfs3_superblock(volume)->total_blocks;
    const int status = volume_close(path, &image, volume, 0);
    if (status == 0) {
        printf("%llu\n", (unsigned long long)(blocks * SECTORS_PER_BLOCK));
    }
    return status;
}

/* --- apply ---------------------------------------------------------------- */

static void chomp(char* line) {
    size_t length = strlen(line);
    while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) {
        line[--length] = '\0';
    }
}

static int path_valid(const char* relative) {
    if (*relative == '\0' || strlen(relative) >= 4096) {
        return 0;
    }
    const char* component = relative;
    for (const char* p = relative;; ++p) {
        if (*p == '/' || *p == '\0') {
            const size_t length = (size_t)(p - component);
            if (length == 0 || !sxfs3_name_valid(component, (uint32_t)length)) {
                return 0;
            }
            if (*p == '\0') {
                return 1;
            }
            component = p + 1;
        }
    }
}

static int create_file(struct sxfs3_volume* volume, const char* relative, uint64_t* ino) {
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    default_owner(relative, 0, &uid, &gid, &mode);
    return sxfs3_create(volume, relative, mode, uid, gid, ino);
}

/* Copies a host file into `relative`, creating it (and its parents) or
 * replacing the contents of an existing file. */
static int apply_file(struct sxfs3_volume* volume, const char* relative, const char* host_path) {
    int fd = open(host_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "sxfs-cli: could not read '%s'.\n", host_path);
        return SXFS3_ERR_IO;
    }
    struct stat host;
    if (fstat(fd, &host) != 0) {
        close(fd);
        return SXFS3_ERR_IO;
    }
    uint64_t ino = 0;
    int rc = sxfs3_lookup(volume, relative, &ino);
    if (rc == SXFS3_OK) {
        struct sxfs3_stat st;
        rc = sxfs3_stat(volume, ino, &st);
        if (rc == SXFS3_OK && sxfs3_mode_type(st.mode) == SXFS3_MODE_SYMLINK) {
            /* A file takes the place of a link, never the link's target. */
            rc = sxfs3_unlink(volume, relative);
            if (rc == SXFS3_OK) {
                rc = create_file(volume, relative, &ino);
            }
        } else if (rc == SXFS3_OK && sxfs3_mode_type(st.mode) != SXFS3_MODE_FILE) {
            rc = SXFS3_ERR_EXISTS;
        } else if (rc == SXFS3_OK) {
            rc = sxfs3_truncate(volume, ino, 0);
        }
    } else if (rc == SXFS3_ERR_NOT_FOUND) {
        rc = make_parents(volume, relative, 0);
        if (rc == SXFS3_OK) {
            rc = create_file(volume, relative, &ino);
        }
    }
    uint8_t* buffer = rc == SXFS3_OK ? malloc(COPY_CHUNK) : NULL;
    if (rc == SXFS3_OK && buffer == NULL) {
        rc = SXFS3_ERR_NO_MEMORY;
    }
    uint64_t offset = 0;
    while (rc == SXFS3_OK) {
        const ssize_t got = read(fd, buffer, COPY_CHUNK);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            rc = SXFS3_ERR_IO;
            break;
        }
        if (got == 0) {
            break;
        }
        rc = sxfs3_write(volume, ino, offset, buffer, (size_t)got);
        offset += (uint64_t)got;
    }
    free(buffer);
    close(fd);
    /* The host file's modification time becomes the inode's, as on v2. */
    if (rc == SXFS3_OK && host.st_mtime > 0) {
        struct sxfs3_attr attr;
        memset(&attr, 0, sizeof(attr));
        attr.mtime = (int64_t)host.st_mtime;
        attr.mtime_ns = (uint32_t)host.st_mtim.tv_nsec;
        rc = sxfs3_set_attr(volume, ino, SXFS3_ATTR_MTIME, &attr);
    }
    return rc;
}

static int apply_symlink(struct sxfs3_volume* volume, const char* relative, const char* target, int if_free) {
    uint64_t ino = 0;
    int rc = sxfs3_lookup(volume, relative, &ino);
    if (rc == SXFS3_OK) {
        /* An existing link is replaced; anything else is a collision. */
        struct sxfs3_stat st;
        rc = sxfs3_stat(volume, ino, &st);
        if (rc == SXFS3_OK && sxfs3_mode_type(st.mode) != SXFS3_MODE_SYMLINK) {
            return if_free ? SXFS3_OK : SXFS3_ERR_EXISTS;
        }
        if (rc == SXFS3_OK) {
            rc = sxfs3_unlink(volume, relative);
        }
    } else if (rc == SXFS3_ERR_NOT_FOUND) {
        rc = make_parents(volume, relative, 0);
    }
    if (rc != SXFS3_OK) {
        return rc;
    }
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    default_owner(relative, 0, &uid, &gid, &mode);
    return sxfs3_symlink(volume, relative, target, strlen(target), uid, gid, NULL);
}

/* A hard link: `relative` becomes another name of the file at `existing`. */
static int apply_link(struct sxfs3_volume* volume, const char* relative, const char* existing) {
    int rc = make_parents(volume, relative, 0);
    return rc == SXFS3_OK ? sxfs3_link(volume, strip_root(existing), relative) : rc;
}

static int apply_owner(struct sxfs3_volume* volume, const char* relative, uint32_t uid, uint32_t gid,
                       uint16_t mode) {
    uint64_t ino = 0;
    int rc = *relative == '\0' ? (ino = sxfs3_root(volume), SXFS3_OK) : sxfs3_lookup(volume, relative, &ino);
    struct sxfs3_stat st;
    if (rc == SXFS3_OK) {
        rc = sxfs3_stat(volume, ino, &st);
    }
    if (rc != SXFS3_OK) {
        return rc;
    }
    /* The manifest's mode carries the type bits; they must match. */
    if ((mode & SXFS3_MODE_TYPE_MASK) != 0 && sxfs3_mode_type(mode) != sxfs3_mode_type(st.mode)) {
        return SXFS3_ERR_EXISTS;
    }
    struct sxfs3_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.mode = (uint16_t)(mode & SXFS3_MODE_PERMISSIONS);
    attr.uid = uid;
    attr.gid = gid;
    return sxfs3_set_attr(volume, ino, SXFS3_ATTR_MODE | SXFS3_ATTR_UID | SXFS3_ATTR_GID, &attr);
}

static int parse_owner(char* rest, char** path, uint32_t* uid, uint32_t* gid, uint16_t* mode) {
    char* fields[4] = {rest, NULL, NULL, NULL};
    for (int i = 1; i < 4; ++i) {
        char* tab = strchr(fields[i - 1], '\t');
        if (tab == NULL) {
            return 0;
        }
        *tab = '\0';
        fields[i] = tab + 1;
    }
    if (strchr(fields[3], '\t') != NULL) {
        return 0;
    }
    char* end = NULL;
    errno = 0;
    const unsigned long u = strtoul(fields[1], &end, 10);
    if (errno != 0 || *fields[1] == '\0' || *end != '\0' || u > UINT32_MAX) {
        return 0;
    }
    const unsigned long g = strtoul(fields[2], &end, 10);
    if (errno != 0 || *fields[2] == '\0' || *end != '\0' || g > UINT32_MAX) {
        return 0;
    }
    const unsigned long m = strtoul(fields[3], &end, 8);
    if (errno != 0 || *fields[3] == '\0' || *end != '\0' || m > 0177777u) {
        return 0;
    }
    *path = fields[0];
    *uid = (uint32_t)u;
    *gid = (uint32_t)g;
    *mode = (uint16_t)m;
    return 1;
}

static int cmd_apply(const char* path, const char* manifest_path) {
    FILE* manifest = strcmp(manifest_path, "-") == 0 ? stdin : fopen(manifest_path, "r");
    if (manifest == NULL) {
        fprintf(stderr, "sxfs-cli: could not open the manifest '%s'.\n", manifest_path);
        return 1;
    }
    struct image image;
    struct sxfs3_volume* volume = NULL;
    if (volume_open(path, 1, &image, &volume) != 0) {
        if (manifest != stdin) {
            fclose(manifest);
        }
        return 1;
    }
    /* One batch: the library commits it in pieces as it grows. */
    int rc = sxfs3_batch_begin(volume);
    int status = rc == SXFS3_OK ? 0 : 1;
    char line[8192];
    unsigned long lineno = 0;
    while (status == 0 && fgets(line, sizeof(line), manifest) != NULL) {
        lineno += 1;
        if (strchr(line, '\n') == NULL && !feof(manifest)) {
            fprintf(stderr, "sxfs-cli: line %lu is longer than the manifest allows.\n", lineno);
            status = 1;
            break;
        }
        chomp(line);
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        char* tab = strchr(line, '\t');
        if (tab == NULL) {
            fprintf(stderr, "sxfs-cli: line %lu is malformed (no TAB): %s\n", lineno, line);
            status = 1;
            break;
        }
        *tab = '\0';
        const char* op = line;
        char* rest = tab + 1;
        const char* what = rest;
        if (strcmp(op, "mkdir") == 0) {
            rest = (char*)strip_root(rest);
            rc = path_valid(rest) ? make_parents(volume, rest, 1) : SXFS3_ERR_INVALID;
        } else if (strcmp(op, "file") == 0 || strcmp(op, "symlink") == 0 ||
                   strcmp(op, "symlink-if-free") == 0 || strcmp(op, "link") == 0) {
            char* second = strchr(rest, '\t');
            if (second == NULL) {
                fprintf(stderr, "sxfs-cli: line %lu: '%s' takes <path> and a second field.\n", lineno, op);
                status = 1;
                break;
            }
            *second = '\0';
            rest = (char*)strip_root(rest);
            what = rest;
            if (!path_valid(rest) || strchr(second + 1, '\t') != NULL) {
                rc = SXFS3_ERR_INVALID;
            } else if (op[0] == 'f') {
                rc = apply_file(volume, rest, second + 1);
            } else if (op[0] == 'l') {
                rc = apply_link(volume, rest, second + 1);
            } else {
                rc = apply_symlink(volume, rest, second + 1, strcmp(op, "symlink-if-free") == 0);
            }
        } else if (strcmp(op, "owner") == 0) {
            char* target = NULL;
            uint32_t uid = 0;
            uint32_t gid = 0;
            uint16_t mode = 0;
            if (!parse_owner(rest, &target, &uid, &gid, &mode)) {
                fprintf(stderr, "sxfs-cli: line %lu: 'owner' takes <path> <uid> <gid> <octal mode>.\n", lineno);
                status = 1;
                break;
            }
            what = target;
            rc = apply_owner(volume, strip_root(target), uid, gid, mode);
        } else {
            fprintf(stderr, "sxfs-cli: unknown operation '%s' on line %lu.\n", op, lineno);
            status = 1;
            break;
        }
        if (rc != SXFS3_OK) {
            fprintf(stderr, "sxfs-cli: line %lu: %s '%s' failed: %s.\n", lineno, op, what, sxfs3_strerror(rc));
            status = exit_code_for(rc);
        }
    }
    if (manifest != stdin) {
        fclose(manifest);
    }
    rc = sxfs3_batch_end(volume);
    if (rc != SXFS3_OK && status == 0) {
        fprintf(stderr, "sxfs-cli: could not commit: %s.\n", sxfs3_strerror(rc));
        status = exit_code_for(rc);
    }
    return volume_close(path, &image, volume, status);
}

/* --- rm ------------------------------------------------------------------- */

static int cmd_rm(const char* path, char** paths, int count, int force) {
    struct image image;
    struct sxfs3_volume* volume = NULL;
    if (volume_open(path, 1, &image, &volume) != 0) {
        return 1;
    }
    int status = 0;
    for (int i = 0; i < count; ++i) {
        const char* relative = strip_root(paths[i]);
        uint64_t ino = 0;
        int rc = sxfs3_lookup(volume, relative, &ino);
        struct sxfs3_stat st;
        if (rc == SXFS3_OK) {
            rc = sxfs3_stat(volume, ino, &st);
        }
        if (rc == SXFS3_OK) {
            rc = sxfs3_mode_type(st.mode) == SXFS3_MODE_DIRECTORY ? sxfs3_rmdir(volume, relative)
                                                                  : sxfs3_unlink(volume, relative);
        }
        if (rc == SXFS3_ERR_NOT_FOUND && force) {
            continue;
        }
        if (rc != SXFS3_OK) {
            fprintf(stderr, "sxfs-cli: rm '%s': %s.\n", paths[i], sxfs3_strerror(rc));
            status = exit_code_for(rc);
        }
    }
    return volume_close(path, &image, volume, status);
}

/* --- extract -------------------------------------------------------------- */

struct entry {
    char* name;
    uint64_t ino;
};

struct entry_list {
    struct entry* v;
    size_t count;
    size_t capacity;
};

static int collect(void* cookie, const char* name, uint32_t length, uint64_t ino, uint8_t type) {
    (void)type;
    struct entry_list* list = cookie;
    if (list->count == list->capacity) {
        const size_t capacity = list->capacity == 0 ? 64 : list->capacity * 2;
        struct entry* grown = realloc(list->v, capacity * sizeof(*grown));
        if (grown == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        list->v = grown;
        list->capacity = capacity;
    }
    char* copy = malloc(length + 1u);
    if (copy == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    memcpy(copy, name, length);
    copy[length] = '\0';
    list->v[list->count].name = copy;
    list->v[list->count].ino = ino;
    list->count += 1;
    return 0;
}

static int entry_order(const void* a, const void* b) {
    return strcmp(((const struct entry*)a)->name, ((const struct entry*)b)->name);
}

struct extract {
    struct sxfs3_volume* volume;
    FILE* owners;
    uint8_t* buffer;
    unsigned long files;
    unsigned long long bytes;
};

static int set_host_mtime(const char* host_path, const struct sxfs3_stat* st, int no_follow) {
    if (st->mtime == 0) {
        return 0;
    }
    const struct timespec times[2] = {{(time_t)st->mtime, (long)st->mtime_ns}, {(time_t)st->mtime, (long)st->mtime_ns}};
    (void)utimensat(AT_FDCWD, host_path, times, no_follow ? AT_SYMLINK_NOFOLLOW : 0);
    return 0;
}

static int extract_file(struct extract* x, const char* host_path, uint64_t ino, const struct sxfs3_stat* st) {
    int fd = open(host_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return SXFS3_ERR_IO;
    }
    int rc = SXFS3_OK;
    uint64_t offset = 0;
    while (rc == SXFS3_OK && offset < st->size) {
        size_t got = 0;
        const uint64_t left = st->size - offset;
        rc = sxfs3_read(x->volume, ino, offset, x->buffer, left < COPY_CHUNK ? (size_t)left : COPY_CHUNK, &got);
        if (rc == SXFS3_OK && got == 0) {
            rc = SXFS3_ERR_CORRUPT;
        }
        if (rc == SXFS3_OK && write(fd, x->buffer, got) != (ssize_t)got) {
            rc = SXFS3_ERR_IO;
        }
        offset += got;
    }
    if (close(fd) != 0 && rc == SXFS3_OK) {
        rc = SXFS3_ERR_IO;
    }
    if (rc != SXFS3_OK) {
        unlink(host_path);
        return rc;
    }
    x->files += 1;
    x->bytes += st->size;
    return set_host_mtime(host_path, st, 0);
}

static int extract_dir(struct extract* x, uint64_t dir, const char* relative, const char* host_dir) {
    struct entry_list list = {NULL, 0, 0};
    int rc = sxfs3_readdir(x->volume, dir, collect, &list);
    if (rc == SXFS3_OK) {
        qsort(list.v, list.count, sizeof(*list.v), entry_order);
    }
    for (size_t i = 0; rc == SXFS3_OK && i < list.count; ++i) {
        char child_relative[4096];
        char host_path[8192];
        const int a = snprintf(child_relative, sizeof(child_relative), "%s%s%s", relative, *relative ? "/" : "",
            list.v[i].name);
        const int b = snprintf(host_path, sizeof(host_path), "%s/%s", host_dir, list.v[i].name);
        if (a < 0 || (size_t)a >= sizeof(child_relative) || b < 0 || (size_t)b >= sizeof(host_path)) {
            rc = SXFS3_ERR_TOO_LONG;
            break;
        }
        struct sxfs3_stat st;
        rc = sxfs3_stat(x->volume, list.v[i].ino, &st);
        if (rc != SXFS3_OK) {
            break;
        }
        if (x->owners != NULL &&
            fprintf(x->owners, "owner\t%s\t%u\t%u\t%o\n", child_relative, st.uid, st.gid, st.mode) < 0) {
            rc = SXFS3_ERR_IO;
            break;
        }
        const uint32_t type = sxfs3_mode_type(st.mode);
        if (type == SXFS3_MODE_DIRECTORY) {
            if (mkdir(host_path, 0755) != 0 && errno != EEXIST) {
                rc = SXFS3_ERR_IO;
                break;
            }
            rc = extract_dir(x, list.v[i].ino, child_relative, host_path);
            if (rc == SXFS3_OK) {
                set_host_mtime(host_path, &st, 0);
            }
        } else if (type == SXFS3_MODE_SYMLINK) {
            char target[SXFS3_MAX_SYMLINK_TARGET + 1];
            size_t length = 0;
            rc = sxfs3_readlink(x->volume, list.v[i].ino, target, sizeof(target), &length);
            if (rc == SXFS3_OK) {
                target[length] = '\0';
                unlink(host_path);
                if (symlink(target, host_path) != 0) {
                    rc = SXFS3_ERR_IO;
                } else {
                    set_host_mtime(host_path, &st, 1);
                }
            }
        } else {
            rc = extract_file(x, host_path, list.v[i].ino, &st);
        }
    }
    for (size_t i = 0; i < list.count; ++i) {
        free(list.v[i].name);
    }
    free(list.v);
    return rc;
}

static int cmd_extract(const char* path, const char* destination, const char* owners_path) {
    struct image image;
    struct sxfs3_volume* volume = NULL;
    if (volume_open(path, 0, &image, &volume) != 0) {
        return 1;
    }
    struct extract x = {volume, NULL, malloc(COPY_CHUNK), 0, 0};
    int rc = x.buffer == NULL ? SXFS3_ERR_NO_MEMORY : SXFS3_OK;
    if (rc == SXFS3_OK && mkdir(destination, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "sxfs-cli: could not create '%s'.\n", destination);
        rc = SXFS3_ERR_IO;
    }
    if (rc == SXFS3_OK && owners_path != NULL) {
        x.owners = fopen(owners_path, "w");
        if (x.owners == NULL) {
            fprintf(stderr, "sxfs-cli: could not write '%s'.\n", owners_path);
            rc = SXFS3_ERR_IO;
        }
    }
    if (rc == SXFS3_OK) {
        rc = extract_dir(&x, sxfs3_root(volume), "", destination);
    }
    if (x.owners != NULL && fclose(x.owners) != 0 && rc == SXFS3_OK) {
        rc = SXFS3_ERR_IO;
    }
    free(x.buffer);
    if (rc != SXFS3_OK) {
        fprintf(stderr, "sxfs-cli: could not extract the image: %s.\n", sxfs3_strerror(rc));
    }
    const int status = volume_close(path, &image, volume, rc == SXFS3_OK ? 0 : 1);
    if (status == 0) {
        printf("sxfs-cli: extracted %lu file(s), %llu bytes.\n", x.files, x.bytes);
    }
    return status;
}

/* --- check / recover ------------------------------------------------------ */

static const char* report_value(const struct sxfs3_text* report, const char* key) {
    const size_t length = strlen(key);
    for (size_t i = 0; i < report->count; ++i) {
        if (strncmp(report->lines[i], key, length) == 0 && report->lines[i][length] == ' ') {
            return report->lines[i] + length + 1;
        }
        if (strcmp(report->lines[i], "tree") == 0) {
            break;
        }
    }
    return NULL;
}

static int cmd_check(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "sxfs-cli: could not read '%s': %s.\n", path, strerror(errno));
        return 1;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || info.st_size < (off_t)BS) {
        fprintf(stderr, "sxfs-cli: '%s' is too small to be a v3 image.\n", path);
        close(fd);
        return 1;
    }
    const uint64_t blocks = (uint64_t)info.st_size / BS;
    /* A private mapping: the validator replays the journal into it, and
     * nothing reaches the file. */
    uint8_t* data = mmap(NULL, (size_t)(blocks * BS), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
    close(fd);
    if (data == MAP_FAILED) {
        fprintf(stderr, "sxfs-cli: could not map '%s': %s.\n", path, strerror(errno));
        return 1;
    }
    struct sxfs3_text report = {NULL, 0, 0};
    const char* why = NULL;
    sxfs3_validate_in_place(data, blocks, &report, &why);
    munmap(data, (size_t)(blocks * BS));

    const char* verdict = report_value(&report, "verdict");
    const char* inodes = report_value(&report, "inodes");
    const char* orphans = report_value(&report, "orphans");
    const char* unreachable = report_value(&report, "unreachable");
    const char* leaked = report_value(&report, "leaked");
    const char* replayed = report_value(&report, "replayed");
    int status = 0;
    if (verdict == NULL || (strcmp(verdict, "ok") != 0 && strcmp(verdict, "readonly") != 0)) {
        fprintf(stderr, "sxfs-cli: '%s' is not a valid SxFS v3 image: %s (%s).\n", path,
            verdict != NULL ? verdict : "no verdict", why != NULL ? why : "no rule named");
        status = 1;
    } else {
        printf("sxfs-cli: '%s' is a valid SxFS v3 image (%llu sectors, %s inodes%s).\n", path,
            (unsigned long long)(blocks * SECTORS_PER_BLOCK), inodes != NULL ? inodes : "?",
            strcmp(verdict, "readonly") == 0 ? ", read-only: an unknown ro_compat feature" : "");
        if (replayed != NULL && strcmp(replayed, "0") != 0) {
            printf("sxfs-cli: '%s': %s journal transaction(s) pending; checked as replayed, image not modified "
                   "('sxfs-cli recover' persists it).\n", path, replayed);
        }
        if (orphans != NULL && strcmp(orphans, "0") != 0) {
            printf("sxfs-cli: '%s': %s inode(s) on the orphan list ('sxfs-cli recover' releases them).\n", path,
                orphans);
        }
        if ((unreachable != NULL && strcmp(unreachable, "0") != 0) || (leaked != NULL && strcmp(leaked, "0") != 0)) {
            fprintf(stderr, "sxfs-cli: '%s': %s unreachable inode(s), %s block(s) marked used that nothing claims.\n",
                path, unreachable != NULL ? unreachable : "?", leaked != NULL ? leaked : "?");
            status = 1;
        }
    }
    sxfs3_text_free(&report);
    return status;
}

static int cmd_recover(const char* path) {
    struct image image;
    struct sxfs3_volume* volume = NULL;
    if (volume_open(path, 1, &image, &volume) != 0) {
        return 1;
    }
    return volume_close(path, &image, volume, 0);
}

/* --- The migration's v3 side ------------------------------------------------
 *
 * sxfs_cli.c's `migrate` walks a v2 image and hands each entry here: the
 * candidate is formatted, filled in one batch, closed, and reopened to
 * compare every entry with what the v2 walk said. */

/* A directory's attributes wait until everything inside it is written:
 * each entry made in a directory moves its modification time. */
struct pending_dir {
    uint64_t ino;
    uint32_t uid;
    uint32_t gid;
    uint16_t permissions;
    uint64_t mtime;
};

struct sxfs3_sink {
    struct image image;
    struct sxfs3_volume* volume;
    struct pending_dir* dirs;
    size_t dir_count;
    size_t dir_capacity;
};

static int sink_defer(struct sxfs3_sink* sink, uint64_t ino, uint32_t uid, uint32_t gid, uint16_t permissions,
                      uint64_t mtime) {
    if (sink->dir_count == sink->dir_capacity) {
        const size_t capacity = sink->dir_capacity == 0 ? 256 : sink->dir_capacity * 2;
        struct pending_dir* grown = realloc(sink->dirs, capacity * sizeof(*grown));
        if (grown == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        sink->dirs = grown;
        sink->dir_capacity = capacity;
    }
    sink->dirs[sink->dir_count++] = (struct pending_dir){ino, uid, gid, permissions, mtime};
    return SXFS3_OK;
}

static int sink_attr(struct sxfs3_volume* volume, uint64_t ino, uint32_t uid, uint32_t gid, uint16_t permissions,
                     uint64_t mtime) {
    struct sxfs3_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.mode = permissions;
    attr.uid = uid;
    attr.gid = gid;
    attr.mtime = (int64_t)mtime;
    attr.atime = (int64_t)mtime;
    return sxfs3_set_attr(volume, ino,
                          SXFS3_ATTR_MODE | SXFS3_ATTR_UID | SXFS3_ATTR_GID | SXFS3_ATTR_MTIME | SXFS3_ATTR_ATIME, &attr);
}

int sxfs3_sink_create(const char* path, uint32_t sectors, struct sxfs3_sink** out) {
    char text[24];
    snprintf(text, sizeof(text), "%u", sectors);
    if (cmd_create(path, text) != 0) {
        return SXFS3_ERR_INVALID;
    }
    struct sxfs3_sink* sink = calloc(1, sizeof(*sink));
    if (sink == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    if (volume_open(path, 1, &sink->image, &sink->volume) != 0) {
        free(sink);
        return SXFS3_ERR_IO;
    }
    *out = sink;
    return sxfs3_batch_begin(sink->volume);
}

int sxfs3_sink_root(struct sxfs3_sink* sink, uint32_t uid, uint32_t gid, uint16_t permissions, uint64_t mtime) {
    return sink_defer(sink, sxfs3_root(sink->volume), uid, gid, permissions, mtime);
}

int sxfs3_sink_directory(struct sxfs3_sink* sink, const char* relative, uint32_t uid, uint32_t gid,
                         uint16_t permissions, uint64_t mtime) {
    uint64_t ino = 0;
    int rc = sxfs3_lookup(sink->volume, relative, &ino);
    if (rc == SXFS3_ERR_NOT_FOUND) {
        rc = make_parents(sink->volume, relative, 0);
        if (rc == SXFS3_OK) {
            rc = sxfs3_mkdir(sink->volume, relative, permissions, uid, gid, &ino);
        }
    }
    return rc == SXFS3_OK ? sink_defer(sink, ino, uid, gid, permissions, mtime) : rc;
}

int sxfs3_sink_file(struct sxfs3_sink* sink, const char* relative, const void* data, uint64_t size, uint32_t uid,
                    uint32_t gid, uint16_t permissions, uint64_t mtime) {
    uint64_t ino = 0;
    int rc = make_parents(sink->volume, relative, 0);
    if (rc == SXFS3_OK) {
        rc = sxfs3_create(sink->volume, relative, permissions, uid, gid, &ino);
    }
    const uint8_t* bytes = data;
    for (uint64_t at = 0; rc == SXFS3_OK && at < size; at += COPY_CHUNK) {
        const uint64_t left = size - at;
        rc = sxfs3_write(sink->volume, ino, at, bytes + at, left < COPY_CHUNK ? (size_t)left : COPY_CHUNK);
    }
    return rc == SXFS3_OK ? sink_attr(sink->volume, ino, uid, gid, permissions, mtime) : rc;
}

int sxfs3_sink_close(struct sxfs3_sink* sink) {
    int rc = SXFS3_OK;
    /* Deepest last in, first out: a directory's attributes after its
     * children's, though setting attributes moves no parent's time. */
    for (size_t i = sink->dir_count; rc == SXFS3_OK && i-- > 0;) {
        const struct pending_dir* d = &sink->dirs[i];
        rc = sink_attr(sink->volume, d->ino, d->uid, d->gid, d->permissions, d->mtime);
    }
    free(sink->dirs);
    const int ended = sxfs3_batch_end(sink->volume);
    rc = rc == SXFS3_OK ? ended : rc;
    const int closed = volume_close("candidate", &sink->image, sink->volume, rc == SXFS3_OK ? 0 : 1);
    free(sink);
    return rc == SXFS3_OK && closed == 0 ? SXFS3_OK : SXFS3_ERR_IO;
}

int sxfs3_sink_open_check(const char* path, struct sxfs3_sink** out) {
    struct sxfs3_sink* sink = calloc(1, sizeof(*sink));
    if (sink == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    if (volume_open(path, 0, &sink->image, &sink->volume) != 0) {
        free(sink);
        return SXFS3_ERR_IO;
    }
    *out = sink;
    return SXFS3_OK;
}

/* Whether `relative` ("" for the root) holds what the v2 entry did: its kind,
 * owner, permissions, time and, for a file, its bytes. 0 when it does. */
int sxfs3_sink_compare(struct sxfs3_sink* sink, const char* relative, int directory, const void* data,
                       uint64_t size, uint32_t uid, uint32_t gid, uint16_t permissions, uint64_t mtime) {
    uint64_t ino = 0;
    int rc = *relative == '\0' ? (ino = sxfs3_root(sink->volume), SXFS3_OK) : sxfs3_lookup(sink->volume, relative, &ino);
    struct sxfs3_stat st;
    if (rc == SXFS3_OK) {
        rc = sxfs3_stat(sink->volume, ino, &st);
    }
    if (rc != SXFS3_OK) {
        return rc;
    }
    const uint32_t want = directory ? SXFS3_MODE_DIRECTORY : SXFS3_MODE_FILE;
    if (sxfs3_mode_type(st.mode) != want || st.uid != uid || st.gid != gid ||
        (st.mode & SXFS3_MODE_PERMISSIONS) != permissions || (uint64_t)st.mtime != mtime ||
        (!directory && st.size != size)) {
        return SXFS3_ERR_CORRUPT;
    }
    if (directory || size == 0) {
        return SXFS3_OK;
    }
    uint8_t* buffer = malloc(COPY_CHUNK);
    if (buffer == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    const uint8_t* bytes = data;
    for (uint64_t at = 0; rc == SXFS3_OK && at < size; at += COPY_CHUNK) {
        const uint64_t left = size - at;
        const size_t piece = left < COPY_CHUNK ? (size_t)left : COPY_CHUNK;
        size_t got = 0;
        rc = sxfs3_read(sink->volume, ino, at, buffer, piece, &got);
        if (rc == SXFS3_OK && (got != piece || memcmp(buffer, bytes + at, piece) != 0)) {
            rc = SXFS3_ERR_CORRUPT;
        }
    }
    free(buffer);
    return rc;
}

/* The number of inodes the candidate holds, for the count check. */
uint64_t sxfs3_sink_inodes(struct sxfs3_sink* sink) {
    return sxfs3_superblock(sink->volume)->used_inodes;
}

int sxfs3_sink_close_check(struct sxfs3_sink* sink) {
    const int closed = volume_close("candidate", &sink->image, sink->volume, 0);
    free(sink);
    return closed == 0 ? SXFS3_OK : SXFS3_ERR_IO;
}

int sxfs3_cli_check(const char* path) {
    return cmd_check(path);
}

/* --- Dispatch ------------------------------------------------------------- */

int sxfs3_cli_main(int argc, char** argv) {
    const char* command = argv[1];
    if (strcmp(command, "create") == 0 && argc == 5 && strcmp(argv[2], "--v3") == 0) {
        return cmd_create(argv[3], argv[4]);
    }
    if (strcmp(command, "info") == 0 && argc == 3) {
        return cmd_info(argv[2]);
    }
    if (strcmp(command, "check") == 0 && argc == 3) {
        return cmd_check(argv[2]);
    }
    if (strcmp(command, "recover") == 0 && argc == 3) {
        return cmd_recover(argv[2]);
    }
    if (strcmp(command, "apply") == 0 && argc == 4) {
        return cmd_apply(argv[2], argv[3]);
    }
    if (strcmp(command, "extract") == 0 && (argc == 4 || argc == 5)) {
        return cmd_extract(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    }
    if (strcmp(command, "rm") == 0) {
        const int force = argc > 2 && strcmp(argv[2], "-f") == 0;
        const int first = force ? 3 : 2;
        if (argc >= first + 2) {
            return cmd_rm(argv[first], &argv[first + 1], argc - first - 1, force);
        }
    }
    if (strcmp(command, "repair") == 0) {
        fprintf(stderr, "sxfs-cli: repair has no v3 version; 'sxfs-cli check' reports what is wrong.\n");
        return 1;
    }
    return 2;
}
