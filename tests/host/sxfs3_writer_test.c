/*
 * sxfs3_writer_test.c -- libsxfs3 writes volumes the readers accept.
 *
 * Each scenario formats a volume in memory with libsxfs3, changes it through
 * the library while a model in this file tracks what every path should hold,
 * and then hands the image to the C validator (sxfs3_validator.c): the
 * verdict must be "ok", nothing leaked, unreachable or orphaned, and the
 * report's tree must be the model's, down to each file's contents checksum.
 *
 *   writer-basic       every kind of inode and operation: inline and extent
 *                      files, holes, unwritten extents, trees with nodes,
 *                      symbolic links up to 4095 bytes, hard links, xattrs,
 *                      renames, truncates, the orphan path
 *   writer-bigdir      one directory grown past the first index split and
 *                      past a root of depth 1, then half emptied; listed in
 *                      (hash, name) order, resumed at every name, while
 *                      names are added and removed (sxfs3_readdir_after)
 *   writer-multigroup  allocation spilling from group 0 into group 1
 *   writer-full        errors (full volume, existing names, non-empty
 *                      directories) leave the volume valid
 *   writer-large       offsets past 4 GiB (read back through the library;
 *                      the validator would checksum gigabytes of zeros)
 *   writer-held        files unlinked or replaced while a holder has them:
 *                      kept on the orphan list, readable and writable, freed
 *                      by sxfs3_release or by the open after a power cut
 *   power cuts         a workload recorded write by write; every prefix of
 *                      it, and reordered tails within an ordering point,
 *                      must validate as the state after some prefix of the
 *                      commits, and libsxfs3 must recover it
 *
 * With --out DIR the final images, the manifest and the C reports are
 * written there for tests/host/sxfs3_format_test.py, which checks them with
 * the independent Python reader as well.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sxfs3.h"
#include "sxfs3_validator.h"

#define BS SXFS3_BLOCK_SIZE

static int failures;
static const char* out_dir;
static FILE* manifest;

static void die(const char* format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "sxfs3-writer-test: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    exit(2);
}

static void fail(const char* format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "FAIL ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    ++failures;
}

static void* xmalloc(size_t size) {
    void* p = calloc(1, size == 0 ? 1 : size);
    if (p == NULL) {
        die("out of memory");
    }
    return p;
}

#define CHECK(expression)                                                                           \
    do {                                                                                            \
        const int check_rc_ = (expression);                                                         \
        if (check_rc_ != SXFS3_OK) {                                                                \
            die("%s:%d: %s -> %s", __FILE__, __LINE__, #expression, sxfs3_strerror(check_rc_));      \
        }                                                                                           \
    } while (0)

#define EXPECT_RC(expression, want)                                                                  \
    do {                                                                                             \
        const int expect_rc_ = (expression);                                                         \
        if (expect_rc_ != (want)) {                                                                  \
            fail("%s:%d: %s -> %s, expected %s", __FILE__, __LINE__, #expression,                     \
                 sxfs3_strerror(expect_rc_), sxfs3_strerror(want));                                  \
        }                                                                                            \
    } while (0)

/* ===================================================================== */
/* The memory device, and the recorder of the power-cut tests             */
/* ===================================================================== */

struct op {
    uint64_t block; /* UINT64_MAX: a flush */
    uint8_t* data;
};

/* The replay window: for every block a transaction still in the journal
 * (not yet checkpointed) logged, the checksum of its latest logged copy. A
 * write outside the journal to such a block must carry exactly that copy
 * (it is the home write); anything else would be overwritten by a replay
 * after a power cut. That is what "Freed blocks" in SXFS_V3_FORMAT.md
 * protects, checked on every write of every scenario. */
struct window {
    uint64_t* keys; /* UINT64_MAX: empty */
    uint32_t* sums;
    size_t slots;
    uint64_t journal_block;
    uint32_t journal_blocks;
    uint64_t tags[SXFS3_JOURNAL_DESC_TAGS];
    uint32_t tag_count;
    uint32_t tag_next;
    unsigned violations;
};

struct device {
    uint8_t* data;
    uint64_t blocks;
    int64_t clock;
    int recording;
    struct op* ops;
    size_t op_count;
    size_t op_capacity;
    struct window window;
};

static void window_clear(struct window* w) {
    for (size_t i = 0; i < w->slots; ++i) {
        w->keys[i] = UINT64_MAX;
    }
}

static size_t window_slot(const struct window* w, uint64_t block) {
    size_t s = (size_t)((block * 0x9E3779B97F4A7C15ull) >> 17) % w->slots;
    while (w->keys[s] != UINT64_MAX && w->keys[s] != block) {
        s = (s + 1u) % w->slots;
    }
    return s;
}

/* Called once the volume is formatted: the journal's place is fixed. */
static void window_start(struct device* d) {
    struct window* w = &d->window;
    const struct sxfs3_superblock* sb = (const struct sxfs3_superblock*)d->data;
    w->journal_block = sb->journal_block;
    w->journal_blocks = sb->journal_blocks;
    w->slots = 4u * sb->journal_blocks + 64u;
    w->keys = realloc(w->keys, w->slots * sizeof(*w->keys));
    w->sums = realloc(w->sums, w->slots * sizeof(*w->sums));
    if (w->keys == NULL || w->sums == NULL) {
        die("out of memory");
    }
    window_clear(w);
    w->tag_count = w->tag_next = 0;
}

/* A fingerprint of a block's contents for the window: not a checksum of
 * the format, only fast. */
static uint32_t fingerprint(const uint8_t* data) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < BS; i += 8) {
        uint64_t word;
        memcpy(&word, data + i, 8);
        h = (h ^ word) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return (uint32_t)(h ^ (h >> 32));
}

static void window_write(struct device* d, uint64_t block, const uint8_t* data) {
    struct window* w = &d->window;
    if (w->slots == 0) {
        return;
    }
    const uint32_t sum = fingerprint(data);
    if (block >= w->journal_block && block < w->journal_block + w->journal_blocks) {
        const struct sxfs3_block_header* header = (const struct sxfs3_block_header*)data;
        if (block == w->journal_block) {
            window_clear(w); /* a checkpoint: what was logged is home */
        } else if (w->tag_next < w->tag_count) {
            const size_t s = window_slot(w, w->tags[w->tag_next++]);
            w->keys[s] = w->tags[w->tag_next - 1u];
            w->sums[s] = sum;
        } else if (header->magic == SXFS3_KIND_JOURNAL_DESC) {
            const struct sxfs3_journal_descriptor* desc = (const struct sxfs3_journal_descriptor*)data;
            w->tag_count = desc->count <= SXFS3_JOURNAL_DESC_TAGS ? desc->count : 0;
            memcpy(w->tags, desc->tags, w->tag_count * sizeof(w->tags[0]));
            w->tag_next = 0;
        }
        return;
    }
    const size_t s = window_slot(w, block);
    if (w->keys[s] == block && w->sums[s] != sum) {
        if (w->violations++ == 0) {
            fail("block %" PRIu64 " overwritten while a different copy of it waits in the journal", block);
        }
    }
}

static void record(struct device* d, uint64_t block, const void* data) {
    if (d->op_count == d->op_capacity) {
        d->op_capacity = d->op_capacity == 0 ? 1024 : d->op_capacity * 2;
        d->ops = realloc(d->ops, d->op_capacity * sizeof(*d->ops));
        if (d->ops == NULL) {
            die("out of memory");
        }
    }
    struct op* op = &d->ops[d->op_count++];
    op->block = block;
    op->data = NULL;
    if (data != NULL) {
        op->data = xmalloc(BS);
        memcpy(op->data, data, BS);
    }
}

static int dev_read(void* cookie, uint64_t block, uint32_t count, void* buffer) {
    struct device* d = cookie;
    if (block + count > d->blocks) {
        return -1;
    }
    memcpy(buffer, d->data + block * BS, (size_t)count * BS);
    return 0;
}

static int dev_write(void* cookie, uint64_t block, uint32_t count, const void* buffer) {
    struct device* d = cookie;
    if (block + count > d->blocks) {
        return -1;
    }
    memcpy(d->data + block * BS, buffer, (size_t)count * BS);
    for (uint32_t i = 0; i < count; ++i) {
        window_write(d, block + i, (const uint8_t*)buffer + (size_t)i * BS);
    }
    if (d->recording) {
        for (uint32_t i = 0; i < count; ++i) {
            record(d, block + i, (const uint8_t*)buffer + (size_t)i * BS);
        }
    }
    return 0;
}

static int dev_flush(void* cookie) {
    struct device* d = cookie;
    if (d->recording) {
        record(d, UINT64_MAX, NULL);
    }
    return 0;
}

static int64_t dev_now(void* cookie, uint32_t* ns) {
    struct device* d = cookie;
    ++d->clock;
    *ns = (uint32_t)((d->clock * 7919u) % 1000000000u);
    return 1765324800 + d->clock / 16;
}

static struct sxfs3_backend backend_of(struct device* d) {
    struct sxfs3_backend b = {d, dev_read, dev_write, dev_flush, dev_now};
    return b;
}

static void device_init(struct device* d, uint64_t blocks) {
    memset(d, 0, sizeof(*d));
    d->blocks = blocks;
    d->data = xmalloc((size_t)blocks * BS);
}

static void device_free(struct device* d) {
    for (size_t i = 0; i < d->op_count; ++i) {
        free(d->ops[i].data);
    }
    free(d->ops);
    free(d->data);
    free(d->window.keys);
    free(d->window.sums);
    memset(d, 0, sizeof(*d));
}

static void format(struct device* d, uint32_t journal) {
    struct sxfs3_mkfs_options o;
    memset(&o, 0, sizeof(o));
    o.total_blocks = d->blocks;
    o.journal_blocks = journal;
    for (int i = 0; i < 16; ++i) {
        o.uuid[i] = (uint8_t)(0xA0 + i * 7);
        o.hash_seed[i] = (uint8_t)(0x31 + i * 13);
    }
    o.label = "SXFS3-WRITER";
    o.root_mode = 0755;
    struct sxfs3_backend b = backend_of(d);
    CHECK(sxfs3_mkfs(&b, &o));
    window_start(d);
}

static struct sxfs3_volume* mount(struct device* d) {
    struct sxfs3_backend b = backend_of(d);
    struct sxfs3_volume* v;
    CHECK(sxfs3_open(&b, SXFS3_OPEN_WRITE, &v, NULL));
    return v;
}

/* ===================================================================== */
/* The model                                                              */
/* ===================================================================== */

struct object {
    char type; /* f, d, l */
    uint8_t* data;
    uint64_t size;
    uint16_t perm;
    uint32_t uid;
    uint32_t gid;
    uint32_t links;
};

struct name {
    char* path; /* "/a/b" */
    struct object* object;
};

struct model {
    struct name* names;
    size_t count;
    size_t capacity;
};

static struct object* object_new(char type, uint16_t perm) {
    struct object* o = xmalloc(sizeof(*o));
    o->type = type;
    o->perm = perm;
    o->links = 1;
    return o;
}

static struct name* model_find(struct model* m, const char* path) {
    for (size_t i = 0; i < m->count; ++i) {
        if (strcmp(m->names[i].path, path) == 0) {
            return &m->names[i];
        }
    }
    return NULL;
}

static void model_add(struct model* m, const char* path, struct object* o) {
    if (m->count == m->capacity) {
        m->capacity = m->capacity == 0 ? 64 : m->capacity * 2;
        m->names = realloc(m->names, m->capacity * sizeof(*m->names));
        if (m->names == NULL) {
            die("out of memory");
        }
    }
    m->names[m->count].path = strdup(path);
    m->names[m->count].object = o;
    ++m->count;
}

static void model_drop(struct model* m, const char* path) {
    for (size_t i = 0; i < m->count; ++i) {
        if (strcmp(m->names[i].path, path) == 0) {
            struct object* o = m->names[i].object;
            if (--o->links == 0) {
                free(o->data);
                free(o);
            }
            free(m->names[i].path);
            m->names[i] = m->names[--m->count];
            return;
        }
    }
    die("model has no %s", path);
}

/* Renames `from` and everything under it. */
static void model_move(struct model* m, const char* from, const char* to) {
    if (model_find(m, to) != NULL) {
        model_drop(m, to);
    }
    const size_t length = strlen(from);
    for (size_t i = 0; i < m->count; ++i) {
        char* p = m->names[i].path;
        if (strcmp(p, from) == 0 || (strncmp(p, from, length) == 0 && p[length] == '/')) {
            char* moved = xmalloc(strlen(to) + strlen(p + length) + 1);
            sprintf(moved, "%s%s", to, p + length);
            free(p);
            m->names[i].path = moved;
        }
    }
}

static void model_write(struct object* o, uint64_t offset, const void* data, size_t length) {
    if (offset + length > o->size) {
        o->data = realloc(o->data, (size_t)(offset + length));
        memset(o->data + o->size, 0, (size_t)(offset + length - o->size));
        o->size = offset + length;
    }
    memcpy(o->data + offset, data, length);
}

static void model_truncate(struct object* o, uint64_t size) {
    if (size > o->size) {
        o->data = realloc(o->data, (size_t)size);
        memset(o->data + o->size, 0, (size_t)(size - o->size));
    }
    o->size = size;
}

static void model_free(struct model* m) {
    while (m->count > 0) {
        model_drop(m, m->names[0].path);
    }
    free(m->names);
    memset(m, 0, sizeof(*m));
}

/* ---- operations on both ---- */

struct world {
    struct device dev;
    struct sxfs3_volume* v;
    struct model m;
};

static void w_mkdir(struct world* w, const char* path, uint16_t perm) {
    CHECK(sxfs3_mkdir(w->v, path, perm, 0, 0, NULL));
    model_add(&w->m, path, object_new('d', perm));
}

static uint64_t ino_of(struct world* w, const char* path) {
    uint64_t ino;
    CHECK(sxfs3_lookup(w->v, path, &ino));
    return ino;
}

static void w_create(struct world* w, const char* path, uint16_t perm, uint32_t uid, uint32_t gid) {
    CHECK(sxfs3_create(w->v, path, perm, uid, gid, NULL));
    struct object* o = object_new('f', perm);
    o->uid = uid;
    o->gid = gid;
    model_add(&w->m, path, o);
}

static void w_write(struct world* w, const char* path, uint64_t offset, const void* data, size_t length) {
    CHECK(sxfs3_write(w->v, ino_of(w, path), offset, data, length));
    model_write(model_find(&w->m, path)->object, offset, data, length);
}

static void w_truncate(struct world* w, const char* path, uint64_t size) {
    CHECK(sxfs3_truncate(w->v, ino_of(w, path), size));
    model_truncate(model_find(&w->m, path)->object, size);
}

static void w_symlink(struct world* w, const char* path, const char* target, size_t length) {
    CHECK(sxfs3_symlink(w->v, path, target, length, 0, 0, NULL));
    struct object* o = object_new('l', 0777);
    model_write(o, 0, target, length);
    model_add(&w->m, path, o);
}

static void w_link(struct world* w, const char* existing, const char* path) {
    CHECK(sxfs3_link(w->v, existing, path));
    struct object* o = model_find(&w->m, existing)->object;
    ++o->links;
    model_add(&w->m, path, o);
}

static void w_unlink(struct world* w, const char* path) {
    CHECK(sxfs3_unlink(w->v, path));
    model_drop(&w->m, path);
}

static void w_rmdir(struct world* w, const char* path) {
    CHECK(sxfs3_rmdir(w->v, path));
    model_drop(&w->m, path);
}

static void w_rename(struct world* w, const char* from, const char* to) {
    CHECK(sxfs3_rename(w->v, from, to));
    model_move(&w->m, from, to);
}

static void pattern(uint8_t* data, size_t length, uint32_t seed) {
    for (size_t i = 0; i < length; ++i) {
        data[i] = (uint8_t)(seed * 131u + i * 7u + (i >> 11) * 3u);
    }
}

static void w_fill(struct world* w, const char* path, uint64_t offset, size_t length, uint32_t seed) {
    uint8_t* data = xmalloc(length);
    pattern(data, length, seed);
    w_write(w, path, offset, data, length);
    free(data);
}

/* ===================================================================== */
/* Checking                                                               */
/* ===================================================================== */

static int line_order(const void* a, const void* b) {
    return strcmp(*(char* const*)a, *(char* const*)b);
}

/* The report's tree section the model predicts, using the library's stat
 * for what the model does not track (numbers, generations, times, directory
 * sizes). */
static void expected_tree(struct world* w, struct sxfs3_text* out) {
    struct sxfs3_text lines = {0};
    for (size_t i = 0; i <= w->m.count; ++i) {
        const char* path = i < w->m.count ? w->m.names[i].path : "/";
        struct object root = {'d', NULL, 0, 0, 0, 0, 1};
        const struct object* o = i < w->m.count ? w->m.names[i].object : &root;
        uint64_t ino;
        CHECK(sxfs3_lookup(w->v, path, &ino));
        struct sxfs3_stat st;
        CHECK(sxfs3_stat(w->v, ino, &st));
        char crc[16] = "-";
        uint64_t size = st.size;
        uint16_t perm = st.mode & SXFS3_MODE_PERMISSIONS;
        if (o->type != 'd') {
            snprintf(crc, sizeof(crc), "%08x", sxfs3_crc32c(0, o->data, (size_t)o->size));
            size = o->size;
        }
        if (i < w->m.count) {
            perm = o->perm;
        }
        char line[1400];
        snprintf(line, sizeof(line), "%s %c %04o %u %u %" PRIu64 " %u %" PRIu64 " %u %" PRId64 ".%09u %s", path,
                 o->type, perm, i < w->m.count ? o->uid : st.uid, i < w->m.count ? o->gid : st.gid, size,
                 o->type == 'd' ? 1u : o->links, ino, st.generation, st.mtime, st.mtime_ns, crc);
        sxfs3_text_add(&lines, line);
    }
    qsort(lines.lines, lines.count, sizeof(*lines.lines), line_order);
    for (size_t i = 0; i < lines.count; ++i) {
        sxfs3_text_add(out, lines.lines[i]);
    }
    sxfs3_text_free(&lines);
}

static void write_image(const char* path, const struct device* d) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)(d->blocks * BS)) != 0) {
        die("cannot write %s: %s", path, strerror(errno));
    }
    static const uint8_t zero[BS];
    for (uint64_t block = 0; block < d->blocks; ++block) {
        const uint8_t* data = d->data + block * BS;
        if (memcmp(data, zero, BS) != 0 && pwrite(fd, data, BS, (off_t)(block * BS)) != (ssize_t)BS) {
            die("cannot write %s: %s", path, strerror(errno));
        }
    }
    close(fd);
}

static const char* find_line(const struct sxfs3_text* report, const char* prefix) {
    for (size_t i = 0; i < report->count; ++i) {
        if (strncmp(report->lines[i], prefix, strlen(prefix)) == 0) {
            return report->lines[i];
        }
    }
    return "";
}

/* Validates the device against the model (the volume must be open, so the
 * library can stat), then closes the volume, validates again and publishes
 * the closed image. */
static void verify(struct world* w, const char* name) {
    struct sxfs3_text expected = {0};
    expected_tree(w, &expected);
    CHECK(sxfs3_close(w->v));
    w->v = NULL;

    struct sxfs3_text report = {0};
    const char* why = NULL;
    sxfs3_validate(w->dev.data, w->dev.blocks, &report, &why);
    int ok = report.count > 0 && strcmp(report.lines[0], "verdict ok") == 0;
    if (!ok) {
        fail("%s: %s (%s)", name, report.count > 0 ? report.lines[0] : "no report", why ? why : "");
    }
    if (ok && (strcmp(find_line(&report, "orphans "), "orphans 0") != 0 ||
               strcmp(find_line(&report, "unreachable "), "unreachable 0") != 0 ||
               strcmp(find_line(&report, "leaked "), "leaked 0") != 0)) {
        fail("%s: %s, %s, %s", name, find_line(&report, "orphans "), find_line(&report, "unreachable "),
             find_line(&report, "leaked "));
        ok = 0;
    }
    if (ok) {
        size_t start = 0;
        while (start < report.count && strcmp(report.lines[start], "tree") != 0) {
            ++start;
        }
        ++start;
        if (report.count - start != expected.count) {
            fail("%s: the validator lists %zu names, the model %zu", name, report.count - start, expected.count);
        }
        for (size_t i = 0; i < expected.count && start + i < report.count; ++i) {
            if (strcmp(report.lines[start + i], expected.lines[i]) != 0) {
                fail("%s: tree differs\n  validator: %s\n  model:     %s", name, report.lines[start + i],
                     expected.lines[i]);
                break;
            }
        }
    }
    /* libsxfs3's own check must agree: nothing wrong, the same inodes. */
    {
        struct sxfs3_backend b = backend_of(&w->dev);
        struct sxfs3_volume* ro = NULL;
        struct sxfs3_check_report check;
        char inodes[48];
        if (sxfs3_open(&b, 0, &ro, NULL) != SXFS3_OK || sxfs3_check(ro, &check) != SXFS3_OK) {
            fail("%s: sxfs3_check did not run", name);
        } else {
            snprintf(inodes, sizeof(inodes), "inodes %" PRIu64, check.inodes);
            if (check.leaked || check.lost || check.double_claimed || check.unreachable || check.bad ||
                check.unreadable_dirs || check.orphans || strcmp(find_line(&report, "inodes "), inodes) != 0) {
                fail("%s: sxfs3_check: %s, leaked %" PRIu64 ", lost %" PRIu64 ", double %" PRIu64
                     ", unreachable %" PRIu64 ", bad %" PRIu64 ", unreadable %" PRIu64 ", orphans %" PRIu64,
                     name, inodes, check.leaked, check.lost, check.double_claimed, check.unreachable, check.bad,
                     check.unreadable_dirs, check.orphans);
            }
        }
        if (ro != NULL) {
            sxfs3_close(ro);
        }
    }
    if (out_dir != NULL) {
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s.img", out_dir, name);
        write_image(path, &w->dev);
        snprintf(path, sizeof(path), "%s/%s.c.txt", out_dir, name);
        FILE* file = fopen(path, "w");
        if (file == NULL) {
            die("cannot write %s", path);
        }
        for (size_t i = 0; i < report.count; ++i) {
            fprintf(file, "%s\n", report.lines[i]);
        }
        fclose(file);
        fprintf(manifest, "%s ok\n", name);
    }
    sxfs3_text_free(&report);
    sxfs3_text_free(&expected);
    printf("%s: %s\n", name, ok ? "ok" : "FAILED");
}

/* Every file reads back through the library as the model holds it. */
static void read_back(struct world* w, const char* name) {
    for (size_t i = 0; i < w->m.count; ++i) {
        const struct object* o = w->m.names[i].object;
        const uint64_t ino = ino_of(w, w->m.names[i].path);
        if (o->type == 'f') {
            uint8_t* data = xmalloc((size_t)o->size + 1);
            size_t got;
            CHECK(sxfs3_read(w->v, ino, 0, data, (size_t)o->size + 1, &got));
            if (got != o->size || (o->size != 0 && memcmp(data, o->data, (size_t)o->size) != 0)) {
                fail("%s: %s reads back wrong", name, w->m.names[i].path);
            }
            free(data);
        } else if (o->type == 'l') {
            char target[SXFS3_MAX_SYMLINK_TARGET];
            size_t length;
            CHECK(sxfs3_readlink(w->v, ino, target, sizeof(target), &length));
            if (length != o->size || (length != 0 && memcmp(target, o->data, length) != 0)) {
                fail("%s: %s's target reads back wrong", name, w->m.names[i].path);
            }
        }
    }
}

/* ===================================================================== */
/* Scenarios                                                              */
/* ===================================================================== */

static void world_begin(struct world* w, uint64_t blocks, uint32_t journal) {
    memset(w, 0, sizeof(*w));
    device_init(&w->dev, blocks);
    format(&w->dev, journal);
    w->v = mount(&w->dev);
}

static void world_end(struct world* w) {
    if (w->v != NULL) {
        sxfs3_close(w->v);
    }
    model_free(&w->m);
    device_free(&w->dev);
}

static void scenario_basic(void) {
    struct world w;
    world_begin(&w, 16384, 0);

    w_create(&w, "/empty", 0644, 0, 0);
    w_create(&w, "/small", 0640, 1000, 100);
    w_write(&w, "/small", 0, "Hello from libsxfs3.\n", 21);
    w_create(&w, "/exact", 0644, 0, 0);
    w_fill(&w, "/exact", 0, 128, 1);
    w_create(&w, "/grown", 0644, 0, 0);
    w_fill(&w, "/grown", 0, 100, 2);
    w_fill(&w, "/grown", 100, 29, 3); /* 129 bytes: leaves the inode */
    w_create(&w, "/mid", 0644, 0, 0);
    w_fill(&w, "/mid", 0, 5000, 4);
    w_create(&w, "/mega", 0600, 0, 0);
    w_fill(&w, "/mega", 0, 1u << 20, 5);
    w_fill(&w, "/mega", 12345, 7000, 6); /* overwrite in place */

    /* Holes and unwritten extents. */
    w_create(&w, "/sparse", 0644, 0, 0);
    w_fill(&w, "/sparse", 3u * BS + 100u, 50, 7);
    w_fill(&w, "/sparse", 40u * BS, 3000, 8);
    {
        const uint64_t ino = ino_of(&w, "/sparse");
        CHECK(sxfs3_fallocate(w.v, ino, 10u * BS, 8u * BS));
        w_fill(&w, "/sparse", 12u * BS + 10u, 2u * BS, 9); /* into the unwritten run */
        CHECK(sxfs3_fallocate(w.v, ino, 60u * BS, 3u * BS + 5u)); /* past the end: grows the size */
        model_truncate(model_find(&w.m, "/sparse")->object, 63u * BS + 5u);
    }

    /* Truncation: shrink inside a block, grow again (zeros), shrink to zero. */
    w_create(&w, "/trunc", 0644, 0, 0);
    w_fill(&w, "/trunc", 0, 6u * BS, 10);
    w_truncate(&w, "/trunc", 2u * BS + 77u);
    w_truncate(&w, "/trunc", 5u * BS);
    w_create(&w, "/zeroed", 0644, 0, 0);
    w_fill(&w, "/zeroed", 0, 3u * BS, 11);
    w_truncate(&w, "/zeroed", 0);
    w_create(&w, "/inline-trunc", 0644, 0, 0);
    w_fill(&w, "/inline-trunc", 0, 90, 12);
    w_truncate(&w, "/inline-trunc", 40);
    w_truncate(&w, "/inline-trunc", 300); /* leaves the inode, zeros past 40 */

    /* Fragmented files: two files written one block at a time, alternately,
     * so neither gets two adjacent blocks. 900 extents need a tree of depth
     * 2 (5 x 169 = 845 fit in depth 1). */
    w_create(&w, "/frag-a", 0644, 0, 0);
    w_create(&w, "/frag-b", 0644, 0, 0);
    {
        uint8_t block[BS];
        for (uint32_t i = 0; i < 900; ++i) {
            pattern(block, BS, 100u + i);
            w_write(&w, "/frag-a", (uint64_t)i * BS, block, BS);
            pattern(block, BS, 5000u + i);
            w_write(&w, "/frag-b", (uint64_t)i * BS, block, BS);
        }
    }
    {
        struct sxfs3_stat st;
        CHECK(sxfs3_stat(w.v, ino_of(&w, "/frag-a"), &st));
        if (st.allocated_blocks != 900u + 7u) { /* six leaf nodes and one above them */
            fail("writer-basic: /frag-a has no extent nodes (%" PRIu64 " blocks)", st.allocated_blocks);
        }
    }
    w_truncate(&w, "/frag-a", 700u * BS + 9u); /* drops a level of the tree */
    {
        struct sxfs3_stat st;
        CHECK(sxfs3_stat(w.v, ino_of(&w, "/frag-a"), &st));
        if (st.allocated_blocks != 701u + 5u) {
            fail("writer-basic: /frag-a holds %" PRIu64 " blocks after the truncate", st.allocated_blocks);
        }
    }

    /* Directories, symbolic links, hard links. */
    w_mkdir(&w, "/dir", 0755);
    w_mkdir(&w, "/dir/sub", 0700);
    w_mkdir(&w, "/dir/sub/deep", 0755);
    w_create(&w, "/dir/sub/deep/leaf.txt", 0644, 0, 0);
    w_write(&w, "/dir/sub/deep/leaf.txt", 0, "deep\n", 5);
    w_symlink(&w, "/link", "small", 5);
    char target[SXFS3_MAX_SYMLINK_TARGET];
    for (uint32_t i = 0; i < sizeof(target); ++i) {
        target[i] = (char)(i % 20u == 19u ? '/' : 'a' + i % 26u);
    }
    w_symlink(&w, "/link-200", target, 200);
    w_symlink(&w, "/link-max", target, SXFS3_MAX_SYMLINK_TARGET);
    w_link(&w, "/small", "/dir/small-again");
    w_link(&w, "/mid", "/dir/sub/mid-again");
    char long_name[SXFS3_MAX_NAME + 2];
    long_name[0] = '/';
    memset(long_name + 1, 'n', SXFS3_MAX_NAME);
    long_name[SXFS3_MAX_NAME + 1] = '\0';
    w_create(&w, long_name, 0644, 0, 0);

    /* Extended attributes: set, replace, several namespaces, remove. */
    {
        const uint64_t ino = ino_of(&w, "/small");
        CHECK(sxfs3_xattr_set(w.v, ino, SXFS3_XATTR_NS_USER, "comment", "first", 5));
        CHECK(sxfs3_xattr_set(w.v, ino, SXFS3_XATTR_NS_WIN32, "attributes", "\x20\0\0\0", 4));
        CHECK(sxfs3_xattr_set(w.v, ino, SXFS3_XATTR_NS_USER, "comment", "replaced value", 14));
        char value[64];
        size_t length;
        CHECK(sxfs3_xattr_get(w.v, ino, SXFS3_XATTR_NS_USER, "comment", value, sizeof(value), &length));
        if (length != 14 || memcmp(value, "replaced value", 14) != 0) {
            fail("writer-basic: the replaced xattr reads back wrong");
        }
        const uint64_t mid = ino_of(&w, "/mid");
        CHECK(sxfs3_xattr_set(w.v, mid, SXFS3_XATTR_NS_SYSTEM, "acl", "x", 1));
        CHECK(sxfs3_xattr_remove(w.v, mid, SXFS3_XATTR_NS_SYSTEM, "acl"));
        EXPECT_RC(sxfs3_xattr_get(w.v, mid, SXFS3_XATTR_NS_SYSTEM, "acl", value, sizeof(value), &length),
                  SXFS3_ERR_NOT_FOUND);
        uint8_t big[3000];
        pattern(big, sizeof(big), 77);
        CHECK(sxfs3_xattr_set(w.v, ino_of(&w, "/dir"), SXFS3_XATTR_NS_USER, "big", big, sizeof(big)));
        EXPECT_RC(sxfs3_xattr_set(w.v, ino_of(&w, "/dir"), SXFS3_XATTR_NS_USER, "big2", big, sizeof(big)),
                  SXFS3_ERR_NO_SPACE);
    }

    /* Attributes. */
    {
        struct sxfs3_attr a = {0};
        a.mode = 0600;
        a.uid = 42;
        a.gid = 43;
        a.mtime = 1000000000;
        a.mtime_ns = 123;
        CHECK(sxfs3_set_attr(w.v, ino_of(&w, "/exact"), SXFS3_ATTR_MODE | SXFS3_ATTR_UID | SXFS3_ATTR_GID |
                                                            SXFS3_ATTR_MTIME, &a));
        struct object* o = model_find(&w.m, "/exact")->object;
        o->perm = 0600;
        o->uid = 42;
        o->gid = 43;
    }

    /* Renames: within a directory, across, over an existing file, a whole
     * directory, and a replaced file whose tree has nodes (the orphan path). */
    w_rename(&w, "/empty", "/empty-renamed");
    w_rename(&w, "/grown", "/dir/grown");
    w_create(&w, "/victim", 0644, 0, 0);
    w_fill(&w, "/victim", 0, 3u * BS, 13);
    w_rename(&w, "/exact", "/victim");
    w_rename(&w, "/dir/sub", "/moved-sub");
    w_rename(&w, "/frag-b", "/frag-a"); /* frag-a's 700 extents go through the orphan list */

    /* Removal. */
    w_unlink(&w, "/link-200");
    w_unlink(&w, "/dir/small-again");
    w_mkdir(&w, "/gone", 0755);
    w_create(&w, "/gone/file", 0644, 0, 0);
    EXPECT_RC(sxfs3_rmdir(w.v, "/gone"), SXFS3_ERR_NOT_EMPTY);
    w_unlink(&w, "/gone/file");
    w_rmdir(&w, "/gone");

    read_back(&w, "writer-basic");
    verify(&w, "writer-basic");

    /* Reopen read-only: everything still reads back. */
    {
        struct sxfs3_backend b = backend_of(&w.dev);
        struct sxfs3_open_report r;
        CHECK(sxfs3_open(&b, 0, &w.v, &r));
        if (!r.was_clean || r.replayed != 0) {
            fail("writer-basic: closed volume reopened with clean=%d replayed=%u", r.was_clean, r.replayed);
        }
        read_back(&w, "writer-basic (read-only)");
        EXPECT_RC(sxfs3_create(w.v, "/nope", 0644, 0, 0, NULL), SXFS3_ERR_READ_ONLY);
        const uint64_t mid = ino_of(&w, "/mid");
        EXPECT_RC(sxfs3_write(w.v, mid, 0, "x", 1), SXFS3_ERR_READ_ONLY);
        EXPECT_RC(sxfs3_truncate(w.v, mid, 1), SXFS3_ERR_READ_ONLY);
        EXPECT_RC(sxfs3_fallocate(w.v, mid, 0, 100u * BS), SXFS3_ERR_READ_ONLY);
        EXPECT_RC(sxfs3_rename(w.v, "/mid", "/mid2"), SXFS3_ERR_READ_ONLY);
        EXPECT_RC(sxfs3_xattr_set(w.v, mid, SXFS3_XATTR_NS_USER, "k", "v", 1), SXFS3_ERR_READ_ONLY);
        CHECK(sxfs3_close(w.v));
        w.v = NULL;
    }
    world_end(&w);
}

/* Names whose hashes are equal, found by the birthday paradox. */
static int find_collision(struct sxfs3_volume* v, char a[64], char b[64]) {
    const uint32_t count = 1u << 18;
    uint32_t* hashes = xmalloc(count * sizeof(*hashes));
    uint32_t* order = xmalloc(count * sizeof(*order));
    char name[64];
    int found = 0;
    for (uint32_t i = 0; i < count; ++i) {
        snprintf(name, sizeof(name), "collide-%u", i);
        hashes[i] = sxfs3_name_hash(sxfs3_superblock(v), name, strlen(name));
    }
    /* A small open-addressing table keyed by hash. */
    const uint32_t slots = count * 2u;
    uint32_t* table = xmalloc(slots * sizeof(*table));
    memset(table, 0xFF, slots * sizeof(*table));
    for (uint32_t i = 0; i < count && !found; ++i) {
        uint32_t s = (hashes[i] * 2654435761u) % slots;
        while (table[s] != UINT32_MAX) {
            if (hashes[table[s]] == hashes[i]) {
                snprintf(a, 64, "collide-%u", table[s]);
                snprintf(b, 64, "collide-%u", i);
                found = 1;
                break;
            }
            s = (s + 1u) % slots;
        }
        table[s] = i;
    }
    free(table);
    free(order);
    free(hashes);
    return found;
}

static void big_name(uint32_t i, char* path) {
    char name[201];
    snprintf(name, sizeof(name), "%05u-", i);
    memset(name + 6, 'a' + (int)(i % 26u), 194);
    name[200] = '\0';
    sprintf(path, "/big/%s", name);
}

/* ---- listing resumed at a name (sxfs3_readdir_after, VFS-C slice 7) ---- */

struct names {
    char** v;
    size_t count;
    size_t capacity;
};

static void names_add(struct names* n, const char* name) {
    if (n->count == n->capacity) {
        n->capacity = n->capacity == 0 ? 256 : n->capacity * 2;
        n->v = realloc(n->v, n->capacity * sizeof(*n->v));
        if (n->v == NULL) {
            die("out of memory");
        }
    }
    n->v[n->count++] = strdup(name);
}

static void names_free(struct names* n) {
    for (size_t i = 0; i < n->count; ++i) {
        free(n->v[i]);
    }
    free(n->v);
    memset(n, 0, sizeof(*n));
}

static int names_compare(const void* a, const void* b) {
    return strcmp(*(char* const*)a, *(char* const*)b);
}

static void names_sort(struct names* n) {
    qsort(n->v, n->count, sizeof(*n->v), names_compare);
}

static int names_has(const struct names* sorted, const char* name) {
    return bsearch(&name, sorted->v, sorted->count, sizeof(*sorted->v), names_compare) != NULL;
}

static int collect_name(void* cookie, const char* name, uint32_t length, uint64_t ino, uint8_t type) {
    (void)length;
    (void)ino;
    (void)type;
    names_add((struct names*)cookie, name);
    return 0;
}

/* Takes one name and stops: a listing resumed at every step. */
struct one_name {
    char name[SXFS3_MAX_NAME + 1];
    uint32_t length;
    int got;
};

static int take_one(void* cookie, const char* name, uint32_t length, uint64_t ino, uint8_t type) {
    (void)ino;
    (void)type;
    struct one_name* one = (struct one_name*)cookie;
    memcpy(one->name, name, length + 1u);
    one->length = length;
    one->got = 1;
    return 1;
}

static uint32_t hash_of(struct sxfs3_volume* v, const char* name) {
    return sxfs3_name_hash(sxfs3_superblock(v), name, strlen(name));
}

/* Lists `directory` one name per call, resuming at the last name. Every
 * `every` steps `change` runs (it may add and remove names). The names come
 * back in strictly increasing (hash, name) order unless something changed. */
static void list_resumed(struct world* w, uint64_t directory, struct names* out, const char* what, size_t every,
                         void (*change)(struct world* w, size_t step)) {
    struct one_name one;
    const char* after = NULL;
    uint32_t after_length = 0;
    char previous[SXFS3_MAX_NAME + 1];
    for (size_t step = 0;; ++step) {
        if (change != NULL && step != 0 && step % every == 0) {
            change(w, step);
        }
        one.got = 0;
        const int rc = sxfs3_readdir_after(w->v, directory, after, after_length, take_one, &one);
        if (rc < 0) {
            fail("%s: readdir_after -> %s", what, sxfs3_strerror(rc));
            return;
        }
        if (!one.got) {
            if (rc != 0) {
                fail("%s: the end returned %d", what, rc);
            }
            return;
        }
        if (after != NULL) {
            const uint32_t a = hash_of(w->v, previous);
            const uint32_t b = hash_of(w->v, one.name);
            if (a > b || (a == b && strcmp(previous, one.name) >= 0)) {
                fail("%s: %.24s after %.24s is out of order", what, one.name, previous);
                return;
            }
        }
        names_add(out, one.name);
        memcpy(previous, one.name, one.length + 1u);
        after = previous;
        after_length = one.length;
    }
}

/* A listing in one walk and one resumed at every name give what
 * sxfs3_readdir gives, each name once. */
static void check_listing(struct world* w, const char* path, const char* what) {
    const uint64_t directory = ino_of(w, path);
    struct names all = {0};
    struct names walked = {0};
    struct names resumed = {0};
    CHECK(sxfs3_readdir(w->v, directory, collect_name, &all));
    CHECK(sxfs3_readdir_after(w->v, directory, NULL, 0, collect_name, &walked));
    list_resumed(w, directory, &resumed, what, 0, NULL);
    names_sort(&all);
    names_sort(&walked);
    names_sort(&resumed);
    if (walked.count != all.count || resumed.count != all.count) {
        fail("%s: readdir %zu names, in order %zu, resumed %zu", what, all.count, walked.count, resumed.count);
    } else {
        for (size_t i = 0; i < all.count; ++i) {
            if (strcmp(all.v[i], walked.v[i]) != 0 || strcmp(all.v[i], resumed.v[i]) != 0) {
                fail("%s: %.24s listed differently", what, all.v[i]);
                break;
            }
        }
    }
    names_free(&all);
    names_free(&walked);
    names_free(&resumed);
}

/* What a listing in progress meets: names added (splitting leaves) and
 * removed while it goes. */
static struct names g_churn_removed;
static uint32_t g_churn_next;

static void churn(struct world* w, size_t step) {
    char path[512];
    for (int i = 0; i < 40; ++i) {
        snprintf(path, sizeof(path), "/big/new-%06u-%0180u", g_churn_next, g_churn_next);
        ++g_churn_next;
        w_create(w, path, 0644, 0, 0);
    }
    /* Two of the original names, wherever the listing is. */
    for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t i = (uint32_t)((step * 7919u + k * 104729u) % 9000u);
        big_name(i, path);
        uint64_t ino;
        if (sxfs3_lookup(w->v, path, &ino) == SXFS3_OK) {
            w_unlink(w, path);
            names_add(&g_churn_removed, path + strlen("/big/"));
        }
    }
}

static void check_listing_under_change(struct world* w) {
    const uint64_t directory = ino_of(w, "/big");
    struct names before = {0};
    struct names listed = {0};
    CHECK(sxfs3_readdir(w->v, directory, collect_name, &before));
    g_churn_next = 0;
    list_resumed(w, directory, &listed, "writer-bigdir listing under change", 25, churn);
    names_sort(&listed);
    names_sort(&g_churn_removed);
    for (size_t i = 1; i < listed.count; ++i) {
        if (strcmp(listed.v[i - 1], listed.v[i]) == 0) {
            fail("writer-bigdir: %.24s listed twice while the directory changed", listed.v[i]);
            break;
        }
    }
    size_t missing = 0;
    for (size_t i = 0; i < before.count; ++i) {
        if (!names_has(&g_churn_removed, before.v[i]) && !names_has(&listed, before.v[i])) {
            ++missing;
        }
    }
    if (missing != 0) {
        fail("writer-bigdir: %zu names present throughout were skipped while the directory changed", missing);
    }
    if (g_churn_next < 1000) {
        fail("writer-bigdir: the listing only met %u new names", g_churn_next);
    }
    names_free(&before);
    names_free(&listed);
    names_free(&g_churn_removed);
}

static void check_lookup_at(struct world* w) {
    char path[512];
    big_name(4, path);
    uint64_t want;
    CHECK(sxfs3_lookup(w->v, path, &want));
    const char* name = path + strlen("/big/");
    uint64_t ino = 0;
    uint8_t type = 0;
    CHECK(sxfs3_lookup_at(w->v, ino_of(w, "/big"), name, (uint32_t)strlen(name), &ino, &type));
    if (ino != want || type != SXFS3_DT_FILE) {
        fail("writer-bigdir: lookup_at found %" PRIu64 " (type %u), wanted %" PRIu64, ino, type, want);
    }
    EXPECT_RC(sxfs3_lookup_at(w->v, ino_of(w, "/big"), "nothing", 7, &ino, &type), SXFS3_ERR_NOT_FOUND);
    EXPECT_RC(sxfs3_lookup_at(w->v, ino, "x", 1, &ino, &type), SXFS3_ERR_NOT_DIR);
}

static void scenario_bigdir(void) {
    struct world w;
    world_begin(&w, 16384, 0);
    w_mkdir(&w, "/big", 0755);
    char collision_a[64];
    char collision_b[64];
    const int have_collision = find_collision(w.v, collision_a, collision_b);
    if (have_collision) {
        char path[128];
        snprintf(path, sizeof(path), "/big/%s", collision_a);
        w_create(&w, path, 0644, 0, 0);
        snprintf(path, sizeof(path), "/big/%s", collision_b);
        w_create(&w, path, 0644, 0, 0);
    }
    /* 200-byte names: 18 records a leaf, so 9000 names need more leaves than
     * one index block holds and the root grows to depth 1. Half go in one
     * batch, half one transaction each. */
    const uint32_t count = 9000;
    char path[512];
    CHECK(sxfs3_batch_begin(w.v));
    for (uint32_t i = 0; i < count; ++i) {
        if (i == count / 2u) {
            CHECK(sxfs3_batch_end(w.v));
        }
        big_name(i, path);
        CHECK(sxfs3_create(w.v, path, 0644, 0, 0, NULL));
        model_add(&w.m, path, object_new('f', 0644));
    }
    {
        struct sxfs3_stat st;
        CHECK(sxfs3_stat(w.v, ino_of(&w, "/big"), &st));
        if ((st.flags & SXFS3_INODE_INDEXED) == 0 || st.size / BS <= SXFS3_DIR_INDEX_ENTRIES) {
            fail("writer-bigdir: /big has %" PRIu64 " blocks, flags %u", st.size / BS, st.flags);
        }
    }
    check_listing(&w, "/big", "writer-bigdir");
    check_lookup_at(&w);
    /* Every name is found; then every other one goes. */
    for (uint32_t i = 0; i < count; ++i) {
        big_name(i, path);
        uint64_t ino;
        if (sxfs3_lookup(w.v, path, &ino) != SXFS3_OK) {
            fail("writer-bigdir: %.20s... not found", path);
            break;
        }
        if (i % 2u == 1u) {
            w_unlink(&w, path);
        }
    }
    if (have_collision) {
        snprintf(path, sizeof(path), "/big/%s", collision_a);
        w_unlink(&w, path);
    }
    check_listing(&w, "/big", "writer-bigdir after deletes");
    check_listing_under_change(&w);
    check_listing(&w, "/big", "writer-bigdir after the churn");
    EXPECT_RC(sxfs3_rmdir(w.v, "/big"), SXFS3_ERR_NOT_EMPTY);
    verify(&w, "writer-bigdir");
    world_end(&w);
}

/* ---- names with one hash ---- */

static uint32_t forge_table[256];

static void forge_init(void) {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
        }
        forge_table[i] = c;
    }
}

/* Four bytes that, appended to `prefix`, make the name hash to `hash`
 * (CRC32C is linear: the table indices the last four steps need are found
 * backwards from the result, then the bytes that select them forwards).
 * Fails when a byte would not be printable ASCII or would be '/'. */
static int forge_name(const struct sxfs3_superblock* sb, const char* prefix, uint32_t hash, char* out) {
    const size_t length = strlen(prefix);
    uint32_t want = ~hash; /* the register after the last byte (low bit: either works) */
    uint8_t index[4];
    for (int k = 3; k >= 0; --k) {
        int found = -1;
        for (int i = 0; i < 256; ++i) {
            if ((forge_table[i] >> 24) == (want >> 24)) {
                found = i;
            }
        }
        index[k] = (uint8_t)found;
        want = (want ^ forge_table[found]) << 8;
    }
    uint32_t reg = ~sxfs3_crc32c(sxfs3_crc32c(0, sb->hash_seed, sizeof(sb->hash_seed)), prefix, length);
    memcpy(out, prefix, length);
    for (int k = 0; k < 4; ++k) {
        const uint8_t byte = (uint8_t)((reg ^ index[k]) & 0xFFu);
        if (byte < 0x21 || byte > 0x7E || byte == '/') {
            return 0;
        }
        out[length + (size_t)k] = (char)byte;
        reg = (reg >> 8) ^ forge_table[index[k]];
    }
    out[length + 4] = '\0';
    return sxfs3_name_hash(sb, out, length + 4) == hash;
}

/* 600 names with the same hash: no leaf split can find a hash boundary, so
 * the index entries continue each other (SXFS3_HASH_CONTINUES), and every
 * lookup walks the chain. */
static void scenario_collide(void) {
    struct world w;
    world_begin(&w, 16384, 0);
    forge_init();
    w_mkdir(&w, "/same", 0755);
    const uint32_t hash = 0x5A5A5A5Au & ~(uint32_t)SXFS3_HASH_CONTINUES;
    char names[600][32];
    uint32_t made = 0;
    for (uint32_t attempt = 0; made < 600 && attempt < 1000000; ++attempt) {
        char prefix[32];
        snprintf(prefix, sizeof(prefix), "same-%u-", attempt);
        if (forge_name(sxfs3_superblock(w.v), prefix, hash, names[made])) {
            ++made;
        }
    }
    if (made < 600) {
        fail("writer-collide: forged only %u names", made);
    }
    for (uint32_t i = 0; i < made; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/same/%s", names[i]);
        w_create(&w, path, 0644, 0, 0);
        if (i % 50u == 0u) {
            w_create(&w, "/same/x", 0644, 0, 0); /* an ordinary name among them */
            w_unlink(&w, "/same/x");
        }
    }
    for (uint32_t i = 0; i < made; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/same/%s", names[i]);
        uint64_t ino;
        if (sxfs3_lookup(w.v, path, &ino) != SXFS3_OK) {
            fail("writer-collide: %s not found", path);
            break;
        }
        if (i % 3u == 0u) {
            w_unlink(&w, path);
        }
    }
    check_listing(&w, "/same", "writer-collide");
    verify(&w, "writer-collide");
    world_end(&w);
}

static void scenario_multigroup(void) {
    /* A 32000-block journal leaves group 0 about 760 free blocks, so the
     * data, the inode chunks and the directory blocks below spill into
     * group 1 without the test moving gigabytes. */
    struct world w;
    world_begin(&w, 40000, 32000);
    w_mkdir(&w, "/near", 0755);
    w_create(&w, "/spill", 0644, 0, 0);
    w_fill(&w, "/spill", 0, 1000u * BS, 99);
    for (uint32_t i = 0; i < 200; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/near/f%03u", i);
        w_create(&w, path, 0644, 0, 0);
        w_fill(&w, path, 0, 300, i);
    }
    {
        const struct sxfs3_superblock* sb = sxfs3_superblock(w.v);
        uint64_t last;
        CHECK(sxfs3_lookup(w.v, "/near/f199", &last));
        if (sb->group_count != 2 || last / SXFS3_CHUNK_INODES * SXFS3_CHUNK_BLOCKS < SXFS3_BLOCKS_PER_GROUP) {
            fail("writer-multigroup: %u groups, the last inode %" PRIu64 " is not in group 1", sb->group_count,
                 last);
        }
    }
    read_back(&w, "writer-multigroup");
    verify(&w, "writer-multigroup");
    world_end(&w);
}

static void scenario_full(void) {
    struct world w;
    world_begin(&w, SXFS3_MIN_TOTAL_BLOCKS, 0);
    sxfs3_set_first_fit(w.v, 1);
    w_mkdir(&w, "/d", 0755);
    w_create(&w, "/d/a", 0644, 0, 0);
    EXPECT_RC(sxfs3_create(w.v, "/d/a", 0644, 0, 0, NULL), SXFS3_ERR_EXISTS);
    EXPECT_RC(sxfs3_mkdir(w.v, "/d/a", 0755, 0, 0, NULL), SXFS3_ERR_EXISTS);
    EXPECT_RC(sxfs3_create(w.v, "/missing/x", 0644, 0, 0, NULL), SXFS3_ERR_NOT_FOUND);
    EXPECT_RC(sxfs3_create(w.v, "/d/a/x", 0644, 0, 0, NULL), SXFS3_ERR_NOT_DIR);
    EXPECT_RC(sxfs3_rmdir(w.v, "/d"), SXFS3_ERR_NOT_EMPTY);
    EXPECT_RC(sxfs3_unlink(w.v, "/d"), SXFS3_ERR_IS_DIR);
    EXPECT_RC(sxfs3_rmdir(w.v, "/d/a"), SXFS3_ERR_NOT_DIR);
    EXPECT_RC(sxfs3_rmdir(w.v, "/"), SXFS3_ERR_INVALID);
    EXPECT_RC(sxfs3_create(w.v, "/d/..", 0644, 0, 0, NULL), SXFS3_ERR_INVALID);
    EXPECT_RC(sxfs3_link(w.v, "/d", "/d2"), SXFS3_ERR_IS_DIR);
    w_mkdir(&w, "/d/inner", 0755);
    EXPECT_RC(sxfs3_rename(w.v, "/d", "/d/inner/d"), SXFS3_ERR_INVALID);
    EXPECT_RC(sxfs3_rename(w.v, "/d/a", "/d/inner"), SXFS3_ERR_IS_DIR);
    EXPECT_RC(sxfs3_symlink(w.v, "/l", "", 0, 0, 0, NULL), SXFS3_ERR_INVALID);
    {
        char name[300];
        name[0] = '/';
        memset(name + 1, 'x', 256);
        name[257] = '\0';
        EXPECT_RC(sxfs3_create(w.v, name, 0644, 0, 0, NULL), SXFS3_ERR_TOO_LONG);
    }
    /* Fill the volume: a file grows until there is no block left, which
     * fails as a whole, not half-way. */
    w_create(&w, "/fill", 0644, 0, 0);
    {
        const size_t chunk = 256u * BS;
        uint8_t* data = xmalloc(chunk);
        uint64_t offset = 0;
        for (;;) {
            pattern(data, chunk, (uint32_t)(offset / chunk));
            const int rc = sxfs3_write(w.v, ino_of(&w, "/fill"), offset, data, chunk);
            if (rc == SXFS3_ERR_NO_SPACE) {
                break;
            }
            CHECK(rc);
            model_write(model_find(&w.m, "/fill")->object, offset, data, chunk);
            offset += chunk;
        }
        free(data);
    }
    /* Inodes need four free blocks for a new chunk; creating names until
     * that fails must leave the volume valid too. */
    for (uint32_t i = 0;; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/d/n%u", i);
        const int rc = sxfs3_create(w.v, path, 0644, 0, 0, NULL);
        if (rc == SXFS3_ERR_NO_SPACE) {
            break;
        }
        CHECK(rc);
        model_add(&w.m, path, object_new('f', 0644));
        if (i > 100000) {
            fail("writer-full: creation never ran out of space");
            break;
        }
    }
    /* Freeing blocks lets a write succeed again after the checkpoint. */
    w_truncate(&w, "/fill", 50u * BS);
    CHECK(sxfs3_sync(w.v));
    w_create(&w, "/after", 0644, 0, 0);
    w_fill(&w, "/after", 0, 10u * BS, 5);
    verify(&w, "writer-full");
    world_end(&w);
}

static void scenario_large(void) {
    struct world w;
    world_begin(&w, SXFS3_MIN_TOTAL_BLOCKS, 0);
    w_create(&w, "/huge", 0644, 0, 0);
    const uint64_t ino = ino_of(&w, "/huge");
    const uint64_t far = (5ull << 30) + 12345u; /* past 4 GiB */
    uint8_t data[6000];
    pattern(data, sizeof(data), 3);
    CHECK(sxfs3_write(w.v, ino, far, data, sizeof(data)));
    CHECK(sxfs3_write(w.v, ino, 0, "start", 5));
    CHECK(sxfs3_truncate(w.v, ino, 8ull << 30));
    CHECK(sxfs3_close(w.v));
    w.v = mount(&w.dev);
    struct sxfs3_stat st;
    CHECK(sxfs3_stat(w.v, ino, &st));
    uint8_t back[6000];
    size_t got;
    CHECK(sxfs3_read(w.v, ino, far, back, sizeof(back), &got));
    uint8_t hole[100];
    size_t hole_got;
    CHECK(sxfs3_read(w.v, ino, 3ull << 30, hole, sizeof(hole), &hole_got));
    int zero = 1;
    for (size_t i = 0; i < sizeof(hole); ++i) {
        zero &= hole[i] == 0;
    }
    if (st.size != (8ull << 30) || got != sizeof(back) || memcmp(back, data, sizeof(data)) != 0 || !zero ||
        hole_got != sizeof(hole) || st.allocated_blocks != 3) {
        fail("writer-large: size %" PRIu64 ", read %zu, blocks %" PRIu64 ", hole zero %d", st.size, got,
             st.allocated_blocks, zero);
    }
    CHECK(sxfs3_truncate(w.v, ino, 4096));
    CHECK(sxfs3_stat(w.v, ino, &st));
    if (st.allocated_blocks != 1) {
        fail("writer-large: %" PRIu64 " blocks after truncating to one", st.allocated_blocks);
    }
    CHECK(sxfs3_close(w.v));
    w.v = NULL;
    printf("writer-large: %s\n", failures == 0 ? "ok" : "checked");
    world_end(&w);
}

/* Files unlinked while held: the holder callback keeps them on the orphan
 * list with their contents until sxfs3_release, and a writable open after a
 * power cut frees them. */
struct held_set {
    uint64_t ino[4];
    int count;
};

static int held_fn(void* cookie, uint64_t ino) {
    const struct held_set* set = cookie;
    for (int i = 0; i < set->count; ++i) {
        if (set->ino[i] == ino) {
            return 1;
        }
    }
    return 0;
}

static void expect_counts(const char* name, const uint8_t* data, uint64_t blocks, const char* orphans) {
    struct sxfs3_text report = {0};
    const char* why = NULL;
    sxfs3_validate(data, blocks, &report, &why);
    if (report.count == 0 || strcmp(report.lines[0], "verdict ok") != 0 ||
        strcmp(find_line(&report, "orphans "), orphans) != 0 ||
        strcmp(find_line(&report, "leaked "), "leaked 0") != 0 ||
        strcmp(find_line(&report, "unreachable "), "unreachable 0") != 0) {
        fail("%s: %s, %s, %s (%s), wanted %s", name, report.count ? report.lines[0] : "-",
             find_line(&report, "orphans "), find_line(&report, "leaked "), why ? why : "", orphans);
    }
    sxfs3_text_free(&report);
}

/* sxfs3_check finds what is wrong: a block marked used that nothing owns. */
static void scenario_check_finds(void) {
    struct world w;
    world_begin(&w, SXFS3_MIN_TOTAL_BLOCKS, 0);
    w_create(&w, "/x", 0644, 0, 0);
    w_fill(&w, "/x", 0, 3 * BS, 4);
    CHECK(sxfs3_close(w.v));
    w.v = NULL;
    /* Mark the last free block of group 0 used behind the library's back, with
     * the bitmap's checksum and the group's count made to agree. */
    struct sxfs3_superblock sb;
    memcpy(&sb, w.dev.data, sizeof(sb));
    struct sxfs3_group_desc* gd = (struct sxfs3_group_desc*)(w.dev.data + sb.gdt_block * BS);
    uint8_t* bitmap = w.dev.data + gd->block_bitmap * BS;
    uint32_t last = sxfs3_group_blocks(sb.total_blocks, 0) - 1u;
    while (last > 0 && ((bitmap[last / 8u] >> (last % 8u)) & 1u)) {
        --last;
    }
    bitmap[last / 8u] |= (uint8_t)(1u << (last % 8u));
    const uint32_t seed = sxfs3_volume_seed(&sb);
    gd->bitmap_checksum = sxfs3_bitmap_checksum(seed, bitmap);
    gd->free_blocks -= 1u;
    gd->largest_free_run = 0;
    gd->checksum = sxfs3_group_desc_checksum(seed, 0, gd);
    struct sxfs3_backend b = backend_of(&w.dev);
    struct sxfs3_volume* ro = NULL;
    struct sxfs3_check_report check;
    CHECK(sxfs3_open(&b, 0, &ro, NULL));
    CHECK(sxfs3_check(ro, &check));
    if (check.leaked != 1 || check.lost != 0 || check.bad != 0 || check.inodes != 2) {
        fail("writer-check: leaked %" PRIu64 ", lost %" PRIu64 ", bad %" PRIu64 ", inodes %" PRIu64, check.leaked,
             check.lost, check.bad, check.inodes);
    }
    sxfs3_close(ro);
    printf("writer-check: %s\n", failures == 0 ? "ok" : "checked");
    world_end(&w);
}

static void scenario_held(void) {
    struct world w;
    world_begin(&w, 8192, 0);
    w_create(&w, "/keep", 0644, 0, 0);
    w_fill(&w, "/keep", 0, 50000, 7);
    w_create(&w, "/inline", 0644, 0, 0);
    w_write(&w, "/inline", 0, "small and inline", 16);
    w_create(&w, "/other", 0644, 0, 0);
    w_write(&w, "/other", 0, "replacement", 11);
    w_create(&w, "/plain", 0644, 0, 0);
    w_fill(&w, "/plain", 0, 9000, 2);

    struct held_set set = {{0}, 0};
    const uint64_t keep = ino_of(&w, "/keep");
    const uint64_t inline_ino = ino_of(&w, "/inline");
    set.ino[set.count++] = keep;
    set.ino[set.count++] = inline_ino;
    sxfs3_set_holder(w.v, held_fn, &set);

    w_unlink(&w, "/keep");             /* held: kept */
    w_rename(&w, "/other", "/inline"); /* replaces a held file: kept */
    w_unlink(&w, "/plain");            /* not held: freed now */
    EXPECT_RC(sxfs3_release(w.v, ino_of(&w, "/inline")), SXFS3_ERR_INVALID);

    /* The kept files read and write by inode number. */
    uint8_t* want = xmalloc(50000);
    uint8_t* got = xmalloc(50000);
    pattern(want, 50000, 7);
    size_t n = 0;
    CHECK(sxfs3_read(w.v, keep, 0, got, 50000, &n));
    if (n != 50000 || memcmp(got, want, 50000) != 0) {
        fail("writer-held: an unlinked, held file does not read back");
    }
    CHECK(sxfs3_write(w.v, keep, 60000, "more", 4));
    struct sxfs3_stat st;
    CHECK(sxfs3_stat(w.v, keep, &st));
    if (st.link_count != 0 || st.size != 60004) {
        fail("writer-held: kept file has %u links, size %" PRIu64, st.link_count, st.size);
    }
    CHECK(sxfs3_read(w.v, inline_ino, 0, got, 64, &n));
    if (n != 16 || memcmp(got, "small and inline", 16) != 0) {
        fail("writer-held: the replaced, held file does not read back");
    }
    free(want);
    free(got);

    /* On the medium: two orphans. A power cut here leaves them to the next
     * writable open, which frees both. */
    CHECK(sxfs3_sync(w.v));
    expect_counts("writer-held (synced)", w.dev.data, w.dev.blocks, "orphans 2");
    struct device cut;
    device_init(&cut, w.dev.blocks);
    memcpy(cut.data, w.dev.data, (size_t)w.dev.blocks * BS);
    struct sxfs3_backend b = backend_of(&cut);
    struct sxfs3_volume* after = NULL;
    struct sxfs3_open_report report;
    CHECK(sxfs3_open(&b, SXFS3_OPEN_WRITE, &after, &report));
    if (report.orphans_freed != 2) {
        fail("writer-held: the open after a cut freed %u orphans, expected 2", report.orphans_freed);
    }
    CHECK(sxfs3_close(after));
    expect_counts("writer-held (after a cut)", cut.data, cut.blocks, "orphans 0");
    device_free(&cut);

    /* The holder lets go. */
    CHECK(sxfs3_release(w.v, keep));
    CHECK(sxfs3_release(w.v, inline_ino));
    sxfs3_set_holder(w.v, NULL, NULL);
    read_back(&w, "writer-held");
    verify(&w, "writer-held");
    world_end(&w);
}

/* ===================================================================== */
/* Power cuts                                                             */
/* ===================================================================== */

static void workload(struct world* w) {
    w_mkdir(w, "/etc", 0755);
    w_create(w, "/etc/config", 0644, 0, 0);
    w_write(w, "/etc/config", 0, "key=value\n", 10);
    w_create(w, "/data", 0644, 0, 0);
    w_fill(w, "/data", 0, 3u * BS + 10u, 1);
    w_mkdir(w, "/many", 0755);
    for (uint32_t i = 0; i < 80; ++i) { /* more than one leaf holds: the directory gets an index */
        char path[128];
        snprintf(path, sizeof(path), "/many/a-rather-long-file-name-to-fill-leaves-quickly-%03u", i);
        w_create(w, path, 0644, 0, 0);
    }
    w_link(w, "/etc/config", "/config-link");
    w_symlink(w, "/sym", "etc/config", 10);
    CHECK(sxfs3_xattr_set(w->v, ino_of(w, "/data"), SXFS3_XATTR_NS_USER, "k", "v", 1));
    w_create(w, "/frag", 0644, 0, 0);
    w_create(w, "/frag2", 0644, 0, 0);
    uint8_t block[BS];
    for (uint32_t i = 0; i < 12; ++i) {
        pattern(block, BS, 40u + i);
        w_write(w, "/frag", (uint64_t)i * BS, block, BS);
        w_write(w, "/frag2", (uint64_t)i * BS, block, BS);
    }
    w_rename(w, "/data", "/etc/data");
    w_truncate(w, "/etc/data", 100);
    w_unlink(w, "/frag"); /* a tree with a node: through the orphan list */
    /* A file with an extent node, deleted, and its blocks wanted at once:
     * with first-fit they are the first candidates, while the node's last
     * logged copy is still in the journal (the sync empties the ring first,
     * and the batch keeps what follows inside one lap of it). They must
     * wait. */
    CHECK(sxfs3_sync(w->v));
    w_create(w, "/noded", 0644, 0, 0);
    CHECK(sxfs3_batch_begin(w->v));
    for (uint32_t i = 0; i < 6; ++i) {
        w_fill(w, "/noded", (uint64_t)i * 2u * BS, BS, 300u + i); /* holes between: six extents */
    }
    CHECK(sxfs3_batch_end(w->v));
    w_unlink(w, "/noded");
    w_create(w, "/reuse", 0644, 0, 0);
    w_fill(w, "/reuse", 0, 8u * BS, 78);
    w_rename(w, "/etc/config", "/frag2"); /* replaces frag2, also through the orphan list */
    w_unlink(w, "/config-link");
    for (uint32_t i = 0; i < 80; i += 3) {
        char path[128];
        snprintf(path, sizeof(path), "/many/a-rather-long-file-name-to-fill-leaves-quickly-%03u", i);
        w_unlink(w, path);
    }
    /* With first-fit, these blocks are the ones the deletions above freed,
     * once a checkpoint has released them. */
    w_create(w, "/after", 0644, 0, 0);
    w_fill(w, "/after", 0, 6u * BS, 77);
    {
        uint64_t ino = 0;
        CHECK(sxfs3_lookup(w->v, "/after", &ino));
        uint8_t* replacement = xmalloc(3u * BS);
        memset(replacement, 0xA5, 3u * BS);
        CHECK(sxfs3_replace(w->v, ino, replacement, 3u * BS));
        free(replacement);
    }
    w_mkdir(w, "/after-dir", 0755);
}

/* The validator's report without its "replayed" line. */
static void report_of(const uint8_t* data, uint64_t blocks, struct sxfs3_text* out, const char** why) {
    struct sxfs3_text full = {0};
    sxfs3_validate(data, blocks, &full, why);
    for (size_t i = 0; i < full.count; ++i) {
        if (strncmp(full.lines[i], "replayed ", 9) != 0) {
            sxfs3_text_add(out, full.lines[i]);
        }
    }
    sxfs3_text_free(&full);
}

static int same(const struct sxfs3_text* a, const struct sxfs3_text* b, size_t from) {
    if (a->count != b->count) {
        return 0;
    }
    for (size_t i = from; i < a->count; ++i) {
        if (strcmp(a->lines[i], b->lines[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

static size_t tree_start(const struct sxfs3_text* t) {
    for (size_t i = 0; i < t->count; ++i) {
        if (strcmp(t->lines[i], "tree") == 0) {
            return i;
        }
    }
    return t->count;
}

static int journal_commit_at(const struct sxfs3_superblock* sb, const struct op* op) {
    if (op->block == UINT64_MAX || op->block < sb->journal_block ||
        op->block >= sb->journal_block + sb->journal_blocks) {
        return 0;
    }
    return ((const struct sxfs3_block_header*)op->data)->magic == SXFS3_KIND_JOURNAL_COMMIT;
}

static void apply(uint8_t* image, const struct op* op) {
    if (op->block != UINT64_MAX) {
        memcpy(image + op->block * BS, op->data, BS);
    }
}

/* Opens a cut image with the library (replay, orphans), closes it, and
 * checks that the validator still sees the same tree with nothing pending. */
static void recover_and_check(const uint8_t* cut, uint64_t blocks, const struct sxfs3_text* expected, size_t at) {
    struct device d;
    device_init(&d, blocks);
    memcpy(d.data, cut, (size_t)blocks * BS);
    struct sxfs3_backend b = backend_of(&d);
    struct sxfs3_volume* v;
    /* Read-only first: the journal is replayed into the cache, the root
     * reads, and not one byte of the device changes. */
    int rc = sxfs3_open(&b, 0, &v, NULL);
    if (rc == SXFS3_OK) {
        struct sxfs3_stat st;
        rc = sxfs3_stat(v, sxfs3_root(v), &st);
        const int closed = sxfs3_close(v);
        rc = rc != SXFS3_OK ? rc : closed;
    }
    if (rc != SXFS3_OK || memcmp(d.data, cut, (size_t)blocks * BS) != 0) {
        fail("power cut at %zu: a read-only open %s", at, rc != SXFS3_OK ? sxfs3_strerror(rc) : "wrote to the device");
    }
    rc = sxfs3_open(&b, SXFS3_OPEN_WRITE, &v, NULL);
    if (rc == SXFS3_OK) {
        rc = sxfs3_close(v);
    }
    if (rc != SXFS3_OK) {
        fail("power cut at %zu: libsxfs3 cannot recover: %s", at, sxfs3_strerror(rc));
        device_free(&d);
        return;
    }
    struct sxfs3_text after = {0};
    const char* why = NULL;
    report_of(d.data, blocks, &after, &why);
    const size_t t = tree_start(&after);
    const size_t e = tree_start(expected);
    int ok = after.count > 0 && strcmp(after.lines[0], "verdict ok") == 0 &&
             strcmp(find_line(&after, "orphans "), "orphans 0") == 0 &&
             strcmp(find_line(&after, "leaked "), "leaked 0") == 0 && after.count - t == expected->count - e;
    for (size_t i = 0; ok && t + i < after.count; ++i) {
        ok = strcmp(after.lines[t + i], expected->lines[e + i]) == 0;
    }
    if (!ok) {
        fail("power cut at %zu: after recovery %s, %s (%s)", at, after.count ? after.lines[0] : "?",
             find_line(&after, "orphans "), why ? why : "tree differs");
    }
    sxfs3_text_free(&after);
    device_free(&d);
}

static void scenario_power_cuts(void) {
    struct world w;
    memset(&w, 0, sizeof(w));
    device_init(&w.dev, SXFS3_MIN_TOTAL_BLOCKS);
    format(&w.dev, SXFS3_MIN_JOURNAL_BLOCKS); /* a small ring: it wraps and checkpoints often */
    const uint64_t blocks = w.dev.blocks;
    uint8_t* base = xmalloc((size_t)blocks * BS);
    memcpy(base, w.dev.data, (size_t)blocks * BS);
    w.dev.recording = 1;
    w.v = mount(&w.dev);
    sxfs3_set_first_fit(w.v, 1);
    workload(&w);
    CHECK(sxfs3_close(w.v));
    w.v = NULL;
    w.dev.recording = 0;

    struct sxfs3_superblock sb;
    memcpy(&sb, base, sizeof(sb));
    const size_t n = w.dev.op_count;

    /* The state after each commit: the image just past its commit block. */
    size_t commits = 0;
    for (size_t i = 0; i < n; ++i) {
        commits += journal_commit_at(&sb, &w.dev.ops[i]);
    }
    struct sxfs3_text* states = xmalloc((commits + 1u) * sizeof(*states));
    uint8_t* image = xmalloc((size_t)blocks * BS);
    memcpy(image, base, (size_t)blocks * BS);
    {
        const char* why = NULL;
        report_of(image, blocks, &states[0], &why);
    }
    size_t k = 0;
    for (size_t i = 0; i < n; ++i) {
        apply(image, &w.dev.ops[i]);
        if (journal_commit_at(&sb, &w.dev.ops[i])) {
            const char* why = NULL;
            report_of(image, blocks, &states[++k], &why);
            if (strcmp(states[k].lines[0], "verdict ok") != 0) {
                fail("power cuts: the state after commit %zu is %s (%s)", k, states[k].lines[0], why ? why : "");
            }
        }
    }

    /* Every prefix of the writes. */
    memcpy(image, base, (size_t)blocks * BS);
    uint8_t* reordered = xmalloc((size_t)blocks * BS);
    uint8_t** before = xmalloc((n + 1u) * sizeof(*before)); /* each write's previous block */
    size_t committed = 0;
    size_t epoch = 0; /* first op after the last flush */
    size_t checked = 0;
    uint32_t random_state = 12345;
    for (size_t cut = 0; cut <= n && failures < 5; ++cut) {
        if (cut > 0) {
            const struct op* op = &w.dev.ops[cut - 1u];
            if (op->block != UINT64_MAX) {
                before[cut - 1u] = xmalloc(BS);
                memcpy(before[cut - 1u], image + op->block * BS, BS);
            }
            apply(image, op);
            committed += journal_commit_at(&sb, &w.dev.ops[cut - 1u]);
            if (w.dev.ops[cut - 1u].block == UINT64_MAX) {
                epoch = cut;
            }
        }
        if (cut > 0 && cut < n && w.dev.ops[cut - 1u].block == UINT64_MAX) {
            continue; /* a flush changes nothing on the device: the image of the cut before */
        }
        struct sxfs3_text got = {0};
        const char* why = NULL;
        report_of(image, blocks, &got, &why);
        if (!same(&got, &states[committed], 0) || strcmp(find_line(&got, "leaked "), "leaked 0") != 0) {
            fail("power cut after %zu of %zu writes: %s, expected the state of commit %zu (%s)", cut, n,
                 got.count ? got.lines[0] : "?", committed, why ? why : "the report differs");
        }
        sxfs3_text_free(&got);
        ++checked;

        /* The same cut where the writes since the last ordering point landed
         * in any subset (a disk reorders between flushes). */
        if (cut > epoch + 1u && cut % 4u == 0u) {
            /* Undo the epoch, then apply a random subset of it in order. */
            uint8_t* undone = reordered;
            memcpy(undone, image, (size_t)blocks * BS);
            size_t sub_committed = committed;
            for (size_t i = cut; i-- > epoch;) {
                if (w.dev.ops[i].block != UINT64_MAX) {
                    memcpy(undone + w.dev.ops[i].block * BS, before[i], BS);
                }
                sub_committed -= journal_commit_at(&sb, &w.dev.ops[i]);
            }
            size_t landed_commit = 0;
            for (size_t i = epoch; i < cut; ++i) {
                random_state = random_state * 1103515245u + 12345u;
                if ((random_state >> 16) & 1u) {
                    apply(undone, &w.dev.ops[i]);
                    landed_commit += journal_commit_at(&sb, &w.dev.ops[i]);
                }
            }
            struct sxfs3_text sub = {0};
            report_of(undone, blocks, &sub, &why);
            /* A commit block is alone in its epoch, so the state is the one
             * before or after it. */
            if (!same(&sub, &states[sub_committed + landed_commit], 0)) {
                fail("reordered cut at %zu (epoch from %zu): %s (%s)", cut, epoch, sub.count ? sub.lines[0] : "?",
                     why ? why : "the report differs");
            }
            if (cut % 12u == 0u) {
                recover_and_check(undone, blocks, &states[sub_committed + landed_commit], cut);
            }
            sxfs3_text_free(&sub);
        }
        if (cut % 8u == 0u || cut == n) {
            recover_and_check(image, blocks, &states[committed], cut);
        }
    }
    printf("power cuts: %zu writes and flushes, %zu commits, %zu cuts checked\n", n, commits, checked);
    for (size_t i = 0; i <= commits; ++i) {
        sxfs3_text_free(&states[i]);
    }
    for (size_t i = 0; i < n; ++i) {
        free(before[i]);
    }
    free(before);
    free(states);
    free(image);
    free(reordered);
    free(base);
    world_end(&w);
}

static void scenario_replace(void) {
    struct world w;
    world_begin(&w, SXFS3_MIN_TOTAL_BLOCKS, SXFS3_MIN_JOURNAL_BLOCKS);
    uint64_t ino = 0;
    CHECK(sxfs3_create(w.v, "/r", 0644, 0, 0, &ino));

    /* 1. Inline -> inline: 1 commit. */
    uint64_t seq = sxfs3_superblock(w.v)->sequence;
    CHECK(sxfs3_replace(w.v, ino, "hello-world", 11));
    if (sxfs3_superblock(w.v)->sequence != seq + 1u) {
        fail("replace inline->inline took %" PRIu64 " commits, expected 1",
             sxfs3_superblock(w.v)->sequence - seq);
    }

    /* 2. Inline -> extents: 1 commit. */
    uint8_t* big1 = xmalloc(5u * BS);
    memset(big1, 0x33, 5u * BS);
    seq = sxfs3_superblock(w.v)->sequence;
    CHECK(sxfs3_replace(w.v, ino, big1, 5u * BS));
    if (sxfs3_superblock(w.v)->sequence != seq + 1u) {
        fail("replace inline->extents took %" PRIu64 " commits, expected 1",
             sxfs3_superblock(w.v)->sequence - seq);
    }

    /* 3. Extents -> extents (different size): 1 commit. */
    uint8_t* big2 = xmalloc(3u * BS + 17u);
    memset(big2, 0x5A, 3u * BS + 17u);
    seq = sxfs3_superblock(w.v)->sequence;
    CHECK(sxfs3_replace(w.v, ino, big2, 3u * BS + 17u));
    if (sxfs3_superblock(w.v)->sequence != seq + 1u) {
        fail("replace extents->extents took %" PRIu64 " commits, expected 1",
             sxfs3_superblock(w.v)->sequence - seq);
    }
    uint8_t* got = xmalloc(4u * BS);
    size_t got_len = 0;
    CHECK(sxfs3_read(w.v, ino, 0, got, 4u * BS, &got_len));
    if (got_len != 3u * BS + 17u || memcmp(got, big2, got_len) != 0) {
        fail("replace extents->extents readback mismatch (len=%zu)", got_len);
    }

    /* 4. Nearly-full volume fallback: old blocks must be freed and reused. */
    CHECK(sxfs3_sync(w.v));
    if (sxfs3_superblock(w.v)->free_blocks > 16u) {
        uint64_t filler_ino = 0;
        CHECK(sxfs3_create(w.v, "/filler", 0644, 0, 0, &filler_ino));
        /* Leave only 2 free blocks so replacing a 4-block file needs its own
         * freed blocks back via the two-commit fallback. */
        uint8_t zero_block[BS];
        memset(zero_block, 0, sizeof(zero_block));
        uint64_t off = 0;
        CHECK(sxfs3_batch_begin(w.v));
        while (sxfs3_superblock(w.v)->free_blocks > 2u) {
            const int wrc = sxfs3_write(w.v, filler_ino, off, zero_block, BS);
            if (wrc == SXFS3_ERR_NO_SPACE) {
                break;
            }
            CHECK(wrc);
            off += BS;
        }
        CHECK(sxfs3_batch_end(w.v));
        CHECK(sxfs3_sync(w.v));

        uint8_t* big3 = xmalloc(4u * BS);
        memset(big3, 0xC7, 4u * BS);
        CHECK(sxfs3_replace(w.v, ino, big3, 4u * BS));
        CHECK(sxfs3_read(w.v, ino, 0, got, 4u * BS, &got_len));
        if (got_len != 4u * BS || memcmp(got, big3, 4u * BS) != 0) {
            fail("replace full-disk fallback readback mismatch (len=%zu)", got_len);
        }
        free(big3);
    }

    /* 5. Replace with length 0 truncates cleanly in 1 commit. */
    seq = sxfs3_superblock(w.v)->sequence;
    CHECK(sxfs3_replace(w.v, ino, NULL, 0));
    if (sxfs3_superblock(w.v)->sequence != seq + 1u) {
        fail("replace ->empty took %" PRIu64 " commits, expected 1",
             sxfs3_superblock(w.v)->sequence - seq);
    }
    struct sxfs3_stat st;
    CHECK(sxfs3_stat(w.v, ino, &st));
    if (st.size != 0) {
        fail("replace ->empty left size %" PRIu64, st.size);
    }

    free(got);
    free(big2);
    free(big1);
    CHECK(sxfs3_close(w.v));
    w.v = NULL;
    struct sxfs3_text report = {0};
    const char* why = NULL;
    report_of(w.dev.data, w.dev.blocks, &report, &why);
    if (report.count == 0 || strcmp(report.lines[0], "verdict ok") != 0 ||
        strcmp(find_line(&report, "leaked "), "leaked 0") != 0) {
        fail("scenario_replace validation failed: %s (%s)", report.count ? report.lines[0] : "?",
             why ? why : "-");
    }
    sxfs3_text_free(&report);
    world_end(&w);
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else {
            fprintf(stderr, "usage: %s [--out DIR]\n", argv[0]);
            return 2;
        }
    }
    if (out_dir != NULL) {
        char path[4096];
        mkdir(out_dir, 0755);
        snprintf(path, sizeof(path), "%s/manifest.txt", out_dir);
        manifest = fopen(path, "w");
        if (manifest == NULL) {
            die("cannot write %s", path);
        }
    }
    scenario_basic();
    scenario_bigdir();
    scenario_collide();
    scenario_multigroup();
    scenario_full();
    scenario_large();
    scenario_held();
    scenario_check_finds();
    scenario_replace();
    scenario_power_cuts();
    if (manifest != NULL) {
        fclose(manifest);
    }
    printf("sxfs3 writer: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
